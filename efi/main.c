#include <efi.h>
#include <efilib.h>
#include <efipciio.h>
#include "config.h"
#include "fuses.h"
#include "recovery.h"
#include "pcie.h"
#include "booter.h"
#include "dma.h"
#include "initialize.h"
#include "iff.h"
#include "handoff.h"
#include "ui.h"

static EFI_FILE_HANDLE log_file;
static EFI_GUID pci_guid = EFI_PCI_IO_PROTOCOL_GUID;
static EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
static EFI_GUID loaded_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_STATUS log_status;
static cmp_config_set configs;
static BOOLEAN config_enabled;
static UINTN config_matches;
static UINT32 config_seen;
static cmp_config applied_configs[CMP_MAX_CONFIGS];
static UINTN applied_count;
static BOOLEAN hardware_written;

static VOID log_line(CHAR16 *format, ...)
{
    CHAR16 text[512];
    CHAR8 ascii[512];
    UINTN size = 0;
    va_list args;
    va_start(args, format);
    VSPrint(text, sizeof(text), format, args);
    va_end(args);
    if (!cmp_ui_write(text)) Print(L"%s", text);
    while (text[size] && size < sizeof(ascii) - 1) {
        ascii[size] = text[size] < 128 ? (CHAR8)text[size] : '?';
        size++;
    }
    if (log_file && !EFI_ERROR(log_status)) {
        UINTN expected = size;
        log_status = uefi_call_wrapper(log_file->Write, 3, log_file, &size, ascii);
        if (!EFI_ERROR(log_status) && size != expected)
            log_status = EFI_DEVICE_ERROR;
        if (!EFI_ERROR(log_status))
            log_status = uefi_call_wrapper(log_file->Flush, 1, log_file);
    }
}

static EFI_STATUS open_log(EFI_HANDLE image)
{
    EFI_LOADED_IMAGE *loaded;
    EFI_FILE_IO_INTERFACE *fs;
    EFI_FILE_HANDLE root, directory;
    EFI_STATUS status;
    status = uefi_call_wrapper(BS->HandleProtocol, 3, image, &loaded_guid, (VOID **)&loaded);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(BS->HandleProtocol, 3, loaded->DeviceHandle, &fs_guid, (VOID **)&fs);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(fs->OpenVolume, 2, fs, &root);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(root->Open, 5, root, &directory, L"\\EFI\\CMPPREBOOT",
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                              EFI_FILE_DIRECTORY);
    uefi_call_wrapper(root->Close, 1, root);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(directory->Open, 5, directory, &log_file, L"probe.log",
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
    uefi_call_wrapper(directory->Close, 1, directory);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(log_file->SetPosition, 2, log_file, (UINT64)-1);
    return status;
}

static EFI_STATUS read_reg(EFI_PCI_IO *pci, UINT32 offset, UINT32 *value)
{
    return uefi_call_wrapper(pci->Mem.Read, 6, pci, EfiPciIoWidthUint32, 0,
                             (UINT64)offset, 1, value);
}

static EFI_STATUS load_config(EFI_HANDLE image)
{
    EFI_LOADED_IMAGE *loaded;
    EFI_FILE_IO_INTERFACE *fs;
    EFI_FILE_HANDLE root, file;
    EFI_STATUS status, closed;
    static CHAR8 data[32769];
    UINTN size = sizeof(data), i;
    status = uefi_call_wrapper(BS->HandleProtocol, 3, image, &loaded_guid, (VOID **)&loaded);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(BS->HandleProtocol, 3, loaded->DeviceHandle, &fs_guid, (VOID **)&fs);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(fs->OpenVolume, 2, fs, &root);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(root->Open, 5, root, &file,
                              L"\\EFI\\CMPPREBOOT\\config.txt", EFI_FILE_MODE_READ, 0);
    uefi_call_wrapper(root->Close, 1, root);
    if (status == EFI_NOT_FOUND) {
        config_enabled = FALSE;
        log_line(L"MODE no configuration; GPU settings unchanged\r\n");
        return EFI_SUCCESS;
    }
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(file->Read, 3, file, &size, data);
    closed = uefi_call_wrapper(file->Close, 1, file);
    if (EFI_ERROR(status)) return status;
    if (EFI_ERROR(closed)) return closed;
    if (size > sizeof(data) - 1) return EFI_BAD_BUFFER_SIZE;
    if (cmp_config_set_parse((const char *)data, size, &configs)) return EFI_INVALID_PARAMETER;
    config_enabled = TRUE;
    log_line(L"MODE volatile-fuses cards=%d\r\n", (UINTN)configs.count);
    if (configs.has_common)
        log_line(L"CONFIG common device=%04x fields=%08x initialize=%d mig-prepare=%d\r\n",
                 (UINTN)configs.common.device, (UINTN)configs.common.present,
                 (UINTN)configs.common.initialize, (UINTN)configs.common.mig_prepare);
    for (i = 0; i < configs.count; i++)
        log_line(L"CONFIG target=0x%08x%016lx device=%04x fields=%08x pcie=%d initialize=%d\r\n",
                 (UINTN)configs.cards[i].ecid_high, configs.cards[i].ecid_low,
                 (UINTN)configs.cards[i].device, (UINTN)configs.cards[i].present,
                 (UINTN)configs.cards[i].pcie_generation, (UINTN)configs.cards[i].initialize);
    return EFI_SUCCESS;
}

static int fuse_read(void *context, uint32_t offset, uint32_t *value)
{
    return EFI_ERROR(read_reg(context, offset, value)) ? -1 : 0;
}

static int fuse_write(void *context, uint32_t offset, uint32_t value)
{
    EFI_PCI_IO *pci = context;
    EFI_STATUS status = uefi_call_wrapper(pci->Mem.Write, 6, pci, EfiPciIoWidthUint32,
                                         0, (UINT64)offset, 1, &value);
    return EFI_ERROR(status) ? -1 : 0;
}

static void fuse_trace(void *context, uint32_t offset, uint32_t expected,
                       uint32_t actual, int rollback)
{
    (void)context;
    log_line(L"FUSE %s reg=%08x expected=%08x actual=%08x\r\n",
             rollback ? L"ROLLBACK" : L"WRITE", (UINTN)offset,
             (UINTN)expected, (UINTN)actual);
}

static int recovery_pci_read(void *context, uint32_t offset, unsigned int bits,
                             uint32_t *value)
{
    EFI_PCI_IO *pci = context;
    EFI_PCI_IO_PROTOCOL_WIDTH width = bits == 8 ? EfiPciIoWidthUint8 :
                                     bits == 16 ? EfiPciIoWidthUint16 : EfiPciIoWidthUint32;
    EFI_STATUS status;
    *value = 0;
    status = uefi_call_wrapper(pci->Pci.Read, 5, pci, width, offset, 1, value);
    return EFI_ERROR(status) ? -1 : 0;
}

static int identity_pci_read(void *context, uint32_t offset, unsigned int bits,
                             uint32_t *value)
{
    /* Legacy UEFI PCI I/O can reject extended configuration space.
     * GA100 exposes these two identity diagnostics through its XVE BAR0 alias. */
    if (bits == 32 && (offset == 0x70c || offset == 0xab4))
        return fuse_read(context, 0x88000 + offset, value);
    return recovery_pci_read(context, offset, bits, value);
}

static int recovery_pci_write(void *context, uint32_t offset, unsigned int bits,
                              uint32_t value)
{
    EFI_PCI_IO *pci = context;
    EFI_PCI_IO_PROTOCOL_WIDTH width = bits == 8 ? EfiPciIoWidthUint8 :
                                     bits == 16 ? EfiPciIoWidthUint16 : EfiPciIoWidthUint32;
    EFI_STATUS status = uefi_call_wrapper(pci->Pci.Write, 5, pci, width, offset, 1, &value);
    return EFI_ERROR(status) ? -1 : 0;
}

static void recovery_stall(void *context, uint32_t microseconds)
{
    (void)context;
    uefi_call_wrapper(BS->Stall, 1, (UINTN)microseconds);
}

static void identity_trace(void *context, uint32_t offset, uint32_t expected,
                            uint32_t actual, int phase)
{
    (void)context;
    log_line(L"DEVICE-ID phase=%d reg=%08x expected=%08x actual=%08x\r\n",
             phase, (UINTN)offset, (UINTN)expected, (UINTN)actual);
}

static void pcie_trace(void *context, uint32_t offset, uint32_t expected,
                       uint32_t actual, int rollback)
{
    (void)context;
    log_line(L"PCIE %s reg=%08x expected=%08x actual=%08x\r\n",
             rollback ? L"ROLLBACK" : L"WRITE", (UINTN)offset,
             (UINTN)expected, (UINTN)actual);
}

static EFI_STATUS find_upstream(EFI_PCI_IO *gpu, EFI_PCI_IO **parent)
{
    EFI_HANDLE *handles = NULL;
    UINTN count = 0, i, segment, bus, device, function;
    EFI_STATUS status;
    *parent = NULL;
    status = uefi_call_wrapper(gpu->GetLocation, 5, gpu, &segment, &bus, &device, &function);
    if (EFI_ERROR(status)) return status;
    status = LibLocateHandle(ByProtocol, &pci_guid, NULL, &count, &handles);
    if (EFI_ERROR(status)) return status;
    for (i = 0; i < count; i++) {
        EFI_PCI_IO *candidate;
        UINTN candidate_segment, candidate_bus, candidate_device, candidate_function;
        UINT32 class_code, buses;
        status = uefi_call_wrapper(BS->HandleProtocol, 3, handles[i], &pci_guid,
                                  (VOID **)&candidate);
        if (EFI_ERROR(status)) continue;
        status = uefi_call_wrapper(candidate->GetLocation, 5, candidate, &candidate_segment,
                                  &candidate_bus, &candidate_device, &candidate_function);
        if (EFI_ERROR(status) || candidate_segment != segment) continue;
        if (recovery_pci_read(candidate, 8, 32, &class_code) ||
            (class_code >> 16) != 0x0604) continue;
        if (recovery_pci_read(candidate, 0x18, 32, &buses) ||
            ((buses >> 8) & 0xff) != bus || (buses & 0xff) != candidate_bus ||
            ((buses >> 16) & 0xff) < bus) continue;
        if (*parent) {
            FreePool(handles);
            *parent = NULL;
            return EFI_DEVICE_ERROR;
        }
        *parent = candidate;
        log_line(L"PCIE upstream=%04x:%02x:%02x.%x\r\n", candidate_segment,
                 candidate_bus, candidate_device, candidate_function);
    }
    FreePool(handles);
    return *parent ? EFI_SUCCESS : EFI_NOT_FOUND;
}

static void disable_gpu(EFI_PCI_IO *pci, BOOLEAN *restore_pci_attributes)
{
    EFI_STATUS status;
    *restore_pci_attributes = FALSE;
    status = uefi_call_wrapper(pci->Attributes, 4, pci, EfiPciIoAttributeOperationDisable,
                              EFI_PCI_IO_ATTRIBUTE_IO | EFI_PCI_IO_ATTRIBUTE_MEMORY |
                              EFI_PCI_IO_ATTRIBUTE_BUS_MASTER, NULL);
    log_line(L"PCI decoding and DMA disabled after hardware transaction failure: %r\r\n", status);
}

static void boot_trace(void *context, uint32_t offset, uint32_t expected,
                       uint32_t actual, int rollback)
{
    (void)context;
    log_line(L"INIT %s reg=%08x expected=%08x actual=%08x\r\n",
             rollback ? L"ROLLBACK" : L"CHECK", (UINTN)offset,
             (UINTN)expected, (UINTN)actual);
}

static int reset_and_prepare(const cmp_recovery_io *recovery, const cmp_gpu_io *gpu_io,
                             UINT16 device)
{
    int result = cmp_reset_gpu(recovery);
    log_line(L"VRAM48 RESET-RESULT %d\r\n", result);
    if (result != CMP_RECOVERY_OK) return result;
    if (!device) return 0;
    /* The reset closes the permissions again. */
    result = cmp_booter_prepare(gpu_io, device);
    log_line(L"VRAM48 BOOTER-RESULT %d\r\n", result);
    return result;
}

/* Puts the card back on its factory records, so the OS gets a stock card. */
static void vram48_undo(EFI_PCI_IO *pci, const cmp_recovery_io *recovery,
                        const cmp_gpu_io *gpu_io, BOOLEAN *restore_pci_attributes)
{
    int disarm = cmp_iff_disarm(gpu_io);
    int reset = reset_and_prepare(recovery, gpu_io, 0);
    log_line(L"VRAM48 UNDO disarm=%d reset=%d\r\n", disarm, reset);
    if (disarm != CMP_IFF_OK || reset != 0) disable_gpu(pci, restore_pci_attributes);
}

static EFI_STATUS apply_config(EFI_PCI_IO *pci, UINT16 device, UINT32 high, UINT64 low,
                               BOOLEAN *restore_pci_attributes)
{
    cmp_io io = { pci, fuse_read, fuse_write, fuse_trace };
    cmp_gpu_io gpu_io = {
        { pci, fuse_read, fuse_write, boot_trace }, recovery_stall,
        cmp_efi_dma_allocate, cmp_efi_dma_flush, cmp_efi_dma_release
    };
    UINTN index;
    cmp_config requested;
    EFI_PCI_IO *parent = NULL;
    EFI_STATUS status, outcome = EFI_SUCCESS;
    int result, needs_booter;
    if (!config_enabled) return EFI_SUCCESS;
    result = cmp_config_resolve(&configs, device, high, low, &requested, &index);
    if (result < 0) return EFI_UNSUPPORTED;
    if (!result) {
        log_line(L"CONFIG skipped: no matching profile\r\n");
        return EFI_SUCCESS;
    }
    if (applied_count == CMP_MAX_CONFIGS) return EFI_OUT_OF_RESOURCES;
    for (UINTN i = 0; (high || low) && i < applied_count; ++i)
        if (applied_configs[i].ecid_high == high && applied_configs[i].ecid_low == low)
            return EFI_INVALID_PARAMETER;
    if (index != CMP_MAX_CONFIGS) {
        if (config_seen & (1U << index)) return EFI_INVALID_PARAMETER;
        config_seen |= 1U << index;
        config_matches++;
    }
    applied_configs[applied_count++] = requested;
    needs_booter = cmp_config_needs_booter(&requested);
    if (requested.pcie_generation) {
        status = find_upstream(pci, &parent);
        if (EFI_ERROR(status)) return status;
    }
    if (requested.pcie_generation) {
        requested.present |= 1U << CMP_FIELD_GEN3;
        requested.values[CMP_FIELD_GEN3] = 0;
    }
    if (requested.present || needs_booter) {
        cmp_recovery_io recovery = { io, recovery_pci_read, recovery_pci_write, recovery_stall };
        hardware_written = TRUE;
        result = cmp_recover_gpu(&recovery);
        log_line(L"RECOVERY-RESULT %d\r\n", result);
        if (result != CMP_RECOVERY_OK) {
            if (result != CMP_RECOVERY_UNSUPPORTED)
                disable_gpu(pci, restore_pci_attributes);
            return EFI_DEVICE_ERROR;
        }
    }
    if (needs_booter) {
        status = uefi_call_wrapper(pci->Attributes, 4, pci, EfiPciIoAttributeOperationEnable,
                                  EFI_PCI_IO_ATTRIBUTE_BUS_MASTER, NULL);
        if (EFI_ERROR(status)) return status;
        result = cmp_booter_prepare(&gpu_io, requested.device);
        log_line(L"BOOTER-RESULT %d\r\n", result);
        if (result != CMP_BOOTER_OK) {
            if (result == CMP_BOOTER_UNSAFE)
                disable_gpu(pci, restore_pci_attributes);
            return EFI_DEVICE_ERROR;
        }
    }
    if (requested.vram48) {
        cmp_recovery_io recovery = { io, recovery_pci_read, recovery_pci_write, recovery_stall };
        result = cmp_iff_arm(&requested, &gpu_io);
        log_line(L"VRAM48 ARM-RESULT %d\r\n", result);
        if (result != CMP_IFF_OK) {
            vram48_undo(pci, &recovery, &gpu_io, restore_pci_attributes);
            return EFI_DEVICE_ERROR;
        }
        result = reset_and_prepare(&recovery, &gpu_io, requested.device);
        if (result == 0) {
            result = cmp_iff_verify(&requested, &gpu_io);
            log_line(L"VRAM48 VERIFY-RESULT %d\r\n", result);
        }
        if (result != 0) {
            if (result == CMP_BOOTER_UNSAFE)
                disable_gpu(pci, restore_pci_attributes);
            else
                vram48_undo(pci, &recovery, &gpu_io, restore_pci_attributes);
            return EFI_DEVICE_ERROR;
        }
    }
    if (requested.initialize) {
        result = cmp_initialize_memory(&requested, &gpu_io);
        log_line(L"MEMORY-INITIALIZE-RESULT %d\r\n", result);
        if (result != CMP_INITIALIZE_OK) {
            if (requested.vram48) {
                cmp_recovery_io recovery = { io, recovery_pci_read, recovery_pci_write, recovery_stall };
                vram48_undo(pci, &recovery, &gpu_io, restore_pci_attributes);
            }
            return EFI_DEVICE_ERROR;
        }
    }
    if (!(requested.tpc_clear || requested.tpc_clear2)) {
        cmp_config late = requested;
        /* With vram48 the core masks are already live from the overlay. */
        if (late.vram48) late.present &= ~0x1ffu;
        result = cmp_apply_fuses(&late, &io);
        log_line(L"FUSE-RESULT %d\r\n", result);
        if (result == CMP_FUSES_ROLLBACK_FAILED)
            disable_gpu(pci, restore_pci_attributes);
        if (result != CMP_FUSES_OK) return EFI_DEVICE_ERROR;
    }
    if (requested.tpc_clear || requested.tpc_clear2 || requested.tpc128) {
        result = cmp_apply_tpc_actions(&requested, &gpu_io);
        log_line(L"TPC-ACTION-RESULT %d\r\n", result);
        if (result != CMP_INITIALIZE_OK) {
            outcome = EFI_DEVICE_ERROR;
        }
    }
    if (!EFI_ERROR(outcome) && (requested.present & (1u << CMP_FIELD_P2P)) &&
        requested.values[CMP_FIELD_P2P]) {
        result = cmp_booter_enable_p2p(&gpu_io, requested.device);
        log_line(L"P2P-PERMISSION-RESULT %d\r\n", result);
        if (result == CMP_BOOTER_UNSAFE)
            disable_gpu(pci, restore_pci_attributes);
        if (result != CMP_BOOTER_OK)
            outcome = EFI_DEVICE_ERROR;
    }
    if (requested.initialize) {
        result = cmp_initialize_topology(&requested, &gpu_io);
        log_line(L"TOPOLOGY-INITIALIZE-RESULT %d\r\n", result);
        if (result != CMP_INITIALIZE_OK) {
            if (requested.vram48) {
                cmp_recovery_io recovery = { io, recovery_pci_read, recovery_pci_write, recovery_stall };
                vram48_undo(pci, &recovery, &gpu_io, restore_pci_attributes);
                return EFI_DEVICE_ERROR;
            }
            outcome = EFI_DEVICE_ERROR;
        }
    } else if (requested.nafll_repair) {
        result = cmp_repair_nafll(&requested, &gpu_io);
        log_line(L"NAFLL-REPAIR-RESULT %d\r\n", result);
        if (result != CMP_INITIALIZE_OK) {
            outcome = EFI_DEVICE_ERROR;
        }
    }
    if (requested.pcie_generation) {
        cmp_recovery_io endpoint = {
            { pci, fuse_read, fuse_write, pcie_trace },
            recovery_pci_read, recovery_pci_write, recovery_stall
        };
        cmp_recovery_io upstream = {
            { parent, NULL, NULL, NULL },
            recovery_pci_read, recovery_pci_write, recovery_stall
        };
        result = cmp_pcie_train(&endpoint, &upstream, requested.pcie_generation);
        log_line(L"PCIE-RESULT %d target=%d\r\n", result, (UINTN)requested.pcie_generation);
        if (result == CMP_PCIE_ROLLBACK_FAILED)
            disable_gpu(pci, restore_pci_attributes);
        if (result != CMP_PCIE_OK) return EFI_DEVICE_ERROR;
    }
    if (requested.pci_device_id) {
        cmp_recovery_io endpoint = {
            { pci, fuse_read, fuse_write, identity_trace },
            identity_pci_read, recovery_pci_write, recovery_stall
        };
        UINT32 actual_pci = UINT32_MAX, actual_xve = UINT32_MAX;
        int pci_valid, xve_valid;
        hardware_written = TRUE;
        result = cmp_pcie_set_device(&endpoint, requested.pci_device_id);
        pci_valid = !recovery_pci_read(pci, 0, 32, &actual_pci);
        xve_valid = !fuse_read(pci, 0x88000, &actual_xve);
        if (result == CMP_PCIE_OK &&
            (!pci_valid || !xve_valid ||
             actual_pci != ((UINT32)requested.pci_device_id << 16 | 0x10de) ||
             actual_xve != actual_pci))
            result = CMP_PCIE_COMMIT_UNVERIFIED;
        log_line(L"DEVICE-HARDWARE-RESULT %d target=%04x10de actual-pci=%08x pci-valid=%d actual-xve=%08x xve-valid=%d\r\n",
                 result, (UINTN)requested.pci_device_id, (UINTN)actual_pci,
                 (UINTN)pci_valid, (UINTN)actual_xve, (UINTN)xve_valid);
        if (result != CMP_PCIE_OK) return EFI_DEVICE_ERROR;
    }
    if (requested.subsystem_id) {
        cmp_recovery_io endpoint = {
            { pci, fuse_read, fuse_write, pcie_trace },
            identity_pci_read, recovery_pci_write, recovery_stall
        };
        hardware_written = TRUE;
        result = cmp_pcie_set_subsystem(&endpoint, requested.subsystem_id);
        log_line(L"SUBSYSTEM-HARDWARE-RESULT %d target=%04x10de\r\n",
                 result, (UINTN)requested.subsystem_id);
        if (result == CMP_PCIE_COMMIT_UNVERIFIED) {
            log_line(L"SUBSYSTEM commit unverified; cold-power recovery required, no rollback attempted\r\n");
        }
        if (result != CMP_PCIE_OK) return EFI_DEVICE_ERROR;
    }
    if (!EFI_ERROR(outcome) && requested.mig_prepare) {
        result = cmp_prepare_capabilities(&requested, &io);
        log_line(L"MIG-PREPARE-RESULT %d\r\n", result);
        if (result == CMP_FUSES_ROLLBACK_FAILED)
            disable_gpu(pci, restore_pci_attributes);
        if (result != CMP_FUSES_OK)
            outcome = EFI_DEVICE_ERROR;
    }
    return outcome;
}

static EFI_STATUS probe_gpu(EFI_PCI_IO *pci, UINT16 device)
{
    UINTN segment, bus, slot, function;
    UINT64 attributes;
    EFI_STATUS status, result = EFI_SUCCESS;
    BOOLEAN restore_pci_attributes = TRUE;
    UINT32 raw[7], again[7], boot0 = UINT32_MAX;
    UINTN i;
    status = uefi_call_wrapper(pci->GetLocation, 5, pci, &segment, &bus, &slot, &function);
    if (EFI_ERROR(status)) return status;
    log_line(L"GPU %04x:%02x:%02x.%x id=10de:%04x\r\n", segment, bus, slot, function, (UINTN)device);
    status = uefi_call_wrapper(pci->Attributes, 4, pci, EfiPciIoAttributeOperationGet, 0, &attributes);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(pci->Attributes, 4, pci, EfiPciIoAttributeOperationEnable,
                              EFI_PCI_IO_ATTRIBUTE_MEMORY, NULL);
    if (EFI_ERROR(status)) {
        result = status;
        goto restore_attributes;
    }
    status = read_reg(pci, 0, &boot0);
    log_line(L"IDENTITY BOOT0 %08x %r\r\n", (UINTN)boot0, status);
    if (EFI_ERROR(status)) {
        result = status;
        goto restore_attributes;
    }
    if (boot0 == UINT32_MAX || (boot0 >> 16) == 0xbadf) {
        result = EFI_DEVICE_ERROR;
        goto restore_attributes;
    }
    if ((boot0 & 0xfff00000U) != 0x17000000U) {
        result = EFI_UNSUPPORTED;
        goto restore_attributes;
    }
    if (!EFI_ERROR(result)) {
        UINT32 progress = 0;
        status = read_reg(pci, 0x118234, &progress);
        if (EFI_ERROR(status)) {
            result = status;
        } else if ((progress & 0xff) != 0xff) {
            uefi_call_wrapper(BS->Stall, 1, 2100000);
            status = read_reg(pci, 0x118234, &progress);
            log_line(L"GFW-AFTER-2100MS %08x %r\r\n", (UINTN)progress, status);
            if (EFI_ERROR(status)) result = status;
        }
    }
    if (!EFI_ERROR(result)) {
        BOOLEAN valid = TRUE, nonzero = FALSE;
        for (i = 0; i < 7; i++) {
            status = read_reg(pci, 0x82025c + 4 * i, &raw[i]);
            if (EFI_ERROR(status)) { result = status; valid = FALSE; break; }
            status = read_reg(pci, 0x82025c + 4 * i, &again[i]);
            if (EFI_ERROR(status)) { result = status; valid = FALSE; break; }
            if (raw[i] != again[i] || raw[i] == 0xffffffff || (raw[i] >> 16) == 0xbadf)
                valid = FALSE;
            if (raw[i]) nonzero = TRUE;
        }
        if (EFI_ERROR(result)) {
            log_line(L"ECID read failed: %r\r\n", result);
            goto restore_attributes;
        }
        if (valid && nonzero) {
            UINT64 low = (UINT64)(raw[0] & 0xf) | ((UINT64)(raw[1] & 0x3f) << 4)
                       | ((UINT64)raw[2] << 10) | ((UINT64)(raw[3] & 0x3fffff) << 42);
            UINT32 high = ((raw[3] >> 22) & 0x3f) | ((raw[4] & 0x3f) << 6)
                        | ((raw[5] & 0x1ff) << 12) | ((raw[6] & 0x1ff) << 21);
            log_line(L"ECID 0x%08x%016lx\r\n", (UINTN)high, low);
            result = apply_config(pci, device, high, low, &restore_pci_attributes);
        } else {
            log_line(L"ECID unreadable\r\n");
            if (configs.has_common && configs.common.device == device)
                result = apply_config(pci, device, 0, 0, &restore_pci_attributes);
            else
                result = EFI_DEVICE_ERROR;
        }
    }
restore_attributes:
    if (restore_pci_attributes) {
        status = uefi_call_wrapper(pci->Attributes, 4, pci, EfiPciIoAttributeOperationSet, attributes, NULL);
        if (EFI_ERROR(status)) result = status;
    }
    log_line(L"GPU-END %r\r\n", result);
    return result;
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system_table)
{
    EFI_HANDLE *handles = NULL;
    UINTN count = 0, i, matched = 0, failed = 0;
    EFI_STATUS status, result = EFI_SUCCESS, gpu_status = EFI_SUCCESS;
    EFI_TIME time;
    BOOLEAN graphical;
    InitializeLib(image, system_table);
    graphical = cmp_ui_init(system_table);
    status = open_log(image);
    if (EFI_ERROR(status)) {
        if (log_file) uefi_call_wrapper(log_file->Close, 1, log_file);
        log_file = NULL;
        log_status = status;
        log_line(L"CMP EFI: diagnostic log unavailable: %r; continuing\r\n", status);
    }
    log_line(L"CMP-EFI PREBOOT-ONLY BEGIN version=1\r\n");
    log_line(L"DISPLAY %s\r\n", graphical ? L"GOP pixel console ready" : L"text console fallback");
    status = load_config(image);
    if (EFI_ERROR(status)) {
        log_line(L"CONFIG ignored: %r; GPU settings unchanged; continuing boot\r\n", status);
        config_enabled = FALSE;
        gpu_status = status;
    }
    status = cmp_handoff_load(image);
    if (EFI_ERROR(status)) {
        if (!cmp_handoff_enabled()) {
            log_line(L"BOOT handoff unavailable: %r; no GPU writes performed\r\n", status);
            result = status;
            goto close_log;
        }
        log_line(L"BOOT configuration ignored: %r; continuing with BootOrder\r\n", status);
    }
    status = uefi_call_wrapper(RT->GetTime, 2, &time, NULL);
    if (!EFI_ERROR(status))
        log_line(L"TIME %04d-%02d-%02dT%02d:%02d:%02d\r\n", (UINTN)time.Year,
                 (UINTN)time.Month, (UINTN)time.Day, (UINTN)time.Hour,
                 (UINTN)time.Minute, (UINTN)time.Second);
    status = LibLocateHandle(ByProtocol, &pci_guid, NULL, &count, &handles);
    if (EFI_ERROR(status)) {
        log_line(L"PCI enumeration: %r\r\n", status);
        if (status != EFI_NOT_FOUND) gpu_status = status;
    } else {
        for (i = 0; i < count; i++) {
            EFI_PCI_IO *pci;
            UINT32 id;
            status = uefi_call_wrapper(BS->HandleProtocol, 3, handles[i], &pci_guid, (VOID **)&pci);
            if (EFI_ERROR(status)) {
                log_line(L"PCI handle=%d protocol failed: %r\r\n", i, status);
                failed++;
                continue;
            }
            status = uefi_call_wrapper(pci->Pci.Read, 5, pci, EfiPciIoWidthUint32, 0, 1, &id);
            if (EFI_ERROR(status)) {
                log_line(L"PCI handle=%d identity read failed: %r\r\n", i, status);
                failed++;
                continue;
            }
            if ((id & 0xffff) != 0x10de) continue;
            {
                UINTN index;
                if (!config_enabled) continue;
                for (index = 0; index < configs.count; index++)
                    if (cmp_config_device_matches(&configs.cards[index], id >> 16))
                        break;
                if (index == configs.count &&
                    !(configs.has_common &&
                      cmp_config_device_matches(&configs.common, id >> 16))) continue;
            }
            matched++;
            status = probe_gpu(pci, id >> 16);
            if (EFI_ERROR(status)) failed++;
        }
    }
    if (failed) gpu_status = EFI_DEVICE_ERROR;
    if (config_enabled) {
        log_line(L"CONFIG targets=%d matched=%d\r\n", (UINTN)configs.count, config_matches);
        if (config_matches != configs.count)
            log_line(L"CONFIG absent profiles=%d\r\n", (UINTN)configs.count - config_matches);
    }
    log_line(L"CMP-EFI END matched=%d failed=%d status=%r\r\n", matched, failed, gpu_status);
    if (handles) FreePool(handles);
    if (cmp_handoff_enabled()) {
        if (EFI_ERROR(gpu_status))
            log_line(L"BOOT CONTINUE: GPU configuration degraded (%r); proceeding with boot handoff\r\n",
                     gpu_status);
        result = cmp_handoff_arm(log_line);
        if (EFI_ERROR(result))
            log_line(L"BOOT loader rejected after GPU configuration: %r\r\n", result);
    } else {
        result = gpu_status;
    }
close_log:
    if (log_file) {
        status = uefi_call_wrapper(log_file->Close, 1, log_file);
        log_file = NULL;
        if (EFI_ERROR(status))
            log_line(L"CMP EFI: diagnostic log close failed: %r\r\n", status);
    }
    cmp_ui_finish();
    if (EFI_ERROR(result)) {
        cmp_handoff_cancel();
        return result;
    }
    if (cmp_handoff_enabled()) {
        result = cmp_handoff_start();
    }
    return result;
}
