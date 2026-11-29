# Member 5: Verilator RTL DMA Co-Processor, Bus Addressing & Synchronization

## 1. Verilator RTL DMA (`Vdma_top`) & System Bus Architecture

The Simple OS offloads memory-to-memory copies (`dma_memcpy`) from virtual CPUs to a hardware-simulated **Direct Memory Access (DMA)** co-processor (`Vdma_top`, compiled from SystemVerilog RTL via Verilator in `src/dpi_rtl.cpp`, `src/dma_c_testbench.cpp`, and `src/sysbus.c`).

### Hardware Pinout & Descriptor Programming
When `dpi_rtl_dma_copy(src_phys, dst_phys, length)` drives `Vdma_top`:
- **Reset & Descriptor Setup**: Pulses `rst_n` low then high, asserts `desc_valid = 1` and `ch_enable = 1` (`ch_pause = 0`), and loads:
  - `desc_data_0` (`64`-bit): Physical source bus offset (`src_phys`)
  - `desc_data_1` (`64`-bit): Physical destination bus offset (`dst_phys`)
  - `desc_data_2` (`32`-bit): Byte transfer length (`length`)
- **RTL Finite State Machine (`Vdma_top`)**:
  1. `IDLE (0)` $\rightarrow$ latches `src_addr`, `dst_addr`, and `bytes_remaining` when `ch_enable && !ch_pause && desc_valid`.
  2. `COPY (2)` $\rightarrow$ alternates 32-bit bus reads (`dpi_bank_read32_legacy(src_addr)`) and 32-bit bus writes (`dpi_bank_write32_legacy(dst_addr, wdata)`), advancing `src_addr += 4` and `dst_addr += 4` until `bytes_remaining == 0`.
  3. `DONE (4)` $\rightarrow$ asserts `ch_done = 1`, whose rising edge triggers the SystemVerilog DPI import **`dma_done_callback()`** (interrupt notification to the OS), while dumping signal waveforms to `rtl_trace.vcd`.

### Dual-Side Bus Addressing (`2.0 pts` Architecture)

```mermaid
flowchart LR
    subgraph CPU_SIDE["CPU MMU Side (libmem_dma_memcpy)"]
        VA["Region (src/dst + offset)"] --> WALK["5-Level Page Walk (caller->mm or krnl->mm)"]
        WALK -->|"Swapped"| FAULT["pg_getpage() via SYSCALL 17"]
        WALK -->|"Present"| PA["Bus Offset = FPN * 4096 + PageOffset"]
        FAULT --> PA
    end
    subgraph BUS_SIDE["Co-Processor Bus Side (sysbus.c)"]
        PA --> Q["Async FIFO Queue (dma_async_enqueue)"]
        Q --> RTL["co_processor Thread -> Vdma_top"]
        RTL -->|"32-bit DPI Read/Write"| MASK["Byte-by-Byte Window Filter [dst, dst+len)"]
        MASK -->|"os_bus_read/write_byte"| MRAM["MEMPHY mram->storage (under memphy_lock)"]
    end
```

1. **CPU MMU Side (`src/libmem.c`)**:
   - `libmem_dma_memcpy()` supports transfers across any combination of user (`mode_bit == 1`, `caller->mm`) and kernel (`mode_bit == 0`, `caller->krnl->mm`) regions (such as `dma_memcpy 1 2 0 4` in `m2s`).
   - Splits `[0, size)` at every `4096`-byte (`PAGING64_PAGESZ`) boundary of either `src_vaddr` or `dst_vaddr` so scatter-paged user buffers spanning non-contiguous frames transfer accurately.
   - Faults swapped user pages into `mram` via `pg_getpage()` before computing `phys_addr = fpn * 4096 + page_offset`.
2. **Co-Processor Bus Side (`src/sysbus.c`)**:
   - At boot, `os.c` binds `os.mram` to the system bus via `sysbus_bind_os_ram()`, supplying `MEMPHY_read()` and `MEMPHY_write()` callbacks guarded by `memphy_lock` (while keeping `g_banks[0]` intact for standalone `./dma_testbench`).
   - Because `Vdma_top` always issues 4-byte (`32`-bit) DPI bursts, `dpi_bank_read32_legacy()` and `dpi_bank_write32_legacy()` unpack words **byte-by-byte** (little-endian) and clamp writes to `[dst_offset, dst_offset + length)` via `sysbus_set_xfer_bounds()`, preventing tail-byte overwrites on unaligned lengths (e.g., `1`, `3`, `7` bytes) and out-of-bounds accesses at the end of RAM.

---

## 2. Asynchronous Co-Processor Execution & Memory Fences

Instead of stalling the CPU inside `DMA_MEMCPY` (Programmed/Synchronous I/O), Simple OS implements **true asynchronous offloading** paired with **lazy per-process memory fences**:

1. **Non-Blocking Submission**: `libmem_dma_memcpy()` enqueues physical chunk descriptors via `dma_async_enqueue()` (`g_dma_lock` + `g_dma_req_cond`), increments `g_in_flight_total`, and **returns `0` immediately** so the CPU continues executing subsequent `CALC` instructions or preempts/dispatches other processes concurrently.
2. **Single-Threaded Verilator Worker (`co_processor` in `src/os.c`)**: Because `VerilatedContext` and `VerilatedVcdC` (`rtl_trace.vcd`) are not re-entrant across host threads, only the `co_processor` thread initializes Verilator (`rtl_dma_init_simulation()`), drains descriptors sequentially via `do_dma()`, receives `dma_done_callback()` interrupts, broadcasts `g_dma_done_cond`, and flushes `rtl_trace.vcd` via `rtl_dma_cleanup_simulation()` after all CPUs finish.
3. **Per-Process Completion Fence (`dma_wait_proc(pid)`)**: Before any subsequent CPU memory access or teardown on process `pid` (`__alloc`, `__free`, `__read`, `__write`, `libkmem_copy_from_user`, `libkmem_copy_to_user`, or `free_pcb_memph`), `dma_fence_proc()` checks an `atomic` fast-path (`g_in_flight_total == 0`) and sleeps on `g_dma_done_cond` **only** if `pid` still has an unfinished DMA transfer in flight.

---

## 3. System-Wide Synchronization & Lock Hierarchy

All shared resources across multi-CPU threads, the loader thread, syscalls, and the DMA co-processor are protected by a strict **acyclic lock hierarchy**:

| Shared Resource | Mutex / Primitive | Module | Protected Operations |
| :--- | :--- | :--- | :--- |
| Loaded PCB table | `pcb_cleanup_lock` | `src/os.c` | Recording loaded PCBs and `destroy_pcb()` at exit/shutdown |
| Per-process VMA & `symrgtbl` | `mmvm_lock` | `src/libmem.c` | `alloc`, `free`, `read`, `write`, `kmalloc`, `copy_*`, `dma_memcpy` |
| MLQ ready queues & `running_list` | `queue_lock` | `src/sched.c` | `get_proc`, `put_proc`, `add_proc`, `find_proc_by_pid`, `sys_killall` |
| 5-level page tables (`pgd`..`pt`) | `page_table_lock` | `src/mm64.c` | `walk_page_table`, `vmap_page_range`, `mm64_reclaim_frames`, `print_pgtbl` |
| Async DMA descriptor queue | `g_dma_lock` + condvars | `src/dma_c_testbench.cpp` | `dma_async_enqueue`, `dma_co_processor_loop`, `dma_wait_proc` |
| Physical RAM/SWAP (`storage`, `free_fp_list`) | `memphy_lock` | `src/mm-memphy.c` | `MEMPHY_read/write`, `MEMPHY_get_freefp`, `MEMPHY_get_contiguous_freefp`, DMA bus I/O |

**Deadlock Prevention Rules:**
- `dma_wait_proc(pid)` (`g_dma_lock`) is always called **before** acquiring `mmvm_lock`.
- `page_table_lock` and `memphy_lock` are **never nested** inside each other (`mm64_reclaim_frames` collects FPNs under `page_table_lock`, unlocks, and frees them under `memphy_lock`).
- `__sys_killall` collects purged PCBs under `queue_lock`, unlocks `queue_lock`, and only then reclaims frames/page tables.

---

## 4. Q7: What Happens If Synchronization Is Not Handled? (Page 25)

Without proper locking across Simple OS's concurrent threads (`N` `cpu_routine` threads, `ld_routine`, and `co_processor`), four concrete classes of race conditions corrupt system state and outputs:

### 1. Duplicate Physical Frame Allocation in `KMALLOC` / `ALLOC` (`memphy_lock` & `mmvm_lock` Omitted)
Suppose `os_2_mlq_paging` runs 4 CPUs concurrently, and **PID 1** (on CPU 3) and **PID 4** (on CPU 0) both execute `kmalloc 200 2` (or `alloc 300 0`) at the same time slot without `memphy_lock` / `mmvm_lock`:
- **Timeline**:
  1. CPU 3 reads `mram->free_fp_list` head (`fpn = 0`, `vma->sbrk = 0xff00000000000000`).
  2. Before CPU 3 advances `free_fp_list` or `krnl->mm->mmap->sbrk`, CPU 0 reads the **exact same** `fpn = 0` and `sbrk = 0xff00000000000000`!
  3. Both processes map their kernel regions to physical frame `0` (and double-`free()` the same `framephy_struct` node, causing heap corruption / `SIGABRT`).
- **Observed Symptom**: PID 1's `copy_from_user` or `dma_memcpy` silently overwrites PID 4's kernel buffer in physical frame `0`, and when both processes later execute `free 2`, `fpn = 0` is pushed onto `free_fp_list` **twice**, corrupting all future allocations.

### 2. Asynchronous DMA Use-After-Free & Tear Reads (`dma_wait_proc` / `memphy_lock` Omitted)
In `m2s`, a process executes `dma_memcpy 1 2 0 4` followed by `copy_to_user` or `free 2`:
- **Timeline without DMA fence**:
  1. CPU 0 submits `dma_memcpy 1 2 0 4` to `co_processor` and immediately moves to `free 2` (or process exit `destroy_pcb`).
  2. CPU 0 zeroes and returns kernel frame `fpn = 2` to `free_fp_list`, where CPU 1 immediately allocates `fpn = 2` for another process's user heap!
  3. Meanwhile, `co_processor` clocks `Vdma_top` and calls `dpi_bank_write32_legacy()`, **overwriting CPU 1's newly allocated user variables** over the system bus with stale DMA bytes!
- **Timeline without `memphy_lock` / byte-masking on 32-bit DPI bursts**:
  - If CPU 0 writes byte `offset = 3` via `SYSMEM_IO_WRITE` at the same instant `Vdma_top` executes an unmasked 32-bit write at `offset = 0..3` for a `3`-byte DMA copy, the DMA burst clobbers CPU 0's byte at `offset = 3` (classic read-modify-write bus race).

### 3. MLQ Scheduler Double-Dispatch or Lost Process (`queue_lock` Omitted)
In `os_2_mlq_paging` (4 CPUs):
- If CPU 1 and CPU 2 call `get_mlq_proc()` simultaneously without `queue_lock`, both read `q->proc[0]` (say **PID 2**) before `q->size--` completes.
- **Observed Output Anomaly**: Both CPUs print `Dispatched process 2` in the same time slot, incrementing `proc->pc` concurrently, skipping instructions or executing `free 0` twice, and double-freeing `PID 2` on exit!

### 4. 5-Level Page Table Orphaned Directory Leak (`page_table_lock` Omitted)
- Two threads mapping pages in `krnl->mm` (`walk_page_table(..., create=1)`) both observe `*entry == 0` at `P4D`, both `calloc()` a child `PUD` table, and the second write overwrites `*entry`—permanently leaking 4 KiB of page-table memory and orphaning any PTEs written into the first `PUD` table.

---

## 5. Verification

### Running Tests
On Ubuntu/Linux (with Verilator installed):
```bash
make clean && make all && make dma
make test-sched && make test-mm64 && make test-member3 && make test-member4 && make test-member5
./dma_testbench
./os os_2_singleCPU_mlq_paging
./os os_2_mlq_paging
```

On Windows (MinGW64 `gcc` & `g++`):
```powershell
gcc -std=gnu11 -Wall -Wextra -g -c -Iinclude -Isrc tests/member5_test.c -o obj/t5_main.o
# (or build all objects per Makefile target test-member5 and run .\obj\member5_test.exe)
```

### Coverage Summary
- `test_sysbus_unaligned_bursts_and_edge_safety`: Standalone bank + OS `mram` bus transfers (`1`, `3`, `4`, `7`, `19` bytes and end-of-RAM boundary) proving zero 32-bit tail clobbering and exact `dma_done_callback()` IRQ counts.
- `test_cross_space_multipage_and_swapped_dma`: User $\leftrightarrow$ Kernel `DMA_MEMCPY` across non-contiguous physical frames `{0, 3}` (`5000` bytes) and automatic swap-in of evicted user pages via `SYSCALL 17`.
- `test_true_asynchronous_execution_and_fence`: Proves `libmem_dma_memcpy()` returns immediately while `Vdma_top` is mid-transfer (`dma_has_inflight_proc == 1`) and proves `libread()` blocks on `dma_wait_proc()` until `dma_done_callback()` fires.
- `test_multicpu_concurrent_dma_and_mmu_stress`: 4 CPU threads + 1 `co_processor` thread concurrently executing `alloc`, `write`, `kmalloc`, `dma_memcpy`, `read`, and `free` with zero data races and 100% physical frame reclamation.
