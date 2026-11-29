#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "../ui.c"

static EFI_BOOT_SERVICES services;
EFI_BOOT_SERVICES *BS = &services;
static EFI_GRAPHICS_OUTPUT_PROTOCOL display, unusable_display;
static EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE display_mode, unusable_mode;
static EFI_GRAPHICS_OUTPUT_MODE_INFORMATION display_info, unusable_info;
static SIMPLE_TEXT_OUTPUT_INTERFACE output;
static SIMPLE_TEXT_OUTPUT_MODE output_mode;
static EFI_SYSTEM_TABLE system_table;
static EFI_GRAPHICS_OUTPUT_BLT_PIXEL *screen;
static UINTN screen_width, screen_height, calls, scrolls, clears, enumerations;
static UINTN fail_blt, pool_count, pool_bytes;
static BOOLEAN no_display, console_missing, allocation_failure;
static struct { unsigned char *base; UINTN size; } pools[8];
static int console_handle;

VOID *AllocatePool(UINTN size)
{
    unsigned char *base;
    if (allocation_failure) return NULL;
    assert(pool_count < 8);
    base = calloc(1, size + 32);
    assert(base);
    memset(base, 0xa5, 16);
    memset(base + 16 + size, 0x5a, 16);
    pools[pool_count].base = base;
    pools[pool_count++].size = size;
    pool_bytes += size;
    return base + 16;
}
VOID FreePool(VOID *pointer)
{
    UINTN i;
    for (i = 0; i < pool_count; ++i)
        if (pools[i].base + 16 == pointer) break;
    assert(i < pool_count);
    for (UINTN j = 0; j < 16; ++j) {
        assert(pools[i].base[j] == 0xa5);
        assert(pools[i].base[16 + pools[i].size + j] == 0x5a);
    }
    pool_bytes -= pools[i].size;
    free(pools[i].base);
    pools[i] = pools[--pool_count];
}
static EFI_STATUS protocol(EFI_HANDLE handle, EFI_GUID *guid, VOID **value)
{
    assert(guid->value == graphics_guid.value);
    if (no_display || (handle == &console_handle && console_missing)) return EFI_NOT_FOUND;
    if (handle == &unusable_display) *value = &unusable_display;
    else { assert(handle == &console_handle || handle == &display); *value = &display; }
    return EFI_SUCCESS;
}
EFI_STATUS LibLocateHandle(int type, EFI_GUID *guid, VOID *key,
                           UINTN *count, EFI_HANDLE **handles)
{
    assert(type == ByProtocol && guid->value == graphics_guid.value && !key);
    ++enumerations;
    if (no_display) return EFI_NOT_FOUND;
    *handles = AllocatePool(2 * sizeof(EFI_HANDLE));
    if (!*handles) return EFI_OUT_OF_RESOURCES;
    (*handles)[0] = &unusable_display;
    (*handles)[1] = &display;
    *count = 2;
    return EFI_SUCCESS;
}
static EFI_STATUS clear_screen(SIMPLE_TEXT_OUTPUT_INTERFACE *self)
{
    assert(self == &output);
    ++clears;
    memset(screen, 0, screen_width * screen_height * sizeof(*screen));
    return EFI_SUCCESS;
}
static EFI_STATUS cursor(SIMPLE_TEXT_OUTPUT_INTERFACE *self, BOOLEAN visible)
{
    assert(self == &output);
    output_mode.CursorVisible = visible;
    return EFI_SUCCESS;
}
static EFI_STATUS set_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *self, UINT32 mode)
{ (void)self; (void)mode; assert(0); return EFI_UNSUPPORTED; }
static EFI_STATUS query_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *self, UINT32 mode,
                              UINTN *size, EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **info)
{ (void)self; (void)mode; (void)size; (void)info; assert(0); return EFI_UNSUPPORTED; }
static EFI_STATUS display_blt(EFI_GRAPHICS_OUTPUT_PROTOCOL *self,
                               EFI_GRAPHICS_OUTPUT_BLT_PIXEL *buffer,
                               EFI_GRAPHICS_OUTPUT_BLT_OPERATION operation,
                               UINTN sx, UINTN sy, UINTN dx, UINTN dy,
                               UINTN w, UINTN h, UINTN delta)
{
    assert(self == &display && w && h);
    assert(dx <= screen_width && w <= screen_width - dx);
    assert(dy <= screen_height && h <= screen_height - dy);
    if (++calls == fail_blt) return EFI_DEVICE_ERROR;
    if (operation == EfiBltVideoFill) {
        assert(buffer && !sx && !sy);
        for (UINTN y = 0; y < h; ++y)
            for (UINTN x = 0; x < w; ++x) screen[(dy + y) * screen_width + dx + x] = *buffer;
    } else if (operation == EfiBltBufferToVideo) {
        UINTN stride = delta ? delta / sizeof(*buffer) : w;
        assert(buffer && sx + w <= stride);
        for (UINTN y = 0; y < h; ++y)
            memcpy(screen + (dy + y) * screen_width + dx,
                   buffer + (sy + y) * stride + sx, w * sizeof(*buffer));
    } else {
        assert(operation == EfiBltVideoToVideo && !buffer);
        assert(sx == dx && sy > dy && sx + w <= screen_width && sy + h <= screen_height);
        ++scrolls;
        for (UINTN y = 0; y < h; ++y)
            memmove(screen + (dy + y) * screen_width + dx,
                    screen + (sy + y) * screen_width + sx, w * sizeof(*screen));
    }
    return EFI_SUCCESS;
}
static void reset(UINTN w, UINTN h)
{
    cmp_ui_finish();
    assert(!pool_count && !pool_bytes);
    free(screen);
    screen_width = w; screen_height = h;
    screen = calloc(w * h, sizeof(*screen));
    assert(screen);
    memset(&display_info, 0, sizeof(display_info));
    display_info.HorizontalResolution = (UINT32)w;
    display_info.VerticalResolution = (UINT32)h;
    display_info.PixelsPerScanLine = (UINT32)w + 32;
    display_info.PixelFormat = PixelBltOnly;
    display_mode = (EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE){0};
    display_mode.Info = &display_info;
    display_mode.SizeOfInfo = sizeof(display_info);
    display_mode.MaxMode = 1;
    display = (EFI_GRAPHICS_OUTPUT_PROTOCOL){query_mode, set_mode, display_blt, &display_mode};
    unusable_mode.Info = &unusable_info;
    unusable_display = (EFI_GRAPHICS_OUTPUT_PROTOCOL){query_mode, set_mode, display_blt, &unusable_mode};
    services.HandleProtocol = protocol;
    output = (SIMPLE_TEXT_OUTPUT_INTERFACE){clear_screen, cursor, &output_mode};
    output_mode.CursorVisible = TRUE;
    system_table.ConsoleOutHandle = &console_handle;
    system_table.ConOut = &output;
    no_display = console_missing = allocation_failure = FALSE;
    calls = scrolls = clears = enumerations = fail_blt = 0;
}
static BOOLEAN same_color(EFI_GRAPHICS_OUTPUT_BLT_PIXEL a, EFI_GRAPHICS_OUTPUT_BLT_PIXEL b)
{ return !memcmp(&a, &b, sizeof(a)); }
static void credit_thumbnail(UINTN line, const uint8_t *image, UINTN image_width, UINTN image_height)
{
    UINTN size = 8 * scale, thumbnail_width = size * image_width / image_height;
    UINTN left = (size - thumbnail_width) / 2;
    for (UINTN y = 0; y < line_height; ++y) {
        for (UINTN x = 0; x < size; ++x) {
            EFI_GRAPHICS_OUTPUT_BLT_PIXEL expected = color(0);
            if (x >= left && x < left + thumbnail_width && y >= scale && y < scale + size) {
                UINTN source_x = (x - left) * image_width / thumbnail_width;
                UINTN source_y = (y - scale) * image_height / size;
                expected = color(cmp_ui_image_palette[image[source_y * image_width + source_x]]);
            }
            assert(same_color(screen[(log_top + line * line_height + y) * screen_width +
                                     margin + 12 * size + x], expected));
        }
    }
}

static void credit_scrolling(void)
{
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL *second;
    UINTN bytes;
    reset(1024,768);
    assert(cmp_ui_init(&system_table) && row == 2 && !column && log_top == margin);
    bytes = line_height * screen_width * sizeof(*screen);
    second = malloc(bytes);
    assert(second);
    memcpy(second, screen + (log_top + line_height) * screen_width, bytes);
    for (UINTN i = 2; i < rows; ++i) assert(cmp_ui_write(L"\n"));
    assert(scrolls == 1);
    assert(!memcmp(second, screen + log_top * screen_width, bytes));
    assert(cmp_ui_write(L"\n") && scrolls == 2);
    for (UINTN i = 0; i < line_height * screen_width; ++i)
        assert(same_color(screen[log_top * screen_width + i], color(0)));
    free(second);
}

static void resolution(UINTN w, UINTN h)
{
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL *header;
    CHAR16 *long_line;
    UINTN header_size, expected_rows;
    reset(w, h);
    assert(cmp_ui_init(&system_table));
    assert(active && pool_count == 1 && !enumerations && !output_mode.CursorVisible);
    assert(log_top + rows * line_height <= h && margin + line_width <= w);
    assert(pool_bytes == w * line_height * sizeof(*pixels));
    assert(row == 2 && !column && log_top == margin);
    credit_thumbnail(0, cmp_ui_avatar, CMP_UI_AVATAR_WIDTH, CMP_UI_AVATAR_HEIGHT);
    credit_thumbnail(1, cmp_ui_dragon, CMP_UI_DRAGON_WIDTH, CMP_UI_DRAGON_HEIGHT);
    header_size = log_top * w * sizeof(*screen);
    header = malloc(header_size);
    assert(header);
    memcpy(header, screen, header_size);
    assert(cmp_ui_write(L"FUSE-RESULT 0\r\n"));
    assert(row == 3 && !column);
    long_line = calloc(columns + 2, sizeof(*long_line));
    assert(long_line);
    for (UINTN i = 0; i < columns; ++i) long_line[i] = 'A';
    assert(cmp_ui_write(long_line));
    assert(column == columns && row == 3);
    assert(cmp_ui_write(L"\r\n"));
    assert(!column && row == 4);
    assert(cmp_ui_write(L"AB"));
    assert(cmp_ui_write(L"CD\r\n"));
    assert(!column && row == 5);
    expected_rows = rows;
    for (UINTN i = 0; i < expected_rows + 3; ++i)
        assert(cmp_ui_write(L"INIT CHECK reg=00820040 expected=00000001 actual=00000001\r\n"));
    assert(scrolls && row == rows - 1);
    assert(!memcmp(header, screen, header_size));
    assert(cmp_ui_write(L"GPU-END Success\r\n"));
    assert(cmp_ui_write(L"BOOTER-RESULT -3\r\n"));
    assert(cmp_ui_write(L"unavailable glyph: \u4e2d\r\n"));
    free(header); free(long_line);
    cmp_ui_finish();
    assert(!active && !pool_count && output_mode.CursorVisible && !clears);
    assert(!cmp_ui_write(L"text fallback"));
    cmp_ui_finish();
}
int main(void)
{
    static const UINTN sizes[][2] = {
        {320,240}, {640,480}, {800,600}, {1024,768}, {1280,720},
        {1600,900}, {1920,1080}, {3840,2160}, {7680,480}, {320,2048}
    };
    for (UINTN i = 0; i < sizeof(sizes)/sizeof(sizes[0]); ++i) resolution(sizes[i][0], sizes[i][1]);
    credit_scrolling();
    assert(same_color(log_color(L"FUSE-RESULT 0"), color(0xa9ef88)));
    assert(same_color(log_color(L"CMP-EFI END failed=0 status=Success"), color(0xa9ef88)));
    assert(same_color(log_color(L"BOOTER-RESULT -3"), color(0xff7777)));
    assert(same_color(log_color(L"BOOT configuration rejected"), color(0xff7777)));
    assert(same_color(log_color(L"BOOT CONTINUE: degraded"), color(0xeac77b)));
    reset(1024,768); console_missing = TRUE;
    cmp_ui_init(&system_table);
    assert(active && enumerations == 1 && pool_count == 1);
    cmp_ui_finish();
    reset(1024,768); no_display = TRUE;
    cmp_ui_init(&system_table);
    assert(!active && !pool_count && !calls && !clears && output_mode.CursorVisible);
    assert(!cmp_ui_write(L"no GOP"));
    reset(1024,768); allocation_failure = TRUE;
    cmp_ui_init(&system_table);
    assert(!active && !pool_count && !calls && !clears);
    reset(1024,768); fail_blt = 1;
    cmp_ui_init(&system_table);
    assert(!active && !pool_count && clears == 1 && output_mode.CursorVisible);
    for (UINTN fault = 2; fault <= 7; ++fault) {
        reset(1024,768); fail_blt = fault;
        assert(!cmp_ui_init(&system_table));
        assert(!active && !pool_count && clears == 1 && output_mode.CursorVisible);
    }
    reset(1024,768);
    cmp_ui_init(&system_table);
    fail_blt = calls + 1;
    assert(!cmp_ui_write(L"GPU-END Success\n"));
    assert(!active && !pool_count && clears == 1 && output_mode.CursorVisible);
    reset(1024,768); output_mode.CursorVisible = FALSE;
    cmp_ui_init(&system_table); cmp_ui_finish();
    assert(!output_mode.CursorVisible);
    reset(1024,768); system_table.ConOut = NULL;
    cmp_ui_init(&system_table);
    assert(active && cmp_ui_write(L"GOP without text console\n"));
    cmp_ui_finish();
    reset(200,200);
    cmp_ui_init(&system_table);
    assert(!active && !pool_count && !calls);
    reset(1024,768);
    cmp_ui_init(NULL);
    assert(!active && !pool_count && !calls);
    for (unsigned format = 0; format < PixelFormatMax; ++format) {
        reset(800,600); display_info.PixelFormat = (EFI_GRAPHICS_PIXEL_FORMAT)format;
        cmp_ui_init(&system_table);
        assert(active && cmp_ui_write(L"all GOP pixel formats via Blt\n"));
        cmp_ui_finish();
    }
    free(screen);
    screen = NULL;
    assert(!pool_count);
    return 0;
}
