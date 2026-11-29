#include <efi.h>
#include <efilib.h>
#include "handoff.h"
#include "boot_config.h"

static EFI_GUID loaded_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
static EFI_GUID global_guid = EFI_GLOBAL_VARIABLE;
static cmp_boot_config boot_config;
static EFI_HANDLE parent_image, esp, loader_image;
static EFI_DEVICE_PATH *self_path;
static BOOLEAN enabled, automatic, order_loaded, current_known;
static UINT16 current_boot;
static UINT8 *boot_order, *selected_option;
static UINTN order_size, order_position;
static cmp_handoff_log handoff_log;

static UINT16 read16(const UINT8 *p)
{
    return (UINT16)(p[0] | ((UINT16)p[1] << 8));
}

static BOOLEAN valid_path(const UINT8 *path, UINTN size)
{
    UINTN position = 0;
    while (size - position >= 4) {
        const UINT8 *node = path + position;
        UINTN length = read16(node + 2);
        if (length < 4 || length > size - position) return FALSE;
        if (node[0] == 4 && node[1] == 4 &&
            (length < 6 || (length & 1) || read16(node + length - 2))) return FALSE;
        position += length;
        if (node[0] == 0x7f) {
            if (length != 4) return FALSE;
            if (node[1] == 0xff) return position == size;
            if (node[1] != 1) return FALSE;
        }
    }
    return FALSE;
}

static BOOLEAN same_path(EFI_DEVICE_PATH *left, EFI_DEVICE_PATH *right)
{
    const UINT8 *a = (const UINT8 *)left, *b = (const UINT8 *)right;
    UINTN size, position = 0;
    if (!left || !right) return FALSE;
    size = DevicePathSize(left);
    if (size != DevicePathSize(right)) return FALSE;
    while (position < size) {
        UINTN length = read16(a + position + 2), i;
        if (length < 4 || length > size - position) return FALSE;
        for (i = 0; i < 4; ++i)
            if (a[position + i] != b[position + i]) return FALSE;
        if (a[position] == 4 && a[position + 1] == 4) {
            for (i = 4; i + 1 < length; i += 2) {
                UINT16 x = read16(a + position + i), y = read16(b + position + i);
                if (x >= 'a' && x <= 'z') x -= 'a' - 'A';
                if (y >= 'a' && y <= 'z') y -= 'a' - 'A';
                if (x != y) return FALSE;
            }
        } else {
            for (i = 4; i < length; ++i)
                if (a[position + i] != b[position + i]) return FALSE;
        }
        position += length;
    }
    return TRUE;
}

static VOID release_option(VOID)
{
    if (selected_option) FreePool(selected_option);
    selected_option = NULL;
}

static VOID release_order(VOID)
{
    if (boot_order) FreePool(boot_order);
    boot_order = NULL;
    order_size = order_position = 0;
}

BOOLEAN cmp_handoff_enabled(VOID)
{
    return enabled;
}

EFI_STATUS cmp_handoff_load(EFI_HANDLE image)
{
    EFI_LOADED_IMAGE *loaded;
    EFI_FILE_IO_INTERFACE *fs;
    EFI_FILE_HANDLE root, file;
    EFI_STATUS status, closed;
    CHAR8 data[CMP_BOOT_CONFIG_MAX + 1];
    UINTN size = sizeof(data);
    cmp_handoff_cancel();
    enabled = automatic = order_loaded = current_known = FALSE;
    handoff_log = NULL;
    status = uefi_call_wrapper(BS->HandleProtocol, 3, image, &loaded_guid, (VOID **)&loaded);
    if (EFI_ERROR(status)) return status;
    parent_image = image;
    esp = loaded->DeviceHandle;
    self_path = loaded->FilePath;
    enabled = automatic = TRUE;
    status = uefi_call_wrapper(BS->HandleProtocol, 3, esp, &fs_guid, (VOID **)&fs);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(fs->OpenVolume, 2, fs, &root);
    if (EFI_ERROR(status)) return status;
    status = uefi_call_wrapper(root->Open, 5, root, &file,
        L"\\EFI\\CMPPREBOOT\\boot.cfg", EFI_FILE_MODE_READ, 0);
    closed = uefi_call_wrapper(root->Close, 1, root);
    if (status == EFI_NOT_FOUND && !EFI_ERROR(closed)) return EFI_SUCCESS;
    if (EFI_ERROR(status)) return status;
    if (EFI_ERROR(closed)) {
        uefi_call_wrapper(file->Close, 1, file);
        return closed;
    }
    status = uefi_call_wrapper(file->Read, 3, file, &size, data);
    closed = uefi_call_wrapper(file->Close, 1, file);
    if (EFI_ERROR(status)) return status;
    if (EFI_ERROR(closed)) return closed;
    if (cmp_boot_config_parse((const char *)data, size, &boot_config)) return EFI_INVALID_PARAMETER;
    automatic = FALSE;
    return EFI_SUCCESS;
}

VOID cmp_handoff_cancel(VOID)
{
    if (loader_image) {
        uefi_call_wrapper(BS->UnloadImage, 1, loader_image);
        loader_image = NULL;
    }
    release_option();
    release_order();
}

static BOOLEAN same_partition(const UINT8 *a, const UINT8 *b)
{
    UINTN i, signature_size;
    if (read16(b + 2) != 42 || a[40] != b[40] || a[41] != b[41]) return FALSE;
    if (a[41] == 2) signature_size = 16;
    else if (a[41] == 1) {
        signature_size = 4;
        for (i = 4; i < 8; ++i) if (a[i] != b[i]) return FALSE;
    } else return FALSE;
    for (i = 24; i < 24 + signature_size; ++i) if (a[i] != b[i]) return FALSE;
    return TRUE;
}

static EFI_DEVICE_PATH *expand_partition_path(EFI_DEVICE_PATH *path)
{
    const UINT8 *short_path = (const UINT8 *)path;
    EFI_HANDLE *handles = NULL;
    EFI_DEVICE_PATH *expanded = NULL;
    UINTN count = 0, i;
    if (short_path[0] != 4 || short_path[1] != 1 || read16(short_path + 2) != 42)
        return NULL;
    /* LoadImage need not resolve the HD() short forms stored in Boot####. */
    if (EFI_ERROR(LibLocateHandle(ByProtocol, &fs_guid, NULL, &count, &handles)))
        return NULL;
    for (i = 0; i < count && !expanded; ++i) {
        EFI_DEVICE_PATH *volume = DevicePathFromHandle(handles[i]);
        UINTN size = volume ? DevicePathSize(volume) : 0, position = 0;
        const UINT8 *bytes = (const UINT8 *)volume;
        while (size - position >= 4) {
            const UINT8 *node = bytes + position;
            UINTN length = read16(node + 2);
            if (length < 4 || length > size - position || node[0] == 0x7f) break;
            if (node[0] == 4 && node[1] == 1 && same_partition(short_path, node)) {
                expanded = AppendDevicePath(volume, (EFI_DEVICE_PATH *)(short_path + 42));
                break;
            }
            position += length;
        }
    }
    if (handles) FreePool(handles);
    return expanded;
}

static EFI_STATUS load_image(EFI_DEVICE_PATH *path, VOID *options, UINTN options_size)
{
    EFI_LOADED_IMAGE *loaded;
    EFI_STATUS status;
    status = uefi_call_wrapper(BS->LoadImage, 6, automatic, parent_image, path, NULL, 0, &loader_image);
    if (EFI_ERROR(status)) goto failed;
    status = uefi_call_wrapper(BS->HandleProtocol, 3, loader_image, &loaded_guid, (VOID **)&loaded);
    if (EFI_ERROR(status)) goto failed;
    if (loaded->DeviceHandle == esp && same_path(loaded->FilePath, self_path)) {
        status = EFI_INVALID_PARAMETER;
        handoff_log(L"HANDOFF skipping own image\r\n");
        goto failed;
    }
    loaded->LoadOptions = options_size ? options : NULL;
    loaded->LoadOptionsSize = (UINT32)options_size;
    return EFI_SUCCESS;
failed:
    if (loader_image) uefi_call_wrapper(BS->UnloadImage, 1, loader_image);
    loader_image = NULL;
    return status;
}

static VOID load_order(VOID)
{
    UINTN size = 0, i;
    UINT8 *current = LibGetVariableAndSize(L"BootCurrent", &global_guid, &size);
    if (current && size == 2) {
        current_boot = read16(current);
        current_known = TRUE;
    }
    if (current) FreePool(current);
    boot_order = LibGetVariableAndSize(L"BootOrder", &global_guid, &order_size);
    order_loaded = TRUE;
    if (!boot_order || (order_size & 1)) {
        release_order();
        return;
    }
    if (current_known) {
        for (i = 0; i < order_size; i += 2) {
            if (read16(boot_order + i) == current_boot) {
                order_position = i + 2;
                break;
            }
        }
    }
}

static EFI_STATUS load_next(VOID)
{
    static const CHAR16 hex[] = L"0123456789ABCDEF";
    if (!order_loaded) load_order();
    while (order_position < order_size) {
        CHAR16 name[] = L"Boot0000";
        UINT16 number = read16(boot_order + order_position);
        UINTN size = 0, position, path_size, i;
        UINT8 *option;
        EFI_STATUS status;
        EFI_DEVICE_PATH *path, *expanded;
        order_position += 2;
        if (current_known && number == current_boot) continue;
        for (i = 0; i < 4; ++i) name[4 + i] = hex[(number >> (12 - 4 * i)) & 0xf];
        option = LibGetVariableAndSize(name, &global_guid, &size);
        if (!option) continue;
        if (size < 8 || !(option[0] & 1)) {
            FreePool(option);
            continue;
        }
        path_size = read16(option + 4);
        position = 6;
        while (size - position >= 2 && read16(option + position)) position += 2;
        if (size - position < 2) {
            FreePool(option);
            continue;
        }
        position += 2;
        if (path_size > size - position || !valid_path(option + position, path_size) ||
            size - position - path_size > UINT32_MAX) {
            handoff_log(L"HANDOFF skip malformed %s\r\n", name);
            FreePool(option);
            continue;
        }
        handoff_log(L"HANDOFF BootOrder trying %s\r\n", name);
        path = (EFI_DEVICE_PATH *)(option + position);
        expanded = expand_partition_path(path);
        if (expanded) handoff_log(L"HANDOFF %s resolved partition device path\r\n", name);
        status = load_image(expanded ? expanded : path, option + position + path_size,
                            size - position - path_size);
        if (expanded) FreePool(expanded);
        if (!EFI_ERROR(status)) {
            selected_option = option;
            return EFI_SUCCESS;
        }
        handoff_log(L"HANDOFF %s load failed: %r; continuing\r\n", name, status);
        FreePool(option);
    }
    release_order();
    handoff_log(L"HANDOFF no remaining boot entry; returning to firmware\r\n");
    return EFI_NOT_FOUND;
}

EFI_STATUS cmp_handoff_arm(cmp_handoff_log log)
{
    EFI_DEVICE_PATH *path;
    EFI_STATUS status;
    if (!enabled) return EFI_NOT_READY;
    if (loader_image) return EFI_SUCCESS;
    handoff_log = log;
    if (automatic) {
        log(L"HANDOFF automatic boot; continuing after BootCurrent in BootOrder\r\n");
        load_next();
        return EFI_SUCCESS;
    }
    log(L"HANDOFF direct UEFI loader=%s options-bytes=%d\r\n",
        boot_config.loader, boot_config.options_bytes);
    path = FileDevicePath(esp, (CHAR16 *)boot_config.loader);
    if (!path) return EFI_OUT_OF_RESOURCES;
    status = load_image(path, boot_config.options, boot_config.options_bytes);
    FreePool(path);
    return status;
}

EFI_STATUS cmp_handoff_start(VOID)
{
    EFI_STATUS status;
    if (!enabled || (!loader_image && !automatic)) return EFI_NOT_READY;
    while (loader_image) {
        status = uefi_call_wrapper(BS->StartImage, 3, loader_image, NULL, NULL);
        /* UEFI unloads an application image when its entry point returns. */
        loader_image = NULL;
        release_option();
        if (!automatic) return status;
        handoff_log(L"HANDOFF boot entry returned: %r; continuing\r\n", status);
        if (EFI_ERROR(load_next())) break;
    }
    release_order();
    return EFI_SUCCESS;
}
