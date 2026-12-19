#include <assert.h>
#include <stdio.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include "../boot_config.h"
#include "../main.c"
static int arm_result, verify_result, reset_result;
static UINTN iff_arms, iff_verifies, iff_disarms, resets, topology_calls, topology_result;
int cmp_iff_arm(const cmp_config *config, const cmp_gpu_io *io)
{ (void)io; assert(config->vram48 && !resets); ++iff_arms; return arm_result; }
int cmp_iff_verify(const cmp_config *config, const cmp_gpu_io *io)
{ (void)io; assert(config->vram48 && resets == 1); ++iff_verifies; return verify_result; }
int cmp_iff_disarm(const cmp_gpu_io *io) { (void)io; ++iff_disarms; return 0; }
int cmp_reset_gpu(const cmp_recovery_io *io) { (void)io; return ++resets == 1 ? reset_result : 0; }

#define CARD_ONE "version=1\necid=0x000000000000000000000001\ndevice=0x2082\n"
#define CARD_TWO "version=1\necid=0x000000000000000000000002\ndevice=0x2082\n"

struct mock_gpu {
    EFI_PCI_IO pci;
    UINT32 ecid, boot0;
    UINT16 device;
    UINT64 attributes;
    UINTN reads, writes, recoveries, initialized, restores, memories;
    UINT32 failing_offset;
    UINTN failing_read;
    int init_result, fuse_result, memory_result;
    UINTN capabilities, fuse_calls, p2p_calls;
    int capability_result, p2p_result;
    BOOLEAN unstable_ecid, pci_error;
};

static struct mock_gpu gpus[2];
static UINTN gpu_count, enumeration_calls, freed_handles;
static EFI_STATUS enumeration_status, prepare_status, arm_status, arm_verify_status, start_status;
static EFI_STATUS load_status;
static EFI_STATUS config_read_status;
static BOOLEAN loader_enabled, loader_configured;
static UINTN loads, prepares, arms, starts, cancels, shutdowns;
static UINTN end_matched, end_failed, degraded, locked, gpu_ends;
static UINTN ui_initializations, ui_writes, ui_finishes;
static EFI_STATUS end_status, gpu_end_status[2];
static const char *config_text, *boot_text;
static struct efi_file root, config_file;
static EFI_FILE_IO_INTERFACE filesystem;
static EFI_LOADED_IMAGE loaded;
static EFI_BOOT_SERVICES boot_services;
static EFI_RUNTIME_SERVICES runtime_services;
static jmp_buf boot_exit;
EFI_BOOT_SERVICES *BS = &boot_services;
EFI_RUNTIME_SERVICES *RT = &runtime_services;

VOID InitializeLib(EFI_HANDLE image, EFI_SYSTEM_TABLE *table)
{ (void)image; (void)table; }
VOID Print(CHAR16 *format, ...)
{ (void)format; }
BOOLEAN cmp_ui_init(EFI_SYSTEM_TABLE *table)
{ (void)table; assert(!hardware_written); ++ui_initializations; return FALSE; }
BOOLEAN cmp_ui_write(const CHAR16 *text)
{ assert(text); ++ui_writes; return FALSE; }
VOID cmp_ui_finish(VOID)
{ ++ui_finishes; }
VOID VSPrint(CHAR16 *text, UINTN size, CHAR16 *format, va_list args)
{
    assert(size >= sizeof(*text));
    text[0] = 0;
    if (!wcscmp(format, L"CMP-EFI END matched=%d failed=%d status=%r\r\n")) {
        end_matched = va_arg(args, UINTN);
        end_failed = va_arg(args, UINTN);
        end_status = va_arg(args, EFI_STATUS);
    } else if (!wcscmp(format, L"GPU-END %r\r\n")) {
        assert(gpu_ends < 2);
        gpu_end_status[gpu_ends++] = va_arg(args, EFI_STATUS);
    } else if (wcsstr(format, L"GPU configuration degraded")) {
        ++degraded;
    } else if (wcsstr(format, L"software fuse override locked")) {
        ++locked;
    }
}
VOID FreePool(VOID *allocation)
{ ++freed_handles; free(allocation); }

static struct mock_gpu *gpu(EFI_PCI_IO *pci)
{ return (struct mock_gpu *)pci; }

static EFI_STATUS mem_read(EFI_PCI_IO *pci, EFI_PCI_IO_PROTOCOL_WIDTH width,
                            UINT8 bar, UINT64 offset, UINTN count, VOID *buffer)
{
    struct mock_gpu *card = gpu(pci);
    UINT32 value = 0;
    assert(width == EfiPciIoWidthUint32 && bar == 0 && count == 1);
    ++card->reads;
    if (offset == card->failing_offset) return EFI_DEVICE_ERROR;
    if (card->reads == card->failing_read) return EFI_ABORTED;
    if (!offset) value = card->boot0;
    if (offset == 0x118234) value = 0xff;
    if (offset == 0x82025c) value = card->ecid;
    if (offset == 0x88000) value = (UINT32)card->device << 16 | 0x10de;
    if (offset == 0x8870c) value = 8;
    if (offset == 0x88ab4) value = UINT32_MAX;
    if (offset == 0x820260 && card->unstable_ecid) value = (UINT32)card->reads;
    *(UINT32 *)buffer = value;
    return EFI_SUCCESS;
}

static EFI_STATUS mem_write(EFI_PCI_IO *pci, EFI_PCI_IO_PROTOCOL_WIDTH width,
                             UINT8 bar, UINT64 offset, UINTN count, VOID *buffer)
{
    assert(width == EfiPciIoWidthUint32 && bar == 0 && count == 1);
    (void)offset; (void)buffer;
    ++gpu(pci)->writes;
    return EFI_SUCCESS;
}

static EFI_STATUS pci_read(EFI_PCI_IO *pci, EFI_PCI_IO_PROTOCOL_WIDTH width,
                            UINT32 offset, UINTN count, VOID *buffer)
{
    if (offset >= 0x100) return EFI_UNSUPPORTED;
    assert(width == EfiPciIoWidthUint32 && offset == 0 && count == 1);
    if (gpu(pci)->pci_error) return EFI_DEVICE_ERROR;
    *(UINT32 *)buffer = (UINT32)gpu(pci)->device << 16 | 0x10de;
    return EFI_SUCCESS;
}
static EFI_STATUS pci_write(EFI_PCI_IO *pci, EFI_PCI_IO_PROTOCOL_WIDTH width,
                             UINT32 offset, UINTN count, VOID *buffer)
{
    (void)width; (void)offset; (void)count; (void)buffer;
    ++gpu(pci)->writes;
    return EFI_SUCCESS;
}
static EFI_STATUS location(EFI_PCI_IO *pci, UINTN *segment, UINTN *bus,
                            UINTN *device, UINTN *function)
{
    *segment = *device = *function = 0;
    *bus = (UINTN)(gpu(pci) - gpus) + 1;
    return EFI_SUCCESS;
}
static EFI_STATUS attributes(EFI_PCI_IO *pci,
                              EFI_PCI_IO_PROTOCOL_ATTRIBUTE_OPERATION operation,
                              UINT64 value, UINT64 *old)
{
    struct mock_gpu *card = gpu(pci);
    switch (operation) {
    case EfiPciIoAttributeOperationGet: *old = card->attributes; break;
    case EfiPciIoAttributeOperationEnable: card->attributes |= value; break;
    case EfiPciIoAttributeOperationDisable: card->attributes &= ~value; break;
    case EfiPciIoAttributeOperationSet: card->attributes = value; ++card->restores; break;
    }
    return EFI_SUCCESS;
}

EFI_STATUS LibLocateHandle(int type, EFI_GUID *guid, VOID *key,
                            UINTN *count, EFI_HANDLE **handles)
{
    UINTN i;
    assert(type == ByProtocol && guid->value == pci_guid.value && !key);
    ++enumeration_calls;
    if (EFI_ERROR(enumeration_status)) return enumeration_status;
    *count = gpu_count;
    *handles = gpu_count ? malloc(gpu_count * sizeof(**handles)) : NULL;
    assert(!gpu_count || *handles);
    for (i = 0; i < gpu_count; ++i) (*handles)[i] = &gpus[i].pci;
    return EFI_SUCCESS;
}

static EFI_STATUS handle_protocol(EFI_HANDLE handle, EFI_GUID *guid, VOID **out)
{
    if (guid->value == loaded_guid.value) {
        assert(handle == &loaded);
        *out = &loaded;
    } else if (guid->value == fs_guid.value) {
        assert(handle == &filesystem);
        *out = &filesystem;
    } else {
        struct mock_gpu *card = handle;
        assert(guid->value == pci_guid.value);
        *out = &card->pci;
    }
    return EFI_SUCCESS;
}
static EFI_STATUS close_file(EFI_FILE_HANDLE file)
{ assert(file == &root || file == &config_file); return EFI_SUCCESS; }
static EFI_STATUS read_file(EFI_FILE_HANDLE file, UINTN *size, VOID *buffer)
{
    UINTN length = strlen(config_text);
    assert(file == &config_file && *size >= length);
    if (EFI_ERROR(config_read_status)) return config_read_status;
    memcpy(buffer, config_text, length);
    *size = length;
    return EFI_SUCCESS;
}
static EFI_STATUS open_file(EFI_FILE_HANDLE file, EFI_FILE_HANDLE *out,
                             CHAR16 *path, UINT64 mode, UINT64 flags)
{
    assert(file == &root);
    if (!wcscmp(path, L"\\EFI\\CMPPREBOOT")) return EFI_NOT_FOUND;
    assert(!wcscmp(path, L"\\EFI\\CMPPREBOOT\\config.txt"));
    assert(mode == EFI_FILE_MODE_READ && flags == 0);
    if (!config_text) return EFI_NOT_FOUND;
    *out = &config_file;
    return EFI_SUCCESS;
}
static EFI_STATUS open_volume(EFI_FILE_IO_INTERFACE *fs, EFI_FILE_HANDLE *out)
{ assert(fs == &filesystem); *out = &root; return EFI_SUCCESS; }
static EFI_STATUS stall(UINTN us)
{ (void)us; return EFI_SUCCESS; }
static EFI_STATUS get_time(EFI_TIME *time, VOID *capabilities)
{ (void)time; (void)capabilities; return EFI_UNSUPPORTED; }


EFI_STATUS cmp_handoff_load(EFI_HANDLE image)
{
    cmp_boot_config boot;
    assert(image == &loaded && !enumeration_calls && !hardware_written);
    ++loads;
    loader_enabled = loader_configured;
    if (EFI_ERROR(load_status)) return load_status;
    if (boot_text && cmp_boot_config_parse(boot_text, strlen(boot_text), &boot))
        return EFI_INVALID_PARAMETER;
    return EFI_SUCCESS;
}
BOOLEAN cmp_handoff_enabled(VOID) { return loader_enabled; }
EFI_STATUS cmp_handoff_arm(cmp_handoff_log log)
{
    assert(log && !arms && !starts && enumeration_calls);
    ++arms;
    return arm_status;
}
EFI_STATUS cmp_handoff_start(VOID)
{
    assert(arms == 1 && !cancels);
    ++starts;
    if (!EFI_ERROR(start_status)) longjmp(boot_exit, 1);
    return start_status;
}
VOID cmp_handoff_cancel(VOID) { ++cancels; }
int cmp_efi_dma_allocate(void *context, size_t size, cmp_dma_buffer *buffer)
{ (void)context; (void)size; (void)buffer; assert(0); return -1; }
int cmp_efi_dma_flush(void *context, const cmp_dma_buffer *buffer)
{ (void)context; (void)buffer; assert(0); return -1; }
int cmp_efi_dma_release(void *context, cmp_dma_buffer *buffer)
{ (void)context; (void)buffer; assert(0); return -1; }
int cmp_recover_gpu(const cmp_recovery_io *io)
{
    struct mock_gpu *card = io->mmio.context;
    assert(arms == 0);
    ++card->recoveries;
    assert(!io->mmio.write(card, 0x200, 0));
    return 0;
}
int cmp_booter_prepare(const cmp_gpu_io *io, uint16_t device)
{
    struct mock_gpu *card = io->mmio.context;
    assert(device == card->device);
    ++card->initialized;
    return card->init_result;
}
int cmp_booter_enable_p2p(const cmp_gpu_io *io, uint16_t device)
{
    struct mock_gpu *card = io->mmio.context;
    assert(device == card->device && card->initialized == 1);
    ++card->p2p_calls;
    return card->p2p_result;
}
int cmp_apply_fuses(const cmp_config *config, const cmp_io *io)
{
    assert(!(config->present & ~CMP_PREBOOT_FIELDS));
    assert(!config->vram48 || !(config->present & 0x1ffu));
    ++gpu(io->context)->fuse_calls;
    return gpu(io->context)->fuse_result;
}
int cmp_initialize_memory(const cmp_config *config, const cmp_gpu_io *io)
{
    struct mock_gpu *card = io->mmio.context;
    assert(config->initialize && card->initialized == (config->vram48 ? 2 : 1));
    assert(!config->vram48 || iff_verifies == 1);
    ++card->memories;
    return card->memory_result;
}
int cmp_initialize_topology(const cmp_config *config, const cmp_gpu_io *io)
{ (void)config; (void)io; ++topology_calls; return topology_result ? CMP_INITIALIZE_TIMEOUT : CMP_INITIALIZE_OK; }
int cmp_prepare_capabilities(const cmp_config *config, const cmp_io *io)
{
    struct mock_gpu *card = io->context;
    assert(config->mig_prepare);
    assert((config->scope_all || config->ecid_low == card->ecid) &&
           card->fuse_calls && !starts && arms == 0);
    ++card->capabilities;
    return card->capability_result;
}
int cmp_repair_nafll(const cmp_config *config, const cmp_gpu_io *io)
{ (void)io; assert(config->nafll_repair); return CMP_INITIALIZE_OK; }
int cmp_apply_tpc_actions(const cmp_config *config, const cmp_gpu_io *io)
{ (void)io; assert(config->tpc128 || config->tpc_clear || config->tpc_clear2); return CMP_INITIALIZE_OK; }
int cmp_pcie_train(const cmp_recovery_io *endpoint, const cmp_recovery_io *parent, unsigned generation)
{ (void)endpoint; (void)parent; (void)generation; assert(0); return CMP_PCIE_UNSUPPORTED; }
int cmp_pcie_set_device(const cmp_recovery_io *io, unsigned device)
{
    assert(io->pci_read == identity_pci_read);
    gpu(io->mmio.context)->device = device;
    return CMP_PCIE_OK;
}
int cmp_pcie_set_subsystem(const cmp_recovery_io *io, unsigned subsystem)
{
    (void)subsystem;
    assert(io->pci_read == identity_pci_read);
    return CMP_PCIE_OK;
}
static void reset(UINTN cards)
{
    UINTN i;
    memset(&configs, 0, sizeof(configs));
    memset(applied_configs, 0, sizeof(applied_configs));
    config_enabled = hardware_written = FALSE;
    config_matches = config_seen = applied_count = 0;
    log_file = NULL;
    log_status = EFI_SUCCESS;
    memset(gpus, 0, sizeof(gpus));
    gpu_count = cards;
    for (i = 0; i < 2; ++i) {
        gpus[i].pci.Mem.Read = mem_read;
        gpus[i].pci.Mem.Write = mem_write;
        gpus[i].pci.Pci.Read = pci_read;
        gpus[i].pci.Pci.Write = pci_write;
        gpus[i].pci.GetLocation = location;
        gpus[i].pci.Attributes = attributes;
        gpus[i].ecid = (UINT32)i + 1;
        gpus[i].boot0 = 0x17000000;
        gpus[i].device = 0x2082;
        gpus[i].failing_offset = UINT32_MAX;
    }
    config_text = CARD_ONE "initialize=0x1\n---\n" CARD_TWO "initialize=0x1\n";
    boot_text = "loader=\\EFI\\BOOT\\BOOTX64.EFI\n";
    loader_enabled = FALSE;
    loader_configured = TRUE;
    enumeration_status = prepare_status = arm_status = arm_verify_status = start_status = load_status = EFI_SUCCESS;
    config_read_status = EFI_SUCCESS;
    enumeration_calls = freed_handles = loads = prepares = arms = starts = cancels = shutdowns = 0;
    end_matched = end_failed = degraded = locked = gpu_ends = 0;
    ui_initializations = ui_writes = ui_finishes = 0;
    end_status = EFI_SUCCESS;
    memset(gpu_end_status, 0, sizeof(gpu_end_status));
    root.Open = open_file;
    root.Close = config_file.Close = close_file;
    config_file.Read = read_file;
    filesystem.OpenVolume = open_volume;
    loaded.DeviceHandle = &filesystem;
    boot_services.HandleProtocol = handle_protocol;
    boot_services.Stall = stall;
    runtime_services.GetTime = get_time;
}
static EFI_STATUS boot(void)
{
    int exit = setjmp(boot_exit);
    if (exit) return exit == 1 ? EFI_SUCCESS : EFI_ABORTED;
    return efi_main(&loaded, NULL);
}

static void handed_off(UINTN matched, UINTN failed, EFI_STATUS status)
{
    assert(end_matched == matched && end_failed == failed && end_status == status);
    assert(loads == 1 && arms == 1 && starts == 1 && !cancels && !shutdowns);
    assert(ui_initializations == 1 && ui_writes && ui_finishes == 1);
}
int main(void)
{
    const char *outside[] = {"unknown", "typo", "unsupported_option"};
    const char *invalid[] = {
        CARD_ONE "unknown=0x1\n",
        CARD_ONE "tpc0=0x100\n",
        CARD_ONE "pcie=0x5\n",
        CARD_ONE "pcie=0x4\ngen4=0x1\n",
        CARD_ONE "tpc0=0x1\ntpc_clear=0x1\n",
        CARD_ONE "initialize=0x1\n---\n" CARD_TWO "unknown=0x1\n"
    };
    char text[512];
    UINT32 value;
    reset(1);
    assert(recovery_pci_read(&gpus[0].pci, 0x70c, 32, &value) != 0);
    assert(identity_pci_read(&gpus[0].pci, 0x70c, 32, &value) == 0 && value == 8);
    assert(identity_pci_read(&gpus[0].pci, 0xab4, 32, &value) == 0 && value == UINT32_MAX);
    assert(identity_pci_read(&gpus[0].pci, 0x100, 32, &value) != 0);
    assert(identity_pci_read(&gpus[0].pci, 0, 32, &value) == 0 && value == 0x208210de);
    gpus[0].failing_offset = 0x8870c;
    assert(identity_pci_read(&gpus[0].pci, 0x70c, 32, &value) != 0);
    gpus[0].pci_error = TRUE;
    assert(identity_pci_read(&gpus[0].pci, 0, 32, &value) != 0);
    reset(2);
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 0, EFI_SUCCESS);
    assert(gpus[0].initialized == 1 && gpus[1].initialized == 1);
    assert(gpus[0].memories == 1 && gpus[1].memories == 1);
    assert(!gpus[0].capabilities && !gpus[1].capabilities);
    reset(2);
    config_text = NULL;
    assert(boot() == EFI_SUCCESS);
    handed_off(0, 0, EFI_SUCCESS);
    assert(!hardware_written && !gpus[0].reads && !gpus[1].reads);
    reset(2);
    config_text = CARD_ONE;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 0, EFI_SUCCESS);
    assert(!hardware_written && !gpus[0].initialized && !gpus[1].initialized);
    reset(2);
    gpus[0].ecid = 3;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 0, EFI_SUCCESS);
    assert(!gpus[0].writes && gpus[1].memories == 1);
    reset(2);
    config_text = "version=1\nscope=all\ndevice=0x2082\ninitialize=0x1\nmig_prepare=0x1\n";
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 0, EFI_SUCCESS);
    assert(gpus[0].capabilities == 1 && gpus[1].capabilities == 1);
    for (unsigned fault = 0; fault < 4; ++fault) {
        reset(2);
        config_text = "version=1\nscope=all\ndevice=0x2082\ninitialize=0x1\nmig_prepare=0x1\n";
        for (unsigned card = 0; card < 2; ++card) {
            if (fault == 0) gpus[card].ecid = 0;
            if (fault == 1) gpus[card].unstable_ecid = TRUE;
            if (fault == 2) gpus[card].ecid = UINT32_MAX;
            if (fault == 3) gpus[card].ecid = 0xbadf0000;
        }
        assert(boot() == EFI_SUCCESS);
        handed_off(2, 0, EFI_SUCCESS);
        assert(gpus[0].memories == 1 && gpus[1].memories == 1);
        assert(gpus[0].capabilities == 1 && gpus[1].capabilities == 1);
    }
    for (unsigned read = 0; read < 14; ++read) {
        reset(2);
        config_text = "version=1\nscope=all\ndevice=0x2082\ninitialize=0x1\nmig_prepare=0x1\n";
        gpus[0].failing_read = 3 + read;
        assert(boot() == EFI_SUCCESS);
        handed_off(2, 1, EFI_DEVICE_ERROR);
        assert(gpu_end_status[0] == EFI_ABORTED);
        assert(!gpus[0].recoveries && !gpus[0].initialized && !gpus[0].memories);
        assert(!gpus[0].writes && !gpus[0].fuse_calls && !gpus[0].capabilities);
        assert(gpus[0].reads == gpus[0].failing_read && gpus[0].restores == 1);
        assert(gpus[1].memories == 1 && gpus[1].capabilities == 1);
    }
    reset(2);
    config_text = "\xef\xbb\xbf# 中文注释\nversion = 1\nscope = all\ndevice = 0X2082\n"
                  "initialize = 0X1\n---\necid=0X000000000000000000000001\ndevice=0x2082\n";
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 0, EFI_SUCCESS);
    assert(gpus[0].memories == 1 && gpus[1].memories == 1);
    reset(2);
    gpus[1].ecid = gpus[0].ecid;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 1, EFI_DEVICE_ERROR);
    assert(gpu_end_status[1] == EFI_INVALID_PARAMETER && !gpus[1].memories);
    reset(2);
    gpus[0].failing_offset = 0x82025c;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 1, EFI_DEVICE_ERROR);
    assert(!gpus[0].writes && gpus[1].memories == 1);
    reset(2);
    config_text = CARD_ONE "initialize=0x1\nmig_prepare=0x1\n---\n" CARD_TWO "initialize=0x1\n";
    gpus[0].capability_result = CMP_FUSES_VERIFY_FAILED;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 1, EFI_DEVICE_ERROR);
    assert(gpus[1].memories == 1);
    reset(2);
    gpus[0].init_result = CMP_BOOTER_IO_ERROR;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 1, EFI_DEVICE_ERROR);
    assert(!gpus[0].memories && !gpus[0].fuse_calls && gpus[1].memories == 1);
    reset(2);
    gpus[0].memory_result = CMP_INITIALIZE_TIMEOUT;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 1, EFI_DEVICE_ERROR);
    assert(!gpus[0].fuse_calls && gpus[1].memories == 1);
    reset(2);
    gpus[0].fuse_result = CMP_FUSES_ROLLBACK_FAILED;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 1, EFI_DEVICE_ERROR);
    assert(!gpus[0].restores && gpus[1].restores);
    reset(2);
    gpus[0].unstable_ecid = TRUE;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 1, EFI_DEVICE_ERROR);
    assert(!gpus[0].writes && gpus[1].memories == 1);
    reset(0);
    assert(boot() == EFI_SUCCESS);
    handed_off(0, 0, EFI_SUCCESS);
    assert(!degraded);
    reset(0);
    enumeration_status = EFI_NOT_FOUND;
    assert(boot() == EFI_SUCCESS);
    handed_off(0, 0, EFI_SUCCESS);
    assert(!degraded);
    for (size_t i = 0; i < sizeof(outside) / sizeof(outside[0]); ++i) {
        reset(2);
        snprintf(text, sizeof(text), CARD_ONE "%s=0x1\n", outside[i]);
        config_text = text;
        assert(boot() == EFI_SUCCESS);
        handed_off(0, 0, EFI_INVALID_PARAMETER);
        assert(!hardware_written && !gpus[0].reads && !gpus[1].reads);
    }
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        for (unsigned automatic_boot = 0; automatic_boot < 2; ++automatic_boot) {
            reset(2);
            config_text = invalid[i];
            if (automatic_boot) boot_text = NULL;
            assert(boot() == EFI_SUCCESS);
            handed_off(0, 0, EFI_INVALID_PARAMETER);
            assert(!config_enabled && !hardware_written && degraded == 1);
            assert(!gpus[0].reads && !gpus[1].reads);
        }
    }
    reset(2);
    config_read_status = EFI_DEVICE_ERROR;
    assert(boot() == EFI_SUCCESS);
    handed_off(0, 0, EFI_DEVICE_ERROR);
    assert(!hardware_written && !gpus[0].reads && !gpus[1].reads);
    reset(2);
    boot_text = "unknown=1\n";
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 0, EFI_SUCCESS);
    assert(gpus[0].memories == 1 && gpus[1].memories == 1);
    reset(2);
    config_text = invalid[0];
    boot_text = "unknown=1\n";
    assert(boot() == EFI_SUCCESS);
    handed_off(0, 0, EFI_INVALID_PARAMETER);
    assert(!hardware_written);
    reset(2);
    loader_configured = FALSE;
    load_status = EFI_UNSUPPORTED;
    assert(boot() == EFI_UNSUPPORTED);
    assert(!hardware_written && !enumeration_calls && !arms && !starts);
    reset(2);
    boot_text = NULL;
    assert(boot() == EFI_SUCCESS && hardware_written && enumeration_calls);
    handed_off(2, 0, EFI_SUCCESS);
    assert(gpus[0].memories == 1 && gpus[1].memories == 1);
    reset(2);
    arm_status = EFI_SECURITY_VIOLATION;
    assert(boot() == EFI_SECURITY_VIOLATION && hardware_written && enumeration_calls);
    assert(gpus[0].memories == 1 && gpus[1].memories == 1);
    reset(2);
    start_status = EFI_ABORTED;
    assert(boot() == EFI_ABORTED && starts == 1 && !shutdowns);
    reset(1);
    config_text = CARD_ONE "pci_device_id=0x1234\nsubsystem_id=0x5678\n";
    assert(boot() == EFI_SUCCESS);
    assert(gpus[0].device == 0x1234 && !gpus[0].initialized);

    /* P2P enable, disable override, and fault isolation */
    reset(2);
    config_text = "version=1\nscope=all\ndevice=0x2082\np2p=0x1\n"
                  "---\n" CARD_TWO "p2p=0x0\n";
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 0, EFI_SUCCESS);
    assert(gpus[0].initialized == 1 && gpus[0].p2p_calls == 1 && gpus[0].fuse_calls == 1);
    assert(!gpus[1].initialized && !gpus[1].p2p_calls && gpus[1].fuse_calls == 1);

    reset(2);
    config_text = "version=1\nscope=all\ndevice=0x2082\np2p=0x1\n";
    gpus[0].p2p_result = CMP_BOOTER_UNSAFE;
    assert(boot() == EFI_SUCCESS);
    handed_off(2, 1, EFI_DEVICE_ERROR);
    assert(gpus[0].p2p_calls == 1 && !gpus[0].restores);
    assert(gpus[1].p2p_calls == 1 && gpus[1].restores == 1);

    /* vram48: success, then a failure at each stage puts the factory records back. */
    for (int stage = 0; stage < 6; ++stage) {
        reset(1);
        iff_arms = iff_verifies = iff_disarms = resets = topology_calls = 0;
        arm_result = stage == 1 ? CMP_IFF_VERIFY_FAILED : 0;
        reset_result = stage == 2 ? CMP_RECOVERY_TIMEOUT : 0;
        verify_result = stage == 3 ? CMP_IFF_VERIFY_FAILED : 0;
        gpus[0].memory_result = stage == 4 ? CMP_INITIALIZE_VERIFY_FAILED : 0;
        topology_result = stage == 5;
        config_text = CARD_ONE "initialize=0x1\nvram48=0x1\ngpc=0x0\ntpc5=0x10\n";
        assert(boot() == EFI_SUCCESS);
        handed_off(1, stage ? 1 : 0, stage ? EFI_DEVICE_ERROR : EFI_SUCCESS);
        assert(iff_arms == 1 && iff_disarms == (stage ? 1 : 0));
        assert(resets == (stage == 0 || stage == 1 ? 1 : 2));
        assert(gpus[0].memories == (stage == 0 || stage >= 4 ? 1 : 0));
        assert(topology_calls == (stage == 0 || stage == 5 ? 1 : 0));
    }
    return 0;
}
