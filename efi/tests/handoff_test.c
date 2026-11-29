#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../handoff.c"

static EFI_BOOT_SERVICES services;
EFI_BOOT_SERVICES *BS = &services;
static EFI_LOADED_IMAGE self, next;
static EFI_FILE_IO_INTERFACE fs, other_fs;
static struct efi_file root, file;
static const char *contents;
static EFI_STATUS open_result, load_result, protocol_result, start_result;
static EFI_STATUS read_result, root_close_result, file_close_result;
static unsigned loads, starts, unloads, closes, allocations;
static unsigned load_fail_at, start_fail_at;
static BOOLEAN partial_load, other_device;
static UINT8 own_path[256];
static UINT8 volume_path[50], other_volume_path[50];
static unsigned expansions, unexpanded_loads;
static char loaded_names[16][128];
static UINT8 expected_options[32];
static UINTN expected_options_size;
static struct {
    CHAR16 name[16];
    UINT8 data[1024];
    UINTN size;
} variables[16];
static unsigned variable_count;

static VOID *allocate(UINTN size)
{
    VOID *p = malloc(size ? size : 1);
    assert(p);
    ++allocations;
    return p;
}
VOID FreePool(VOID *pointer)
{
    assert(pointer && allocations);
    --allocations;
    free(pointer);
}
static void put16(UINT8 *p, UINT16 value)
{ p[0] = value & 0xff; p[1] = value >> 8; }
static UINTN make_path(UINT8 *out, const char *text)
{
    UINTN i, length = 4 + 2 * (strlen(text) + 1);
    out[0] = 4; out[1] = 4; put16(out + 2, (UINT16)length);
    for (i = 0; i <= strlen(text); ++i) put16(out + 4 + 2 * i, (UINT16)text[i]);
    out[length] = 0x7f; out[length + 1] = 0xff; put16(out + length + 2, 4);
    return length + 4;
}
UINTN DevicePathSize(EFI_DEVICE_PATH *path)
{
    const UINT8 *p = (const UINT8 *)path;
    UINTN size = 0;
    do {
        UINTN length = read16(p + size + 2);
        assert(length >= 4);
        size += length;
    } while (p[size - 4] != 0x7f || p[size - 3] != 0xff);
    return size;
}
EFI_STATUS LibLocateHandle(int type, EFI_GUID *guid, VOID *key,
                           UINTN *count, EFI_HANDLE **handles)
{
    assert(type == ByProtocol && guid->value == fs_guid.value && !key);
    *count = 2;
    *handles = allocate(2 * sizeof(EFI_HANDLE));
    (*handles)[0] = &other_fs;
    (*handles)[1] = &fs;
    return EFI_SUCCESS;
}
EFI_DEVICE_PATH *DevicePathFromHandle(EFI_HANDLE handle)
{
    assert(handle == &fs || handle == &other_fs);
    return (EFI_DEVICE_PATH *)(handle == &fs ? volume_path : other_volume_path);
}
EFI_DEVICE_PATH *AppendDevicePath(EFI_DEVICE_PATH *left, EFI_DEVICE_PATH *right)
{
    UINTN prefix = DevicePathSize(left) - 4, suffix = DevicePathSize(right);
    UINT8 *result = allocate(prefix + suffix);
    memcpy(result, left, prefix);
    memcpy(result + prefix, right, suffix);
    ++expansions;
    return (EFI_DEVICE_PATH *)result;
}
EFI_DEVICE_PATH *FileDevicePath(EFI_HANDLE device, CHAR16 *path)
{
    UINT8 data[1024];
    char text[256];
    UINT16 *input = (UINT16 *)path;
    UINTN i = 0, size;
    VOID *result;
    assert(device == &fs);
    do { text[i] = (char)input[i]; } while (input[i++]);
    size = make_path(data, text);
    result = allocate(size);
    memcpy(result, data, size);
    return result;
}
VOID *LibGetVariableAndSize(CHAR16 *name, EFI_GUID *guid, UINTN *size)
{
    assert(guid->value == global_guid.value);
    *size = 0;
    for (unsigned i = 0; i < variable_count; ++i) {
        if (!wcscmp(name, variables[i].name)) {
            VOID *result = allocate(variables[i].size);
            *size = variables[i].size;
            memcpy(result, variables[i].data, *size);
            return result;
        }
    }
    return NULL;
}
static unsigned add_variable(const CHAR16 *name, const VOID *data, UINTN size)
{
    unsigned i = variable_count++;
    assert(i < 16 && size <= sizeof(variables[i].data));
    wcscpy(variables[i].name, name);
    memcpy(variables[i].data, data, size);
    variables[i].size = size;
    return i;
}
static void set_order(const UINT16 *order, UINTN count, int current)
{
    UINT8 data[64];
    assert(count <= 32);
    for (UINTN i = 0; i < count; ++i) put16(data + 2 * i, order[i]);
    add_variable(L"BootOrder", data, count * 2);
    if (current >= 0) {
        put16(data, (UINT16)current);
        add_variable(L"BootCurrent", data, 2);
    }
}
static unsigned add_option(unsigned number, const char *path, BOOLEAN active,
                           const VOID *options, UINTN options_size)
{
    UINT8 data[1024] = {0};
    CHAR16 name[16];
    UINTN path_size = make_path(data + 8, path);
    swprintf(name, 16, L"Boot%04X", number);
    data[0] = active ? 1 : 0;
    put16(data + 4, (UINT16)path_size);
    if (options_size) memcpy(data + 8 + path_size, options, options_size);
    return add_variable(name, data, 8 + path_size + options_size);
}
static unsigned add_partition_option(unsigned number, const char *path)
{
    unsigned index = add_option(number, path, TRUE, NULL, 0);
    UINT8 *data = variables[index].data;
    memmove(data + 50, data + 8, variables[index].size - 8);
    memcpy(data + 8, volume_path + 4, 42);
    put16(data + 4, read16(data + 4) + 42);
    variables[index].size += 42;
    return index;
}
static EFI_STATUS protocol(EFI_HANDLE handle, EFI_GUID *guid, VOID **out)
{
    if (guid->value == loaded_guid.value) {
        if (handle == &next && EFI_ERROR(protocol_result)) return protocol_result;
        assert(handle == &self || handle == &next);
        *out = handle;
    } else {
        assert(guid->value == fs_guid.value && handle == &fs);
        *out = &fs;
    }
    return EFI_SUCCESS;
}
static EFI_STATUS volume(EFI_FILE_IO_INTERFACE *source, EFI_FILE_HANDLE *out)
{ assert(source == &fs); *out = &root; return EFI_SUCCESS; }
static EFI_STATUS open_file(EFI_FILE_HANDLE source, EFI_FILE_HANDLE *out,
                             CHAR16 *path, UINT64 mode, UINT64 attributes)
{
    assert(source == &root && !wcscmp(path, L"\\EFI\\CMPPREBOOT\\boot.cfg"));
    assert(mode == EFI_FILE_MODE_READ && !attributes);
    *out = &file;
    return open_result;
}
static EFI_STATUS close_file(EFI_FILE_HANDLE source)
{
    assert(source == &root || source == &file);
    ++closes;
    return source == &root ? root_close_result : file_close_result;
}
static EFI_STATUS read_file(EFI_FILE_HANDLE source, UINTN *size, VOID *out)
{
    size_t length = strlen(contents);
    assert(source == &file && length <= *size);
    if (EFI_ERROR(read_result)) return read_result;
    memcpy(out, contents, length);
    *size = length;
    return EFI_SUCCESS;
}
static EFI_STATUS load(BOOLEAN policy, EFI_HANDLE parent, EFI_DEVICE_PATH *path,
                        VOID *source, UINTN bytes, EFI_HANDLE *out)
{
    UINT8 *p = (UINT8 *)path;
    UINTN size, i;
    EFI_STATUS status;
    assert(policy == automatic);
    assert(parent == &self && !source && !bytes && loads < 16);
    if (p[0] == 4 && p[1] == 1) {
        ++unexpanded_loads;
        return EFI_NOT_FOUND;
    }
    while (!(p[0] == 4 && p[1] == 4)) {
        assert(p[0] != 0x7f && read16(p + 2) >= 4);
        p += read16(p + 2);
    }
    size = DevicePathSize((EFI_DEVICE_PATH *)p);
    for (i = 0; read16(p + 4 + i * 2); ++i) {
        assert(i < sizeof(loaded_names[0]) - 1);
        loaded_names[loads][i] = (char)read16(p + 4 + i * 2);
    }
    loaded_names[loads][i] = 0;
    ++loads;
    status = loads == load_fail_at ? EFI_SECURITY_VIOLATION : load_result;
    if (!EFI_ERROR(status) || partial_load) {
        assert(!next.FilePath);
        next.FilePath = malloc(size);
        assert(next.FilePath);
        memcpy(next.FilePath, p, size);
        next.DeviceHandle = other_device ? &other_fs : &fs;
        *out = &next;
    }
    return status;
}
static EFI_STATUS unload(EFI_HANDLE image)
{
    assert(image == &next && next.FilePath);
    free(next.FilePath); next.FilePath = NULL;
    ++unloads;
    return EFI_SUCCESS;
}
static EFI_STATUS start(EFI_HANDLE image, UINTN *size, CHAR16 **data)
{
    assert(image == &next && !size && !data);
    assert(next.LoadOptionsSize == expected_options_size);
    assert(!expected_options_size || !memcmp(next.LoadOptions, expected_options, expected_options_size));
    free(next.FilePath); next.FilePath = NULL;
    ++starts;
    return starts == start_fail_at ? EFI_ABORTED : start_result;
}
static VOID log_boot(CHAR16 *format, ...) { assert(format); }
static void reset(void)
{
    cmp_handoff_cancel();
    assert(!allocations && !next.FilePath);
    memset(&boot_config, 0, sizeof(boot_config));
    memset(&next, 0, sizeof(next));
    memset(loaded_names, 0, sizeof(loaded_names));
    memset(volume_path, 0, sizeof(volume_path));
    volume_path[0] = 1; volume_path[1] = 1; put16(volume_path + 2, 4);
    volume_path[4] = 4; volume_path[5] = 1; put16(volume_path + 6, 42);
    volume_path[8] = 2;
    volume_path[28] = 0x55;
    volume_path[44] = volume_path[45] = 2;
    volume_path[46] = 0x7f; volume_path[47] = 0xff; put16(volume_path + 48, 4);
    memcpy(other_volume_path, volume_path, sizeof(volume_path));
    other_volume_path[28] ^= 1;
    expansions = unexpanded_loads = 0;
    enabled = automatic = order_loaded = current_known = FALSE;
    parent_image = esp = loader_image = NULL;
    self.DeviceHandle = &fs;
    make_path(own_path, "\\EFI\\CMPPREBOOT\\CMPBOOT.EFI");
    self.FilePath = (EFI_DEVICE_PATH *)own_path;
    fs.OpenVolume = volume;
    root.Open = open_file;
    root.Close = file.Close = close_file;
    file.Read = read_file;
    services.HandleProtocol = protocol;
    services.LoadImage = load;
    services.UnloadImage = unload;
    services.StartImage = start;
    contents = "loader=\\EFI\\OS\\loader.efi\noptions=quiet\n";
    open_result = load_result = protocol_result = start_result = EFI_SUCCESS;
    read_result = root_close_result = file_close_result = EFI_SUCCESS;
    loads = starts = unloads = closes = variable_count = 0;
    load_fail_at = start_fail_at = 0;
    partial_load = other_device = FALSE;
    expected_options_size = 12;
    for (UINTN i = 0; i < 6; ++i) put16(expected_options + 2 * i, "quiet"[i]);
}
static void auto_boot(void)
{
    open_result = EFI_NOT_FOUND;
    assert(cmp_handoff_load(&self) == EFI_SUCCESS && enabled && automatic);
    assert(cmp_handoff_arm(log_boot) == EFI_SUCCESS);
    assert(cmp_handoff_start() == EFI_SUCCESS);
    assert(!allocations && !loader_image);
}
int main(void)
{
    unsigned option;
    const UINT16 order[] = {8, 4, 1, 2};
    const char *invalid[] = {
        "options=quiet\n",
        "loader=\\EFI\\OS\\loader.efi\nunknown=1\n",
        "loader=\\EFI\\OS\\loader.efi\nloader=\\EFI\\OS\\other.efi\n"
    };
    reset();
    assert(cmp_handoff_arm(log_boot) == EFI_NOT_READY);
    assert(cmp_handoff_start() == EFI_NOT_READY);
    assert(cmp_handoff_load(&self) == EFI_SUCCESS && enabled && closes == 2);
    assert(cmp_handoff_arm(log_boot) == EFI_SUCCESS && loads == 1);
    assert(cmp_handoff_arm(log_boot) == EFI_SUCCESS && loads == 1);
    assert(next.LoadOptionsSize == 6 * sizeof(uint16_t));
    assert(!memcmp(next.LoadOptions, boot_config.options, next.LoadOptionsSize));
    assert(cmp_handoff_start() == EFI_SUCCESS && starts == 1 && !unloads);
    assert(cmp_handoff_start() == EFI_NOT_READY);
    reset();
    assert(cmp_handoff_load(&self) == EFI_SUCCESS);
    assert(cmp_handoff_arm(log_boot) == EFI_SUCCESS);
    cmp_handoff_cancel(); cmp_handoff_cancel();
    assert(unloads == 1 && !starts && !allocations);
    for (unsigned fault = 0; fault < 7; ++fault) {
        reset(); expected_options_size = 0;
        set_order(order, 4, 4);
        add_option(1, "\\EFI\\OS\\fallback.efi", TRUE, NULL, 0);
        if (fault < 3) contents = invalid[fault];
        if (fault == 3) open_result = EFI_DEVICE_ERROR;
        if (fault == 4) read_result = EFI_DEVICE_ERROR;
        if (fault == 5) root_close_result = EFI_DEVICE_ERROR;
        if (fault == 6) file_close_result = EFI_DEVICE_ERROR;
        assert(cmp_handoff_load(&self) == (fault < 3 ? EFI_INVALID_PARAMETER : EFI_DEVICE_ERROR));
        assert(enabled && automatic);
        assert(cmp_handoff_arm(log_boot) == EFI_SUCCESS);
        assert(cmp_handoff_start() == EFI_SUCCESS);
        assert(loads == 1 && starts == 1 && !allocations && !loader_image);
        assert(!strcmp(loaded_names[0], "\\EFI\\OS\\fallback.efi"));
    }
    reset();
    assert(cmp_handoff_load(&self) == EFI_SUCCESS);
    load_result = EFI_SECURITY_VIOLATION;
    assert(cmp_handoff_arm(log_boot) == EFI_SECURITY_VIOLATION && !loader_image);
    assert(!unloads && !starts);
    reset();
    assert(cmp_handoff_load(&self) == EFI_SUCCESS);
    load_result = EFI_SECURITY_VIOLATION; partial_load = TRUE;
    assert(cmp_handoff_arm(log_boot) == EFI_SECURITY_VIOLATION && unloads == 1);
    reset();
    assert(cmp_handoff_load(&self) == EFI_SUCCESS);
    protocol_result = EFI_UNSUPPORTED;
    assert(cmp_handoff_arm(log_boot) == EFI_UNSUPPORTED && !loader_image && unloads == 1);
    reset();
    contents = "loader=\\EFI\\OS\\loader.efi\n";
    expected_options_size = 0;
    assert(cmp_handoff_load(&self) == EFI_SUCCESS);
    assert(cmp_handoff_arm(log_boot) == EFI_SUCCESS);
    assert(!next.LoadOptions && !next.LoadOptionsSize);
    start_result = EFI_ABORTED;
    assert(cmp_handoff_start() == EFI_ABORTED && !loader_image && !unloads);
    reset();
    contents = "loader=\\efi\\cmppreboot\\cmpboot.efi\n";
    assert(cmp_handoff_load(&self) == EFI_SUCCESS);
    assert(cmp_handoff_arm(log_boot) == EFI_INVALID_PARAMETER && unloads == 1 && !starts);

    reset(); expected_options_size = 0;
    set_order(order, 4, 4);
    add_partition_option(1, "\\EFI\\OS\\one.efi");
    auto_boot();
    assert(expansions == 1 && !unexpanded_loads && starts == 1);
    reset(); expected_options_size = 0;
    set_order(order, 4, 4);
    option = add_partition_option(1, "\\EFI\\OS\\one.efi");
    variables[option].data[12] ^= 1;
    auto_boot();
    assert(expansions == 1 && starts == 1);
    reset(); expected_options_size = 0;
    volume_path[44] = volume_path[45] = 1;
    set_order(order, 4, 4);
    add_partition_option(1, "\\EFI\\OS\\one.efi");
    auto_boot();
    assert(expansions == 1 && starts == 1);
    reset(); expected_options_size = 0;
    volume_path[44] = volume_path[45] = 1;
    set_order(order, 4, 4);
    option = add_partition_option(1, "\\EFI\\OS\\one.efi");
    variables[option].data[12] ^= 1;
    auto_boot();
    assert(!expansions && unexpanded_loads == 1 && !starts);
    reset(); expected_options_size = 0;
    set_order(order, 4, 4);
    option = add_partition_option(1, "\\EFI\\OS\\missing.efi");
    variables[option].data[32] ^= 2;
    add_option(2, "\\EFI\\OS\\two.efi", TRUE, NULL, 0);
    auto_boot();
    assert(!expansions && unexpanded_loads == 1 && starts == 1);
    reset(); expected_options_size = 0;
    set_order((UINT16[]){4, 3, 1}, 3, 4);
    add_partition_option(3, "\\efi\\cmppreboot\\cmpboot.efi");
    add_partition_option(1, "\\EFI\\OS\\one.efi");
    auto_boot();
    assert(expansions == 2 && starts == 1 && unloads == 1);

    reset(); expected_options_size = 0;
    set_order(order, 4, 4);
    add_option(8, "\\EFI\\OS\\earlier.efi", TRUE, NULL, 0);
    add_option(1, "\\EFI\\OS\\one.efi", TRUE, NULL, 0);
    add_option(2, "\\EFI\\OS\\two.efi", TRUE, NULL, 0);
    start_fail_at = 1;
    auto_boot();
    assert(loads == 2 && starts == 2);
    assert(!strcmp(loaded_names[0], "\\EFI\\OS\\one.efi"));
    assert(!strcmp(loaded_names[1], "\\EFI\\OS\\two.efi"));
    reset(); expected_options_size = 0;
    set_order(order, 4, 4);
    add_option(1, "\\EFI\\OS\\bad.efi", TRUE, NULL, 0);
    add_option(2, "\\EFI\\OS\\two.efi", TRUE, NULL, 0);
    load_fail_at = 1; partial_load = TRUE;
    auto_boot();
    assert(loads == 2 && starts == 1 && unloads == 1);
    reset(); expected_options_size = 0;
    set_order((UINT16[]){4, 4, 3, 1}, 4, 4);
    add_option(3, "\\efi\\cmppreboot\\cmpboot.efi", TRUE, NULL, 0);
    add_option(1, "\\EFI\\OS\\one.efi", TRUE, NULL, 0);
    auto_boot();
    assert(loads == 2 && starts == 1 && unloads == 1);
    reset(); expected_options_size = 0;
    set_order((UINT16[]){3, 1}, 2, -1);
    add_option(3, "\\efi\\cmppreboot\\cmpboot.efi", TRUE, NULL, 0);
    add_option(1, "\\EFI\\OS\\one.efi", TRUE, NULL, 0);
    auto_boot();
    assert(loads == 2 && starts == 1 && unloads == 1);
    reset(); expected_options_size = 0;
    set_order((UINT16[]){1}, 1, 4);
    add_option(1, "\\EFI\\CMPPREBOOT\\CMPBOOT.EFI", TRUE, NULL, 0);
    other_device = TRUE;
    auto_boot();
    assert(loads == 1 && starts == 1 && !unloads);
    reset();
    set_order(order, 4, 2);
    auto_boot();
    assert(!loads && !starts);
    reset();
    auto_boot();
    assert(!loads && !starts);
    reset();
    add_variable(L"BootOrder", "x", 1);
    auto_boot();
    assert(!loads && !starts);
    reset();
    set_order((UINT16[]){4, 1, 2}, 3, 4);
    add_option(1, "\\EFI\\OS\\disabled.efi", FALSE, NULL, 0);
    auto_boot();
    assert(!loads && !starts);
    reset();
    set_order(order, 4, 4);
    expected_options_size = 5;
    memcpy(expected_options, "\0\xff\x12\x34\0", 5);
    add_option(1, "\\EFI\\OS\\binary.efi", TRUE, expected_options, 5);
    auto_boot();
    assert(starts == 1);
    reset();
    set_order(order, 4, 4);
    add_option(1, "\\EFI\\OS\\bad.efi", TRUE, NULL, 0);
    load_result = EFI_SECURITY_VIOLATION;
    auto_boot();
    assert(loads == 1 && !starts);
    reset(); expected_options_size = 0;
    set_order(order, 4, -1);
    add_variable(L"BootCurrent", "x", 1);
    add_option(8, "\\EFI\\OS\\first.efi", TRUE, NULL, 0);
    auto_boot();
    assert(loads == 1 && starts == 1);
    for (unsigned fault = 0; fault < 7; ++fault) {
        reset(); expected_options_size = 0;
        set_order(order, 4, 4);
        option = add_option(1, "\\EFI\\OS\\bad.efi", TRUE, NULL, 0);
        add_option(2, "\\EFI\\OS\\good.efi", TRUE, NULL, 0);
        if (fault == 0) variables[option].size = 5;
        if (fault == 1) { variables[option].data[6] = 'x'; variables[option].size = 8; }
        if (fault == 2) put16(variables[option].data + 4, 1024);
        if (fault == 3) put16(variables[option].data + 10, 0);
        if (fault == 4) variables[option].data[variables[option].size - 3] = 1;
        if (fault == 5) put16(variables[option].data + 4, 0);
        if (fault == 6) variables[option].data[variables[option].size - 6] = 'x';
        auto_boot();
        assert(loads == 1 && starts == 1);
        assert(!strcmp(loaded_names[0], "\\EFI\\OS\\good.efi"));
    }
    reset();
    set_order(order, 4, 4);
    add_option(1, "\\EFI\\OS\\one.efi", TRUE, NULL, 0);
    open_result = EFI_NOT_FOUND;
    assert(cmp_handoff_load(&self) == EFI_SUCCESS);
    assert(cmp_handoff_arm(log_boot) == EFI_SUCCESS);
    cmp_handoff_cancel();
    assert(unloads == 1 && !starts && !allocations);
    return 0;
}
