#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "config.h"

#define BASE "version=1\necid=0x123456789abcdef001234567\ndevice=0x2082\n"

static cmp_config parse(const char *text)
{
    cmp_config_set set;
    assert(cmp_config_set_parse(text, strlen(text), &set) == 0);
    assert(set.count + (size_t)set.has_common == 1);
    return set.has_common ? set.common : set.cards[0];
}

static void reject(const char *text)
{
    static cmp_config_set set, zero;
    memset(&set, 0xa5, sizeof(set));
    assert(cmp_config_set_parse(text, strlen(text), &set) == -1);
    assert(memcmp(&set, &zero, sizeof(set)) == 0);
}

int main(void)
{
    cmp_config c = parse(BASE), resolved;
    cmp_config_set set;
    size_t index;
    char text[4096];
    const char *unsupported[] = { "unknown", "typo", "unsupported_option" };
    const struct { const char *name; unsigned field; unsigned max; } fields[] = {
        {"gpc", CMP_FIELD_GPC, 255}, {"tpc0", CMP_FIELD_TPC0, 255},
        {"tpc1", CMP_FIELD_TPC1, 255}, {"tpc2", CMP_FIELD_TPC2, 255},
        {"tpc3", CMP_FIELD_TPC3, 255}, {"tpc4", CMP_FIELD_TPC4, 255},
        {"tpc5", CMP_FIELD_TPC5, 255}, {"tpc6", CMP_FIELD_TPC6, 255},
        {"tpc7", CMP_FIELD_TPC7, 255}, {"gen3", CMP_FIELD_GEN3, 1},
        {"gen4", CMP_FIELD_GEN4, 1}, {"gen3_disable", CMP_FIELD_GEN3_DISABLE, 1},
        {"gen3_boot_disable", CMP_FIELD_GEN3_BOOT_DISABLE, 1},
        {"dev_id", CMP_FIELD_DEV_ID, 65535}, {"iddq", CMP_FIELD_IDDQ, UINT32_MAX},
        {"speedo", CMP_FIELD_SPEEDO, UINT32_MAX}, {"p2p", CMP_FIELD_P2P, 1}
    };
    assert(!c.initialize && !c.present && !c.mig_prepare);
    assert(!cmp_config_needs_booter(&c));
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        snprintf(text, sizeof(text), BASE "%s=0x%x\n", fields[i].name, fields[i].max);
        c = parse(text);
        assert(c.present == (1u << fields[i].field));
        assert(c.values[fields[i].field] == fields[i].max);
        snprintf(text, sizeof(text), BASE "%s=0x%llx\n", fields[i].name,
                 (unsigned long long)fields[i].max + 1);
        reject(text);
        snprintf(text, sizeof(text), BASE "%s=0x1\n%s=0x1\n", fields[i].name, fields[i].name);
        reject(text);
    }
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); ++i) {
        snprintf(text, sizeof(text), BASE "%s=0x1\n", unsupported[i]);
        reject(text);
        snprintf(text, sizeof(text), BASE "%s=0x0\n", unsupported[i]);
        reject(text);
    }
    c = parse(BASE "initialize=0x1\nnafll_repair=0x1\npcie=0x4\n"
                   "pci_device_id=0x1234\nsubsystem_id=0xffff\nmig_prepare=0x1\n");
    assert(c.initialize && c.nafll_repair && c.pcie_generation == 4 && c.mig_prepare);
    assert(c.pci_device_id == 0x1234 && c.subsystem_id == 0xffff);
    assert(cmp_config_needs_booter(&c));
    c = parse("version=1\necid=0x123456789abcdef001234567\ndevice=0x1234\npci_device_id=0x5678\n");
    assert(cmp_config_device_matches(&c, 0x1234));
    assert(cmp_config_device_matches(&c, 0x5678));
    assert(!cmp_config_device_matches(&c, 0x2082));
    c = parse(BASE "tpc_clear=0x100\ntpc_clear2=0x2\nreconfig_force=0x1\ntpc128=0x1\n");
    assert(c.tpc_clear == 0x100 && c.tpc_clear2 == 2 && c.tpc128 && c.reconfig_force);
    assert(cmp_config_needs_booter(&c));
    c = parse(BASE "nafll_repair=0x0\nreconfig_force=0x0\ntpc128=0x0\n");
    assert(!c.nafll_repair && !c.reconfig_force && !c.tpc128 && !cmp_config_needs_booter(&c));
    c = parse(BASE "nafll_repair=0x0\nnafll_repair=0x1\nnafll_repair=0x0\n"
                   "tpc_clear=0x1\nreconfig_force=0x0\nreconfig_force=0x1\nreconfig_force=0x0\n"
                   "tpc128=0x0\ntpc128=0x1\ntpc128=0x0\n");
    assert(c.nafll_repair == 1 && c.reconfig_force == 1 && c.tpc128 == 1);
    reject(BASE "nafll_repair=0x2\n");
    reject(BASE "reconfig_force=0x2\n");
    reject(BASE "tpc128=0x2\n");
    reject(BASE "nafll_repair=0x1\nnafll_repair=0x1\n");
    reject(BASE "tpc_clear=0x1\nreconfig_force=0x1\nreconfig_force=0x1\n");
    reject(BASE "tpc128=0x1\ntpc128=0x1\n");
    reject("version=1\necid=0x000000000000000000000000\ndevice=0x2082\n");
    c = parse("version=1\necid=0x000000010000000000000000\ndevice=0x2082\n");
    assert(c.ecid_high == 1 && !c.ecid_low);
    c = parse("version=1\necid=0x000000000000000000000001\ndevice=0x2082\n");
    assert(!c.ecid_high && c.ecid_low == 1);
    strcpy(text, "version=1\nscope=all\ndevice=0x2082\n"
                 "---\necid=0X000000000000000000000000\ndevice=0x2082\n");
    assert(cmp_config_set_parse(text, strlen(text), &set) == -1);
    assert(!set.count && !set.has_common);
    strcpy(text, "version=1\nscope=all\ndevice=0x2082\nnafll_repair=0x1\n"
                 "tpc_clear=0x1\nreconfig_force=0x1\ntpc128=0x1\n"
                 "---\n" BASE "nafll_repair=0x0\nreconfig_force=0x0\ntpc128=0x0\n");
    assert(cmp_config_set_parse(text, strlen(text), &set) == 0);
    assert(cmp_config_resolve(&set, 0x2082, 0x12345678, UINT64_C(0x9abcdef001234567), &resolved, &index) == 1);
    assert(resolved.nafll_repair && resolved.reconfig_force && resolved.tpc128);
    for (unsigned generation = 2; generation <= 4; ++generation) {
        snprintf(text, sizeof(text), BASE "pcie=0x%x\n", generation);
        assert(parse(text).pcie_generation == generation);
    }
    reject(BASE "pcie=0x5\n");
    reject(BASE "initialize=0x2\n");
    reject(BASE "mig_prepare=0x2\n");
    reject(BASE "initialize=0x1\nvram48=0x2\n");
    reject(BASE "initialize=0x1\nvram48=0x1\nvram48=0x1\n");
    reject("version=1\nscope=all\ndevice=0x2082\ninitialize=0x1\nvram48=0x1\n");
    reject("version=1\necid=0x123456789abcdef001234567\ndevice=0x20c2\ninitialize=0x1\nvram48=0x1\n");
    {
        static const struct { const char *text; int result; } cases[] = {
            {BASE "initialize=0x1\nvram48=0x1\ntpc5=0x10\npcie=0x4\n", 1},
            {BASE "vram48=0x1\n", -1},
            {BASE "initialize=0x1\nvram48=0x1\nmig_prepare=0x1\n", -1},
            {BASE "initialize=0x1\nvram48=0x1\ntpc_clear=0x1\n", -1},
            {BASE "initialize=0x1\nvram48=0x1\ntpc128=0x1\n", -1},
            {"version=1\nscope=all\ndevice=0x2082\ninitialize=0x1\n---\n" BASE "vram48=0x1\n", 1},
            {"version=1\nscope=all\ndevice=0x2082\ninitialize=0x1\nmig_prepare=0x1\n---\n" BASE "vram48=0x1\n", -1},
        };
        for (size_t n = 0; n < sizeof(cases) / sizeof(cases[0]); ++n) {
            assert(cmp_config_set_parse(cases[n].text, strlen(cases[n].text), &set) == 0);
            assert(cmp_config_resolve(&set, 0x2082, 0x12345678, UINT64_C(0x9abcdef001234567),
                                      &resolved, &index) == cases[n].result);
            assert(cases[n].result < 0 || resolved.vram48 == 1);
        }
    }
    reject(BASE "gpc=0x1\ntpc_clear=0x1\n");
    reject(BASE "gen3_disable=0x1\npcie=0x3\n");
    reject(BASE "gpc=0x1\ngpc=0x2\n");
    reject(BASE "gpc=not-hex\n");
    reject("version=1\ndevice=0x2082\n");
    reject("version=2\necid=0x123456789abcdef001234567\ndevice=0x2082\n");
    strcpy(text, "version=1\nscope=all\ndevice=0x2082\ninitialize=0x1\nmig_prepare=0x1\ngpc=0x0\n"
                 "---\n" BASE "initialize=0x0\nmig_prepare=0x0\ntpc1=0x20\n");
    assert(cmp_config_set_parse(text, strlen(text), &set) == 0);
    assert(cmp_config_resolve(&set, 0x2082, 0x12345678, UINT64_C(0x9abcdef001234567), &resolved, &index) == 1);
    assert(index == 0 && !resolved.initialize && !resolved.mig_prepare);
    assert(resolved.present == ((1u << CMP_FIELD_GPC) | (1u << CMP_FIELD_TPC1)));
    assert(resolved.values[CMP_FIELD_TPC1] == 0x20);
    assert(cmp_config_resolve(&set, 0x2082, 0, 42, &resolved, &index) == 1);
    assert(index == CMP_MAX_CONFIGS && resolved.initialize && resolved.mig_prepare && resolved.ecid_low == 42);
    assert(cmp_config_resolve(&set, 0x2082, 0, 0, &resolved, &index) == 1);
    assert(index == CMP_MAX_CONFIGS && resolved.scope_all && resolved.initialize && resolved.mig_prepare);
    assert(!resolved.ecid_high && !resolved.ecid_low);
    assert(cmp_config_resolve(&set, 0x1234, 0, 0, &resolved, &index) == 0);
    memset(&set, 0, sizeof(set));
    assert(cmp_config_resolve(&set, 0x2082, 0, 42, &resolved, &index) == 0);
    strcpy(text, BASE "---\n" BASE);
    assert(cmp_config_set_parse(text, strlen(text), &set) == -1);
    assert(!set.count);
    c = parse("\xef\xbb\xbf \t# 中文注释\r\n\tversion = 1\r\n"
              "ecid = 0X123456789ABCDEF001234567\r\n device = 0X82 \t\r\n tpc0 = 0XfF\n");
    assert(c.device == 0x82 && c.ecid_high == 0x12345678);
    assert(c.ecid_low == UINT64_C(0x9abcdef001234567) && c.values[CMP_FIELD_TPC0] == 255);
    c = parse(BASE "#\xff\x80\n");
    assert(c.device == 0x2082);
    reject(BASE "tpc0=\xff\n");
    reject("ecid=0x123456789abcdef001234567\ndevice=0x2082\n");
    strcpy(text, "\xef\xbb\xbf# 公共设置\nversion=1\nscope=all\ndevice=0X2082\ninitialize=0X1\n"
                 "\t--- \t\n# 单卡设置\necid=0X123456789ABCDEF001234567\ndevice=0x2082\ntpc1=0X20\n"
                 "---\necid=0x000000000000000000000002\ndevice=0x2082\n");
    assert(cmp_config_set_parse(text, strlen(text), &set) == 0 && set.count == 2);
    assert(cmp_config_resolve(&set, 0x2082, 0x12345678, UINT64_C(0x9abcdef001234567), &resolved, &index) == 1);
    assert(index == 0 && resolved.initialize && resolved.values[CMP_FIELD_TPC1] == 0x20);
    assert(cmp_config_resolve(&set, 0x2082, 0, 2, &resolved, &index) == 1);
    assert(index == 1 && resolved.initialize);
    assert(cmp_config_resolve(&set, 0x2082, 0, 0, &resolved, &index) == 1 && index == CMP_MAX_CONFIGS);
    strcpy(text, BASE "---\nversion=2\necid=0x000000000000000000000002\ndevice=0x2082\n");
    assert(cmp_config_set_parse(text, strlen(text), &set) == -1);

    /* P2P field: booter requirement, inheritance and per-card override */
    c = parse(BASE "p2p=0x1\n");
    assert((c.present & (1u << CMP_FIELD_P2P)) && c.values[CMP_FIELD_P2P] == 1);
    assert(cmp_config_needs_booter(&c));
    c = parse(BASE "p2p=0x0\n");
    assert((c.present & (1u << CMP_FIELD_P2P)) && c.values[CMP_FIELD_P2P] == 0);
    assert(!cmp_config_needs_booter(&c));
    strcpy(text, "version=1\nscope=all\ndevice=0x2082\np2p=0x1\n"
                 "---\n" BASE "p2p=0x0\n");
    assert(cmp_config_set_parse(text, strlen(text), &set) == 0);
    assert(cmp_config_resolve(&set, 0x2082, 0x12345678, UINT64_C(0x9abcdef001234567), &resolved, &index) == 1);
    assert(resolved.values[CMP_FIELD_P2P] == 0 && !cmp_config_needs_booter(&resolved));
    assert(cmp_config_resolve(&set, 0x2082, 0, 99, &resolved, &index) == 1);
    assert(resolved.values[CMP_FIELD_P2P] == 1 && cmp_config_needs_booter(&resolved));
    return 0;
}
