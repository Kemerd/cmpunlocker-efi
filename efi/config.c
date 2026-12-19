#include "config.h"

static const char *const field_names[CMP_FIELD_COUNT] = {
    "gpc", "tpc0", "tpc1", "tpc2", "tpc3", "tpc4", "tpc5", "tpc6", "tpc7",
    NULL, "gen3", "gen4", "gen3_disable", "gen3_boot_disable",
    "dev_id", "iddq", "speedo", "p2p"
};

static const uint32_t field_masks[CMP_FIELD_COUNT] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xffff, 0x1, 0x1, 0x1, 0x1, 0xffff, UINT32_MAX, UINT32_MAX, 0x1
};

static void clear_config(cmp_config *config)
{
    unsigned char *bytes = (unsigned char *)config;
    size_t i;
    for (i = 0; i < sizeof(*config); i++)
        bytes[i] = 0;
}

static int matches(const char *text, size_t size, const char *expected)
{
    size_t i;
    for (i = 0; i < size; i++) {
        if (!expected[i] || text[i] != expected[i])
            return 0;
    }
    return expected[size] == '\0';
}

static int hex_digits(const char *text, size_t size, uint64_t limit,
                      uint64_t *out)
{
    uint64_t value = 0;
    size_t i;
    if (!size)
        return -1;
    for (i = 0; i < size; i++) {
        unsigned int digit;
        if (text[i] >= '0' && text[i] <= '9')
            digit = (unsigned int)(text[i] - '0');
        else if (text[i] >= 'a' && text[i] <= 'f')
            digit = (unsigned int)(text[i] - 'a') + 10;
        else if (text[i] >= 'A' && text[i] <= 'F')
            digit = (unsigned int)(text[i] - 'A') + 10;
        else
            return -1;
        if (value > limit / 16 ||
            (value == limit / 16 && digit > limit % 16))
            return -1;
        value = value * 16 + digit;
    }
    *out = value;
    return 0;
}

static int hex_value(const char *text, size_t size, uint64_t limit,
                     uint64_t *out)
{
    if (size < 3 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X'))
        return -1;
    return hex_digits(text + 2, size - 2, limit, out);
}

static int parse_record(const char *data, size_t size, cmp_config *out, int inherit_version)
{
    cmp_config parsed;
    unsigned int required = 0;
    size_t position = 0;
    unsigned int actions = 0;
    size_t i;
    if (!out)
        return -1;
    clear_config(&parsed);
    if (!data)
        goto invalid;
    if (size >= 3 && (unsigned char)data[0] == 0xef &&
        (unsigned char)data[1] == 0xbb && (unsigned char)data[2] == 0xbf)
        position = 3;
    while (position < size) {
        size_t start = position;
        size_t end;
        size_t separator;
        size_t key_end, value_start;
        size_t value_size;
        const char *value;
        uint64_t number;
        while (position < size && data[position] != '\n')
            position++;
        end = position;
        if (position < size)
            position++;
        if (end > start && data[end - 1] == '\r')
            end--;
        while (start < end && (data[start] == ' ' || data[start] == '\t')) start++;
        while (end > start && (data[end - 1] == ' ' || data[end - 1] == '\t')) end--;
        if (start == end || data[start] == '#')
            continue;
        for (i = start; i < end; i++)
            if (((unsigned char)data[i] < 0x20 && data[i] != '\t') ||
                (unsigned char)data[i] > 0x7e)
                goto invalid;
        separator = start;
        while (separator < end && data[separator] != '=')
            separator++;
        key_end = separator;
        while (key_end > start && (data[key_end - 1] == ' ' || data[key_end - 1] == '\t')) key_end--;
        value_start = separator + 1;
        while (value_start < end && (data[value_start] == ' ' || data[value_start] == '\t')) value_start++;
        if (key_end == start || separator == end || value_start == end)
            goto invalid;
        value = data + value_start;
        value_size = end - value_start;
        if (matches(data + start, key_end - start, "version")) {
            if ((required & 1) || !matches(value, value_size, "1"))
                goto invalid;
            required |= 1;
        } else if (matches(data + start, key_end - start, "scope")) {
            if ((required & 8) || !matches(value, value_size, "all"))
                goto invalid;
            parsed.scope_all = 1;
            required |= 8;
        } else if (matches(data + start, key_end - start, "ecid")) {
            if ((required & 2) || value_size != 26 ||
                value[0] != '0' || (value[1] != 'x' && value[1] != 'X') ||
                hex_digits(value + 2, 8, UINT32_MAX, &number))
                goto invalid;
            parsed.ecid_high = (uint32_t)number;
            if (hex_digits(value + 10, 16, UINT64_MAX, &number))
                goto invalid;
            parsed.ecid_low = number;
            if (!parsed.ecid_high && !parsed.ecid_low)
                goto invalid;
            required |= 2;
        } else if (matches(data + start, key_end - start, "device")) {
            if ((required & 4) ||
                hex_value(value, value_size, UINT16_MAX, &number))
                goto invalid;
            parsed.device = (uint16_t)number;
            required |= 4;
        } else if (matches(data + start, key_end - start, "pci_device_id")) {
            if (parsed.pci_device_id ||
                hex_value(value, value_size, UINT16_MAX, &number) || !number)
                goto invalid;
            parsed.pci_device_id = (uint16_t)number;
        } else if (matches(data + start, key_end - start, "subsystem_id")) {
            if (parsed.subsystem_id ||
                hex_value(value, value_size, UINT16_MAX, &number) || !number)
                goto invalid;
            parsed.subsystem_id = (uint16_t)number;
        } else if (matches(data + start, key_end - start, "pcie")) {
            if (parsed.pcie_generation ||
                hex_value(value, value_size, 4, &number) || number < 2)
                goto invalid;
            parsed.pcie_generation = (uint32_t)number;
        } else if (matches(data + start, key_end - start, "initialize")) {
            if ((parsed.options_present & CMP_CONFIG_INITIALIZE) ||
                hex_value(value, value_size, 1, &number))
                goto invalid;
            parsed.initialize = (uint32_t)number;
            parsed.options_present |= CMP_CONFIG_INITIALIZE;
        } else if (matches(data + start, key_end - start, "mig_prepare")) {
            if ((parsed.options_present & CMP_CONFIG_MIG_PREPARE) ||
                hex_value(value, value_size, 1, &number))
                goto invalid;
            parsed.mig_prepare = (uint32_t)number;
            parsed.options_present |= CMP_CONFIG_MIG_PREPARE;
        } else if (matches(data + start, key_end - start, "vram48")) {
            if ((parsed.options_present & CMP_CONFIG_VRAM48) ||
                hex_value(value, value_size, 1, &number))
                goto invalid;
            parsed.vram48 = (uint32_t)number;
            parsed.options_present |= CMP_CONFIG_VRAM48;
        } else if (matches(data + start, key_end - start, "nafll_repair")) {
            if (hex_value(value, value_size, 1, &number) || (number && parsed.nafll_repair))
                goto invalid;
            parsed.nafll_repair |= (uint32_t)number;
        } else if (matches(data + start, key_end - start, "tpc_clear") ||
                   matches(data + start, key_end - start, "tpc_clear2")) {
            unsigned int second = matches(data + start, key_end - start, "tpc_clear2");
            unsigned int bit = 1U << second;
            if ((actions & bit) || hex_value(value, value_size, UINT32_MAX, &number))
                goto invalid;
            actions |= bit;
            if (second)
                parsed.tpc_clear2 = (uint32_t)number;
            else
                parsed.tpc_clear = (uint32_t)number;
        } else if (matches(data + start, key_end - start, "reconfig_force")) {
            if (hex_value(value, value_size, 1, &number) || (number && parsed.reconfig_force))
                goto invalid;
            parsed.reconfig_force |= (uint32_t)number;
        } else if (matches(data + start, key_end - start, "tpc128")) {
            if (hex_value(value, value_size, 1, &number) || (number && parsed.tpc128))
                goto invalid;
            parsed.tpc128 |= (uint32_t)number;
        } else {
            unsigned int field;
            for (field = 0; field < CMP_FIELD_COUNT; field++) {
                if (field_names[field] && matches(data + start, key_end - start, field_names[field]))
                    break;
            }
            if (field == CMP_FIELD_COUNT || !(CMP_PREBOOT_FIELDS & (1u << field)) ||
                (parsed.present & (UINT32_C(1) << field)) ||
                hex_value(value, value_size, field_masks[field], &number))
                goto invalid;
            if (field == CMP_FIELD_DEV_ID && number == 0)
                goto invalid;
            parsed.present |= UINT32_C(1) << field;
            parsed.values[field] = (uint32_t)number;
        }
    }
    if ((required | (inherit_version ? 1u : 0u)) != (parsed.scope_all ? 13u : 7u))
        goto invalid;
    if ((actions || parsed.reconfig_force) &&
        !(parsed.tpc_clear || parsed.tpc_clear2))
        goto invalid;
    if ((parsed.tpc_clear || parsed.tpc_clear2) && (parsed.present & 0x1ffU))
        goto invalid;
    if ((parsed.present & ((UINT32_C(1) << CMP_FIELD_GEN3_DISABLE) |
                           (UINT32_C(1) << CMP_FIELD_GEN3_BOOT_DISABLE))) &&
        (parsed.pcie_generation ||
         (parsed.present & (UINT32_C(1) << CMP_FIELD_GEN3))))
        goto invalid;
    if (parsed.pcie_generation &&
        (parsed.present & (UINT32_C(1) << CMP_FIELD_GEN3)) &&
        parsed.values[CMP_FIELD_GEN3] == 1)
        goto invalid;
    if (parsed.pcie_generation == 4 &&
        (parsed.present & (UINT32_C(1) << CMP_FIELD_GEN4)) &&
        parsed.values[CMP_FIELD_GEN4] == 1)
        goto invalid;
    /* vram48 chooses individual dies' memory, so it is per card and 10 GB only. */
    if (parsed.vram48 && (parsed.scope_all || parsed.device != 0x2082))
        goto invalid;
    *out = parsed;
    return 0;

invalid:
    clear_config(out);
    return -1;
}

static void merge_common(const cmp_config_set *set, cmp_config *out)
{
    if (!set->has_common || out->device != set->common.device)
        return;
    for (unsigned int field = 0; field < CMP_FIELD_COUNT; ++field) {
        uint32_t bit = 1u << field;
        if (!(out->present & bit) && (set->common.present & bit)) {
            out->present |= bit;
            out->values[field] = set->common.values[field];
        }
    }
    if (!out->pcie_generation) out->pcie_generation = set->common.pcie_generation;
    if (!out->pci_device_id) out->pci_device_id = set->common.pci_device_id;
    if (!out->subsystem_id) out->subsystem_id = set->common.subsystem_id;
    if (!out->nafll_repair) out->nafll_repair = set->common.nafll_repair;
    if (!out->tpc_clear) out->tpc_clear = set->common.tpc_clear;
    if (!out->tpc_clear2) out->tpc_clear2 = set->common.tpc_clear2;
    if (!out->tpc128) out->tpc128 = set->common.tpc128;
    if (!out->reconfig_force) out->reconfig_force = set->common.reconfig_force;
    if (!(out->options_present & CMP_CONFIG_INITIALIZE)) {
        out->initialize = set->common.initialize;
        out->options_present |= set->common.options_present & CMP_CONFIG_INITIALIZE;
    }
    if (!(out->options_present & CMP_CONFIG_MIG_PREPARE)) {
        out->mig_prepare = set->common.mig_prepare;
        out->options_present |= set->common.options_present & CMP_CONFIG_MIG_PREPARE;
    }
}

int cmp_config_resolve(const cmp_config_set *set, uint16_t device,
                       uint32_t ecid_high, uint64_t ecid_low,
                       cmp_config *out, size_t *card_index)
{
    size_t i;
    if (!set || !out || !card_index)
        return -1;
    *card_index = CMP_MAX_CONFIGS;
    for (i = 0; (ecid_high || ecid_low) && i < set->count; ++i) {
        if (set->cards[i].ecid_high != ecid_high || set->cards[i].ecid_low != ecid_low)
            continue;
        if (!cmp_config_device_matches(&set->cards[i], device))
            return -1;
        *out = set->cards[i];
        *card_index = i;
        merge_common(set, out);
        /* Checked after inheritance: a common record can supply any of these. */
        if (out->vram48 && (!out->initialize || out->mig_prepare || out->tpc_clear ||
                            out->tpc_clear2 || out->tpc128))
            return -1;
        return 1;
    }
    if (!set->has_common || device != set->common.device)
        return 0;
    *out = set->common;
    out->ecid_high = ecid_high;
    out->ecid_low = ecid_low;
    return 1;
}

static void clear_config_set(cmp_config_set *set)
{
    unsigned char *bytes = (unsigned char *)set;
    size_t i;
    for (i = 0; i < sizeof(*set); i++)
        bytes[i] = 0;
}

int cmp_config_set_parse(const char *data, size_t size, cmp_config_set *out)
{
    cmp_config_set parsed;
    cmp_config entry;
    size_t start = 0;
    size_t position = 0;
    if (!out)
        return -1;
    clear_config_set(&parsed);
    if (!data)
        goto invalid;
    for (;;) {
        size_t end = size;
        size_t i;
        int separator = 0;
        while (position < size) {
            size_t line_start = position;
            size_t line_end;
            while (position < size && data[position] != '\n')
                position++;
            line_end = position;
            if (position < size) {
                position++;
                if (line_end > line_start && data[line_end - 1] == '\r')
                    line_end--;
            }
            while (line_start < line_end &&
                   (data[line_start] == ' ' || data[line_start] == '\t')) line_start++;
            while (line_end > line_start &&
                   (data[line_end - 1] == ' ' || data[line_end - 1] == '\t')) line_end--;
            if (matches(data + line_start, line_end - line_start, "---")) {
                end = line_start;
                separator = 1;
                break;
            }
        }
        if (parse_record(data + start, end - start, &entry, parsed.count || parsed.has_common))
            goto invalid;
        if (entry.scope_all) {
            if (parsed.has_common)
                goto invalid;
            parsed.common = entry;
            parsed.has_common = 1;
        } else {
            if (parsed.count == CMP_MAX_CONFIGS)
                goto invalid;
            for (i = 0; i < parsed.count; i++) {
                if (parsed.cards[i].ecid_high == entry.ecid_high &&
                    parsed.cards[i].ecid_low == entry.ecid_low)
                    goto invalid;
            }
            parsed.cards[parsed.count++] = entry;
        }
        if (!separator)
            break;
        start = position;
    }
    *out = parsed;
    return 0;

invalid:
    clear_config_set(out);
    return -1;
}

int cmp_config_device_matches(const cmp_config *config, uint16_t device)
{
    if (!config)
        return 0;
    return device == config->device ||
           (config->pci_device_id && config->pci_device_id == device) ||
           ((config->present & (1U << CMP_FIELD_DEV_ID)) &&
            config->values[CMP_FIELD_DEV_ID] == device);
}

int cmp_config_needs_booter(const cmp_config *config)
{
    return config && (config->initialize || config->tpc_clear ||
                      config->tpc_clear2 || config->tpc128 ||
                      ((config->present & (1u << CMP_FIELD_P2P)) &&
                       config->values[CMP_FIELD_P2P]));
}
