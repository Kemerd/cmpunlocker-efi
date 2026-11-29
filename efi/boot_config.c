#include "boot_config.h"

static int key(const char *p, size_t n, const char *expected)
{
    size_t i;
    for (i = 0; i < n; ++i)
        if (!expected[i] || p[i] != expected[i]) return 0;
    return expected[n] == 0;
}

static int path_valid(const char *p, size_t n)
{
    size_t i, start = 1;
    if (n < 2 || n > CMP_BOOT_LOADER_MAX || p[0] != '\\') return 0;
    for (i = 1; i <= n; ++i) {
        if (i < n && (p[i] == '\t' || p[i] == '/' || p[i] == ':' || p[i] == '*' ||
                      p[i] == '?' || p[i] == '"' || p[i] == '<' || p[i] == '>' ||
                      p[i] == '|')) return 0;
        if (i == n || p[i] == '\\') {
            size_t length = i - start;
            if (!length || (length == 1 && p[start] == '.') ||
                (length == 2 && p[start] == '.' && p[start + 1] == '.') ||
                p[i - 1] == '.' || p[i - 1] == ' ') return 0;
            start = i + 1;
        }
    }
    return 1;
}

int cmp_boot_config_parse(const char *data, size_t size, cmp_boot_config *out)
{
    cmp_boot_config parsed = {0};
    size_t i, position = 0;
    unsigned seen = 0;
    if (!out) return -1;
    *out = parsed;
    if (!data || size > CMP_BOOT_CONFIG_MAX) return -1;
    if (size >= 3 && (unsigned char)data[0] == 0xef &&
        (unsigned char)data[1] == 0xbb && (unsigned char)data[2] == 0xbf)
        position = 3;
    while (position < size) {
        size_t start = position, end, split, key_end, value_start, length;
        uint16_t *destination;
        unsigned bit;
        while (position < size && data[position] != '\n') ++position;
        end = position;
        if (position < size) ++position;
        if (end > start && data[end - 1] == '\r') --end;
        while (start < end && (data[start] == ' ' || data[start] == '\t')) ++start;
        if (end == start || data[start] == '#') continue;
        for (i = start; i < end; ++i)
            if (((unsigned char)data[i] < 0x20 && data[i] != '\t') ||
                (unsigned char)data[i] > 0x7e) return -1;
        for (split = start; split < end && data[split] != '='; ++split) {}
        if (split == end) return -1;
        key_end = split;
        while (key_end > start && (data[key_end - 1] == ' ' || data[key_end - 1] == '\t')) --key_end;
        value_start = split + 1;
        length = end - value_start;
        if (key(data + start, key_end - start, "loader")) {
            bit = 1;
            while (value_start < end && (data[value_start] == ' ' || data[value_start] == '\t')) ++value_start;
            while (end > value_start && (data[end - 1] == ' ' || data[end - 1] == '\t')) --end;
            length = end - value_start;
            if (!path_valid(data + value_start, length)) return -1;
            destination = parsed.loader;
        } else if (key(data + start, key_end - start, "options")) {
            bit = 2;
            if (length > CMP_BOOT_OPTIONS_MAX) return -1;
            destination = parsed.options;
            parsed.options_bytes = (length + 1) * sizeof(uint16_t);
        } else return -1;
        if (seen & bit) return -1;
        seen |= bit;
        for (i = 0; i < length; ++i) destination[i] = (unsigned char)data[value_start + i];
    }
    if (!(seen & 1)) return -1;
    *out = parsed;
    return 0;
}
