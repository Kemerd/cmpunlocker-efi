#ifndef CMP_MAIN_TEST_EFIPCIIO_H
#define CMP_MAIN_TEST_EFIPCIIO_H
#include "efi.h"
typedef enum { EfiPciIoWidthUint8, EfiPciIoWidthUint16, EfiPciIoWidthUint32 } EFI_PCI_IO_PROTOCOL_WIDTH;
typedef enum {
    EfiPciIoAttributeOperationGet,
    EfiPciIoAttributeOperationEnable,
    EfiPciIoAttributeOperationDisable,
    EfiPciIoAttributeOperationSet
} EFI_PCI_IO_PROTOCOL_ATTRIBUTE_OPERATION;
#define EFI_PCI_IO_ATTRIBUTE_IO 1u
#define EFI_PCI_IO_ATTRIBUTE_MEMORY 2u
#define EFI_PCI_IO_ATTRIBUTE_BUS_MASTER 4u

typedef struct efi_pci EFI_PCI_IO;
struct efi_pci {
    struct {
        EFI_STATUS (*Read)(EFI_PCI_IO *, EFI_PCI_IO_PROTOCOL_WIDTH, UINT8, UINT64, UINTN, VOID *);
        EFI_STATUS (*Write)(EFI_PCI_IO *, EFI_PCI_IO_PROTOCOL_WIDTH, UINT8, UINT64, UINTN, VOID *);
    } Mem;
    struct {
        EFI_STATUS (*Read)(EFI_PCI_IO *, EFI_PCI_IO_PROTOCOL_WIDTH, UINT32, UINTN, VOID *);
        EFI_STATUS (*Write)(EFI_PCI_IO *, EFI_PCI_IO_PROTOCOL_WIDTH, UINT32, UINTN, VOID *);
    } Pci;
    EFI_STATUS (*GetLocation)(EFI_PCI_IO *, UINTN *, UINTN *, UINTN *, UINTN *);
    EFI_STATUS (*Attributes)(EFI_PCI_IO *, EFI_PCI_IO_PROTOCOL_ATTRIBUTE_OPERATION, UINT64, UINT64 *);
};
#endif
