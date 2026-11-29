#ifndef CMP_EFI_DMA_H
#define CMP_EFI_DMA_H

#include "gpu_io.h"

/* Firmware boot payloads are deliberately limited to 1 MiB per allocation. */
#define CMP_EFI_DMA_MAX_SIZE ((size_t)0x100000)

enum cmp_efi_dma_result {
    CMP_EFI_DMA_OK = 0,
    CMP_EFI_DMA_INVALID = -1,
    CMP_EFI_DMA_UNSUPPORTED = -2,
    CMP_EFI_DMA_IO_ERROR = -3,
    CMP_EFI_DMA_QUARANTINED = -4
};

/* buffer must not already own an allocation. Failures clear it unless cleanup
 * fails, in which case QUARANTINED retains ownership for the caller. */
int cmp_efi_dma_allocate(void *context, size_t size, cmp_dma_buffer *buffer);
int cmp_efi_dma_flush(void *context, const cmp_dma_buffer *buffer);
/* The caller must confirm the GPU has stopped accessing this allocation first.
 * Failed cleanup preserves ownership; never recycle quarantined DMA pages. */
int cmp_efi_dma_release(void *context, cmp_dma_buffer *buffer);

#endif
