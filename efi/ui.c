#include <efi.h>
#include <efilib.h>
#include "ui.h"
#include "ui_images.h"
#include "ui_font.h"

static EFI_GUID graphics_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
static EFI_GRAPHICS_OUTPUT_PROTOCOL *graphics;
static SIMPLE_TEXT_OUTPUT_INTERFACE *console;
static EFI_GRAPHICS_OUTPUT_BLT_PIXEL *pixels;
static UINTN width, height, margin, log_top, line_width, line_height;
static UINTN columns, rows, row, column, scale;
static BOOLEAN active, painted, cursor_changed, cursor_visible;

static EFI_GRAPHICS_OUTPUT_BLT_PIXEL color(UINT32 rgb)
{
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL result = {
        (UINT8)rgb, (UINT8)(rgb >> 8), (UINT8)(rgb >> 16), 0
    };
    return result;
}

VOID cmp_ui_finish(VOID)
{
    active = FALSE;
    if (pixels) FreePool(pixels);
    pixels = NULL;
    if (cursor_changed && console && console->EnableCursor)
        uefi_call_wrapper(console->EnableCursor, 2, console, cursor_visible);
    cursor_changed = FALSE;
    graphics = NULL;
}

static BOOLEAN fallback(VOID)
{
    cmp_ui_finish();
    if (painted && console && console->ClearScreen)
        uefi_call_wrapper(console->ClearScreen, 1, console);
    painted = FALSE;
    return FALSE;
}

static BOOLEAN usable(EFI_GRAPHICS_OUTPUT_PROTOCOL *candidate)
{
    return candidate && candidate->Blt && candidate->Mode && candidate->Mode->Info &&
           candidate->Mode->Info->HorizontalResolution >= 320 &&
           candidate->Mode->Info->VerticalResolution >= 240;
}

static BOOLEAN blit(EFI_GRAPHICS_OUTPUT_BLT_PIXEL *buffer,
                    EFI_GRAPHICS_OUTPUT_BLT_OPERATION operation,
                    UINTN sx, UINTN sy, UINTN dx, UINTN dy,
                    UINTN w, UINTN h, UINTN delta)
{
    return !EFI_ERROR(uefi_call_wrapper(graphics->Blt, 10, graphics, buffer,
        operation, sx, sy, dx, dy, w, h, delta));
}

static VOID clear_line(VOID)
{
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL black = color(0);
    for (UINTN i = 0; i < line_width * line_height; ++i) pixels[i] = black;
}

static BOOLEAN flush_line(VOID)
{
    return blit(pixels, EfiBltBufferToVideo, 0, 0, margin,
                log_top + row * line_height, line_width, line_height,
                line_width * sizeof(*pixels));
}

static VOID rectangle(UINTN x, UINTN y, UINTN w, UINTN h,
                      EFI_GRAPHICS_OUTPUT_BLT_PIXEL ink)
{
    for (UINTN yy = y; yy < y + h; ++yy)
        for (UINTN xx = x; xx < x + w; ++xx)
            pixels[yy * line_width + xx] = ink;
}

static VOID glyph(UINTN character, EFI_GRAPHICS_OUTPUT_BLT_PIXEL ink)
{
    const unsigned char *bits = cmp_ui_font[character < 128 ? character : '?'];
    for (UINTN y = 0; y < 8; ++y)
        for (UINTN x = 0; x < 8; ++x)
            if (bits[y] & (1u << x))
                rectangle(column * 8 * scale + x * scale, scale + y * scale,
                          scale, scale, ink);
    ++column;
}

static BOOLEAN next_line(VOID)
{
    if (!flush_line()) return FALSE;
    if (row + 1 < rows) ++row;
    else if (rows > 1 && !blit(NULL, EfiBltVideoToVideo,
                 margin, log_top + line_height, margin, log_top,
                 line_width, (rows - 1) * line_height, 0)) return FALSE;
    column = 0;
    clear_line();
    return TRUE;
}

static BOOLEAN contains(const CHAR16 *text, const char *part)
{
    for (UINTN i = 0; text[i]; ++i) {
        UINTN j = 0;
        while (part[j] && text[i + j] == (UINT8)part[j]) ++j;
        if (!part[j]) return TRUE;
    }
    return FALSE;
}

static EFI_GRAPHICS_OUTPUT_BLT_PIXEL log_color(const CHAR16 *text)
{
    if (contains(text, "RESULT -") || contains(text, "rejected") ||
        contains(text, "Device Error") || contains(text, "Timeout") ||
        contains(text, "failed:") || contains(text, "failed!")) return color(0xff7777);
    if (contains(text, "degraded") || contains(text, "skipped") ||
        contains(text, "absent") || contains(text, "no configuration")) return color(0xeac77b);
    if (contains(text, "RESULT 0") || contains(text, "GPU-END Success") ||
        contains(text, "status=Success")) return color(0xa9ef88);
    if (contains(text, "INIT CHECK") || contains(text, "FUSE WRITE")) return color(0x9da3af);
    return color(0xdadbe4);
}

BOOLEAN cmp_ui_write(const CHAR16 *text)
{
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL ink;
    if (!active) return FALSE;
    ink = log_color(text);
    for (UINTN i = 0; text[i]; ++i) {
        if (text[i] == '\r') continue;
        if (text[i] == '\n') {
            if (!next_line()) return fallback();
            continue;
        }
        if (column == columns && !next_line()) return fallback();
        glyph(text[i] >= 32 ? text[i] : '?', ink);
    }
    if (column < columns)
        rectangle(column * 8 * scale, scale, 5 * scale, 8 * scale, color(0xc7c9d2));
    if (!flush_line()) return fallback();
    if (column < columns)
        rectangle(column * 8 * scale, scale, 5 * scale, 8 * scale, color(0));
    return TRUE;
}

static BOOLEAN credit_line(const CHAR16 *text, const uint8_t *image,
                            UINTN image_width, UINTN image_height)
{
    UINTN thumbnail_height = 8 * scale;
    UINTN thumbnail_width = thumbnail_height * image_width / image_height;
    UINTN left;
    if (!cmp_ui_write(text)) return FALSE;
    left = column * 8 * scale + (8 * scale - thumbnail_width) / 2;
    for (UINTN y = 0; y < thumbnail_height; ++y) {
        UINTN source_y = y * image_height / thumbnail_height;
        for (UINTN x = 0; x < thumbnail_width; ++x) {
            UINTN source_x = x * image_width / thumbnail_width;
            pixels[(scale + y) * line_width + left + x] =
                color(cmp_ui_image_palette[image[source_y * image_width + source_x]]);
        }
    }
    return cmp_ui_write(L"\r\n");
}

BOOLEAN cmp_ui_init(EFI_SYSTEM_TABLE *system_table)
{
    EFI_HANDLE *handles = NULL;
    UINTN count = 0, i;
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL black = color(0);
    cmp_ui_finish();
    painted = FALSE;
    console = system_table ? system_table->ConOut : NULL;
    if (!system_table) return FALSE;
    if (EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3,
            system_table->ConsoleOutHandle, &graphics_guid, (VOID **)&graphics)) ||
            !usable(graphics)) {
        graphics = NULL;
        if (EFI_ERROR(LibLocateHandle(ByProtocol, &graphics_guid, NULL, &count, &handles))) return FALSE;
        for (i = 0; i < count; ++i) {
            EFI_GRAPHICS_OUTPUT_PROTOCOL *candidate = NULL;
            if (!EFI_ERROR(uefi_call_wrapper(BS->HandleProtocol, 3,
                    handles[i], &graphics_guid, (VOID **)&candidate)) && usable(candidate)) {
                graphics = candidate;
                break;
            }
        }
        if (handles) FreePool(handles);
        if (!graphics) return FALSE;
    }
    width = graphics->Mode->Info->HorizontalResolution;
    height = graphics->Mode->Info->VerticalResolution;
    margin = width / 48;
    if (margin > height / 24) margin = height / 24;
    if (margin < 8) margin = 8;
    scale = width / 512;
    if (!scale) scale = 1;
    if (width >= 800 && height >= 600 && scale < 2) scale = 2;
    if (scale > height / 160) scale = height / 160;
    if (scale > 6) scale = 6;
    line_height = 10 * scale;
    columns = (width - 2 * margin) / (8 * scale);
    line_width = columns * 8 * scale;
    log_top = margin;
    rows = (height - log_top - margin) / line_height;
    if (!columns || !rows || width > (~(UINTN)0) / sizeof(*pixels) / line_height) {
        cmp_ui_finish();
        return FALSE;
    }
    pixels = AllocatePool(width * line_height * sizeof(*pixels));
    if (!pixels) {
        cmp_ui_finish();
        return FALSE;
    }
    if (console && console->Mode && console->EnableCursor) {
        cursor_visible = console->Mode->CursorVisible;
        cursor_changed = !EFI_ERROR(uefi_call_wrapper(console->EnableCursor, 2, console, FALSE));
    }
    painted = TRUE;
    if (!blit(&black, EfiBltVideoFill, 0, 0, 0, 0, width, height, 0)) {
        fallback();
        return FALSE;
    }
    row = column = 0;
    clear_line();
    active = TRUE;
    return credit_line(L"Prompted by ", cmp_ui_avatar, CMP_UI_AVATAR_WIDTH, CMP_UI_AVATAR_HEIGHT) &&
           credit_line(L"Powered by  ", cmp_ui_dragon, CMP_UI_DRAGON_WIDTH, CMP_UI_DRAGON_HEIGHT);
}
