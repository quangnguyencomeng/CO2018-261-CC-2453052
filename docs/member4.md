# Member 4: User & Kernel Memory Operations (`libmem.c`)

## 1. User vs. Kernel Space Separation Architecture

The memory library (`src/libmem.c`) enforces strict logical and virtual-address separation between per-process user space and shared kernel space under the 64-bit 5-level paging scheme (`MM64`):

| Property | User Space (`ALLOC`, `READ`, `WRITE`) | Kernel Space (`KMALLOC`) |
| :--- | :--- | :--- |
| **Virtual Address Range** | Lower canonical half: `0x0000000000000000` upward | Upper canonical half: `0xff00000000000000` upward |
| **Page Table Root** | Per-process `caller->mm->pgd` | System-wide shared `caller->krnl->mm->pgd` |
| **`mode_bit` in `vm_rg_struct`** | `1` (user mode) | `0` (kernel mode) |
| **Physical Frame Layout** | Non-contiguous 4 KiB frames (`vm_map_ram`) | Physically contiguous 4 KiB frames (`MEMPHY_get_contiguous_freefp`) |
| **Swappable to `MEMSWP`** | Yes (FIFO eviction via `pg_getpage`) | No (pinned in `mram` for kernel/DMA access) |
| **Direct User `READ`/`WRITE`** | Allowed (`region_fits(..., mode=1, ...)`) | **Prohibited** (`-1` on `mode_bit == 0`) |

### Cross-Space Data Transfer (`COPY_FROM_USER` / `COPY_TO_USER`)
Because user instructions (`read` / `write`) validate `mode_bit == 1` and operate exclusively on `caller->mm`, user programs cannot read or overwrite kernel buffers directly. Data crosses the privilege boundary only through explicit transfer primitives:
- `libkmem_copy_from_user(caller, src, dst, offset, size)`: Validates `src` has `mode_bit == 1` and `[offset, offset + size)` fits within `src`, and `dst` has `mode_bit == 0` and `[offset, offset + size)` fits within `dst`, before copying byte-by-byte from `caller->mm` to `caller->krnl->mm`.
- `libkmem_copy_to_user(caller, src, dst, offset, size)`: Validates `src` (`mode_bit == 0`) and `dst` (`mode_bit == 1`) bounds before copying from `caller->krnl->mm` to `caller->mm`.

### Region Deallocation & Process Exit Reclamation
- **User `FREE`**: Moves `[rg_start, rg_end)` onto `caller->mm->mmap->vm_freerg_list` for reuse by subsequent `ALLOC` calls without shrinking `sbrk`, and prints `print_pgtbl()` when `PAGETBL_DUMP` is enabled.
- **Kernel `FREE`**: Immediately unmaps the kernel PTEs in `krnl->mm` and returns zeroed physical frames via `MEMPHY_free_frame_zeroed()` under `memphy_lock` without emitting user-space `PDG=...` dumps (matching reference `os_2_*` outputs).
- **Process Exit (`free_pcb_memph`)**: Reclaims any remaining kernel regions owned by the exiting PCB, walks the 5-level user page table via `mm64_reclaim_frames()` (under `page_table_lock`, then `memphy_lock` without lock nesting) to return all resident RAM frames and swap slots, and destroys `caller->mm` via `destroy_mm()`.

---

## 2. FIFO Page Replacement & `SYSCALL 17` Workflow

When `pg_getval()` or `pg_setval()` accesses virtual address `addr`, it extracts the 64-bit page number `pgn = addr >> 12` and 12-bit offset `off = addr % 4096`, then calls `pg_getpage()`:

```mermaid
flowchart TD
    REQ["pg_getpage(mm, pgn)"] --> CHK{"PTE Present?"}
    CHK -->|"Yes"| HIT["Return FPN = PAGING_FPN(pte)"]
    CHK -->|"No (Swapped)"| TRYRAM["SYSCALL 17: SYSMEM_GET_FREEFP_RAM"]
    TRYRAM -->|"Free RAM Frame"| SWPIN1["SYSCALL 17: SYSMEM_SWP_IN_OP (tgtfpn -> ramfpn)"]
    SWPIN1 --> ENQ1["pte_set_fpn + SYSMEM_PUT_FREEFP_SWP + push head of fifo_pgn"]
    TRYRAM -->|"RAM Full"| VIC["Select oldest tail node in mm->fifo_pgn"]
    VIC --> GETSWP["SYSCALL 17: SYSMEM_GET_FREEFP_SWP -> swpfpn"]
    GETSWP --> SWPOUT["SYSCALL 17: SYSMEM_SWP_OP (vicfpn -> swpfpn)"]
    SWPOUT --> SWPIN2["SYSCALL 17: SYSMEM_SWP_IN_OP (tgtfpn -> vicfpn)"]
    SWPIN2 --> UPD["pte_set_swap(vicpgn) + pte_set_fpn(pgn) + move node to head of fifo_pgn"]
```

All physical frame allocations, deallocations, swap copies, and byte reads/writes in `pg_getpage()`, `pg_getval()`, and `pg_setval()` cross into kernel mode through `_syscall(krnl, caller->pid, 17, &regs)` using PID lookup rather than direct PCB or `MEMPHY` manipulation from user space.

---

## 3. Q4: Combining Segmentation with Paging (Page 17)

### Primary Motivation
Pure segmentation exposes logical program structure (code, heap, stack, variables) with meaningful bounds and permissions, whereas pure paging eliminates external physical memory fragmentation by dividing RAM into fixed-size frames. Combining **logical segmentation (`vm_area_struct` / `vm_rg_struct`)** at the virtual layer with **hierarchical paging (`mm64`)** at the physical mapping layer captures the strengths of both while eliminating each technique's standalone bottlenecks.

### How the Hybrid Approach Resolves Standalone Limitations
1. **Eliminates External Physical Fragmentation (Fixes Pure Segmentation):**
   - In pure segmentation, growing a segment (`sbrk`) or loading a large segment requires a single physically contiguous block of RAM, forcing costly memory compaction or causing allocation failures even when total free RAM is sufficient.
   - With paged segments, `[vm_start, vm_end)` is contiguous *only in virtual address space*; underlying 4 KiB pages map to arbitrary non-contiguous physical frames via `vm_map_ram()`.
2. **Fine-Grained Logical Bounds & Sub-Page Reuse (Fixes Pure Paging):**
   - Pure paging only tracks memory at 4 KiB page granularity, so a 100-byte variable and bounds check cannot be isolated from the remaining 3996 bytes of its page, and freeing small objects cannot easily reuse sub-page holes without user/library metadata.
   - Layering `symrgtbl` (`vm_rg_struct` with exact `[rg_start, rg_end)` and `mode_bit`) and `vm_freerg_list` inside a `vm_area_struct` enforces exact byte-level bounds checking (`region_fits`) and recycles sub-page freed regions (`[0, 300)` split into `[0, 100)` + `[100, 300)`) without extra syscalls or page allocations.
3. **Efficient Swapping & Sparse Page Tables:**
   - Instead of swapping an entire multi-megabyte segment to disk at once, the OS swaps individual 4 KiB pages on demand (`SYSMEM_SWP_OP` / `SYSMEM_SWP_IN_OP`), and allocates 5-level page-table nodes only for active VMA ranges.

---

## 4. Q6: Paging vs. Contiguous Memory Allocation (Page 19)

| Dimension | Paging (`ALLOC` / `vm_map_ram`) | Contiguous Allocation (`KMALLOC` / `MEMPHY_get_contiguous_freefp`) |
| :--- | :--- | :--- |
| **External Fragmentation** | **None:** Any free 4 KiB frame satisfies any virtual page request regardless of physical location. | **High:** Free frames scattered as `{0, 2, 5}` cannot satisfy a 2-page (`8 KiB`) contiguous request even though `12 KiB` is free. |
| **Internal Fragmentation** | Up to `PAGESZ - 1` bytes (`4095` B) on the last page of a VMA (mitigated inside a VMA by `vm_freerg_list` sub-allocations). | Minimal if byte-granularity, or up to `PAGESZ - 1` bytes when frame-aligned (`PAGING64_PAGE_ALIGNSZ`). |
| **Address Translation Speed** | Slower on TLB miss: requires walking 5 page-table levels (`PGD -> P4D -> PUD -> PMD -> PT`) before accessing RAM. | Fast & simple: physical address is a constant offset from base (`first_fpn * 4096 + offset`), ideal for kernel direct-map regions. |
| **Swapping & Growth** | Easy to grow (`sbrk`) and swap individual 4 KiB pages independently between `MEMRAM` and `MEMSWP`. | Difficult to grow in-place if the next physical frame is occupied; swapping requires moving the entire block. |
| **Hardware / DMA Compatibility** | Scatter-gather IOMMU or per-page DMA descriptors are required if a buffer crosses non-contiguous frames. | **Ideal for DMA & Co-Processors:** A single physical bus base address + length transfers multi-page buffers directly over the system bus without scatter-gather. |

---

## 5. Verification

### Running Tests
On Ubuntu/Linux:
```bash
make test-member4
```

On Windows (MinGW64, after `src/syscalltbl.lst` is generated):
```powershell
gcc -std=gnu11 -Wall -Wextra -g -pthread -Iinclude -Isrc tests/member4_test.c src/queue.c src/sched.c src/mm64.c src/mm-memphy.c src/mm-vm.c src/libmem.c src/sys_mem.c src/sys_killall.c src/sys_xxxhandler.c src/sys_listsyscall.c src/syscall.c src/libstd.c -o obj/member4_test.exe
.\obj\member4_test.exe
```

### Coverage Summary
- `test_user_alloc_free_and_multipage_io`: Free-list splitting/reuse and 64-bit cross-page `libwrite`/`libread` + bounds rejection.
- `test_fifo_page_replacement_via_syscall17`: 1-frame RAM + 4-frame SWAP FIFO eviction and swap-in exclusively via `SYSCALL 17`.
- `test_kmalloc_contiguity_isolation_and_m2s_flow`: Contiguous frame selection on fragmented `mram`, canonical `0xff00000000000000` mapping, user `read`/`write` rejection on kernel memory, `copy_from_user`/`copy_to_user` round-trip, and quiet kernel `libfree`.
- `test_multithreaded_libmem_concurrency`: 4-pthread concurrent stress verifying zero data races and 100% physical frame reclamation on `free_pcb_memph()`.
