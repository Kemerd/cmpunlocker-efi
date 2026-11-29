#ifndef CMP_BOOT_CONFIG_H
#define CMP_BOOT_CONFIG_H

#include <stddef.h>
#include <stdint.h>

#define CMP_BOOT_CONFIG_MAX 4096
#define CMP_BOOT_LOADER_MAX 255
#define CMP_BOOT_OPTIONS_MAX 1023

typedef struct {
    uint16_t loader[CMP_BOOT_LOADER_MAX + 1];
    uint16_t options[CMP_BOOT_OPTIONS_MAX + 1];
    size_t options_bytes;
} cmp_boot_config;

int cmp_boot_config_parse(const char *data, size_t size, cmp_boot_config *out);

#endif
