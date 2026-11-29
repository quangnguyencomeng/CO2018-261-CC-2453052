/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * DMA Interface Header
 */

#ifndef __DMA_H__
#define __DMA_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Forward declaration */
struct pcb_t;

/*
 * do_dma - perform synchronous DMA copy on the calling thread
 * caller: process control block
 * source: physical source bus offset
 * destination: physical destination bus offset
 * length: number of bytes to copy
 */
int do_dma(struct pcb_t *caller, uint64_t source, uint64_t destination, uint64_t length);

/*
 * Asynchronous DMA Co-Processor Queue & Fence API
 */
void dma_reset_state(void);
int dma_async_enqueue(struct pcb_t *caller, uint64_t source, uint64_t destination, uint64_t length);
void dma_wait_proc(uint32_t pid);
int dma_has_inflight_proc(uint32_t pid);
uint64_t dma_get_completed_irqs(void);
void dma_co_processor_loop(void);
void dma_abort_and_shutdown(void);
void dma_request_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* __DMA_H__ */
