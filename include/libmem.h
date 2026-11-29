/*
 * Copyright (C) 2025 pdnguyen of HCMC University of Technology VNU-HCM
 */

/* Sierra release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 */

#ifndef LIBMEM_H
#define LIBMEM_H

#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SYSMEM_MAP_OP 1
#define SYSMEM_INC_OP 2
#define SYSMEM_SWP_OP 3
#define SYSMEM_IO_READ 4
#define SYSMEM_IO_WRITE 5
#define SYSMEM_SWP_IN_OP 6
#define SYSMEM_GET_FREEFP_RAM 7
#define SYSMEM_PUT_FREEFP_RAM 8
#define SYSMEM_GET_FREEFP_SWP 9
#define SYSMEM_PUT_FREEFP_SWP 10

extern struct vm_area_struct *get_vma_by_num(struct mm_struct *mm, int vmaid);
int liballoc(struct pcb_t *, addr_t, uint32_t);
int libfree(struct pcb_t *, uint32_t);
int free_pcb_memph(struct pcb_t *);
int libread(struct pcb_t*, uint32_t, addr_t, uint32_t*);
int libwrite(struct pcb_t*, BYTE, uint32_t, addr_t);
int libkmem_malloc(struct pcb_t*, uint32_t, uint32_t);
int libkmem_copy_from_user(struct pcb_t*, uint32_t, uint32_t, uint32_t, uint32_t);
int libkmem_copy_to_user(struct pcb_t*, uint32_t, uint32_t, uint32_t, uint32_t);
int libmem_dma_memcpy(struct pcb_t*, uint32_t, uint32_t, uint32_t, uint32_t);

typedef int (*libmem_dma_submit_fn)(struct pcb_t *caller, uint64_t src_phys,
                                    uint64_t dst_phys, uint64_t length);
typedef void (*libmem_dma_wait_fn)(uint32_t pid);
void libmem_register_dma_ops(libmem_dma_submit_fn submit_fn, libmem_dma_wait_fn wait_fn);

#ifdef __cplusplus
}
#endif

#endif /* LIBMEM_H */
