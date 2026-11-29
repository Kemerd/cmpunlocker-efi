#ifndef CMP_GPU_IO_H
#define CMP_GPU_IO_H

#include "fuses.h"

typedef struct {
    void *cpu;
    uint64_t address;
    size_t size;
    size_t pages;
    void *mapping;
} cmp_dma_buffer;

typedef struct {
    cmp_io mmio;
    void (*stall_us)(void *context, uint32_t microseconds);
    int (*allocate)(void *context, size_t size, cmp_dma_buffer *buffer);
    int (*flush)(void *context, const cmp_dma_buffer *buffer);
    int (*release)(void *context, cmp_dma_buffer *buffer);
} cmp_gpu_io;

#endif
