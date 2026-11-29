#include <efi.h>
#include <efilib.h>
#include <efipciio.h>
#include "dma.h"

#define CMP_DMA_PAGE_SIZE ((size_t)4096)

static int cache_line_size(size_t *line)
{
    unsigned int eax, ebx, ecx, edx;

    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(0), "c"(0));
    if (eax < 1)
        return CMP_EFI_DMA_UNSUPPORTED;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(1), "c"(0));
    if (!(edx & (1u << 19)) || !(edx & (1u << 26)))
        return CMP_EFI_DMA_UNSUPPORTED;
    *line = ((ebx >> 8) & 0xffu) * 8u;
    if (*line < 8 || *line > CMP_DMA_PAGE_SIZE ||
        (*line & (*line - 1)) != 0 || CMP_DMA_PAGE_SIZE % *line != 0)
        return CMP_EFI_DMA_UNSUPPORTED;
    return CMP_EFI_DMA_OK;
}

int cmp_efi_dma_release(void *context, cmp_dma_buffer *buffer)
{
    EFI_PCI_IO *pci = context;
    EFI_STATUS status;

    if (!pci || !buffer)
        return CMP_EFI_DMA_INVALID;
    if (buffer->mapping) {
        status = uefi_call_wrapper(pci->Unmap, 2, pci, buffer->mapping);
        if (EFI_ERROR(status))
            return CMP_EFI_DMA_QUARANTINED;
        buffer->mapping = NULL;
    }
    if (buffer->cpu) {
        status = uefi_call_wrapper(pci->FreeBuffer, 3, pci,
                                  (UINTN)buffer->pages, buffer->cpu);
        if (EFI_ERROR(status))
            return CMP_EFI_DMA_QUARANTINED;
    }
    *buffer = (cmp_dma_buffer){0};
    return CMP_EFI_DMA_OK;
}

int cmp_efi_dma_allocate(void *context, size_t size, cmp_dma_buffer *buffer)
{
    EFI_PCI_IO *pci = context;
    EFI_STATUS status;
    EFI_PHYSICAL_ADDRESS address = 0;
    UINTN mapped_size;
    size_t pages, bytes, line;
    int result;

    if (!buffer)
        return CMP_EFI_DMA_INVALID;
    *buffer = (cmp_dma_buffer){0};
    if (!pci || !size || size > CMP_EFI_DMA_MAX_SIZE ||
        size > SIZE_MAX - (CMP_DMA_PAGE_SIZE - 1))
        return CMP_EFI_DMA_INVALID;
    result = cache_line_size(&line);
    if (result != CMP_EFI_DMA_OK)
        return result;
    pages = (size + CMP_DMA_PAGE_SIZE - 1) / CMP_DMA_PAGE_SIZE;
    if (pages > SIZE_MAX / CMP_DMA_PAGE_SIZE)
        return CMP_EFI_DMA_INVALID;
    bytes = pages * CMP_DMA_PAGE_SIZE;
    status = uefi_call_wrapper(pci->AllocateBuffer, 6, pci, AllocateAnyPages,
                              EfiBootServicesData, (UINTN)pages, &buffer->cpu,
                              (UINT64)0);
    if (EFI_ERROR(status)) {
        *buffer = (cmp_dma_buffer){0};
        return CMP_EFI_DMA_IO_ERROR;
    }
    buffer->pages = pages;
    buffer->size = size;
    if (!buffer->cpu || ((uintptr_t)buffer->cpu & (CMP_DMA_PAGE_SIZE - 1)) ||
        (uintptr_t)buffer->cpu > UINTPTR_MAX - bytes) {
        result = CMP_EFI_DMA_IO_ERROR;
        goto failed;
    }
    SetMem(buffer->cpu, (UINTN)bytes, 0);
    mapped_size = (UINTN)bytes;
    status = uefi_call_wrapper(pci->Map, 6, pci, EfiPciIoOperationBusMasterCommonBuffer,
                              buffer->cpu, &mapped_size, &address, &buffer->mapping);
    if (EFI_ERROR(status)) {
        result = CMP_EFI_DMA_IO_ERROR;
        goto failed;
    }
    buffer->address = address;
    if (mapped_size != bytes || (address & (CMP_DMA_PAGE_SIZE - 1)) ||
        address > UINT64_MAX - bytes) {
        result = CMP_EFI_DMA_IO_ERROR;
        goto failed;
    }
    return CMP_EFI_DMA_OK;

failed:
    if (cmp_efi_dma_release(context, buffer) != CMP_EFI_DMA_OK)
        return CMP_EFI_DMA_QUARANTINED;
    return result;
}

int cmp_efi_dma_flush(void *context, const cmp_dma_buffer *buffer)
{
    EFI_PCI_IO *pci = context;
    EFI_STATUS status;
    size_t bytes, line, offset;
    int result;

    if (!pci || !buffer || !buffer->cpu || !buffer->size ||
        buffer->size > CMP_EFI_DMA_MAX_SIZE || !buffer->pages ||
        buffer->pages > CMP_EFI_DMA_MAX_SIZE / CMP_DMA_PAGE_SIZE)
        return CMP_EFI_DMA_INVALID;
    bytes = buffer->pages * CMP_DMA_PAGE_SIZE;
    if (buffer->size > bytes ||
        ((uintptr_t)buffer->cpu & (CMP_DMA_PAGE_SIZE - 1)) ||
        (uintptr_t)buffer->cpu > UINTPTR_MAX - bytes)
        return CMP_EFI_DMA_INVALID;
    result = cache_line_size(&line);
    if (result != CMP_EFI_DMA_OK)
        return result;
    /* PCI Flush alone does not write back CPU cache lines for noncoherent DMA. */
    __asm__ volatile("mfence" ::: "memory");
    for (offset = 0; offset < bytes; offset += line)
        __asm__ volatile("clflush (%0)" ::
                         "r"((unsigned char *)buffer->cpu + offset) : "memory");
    __asm__ volatile("mfence" ::: "memory");
    status = uefi_call_wrapper(pci->Flush, 1, pci);
    return EFI_ERROR(status) ? CMP_EFI_DMA_IO_ERROR : CMP_EFI_DMA_OK;
}
