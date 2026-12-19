#ifndef CMP_CONFIG_H
#define CMP_CONFIG_H

#include <stddef.h>
#include <stdint.h>

enum cmp_config_field {
    CMP_FIELD_GPC,
    CMP_FIELD_TPC0,
    CMP_FIELD_TPC1,
    CMP_FIELD_TPC2,
    CMP_FIELD_TPC3,
    CMP_FIELD_TPC4,
    CMP_FIELD_TPC5,
    CMP_FIELD_TPC6,
    CMP_FIELD_TPC7,
    CMP_FIELD_NVLINK_PRESERVE,
    CMP_FIELD_GEN3,
    CMP_FIELD_GEN4,
    CMP_FIELD_GEN3_DISABLE,
    CMP_FIELD_GEN3_BOOT_DISABLE,
    CMP_FIELD_DEV_ID,
    CMP_FIELD_IDDQ,
    CMP_FIELD_SPEEDO,
    CMP_FIELD_P2P,
    CMP_FIELD_COUNT
};

#define CMP_PREBOOT_FIELDS (0x1ffu | (1u << CMP_FIELD_GEN3) | \
    (1u << CMP_FIELD_GEN4) | (1u << CMP_FIELD_GEN3_DISABLE) | \
    (1u << CMP_FIELD_GEN3_BOOT_DISABLE) | (1u << CMP_FIELD_DEV_ID) | \
    (1u << CMP_FIELD_IDDQ) | (1u << CMP_FIELD_SPEEDO) | \
    (1u << CMP_FIELD_P2P))

_Static_assert(CMP_FIELD_COUNT <= 32, "config present mask capacity");

#define CMP_CONFIG_INITIALIZE (1u << 0)
#define CMP_CONFIG_MIG_PREPARE (1u << 1)
#define CMP_CONFIG_VRAM48 (1u << 2)

typedef struct {
    uint32_t ecid_high;
    uint64_t ecid_low;
    uint16_t device;
    uint16_t subsystem_id;
    uint16_t pci_device_id;
    uint32_t present;
    uint32_t values[CMP_FIELD_COUNT];
    uint32_t pcie_generation;
    uint32_t initialize;
    uint32_t mig_prepare;
    uint32_t vram48;
    uint32_t nafll_repair;
    uint32_t tpc_clear;
    uint32_t tpc_clear2;
    uint32_t reconfig_force;
    uint32_t tpc128;
    uint32_t options_present;
    uint32_t scope_all;
} cmp_config;

#define CMP_MAX_CONFIGS 16

typedef struct {
    cmp_config cards[CMP_MAX_CONFIGS];
    size_t count;
    cmp_config common;
    int has_common;
} cmp_config_set;

int cmp_config_set_parse(const char *data, size_t size, cmp_config_set *out);
int cmp_config_needs_booter(const cmp_config *config);
int cmp_config_device_matches(const cmp_config *config, uint16_t device);
int cmp_config_resolve(const cmp_config_set *set, uint16_t device,
                       uint32_t ecid_high, uint64_t ecid_low,
                       cmp_config *out, size_t *card_index);

#endif
