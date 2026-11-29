/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * system bus - Standalone memory bank & OS physical RAM bus interface
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "sysbus.h"

// Memory bank structure (standalone dma_testbench mode)
typedef struct {
    uint8_t* data;
    size_t size;
    int initialized;
} memory_bank_t_struct;

// Bound OS physical RAM structure (OS simulation mode)
typedef struct {
    uint8_t *storage;
    size_t size;
    void *ctx;
    sysbus_read_byte_fn read_fn;
    sysbus_write_byte_fn write_fn;
    int bound;
} os_ram_binding_t;

// Active DMA destination window (guards against 32-bit word tail overwrites)
typedef struct {
    uint64_t dst_offset;
    uint64_t length;
    int active;
} xfer_bounds_t;

static memory_bank_t_struct g_banks[MAX_MEMORY_BANKS] = {{0}};
static int g_bank_count = 0;
static os_ram_binding_t g_os_ram = {0};
static xfer_bounds_t g_xfer_bounds = {0};
static sysbus_dma_done_fn g_dma_done_hook = NULL;

// Initialize a memory bank with given size in bytes
memory_bank_t memory_bank_init(size_t size_bytes) {
    int free_slot = -1;
    for (int i = 0; i < MAX_MEMORY_BANKS; i++) {
        if (!g_banks[i].initialized) {
            free_slot = i;
            break;
        }
    }

    if (free_slot == -1) {
        printf("Maximum number of memory banks (%d) reached\n", MAX_MEMORY_BANKS);
        return MEMORY_BANK_INVALID;
    }

    if (size_bytes == 0) {
        printf("Invalid bank size: 0\n");
        return MEMORY_BANK_INVALID;
    }

    uint8_t* data = (uint8_t*)malloc(size_bytes);
    if (!data) {
        printf("Failed to allocate memory bank of %zu bytes\n", size_bytes);
        return MEMORY_BANK_INVALID;
    }

    memset(data, 0, size_bytes);
    g_banks[free_slot].data = data;
    g_banks[free_slot].size = size_bytes;
    g_banks[free_slot].initialized = 1;
    g_bank_count++;

    printf("Memory bank [%d] initialized: %zu bytes at address %p\n", free_slot, size_bytes, (void*)data);
    return free_slot;
}

// Cleanup memory bank
void memory_bank_cleanup(void) {
    for (int i = 0; i < MAX_MEMORY_BANKS; i++) {
        if (g_banks[i].initialized) {
            if (g_banks[i].data) {
                free(g_banks[i].data);
                g_banks[i].data = NULL;
            }
            g_banks[i].size = 0;
            g_banks[i].initialized = 0;
            g_bank_count--;
            printf("Memory bank [%d] cleaned up\n", i);
        }
    }
}

int memory_bank_is_available(void) {
    for (int i = 0; i < MAX_MEMORY_BANKS; i++) {
        if (g_banks[i].initialized) {
            return 1;
        }
    }
    return 0;
}

// Get pointer to locate data at offset
void* memory_bank_get_ptr(uint64_t offset) {
    if (!g_banks[0].initialized || g_banks[0].data == NULL || offset >= g_banks[0].size) {
        return NULL;
    }

    return g_banks[0].data + offset;
}

// Get bank size in bytes
size_t memory_bank_get_size(void) {
    return g_banks[0].initialized ? g_banks[0].size : 0;
}

void sysbus_bind_os_ram(uint8_t *storage, size_t size, void *ctx,
                        sysbus_read_byte_fn read_fn,
                        sysbus_write_byte_fn write_fn) {
    g_os_ram.storage = storage;
    g_os_ram.size = size;
    g_os_ram.ctx = ctx;
    g_os_ram.read_fn = read_fn;
    g_os_ram.write_fn = write_fn;
    g_os_ram.bound = (storage != NULL && size > 0) ? 1 : 0;
}

void sysbus_unbind_os_ram(void) {
    g_os_ram = (os_ram_binding_t){0};
    g_xfer_bounds = (xfer_bounds_t){0};
}

int sysbus_has_os_ram(void) {
    return g_os_ram.bound;
}

void *sysbus_os_ram_get_ptr(uint64_t offset) {
    if (!g_os_ram.bound || g_os_ram.storage == NULL || offset >= g_os_ram.size) {
        return NULL;
    }
    return g_os_ram.storage + offset;
}

size_t sysbus_os_ram_get_size(void) {
    return g_os_ram.bound ? g_os_ram.size : 0;
}

void sysbus_set_xfer_bounds(uint64_t dst_offset, uint64_t length) {
    g_xfer_bounds.dst_offset = dst_offset;
    g_xfer_bounds.length = length;
    g_xfer_bounds.active = 1;
}

void sysbus_clear_xfer_bounds(void) {
    g_xfer_bounds = (xfer_bounds_t){0};
}

void sysbus_set_dma_done_hook(sysbus_dma_done_fn hook) {
    g_dma_done_hook = hook;
}

static int sysbus_read_byte_internal(uint64_t addr, uint8_t *out) {
    if (out == NULL) {
        return -1;
    }

    if (memory_bank_is_available()) {
        if (g_banks[0].data == NULL || addr >= g_banks[0].size) {
            return -1;
        }
        *out = g_banks[0].data[addr];
        return 0;
    }

    if (g_os_ram.bound) {
        if (addr >= g_os_ram.size) {
            return -1;
        }
        if (g_os_ram.read_fn != NULL) {
            return g_os_ram.read_fn(g_os_ram.ctx, addr, out);
        }
        if (g_os_ram.storage != NULL) {
            *out = g_os_ram.storage[addr];
            return 0;
        }
    }

    return -1;
}

static int sysbus_write_byte_internal(uint64_t addr, uint8_t val) {
    if (g_xfer_bounds.active) {
        if (addr < g_xfer_bounds.dst_offset ||
            addr - g_xfer_bounds.dst_offset >= g_xfer_bounds.length) {
            /* Mask out trailing bytes of a 32-bit RTL burst beyond transfer length */
            return 0;
        }
    }

    if (memory_bank_is_available()) {
        if (g_banks[0].data == NULL || addr >= g_banks[0].size) {
            return -1;
        }
        g_banks[0].data[addr] = val;
        return 0;
    }

    if (g_os_ram.bound) {
        if (addr >= g_os_ram.size) {
            return -1;
        }
        if (g_os_ram.write_fn != NULL) {
            return g_os_ram.write_fn(g_os_ram.ctx, addr, val);
        }
        if (g_os_ram.storage != NULL) {
            g_os_ram.storage[addr] = val;
            return 0;
        }
    }

    return -1;
}

#ifdef __cplusplus
extern "C" {
#endif

/**
 * DPI Callback: Called from RTL when DMA read access (32-bit little-endian word, processed byte-by-byte)
 */
int dpi_bank_read32_legacy(long long offset) {
    if (offset < 0) {
        return 0;
    }

    uint64_t uoff = (uint64_t)offset;
    uint32_t word = 0;

    for (uint64_t b = 0; b < 4; b++) {
        uint8_t byte_val = 0;
        if (uoff <= UINT64_MAX - b &&
            sysbus_read_byte_internal(uoff + b, &byte_val) == 0) {
            word |= ((uint32_t)byte_val) << (b * 8U);
        }
    }

    return (int)word;
}

/**
 * DPI Callback: Called from RTL when DMA write access (32-bit little-endian word, processed byte-by-byte)
 */
int dpi_bank_write32_legacy(long long offset, int value) {
    if (offset < 0) {
        return -1;
    }

    uint64_t uoff = (uint64_t)offset;
    uint32_t uval = (uint32_t)value;

    for (uint64_t b = 0; b < 4; b++) {
        if (uoff > UINT64_MAX - b) {
            return -1;
        }
        uint8_t byte_val = (uint8_t)((uval >> (b * 8U)) & 0xFFU);
        if (sysbus_write_byte_internal(uoff + b, byte_val) != 0) {
            return -1;
        }
    }

    return 0;
}

/**
 * DPI Callback: Called from RTL when DMA transfer completes
 */
void dma_done_callback(void)
{
    printf("DMA completed\n");
    fflush(stdout);
    if (g_dma_done_hook != NULL) {
        g_dma_done_hook();
    }
}

#ifdef __cplusplus
}
#endif
