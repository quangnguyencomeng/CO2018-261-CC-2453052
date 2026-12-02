#include "common.h"
#include "libmem.h"
#include "mm64.h"
#include "queue.h"
#include "sched.h"
#include "syscall.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void cleanup_memphy(struct memphy_struct *mp)
{
   struct framephy_struct *it = mp->free_fp_list;
   while (it != NULL)
   {
      struct framephy_struct *next = it->fp_next;
      free(it);
      it = next;
   }
   mp->free_fp_list = NULL;
   free(mp->storage);
   mp->storage = NULL;
   mp->maxsz = 0;
}

static int count_free_frames(const struct memphy_struct *mp)
{
   int count = 0;
   for (const struct framephy_struct *it = mp->free_fp_list; it != NULL; it = it->fp_next)
      count++;
   return count;
}

static void test_user_alloc_free_and_multipage_io(void)
{
   struct memphy_struct mram, mswp;
   assert(init_memphy(&mram, 8 * PAGING64_PAGESZ, 1) == 0);
   assert(init_memphy(&mswp, 8 * PAGING64_PAGESZ, 1) == 0);

   struct mm_struct krnl_mm;
   assert(init_mm(&krnl_mm, NULL) == 0);

   struct krnl_t krnl = {0};
   krnl.mm = &krnl_mm;
   krnl.mram = &mram;
   krnl.active_mswp = &mswp;
   krnl.active_mswp_id = 0;
   init_scheduler();

   struct pcb_t p1 = {0};
   struct mm_struct mm1;
   assert(init_mm(&mm1, &p1) == 0);
   p1.pid = 1;
   p1.prio = 1;
   p1.mm = &mm1;
   p1.krnl = &krnl;

   assert(add_proc(&p1) == SCHED_ADD_OK);
   assert(get_proc() == &p1);

   /* 1) Region reuse and splitting without extra sbrk expansion */
   assert(liballoc(&p1, 300, 0) == 0);
   assert(mm1.symrgtbl[0].rg_start == 0 && mm1.symrgtbl[0].rg_end == 300);
   assert(mm1.symrgtbl[0].mode_bit == 1);
   assert(count_free_frames(&mram) == 7);

   assert(liballoc(&p1, 100, 1) == 0);
   assert(mm1.symrgtbl[1].rg_start == 300 && mm1.symrgtbl[1].rg_end == 400);
   assert(count_free_frames(&mram) == 7);

   assert(libfree(&p1, 0) == 0);
   assert(mm1.symrgtbl[0].rg_start == 0 && mm1.symrgtbl[0].rg_end == 0);

   assert(liballoc(&p1, 100, 2) == 0);
   assert(mm1.symrgtbl[2].rg_start == 0 && mm1.symrgtbl[2].rg_end == 100);
   assert(count_free_frames(&mram) == 7);

   /* 2) Multi-page 64-bit user read/write across 4KB boundary */
   assert(liballoc(&p1, 5000, 3) == 0);
   uint32_t out = 0;
   assert(libwrite(&p1, (BYTE)'A', 3, 255) == 0);
   assert(libwrite(&p1, (BYTE)'B', 3, 256) == 0);
   assert(libwrite(&p1, (BYTE)'C', 3, 4095) == 0);
   assert(libwrite(&p1, (BYTE)'D', 3, 4096) == 0);
   assert(libwrite(&p1, (BYTE)-1, 3, 4999) == 0);
   assert(libwrite(&p1, (BYTE)'X', 3, 5000) == -1); /* Out of bounds */

   assert(libread(&p1, 3, 255, &out) == 0 && out == 'A');
   assert(libread(&p1, 3, 256, &out) == 0 && out == 'B');
   assert(libread(&p1, 3, 4095, &out) == 0 && out == 'C');
   assert(libread(&p1, 3, 4096, &out) == 0 && out == 'D');
   assert(libread(&p1, 3, 4999, &out) == 0 && out == 255U);
   assert(libread(&p1, 3, 5000, &out) == -1);

   remove_proc_from_running_list(&p1);
   assert(free_pcb_memph(&p1) == 0);
   assert(count_free_frames(&mram) == 8);
   assert(count_free_frames(&mswp) == 8);

   destroy_mm(&krnl_mm);
   finish_scheduler();
   cleanup_memphy(&mram);
   cleanup_memphy(&mswp);
   printf("[PASS] test_user_alloc_free_and_multipage_io\n");
}

static void test_fifo_page_replacement_via_syscall17(void)
{
   /* 1 physical RAM frame + 4 SWAP frames */
   struct memphy_struct mram, mswp;
   assert(init_memphy(&mram, 1 * PAGING64_PAGESZ, 1) == 0);
   assert(init_memphy(&mswp, 4 * PAGING64_PAGESZ, 1) == 0);

   struct mm_struct krnl_mm;
   assert(init_mm(&krnl_mm, NULL) == 0);

   struct krnl_t krnl = {0};
   krnl.mm = &krnl_mm;
   krnl.mram = &mram;
   krnl.active_mswp = &mswp;
   krnl.active_mswp_id = 0;
   init_scheduler();

   struct pcb_t p1 = {0};
   struct mm_struct mm1;
   assert(init_mm(&mm1, &p1) == 0);
   p1.pid = 1;
   p1.prio = 0;
   p1.mm = &mm1;
   p1.krnl = &krnl;

   assert(add_proc(&p1) == SCHED_ADD_OK);
   assert(get_proc() == &p1);

   /* Allocate page 0 (consumes the sole RAM frame 0) and write markers */
   assert(liballoc(&p1, PAGING64_PAGESZ, 0) == 0);
   assert(libwrite(&p1, (BYTE)'P', 0, 10) == 0);
   assert(libwrite(&p1, (BYTE)'Q', 0, 4090) == 0);
   assert(count_free_frames(&mram) == 0);

   /*
    * Evict page 0 to swap slot 0 to free the sole RAM frame so page 1 can
    * be allocated, leaving page 0 in SWAP and page 1 in RAM.
    */
   addr_t vicpgn = 999;
   assert(find_victim_page(&mm1, &vicpgn) == 0 && vicpgn == 0);
   addr_t pte0 = pte_get_entry(&mm1, 0, &p1);
   addr_t fpn0 = PAGING_FPN(pte0);
   addr_t swpfpn0 = 0;
   assert(MEMPHY_get_freefp(&mswp, &swpfpn0) == 0);
   assert(libsyscall(&p1, 17, SYSMEM_SWP_OP, fpn0, swpfpn0) == 0);
   assert(pte_set_swap(&p1, 0, 0, swpfpn0) == 0);
   assert(MEMPHY_free_frame_zeroed(&mram, fpn0, PAGING64_PAGESZ) == 0);

   /* Allocate page 1 into the freed RAM frame and write marker */
   assert(liballoc(&p1, PAGING64_PAGESZ, 1) == 0);
   assert(libwrite(&p1, (BYTE)'R', 1, 25) == 0);
   assert(count_free_frames(&mram) == 0);
   assert(count_free_frames(&mswp) == 3);

   /*
    * Fault on page 0 while RAM has 0 free frames -> evicts victim page 1 to SWAP
    * and swaps page 0 back into RAM via SYSCALL 17!
    */
   uint32_t val = 0;
   assert(libread(&p1, 0, 10, &val) == 0 && val == 'P');
   assert(libread(&p1, 0, 4090, &val) == 0 && val == 'Q');
   assert(PAGING_PAGE_PRESENT(pte_get_entry(&mm1, 0, &p1)));
   assert(pte_get_entry(&mm1, 1, &p1) & PAGING_PTE_SWAPPED_MASK);

   /* Fault back on page 1 -> evicts page 0 to SWAP and restores page 1 */
   assert(libread(&p1, 1, 25, &val) == 0 && val == 'R');
   assert(PAGING_PAGE_PRESENT(pte_get_entry(&mm1, 1, &p1)));
   assert(pte_get_entry(&mm1, 0, &p1) & PAGING_PTE_SWAPPED_MASK);

   remove_proc_from_running_list(&p1);
   assert(free_pcb_memph(&p1) == 0);
   assert(count_free_frames(&mram) == 1);
   assert(count_free_frames(&mswp) == 4);

   destroy_mm(&krnl_mm);
   finish_scheduler();
   cleanup_memphy(&mram);
   cleanup_memphy(&mswp);
   printf("[PASS] test_fifo_page_replacement_via_syscall17\n");
}

static void test_kmalloc_contiguity_isolation_and_m2s_flow(void)
{
   struct memphy_struct mram, mswp;
   assert(init_memphy(&mram, 6 * PAGING64_PAGESZ, 1) == 0);
   assert(init_memphy(&mswp, 4 * PAGING64_PAGESZ, 1) == 0);

   struct mm_struct krnl_mm;
   assert(init_mm(&krnl_mm, NULL) == 0);

   struct krnl_t krnl = {0};
   krnl.mm = &krnl_mm;
   krnl.mram = &mram;
   krnl.active_mswp = &mswp;
   krnl.active_mswp_id = 0;
   init_scheduler();

   /* Fragment free_fp_list: pop {0, 1, 2, 3, 4}, return {0, 2, 3} -> free set is {0, 2, 3, 5} */
   addr_t f[5];
   for (int i = 0; i < 5; i++)
      assert(MEMPHY_get_freefp(&mram, &f[i]) == 0);
   assert(MEMPHY_put_freefp(&mram, f[3]) == 0);
   assert(MEMPHY_put_freefp(&mram, f[2]) == 0);
   assert(MEMPHY_put_freefp(&mram, f[0]) == 0);
   assert(count_free_frames(&mram) == 4);

   struct pcb_t p1 = {0};
   struct mm_struct mm1;
   assert(init_mm(&mm1, &p1) == 0);
   p1.pid = 1;
   p1.prio = 2;
   p1.mm = &mm1;
   p1.krnl = &krnl;

   assert(add_proc(&p1) == SCHED_ADD_OK);
   assert(get_proc() == &p1);

   /* 2-page kmalloc(5000) must pick the only contiguous pair {2, 3} */
   assert(libkmem_malloc(&p1, 5000, 2) == 0);
   assert(mm1.symrgtbl[2].mode_bit == 0);
   assert(mm1.symrgtbl[2].rg_start == UINT64_C(0xff00000000000000));
   addr_t kpgn = mm1.symrgtbl[2].rg_start >> PAGING64_ADDR_PT_SHIFT;
   assert(PAGING_FPN(pte_get_entry(&krnl_mm, kpgn + 0, &p1)) == 2);
   assert(PAGING_FPN(pte_get_entry(&krnl_mm, kpgn + 1, &p1)) == 3);

   /* User READ/WRITE on kernel region 2 must be rejected (-1) */
   uint32_t leaked = 0;
   assert(libwrite(&p1, 42, 2, 0) == -1);
   assert(libread(&p1, 2, 0, &leaked) == -1);

   /* Allocate user region 1 (gets frame 0), write "OS!", copy_from_user -> copy_to_user */
   assert(liballoc(&p1, 100, 1) == 0);
   assert(libwrite(&p1, 'O', 1, 0) == 0);
   assert(libwrite(&p1, 'S', 1, 1) == 0);
   assert(libwrite(&p1, '!', 1, 2) == 0);

   /* Invalid copy edge cases from m2s */
   assert(libkmem_copy_from_user(&p1, 1, 4, 0, 3) == -1); /* unallocated kernel dst */
   assert(libkmem_copy_from_user(&p1, 2, 2, 0, 3) == -1); /* kernel as user src */
   assert(libkmem_copy_from_user(&p1, 1, 2, 99, 3) == -1); /* out of bounds */
   assert(libkmem_copy_to_user(&p1, 3, 1, 0, 3) == -1);   /* unallocated kernel src */

   /* Valid user -> kernel -> user round-trip */
   assert(libkmem_copy_from_user(&p1, 1, 2, 0, 3) == 0);
   assert(liballoc(&p1, 100, 3) == 0);
   assert(libkmem_copy_to_user(&p1, 2, 3, 0, 3) == 0);

   uint32_t c0 = 0, c1 = 0, c2 = 0;
   assert(libread(&p1, 3, 0, &c0) == 0 && c0 == 'O');
   assert(libread(&p1, 3, 1, &c1) == 0 && c1 == 'S');
   assert(libread(&p1, 3, 2, &c2) == 0 && c2 == '!');

   /* Freeing kernel region 2 reclaims both frames {2, 3} immediately */
   int before_free = count_free_frames(&mram);
   assert(libfree(&p1, 2) == 0);
   assert(count_free_frames(&mram) == before_free + 2);
   assert(pte_get_entry(&krnl_mm, kpgn + 0, &p1) == 0);
   assert(pte_get_entry(&krnl_mm, kpgn + 1, &p1) == 0);

   /* Return manually reserved frames {1, 4} and teardown process */
   assert(MEMPHY_put_freefp(&mram, f[1]) == 0);
   assert(MEMPHY_put_freefp(&mram, f[4]) == 0);

   remove_proc_from_running_list(&p1);
   assert(free_pcb_memph(&p1) == 0);
   assert(count_free_frames(&mram) == 6);

   destroy_mm(&krnl_mm);
   finish_scheduler();
   cleanup_memphy(&mram);
   cleanup_memphy(&mswp);
   printf("[PASS] test_kmalloc_contiguity_isolation_and_m2s_flow\n");
}

struct mt_worker_ctx
{
   struct pcb_t *proc;
   BYTE tag;
};

static void *mt_libmem_worker(void *arg)
{
   struct mt_worker_ctx *ctx = (struct mt_worker_ctx *)arg;
   struct pcb_t *p = ctx->proc;

   for (int iter = 0; iter < 40; iter++)
   {
      assert(liballoc(p, 256, 0) == 0);
      assert(liballoc(p, 256, 1) == 0);
      assert(libkmem_malloc(p, 256, 2) == 0);

      BYTE val = (BYTE)(ctx->tag + (iter & 0x0F));
      assert(libwrite(p, val, 0, 7) == 0);
      assert(libkmem_copy_from_user(p, 0, 2, 0, 16) == 0);
      assert(libkmem_copy_to_user(p, 2, 1, 0, 16) == 0);

      uint32_t out = 0;
      assert(libread(p, 1, 7, &out) == 0 && (BYTE)out == val);

      assert(libfree(p, 2) == 0);
      assert(libfree(p, 1) == 0);
      assert(libfree(p, 0) == 0);
   }
   return NULL;
}

static void test_multithreaded_libmem_concurrency(void)
{
   struct memphy_struct mram, mswp;
   assert(init_memphy(&mram, 32 * PAGING64_PAGESZ, 1) == 0);
   assert(init_memphy(&mswp, 16 * PAGING64_PAGESZ, 1) == 0);

   struct mm_struct krnl_mm;
   assert(init_mm(&krnl_mm, NULL) == 0);

   struct krnl_t krnl = {0};
   krnl.mm = &krnl_mm;
   krnl.mram = &mram;
   krnl.active_mswp = &mswp;
   krnl.active_mswp_id = 0;
   init_scheduler();

   struct pcb_t procs[4] = {0};
   struct mm_struct mms[4];
   struct mt_worker_ctx ctxs[4];
   pthread_t th[4];

   /* Redirect stdout chatter from PAGETBL_DUMP during stress loop not needed; fast 40x4 runs */
   for (int i = 0; i < 4; i++)
   {
      assert(init_mm(&mms[i], &procs[i]) == 0);
      procs[i].pid = (uint32_t)(i + 1);
      procs[i].prio = (uint32_t)i;
      procs[i].mm = &mms[i];
      procs[i].krnl = &krnl;
      assert(add_proc(&procs[i]) == SCHED_ADD_OK);
      assert(get_proc() == &procs[i]);
      ctxs[i].proc = &procs[i];
      ctxs[i].tag = (BYTE)(0x20 + i * 16);
   }

   for (int i = 0; i < 4; i++)
      assert(pthread_create(&th[i], NULL, mt_libmem_worker, &ctxs[i]) == 0);
   for (int i = 0; i < 4; i++)
      assert(pthread_join(th[i], NULL) == 0);

   for (int i = 0; i < 4; i++)
   {
      remove_proc_from_running_list(&procs[i]);
      assert(free_pcb_memph(&procs[i]) == 0);
   }

   assert(count_free_frames(&mram) == 32);
   assert(count_free_frames(&mswp) == 16);

   destroy_mm(&krnl_mm);
   finish_scheduler();
   cleanup_memphy(&mram);
   cleanup_memphy(&mswp);
   printf("[PASS] test_multithreaded_libmem_concurrency\n");
}

static void test_custom_kernel_base_addr(void)
{
   struct memphy_struct mram, mswp;
   assert(init_memphy(&mram, 4 * PAGING64_PAGESZ, 1) == 0);
   assert(init_memphy(&mswp, 4 * PAGING64_PAGESZ, 1) == 0);

   struct mm_struct krnl_mm;
   assert(init_mm(&krnl_mm, NULL) == 0);

   struct krnl_t krnl = {0};
   krnl.mm = &krnl_mm;
   krnl.mram = &mram;
   krnl.active_mswp = &mswp;
   init_scheduler();

   struct pcb_t p1 = {0};
   struct mm_struct mm1;
   assert(init_mm(&mm1, &p1) == 0);
   p1.pid = 1;
   p1.prio = 0;
   p1.mm = &mm1;
   p1.krnl = &krnl;
   assert(add_proc(&p1) == SCHED_ADD_OK);
   assert(get_proc() == &p1);

   /* Reject lower-half or unaligned kernel_base_addr */
   krnl.kernel_base_addr = 0x1000ULL;
   assert(libkmem_malloc(&p1, 128, 0) == -1);
   krnl.kernel_base_addr = UINT64_C(0xff11000000000001);
   assert(libkmem_malloc(&p1, 128, 0) == -1);

   /* Accept valid upper-canonical aligned KERNEL_BASE_ADDR (PDF p. 21 & p. 29) */
   krnl.kernel_base_addr = UINT64_C(0xff11000000000000);
   assert(libkmem_malloc(&p1, 200, 0) == 0);
   assert(mm1.symrgtbl[0].rg_start == UINT64_C(0xff11000000000000));
   assert(mm1.symrgtbl[0].rg_end == UINT64_C(0xff11000000000000) + 200);
   assert(libfree(&p1, 0) == 0);

   remove_proc_from_running_list(&p1);
   assert(free_pcb_memph(&p1) == 0);
   assert(count_free_frames(&mram) == 4);

   destroy_mm(&krnl_mm);
   finish_scheduler();
   cleanup_memphy(&mram);
   cleanup_memphy(&mswp);
   printf("[PASS] test_custom_kernel_base_addr\n");
}

int main(void)
{
   test_user_alloc_free_and_multipage_io();
   test_fifo_page_replacement_via_syscall17();
   test_kmalloc_contiguity_isolation_and_m2s_flow();
   test_multithreaded_libmem_concurrency();
   test_custom_kernel_base_addr();
   printf("PASS: Member 4 user/kernel memory, SYSCALL-17 swap, contiguous kmalloc, isolation, and concurrency\n");
   return 0;
}
