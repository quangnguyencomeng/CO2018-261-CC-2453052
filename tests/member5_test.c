#include "common.h"
#include "dma.h"
#include "dpi_rtl.h"
#include "libmem.h"
#include "mm64.h"
#include "queue.h"
#include "sched.h"
#include "sysbus.h"
#include "syscall.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Cycle-faithful 32-bit burst RTL bus model matching Vdma_top's exact DPI protocol:
 * reads 4 bytes via dpi_bank_read32_legacy(), writes 4 bytes via
 * dpi_bank_write32_legacy(), performs readback dpi_bank_read32_legacy(),
 * advances src/dst by +4 until bytes_remaining == 0, and fires dma_done_callback().
 */
static pthread_mutex_t g_rtl_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rtl_gate_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_rtl_entered_cond = PTHREAD_COND_INITIALIZER;
static int g_rtl_hold_gate = 0;
static int g_rtl_inside_xfer = 0;
static int g_rtl_initialized = 0;

int rtl_dma_init_simulation(void)
{
   g_rtl_initialized = 1;
   return 0;
}

void rtl_dma_cleanup_simulation(void)
{
   g_rtl_initialized = 0;
}

int dpi_rtl_dma_is_available(void)
{
   return g_rtl_initialized;
}

int dpi_rtl_dma_copy(uint64_t src_offset, uint64_t dst_offset, uint64_t length)
{
   if (!g_rtl_initialized)
      return -1;

   pthread_mutex_lock(&g_rtl_gate_lock);
   g_rtl_inside_xfer = 1;
   pthread_cond_broadcast(&g_rtl_entered_cond);
   while (g_rtl_hold_gate)
      pthread_cond_wait(&g_rtl_gate_cond, &g_rtl_gate_lock);
   pthread_mutex_unlock(&g_rtl_gate_lock);

   uint64_t cur_src = src_offset;
   uint64_t cur_dst = dst_offset;
   uint64_t rem = length;

   while (rem > 0)
   {
      int word = dpi_bank_read32_legacy((long long)cur_src);
      if (dpi_bank_write32_legacy((long long)cur_dst, word) != 0)
         return -1;
      (void)dpi_bank_read32_legacy((long long)cur_dst);

      cur_src += 4ULL;
      cur_dst += 4ULL;
      rem = (rem <= 4ULL) ? 0ULL : (rem - 4ULL);
   }

   dma_done_callback();

   pthread_mutex_lock(&g_rtl_gate_lock);
   g_rtl_inside_xfer = 0;
   pthread_mutex_unlock(&g_rtl_gate_lock);
   return 0;
}

static int test_bus_read_byte(void *ctx, uint64_t addr, uint8_t *val)
{
   BYTE raw = 0;
   if (MEMPHY_read((struct memphy_struct *)ctx, (addr_t)addr, &raw) != 0)
      return -1;
   *val = (uint8_t)raw;
   return 0;
}

static int test_bus_write_byte(void *ctx, uint64_t addr, uint8_t val)
{
   return MEMPHY_write((struct memphy_struct *)ctx, (addr_t)addr, (BYTE)val);
}

static void *coproc_thread_fn(void *arg)
{
   (void)arg;
   assert(rtl_dma_init_simulation() == 0);
   dma_co_processor_loop();
   rtl_dma_cleanup_simulation();
   return NULL;
}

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

static void test_sysbus_unaligned_bursts_and_edge_safety(void)
{
   /* 1) Standalone memory bank mode */
   assert(rtl_dma_init_simulation() == 0);
   dma_reset_state();
   assert(memory_bank_init(4096) != MEMORY_BANK_INVALID);
   uint8_t *bank = (uint8_t *)memory_bank_get_ptr(0);
   assert(bank != NULL);
   memset(bank, 0xAA, 4096);
   for (int i = 0; i < 32; i++)
      bank[100 + i] = (uint8_t)(0x10 + i);

   /* Unaligned 7-byte transfer in standalone mode (note DMA_MAIN==0 preserves src) */
   assert(do_dma(NULL, 100, 500, 7) == 0);
   assert(bank[499] == 0xAA);
   for (int i = 0; i < 7; i++)
      assert(bank[500 + i] == (uint8_t)(0x10 + i));
   assert(bank[507] == 0xAA); /* Not clobbered by 8th byte of 2nd 32-bit burst! */
   memory_bank_cleanup();

   /* 2) OS physical RAM mode including exact end-of-RAM 3-byte transfer */
   struct memphy_struct mram;
   assert(init_memphy(&mram, PAGING64_PAGESZ, 1) == 0);
   sysbus_bind_os_ram((uint8_t *)mram.storage, (size_t)mram.maxsz,
                      &mram, test_bus_read_byte, test_bus_write_byte);

   memset(mram.storage, 0x5A, (size_t)mram.maxsz);
   const size_t lengths[] = {1, 3, 4, 7, 19};
   for (size_t t = 0; t < sizeof(lengths) / sizeof(lengths[0]); t++)
   {
      size_t len = lengths[t];
      uint64_t src_off = 64 + t * 64;
      uint64_t dst_off = 1024 + t * 64;
      for (size_t i = 0; i < len; i++)
         mram.storage[src_off + i] = (BYTE)(0x30 + t * 10 + i);

      uint64_t irqs_before = dma_get_completed_irqs();
      assert(do_dma(NULL, src_off, dst_off, len) == 0);
      assert(dma_get_completed_irqs() == irqs_before + 1);

      assert((uint8_t)mram.storage[dst_off - 1] == 0x5A);
      for (size_t i = 0; i < len; i++)
         assert((uint8_t)mram.storage[dst_off + i] == (uint8_t)(0x30 + t * 10 + i));
      assert((uint8_t)mram.storage[dst_off + len] == 0x5A);
   }

   /* Exact end-of-RAM 3-byte transfer at offset 4093..4095 */
   mram.storage[0] = (BYTE)0xDE;
   mram.storage[1] = (BYTE)0xAD;
   mram.storage[2] = (BYTE)0xBE;
   assert(do_dma(NULL, 0, PAGING64_PAGESZ - 3, 3) == 0);
   assert((uint8_t)mram.storage[PAGING64_PAGESZ - 4] == 0x5A);
   assert((uint8_t)mram.storage[PAGING64_PAGESZ - 3] == 0xDE);
   assert((uint8_t)mram.storage[PAGING64_PAGESZ - 2] == 0xAD);
   assert((uint8_t)mram.storage[PAGING64_PAGESZ - 1] == 0xBE);

   /* Out-of-bounds DMA rejected cleanly */
   assert(do_dma(NULL, 0, PAGING64_PAGESZ - 2, 4) == -1);

   sysbus_unbind_os_ram();
   rtl_dma_cleanup_simulation();
   cleanup_memphy(&mram);
   printf("[PASS] test_sysbus_unaligned_bursts_and_edge_safety\n");
}

static void test_cross_space_multipage_and_swapped_dma(void)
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
   dma_reset_state();
   sysbus_bind_os_ram((uint8_t *)mram.storage, (size_t)mram.maxsz,
                      &mram, test_bus_read_byte, test_bus_write_byte);
   libmem_register_dma_ops(dma_async_enqueue, dma_wait_proc);

   pthread_t coproc;
   assert(pthread_create(&coproc, NULL, coproc_thread_fn, NULL) == 0);

   struct pcb_t p1 = {0};
   struct mm_struct mm1;
   assert(init_mm(&mm1, &p1) == 0);
   p1.pid = 1;
   p1.prio = 1;
   p1.mm = &mm1;
   p1.krnl = &krnl;
   assert(add_proc(&p1) == SCHED_ADD_OK);
   assert(get_proc() == &p1);

   /* Fragment RAM so 2-page user alloc maps non-contiguous frames {0, 3} */
   addr_t held1 = 0, held2 = 0;
   assert(MEMPHY_get_freefp(&mram, &held1) == 0); /* 0 */
   assert(MEMPHY_get_freefp(&mram, &held2) == 0); /* 1 */
   addr_t held3 = 0;
   assert(MEMPHY_get_freefp(&mram, &held3) == 0); /* 2 */
   assert(MEMPHY_put_freefp(&mram, held1) == 0);  /* free list head is 0, then 3, 4, 5, 6, 7 */

   /* 1) Multi-page scatter user region 0 (5000B on frames {0, 3}) -> contiguous kmalloc region 2 */
   assert(liballoc(&p1, 5000, 0) == 0);
   assert(PAGING_FPN(pte_get_entry(&mm1, 0, &p1)) == 0);
   assert(PAGING_FPN(pte_get_entry(&mm1, 1, &p1)) == 3);

   assert(libkmem_malloc(&p1, 5000, 2) == 0);
   assert(liballoc(&p1, 5000, 3) == 0);

   /* Write across the 4096B page boundary on user region 0 */
   const int offsets[] = {0, 1, 2, 3, 255, 4094, 4095, 4096, 4097, 4999};
   for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++)
      assert(libwrite(&p1, (BYTE)(0x41 + i), 0, (addr_t)offsets[i]) == 0);

   /* Invalid DMA args rejected */
   assert(libmem_dma_memcpy(&p1, 0, 9, 0, 4) == -1);      /* unallocated dst */
   assert(libmem_dma_memcpy(&p1, 0, 2, 4998, 4) == -1);   /* out of bounds */
   assert(libmem_dma_memcpy(&p1, 0, 2, 0, 0) == 0);       /* zero-length no-op */

   /* DMA User(0) -> Kernel(2) across non-contiguous frames, then DMA Kernel(2) -> User(3) */
   assert(libmem_dma_memcpy(&p1, 0, 2, 0, 5000) == 0);
   assert(libmem_dma_memcpy(&p1, 2, 3, 0, 5000) == 0);

   for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++)
   {
      uint32_t out = 0;
      assert(libread(&p1, 3, (addr_t)offsets[i], &out) == 0);
      assert(out == (uint32_t)(0x41 + i));
   }

   /* 2) Swapped-out user page faulted back into RAM automatically by libmem_dma_memcpy */
   addr_t pgn0_pte = pte_get_entry(&mm1, 0, &p1);
   addr_t fpn0 = PAGING_FPN(pgn0_pte);
   addr_t swpfpn = 0;
   assert(MEMPHY_get_freefp(&mswp, &swpfpn) == 0);
   assert(libsyscall(&p1, 17, SYSMEM_SWP_OP, fpn0, swpfpn) == 0);
   assert(pte_set_swap(&p1, 0, 0, swpfpn) == 0);
   /* Remove page 0 from fifo_pgn cleanly before returning its RAM frame */
   struct pgn_t **plink = &mm1.fifo_pgn;
   while (*plink != NULL)
   {
      if ((*plink)->pgn == 0)
      {
         struct pgn_t * victim_node = *plink;
         *plink = victim_node->pg_next;
         free(victim_node);
         break;
      }
      plink = &(*plink)->pg_next;
   }
   assert(MEMPHY_free_frame_zeroed(&mram, fpn0, PAGING64_PAGESZ) == 0);

   assert(libkmem_malloc(&p1, 16, 4) == 0);
   assert(libmem_dma_memcpy(&p1, 0, 4, 0, 4) == 0);
   assert(liballoc(&p1, 16, 5) == 0);
   assert(libkmem_copy_to_user(&p1, 4, 5, 0, 4) == 0);
   for (int i = 0; i < 4; i++)
   {
      uint32_t v = 0;
      assert(libread(&p1, 5, (addr_t)i, &v) == 0 && v == (uint32_t)(0x41 + i));
   }

   /*
    * 3) Multi-chunk DMA where chunk 0 (pgn=0) is resident in RAM and chunk 1
    * (pgn=1) was naturally evicted to SWAP by FIFO replacement on line 288.
    */
   assert(PAGING_PAGE_PRESENT(pte_get_entry(&mm1, 0, &p1)) != 0);
   assert(PAGING_PAGE_PRESENT(pte_get_entry(&mm1, 1, &p1)) == 0);
   assert((pte_get_entry(&mm1, 1, &p1) & PAGING_PTE_SWAPPED_MASK) != 0);
   assert(libwrite(&p1, 0, 3, 4999) == 0);
   assert(libmem_dma_memcpy(&p1, 0, 2, 0, 5000) == 0);
   assert(libmem_dma_memcpy(&p1, 2, 3, 0, 5000) == 0);
   {
      uint32_t tail_val = 0;
      assert(libread(&p1, 3, 4999, &tail_val) == 0 && tail_val == (uint32_t)(0x41 + 9));
   }

   assert(MEMPHY_put_freefp(&mram, held2) == 0);
   assert(MEMPHY_put_freefp(&mram, held3) == 0);

   dma_request_shutdown();
   assert(pthread_join(coproc, NULL) == 0);

   remove_proc_from_running_list(&p1);
   assert(free_pcb_memph(&p1) == 0);
   assert(count_free_frames(&mram) == 8);
   assert(count_free_frames(&mswp) == 8);

   libmem_register_dma_ops(NULL, NULL);
   sysbus_unbind_os_ram();
   destroy_mm(&krnl_mm);
   finish_scheduler();
   cleanup_memphy(&mram);
   cleanup_memphy(&mswp);
   printf("[PASS] test_cross_space_multipage_and_swapped_dma\n");
}

struct fence_reader_ctx
{
   struct pcb_t *proc;
   atomic_int *reader_finished;
   uint32_t read_val;
};

static void *fence_reader_thread(void *arg)
{
   struct fence_reader_ctx *ctx = (struct fence_reader_ctx *)arg;
   assert(libread(ctx->proc, 1, 2, &ctx->read_val) == 0);
   atomic_store(ctx->reader_finished, 1);
   return NULL;
}

static void test_true_asynchronous_execution_and_fence(void)
{
   struct memphy_struct mram, mswp;
   assert(init_memphy(&mram, 8 * PAGING64_PAGESZ, 1) == 0);
   assert(init_memphy(&mswp, 4 * PAGING64_PAGESZ, 1) == 0);

   struct mm_struct krnl_mm;
   assert(init_mm(&krnl_mm, NULL) == 0);

   struct krnl_t krnl = {0};
   krnl.mm = &krnl_mm;
   krnl.mram = &mram;
   krnl.active_mswp = &mswp;

   init_scheduler();
   dma_reset_state();
   sysbus_bind_os_ram((uint8_t *)mram.storage, (size_t)mram.maxsz,
                      &mram, test_bus_read_byte, test_bus_write_byte);
   libmem_register_dma_ops(dma_async_enqueue, dma_wait_proc);

   pthread_t coproc;
   assert(pthread_create(&coproc, NULL, coproc_thread_fn, NULL) == 0);

   struct pcb_t p1 = {0};
   struct mm_struct mm1;
   assert(init_mm(&mm1, &p1) == 0);
   p1.pid = 1;
   p1.prio = 0;
   p1.mm = &mm1;
   p1.krnl = &krnl;
   assert(add_proc(&p1) == SCHED_ADD_OK);
   assert(get_proc() == &p1);

   assert(liballoc(&p1, 64, 0) == 0);
   assert(liballoc(&p1, 64, 1) == 0);
   assert(libwrite(&p1, 0x7B, 0, 2) == 0);

   /* Hold the RTL engine inside dpi_rtl_dma_copy to prove non-blocking CPU return */
   pthread_mutex_lock(&g_rtl_gate_lock);
   g_rtl_hold_gate = 1;
   pthread_mutex_unlock(&g_rtl_gate_lock);

   assert(libmem_dma_memcpy(&p1, 0, 1, 0, 8) == 0);
   /* CPU returned immediately while DMA is still queued/executing! */
   assert(dma_has_inflight_proc(p1.pid) == 1);

   /* Wait until co_processor has picked up the request and entered RTL */
   pthread_mutex_lock(&g_rtl_gate_lock);
   while (!g_rtl_inside_xfer)
      pthread_cond_wait(&g_rtl_entered_cond, &g_rtl_gate_lock);
   pthread_mutex_unlock(&g_rtl_gate_lock);

   /* Spawn reader calling libread -> blocks on dma_fence_proc until RTL finishes */
   atomic_int reader_done = 0;
   struct fence_reader_ctx rctx = {.proc = &p1, .reader_finished = &reader_done, .read_val = 0};
   pthread_t reader;
   assert(pthread_create(&reader, NULL, fence_reader_thread, &rctx) == 0);
   assert(atomic_load(&reader_done) == 0);

   /* Release RTL gate -> DMA completes -> dma_done_callback wakes reader */
   pthread_mutex_lock(&g_rtl_gate_lock);
   g_rtl_hold_gate = 0;
   pthread_cond_broadcast(&g_rtl_gate_cond);
   pthread_mutex_unlock(&g_rtl_gate_lock);

   assert(pthread_join(reader, NULL) == 0);
   assert(atomic_load(&reader_done) == 1);
   assert(rctx.read_val == 0x7BU);
   assert(dma_has_inflight_proc(p1.pid) == 0);

   dma_request_shutdown();
   assert(pthread_join(coproc, NULL) == 0);

   remove_proc_from_running_list(&p1);
   assert(free_pcb_memph(&p1) == 0);
   assert(count_free_frames(&mram) == 8);

   libmem_register_dma_ops(NULL, NULL);
   sysbus_unbind_os_ram();
   destroy_mm(&krnl_mm);
   finish_scheduler();
   cleanup_memphy(&mram);
   cleanup_memphy(&mswp);
   printf("[PASS] test_true_asynchronous_execution_and_fence\n");
}

struct cpu_stress_ctx
{
   struct pcb_t *proc;
   BYTE seed;
};

static void *cpu_dma_stress_worker(void *arg)
{
   struct cpu_stress_ctx *ctx = (struct cpu_stress_ctx *)arg;
   struct pcb_t *p = ctx->proc;

   for (int iter = 0; iter < 25; iter++)
   {
      assert(liballoc(p, 128, 0) == 0);
      assert(libkmem_malloc(p, 128, 1) == 0);
      assert(liballoc(p, 128, 2) == 0);

      BYTE b0 = (BYTE)(ctx->seed + iter);
      BYTE b1 = (BYTE)(ctx->seed ^ iter);
      assert(libwrite(p, b0, 0, 0) == 0);
      assert(libwrite(p, b1, 0, 18) == 0);

      /* Unaligned 19-byte async DMA User(0) -> Kernel(1) -> User(2) */
      assert(libmem_dma_memcpy(p, 0, 1, 0, 19) == 0);
      assert(libmem_dma_memcpy(p, 1, 2, 0, 19) == 0);

      uint32_t out0 = 0, out1 = 0;
      assert(libread(p, 2, 0, &out0) == 0 && (BYTE)out0 == b0);
      assert(libread(p, 2, 18, &out1) == 0 && (BYTE)out1 == b1);

      assert(libfree(p, 2) == 0);
      assert(libfree(p, 1) == 0);
      assert(libfree(p, 0) == 0);
   }
   return NULL;
}

static void test_multicpu_concurrent_dma_and_mmu_stress(void)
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

   init_scheduler();
   dma_reset_state();
   sysbus_bind_os_ram((uint8_t *)mram.storage, (size_t)mram.maxsz,
                      &mram, test_bus_read_byte, test_bus_write_byte);
   libmem_register_dma_ops(dma_async_enqueue, dma_wait_proc);

   pthread_t coproc;
   assert(pthread_create(&coproc, NULL, coproc_thread_fn, NULL) == 0);

   struct pcb_t procs[4] = {0};
   struct mm_struct mms[4];
   struct cpu_stress_ctx ctxs[4];
   pthread_t cpus[4];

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
      ctxs[i].seed = (BYTE)(0x11 * (i + 1));
   }

   for (int i = 0; i < 4; i++)
      assert(pthread_create(&cpus[i], NULL, cpu_dma_stress_worker, &ctxs[i]) == 0);
   for (int i = 0; i < 4; i++)
      assert(pthread_join(cpus[i], NULL) == 0);

   for (int i = 0; i < 4; i++)
   {
      remove_proc_from_running_list(&procs[i]);
      assert(free_pcb_memph(&procs[i]) == 0);
   }

   dma_request_shutdown();
   assert(pthread_join(coproc, NULL) == 0);

   assert(count_free_frames(&mram) == 32);
   assert(count_free_frames(&mswp) == 16);

   libmem_register_dma_ops(NULL, NULL);
   sysbus_unbind_os_ram();
   destroy_mm(&krnl_mm);
   finish_scheduler();
   cleanup_memphy(&mram);
   cleanup_memphy(&mswp);
   printf("[PASS] test_multicpu_concurrent_dma_and_mmu_stress\n");
}

struct killall_fence_ctx
{
   struct pcb_t *killer;
   atomic_int *killall_done;
};

static void *killall_caller_thread(void *arg)
{
   struct killall_fence_ctx *ctx = (struct killall_fence_ctx *)arg;
   assert(libsyscall(ctx->killer, 101, 0, 0, 0) == 0);
   atomic_store(ctx->killall_done, 1);
   return NULL;
}

static void test_killall_fences_inflight_dma(void)
{
   struct memphy_struct mram, mswp;
   assert(init_memphy(&mram, 8 * PAGING64_PAGESZ, 1) == 0);
   assert(init_memphy(&mswp, 4 * PAGING64_PAGESZ, 1) == 0);

   struct mm_struct krnl_mm;
   assert(init_mm(&krnl_mm, NULL) == 0);

   struct krnl_t krnl = {0};
   krnl.mm = &krnl_mm;
   krnl.mram = &mram;
   krnl.active_mswp = &mswp;
   krnl.dma_wait_fn = dma_wait_proc;

   init_scheduler();
   dma_reset_state();
   sysbus_bind_os_ram((uint8_t *)mram.storage, (size_t)mram.maxsz,
                      &mram, test_bus_read_byte, test_bus_write_byte);
   libmem_register_dma_ops(dma_async_enqueue, dma_wait_proc);

   pthread_t coproc;
   assert(pthread_create(&coproc, NULL, coproc_thread_fn, NULL) == 0);

   struct code_seg_t code1 = {.text = NULL, .size = 5};
   struct code_seg_t code2 = {.text = NULL, .size = 5};
   struct pcb_t p1 = {0}, p2 = {0};
   struct mm_struct mm1, mm2;
   assert(init_mm(&mm1, &p1) == 0);
   assert(init_mm(&mm2, &p2) == 0);

   p1.pid = 1; p1.prio = 0; snprintf(p1.path, sizeof(p1.path), "input/proc/sc2"); p1.code = &code1; p1.mm = &mm1; p1.krnl = &krnl;
   p2.pid = 2; p2.prio = 1; snprintf(p2.path, sizeof(p2.path), "input/proc/P0");  p2.code = &code2; p2.mm = &mm2; p2.krnl = &krnl;

   assert(add_proc(&p1) == SCHED_ADD_OK);
   assert(add_proc(&p2) == SCHED_ADD_OK);
   assert(get_proc() == &p1);
   assert(get_proc() == &p2);

   /* Prepare "P0\xff" in p1 region 0 */
   assert(liballoc(&p1, 64, 0) == 0);
   assert(libwrite(&p1, 'P', 0, 0) == 0);
   assert(libwrite(&p1, '0', 0, 1) == 0);
   assert(libwrite(&p1, (BYTE)-1, 0, 2) == 0);

   /* Allocate p2 user source & kernel dst so we can verify DMA completed before p2's frame was zeroed */
   assert(liballoc(&p2, 64, 0) == 0);
   assert(libkmem_malloc(&p2, 64, 1) == 0);
   assert(libwrite(&p2, 0x5A, 0, 3) == 0);
   addr_t kpgn = mm2.symrgtbl[1].rg_start >> PAGING64_ADDR_PT_SHIFT;

   pthread_mutex_lock(&g_rtl_gate_lock);
   g_rtl_hold_gate = 1;
   pthread_mutex_unlock(&g_rtl_gate_lock);

   assert(libmem_dma_memcpy(&p2, 0, 1, 0, 8) == 0);
   assert(put_proc(&p2) == 1); /* p2 is now queued in mlq_ready_queue[1] while its DMA is active */

   pthread_mutex_lock(&g_rtl_gate_lock);
   while (!g_rtl_inside_xfer)
      pthread_cond_wait(&g_rtl_entered_cond, &g_rtl_gate_lock);
   pthread_mutex_unlock(&g_rtl_gate_lock);

   atomic_int killall_done = 0;
   struct killall_fence_ctx kctx = {.killer = &p1, .killall_done = &killall_done};
   pthread_t killer_th;
   assert(pthread_create(&killer_th, NULL, killall_caller_thread, &kctx) == 0);
   assert(atomic_load(&killall_done) == 0); /* Blocked waiting on p2's in-flight DMA */

   pthread_mutex_lock(&g_rtl_gate_lock);
   g_rtl_hold_gate = 0;
   pthread_cond_broadcast(&g_rtl_gate_cond);
   pthread_mutex_unlock(&g_rtl_gate_lock);

   assert(pthread_join(killer_th, NULL) == 0);
   assert(atomic_load(&killall_done) == 1);

   /* Verify RTL DMA read 0x5A from p2's user frame BEFORE sys_killall zeroed/reclaimed it */
   addr_t kfpn = PAGING_FPN(pte_get_entry(&krnl_mm, kpgn, &p2));
   BYTE copied_byte = 0;
   assert(MEMPHY_read(&mram, kfpn * PAGING64_PAGESZ + 3, &copied_byte) == 0 && copied_byte == 0x5A);
   assert(MEMPHY_free_frame_zeroed(&mram, kfpn, PAGING64_PAGESZ) == 0);

   dma_request_shutdown();
   assert(pthread_join(coproc, NULL) == 0);

   remove_proc_from_running_list(&p1);
   assert(free_pcb_memph(&p1) == 0);
   assert(count_free_frames(&mram) == 8);

   libmem_register_dma_ops(NULL, NULL);
   sysbus_unbind_os_ram();
   destroy_mm(&krnl_mm);
   finish_scheduler();
   cleanup_memphy(&mram);
   cleanup_memphy(&mswp);
   printf("[PASS] test_killall_fences_inflight_dma\n");
}

int main(void)
{
   test_sysbus_unaligned_bursts_and_edge_safety();
   test_cross_space_multipage_and_swapped_dma();
   test_true_asynchronous_execution_and_fence();
   test_multicpu_concurrent_dma_and_mmu_stress();
   test_killall_fences_inflight_dma();
   printf("PASS: Member 5 RTL DMA bus addressing, unaligned bursts, async fences, and 4-CPU stress\n");
   return 0;
}
