/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * DMA C Testbench & Asynchronous Co-Processor Queue Engine
 */

/**
 * Build modes:
 *   DMA_MAIN=1 - Build as standalone executable with main()
 *   DMA_MAIN=0 - Build as library module with do_dma() & async queue
 */

#ifndef DMA_MAIN
#define DMA_MAIN 0
#endif

#include "sysbus.h"
#include "dpi_rtl.h"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cstdbool>
#include <atomic>
#include <pthread.h>

extern "C" {
#include "common.h"
#include "os-mm.h"
#include "dma.h"
}

namespace {

struct DmaReqNode {
    struct pcb_t *caller;
    uint32_t pid;
    uint64_t src_offset;
    uint64_t dst_offset;
    uint64_t length;
    DmaReqNode *next;
};

pthread_mutex_t g_dma_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_dma_req_cond = PTHREAD_COND_INITIALIZER;
pthread_cond_t g_dma_done_cond = PTHREAD_COND_INITIALIZER;

DmaReqNode *g_req_head = nullptr;
DmaReqNode *g_req_tail = nullptr;
bool g_active_xfer = false;
uint32_t g_active_pid = 0;
bool g_shutdown = false;
bool g_aborted = false;

std::atomic<uint32_t> g_in_flight_total{0};
std::atomic<uint64_t> g_completed_irqs{0};

void on_rtl_dma_done_irq(void) {
    g_completed_irqs.fetch_add(1, std::memory_order_relaxed);
}

bool has_pending_for_pid_locked(uint32_t pid) {
    if (g_active_xfer && g_active_pid == pid) {
        return true;
    }
    for (DmaReqNode *it = g_req_head; it != nullptr; it = it->next) {
        if (it->pid == pid) {
            return true;
        }
    }
    return false;
}

#if DMA_MAIN == 1 || defined(DMADBG)
uint8_t safe_peek_byte(const void *base, uint64_t idx, uint64_t valid_len) {
    if (base == nullptr || idx >= valid_len) {
        return 0;
    }
    return static_cast<const uint8_t *>(base)[idx];
}
#endif

} // namespace

/*
 * dpi_dma_copy - perform DMA copy via Verilator RTL DPI
 * src_offset: source physical bus offset
 * dst_offset: destination physical bus offset
 * length: number of bytes to copy
 */
int dpi_dma_copy(struct pcb_t *caller, uint64_t src_offset, uint64_t dst_offset, uint64_t length) {
    if (length == 0) {
        return 0;
    }

    void *src = nullptr;
    void *dst = nullptr;

    if (memory_bank_is_available()) {
        size_t bank_sz = memory_bank_get_size();
        if (src_offset >= bank_sz || length > bank_sz - src_offset ||
            dst_offset >= bank_sz || length > bank_sz - dst_offset) {
            return -1;
        }
#if DMA_MAIN == 1 || defined(DMADBG)
        printf("dma_testbench mode with dpi_dma_copy from memory bank\n");
#endif
        src = memory_bank_get_ptr(src_offset);
        dst = memory_bank_get_ptr(dst_offset);
    } else if (sysbus_has_os_ram()) {
        size_t ram_sz = sysbus_os_ram_get_size();
        if (src_offset >= ram_sz || length > ram_sz - src_offset ||
            dst_offset >= ram_sz || length > ram_sz - dst_offset) {
            return -1;
        }
        src = sysbus_os_ram_get_ptr(src_offset);
        dst = sysbus_os_ram_get_ptr(dst_offset);
    } else if (caller != nullptr && caller->krnl != nullptr &&
               caller->krnl->mram != nullptr &&
               caller->krnl->mram->storage != nullptr &&
               caller->krnl->mram->maxsz > 0) {
        size_t ram_sz = static_cast<size_t>(caller->krnl->mram->maxsz);
        if (src_offset >= ram_sz || length > ram_sz - src_offset ||
            dst_offset >= ram_sz || length > ram_sz - dst_offset) {
            return -1;
        }
        uint8_t *base = reinterpret_cast<uint8_t *>(caller->krnl->mram->storage);
        sysbus_bind_os_ram(base, ram_sz, nullptr, nullptr, nullptr);
        src = base + src_offset;
        dst = base + dst_offset;
    } else {
        return -1;
    }

    if (src == nullptr || dst == nullptr) {
        return -1;
    }

#if DMA_MAIN == 1
    uint8_t *psrc = static_cast<uint8_t *>(src);
    uint64_t pattern_length = (length <= 255) ? length : 255;
    for (uint64_t i = 0; i < length; i++) {
        psrc[i] = static_cast<uint8_t>((i % pattern_length) + 1);
    }
#endif

#if DMA_MAIN == 1 || defined(DMADBG)
    printf("dpi_dma_copy: src=%llu, dst=%llu, len=%llu\n",
           static_cast<unsigned long long>(src_offset),
           static_cast<unsigned long long>(dst_offset),
           static_cast<unsigned long long>(length));
    printf("Before copy:\n");
    printf("  src[0] = 0x%02x, src[1] = 0x%02x\n"
           "  src[2] = 0x%02x, src[3] = 0x%02x\n"
           "  src[4] = 0x%02x, src[5] = 0x%02x\n"
           "  src[6] = 0x%02x, src[7] = 0x%02x\n",
           safe_peek_byte(src, 0, length), safe_peek_byte(src, 1, length),
           safe_peek_byte(src, 2, length), safe_peek_byte(src, 3, length),
           safe_peek_byte(src, 4, length), safe_peek_byte(src, 5, length),
           safe_peek_byte(src, 6, length), safe_peek_byte(src, 7, length));
    printf("  dst[0] = 0x%02x, dst[1] = 0x%02x\n"
           "  dst[2] = 0x%02x, dst[3] = 0x%02x\n"
           "  dst[4] = 0x%02x, dst[5] = 0x%02x\n"
           "  dst[6] = 0x%02x, dst[7] = 0x%02x\n",
           safe_peek_byte(dst, 0, length), safe_peek_byte(dst, 1, length),
           safe_peek_byte(dst, 2, length), safe_peek_byte(dst, 3, length),
           safe_peek_byte(dst, 4, length), safe_peek_byte(dst, 5, length),
           safe_peek_byte(dst, 6, length), safe_peek_byte(dst, 7, length));
    printf("\nCalling RTL DMA...\n");
#endif

    sysbus_set_xfer_bounds(dst_offset, length);
    int result = dpi_rtl_dma_copy(src_offset, dst_offset, length);
    sysbus_clear_xfer_bounds();

#if DMA_MAIN == 1 || defined(DMADBG)
    printf("\nAfter copy:\n");
    printf("  src[0] = 0x%02x, src[1] = 0x%02x\n"
           "  src[2] = 0x%02x, src[3] = 0x%02x\n"
           "  src[4] = 0x%02x, src[5] = 0x%02x\n"
           "  src[6] = 0x%02x, src[7] = 0x%02x\n",
           safe_peek_byte(src, 0, length), safe_peek_byte(src, 1, length),
           safe_peek_byte(src, 2, length), safe_peek_byte(src, 3, length),
           safe_peek_byte(src, 4, length), safe_peek_byte(src, 5, length),
           safe_peek_byte(src, 6, length), safe_peek_byte(src, 7, length));
    printf("  dst[0] = 0x%02x, dst[1] = 0x%02x\n"
           "  dst[2] = 0x%02x, dst[3] = 0x%02x\n"
           "  dst[4] = 0x%02x, dst[5] = 0x%02x\n"
           "  dst[6] = 0x%02x, dst[7] = 0x%02x\n",
           safe_peek_byte(dst, 0, length), safe_peek_byte(dst, 1, length),
           safe_peek_byte(dst, 2, length), safe_peek_byte(dst, 3, length),
           safe_peek_byte(dst, 4, length), safe_peek_byte(dst, 5, length),
           safe_peek_byte(dst, 6, length), safe_peek_byte(dst, 7, length));
#endif

    return result;
}

extern "C" int do_dma(struct pcb_t *caller, uint64_t source, uint64_t destination, uint64_t length) {
    return dpi_dma_copy(caller, source, destination, length);
}

extern "C" void dma_reset_state(void) {
    pthread_mutex_lock(&g_dma_lock);
    while (g_req_head != nullptr) {
        DmaReqNode *next = g_req_head->next;
        delete g_req_head;
        g_req_head = next;
    }
    g_req_tail = nullptr;
    g_active_xfer = false;
    g_active_pid = 0;
    g_shutdown = false;
    g_aborted = false;
    g_in_flight_total.store(0, std::memory_order_release);
    g_completed_irqs.store(0, std::memory_order_release);
    sysbus_set_dma_done_hook(on_rtl_dma_done_irq);
    pthread_mutex_unlock(&g_dma_lock);
}

extern "C" int dma_async_enqueue(struct pcb_t *caller, uint64_t source, uint64_t destination, uint64_t length) {
    if (length == 0) {
        return 0;
    }

    DmaReqNode *node = new (std::nothrow) DmaReqNode;
    if (node == nullptr) {
        return -1;
    }
    node->caller = caller;
    node->pid = (caller != nullptr) ? caller->pid : 0;
    node->src_offset = source;
    node->dst_offset = destination;
    node->length = length;
    node->next = nullptr;

    pthread_mutex_lock(&g_dma_lock);
    if (g_shutdown || g_aborted) {
        pthread_mutex_unlock(&g_dma_lock);
        delete node;
        return -1;
    }

    if (g_req_tail != nullptr) {
        g_req_tail->next = node;
    } else {
        g_req_head = node;
    }
    g_req_tail = node;
    g_in_flight_total.fetch_add(1, std::memory_order_release);
    pthread_cond_signal(&g_dma_req_cond);
    pthread_mutex_unlock(&g_dma_lock);

    return 0;
}

extern "C" void dma_wait_proc(uint32_t pid) {
    if (g_in_flight_total.load(std::memory_order_acquire) == 0) {
        return;
    }

    pthread_mutex_lock(&g_dma_lock);
    while (has_pending_for_pid_locked(pid)) {
        pthread_cond_wait(&g_dma_done_cond, &g_dma_lock);
    }
    pthread_mutex_unlock(&g_dma_lock);
}

extern "C" int dma_has_inflight_proc(uint32_t pid) {
    if (g_in_flight_total.load(std::memory_order_acquire) == 0) {
        return 0;
    }
    pthread_mutex_lock(&g_dma_lock);
    bool pending = has_pending_for_pid_locked(pid);
    pthread_mutex_unlock(&g_dma_lock);
    return pending ? 1 : 0;
}

extern "C" uint64_t dma_get_completed_irqs(void) {
    return g_completed_irqs.load(std::memory_order_acquire);
}

extern "C" void dma_co_processor_loop(void) {
    sysbus_set_dma_done_hook(on_rtl_dma_done_irq);

    pthread_mutex_lock(&g_dma_lock);
    while (true) {
        while (g_req_head == nullptr && !g_shutdown) {
            pthread_cond_wait(&g_dma_req_cond, &g_dma_lock);
        }

        if (g_req_head == nullptr && g_shutdown) {
            break;
        }

        DmaReqNode *req = g_req_head;
        g_req_head = req->next;
        if (g_req_head == nullptr) {
            g_req_tail = nullptr;
        }
        g_active_xfer = true;
        g_active_pid = req->pid;
        pthread_mutex_unlock(&g_dma_lock);

        /* Execute RTL DMA simulation on the dedicated co_processor thread */
        (void)do_dma(req->caller, req->src_offset, req->dst_offset, req->length);
        delete req;

        pthread_mutex_lock(&g_dma_lock);
        g_active_xfer = false;
        g_active_pid = 0;
        g_in_flight_total.fetch_sub(1, std::memory_order_release);
        pthread_cond_broadcast(&g_dma_done_cond);
    }
    pthread_mutex_unlock(&g_dma_lock);
}

extern "C" void dma_abort_and_shutdown(void) {
    pthread_mutex_lock(&g_dma_lock);
    g_aborted = true;
    g_shutdown = true;
    while (g_req_head != nullptr) {
        DmaReqNode *next = g_req_head->next;
        delete g_req_head;
        g_req_head = next;
        g_in_flight_total.fetch_sub(1, std::memory_order_release);
    }
    g_req_tail = nullptr;
    pthread_cond_broadcast(&g_dma_req_cond);
    pthread_cond_broadcast(&g_dma_done_cond);
    pthread_mutex_unlock(&g_dma_lock);
}

extern "C" void dma_request_shutdown(void) {
    pthread_mutex_lock(&g_dma_lock);
    g_shutdown = true;
    pthread_cond_broadcast(&g_dma_req_cond);
    pthread_mutex_unlock(&g_dma_lock);
}

#if DMA_MAIN == 1
/* main function for independent standalone dma_testbench build
 * [Usage]: ./dma_testbench [source_offset] [destination_offset] [length]
 */
int main(int argc, char** argv) {
    uint64_t source = 0x1000;
    uint64_t destination = 0x2000;
    uint64_t length = 512;

    if (argc >= 4) {
        source = strtoull(argv[1], nullptr, 0);
        destination = strtoull(argv[2], nullptr, 0);
        length = strtoull(argv[3], nullptr, 0);
    }

    printf("Running dma_testbench source=0x%llx, destination=0x%llx, length=%llu\n",
           static_cast<unsigned long long>(source),
           static_cast<unsigned long long>(destination),
           static_cast<unsigned long long>(length));

    memory_bank_init(1024 * 1024);
    sysbus_set_dma_done_hook(on_rtl_dma_done_irq);

    if (rtl_dma_init_simulation() != 0) {
        printf("Cannot initialize RTL simulation\n");
        memory_bank_cleanup();
        return 1;
    }

    struct pcb_t *caller = static_cast<struct pcb_t *>(calloc(1, sizeof(struct pcb_t)));
    caller->krnl = static_cast<struct krnl_t *>(calloc(1, sizeof(struct krnl_t)));
    caller->krnl->mm = static_cast<struct mm_struct *>(calloc(1, sizeof(struct mm_struct)));
    caller->krnl->mram = static_cast<struct memphy_struct *>(calloc(1, sizeof(struct memphy_struct)));
    caller->krnl->active_mswp = static_cast<struct memphy_struct *>(calloc(1, sizeof(struct memphy_struct)));
    caller->mm = caller->krnl->mm;
    caller->pid = 0;

    int result = do_dma(caller, source, destination, length);

    rtl_dma_cleanup_simulation();
    memory_bank_cleanup();

    free(caller->krnl->active_mswp);
    free(caller->krnl->mram);
    free(caller->krnl->mm);
    free(caller->krnl);
    free(caller);

    return result;
}
#endif
