#include "../fuses.h"
#include <stdio.h>

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); return __LINE__; } } while (0)
#define EN_SW 0x00820040u
#define DISABLE_SW 0x00820084u
#define GFW 0x00118234u

static const uint32_t offsets[] = {
    DISABLE_SW, GFW, EN_SW,
    0x0082022c, 0x00820350, 0x00820230, 0x00820760,
    0x00820504, 0x00820764, 0x008205f4, 0x00820768,
    0x008205a0, 0x0082076c, 0x008204c4, 0x00820770,
    0x008204cc, 0x00820774, 0x00820b8c, 0x00820778,
    0x00820b88, 0x0082077c, 0x00820688, 0x00820684,
    0x00820250, 0x00820580, 0x00820228,
    0x0082380c, 0x00823810, 0x0082382c, 0x00820520, 0x00088708,
    0x008204d8, 0x008202d4, 0x008204a8, 0x008204ac,
    0x00820364, 0x00820368, 0x0082036c, 0x008205cc, 0x008205d0,
    0x00821030
};

#define REG_COUNT (sizeof(offsets) / sizeof(offsets[0]))

struct fake {
    uint32_t values[REG_COUNT];
    uint32_t initial[REG_COUNT];
    uint32_t write_offsets[4 * REG_COUNT];
    uint32_t write_values[4 * REG_COUNT];
    unsigned char read_seen[REG_COUNT];
    unsigned char snapshots[REG_COUNT];
    unsigned int reads;
    unsigned int writes;
    unsigned int traces;
    unsigned int rollback_traces;
    unsigned int failed_read_traces;
    unsigned int fail_read_at;
    unsigned int corrupt_read_at;
    unsigned int fail_write_at;
    unsigned int fail_restore_at;
    unsigned int disturb_at;
    int partial_write;
    int invalid_access;
    int missing_snapshot;
};

static unsigned int index_of(uint32_t offset)
{
    unsigned int i;
    for (i = 0; i < REG_COUNT; ++i)
        if (offsets[i] == offset)
            return i;
    return (unsigned int)REG_COUNT;
}

static void init_fake(struct fake *fake, int enabled)
{
    unsigned int i;
    *fake = (struct fake){ 0 };
    for (i = 0; i < REG_COUNT; ++i)
        fake->values[i] = 0xa5000000u | (2u * i + 2u);
    fake->values[index_of(DISABLE_SW)] = 0;
    fake->values[index_of(GFW)] = 0x000000ff;
    fake->values[index_of(EN_SW)] = 0xa5000000u | (unsigned int)enabled;
    for (i = 0; i < REG_COUNT; ++i)
        fake->initial[i] = fake->values[i];
}

static int fake_read(void *context, uint32_t offset, uint32_t *value)
{
    struct fake *fake = context;
    unsigned int i = index_of(offset);
    ++fake->reads;
    if (i == REG_COUNT) {
        fake->invalid_access = 1;
        return -1;
    }
    if (fake->reads == fake->fail_read_at)
        return -1;
    fake->read_seen[i] = 1;
    *value = fake->values[i];
    if (fake->reads == fake->corrupt_read_at)
        *value ^= offset == 0x00820520 ? 0x02000000u :
            offset == 0x00088708 ? 0x00200000u : 1u;
    return 0;
}

static int fake_write(void *context, uint32_t offset, uint32_t value)
{
    struct fake *fake = context;
    unsigned int i = index_of(offset);
    if (fake->writes == 0) {
        unsigned int reg;
        for (reg = 0; reg < REG_COUNT; ++reg)
            fake->snapshots[reg] = fake->read_seen[reg];
    }
    if (fake->writes < sizeof(fake->write_offsets) / sizeof(fake->write_offsets[0])) {
        fake->write_offsets[fake->writes] = offset;
        fake->write_values[fake->writes] = value;
    }
    ++fake->writes;
    if (i == REG_COUNT || offset == DISABLE_SW || offset == GFW) {
        fake->invalid_access = 1;
        return -1;
    }
    if (!fake->snapshots[i]) {
        fake->missing_snapshot = 1;
        return -1;
    }
    if (i >= 3 && i <= 21 && (i & 1u) &&
        !(fake->values[index_of(EN_SW)] & 1u))
        return 0;
    if (fake->writes == fake->fail_restore_at)
        return -1;
    if (fake->writes == fake->fail_write_at) {
        if (fake->partial_write)
            fake->values[i] = value;
        return -1;
    }
    fake->values[i] = value;
    if (fake->writes == fake->disturb_at)
        fake->values[index_of(0x00820250)] ^= 1u;
    return 0;
}

static void fake_trace(void *context, uint32_t offset, uint32_t expected,
                       uint32_t actual, int rollback)
{
    struct fake *fake = context;
    (void)expected;
    if (index_of(offset) == REG_COUNT)
        fake->invalid_access = 1;
    ++fake->traces;
    if (rollback)
        ++fake->rollback_traces;
    if (actual == UINT32_MAX)
        ++fake->failed_read_traces;
}

static cmp_io make_io(struct fake *fake)
{
    cmp_io io = { fake, fake_read, fake_write, fake_trace };
    return io;
}

static void request(cmp_config *config, unsigned int field, uint32_t value)
{
    config->present |= 1u << field;
    config->values[field] = value;
}

static int unchanged(const struct fake *fake)
{
    unsigned int i;
    for (i = 0; i < REG_COUNT; ++i)
        if (fake->values[i] != fake->initial[i])
            return 0;
    return !fake->invalid_access && !fake->missing_snapshot;
}

static int test_noop_and_validation(void)
{
    struct fake fake;
    cmp_config config = { 0 };
    cmp_io io = make_io(&fake);
    unsigned int field;
    init_fake(&fake, 0);
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
    CHECK(cmp_apply_fuses(&config, NULL) == CMP_FUSES_OK);
    CHECK(fake.reads == 0 && fake.writes == 0);
    config.present = 1u << CMP_FIELD_COUNT;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_UNSUPPORTED);
    config.present = 1u << 31;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_UNSUPPORTED);
    for (field = 0; field < CMP_FIELD_DEV_ID; ++field) {
        uint32_t invalid = field <= CMP_FIELD_TPC7 ? 0x100u :
            field == CMP_FIELD_NVLINK_PRESERVE ? 0x10000u : 2u;
        config = (cmp_config){ 0 };
        request(&config, field, invalid);
        CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_UNSUPPORTED);
    }
    config = (cmp_config){ 0 };
    request(&config, CMP_FIELD_DEV_ID, 0);
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_UNSUPPORTED);
    config.values[CMP_FIELD_DEV_ID] = 0x10000;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_UNSUPPORTED);
    CHECK(fake.reads == 0 && fake.writes == 0);
    CHECK(unchanged(&fake));
    return 0;
}

static int test_initialize_selector(void)
{
    struct fake fake;
    cmp_config config = { 0 };
    cmp_io io = make_io(&fake);
    unsigned int i;
    config.initialize = 1;
    init_fake(&fake, 0);
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
    CHECK(fake.writes == 1 && fake.write_offsets[0] == EN_SW);
    CHECK(fake.values[index_of(EN_SW)] == (fake.initial[index_of(EN_SW)] | 1u));
    for (i = 0; i < REG_COUNT; i++)
        if (offsets[i] != EN_SW) CHECK(fake.values[i] == fake.initial[i]);
    init_fake(&fake, 1);
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
    CHECK(fake.writes == 0 && unchanged(&fake));
    init_fake(&fake, 0);
    fake.fail_write_at = 1;
    fake.partial_write = 1;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_IO_ERROR);
    CHECK(unchanged(&fake));
    return 0;
}

static int test_prerequisites(void)
{
    struct fake fake;
    cmp_config config = { 0 };
    cmp_io io = make_io(&fake);
    static const uint32_t bad[] = { UINT32_MAX, 0xbadf0000, 0xbadf00ff };
    unsigned int i, j;
    request(&config, CMP_FIELD_GEN3, 1);
    init_fake(&fake, 0);
    fake.values[index_of(DISABLE_SW)] = 1;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_UNSUPPORTED);
    CHECK(fake.writes == 0);
    init_fake(&fake, 0);
    fake.values[index_of(GFW)] = 0xfe;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_UNSUPPORTED);
    CHECK(fake.writes == 0);
    for (i = 0; i < 2; ++i) {
        for (j = 0; j < sizeof(bad) / sizeof(bad[0]); ++j) {
            init_fake(&fake, 0);
            fake.values[i] = bad[j];
            CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_IO_ERROR);
            CHECK(fake.writes == 0);
        }
    }
    return 0;
}

static int test_gen3_and_direct(void)
{
    struct fake fake;
    cmp_config config = {0};
    cmp_io io = make_io(&fake);
    request(&config, CMP_FIELD_GEN3, 1);
    request(&config, CMP_FIELD_GEN4, 1);
    for (unsigned enabled = 0; enabled < 2; ++enabled) {
        init_fake(&fake, enabled);
        CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
        CHECK(fake.writes == 4u + !enabled);
        CHECK(fake.values[index_of(0x820250)] == (fake.initial[index_of(0x820250)] | 1u));
        CHECK(fake.values[index_of(0x820580)] == (fake.initial[index_of(0x820580)] | 1u));
        CHECK(fake.values[index_of(0x820520)] == (fake.initial[index_of(0x820520)] | 0x02000000u));
        CHECK(fake.values[index_of(0x88708)] == (fake.initial[index_of(0x88708)] & ~0x00200000u));
        CHECK(fake.values[index_of(0x820228)] == fake.initial[index_of(0x820228)]);
        CHECK(fake.values[index_of(0x82380c)] == fake.initial[index_of(0x82380c)]);
        CHECK(fake.values[index_of(0x820684)] == fake.initial[index_of(0x820684)]);
    }
    return 0;
}
static int test_independent_gen3(void)
{
    static const unsigned int fields[] = {
        CMP_FIELD_GEN3_DISABLE, CMP_FIELD_GEN3_BOOT_DISABLE
    };
    static const uint32_t regs[] = { 0x00820250, 0x00820580 };
    struct fake fake;
    cmp_io io = make_io(&fake);
    unsigned int selected, value, enabled, i;
    for (selected = 1; selected <= 3; ++selected) {
        for (value = 0; value <= 1; ++value) {
            for (enabled = 0; enabled <= 1; ++enabled) {
                cmp_config config = { 0 };
                init_fake(&fake, (int)enabled);
                for (i = 0; i < 2; ++i) {
                    fake.values[index_of(regs[i])] |= 1u;
                    fake.initial[index_of(regs[i])] = fake.values[index_of(regs[i])];
                    if (selected & (1u << i))
                        request(&config, fields[i], value ^ (selected == 3 && i == 1));
                }
                CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
                CHECK(fake.writes == (selected == 3 ? 2u : 1u) + !enabled);
                for (i = 0; i < REG_COUNT; ++i) {
                    uint32_t expected = fake.initial[i];
                    unsigned int field;
                    if (offsets[i] == EN_SW)
                        expected |= 1u;
                    for (field = 0; field < 2; ++field)
                        if (offsets[i] == regs[field] && (selected & (1u << field)))
                            expected = (expected & ~1u) | config.values[fields[field]];
                    CHECK(fake.values[i] == expected);
                }
                CHECK(!fake.invalid_access && !fake.missing_snapshot);
            }
        }
    }
    return 0;
}

static int test_gen4_encoding(void)
{
    struct fake fake;
    cmp_config config;
    cmp_io io = make_io(&fake);
    unsigned int enabled, value, i;
    unsigned int gen4 = index_of(0x00820520);
    unsigned int advertise = index_of(0x00088708);
    for (enabled = 0; enabled < 2; ++enabled) {
        for (value = 0; value < 2; ++value) {
            init_fake(&fake, (int)enabled);
            fake.values[gen4] = (fake.values[gen4] & ~0x02000000u) |
                ((value ^ 1u) << 25);
            fake.initial[gen4] = fake.values[gen4];
            fake.values[advertise] = (fake.values[advertise] & ~0x00200000u) |
                (value << 21);
            fake.initial[advertise] = fake.values[advertise];
            config = (cmp_config){ 0 };
            request(&config, CMP_FIELD_GEN4, value);
            CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
            CHECK(fake.writes == (enabled ? 2u : 3u));
            CHECK(fake.values[gen4] ==
                  ((fake.initial[gen4] & ~0x02000000u) | (value << 25)));
            CHECK(fake.values[advertise] ==
                  ((fake.initial[advertise] & ~0x00200000u) | ((value ^ 1u) << 21)));
            CHECK(fake.write_offsets[fake.writes - 2] == 0x00820520);
            CHECK(fake.write_values[fake.writes - 2] == fake.values[gen4]);
            CHECK(fake.write_offsets[fake.writes - 1] == 0x00088708);
            CHECK(fake.write_values[fake.writes - 1] == fake.values[advertise]);
            CHECK(fake.values[index_of(EN_SW)] == (fake.initial[index_of(EN_SW)] | 1u));
            for (i = 0; i < REG_COUNT; ++i)
                if (i != gen4 && i != advertise && offsets[i] != EN_SW)
                    CHECK(fake.values[i] == fake.initial[i]);
            CHECK(!fake.invalid_access && !fake.missing_snapshot);
        }
    }
    return 0;
}

static int test_cp_seed_and_preserve(void)
{
    struct fake fake;
    cmp_config config = { 0 };
    cmp_io io = make_io(&fake);
    unsigned int i;
    request(&config, CMP_FIELD_GPC, 0x53);
    request(&config, CMP_FIELD_TPC3, 0x17);
    init_fake(&fake, 0);
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
    CHECK(fake.writes == 15);
    for (i = 0; i < 10; ++i) {
        unsigned int cp = 3 + i * 2;
        uint32_t mask = i == 9 ? 0xffffu : 0xffu;
        uint32_t expected = fake.initial[cp + 1] & mask;
        CHECK(fake.write_offsets[i + 1] == offsets[cp]);
        CHECK(fake.write_values[i + 1] == ((fake.initial[cp] & ~mask) | expected));
        if (i == CMP_FIELD_GPC || i == CMP_FIELD_TPC3)
            expected = config.values[i];
        CHECK(fake.values[cp] == ((fake.initial[cp] & ~mask) | expected));
        CHECK(fake.values[cp + 1] == ((fake.initial[cp + 1] & ~mask) | expected));
    }
    CHECK(fake.write_offsets[0] == EN_SW);
    CHECK(fake.write_offsets[11] == 0x0082022c);
    CHECK(fake.write_offsets[12] == 0x00820350);
    CHECK(fake.write_offsets[13] == 0x008205a0);
    CHECK(fake.write_offsets[14] == 0x0082076c);
    CHECK(fake.values[index_of(EN_SW)] == (fake.initial[index_of(EN_SW)] | 1u));
    CHECK(!fake.invalid_access && !fake.missing_snapshot);

    init_fake(&fake, 1);
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
    CHECK(fake.writes == 4);
    CHECK(fake.write_offsets[0] == 0x0082022c);
    CHECK(fake.write_offsets[1] == 0x00820350);
    CHECK(fake.write_offsets[2] == 0x008205a0);
    CHECK(fake.write_offsets[3] == 0x0082076c);
    for (i = 0; i < REG_COUNT; ++i) {
        if (i == 3 || i == 4)
            CHECK(fake.values[i] == ((fake.initial[i] & ~0xffu) | 0x53u));
        else if (i == 11 || i == 12)
            CHECK(fake.values[i] == ((fake.initial[i] & ~0xffu) | 0x17u));
        else
            CHECK(fake.values[i] == fake.initial[i]);
    }
    CHECK(!fake.invalid_access && !fake.missing_snapshot);
    return 0;
}

static int test_failure_sweeps(void)
{
    struct fake fake;
    cmp_io io = make_io(&fake);
    for (unsigned field = 0; field < CMP_FIELD_COUNT; ++field) {
        cmp_config config = {0};
        request(&config, field, 1);
        if (!(CMP_PREBOOT_FIELDS & (1u << field))) {
            init_fake(&fake, 0);
            CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_UNSUPPORTED);
            CHECK(!fake.writes && !fake.reads);
            continue;
        }
        for (unsigned enabled = 0; enabled < 2; ++enabled) {
            init_fake(&fake, enabled);
            CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
            unsigned reads = fake.reads, writes = fake.writes;
            for (unsigned fault = 1; fault <= reads; ++fault) {
                init_fake(&fake, enabled);
                fake.fail_read_at = fault;
                CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_IO_ERROR);
                CHECK(unchanged(&fake));
            }
            for (unsigned fault = 1; fault <= writes; ++fault) {
                init_fake(&fake, enabled);
                fake.fail_write_at = fault;
                fake.partial_write = 1;
                CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_IO_ERROR);
                CHECK(unchanged(&fake));
            }
        }
    }
    return 0;
}
static int test_verify_and_rollback_failures(void)
{
    struct fake fake;
    cmp_config config = { 0 };
    cmp_io io = make_io(&fake);
    request(&config, CMP_FIELD_GEN3, 1);
    init_fake(&fake, 1);
    fake.corrupt_read_at = 6;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_VERIFY_FAILED);
    CHECK(unchanged(&fake));
    CHECK(fake.traces == 2 && fake.rollback_traces == 1);

    init_fake(&fake, 1);
    fake.disturb_at = 2;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_VERIFY_FAILED);
    CHECK(unchanged(&fake));
    CHECK(fake.write_offsets[2] == 0x00820580);
    CHECK(fake.write_offsets[3] == 0x00820250);

    init_fake(&fake, 1);
    fake.fail_read_at = 6;
    fake.fail_restore_at = 2;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_ROLLBACK_FAILED);
    CHECK(fake.traces == 2 && fake.rollback_traces == 1);
    CHECK(!unchanged(&fake));

    init_fake(&fake, 1);
    fake.fail_write_at = 2;
    fake.partial_write = 1;
    fake.fail_read_at = 7;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_ROLLBACK_FAILED);
    CHECK(fake.rollback_traces == 2);
    CHECK(unchanged(&fake));

    init_fake(&fake, 1);
    fake.fail_write_at = 1;
    fake.partial_write = 1;
    fake.corrupt_read_at = 6;
    CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_ROLLBACK_FAILED);
    CHECK(unchanged(&fake));
    return 0;
}

static int test_optional_fields(void)
{
    static const struct {
        unsigned int field;
        uint32_t first;
        uint32_t second;
        uint32_t mask;
    } cases[] = {
        { CMP_FIELD_DEV_ID, 0x008204d8, 0, 0xffff },
        { CMP_FIELD_IDDQ, 0x008202d4, 0, UINT32_MAX },
        { CMP_FIELD_SPEEDO, 0x008204a8, 0x008204ac, UINT32_MAX },
    };
    static const uint32_t values[] = { 0, 1, 0xff, 0xffff, 0x87654321, 0xfffffffe };
    static const uint32_t sentinels[] = { UINT32_MAX, 0xbadf0000, 0xbadfffff };
    struct fake fake;
    cmp_io io = make_io(&fake);
    unsigned int c, v, enabled, i;
    CHECK(sizeof(cases) / sizeof(cases[0]) == 3);
    for (c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        cmp_config config = { 0 };
        CHECK(cases[c].field == CMP_FIELD_DEV_ID + c);
        config.device = 0x2082;
        config.ecid_high = 0x12345678;
        config.ecid_low = UINT64_C(0x9abcdef001234567);
        config.values[cases[c].field] = UINT32_MAX;
        init_fake(&fake, 0);
        CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
        CHECK(fake.reads == 0 && fake.writes == 0 && unchanged(&fake));
        for (enabled = 0; enabled < 2; ++enabled) {
            for (v = 0; v < sizeof(values) / sizeof(values[0]); ++v) {
                uint32_t value = values[v];
                if (cases[c].field == CMP_FIELD_DEV_ID &&
                    (value == 0 || value > cases[c].mask))
                    continue;
                init_fake(&fake, (int)enabled);
                request(&config, cases[c].field, value);
                CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
                CHECK(fake.writes == 1u + (cases[c].second != 0) + !enabled);
                for (i = 0; i < REG_COUNT; ++i) {
                    uint32_t expected = fake.initial[i];
                    if (offsets[i] == EN_SW)
                        expected |= 1u;
                    if (offsets[i] == cases[c].first || offsets[i] == cases[c].second)
                        expected = (expected & ~cases[c].mask) | value;
                    CHECK(fake.values[i] == expected);
                }
                CHECK(config.device == 0x2082);
                CHECK(config.ecid_high == 0x12345678);
                CHECK(config.ecid_low == UINT64_C(0x9abcdef001234567));
                CHECK(!fake.invalid_access && !fake.missing_snapshot);
            }
        }
        if (cases[c].mask == UINT32_MAX) {
            for (v = 0; v < sizeof(sentinels) / sizeof(sentinels[0]); ++v) {
                init_fake(&fake, 1);
                request(&config, cases[c].field, sentinels[v]);
                CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_IO_ERROR);
                CHECK(fake.rollback_traces == 1);
                CHECK(unchanged(&fake));
            }
        }
        init_fake(&fake, 1);
        request(&config, cases[c].field, 1);
        fake.fail_write_at = 1;
        fake.partial_write = 1;
        fake.fail_restore_at = 2;
        CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_ROLLBACK_FAILED);
        CHECK(fake.rollback_traces == 1);
        CHECK(!unchanged(&fake));
    }
    return 0;
}

static int test_p2p_fuse(void)
{
    struct fake fake;
    cmp_io io = make_io(&fake);
    unsigned int enabled, value, i;
    unsigned int p2p_idx = index_of(0x00821030);
    for (enabled = 0; enabled < 2; ++enabled) {
        for (value = 0; value < 2; ++value) {
            cmp_config config = { 0 };
            init_fake(&fake, (int)enabled);
            fake.values[p2p_idx] = 0xa5a50000u | value;
            fake.initial[p2p_idx] = fake.values[p2p_idx];
            request(&config, CMP_FIELD_P2P, value);
            CHECK(cmp_apply_fuses(&config, &io) == CMP_FUSES_OK);
            CHECK(fake.writes == 1u + !enabled);
            CHECK(fake.values[p2p_idx] == (0xa5a50000u | (value ^ 1u)));
            for (i = 0; i < REG_COUNT; ++i)
                if (i != p2p_idx && offsets[i] != EN_SW)
                    CHECK(fake.values[i] == fake.initial[i]);
        }
    }
    {
        cmp_config bad = { 0 };
        init_fake(&fake, 1);
        request(&bad, CMP_FIELD_P2P, 2);
        CHECK(cmp_apply_fuses(&bad, &io) == CMP_FUSES_UNSUPPORTED);
        CHECK(!fake.reads && !fake.writes);
    }
    return 0;
}

int main(void)
{
    int result;
    result = test_noop_and_validation();
    if (result != 0) return 1;
    result = test_initialize_selector();
    if (result != 0) return 1;
    result = test_prerequisites();
    if (result != 0) return 1;
    result = test_gen3_and_direct();
    if (result != 0) return 1;
    result = test_independent_gen3();
    if (result != 0) return 1;
    result = test_gen4_encoding();
    if (result != 0) return 1;
    result = test_cp_seed_and_preserve();
    if (result != 0) return 1;
    result = test_optional_fields();
    if (result != 0) return 1;
    result = test_p2p_fuse();
    if (result != 0) return 1;
    result = test_failure_sweeps();
    if (result != 0) return 1;
    return test_verify_and_rollback_failures() != 0;
}
