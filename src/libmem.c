/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * System Library
 * Memory Module Library libmem.c
 */

// #ifdef MM_PAGING

#include "string.h"
#include "mm64.h"
#include "syscall.h"
#include "libmem.h"
#include "dma.h"
#include <stdlib.h>
#include <limits.h>
#include <stdio.h>
#include <unistd.h>
#include <pthread.h>

static pthread_mutex_t mmvm_lock = PTHREAD_MUTEX_INITIALIZER;
static libmem_dma_submit_fn g_dma_submit_fn = NULL;
static libmem_dma_wait_fn g_dma_wait_fn = NULL;
void destroy_mm(struct mm_struct *mm);

void libmem_register_dma_ops(libmem_dma_submit_fn submit_fn, libmem_dma_wait_fn wait_fn)
{
  g_dma_submit_fn = submit_fn;
  g_dma_wait_fn = wait_fn;
}

static void dma_fence_proc(struct pcb_t *caller)
{
  if (caller != NULL && g_dma_wait_fn != NULL)
    g_dma_wait_fn(caller->pid);
}

static int free_kernel_region(struct pcb_t *caller, struct vm_rg_struct *region);

static int region_fits(const struct vm_rg_struct *region, int mode, addr_t offset, addr_t size)
{
  if (region == NULL || region->mode_bit != mode || region->rg_start >= region->rg_end)
    return 0;

  addr_t length = region->rg_end - region->rg_start;
  return offset <= length && size <= length - offset;
}

/*enlist_vm_freerg_list - add new rg to freerg_list
 *@mm: memory region
 *@rg_elmt: new region
 *
 */
int enlist_vm_freerg_list(struct mm_struct *mm, struct vm_rg_struct *rg_elmt)
{
  struct vm_rg_struct *rg_node = mm->mmap->vm_freerg_list;

  if (rg_elmt->rg_start >= rg_elmt->rg_end)
    return -1;

  if (rg_node != NULL)
    rg_elmt->rg_next = rg_node;

  /* Enlist the new region */
  mm->mmap->vm_freerg_list = rg_elmt;

  return 0;
}

/*get_symrg_byid - get mem region by region ID
 *@mm: memory region
 *@rgid: region ID act as symbol index of variable
 *
 */
struct vm_rg_struct *get_symrg_byid(struct mm_struct *mm, int rgid)
{
  if (mm == NULL || rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return NULL;

  return &mm->symrgtbl[rgid];
}

/*__alloc - allocate a region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: allocated size
 *@alloc_addr: address of allocated memory region
 *
 */
int __alloc(struct pcb_t *caller, int vmaid, int rgid, addr_t size, addr_t *alloc_addr)
{
  /*Allocate at the toproof */
  if (caller == NULL || caller->mm == NULL)
    return -1;
  dma_fence_proc(caller);
  pthread_mutex_lock(&mmvm_lock);
  struct vm_rg_struct rgnode;
  struct vm_area_struct *cur_vma = get_vma_by_num(caller->mm, vmaid);

  struct vm_rg_struct *currg = get_symrg_byid(caller->mm, rgid);
  if (currg == NULL || cur_vma == NULL || alloc_addr == NULL ||
      size == 0 || size > INT_MAX || currg->rg_start < currg->rg_end)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  if (get_free_vmrg_area(caller, vmaid, (int)size, &rgnode) == 0)
  {
    currg->rg_start = rgnode.rg_start;
    currg->rg_end = rgnode.rg_end;
    currg->vmaid = vmaid;
    currg->mode_bit = 1;
 
    *alloc_addr = rgnode.rg_start;

    pthread_mutex_unlock(&mmvm_lock);
    return 0;
  }

  /* TODO get_free_vmrg_area FAILED handle the region management (Fig.6)*/

  /*Attempt to increate limit to get space */
  addr_t old_sbrk = cur_vma->sbrk;
  addr_t new_end = old_sbrk + size;
  if (new_end < old_sbrk)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  /* TODO INCREASE THE LIMIT
   * SYSCALL 1 sys_memmap
   */
  struct sc_regs regs = {0};
  regs.a1 = SYSMEM_INC_OP;
  regs.a2 = vmaid;
#ifdef MM64
  regs.a3 = size;
#else
  regs.a3 = PAGING_PAGE_ALIGNSZ(size);
#endif  
  int ret = _syscall(caller->krnl, caller->pid, 17, &regs); /* SYSCALL 17 sys_memmap */
  if (ret != 0 || cur_vma->sbrk < new_end || cur_vma->vm_end < new_end)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }
  /*Successful increase limit */
  currg->rg_start = old_sbrk;
  currg->rg_end = new_end;
  currg->vmaid = vmaid;
  currg->mode_bit = 1;

  *alloc_addr = old_sbrk;

  pthread_mutex_unlock(&mmvm_lock);
  return 0;

}

/*__free - remove a region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: allocated size
 *
 */
static int free_region_internal(struct pcb_t *caller, int vmaid, int rgid,
                                int *was_user_region)
{
  if (was_user_region != NULL)
    *was_user_region = 0;

  if (caller == NULL || caller->mm == NULL || rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return -1;

  dma_fence_proc(caller);
  pthread_mutex_lock(&mmvm_lock);
  struct vm_rg_struct *rgnode = get_symrg_byid(caller->mm, rgid);

  if (rgnode == NULL || rgnode->vmaid != vmaid || rgnode->rg_start >= rgnode->rg_end)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }
  if (rgnode->mode_bit == 0)
  {
    int ret = free_kernel_region(caller, rgnode);
    pthread_mutex_unlock(&mmvm_lock);
    return ret;
  }

  if (caller->mm->mmap == NULL)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  struct vm_rg_struct *freerg_node = malloc(sizeof(struct vm_rg_struct));
  if (freerg_node == NULL)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }
  *freerg_node = *rgnode;
  freerg_node->rg_next = NULL;

  /*enlist the obsoleted memory region */
  if (enlist_vm_freerg_list(caller->mm, freerg_node) != 0)
  {
    free(freerg_node);
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  *rgnode = (struct vm_rg_struct){0};
  if (was_user_region != NULL)
    *was_user_region = 1;

  pthread_mutex_unlock(&mmvm_lock);
  return 0;
}

int __free(struct pcb_t *caller, int vmaid, int rgid)
{
  return free_region_internal(caller, vmaid, rgid, NULL);
}

/*liballoc - PAGING-based allocate a region memory
 *@proc:  Process executing the instruction
 *@size: allocated size
 *@reg_index: memory region ID (used to identify variable in symbole table)
 */
int liballoc(struct pcb_t *proc, addr_t size, uint32_t reg_index)
{
  addr_t  addr;
  int val = __alloc(proc, 0, reg_index, size, &addr);
  if (val == -1)
  {
    return -1;
  }
#ifdef IODUMP
  /* TODO dump IO content (if needed) */
#ifdef PAGETBL_DUMP
  print_pgtbl(proc, 0, -1); // print max TBL
#endif
#endif

  /* By default using vmaid = 0 */
  return val;
}

/*libfree - PAGING-based free a region memory
 *@proc: Process executing the instruction
 *@size: allocated size
 *@reg_index: memory region ID (used to identify variable in symbole table)
 */

int libfree(struct pcb_t *proc, uint32_t reg_index)
{
  int was_user_region = 0;
  int val = free_region_internal(proc, 0, reg_index, &was_user_region);
  if (val == -1)
  {
    return -1;
  }
#ifdef IODUMP
  /* TODO dump IO content (if needed) */
#ifdef PAGETBL_DUMP
  if (was_user_region)
    print_pgtbl(proc, 0, -1); // print max TBL only for user-space regions
#endif
#endif
  return 0;
}

static struct pgn_t **victim_page_link(struct mm_struct *mm)
{
  struct pgn_t **link = &mm->fifo_pgn;
  while (*link != NULL && (*link)->pg_next != NULL)
    link = &(*link)->pg_next;
  return link;
}

/*pg_getpage - get the page in ram
 *@mm: memory region
 *@pagenum: PGN
 *@framenum: return FPN
 *@caller: caller
 *
 */
int pg_getpage(struct mm_struct *mm, addr_t pgn, addr_t *fpn, struct pcb_t *caller)
{
  if (caller == NULL || caller->krnl == NULL || mm == NULL || fpn == NULL)
    return -1;

  struct krnl_t *krnl = caller->krnl;
  struct memphy_struct *ram = krnl->mram;
  if (ram == NULL || ram->maxsz < PAGING64_PAGESZ)
    return -1;

  addr_t pte = pte_get_entry(mm, pgn, caller);
  if (PAGING_PAGE_PRESENT(pte))
  {
    *fpn = PAGING_FPN(pte);
    return *fpn < (addr_t)ram->maxsz / PAGING64_PAGESZ ? 0 : -1;
  }
  else
  { /* Page is not online, make it actively living */
    struct memphy_struct *swap = krnl->active_mswp;
    if (mm != caller->mm || !(pte & PAGING_PTE_SWAPPED_MASK) ||
        swap == NULL || swap->maxsz < PAGING64_PAGESZ ||
        PAGING_PTE_SWPTYP(pte) != krnl->active_mswp_id)
      return -1;

    addr_t tgtfpn = PAGING_SWP(pte);
    if (tgtfpn >= (addr_t)swap->maxsz / PAGING64_PAGESZ)
      return -1;

    /* Try reserving a free RAM frame through SYSCALL 17 first */
    struct sc_regs alloc_ram_regs = {0};
    alloc_ram_regs.a1 = SYSMEM_GET_FREEFP_RAM;
    if (_syscall(krnl, caller->pid, 17, &alloc_ram_regs) == 0)
    {
      addr_t ramfpn = alloc_ram_regs.a2;
      struct pgn_t *page = malloc(sizeof(*page));
      struct sc_regs swpin_regs = {.a1 = SYSMEM_SWP_IN_OP, .a2 = tgtfpn, .a3 = ramfpn};
      struct sc_regs put_swp_regs = {.a1 = SYSMEM_PUT_FREEFP_SWP, .a2 = tgtfpn};

      if (page == NULL || ramfpn >= (addr_t)ram->maxsz / PAGING64_PAGESZ ||
          _syscall(krnl, caller->pid, 17, &swpin_regs) != 0 ||
          pte_set_fpn(mm, pgn, ramfpn, caller) != 0 ||
          _syscall(krnl, caller->pid, 17, &put_swp_regs) != 0)
      {
        struct sc_regs put_ram_regs = {.a1 = SYSMEM_PUT_FREEFP_RAM, .a2 = ramfpn};
        pte_set_entry(mm, pgn, pte, caller);
        _syscall(krnl, caller->pid, 17, &put_ram_regs);
        free(page);
        return -1;
      }

      page->pgn = pgn;
      page->pg_next = mm->fifo_pgn;
      mm->fifo_pgn = page;
      *fpn = ramfpn;
      return 0;
    }

    /* Find FIFO victim page */
    struct pgn_t **link = victim_page_link(mm);
    struct pgn_t *victim = *link;
    if (victim == NULL)
      return -1;

    addr_t vicpgn = victim->pgn;
    addr_t vicpte = pte_get_entry(mm, vicpgn, caller);
    addr_t vicfpn = PAGING_FPN(vicpte);
    if (!PAGING_PAGE_PRESENT(vicpte) || vicfpn >= (addr_t)ram->maxsz / PAGING64_PAGESZ)
      return -1;

    /* Reserve a free frame in MEMSWP via SYSCALL 17 */
    struct sc_regs alloc_swp_regs = {.a1 = SYSMEM_GET_FREEFP_SWP};
    if (_syscall(krnl, caller->pid, 17, &alloc_swp_regs) != 0)
      return -1;
    addr_t swpfpn = alloc_swp_regs.a2;

    /* Copy victim frame from MEMRAM to MEMSWP via SYSCALL 17 */
    struct sc_regs swpout_regs = {.a1 = SYSMEM_SWP_OP, .a2 = vicfpn, .a3 = swpfpn};
    if (swpfpn >= (addr_t)swap->maxsz / PAGING64_PAGESZ ||
        _syscall(krnl, caller->pid, 17, &swpout_regs) != 0)
    {
      struct sc_regs free_swp_regs = {.a1 = SYSMEM_PUT_FREEFP_SWP, .a2 = swpfpn};
      _syscall(krnl, caller->pid, 17, &free_swp_regs);
      return -1;
    }

    /* Copy target page from MEMSWP to MEMRAM via SYSCALL 17 & update PTEs */
    struct sc_regs swpin_regs = {.a1 = SYSMEM_SWP_IN_OP, .a2 = tgtfpn, .a3 = vicfpn};
    struct sc_regs put_tgt_swp = {.a1 = SYSMEM_PUT_FREEFP_SWP, .a2 = tgtfpn};
    if (_syscall(krnl, caller->pid, 17, &swpin_regs) != 0 ||
        pte_set_swap(caller, vicpgn, krnl->active_mswp_id, swpfpn) != 0 ||
        pte_set_fpn(mm, pgn, vicfpn, caller) != 0 ||
        _syscall(krnl, caller->pid, 17, &put_tgt_swp) != 0)
    {
      struct sc_regs restore_regs = {.a1 = SYSMEM_SWP_IN_OP, .a2 = swpfpn, .a3 = vicfpn};
      struct sc_regs free_swp_regs = {.a1 = SYSMEM_PUT_FREEFP_SWP, .a2 = swpfpn};
      _syscall(krnl, caller->pid, 17, &restore_regs);
      pte_set_entry(mm, vicpgn, vicpte, caller);
      pte_set_entry(mm, pgn, pte, caller);
      _syscall(krnl, caller->pid, 17, &free_swp_regs);
      return -1;
    }

    *link = NULL;
    victim->pgn = pgn;
    victim->pg_next = mm->fifo_pgn;
    mm->fifo_pgn = victim;
    *fpn = vicfpn;
    return 0;
  }
}

/*pg_getval - read value at given offset
 *@mm: memory region
 *@addr: virtual address to acess
 *@value: value
 *
 */
int pg_getval(struct mm_struct *mm, addr_t addr, BYTE *data, struct pcb_t *caller)
{
  addr_t pgn = addr >> PAGING64_ADDR_PT_SHIFT;
//int off = ...
  addr_t off = addr % PAGING64_PAGESZ;
  addr_t fpn;
  if (pg_getpage(mm, pgn, &fpn, caller) != 0)
    return -1; /* invalid page access */
//int phyaddr = ...

  /* TODO 
   *  MEMPHY_read(caller->krnl->mram, phyaddr, data);
   *  MEMPHY READ 
   *  SYSCALL 17 sys_memmap with SYSMEM_IO_READ
   */
  struct sc_regs regs = {0};
  regs.a1 = SYSMEM_IO_READ;
  regs.a2 = fpn * PAGING64_PAGESZ + off;
  if (_syscall(caller->krnl, caller->pid, 17, &regs) != 0)
    return -1;

  *data = (BYTE)regs.a3;
  return 0;
}

/*pg_setval - write value to given offset
 *@mm: memory region
 *@addr: virtual address to acess
 *@value: value
 *
 */
int pg_setval(struct mm_struct *mm, addr_t addr, BYTE value, struct pcb_t *caller)
{
  addr_t pgn = addr >> PAGING64_ADDR_PT_SHIFT;
//int off = ...
  addr_t off = addr % PAGING64_PAGESZ;
  addr_t fpn;

  /* Get the page to MEMRAM, swap from MEMSWAP if needed */
  if (pg_getpage(mm, pgn, &fpn, caller) != 0)
    return -1; /* invalid page access */

  /* TODO 
   *  MEMPHY_write(caller->krnl->mram, phyaddr, value);
   *  MEMPHY WRITE with SYSMEM_IO_WRITE 
   * SYSCALL 17 sys_memmap
   */
  struct sc_regs regs = {0};
  regs.a1 = SYSMEM_IO_WRITE;
  regs.a2 = fpn * PAGING64_PAGESZ + off;
  regs.a3 = (unsigned char)value;
  return _syscall(caller->krnl, caller->pid, 17, &regs) == 0 ? 0 : -1;
}

/*__read - read value in region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@offset: offset to acess in memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: allocated size
 *
 */
int __read(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE *data)
{
  if (caller == NULL || caller->mm == NULL)
    return -1;
  dma_fence_proc(caller);
  pthread_mutex_lock(&mmvm_lock);
  int ret = __read_user_mem(caller, vmaid, rgid, offset, data);
  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}

/*libread - PAGING-based read a region memory */
int libread(
    struct pcb_t *proc, // Process executing the instruction
    uint32_t source,    // Index of source register
    addr_t offset,    // Source address = [source] + [offset]
    uint32_t* destination)
{
  if (destination == NULL)
    return -1;

  BYTE data;
  int val = __read(proc, 0, source, offset, &data);

  if (val != 0)
    return val;

  *destination = (unsigned char)data;
#ifdef IODUMP
  /* TODO dump IO content (if needed) */
#ifdef PAGETBL_DUMP
  print_pgtbl(proc, 0, -1); // print max TBL
#endif
#endif

  return val;
}

/*__write - write a region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@offset: offset to acess in memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: allocated size
 *
 */
int __write(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE value)
{
  if (caller == NULL || caller->mm == NULL)
    return -1;
  dma_fence_proc(caller);
  pthread_mutex_lock(&mmvm_lock);
  int ret = __write_user_mem(caller, vmaid, rgid, offset, value); /* Invalid memory identify */
  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}

/*libwrite - PAGING-based write a region memory */
int libwrite(
    struct pcb_t *proc,   // Process executing the instruction
    BYTE data,            // Data to be wrttien into memory
    uint32_t destination, // Index of destination register
    addr_t offset)
{
  int val = __write(proc, 0, destination, offset, data);
  if (val == -1)
  {
    return -1;
  }
#ifdef IODUMP
  /* TODO dump IO content (if needed) */
#ifdef PAGETBL_DUMP
  print_pgtbl(proc, 0, -1); // print max TBL
#endif
#endif

  return val;
}


/*libkmem_malloc- alloc region memory in kmem
 *@caller: caller
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: memory size
 */

int libkmem_malloc(struct pcb_t * caller, uint32_t size, uint32_t reg_index)
{
  /* 
   * TODO: provide OS level management
   *       and forward the request to helper
   */
//addr_t  addr;
//int val = ...

  /* 
   * TODO: provide OS kmem allocation validation
   */
  addr_t addr;
  return __kmalloc(caller, 0, reg_index, size, &addr) == 0 ? 0 : -1;
}


/*kmalloc - alloc region memory in kmem
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@size: memory size
 *@alloc_addr: allocated address
 */
addr_t __kmalloc(struct pcb_t *caller, int vmaid, int rgid, addr_t size, addr_t *alloc_addr)
{
  if (caller == NULL || caller->krnl == NULL || caller->mm == NULL ||
      alloc_addr == NULL || size == 0)
    return (addr_t)-1;

  pthread_mutex_lock(&mmvm_lock);
  struct mm_struct *mm = caller->krnl->mm;
  struct memphy_struct *ram = caller->krnl->mram;
  struct vm_rg_struct *region = get_symrg_byid(caller->mm, rgid);
  addr_t result = (addr_t)-1;
  if (mm == NULL || mm == caller->mm || mm->pgd == NULL || mm->mmap == NULL ||
      ram == NULL || ram->storage == NULL || ram->maxsz < PAGING64_PAGESZ ||
      region == NULL || region->rg_start < region->rg_end)
    goto out;

  struct vm_area_struct *vma = mm->mmap;
  if (vma->vm_id != (unsigned long)vmaid)
    goto out;

  addr_t pte_frames = PAGING_FPN((addr_t)-1) + 1;
  addr_t default_kbase = (addr_t)0 - BIT_ULL(PAGING64_CPU_BUS_WIDTH - 1);
  addr_t kernel_start = caller->krnl->kernel_base_addr != 0
                            ? caller->krnl->kernel_base_addr
                            : default_kbase;
  if (kernel_start < default_kbase || kernel_start % PAGING64_PAGESZ != 0)
    goto out;
  addr_t start = vma->sbrk == 0 ? kernel_start : vma->sbrk;
  addr_t span = PAGING64_PAGE_ALIGNSZ(size);
  if (span < size || start < kernel_start || start % PAGING64_PAGESZ != 0 ||
      span > (addr_t)-1 - start)
    goto out;

  addr_t pages = span / PAGING64_PAGESZ;
  if (pages == 0 || pages > (addr_t)INT_MAX)
    goto out;

  addr_t first_fpn = 0;
  if (MEMPHY_get_contiguous_freefp(ram, (int)pages, pte_frames, &first_fpn) != 0)
    goto out;

  addr_t pgn = start >> PAGING64_ADDR_PT_SHIFT;
  addr_t mapped = 0;
  for (; mapped < pages; mapped++)
  {
    if (pte_get_entry(mm, pgn + mapped, caller) != 0 ||
        pte_set_fpn(mm, pgn + mapped, first_fpn + mapped, caller) != 0)
      break;
  }

  if (mapped != pages)
  {
    while (mapped > 0)
      pte_set_entry(mm, pgn + --mapped, 0, caller);
    for (addr_t f = 0; f < pages; f++)
      MEMPHY_free_frame_zeroed(ram, first_fpn + f, PAGING64_PAGESZ);
    goto out;
  }

  if (vma->sbrk == 0)
    vma->vm_start = kernel_start;
  vma->sbrk = vma->vm_end = start + span;
  region->vmaid = vmaid;
  region->mode_bit = 0;
  region->rg_start = start;
  region->rg_end = start + size;
  *alloc_addr = start;
  result = 0;

out:
  pthread_mutex_unlock(&mmvm_lock);
  return result;
}



/*libmem_dma_memcpy - Asynchronous physical-bus DMA memcpy across user/kernel regions
 *@caller: caller PCB
 *@src: source region ID
 *@dst: destination region ID
 *@offset: byte offset within both regions
 *@size: number of bytes to copy
 */
int libmem_dma_memcpy(struct pcb_t *caller, uint32_t src, uint32_t dst, uint32_t offset, uint32_t size)
{
  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL ||
      g_dma_submit_fn == NULL)
    return -1;

  dma_fence_proc(caller);
  pthread_mutex_lock(&mmvm_lock);

  struct vm_rg_struct *src_rg = get_symrg_byid(caller->mm, (int)src);
  struct vm_rg_struct *dst_rg = get_symrg_byid(caller->mm, (int)dst);
  if (src_rg == NULL || dst_rg == NULL ||
      (src_rg->mode_bit != 0 && src_rg->mode_bit != 1) ||
      (dst_rg->mode_bit != 0 && dst_rg->mode_bit != 1) ||
      !region_fits(src_rg, src_rg->mode_bit, (addr_t)offset, (addr_t)size) ||
      !region_fits(dst_rg, dst_rg->mode_bit, (addr_t)offset, (addr_t)size))
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  if (size == 0 || src == dst)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return 0;
  }

  struct mm_struct *src_mm = (src_rg->mode_bit == 1) ? caller->mm : caller->krnl->mm;
  struct mm_struct *dst_mm = (dst_rg->mode_bit == 1) ? caller->mm : caller->krnl->mm;
  if (src_mm == NULL || dst_mm == NULL)
  {
    pthread_mutex_unlock(&mmvm_lock);
    return -1;
  }

  int ret = 0;
  addr_t copied = 0;
  while (copied < (addr_t)size)
  {
    addr_t src_vaddr = src_rg->rg_start + (addr_t)offset + copied;
    addr_t dst_vaddr = dst_rg->rg_start + (addr_t)offset + copied;
    addr_t src_off = src_vaddr % PAGING64_PAGESZ;
    addr_t dst_off = dst_vaddr % PAGING64_PAGESZ;
    addr_t src_rem = PAGING64_PAGESZ - src_off;
    addr_t dst_rem = PAGING64_PAGESZ - dst_off;
    addr_t chunk = (addr_t)size - copied;
    if (src_rem < chunk)
      chunk = src_rem;
    if (dst_rem < chunk)
      chunk = dst_rem;

    addr_t src_pgn = src_vaddr >> PAGING64_ADDR_PT_SHIFT;
    addr_t dst_pgn = dst_vaddr >> PAGING64_ADDR_PT_SHIFT;

    /*
     * If an earlier chunk of this transfer is already in flight and the next
     * chunk needs a page fault (which might evict a resident frame), drain the
     * in-flight chunk outside mmvm_lock (preserving g_dma_lock -> mmvm_lock)
     * and re-validate regions before calling pg_getpage().
     */
    if (copied > 0 &&
        (!PAGING_PAGE_PRESENT(pte_get_entry(src_mm, src_pgn, caller)) ||
         !PAGING_PAGE_PRESENT(pte_get_entry(dst_mm, dst_pgn, caller))))
    {
      pthread_mutex_unlock(&mmvm_lock);
      dma_fence_proc(caller);
      pthread_mutex_lock(&mmvm_lock);

      src_rg = get_symrg_byid(caller->mm, (int)src);
      dst_rg = get_symrg_byid(caller->mm, (int)dst);
      if (src_rg == NULL || dst_rg == NULL ||
          (src_rg->mode_bit != 0 && src_rg->mode_bit != 1) ||
          (dst_rg->mode_bit != 0 && dst_rg->mode_bit != 1) ||
          !region_fits(src_rg, src_rg->mode_bit, (addr_t)offset, (addr_t)size) ||
          !region_fits(dst_rg, dst_rg->mode_bit, (addr_t)offset, (addr_t)size))
      {
        ret = -1;
        break;
      }
      src_mm = (src_rg->mode_bit == 1) ? caller->mm : caller->krnl->mm;
      dst_mm = (dst_rg->mode_bit == 1) ? caller->mm : caller->krnl->mm;
      if (src_mm == NULL || dst_mm == NULL ||
          src_vaddr != src_rg->rg_start + (addr_t)offset + copied ||
          dst_vaddr != dst_rg->rg_start + (addr_t)offset + copied)
      {
        ret = -1;
        break;
      }
    }

    addr_t src_fpn = 0;
    addr_t dst_fpn = 0;
    if (pg_getpage(src_mm, src_pgn, &src_fpn, caller) != 0 ||
        pg_getpage(dst_mm, dst_pgn, &dst_fpn, caller) != 0)
    {
      ret = -1;
      break;
    }

    addr_t check_src_pte = pte_get_entry(src_mm, src_pgn, caller);
    addr_t check_dst_pte = pte_get_entry(dst_mm, dst_pgn, caller);
    if (!PAGING_PAGE_PRESENT(check_src_pte) || PAGING_FPN(check_src_pte) != src_fpn ||
        !PAGING_PAGE_PRESENT(check_dst_pte) || PAGING_FPN(check_dst_pte) != dst_fpn)
    {
      ret = -1;
      break;
    }

    uint64_t src_phys = (uint64_t)src_fpn * PAGING64_PAGESZ + (uint64_t)src_off;
    uint64_t dst_phys = (uint64_t)dst_fpn * PAGING64_PAGESZ + (uint64_t)dst_off;
    if (g_dma_submit_fn(caller, src_phys, dst_phys, (uint64_t)chunk) != 0)
    {
      ret = -1;
      break;
    }

    copied += chunk;
  }

  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}


int libkmem_copy_from_user(struct pcb_t *caller, uint32_t source, uint32_t destination, uint32_t offset, uint32_t size)
{
  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL)
    return -1;
  dma_fence_proc(caller);
  pthread_mutex_lock(&mmvm_lock);
  struct vm_rg_struct *src = get_symrg_byid(caller->mm, source);
  struct vm_rg_struct *dst = get_symrg_byid(caller->mm, destination);
  int ret = -1;
  if (region_fits(src, 1, offset, size) && region_fits(dst, 0, offset, size))
  {
    ret = 0;
    for (addr_t i = 0; i < size; i++)
    {
      BYTE data;
      if (__read_user_mem(caller, src->vmaid, source, (addr_t)offset + i, &data) != 0 ||
          __write_kernel_mem(caller, dst->vmaid, destination, (addr_t)offset + i, data) != 0)
      {
        ret = -1;
        break;
      }
    }
  }
  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}

int libkmem_copy_to_user(struct pcb_t *caller, uint32_t source, uint32_t destination, uint32_t offset, uint32_t size)
{
  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL)
    return -1;
  dma_fence_proc(caller);
  pthread_mutex_lock(&mmvm_lock);
  struct vm_rg_struct *src = get_symrg_byid(caller->mm, source);
  struct vm_rg_struct *dst = get_symrg_byid(caller->mm, destination);
  int ret = -1;
  if (region_fits(src, 0, offset, size) && region_fits(dst, 1, offset, size))
  {
    ret = 0;
    for (addr_t i = 0; i < size; i++)
    {
      BYTE data;
      if (__read_kernel_mem(caller, src->vmaid, source, (addr_t)offset + i, &data) != 0 ||
          __write_user_mem(caller, dst->vmaid, destination, (addr_t)offset + i, data) != 0)
      {
        ret = -1;
        break;
      }
    }
  }
  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}


/*__read_kernel_mem - read value in kernel region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@offset: offset to acess in memory region
 *@value: data value
 */
int __read_kernel_mem(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE *data)
{
  /* TODO: provide OS memory operator for kernel memory region */
  //krnl->krnl_pgd ... or krnl->pgd ... based on kmem implementation strategy
  struct vm_rg_struct *region = get_symrg_byid(caller->mm, rgid);
  if (!region_fits(region, 0, offset, 1) || region->vmaid != vmaid || data == NULL)
    return -1;

  return pg_getval(caller->krnl->mm, region->rg_start + offset, data, caller);
}

/*__write_kernel_mem - write a kernel region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@offset: offset to acess in memory region
 *@value: data value
 */
int __write_kernel_mem(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE value)
{
  /* TODO: provide OS memory operator for kernel memory region */
  //krnl->krnl_pgd ... or krnl->pgd ... based on kmem implementation strategy
  struct vm_rg_struct *region = get_symrg_byid(caller->mm, rgid);
  if (!region_fits(region, 0, offset, 1) || region->vmaid != vmaid)
    return -1;

  return pg_setval(caller->krnl->mm, region->rg_start + offset, value, caller);
}

/*__read_user_mem - read value in user region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@offset: offset to acess in memory region
 *@value: data value
 */
int __read_user_mem(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE *data)
{
  /* TODO: provide OS level management user memory access */
  //krnl->pgd ... or krnl->krnl_pgd  ... based on kmem implementation strategy
  struct vm_rg_struct *region = get_symrg_byid(caller->mm, rgid);
  if (!region_fits(region, 1, offset, 1) || region->vmaid != vmaid || data == NULL)
    return -1;

  return pg_getval(caller->mm, region->rg_start + offset, data, caller);
}


/*__write_user_mem - write a user region memory
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@rgid: memory region ID (used to identify variable in symbole table)
 *@offset: offset to acess in memory region
 *@value: data value
 */
int __write_user_mem(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE value)
{
  /* TODO: provide OS level management user memory access */
  //krnl->pgd ... or krnl->krnl_pgd  ... based on kmem implementation strategy
  struct vm_rg_struct *region = get_symrg_byid(caller->mm, rgid);
  if (!region_fits(region, 1, offset, 1) || region->vmaid != vmaid)
    return -1;

  return pg_setval(caller->mm, region->rg_start + offset, value, caller);
}


static int free_kernel_region(struct pcb_t *caller, struct vm_rg_struct *region)
{
  struct mm_struct *mm = caller->krnl->mm;
  struct memphy_struct *ram = caller->krnl->mram;
  if (mm == NULL || ram == NULL || ram->storage == NULL || ram->maxsz < PAGING64_PAGESZ)
    return -1;

  addr_t pgn = region->rg_start >> PAGING64_ADDR_PT_SHIFT;
  addr_t last = (region->rg_end - 1) >> PAGING64_ADDR_PT_SHIFT;
  for (; pgn <= last; pgn++)
  {
    addr_t pte = pte_get_entry(mm, pgn, caller);
    if (pte == 0)
      continue;
    addr_t fpn = PAGING_FPN(pte);
    if (!PAGING_PAGE_PRESENT(pte) || fpn >= (addr_t)ram->maxsz / PAGING64_PAGESZ ||
        pte_set_entry(mm, pgn, 0, caller) != 0)
      return -1;
    if (MEMPHY_free_frame_zeroed(ram, fpn, PAGING64_PAGESZ) != 0)
    {
      pte_set_entry(mm, pgn, pte, caller);
      return -1;
    }
  }
  *region = (struct vm_rg_struct){0};
  return 0;
}

/*free_pcb_memphy - collect all memphy of pcb
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@incpgnum: number of page
 */
int free_pcb_memph(struct pcb_t *caller)
{
  if (caller == NULL || caller->krnl == NULL || caller->mm == NULL)
    return -1;

  dma_fence_proc(caller);
  pthread_mutex_lock(&mmvm_lock);
  struct mm_struct *mm = caller->mm;
  int ret = 0;
  for (int rgid = 0; rgid < PAGING_MAX_SYMTBL_SZ && ret == 0; rgid++)
  {
    struct vm_rg_struct *region = &mm->symrgtbl[rgid];
    if (region_fits(region, 0, 0, 1))
      ret = free_kernel_region(caller, region);
  }

  if (ret == 0 && mm->pgd != NULL)
    ret = mm64_reclaim_frames(mm, caller->krnl);
  if (ret == 0)
    destroy_mm(mm);
  pthread_mutex_unlock(&mmvm_lock);
  return ret;
}


/*find_victim_page - find victim page
 *@caller: caller
 *@pgn: return page number
 *
 */
int find_victim_page(struct mm_struct *mm, addr_t *retpgn)
{
  /* TODO: Implement the theorical mechanism to find the victim page */
  struct pgn_t **link = victim_page_link(mm);
  struct pgn_t *pg = *link;
  if (pg == NULL)
    return -1;

  *retpgn = pg->pgn;
  *link = NULL;
  free(pg);
  return 0;
}

/*get_free_vmrg_area - get a free vm region
 *@caller: caller
 *@vmaid: ID vm area to alloc memory region
 *@size: allocated size
 *
 */
int get_free_vmrg_area(struct pcb_t *caller, int vmaid, int size, struct vm_rg_struct *newrg)
{
  struct vm_area_struct *cur_vma = get_vma_by_num(caller->mm, vmaid);

  struct vm_rg_struct *rgit = cur_vma->vm_freerg_list;

  if (rgit == NULL)
    return -1;

  /* Probe unintialized newrg */
  newrg->rg_start = newrg->rg_end = (addr_t)-1;

  /* Traverse on list of free vm region to find a fit space */
  while (rgit != NULL)
  {
    if (rgit->rg_start <= rgit->rg_end && (addr_t)size <= rgit->rg_end - rgit->rg_start)
    { /* Current region has enough space */
      newrg->rg_start = rgit->rg_start;
      newrg->rg_end = rgit->rg_start + size;

      /* Update left space in chosen region */
      if (rgit->rg_start + size < rgit->rg_end)
      {
        rgit->rg_start = rgit->rg_start + size;
      }
      else
      { /*Use up all space, remove current node */
        /*Clone next rg node */
        struct vm_rg_struct *nextrg = rgit->rg_next;

        /*Cloning */
        if (nextrg != NULL)
        {
          rgit->rg_start = nextrg->rg_start;
          rgit->rg_end = nextrg->rg_end;

          rgit->rg_next = nextrg->rg_next;

          free(nextrg);
        }
        else
        {                                /*End of free list */
          rgit->rg_start = rgit->rg_end; // dummy, size 0 region
          rgit->rg_next = NULL;
        }
      }
      break;
    }
    else
    {
      rgit = rgit->rg_next; // Traverse next rg
    }
  }

  if (newrg->rg_start == (addr_t)-1) // new region not found
    return -1;

  return 0;
}

// #endif
