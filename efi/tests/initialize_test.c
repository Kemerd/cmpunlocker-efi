#include "initialize.h"

#include <string.h>

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)

static const uint32_t clone_offsets[] = {
    0x204, 0x208, 0x20c, 0x210, 0x214, 0x218, 0x21c, 0x220, 0x224, 0x254, 0x258
};

static const uint32_t tpc_cp[8] = {
    0x820230, 0x820504, 0x8205f4, 0x8205a0,
    0x8204c4, 0x8204cc, 0x820b8c, 0x820b88
};

struct reg {
    uint32_t address;
    uint32_t value;
    unsigned writes;
    unsigned reads;
};

struct mock {
    struct reg regs[384];
    unsigned count, reads, writes, fail_read, fail_write;
    uint32_t bad_address, bad_value, drop_address;
    unsigned stalls, idle_timeout, connectivity_failed, command_timeout;
    unsigned lock_timeout, strobe_timeout, wrong_count, forbidden;
    unsigned selection_timeout, lose_lock_after_selection;
    unsigned nafll_only;
    unsigned ring_traces;
    uint32_t traced_count, traced_irq0, traced_irq1;
    unsigned reset_stage, drop_reset_clear;
    uint32_t reset_values[2];
    unsigned tpc_only, rollback_traces;
    uint32_t write_addresses[128], write_values[128];
    uint32_t once_bad_address, once_bad_value;
    unsigned once_bad_after, poison_post;
    unsigned selector_alias, opt_before_selector;
    uint32_t mutate_address, mutate_value;
    unsigned mutate_on_read;
};

static struct reg *reg_at(struct mock *mock, uint32_t address)
{
    unsigned i;
    for (i = 0; i < mock->count; ++i)
        if (mock->regs[i].address == address)
            return &mock->regs[i];
    if (mock->count == sizeof(mock->regs) / sizeof(mock->regs[0]))
        return 0;
    mock->regs[mock->count].address = address;
    return &mock->regs[mock->count++];
}

static int inaccessible(struct mock *mock, uint32_t address)
{
    unsigned g;
    uint32_t disabled = reg_at(mock, 0x820350)->value;
    uint32_t fbpa = reg_at(mock, 0x820368)->value;
    for (g = 0; g < 24; ++g)
        if ((fbpa & (1U << g)) && address == 0x900204U + g * 0x4000U)
            return 1;
    for (g = 0; g < 8; ++g) {
        if (!(disabled & (1U << g)))
            continue;
        if ((address >= 0x1e0000U + g * 0x400U &&
             address < 0x1e0400U + g * 0x400U) ||
            address == 0x820760U + g * 4U ||
            address == 0x820c38U + g * 4U ||
            address == 0x820a40U + g * 4U)
            return 1;
    }
    return 0;
}

static int mock_read(void *context, uint32_t address, uint32_t *value)
{
    struct mock *mock = context;
    ++mock->reads;
    if (inaccessible(mock, address)) {
        ++mock->forbidden;
        return -1;
    }
    if (mock->reads == mock->fail_read)
        return -1;
    ++reg_at(mock, address)->reads;
    if (address == mock->mutate_address &&
        reg_at(mock, address)->reads == mock->mutate_on_read)
        reg_at(mock, address)->value = mock->mutate_value;
    if (address == mock->bad_address) {
        *value = mock->bad_value;
        return 0;
    }
    if (address == mock->once_bad_address && mock->writes >= mock->once_bad_after) {
        *value = mock->once_bad_value;
        mock->once_bad_address = 0;
        return 0;
    }
    if (address == 0x12004c && mock->idle_timeout) {
        *value = 3;
        return 0;
    }
    if (mock->selector_alias && address >= 0x820760 && address <= 0x82077c &&
        !(reg_at(mock, 0x820040)->value & 1U))
        mock->opt_before_selector |= 1U << ((address - 0x820760) / 4);
    *value = reg_at(mock, address)->value;
    return 0;
}

static int mock_write(void *context, uint32_t address, uint32_t value)
{
    struct mock *mock = context;
    unsigned g;
    ++mock->writes;
    if (mock->tpc_only && mock->writes <= 128) {
        mock->write_addresses[mock->writes - 1] = address;
        mock->write_values[mock->writes - 1] = value;
    }
    if (mock->nafll_only && (address < 0x1e0000U || address >= 0x1e2000U)) {
        ++mock->forbidden;
        return -1;
    }
    if (address == 0x122204 || address == 0x122780 || address == 0x120048) {
        ++mock->forbidden;
        return -1;
    }
    if (inaccessible(mock, address)) {
        ++mock->forbidden;
        return -1;
    }
    if (address >= 0x1e0000U && address < 0x1e2000U) {
        uint32_t offset = address & 0x3ffU;
        unsigned i;
        int allowed = offset == 0x200U || offset == 0x44U || offset == 0x58U;
        for (i = 0; i < sizeof(clone_offsets) / sizeof(clone_offsets[0]); ++i)
            if (offset == clone_offsets[i])
                allowed = 1;
        if (!allowed) {
            ++mock->forbidden;
            return -1;
        }
    }
    if (mock->writes == mock->fail_write)
        return -1;
    ++reg_at(mock, address)->writes;
    if (address == mock->drop_address)
        return 0;
    if (address == 0x120060) {
        if (mock->reset_stage == 0 && (value & 1U)) {
            mock->reset_values[0] = value;
            mock->reset_stage = 1;
        } else if (mock->reset_stage == 2 && !(value & 1U)) {
            if (mock->drop_reset_clear)
                return 0;
            mock->reset_values[1] = value;
            mock->reset_stage = 3;
        } else {
            ++mock->forbidden;
            return -1;
        }
    }
    reg_at(mock, address)->value = value;
    if (address == 0x12004c) {
        unsigned count = 0;
        if (value != 4 || mock->reset_stage != 4) {
            ++mock->forbidden;
            return -1;
        }
        if (!mock->command_timeout) {
            for (g = 0; g < 8; ++g)
                if (!(reg_at(mock, 0x820350)->value & (1U << g)))
                    ++count;
            reg_at(mock, 0x120078)->value = count + mock->wrong_count;
            reg_at(mock, 0x120050)->value = !mock->connectivity_failed;
            reg_at(mock, address)->value = 0;
        }
    }
    for (g = 0; g < 8; ++g) {
        if (mock->selector_alias && (reg_at(mock, 0x820040)->value & 1U) &&
            (address == 0x820040 || address == tpc_cp[g]))
            reg_at(mock, 0x820760U + g * 4U)->value = reg_at(mock, tpc_cp[g])->value & 0xffU;
        if (address == 0x820a40U + g * 4U && !mock->strobe_timeout)
            reg_at(mock, 0x820c38U + g * 4U)->value =
                reg_at(mock, 0x820760U + g * 4U)->value |
                reg_at(mock, 0x820838U + g * 4U)->value;
        if (mock->poison_post && address == 0x820760U)
            reg_at(mock, 0x820c38U + mock->poison_post * 4U)->value = 0xff;
        if (address == 0x1e0200U + g * 0x400U && value == 0x40)
            reg_at(mock, 0x1e0054U + g * 0x400U)->value = 0;
        if (address == 0x1e0200U + g * 0x400U && (value & 1U) && !mock->lock_timeout)
            reg_at(mock, address)->value |= 0x10000U;
        if (address == 0x1e0044U + g * 0x400U && value == 3 &&
            reg_at(mock, 0x1e0058U + g * 0x400U)->value == 5 &&
            (reg_at(mock, 0x1e0200U + g * 0x400U)->value & 1U)) {
            if (!mock->selection_timeout)
                reg_at(mock, 0x1e0054U + g * 0x400U)->value = 1;
            if (mock->lose_lock_after_selection)
                reg_at(mock, 0x1e0200U + g * 0x400U)->value &= ~0x10000U;
        }
    }
    return 0;
}

static void mock_stall(void *context, uint32_t microseconds)
{
    struct mock *mock = context;
    if (mock->reset_stage == 1 || mock->reset_stage == 3) {
        if (microseconds != 100)
            ++mock->forbidden;
        ++mock->reset_stage;
    }
    ++mock->stalls;
}

static void mock_trace(void *context, uint32_t address, uint32_t expected,
                       uint32_t actual, int rollback)
{
    struct mock *mock = context;
    (void)expected;
    if (rollback) {
        ++mock->rollback_traces;
        if (!mock->tpc_only)
            ++mock->forbidden;
    }
    if (address == 0x120050)
        mock->ring_traces |= 1U;
    if (address == 0x120078) {
        mock->ring_traces |= 2U;
        mock->traced_count = actual;
    }
    if (address == 0x120058) {
        mock->ring_traces |= 4U;
        mock->traced_irq0 = actual;
    }
    if (address == 0x12005c) {
        mock->ring_traces |= 8U;
        mock->traced_irq1 = actual;
    }
}

static void setup(struct mock *mock, cmp_config *config, cmp_gpu_io *io, int topology)
{
    unsigned g, i;
    memset(mock, 0, sizeof(*mock));
    memset(config, 0, sizeof(*config));
    memset(io, 0, sizeof(*io));
    config->initialize = 1;
    config->device = 0x2082;
    io->mmio.context = mock;
    io->mmio.read = mock_read;
    io->mmio.write = mock_write;
    io->mmio.trace = mock_trace;
    io->stall_us = mock_stall;
    reg_at(mock, 0x820368)->value = 0x30c;
    reg_at(mock, 0x820350)->value = 0x80;
    reg_at(mock, 0x820c1c)->value = 0x80;
    reg_at(mock, 0x820690)->value = 0xffffff;
    reg_at(mock, 0x120058)->value = 0x100;
    reg_at(mock, 0x12005c)->value = 0x200;
    reg_at(mock, 0x120060)->value = 0x12345678;
    for (g = 0; g < 8; ++g) {
        reg_at(mock, 0x1e0200U + g * 0x400U)->value = g == 2 ? 0x30000002 : 0x100d0001;
        reg_at(mock, 0x1e0054U + g * 0x400U)->value = g == 2 ? 0 : 1;
        reg_at(mock, 0x1e0044U + g * 0x400U)->value = g == 2 ? 0 : 3;
        reg_at(mock, 0x1e0058U + g * 0x400U)->value = g == 2 ? 0 : 5;
        for (i = 0; i < sizeof(clone_offsets) / sizeof(clone_offsets[0]); ++i)
            reg_at(mock, 0x1e0000U + g * 0x400U + clone_offsets[i])->value =
                g == 2 ? 0 : 0x1234U + i;
        reg_at(mock, 0x820760U + g * 4U)->value = g == 1 ? 0x20 : 0;
        reg_at(mock, 0x820c38U + g * 4U)->value = g == 1 ? 0x21 : 0;
    }
    if (topology) {
        config->present = 0x1ff;
        config->values[CMP_FIELD_GPC] = 0x80;
        config->values[CMP_FIELD_TPC1] = 0x20;
    }
}

static int initialize_phases(const cmp_config *config, const cmp_gpu_io *io)
{
    int result = cmp_initialize_memory(config, io);
    if (result != CMP_INITIALIZE_OK)
        return result;
    return cmp_initialize_topology(config, io);
}

static int phase_scope(void)
{
    static const uint32_t topology_masks[] = {
        0, 1U << CMP_FIELD_GEN4, 1U << CMP_FIELD_GPC, 1U << CMP_FIELD_TPC1
    };
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned profile, i, repair, r, station;
    for (profile = 0; profile < 2; ++profile) {
        setup(&mock, &config, &io, 1);
        config.device = profile ? 0x20c2 : 0x2082;
        config.nafll_repair = 1;
        mock.bad_address = 0x820350;
        mock.bad_value = 0xbad00100;
        CHECK(cmp_initialize_memory(&config, &io) == CMP_INITIALIZE_OK);
        CHECK(reg_at(&mock, 0x820040)->writes == 0);
        CHECK(reg_at(&mock, 0x820350)->writes == 0);
        CHECK(reg_at(&mock, 0x82022c)->writes == 0);
        CHECK(reg_at(&mock, 0x820690)->writes == 0);
        CHECK(reg_at(&mock, 0x120060)->writes == 0);
        CHECK(reg_at(&mock, 0x12004c)->writes == 0);
        for (i = 0; i < 8; ++i) {
            CHECK(reg_at(&mock, tpc_cp[i])->writes == 0);
            CHECK(reg_at(&mock, 0x820760U + i * 4U)->writes == 0);
            CHECK(reg_at(&mock, 0x820a40U + i * 4U)->writes == 0);
        }
        for (r = 0; r < mock.count; ++r) {
            uint32_t address = mock.regs[r].address;
            if (!mock.regs[r].writes)
                continue;
            CHECK(address == 0x82381c || address == 0x823820 ||
                  address == 0x9a0204 || address == 0x100ce0 ||
                  (address >= 0x900204 && address <= 0x95c204 &&
                   (address - 0x900204) % 0x4000 == 0));
        }
        CHECK(mock.forbidden == 0 && mock.stalls == 0);
        for (i = 0; i < sizeof(topology_masks) / sizeof(topology_masks[0]); ++i) {
            for (repair = 0; repair < 2; ++repair) {
                unsigned topology = (topology_masks[i] & 0x1ffU) != 0;
                setup(&mock, &config, &io, 1);
                config.device = profile ? 0x20c2 : 0x2082;
                config.present = topology_masks[i];
                config.nafll_repair = repair;
                mock.bad_address = 0x9a0204;
                mock.bad_value = 0xbad00100;
                CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_OK);
                CHECK(reg_at(&mock, 0x9a0204)->writes == 0);
                CHECK(reg_at(&mock, 0x100ce0)->writes == 0);
                for (station = 0; station < 24; ++station)
                    CHECK(reg_at(&mock, 0x900204U + station * 0x4000U)->writes == 0);
                CHECK(reg_at(&mock, 0x12004c)->writes == topology);
                CHECK(reg_at(&mock, 0x820690)->writes == topology);
                CHECK(reg_at(&mock, 0x82381c)->writes == topology);
                CHECK(reg_at(&mock, 0x823820)->writes == topology);
                CHECK(reg_at(&mock, 0x1e0a00)->writes == (topology || repair ? 2U : 0U));
                if (!topology && !repair)
                    CHECK(mock.reads == 0 && mock.writes == 0);
                CHECK(mock.forbidden == 0);
            }
        }
    }
    return 0;
}

static int phase_validation(void)
{
    int (*phases[])(const cmp_config *, const cmp_gpu_io *) = {
        cmp_initialize_memory, cmp_initialize_topology
    };
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io, invalid;
    unsigned phase, callback;
    for (phase = 0; phase < sizeof(phases) / sizeof(phases[0]); ++phase) {
        setup(&mock, &config, &io, 1);
        CHECK(phases[phase](0, &io) == CMP_INITIALIZE_UNSUPPORTED);
        config.initialize = 0;
        config.device = 0x220d;
        config.nafll_repair = 1;
        CHECK(phases[phase](&config, 0) == CMP_INITIALIZE_OK);
        config.initialize = 1;
        config.device = 0x2082;
        config.initialize = 2;
        CHECK(phases[phase](&config, &io) == CMP_INITIALIZE_UNSUPPORTED);
        config.initialize = 1;
        CHECK(phases[phase](&config, 0) == CMP_INITIALIZE_IO_ERROR);
        for (callback = 0; callback < 3; ++callback) {
            invalid = io;
            if (callback == 0)
                invalid.mmio.read = 0;
            else if (callback == 1)
                invalid.mmio.write = 0;
            else
                invalid.stall_us = 0;
            CHECK(phases[phase](&config, &invalid) == CMP_INITIALIZE_IO_ERROR);
        }
        CHECK(mock.reads == 0 && mock.writes == 0);
    }
    return 0;
}

static int initialize_stages(const cmp_config *config, const cmp_gpu_io *io,
                              unsigned *stages)
{
    int result = cmp_initialize_memory(config, io);
    if (result != CMP_INITIALIZE_OK)
        return result;
    if (!(config->tpc_clear || config->tpc_clear2)) {
        *stages |= 1U;
        result = cmp_apply_fuses(config, &io->mmio);
        if (result != CMP_FUSES_OK)
            return result;
    }
    *stages |= 2U;
    result = cmp_apply_tpc_actions(config, io);
    if (result != CMP_INITIALIZE_OK)
        return result;
    *stages |= 4U;
    return cmp_initialize_topology(config, io);
}

static int memory_stage_failures(void)
{
    static const uint32_t memory_addresses[] = {
        0x82381c, 0x823820, 0x9a0204, 0x900204, 0x100ce0
    };
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned reads, writes, mode, i, stages;
    setup(&mock, &config, &io, 1);
    CHECK(cmp_initialize_memory(&config, &io) == CMP_INITIALIZE_OK);
    reads = mock.reads;
    writes = mock.writes;
    for (mode = 0; mode < 6; ++mode) {
        unsigned count = mode == 0 ? reads : mode == 1 ? writes :
                         mode < 4 ? sizeof(memory_addresses) / sizeof(memory_addresses[0]) : 1;
        for (i = 0; i < count; ++i) {
            int result;
            setup(&mock, &config, &io, 1);
            config.present = (1U << CMP_FIELD_GPC) | (1U << CMP_FIELD_TPC1);
            config.values[CMP_FIELD_GPC] = 0;
            config.values[CMP_FIELD_TPC1] = 0x10;
            config.tpc128 = 1;
            reg_at(&mock, 0x820040)->value = 1;
            reg_at(&mock, 0x118234)->value = 0xff;
            if (mode == 0)
                mock.fail_read = i + 1;
            else if (mode == 1)
                mock.fail_write = i + 1;
            else if (mode == 2) {
                mock.bad_address = memory_addresses[i];
                mock.bad_value = 0xbad00100;
            } else if (mode == 3)
                mock.drop_address = memory_addresses[i];
            else if (mode == 4)
                reg_at(&mock, 0x820368)->value = 0xffffff;
            else
                mock.tpc_only = 1;
            stages = 0;
            result = initialize_stages(&config, &io, &stages);
            if (mode == 5) {
                CHECK(result == CMP_INITIALIZE_OK && stages == 7);
                CHECK(mock.write_addresses[writes - 1] == 0x100ce0);
                CHECK(mock.write_addresses[writes] == 0x82022c);
                CHECK(reg_at(&mock, 0x820350)->value == 0);
                CHECK(reg_at(&mock, 0x820764)->value == 0x10);
                CHECK(reg_at(&mock, 0x120078)->value == 8);
                CHECK(reg_at(&mock, 0x820a50)->writes == 1);
                CHECK(reg_at(&mock, 0x820a54)->writes == 1);
            } else {
                CHECK(result == (mode < 3 ? CMP_INITIALIZE_IO_ERROR :
                                 CMP_INITIALIZE_VERIFY_FAILED));
                CHECK(stages == 0);
                CHECK(reg_at(&mock, 0x820040)->writes == 0);
                CHECK(reg_at(&mock, 0x82022c)->writes == 0);
                CHECK(reg_at(&mock, 0x820350)->writes == 0);
                CHECK(reg_at(&mock, 0x820690)->writes == 0);
                CHECK(reg_at(&mock, 0x12004c)->writes == 0);
                CHECK(reg_at(&mock, 0x1e0a00)->writes == 0);
                CHECK(reg_at(&mock, 0x820a50)->writes == 0);
                CHECK(reg_at(&mock, 0x820a54)->writes == 0);
            }
            CHECK(mock.forbidden == 0);
        }
    }
    return 0;
}

static int memory_profiles(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned profile, station;
    for (profile = 0; profile < 2; ++profile) {
        uint32_t cfg1 = 0x02669000;
        setup(&mock, &config, &io, 0);
        config.device = profile ? 0x20c2 : 0x2082;
        CHECK(cmp_initialize_memory(&config, &io) == CMP_INITIALIZE_OK);
        CHECK(reg_at(&mock, 0x9a0204)->value == cfg1);
        CHECK(reg_at(&mock, 0x100ce0)->value == 0x28aU);
        CHECK(reg_at(&mock, 0x82381c)->value == 0x88888888);
        CHECK(reg_at(&mock, 0x823820)->value == 8);
        CHECK(reg_at(&mock, 0x820368)->value == 0x30c);
        for (station = 0; station < 24; ++station) {
            struct reg *reg = reg_at(&mock, 0x900204U + station * 0x4000U);
            if (0x30cU & (1U << station))
                CHECK(reg->writes == 0);
            else
                CHECK(reg->writes == 1 && reg->value == cfg1);
        }
        CHECK(mock.forbidden == 0);
        CHECK(reg_at(&mock, 0x12004c)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0a00)->writes == 0);
    }
    setup(&mock, &config, &io, 0);
    config.initialize = 0;
    CHECK(cmp_initialize_memory(&config, 0) == 0 && mock.writes == 0);
    config.initialize = 1;
    config.device = 0x220d;
    CHECK(cmp_initialize_memory(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x100ce0)->value == 0x28aU);
    config.device = 0x2082;
    CHECK(cmp_initialize_memory(&config, 0) == CMP_INITIALIZE_IO_ERROR);
    return 0;
}

static int vram48_profile(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned g, station;
    setup(&mock, &config, &io, 0);
    config.vram48 = 1;
    CHECK(cmp_initialize_memory(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED && !mock.writes);
    reg_at(&mock, 0x820368)->value = 0;
    reg_at(&mock, 0x820364)->value = 0x600;
    CHECK(cmp_initialize_memory(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED && !mock.writes);
    reg_at(&mock, 0x820364)->value = 0;
    CHECK(cmp_initialize_memory(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x100ce0)->value == 0x30aU);
    for (station = 0; station < 24; ++station)
        CHECK(reg_at(&mock, 0x900204U + station * 0x4000U)->value == 0x02669000);

    setup(&mock, &config, &io, 1);
    config.vram48 = 1;
    for (g = 0; g < 8; ++g)
        if (!(reg_at(&mock, 0x820350)->value & (1U << g)))
            reg_at(&mock, 0x820c38U + g * 4U)->value = reg_at(&mock, 0x820760U + g * 4U)->value;
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_OK);
    /* No second ring reset: the replayed start-up already enumerated it. */
    CHECK(reg_at(&mock, 0x120060)->writes == 0 && reg_at(&mock, 0x12004c)->writes == 0);
    CHECK(reg_at(&mock, 0x820690)->writes == 0 && mock.forbidden == 0);
    config.values[CMP_FIELD_GPC] ^= 1U;
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    return 0;
}

static int topology_success(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned g, i;
    setup(&mock, &config, &io, 1);
    CHECK(initialize_phases(&config, &io) == 0);
    CHECK(reg_at(&mock, 0x820c1c)->value == config.values[CMP_FIELD_GPC]);
    CHECK(reg_at(&mock, 0x820764)->value == 0x20);
    CHECK(reg_at(&mock, 0x820c3c)->value == 0x20);
    CHECK(reg_at(&mock, 0x820a44)->writes == 1);
    CHECK(reg_at(&mock, 0x820a40)->writes == 0);
    CHECK(reg_at(&mock, 0x820690)->value == (7U << 21));
    CHECK(reg_at(&mock, 0x82381c)->writes == 2);
    CHECK(reg_at(&mock, 0x823820)->writes == 2);
    CHECK(reg_at(&mock, 0x12004c)->writes == 1);
    CHECK(reg_at(&mock, 0x122204)->writes == 0);
    CHECK(reg_at(&mock, 0x122780)->writes == 0);
    CHECK(reg_at(&mock, 0x120060)->writes == 2);
    CHECK(mock.reset_stage == 4);
    CHECK(mock.reset_values[0] == 0x12345679);
    CHECK(mock.reset_values[1] == 0x12345678);
    CHECK(reg_at(&mock, 0x120060)->value == 0x12345678);
    CHECK(reg_at(&mock, 0x120048)->writes == 0);
    CHECK(mock.ring_traces == 15 && mock.traced_count == 7);
    CHECK(mock.traced_irq0 == 0x100 && mock.traced_irq1 == 0x200);
    for (g = 0; g < 8; ++g) {
        CHECK(reg_at(&mock, 0x1e0200U + g * 0x400U)->writes == (g == 2 ? 2U : 0U));
        CHECK(reg_at(&mock, 0x1e0044U + g * 0x400U)->writes == (g == 2 ? 1U : 0U));
        CHECK(reg_at(&mock, 0x1e0058U + g * 0x400U)->writes == (g == 2 ? 1U : 0U));
        CHECK(reg_at(&mock, 0x1e0240U + g * 0x400U)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0244U + g * 0x400U)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0250U + g * 0x400U)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0264U + g * 0x400U)->writes == 0);
        for (i = 0; i < sizeof(clone_offsets) / sizeof(clone_offsets[0]); ++i) {
            struct reg *reg = reg_at(&mock, 0x1e0000U + g * 0x400U + clone_offsets[i]);
            CHECK(reg->writes == (g == 2 ? 1U : 0U));
            CHECK(reg->value == 0x1234U + i);
        }
    }
    CHECK(reg_at(&mock, 0x1e0a00)->value == 0x10010001);
    CHECK(reg_at(&mock, 0x1e0854)->value == 1);
    CHECK(mock.forbidden == 0);
    setup(&mock, &config, &io, 1);
    reg_at(&mock, 0x820350)->value = 0;
    config.values[CMP_FIELD_GPC] = 0;
    CHECK(initialize_phases(&config, &io) == 0);
    CHECK(reg_at(&mock, 0x120078)->value == 8);
    CHECK(reg_at(&mock, 0x820764)->value == 0x20);
    setup(&mock, &config, &io, 1);
    reg_at(&mock, 0x820350)->value = 0;
    reg_at(&mock, 0x820764)->value = 0;
    config.values[CMP_FIELD_GPC] = 0;
    config.values[CMP_FIELD_TPC1] = 0;
    CHECK(initialize_phases(&config, &io) == 0);
    CHECK(reg_at(&mock, 0x120078)->value == 8);
    CHECK(reg_at(&mock, 0x820c3c)->value == 0);
    setup(&mock, &config, &io, 1);
    config.present = 1U << CMP_FIELD_TPC1;
    CHECK(initialize_phases(&config, &io) == 0);
    return 0;
}

static void setup_mig_topology(struct mock *mock, cmp_config *config, cmp_gpu_io *io)
{
    static const uint32_t ctrl[8] = {0, 0, 3, 3, 3, 0, 7, 7};
    static const uint32_t opt[8] = {4, 0, 0, 0, 0, 2, 0, 0};
    unsigned g;
    setup(mock, config, io, 1);
    config->mig_prepare = 1;
    config->values[CMP_FIELD_GPC] = 0;
    reg_at(mock, 0x820350)->value = 0;
    for (g = 0; g < 8; ++g) {
        config->values[CMP_FIELD_TPC0 + g] = opt[g];
        reg_at(mock, 0x820760U + g * 4U)->value = opt[g];
        reg_at(mock, 0x820838U + g * 4U)->value = ctrl[g];
        reg_at(mock, 0x820c38U + g * 4U)->value = opt[g] | ctrl[g];
        reg_at(mock, tpc_cp[g])->value = opt[g];
    }
    reg_at(mock, 0x820a48)->value = 0xff;
    reg_at(mock, 0x820794)->value = 1;
    reg_at(mock, 0x820798)->value = 1;
}

static int mig_topology_success(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned g;
    setup_mig_topology(&mock, &config, &io);
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(mock.traced_count == 8 && mock.forbidden == 0);
    for (g = 0; g < 8; ++g) {
        CHECK(reg_at(&mock, 0x820c38U + g * 4U)->value ==
              (config.values[CMP_FIELD_TPC0 + g] | reg_at(&mock, 0x820838U + g * 4U)->value));
        CHECK(reg_at(&mock, 0x820838U + g * 4U)->writes == 0);
        CHECK(reg_at(&mock, tpc_cp[g])->writes == 0);
        CHECK(reg_at(&mock, 0x820760U + g * 4U)->writes == 0);
        CHECK(reg_at(&mock, 0x820a40U + g * 4U)->writes == 0);
        CHECK(reg_at(&mock, 0x822800U + g * 4U)->writes == 0);
    }
    CHECK(reg_at(&mock, 0x820a48)->value == 0xff);
    CHECK(reg_at(&mock, 0x820794)->value == 1 && !reg_at(&mock, 0x820794)->writes);
    CHECK(reg_at(&mock, 0x820798)->value == 1 && !reg_at(&mock, 0x820798)->writes);
    CHECK(reg_at(&mock, 0x82050c)->writes == 0);
    setup_mig_topology(&mock, &config, &io);
    config.mig_prepare = 0;
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_TIMEOUT);
    CHECK(reg_at(&mock, 0x820a48)->writes == 1);
    CHECK(reg_at(&mock, 0x820838)->reads == 0);
    CHECK(reg_at(&mock, 0x820c40)->value == 3);
    setup_mig_topology(&mock, &config, &io);
    config.device = 0x20c2;
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x820a48)->writes == 0);
    setup_mig_topology(&mock, &config, &io);
    config.values[CMP_FIELD_GPC] = 0x80;
    reg_at(&mock, 0x820350)->value = 0x80;
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x820854)->reads == 0 && mock.forbidden == 0);
    return 0;
}

static int mig_topology_failures(void)
{
    static const uint32_t independent[] = {0x8205f4, 0x82050c, 0x820790, 0x822808};
    static const uint32_t invalid_ctrl[] = {0x100, 0xff, UINT32_MAX, 0xbadf0000};
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned i, baseline_reads, baseline_writes;
    for (i = 0; i < sizeof(independent) / sizeof(independent[0]); ++i) {
        setup_mig_topology(&mock, &config, &io);
        reg_at(&mock, independent[i])->value = 4;
        reg_at(&mock, 0x820c40)->value = 7;
        CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
        CHECK(!reg_at(&mock, independent[i])->writes);
        CHECK(!reg_at(&mock, 0x820a48)->writes);
        CHECK(!reg_at(&mock, 0x1e0a00)->writes);
    }
    for (i = 0; i < sizeof(invalid_ctrl) / sizeof(invalid_ctrl[0]); ++i) {
        setup_mig_topology(&mock, &config, &io);
        reg_at(&mock, 0x820840)->value = invalid_ctrl[i];
        CHECK(cmp_initialize_topology(&config, &io) ==
              (i < 2 ? CMP_INITIALIZE_VERIFY_FAILED : CMP_INITIALIZE_IO_ERROR));
        CHECK(!mock.writes);
    }
    for (i = 1; i <= 6; ++i) {
        setup_mig_topology(&mock, &config, &io);
        mock.mutate_address = 0x820840;
        mock.mutate_value = 7;
        mock.mutate_on_read = i;
        CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
        CHECK(!reg_at(&mock, 0x820840)->writes && !reg_at(&mock, 0x820a48)->writes);
    }
    setup_mig_topology(&mock, &config, &io);
    mock.mutate_address = 0x820768;
    mock.mutate_value = 1;
    mock.mutate_on_read = 2;
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    setup_mig_topology(&mock, &config, &io);
    mock.mutate_address = 0x820c40;
    mock.mutate_value = 7;
    mock.mutate_on_read = 2;
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    setup_mig_topology(&mock, &config, &io);
    reg_at(&mock, 0x820c40)->value = 0x103;
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    setup_mig_topology(&mock, &config, &io);
    reg_at(&mock, 0x820c40)->value = 1;
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    setup_mig_topology(&mock, &config, &io);
    CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_OK);
    baseline_reads = mock.reads;
    baseline_writes = mock.writes;
    for (i = 1; i <= baseline_reads; ++i) {
        setup_mig_topology(&mock, &config, &io);
        mock.fail_read = i;
        CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(!reg_at(&mock, 0x820a48)->writes && mock.forbidden == 0);
    }
    for (i = 1; i <= baseline_writes; ++i) {
        setup_mig_topology(&mock, &config, &io);
        mock.fail_write = i;
        CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(mock.writes == i && mock.forbidden == 0);
        CHECK(!reg_at(&mock, 0x820a48)->writes);
    }
    return 0;
}

static int nafll_donor_values(void)
{
    static const uint32_t donor_values[] = {0x2000U, 0x3001U, 0x123dU, 0U, 0x2000U};
    static const uint32_t donor_258[] = {0x81234567U, 0x76543210U, 0U, 0xfffffffeU, 0x2bcU};
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned i, j;
    for (i = 0; i < sizeof(donor_values) / sizeof(donor_values[0]); ++i) {
        setup(&mock, &config, &io, 1);
        reg_at(&mock, 0x1e0254)->value = donor_values[i];
        reg_at(&mock, 0x1e0258)->value = donor_258[i];
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_OK);
        CHECK(reg_at(&mock, 0x1e0a54)->value == donor_values[i]);
        CHECK(reg_at(&mock, 0x1e0a58)->value == donor_258[i]);
        CHECK(reg_at(&mock, 0x1e0a58)->writes == 1);
        CHECK(reg_at(&mock, 0x1e0258)->value == donor_258[i]);
        CHECK(reg_at(&mock, 0x1e0258)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0a54)->writes == 1);
        CHECK(reg_at(&mock, 0x1e0254)->value == donor_values[i]);
        CHECK(reg_at(&mock, 0x1e0254)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0200)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0a00)->value & 0x10000U);
        CHECK(reg_at(&mock, 0x1e0854)->value == 1);
        for (j = 0; j < sizeof(clone_offsets) / sizeof(clone_offsets[0]); ++j)
            if (clone_offsets[j] != 0x254 && clone_offsets[j] != 0x258)
                CHECK(reg_at(&mock, 0x1e0800U + clone_offsets[j])->value == 0x1234U + j);
        CHECK(mock.forbidden == 0);
    }
    setup(&mock, &config, &io, 1);
    reg_at(&mock, 0x1e0254)->value = 0x2000;
    mock.lock_timeout = 1;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_TIMEOUT);
    CHECK(reg_at(&mock, 0x1e0a54)->value == 0x2000);
    CHECK(reg_at(&mock, 0x1e0254)->value == 0x2000);
    CHECK(reg_at(&mock, 0x1e0254)->writes == 0);
    CHECK(!(reg_at(&mock, 0x1e0a00)->value & 0x10000U));
    CHECK(reg_at(&mock, 0x1e0854)->value == 0);
    CHECK(reg_at(&mock, 0x1e0858)->writes == 0);
    CHECK(reg_at(&mock, 0x1e0844)->writes == 0);
    setup(&mock, &config, &io, 1);
    reg_at(&mock, 0x1e0254)->value = 0x2000;
    mock.lose_lock_after_selection = 1;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_TIMEOUT);
    CHECK(reg_at(&mock, 0x1e0a54)->value == 0x2000);
    CHECK(reg_at(&mock, 0x1e0858)->writes == 1);
    CHECK(reg_at(&mock, 0x1e0844)->writes == 1);
    CHECK(reg_at(&mock, 0x1e0854)->value == 1);
    CHECK(!(reg_at(&mock, 0x1e0a00)->value & 0x10000U));
    return 0;
}

static int nafll_software_input_boundaries(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned i, g;
    for (i = 0; i < 3; ++i) {
        setup(&mock, &config, &io, 1);
        if (i == 0)
            reg_at(&mock, 0x1e0200)->value = 1;
        else if (i == 1)
            reg_at(&mock, 0x1e0054)->value = 0;
        else
            reg_at(&mock, 0x1e0200)->value = 0x10010003;
        reg_at(&mock, 0x1e0258)->value = 0x11223344;
        reg_at(&mock, 0x1e0658)->value = 0x87654321;
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_OK);
        CHECK(reg_at(&mock, 0x1e0258)->value == 0x87654321);
        CHECK(reg_at(&mock, 0x1e0a58)->value == 0x87654321);
        CHECK(reg_at(&mock, 0x1e0258)->writes == 1);
        CHECK(reg_at(&mock, 0x1e0a58)->writes == 1);
        CHECK(reg_at(&mock, 0x1e0658)->value == 0x87654321);
        CHECK(reg_at(&mock, 0x1e0658)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0600)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0444)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0458)->writes == 0);
        CHECK(mock.forbidden == 0);
    }
    setup(&mock, &config, &io, 1);
    for (g = 0; g < 8; ++g)
        reg_at(&mock, 0x1e0054U + g * 0x400U)->value = 0;
    mock.bad_address = 0x1e0258;
    mock.bad_value = UINT32_MAX;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    for (g = 0; g < 8; ++g) {
        CHECK(reg_at(&mock, 0x1e0200U + g * 0x400U)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0258U + g * 0x400U)->writes == 0);
    }
    CHECK(mock.forbidden == 0);
    setup(&mock, &config, &io, 1);
    reg_at(&mock, 0x1e0a00)->value = 0x100d0001;
    reg_at(&mock, 0x1e0854)->value = 1;
    mock.bad_address = 0x1e0258;
    mock.bad_value = UINT32_MAX;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_OK);
    for (g = 0; g < 8; ++g) {
        CHECK(reg_at(&mock, 0x1e0200U + g * 0x400U)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0258U + g * 0x400U)->writes == 0);
    }
    CHECK(mock.forbidden == 0);
    for (i = 0; i < 32; ++i) {
        setup(&mock, &config, &io, 1);
        mock.bad_address = 0x1e0a58;
        mock.bad_value = reg_at(&mock, 0x1e0258)->value ^ (1U << i);
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
        CHECK(reg_at(&mock, 0x1e0a58)->writes == 1);
        CHECK(reg_at(&mock, 0x1e0a00)->writes == 1);
        CHECK(reg_at(&mock, 0x1e0858)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0844)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0258)->writes == 0);
        CHECK(reg_at(&mock, 0x82381c)->writes == 1);
        CHECK(mock.forbidden == 0);
    }
    setup(&mock, &config, &io, 1);
    mock.drop_address = 0x1e0a58;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(reg_at(&mock, 0x1e0a58)->writes == 1);
    CHECK(reg_at(&mock, 0x1e0a58)->value == 0);
    CHECK(reg_at(&mock, 0x1e0a00)->writes == 1);
    CHECK(reg_at(&mock, 0x1e0858)->writes == 0);
    CHECK(reg_at(&mock, 0x1e0844)->writes == 0);
    CHECK(reg_at(&mock, 0x1e0258)->writes == 0);
    CHECK(reg_at(&mock, 0x82381c)->writes == 1);
    CHECK(mock.forbidden == 0);
    return 0;
}

static int failures(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned i, baseline_reads, baseline_writes;
    const uint32_t bad_addresses[] = {
        0x820368, 0x900204, 0x820350, 0x820760, 0x820c3c,
        0x820a44, 0x12004c, 0x120050, 0x1e0200, 0x1e0a00, 0x1e0204,
        0x1e0054, 0x1e0854, 0x1e0254, 0x120078, 0x120058, 0x12005c, 0x120060,
        0x1e0258
    };
    const uint32_t dropped_addresses[] = {
        0x82381c, 0x823820, 0x9a0204, 0x900204, 0x100ce0,
        0x820690, 0x1e0a00, 0x120060,
        0x1e0a04, 0x1e0a08, 0x1e0a0c, 0x1e0a10, 0x1e0a14,
        0x1e0a18, 0x1e0a1c, 0x1e0a20, 0x1e0a24, 0x1e0a54,
        0x1e0858, 0x1e0844, 0x1e0a58
    };
    for (i = 0; i < 2; ++i) {
        setup(&mock, &config, &io, 1);
        mock.bad_address = 0x1e0a58;
        mock.bad_value = i ? UINT32_MAX : 0xbadf5040U;
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(reg_at(&mock, 0x1e0a58)->writes == 1);
        CHECK(reg_at(&mock, 0x1e0a00)->writes == 1);
        CHECK(reg_at(&mock, 0x1e0858)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0844)->writes == 0);
        CHECK(mock.forbidden == 0);
        setup(&mock, &config, &io, 1);
        mock.bad_address = 0x1e0258;
        mock.bad_value = i ? UINT32_MAX : 0xbadf5040U;
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(reg_at(&mock, 0x1e0258)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0a58)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0a00)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0858)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0844)->writes == 0);
        CHECK(reg_at(&mock, 0x82381c)->writes == 1);
        CHECK(mock.forbidden == 0);
    }
    for (i = 0; i < sizeof(bad_addresses) / sizeof(bad_addresses[0]); ++i) {
        unsigned pattern;
        for (pattern = 0; pattern < 2; ++pattern) {
            setup(&mock, &config, &io, 1);
            mock.bad_address = bad_addresses[i];
            mock.bad_value = pattern ? 0xffffffff : 0xbadf5040;
            CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_IO_ERROR);
            CHECK(reg_at(&mock, mock.bad_address)->writes == 0 ||
                  mock.bad_address == 0x12004c);
            CHECK(mock.forbidden == 0);
        }
    }
    for (i = 0; i < sizeof(dropped_addresses) / sizeof(dropped_addresses[0]); ++i) {
        setup(&mock, &config, &io, 1);
        mock.drop_address = dropped_addresses[i];
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    }
    setup(&mock, &config, &io, 1);
    mock.drop_reset_clear = 1;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(reg_at(&mock, 0x120060)->value == 0x12345679);
    CHECK(reg_at(&mock, 0x12004c)->writes == 0);
    CHECK(mock.forbidden == 0);
    for (i = 0; i < 5; ++i) {
        setup(&mock, &config, &io, 1);
        mock.idle_timeout = i == 0;
        mock.command_timeout = i == 1;
        mock.lock_timeout = i == 2;
        mock.strobe_timeout = i == 3;
        mock.selection_timeout = i == 4;
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_TIMEOUT);
        CHECK(mock.stalls > 0 && mock.stalls <= 10002);
        CHECK(mock.ring_traces == 15);
        CHECK(reg_at(&mock, 0x12004c)->writes == (i == 0 ? 0U : 1U));
        CHECK(mock.forbidden == 0);
        if (i == 2 || i == 4) {
            CHECK(reg_at(&mock, 0x1e0858)->writes == (i == 2 ? 0U : 1U));
            CHECK(reg_at(&mock, 0x1e0844)->writes == (i == 2 ? 0U : 1U));
            CHECK(reg_at(&mock, 0x1e0a00)->value ==
                  (i == 2 ? 0x10000001U : 0x10010001U));
            CHECK(reg_at(&mock, 0x1e0854)->value == 0);
        }
    }
    setup(&mock, &config, &io, 1);
    mock.connectivity_failed = 1;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(mock.ring_traces == 15 && mock.traced_count == 7);
    CHECK(reg_at(&mock, 0x1e0a00)->writes == 0);
    setup(&mock, &config, &io, 1);
    mock.drop_address = 0x12004c;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(mock.ring_traces == 15);
    setup(&mock, &config, &io, 1);
    mock.wrong_count = 1;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(reg_at(&mock, 0x1e0a00)->writes == 0);
    CHECK(mock.ring_traces == 15 && mock.traced_count == 8);
    setup(&mock, &config, &io, 1);
    reg_at(&mock, 0x1e0200)->value = 1;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x1e0200)->writes == 2);
    setup(&mock, &config, &io, 1);
    reg_at(&mock, 0x1e0054)->value = 0;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x1e0200)->writes == 2);
    CHECK(reg_at(&mock, 0x1e0400 + 0x200)->writes == 0);
    setup(&mock, &config, &io, 1);
    for (i = 0; i < 8; ++i)
        reg_at(&mock, 0x1e0200U + i * 0x400U)->value = 0;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(reg_at(&mock, 0x1e0200)->writes == 0);
    setup(&mock, &config, &io, 1);
    config.values[CMP_FIELD_TPC1] = 0;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(reg_at(&mock, 0x12004c)->writes == 0);
    setup(&mock, &config, &io, 1);
    reg_at(&mock, 0x820760)->value = 0xff;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(reg_at(&mock, 0x820a40)->writes == 0);
    setup(&mock, &config, &io, 0);
    reg_at(&mock, 0x820368)->value = 0xffffff;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(mock.writes == 0);
    setup(&mock, &config, &io, 1);
    CHECK(initialize_phases(&config, &io) == 0);
    baseline_reads = mock.reads;
    baseline_writes = mock.writes;
    for (i = 1; i <= baseline_reads; ++i) {
        setup(&mock, &config, &io, 1);
        mock.fail_read = i;
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(reg_at(&mock, 0x1e0258)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0200)->writes == 0);
        CHECK(mock.forbidden == 0);
    }
    for (i = 1; i <= baseline_writes; ++i) {
        setup(&mock, &config, &io, 1);
        mock.fail_write = i;
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(mock.writes == i);
        CHECK(reg_at(&mock, 0x1e0258)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0200)->writes == 0);
        CHECK(mock.forbidden == 0);
    }
    return 0;
}

static void setup_nafll(struct mock *mock, cmp_config *config, cmp_gpu_io *io)
{
    setup(mock, config, io, 0);
    config->initialize = 0;
    config->nafll_repair = 1;
    mock->nafll_only = 1;
}

static int independent_nafll_success(void)
{
    static const uint32_t disabled_masks[] = {0, 0x80, 0xf0, 0xf9};
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned profile, mask, g, i;
    for (profile = 0; profile < 2; ++profile) {
        for (mask = 0; mask < sizeof(disabled_masks) / sizeof(disabled_masks[0]); ++mask) {
            setup_nafll(&mock, &config, &io);
            config.device = profile ? 0x20c2 : 0x2082;
            reg_at(&mock, 0x820350)->value = disabled_masks[mask];
            CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_OK);
            CHECK(mock.writes == 4 + sizeof(clone_offsets) / sizeof(clone_offsets[0]));
            for (g = 0; g < 8; ++g) {
                CHECK(reg_at(&mock, 0x1e0200U + g * 0x400U)->writes == (g == 2 ? 2U : 0U));
                CHECK(reg_at(&mock, 0x1e0044U + g * 0x400U)->writes == (g == 2 ? 1U : 0U));
                CHECK(reg_at(&mock, 0x1e0058U + g * 0x400U)->writes == (g == 2 ? 1U : 0U));
                for (i = 0; i < sizeof(clone_offsets) / sizeof(clone_offsets[0]); ++i)
                    CHECK(reg_at(&mock, 0x1e0000U + g * 0x400U + clone_offsets[i])->writes ==
                          (g == 2 ? 1U : 0U));
            }
            CHECK(reg_at(&mock, 0x1e0a00)->value == 0x10010001);
            CHECK(reg_at(&mock, 0x1e0854)->value == 1);
            CHECK(mock.forbidden == 0 && mock.stalls == 0 && mock.ring_traces == 0);
            CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_OK);
            CHECK(mock.writes == 4 + sizeof(clone_offsets) / sizeof(clone_offsets[0]));
        }
    }
    setup_nafll(&mock, &config, &io);
    reg_at(&mock, 0x1e0a00)->value = 0x100d0001;
    reg_at(&mock, 0x1e0854)->value = 1;
    mock.bad_address = 0x1e0258;
    mock.bad_value = UINT32_MAX;
    CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(mock.writes == 0 && mock.forbidden == 0 && mock.stalls == 0);
    setup_nafll(&mock, &config, &io);
    config.nafll_repair = 0;
    config.present = (1U << CMP_FIELD_GPC) | (1U << CMP_FIELD_DEV_ID);
    config.values[CMP_FIELD_GPC] = 0xff;
    config.values[CMP_FIELD_DEV_ID] = 0x220d;
    reg_at(&mock, 0x820368)->value = UINT32_MAX;
    CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x1e0a00)->writes == 2 && mock.forbidden == 0);
    return 0;
}

static int independent_nafll_validation(void)
{
    static const uint32_t invalid_masks[] = {0xbadf5040U, UINT32_MAX, 0x100, 0x180, 0xff};
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned i, g;
    setup_nafll(&mock, &config, &io);
    CHECK(cmp_repair_nafll(0, &io) == CMP_INITIALIZE_UNSUPPORTED);
    config.device = 0x220d;
    config.values[CMP_FIELD_DEV_ID] = 0x2082;
    config.present = 1U << CMP_FIELD_DEV_ID;
    CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_OK);
    for (i = 0; i < 4; ++i) {
        setup_nafll(&mock, &config, &io);
        if (i == 0)
            io.mmio.read = 0;
        else if (i == 1)
            io.mmio.write = 0;
        else if (i == 2)
            io.stall_us = 0;
        CHECK(cmp_repair_nafll(&config, i == 3 ? 0 : &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(mock.reads == 0 && mock.writes == 0);
    }
    for (i = 0; i < sizeof(invalid_masks) / sizeof(invalid_masks[0]); ++i) {
        setup_nafll(&mock, &config, &io);
        reg_at(&mock, 0x820350)->value = invalid_masks[i];
        CHECK(cmp_repair_nafll(&config, &io) ==
              (i < 2 ? CMP_INITIALIZE_IO_ERROR : CMP_INITIALIZE_VERIFY_FAILED));
        CHECK(mock.reads == 1 && mock.writes == 0 && mock.forbidden == 0);
    }
    for (i = 0; i < 2; ++i) {
        setup_nafll(&mock, &config, &io);
        for (g = 0; g < 7; ++g)
            reg_at(&mock, (i ? 0x1e0054U : 0x1e0200U) + g * 0x400U)->value = 0;
        CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
        CHECK(mock.writes == 0 && mock.forbidden == 0);
    }
    return 0;
}

static int independent_nafll_failures(void)
{
    static const uint32_t bad_addresses[] = {
        0x820350, 0x1e0200, 0x1e0054, 0x1e0a00, 0x1e0854, 0x1e0258, 0x1e0a58
    };
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned i, pattern, baseline_reads, baseline_writes;
    for (i = 0; i < 3; ++i) {
        setup_nafll(&mock, &config, &io);
        mock.lock_timeout = i == 0;
        mock.selection_timeout = i == 1;
        mock.lose_lock_after_selection = i == 2;
        CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_TIMEOUT);
        CHECK(mock.stalls > 0 && mock.stalls <= 1000 && mock.forbidden == 0);
        CHECK(reg_at(&mock, 0x1e0200)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0858)->writes == (i == 0 ? 0U : 1U));
        CHECK(reg_at(&mock, 0x1e0844)->writes == (i == 0 ? 0U : 1U));
    }
    for (i = 0; i < sizeof(bad_addresses) / sizeof(bad_addresses[0]); ++i) {
        for (pattern = 0; pattern < 2; ++pattern) {
            setup_nafll(&mock, &config, &io);
            mock.bad_address = bad_addresses[i];
            mock.bad_value = pattern ? UINT32_MAX : 0xbadf5040U;
            CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_IO_ERROR);
            CHECK(mock.forbidden == 0);
            CHECK(reg_at(&mock, 0x1e0200)->writes == 0);
        }
    }
    for (i = 0; i < sizeof(clone_offsets) / sizeof(clone_offsets[0]); ++i) {
        setup_nafll(&mock, &config, &io);
        mock.drop_address = 0x1e0800U + clone_offsets[i];
        CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
        CHECK(reg_at(&mock, 0x1e0a00)->writes == 1);
        CHECK(reg_at(&mock, 0x1e0858)->writes == 0);
        CHECK(mock.forbidden == 0);
    }
    setup_nafll(&mock, &config, &io);
    CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_OK);
    baseline_reads = mock.reads;
    baseline_writes = mock.writes;
    for (i = 1; i <= baseline_reads; ++i) {
        setup_nafll(&mock, &config, &io);
        mock.fail_read = i;
        CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(mock.reads == i && mock.forbidden == 0);
        CHECK(reg_at(&mock, 0x1e0200)->writes == 0);
    }
    for (i = 1; i <= baseline_writes; ++i) {
        setup_nafll(&mock, &config, &io);
        mock.fail_write = i;
        CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(mock.writes == i && mock.forbidden == 0);
        CHECK(reg_at(&mock, 0x1e0200)->writes == 0);
    }
    return 0;
}

static int initialize_with_nafll(void)
{
    static const uint32_t topology_masks[] = {
        0x1ffU, 1U << CMP_FIELD_GPC, 1U << CMP_FIELD_TPC0, 1U << CMP_FIELD_TPC7
    };
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned profile, i, baseline_reads, baseline_writes;
    for (profile = 0; profile < 2; ++profile) {
        for (i = 0; i < sizeof(topology_masks) / sizeof(topology_masks[0]); ++i) {
            setup(&mock, &config, &io, 1);
            config.device = profile ? 0x20c2 : 0x2082;
            config.present = topology_masks[i];
            CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_OK);
            baseline_reads = mock.reads;
            baseline_writes = mock.writes;
            setup(&mock, &config, &io, 1);
            config.device = profile ? 0x20c2 : 0x2082;
            config.present = topology_masks[i];
            config.nafll_repair = 1;
            CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_OK);
            CHECK(mock.reads == baseline_reads && mock.writes == baseline_writes);
            CHECK(reg_at(&mock, 0x1e0a00)->writes == 2 && mock.forbidden == 0);
        }
        setup(&mock, &config, &io, 0);
        config.device = profile ? 0x20c2 : 0x2082;
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_OK);
        CHECK(reg_at(&mock, 0x1e0a00)->writes == 0);
        CHECK(cmp_repair_nafll(&config, &io) == CMP_INITIALIZE_OK);
        baseline_reads = mock.reads;
        baseline_writes = mock.writes;
        setup(&mock, &config, &io, 0);
        config.device = profile ? 0x20c2 : 0x2082;
        config.present = 1U << CMP_FIELD_IDDQ;
        config.nafll_repair = 1;
        CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_OK);
        CHECK(mock.reads == baseline_reads && mock.writes == baseline_writes);
        CHECK(reg_at(&mock, 0x1e0a00)->writes == 2);
        CHECK(reg_at(&mock, 0x82381c)->writes == 1);
        CHECK(reg_at(&mock, 0x12004c)->writes == 0 && mock.forbidden == 0);
    }
    setup(&mock, &config, &io, 0);
    config.nafll_repair = 1;
    mock.lose_lock_after_selection = 1;
    CHECK(initialize_phases(&config, &io) == CMP_INITIALIZE_TIMEOUT);
    CHECK(mock.forbidden == 0);
    return 0;
}

static void setup_tpc(struct mock *mock, cmp_config *config, cmp_gpu_io *io)
{
    unsigned g;
    setup(mock, config, io, 0);
    config->initialize = 0;
    mock->tpc_only = 1;
    reg_at(mock, 0x820350)->value = 0;
    reg_at(mock, 0x820040)->value = 1;
    reg_at(mock, 0x118234)->value = 0xff;
    for (g = 0; g < 8; ++g) {
        reg_at(mock, 0x820760U + g * 4U)->value = 0x55;
        reg_at(mock, 0x820c38U + g * 4U)->value = 0x55;
        reg_at(mock, tpc_cp[g])->value = 0x123400aa;
    }
}

static int relative_memory_order(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned profile, force, g, memory_writes, action_writes, stages;
    for (profile = 0; profile < 2; ++profile) {
        for (force = 0; force < 2; ++force) {
            setup_tpc(&mock, &config, &io);
            config.device = profile ? 0x20c2 : 0x2082;
            config.initialize = 1;
            config.tpc_clear = 1;
            config.reconfig_force = force;
            config.present = 1U << CMP_FIELD_IDDQ;
            config.values[CMP_FIELD_IDDQ] = 1;
            reg_at(&mock, 0x820040)->value = 0;
            mock.selector_alias = 1;
            CHECK(cmp_initialize_memory(&config, &io) == CMP_INITIALIZE_OK);
            CHECK(reg_at(&mock, 0x820040)->value == 0);
            CHECK(mock.opt_before_selector == 0);
            for (g = 0; g < 8; ++g) {
                CHECK(reg_at(&mock, 0x820760U + g * 4U)->value == 0x55);
                CHECK(reg_at(&mock, tpc_cp[g])->value == 0x123400aa);
                CHECK(reg_at(&mock, 0x820a40U + g * 4U)->writes == 0);
            }
            memory_writes = mock.writes;
            CHECK(mock.write_addresses[memory_writes - 1] == 0x100ce0);
            CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
            CHECK(mock.opt_before_selector == 0xff);
            CHECK(mock.write_addresses[memory_writes] == 0x820a40);
            CHECK(mock.write_addresses[memory_writes + 8] == 0x820040);
            CHECK(reg_at(&mock, 0x8202d4)->value == 1);
            for (g = 0; g < 8; ++g) {
                uint32_t expected = g == 0 ? 0x54U : 0x55U;
                CHECK(reg_at(&mock, 0x820760U + g * 4U)->value == expected);
                CHECK(reg_at(&mock, tpc_cp[g])->value == (0x12340000U | expected));
                CHECK(reg_at(&mock, 0x820a40U + g * 4U)->writes == 1 + force);
            }
            action_writes = mock.writes;
            CHECK(cmp_initialize_topology(&config, &io) == CMP_INITIALIZE_OK);
            CHECK(mock.writes == action_writes);
            CHECK(reg_at(&mock, 0x9a0204)->writes == 1);
            CHECK(reg_at(&mock, 0x100ce0)->writes == 1);
            CHECK(mock.forbidden == 0);
        }
        setup_tpc(&mock, &config, &io);
        config.device = profile ? 0x20c2 : 0x2082;
        config.initialize = 1;
        config.tpc_clear = 1;
        config.nafll_repair = 1;
        reg_at(&mock, 0x820040)->value = 0;
        mock.bad_address = 0x100ce0;
        mock.bad_value = 0xbad00100;
        stages = 0;
        CHECK(initialize_stages(&config, &io, &stages) == CMP_INITIALIZE_IO_ERROR);
        CHECK(stages == 0 && reg_at(&mock, 0x820040)->writes == 0);
        CHECK(reg_at(&mock, 0x1e0a00)->writes == 0);
        for (g = 0; g < 8; ++g) {
            CHECK(reg_at(&mock, tpc_cp[g])->writes == 0);
            CHECK(reg_at(&mock, 0x820760U + g * 4U)->writes == 0);
            CHECK(reg_at(&mock, 0x820a40U + g * 4U)->writes == 0);
        }
        CHECK(mock.forbidden == 0);
    }
    return 0;
}

static int relative_tpc_success(void)
{
    struct mock mock;
    cmp_config config, before;
    cmp_gpu_io io;
    unsigned g;
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 0x08040201;
    config.tpc_clear2 = 0x80402010;
    before = config;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(memcmp(&config, &before, sizeof(config)) == 0);
    CHECK(mock.writes == 24 && !mock.forbidden && !mock.rollback_traces);
    for (g = 0; g < 8; ++g) {
        uint32_t expected = 0x55U & ~(1U << g);
        CHECK(mock.write_addresses[g] == 0x820a40U + g * 4U);
        CHECK(mock.write_values[g] == 0xff);
        CHECK(mock.write_addresses[8 + 2 * g] == tpc_cp[g]);
        CHECK(mock.write_addresses[9 + 2 * g] == 0x820760U + g * 4U);
        CHECK(reg_at(&mock, tpc_cp[g])->value == (0x12340000U | expected));
        CHECK(reg_at(&mock, 0x820760U + g * 4U)->value == expected);
        CHECK(reg_at(&mock, 0x820a40U + g * 4U)->writes == 1);
        CHECK(reg_at(&mock, 0x820c38U + g * 4U)->value == 0x55);
    }
    CHECK(!reg_at(&mock, 0x820350)->writes && !reg_at(&mock, 0x820040)->writes);
    CHECK(!reg_at(&mock, 0x9a0204)->writes && !reg_at(&mock, 0x1e0a00)->writes);
    setup_tpc(&mock, &config, &io);
    config.device = 0x20c2;
    config.tpc_clear2 = 0x01000000;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, tpc_cp[7])->value == 0x12340054);
    CHECK(!reg_at(&mock, tpc_cp[0])->writes);
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    config.reconfig_force = 1;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(mock.writes == 18);
    for (g = 0; g < 8; ++g) {
        CHECK(mock.write_addresses[10 + g] == 0x820a40U + g * 4U);
        CHECK(reg_at(&mock, 0x820a40U + g * 4U)->writes == 2);
        CHECK(reg_at(&mock, 0x820c38U + g * 4U)->value == (g == 0 ? 0x54U : 0x55U));
    }
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    config.initialize = 1;
    config.present = 1U << CMP_FIELD_IDDQ;
    config.values[CMP_FIELD_IDDQ] = 1;
    reg_at(&mock, 0x820040)->value = 0;
    mock.selector_alias = 1;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x820040)->value == 1);
    CHECK(mock.opt_before_selector == 0xff);
    CHECK(mock.write_addresses[8] == 0x820040 && mock.write_values[8] == 1);
    CHECK(reg_at(&mock, 0x8202d4)->value == 1);
    CHECK(reg_at(&mock, 0x820760)->value == 0x54);
    CHECK(reg_at(&mock, tpc_cp[0])->value == 0x12340054);
    for (g = 1; g < 8; ++g) {
        CHECK(reg_at(&mock, tpc_cp[g])->value == 0x12340055);
        CHECK(reg_at(&mock, 0x820760U + g * 4U)->value == 0x55);
    }
    CHECK(!reg_at(&mock, 0x9a0204)->writes);
    return 0;
}

static int tpc_action_scope(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    static const uint32_t bad[] = { 0xff, 0xbad00000, 0xbadf2010, UINT32_MAX };
    unsigned i, g;
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        setup_tpc(&mock, &config, &io);
        config.tpc_clear = 1;
        config.reconfig_force = 1;
        reg_at(&mock, 0x82077c)->value = bad[i];
        CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
        CHECK(!reg_at(&mock, 0x820a5c)->writes && !reg_at(&mock, tpc_cp[7])->writes);
        CHECK(reg_at(&mock, 0x820a40)->writes == 2);
    }
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    reg_at(&mock, 0x820350)->value = 0x80;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(!mock.forbidden && !reg_at(&mock, 0x820a5c)->writes);
    for (i = 0; i < 4; ++i) {
        setup_tpc(&mock, &config, &io);
        config.tpc_clear = 1;
        config.reconfig_force = 1;
        mock.once_bad_address = i == 0 ? 0x820768 : i == 1 ? 0x820a48 : 0x820c40;
        mock.once_bad_value = i == 3 ? 0xff : 0xbad00000;
        mock.once_bad_after = 10;
        CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
        CHECK(reg_at(&mock, 0x820a48)->writes == 1);
        CHECK(reg_at(&mock, 0x820a4c)->writes == 2);
    }
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    config.reconfig_force = 1;
    mock.poison_post = 2;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x820a48)->writes == 1);
    setup_tpc(&mock, &config, &io);
    config.tpc128 = 1;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(mock.writes == 2 && mock.write_addresses[0] == 0x820a50 &&
          mock.write_addresses[1] == 0x820a54);
    for (g = 0; g < 8; ++g) {
        CHECK(!reg_at(&mock, tpc_cp[g])->writes);
        CHECK(!reg_at(&mock, 0x820760U + g * 4U)->writes);
    }
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        setup_tpc(&mock, &config, &io);
        config.tpc128 = 1;
        reg_at(&mock, 0x820770)->value = bad[i];
        CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
        CHECK(!reg_at(&mock, 0x820a50)->writes && reg_at(&mock, 0x820a54)->writes == 1);
    }
    setup_tpc(&mock, &config, &io);
    config.tpc128 = 1;
    reg_at(&mock, 0x820c48)->value = 0xbadf2010;
    reg_at(&mock, 0x820350)->value = 1U << 5;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(!mock.writes && !mock.forbidden);
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    config.tpc128 = 1;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(reg_at(&mock, 0x820a50)->writes == 2 && reg_at(&mock, 0x820a54)->writes == 2);
    CHECK(reg_at(&mock, 0x820a4c)->writes == 1);
    return 0;
}

static int tpc_action_validation(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    static const uint32_t invalid[] = { 0xff, 0x100, UINT32_MAX, 0xbad00000, 0xbadf2010 };
    unsigned i;
    setup_tpc(&mock, &config, &io);
    CHECK(cmp_apply_tpc_actions(NULL, &io) == CMP_INITIALIZE_UNSUPPORTED);
    CHECK(cmp_apply_tpc_actions(&config, NULL) == CMP_INITIALIZE_OK);
    config.reconfig_force = 1;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_UNSUPPORTED);
    config.tpc_clear = 1;
    config.reconfig_force = 2;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_UNSUPPORTED);
    config.reconfig_force = 0;
    config.tpc128 = 2;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_UNSUPPORTED);
    config.tpc128 = 0;
    for (i = 0; i < 9; ++i) {
        config.present = 1U << i;
        CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_UNSUPPORTED);
    }
    CHECK(!mock.reads && !mock.writes);
    config.present = 0;
    config.device = 0x1234;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    config.device = 0x2082;
    CHECK(cmp_apply_tpc_actions(&config, NULL) == CMP_INITIALIZE_IO_ERROR);
    io.mmio.write = NULL;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_IO_ERROR);
    for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        setup_tpc(&mock, &config, &io);
        config.tpc_clear = 1;
        reg_at(&mock, 0x820760)->value = invalid[i];
        CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
        CHECK(!mock.writes);
    }
    setup_tpc(&mock, &config, &io);
    config.tpc_clear2 = 0x01000000;
    reg_at(&mock, 0x820350)->value = 0x80;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(!mock.writes && !mock.forbidden);
    for (i = 0; i < 3; ++i) {
        setup_tpc(&mock, &config, &io);
        config.tpc_clear = 1;
        reg_at(&mock, i == 0 ? 0x820084 : i == 1 ? 0x118234 : 0x820350)->value =
            i == 0 ? 1 : i == 1 ? 0 : 0xff;
        CHECK(cmp_apply_tpc_actions(&config, &io) ==
              (i == 2 ? CMP_INITIALIZE_VERIFY_FAILED : CMP_INITIALIZE_UNSUPPORTED));
        CHECK(!mock.writes);
    }
    return 0;
}

static int tpc_action_failures(void)
{
    struct mock mock;
    cmp_config config;
    cmp_gpu_io io;
    unsigned i, reads, writes;
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    config.reconfig_force = 1;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    reads = mock.reads;
    writes = mock.writes;
    for (i = 1; i <= reads; ++i) {
        setup_tpc(&mock, &config, &io);
        config.tpc_clear = 1;
        config.reconfig_force = 1;
        mock.fail_read = i;
        CHECK(cmp_apply_tpc_actions(&config, &io) != CMP_INITIALIZE_OK);
        CHECK(!mock.forbidden);
    }
    for (i = 1; i <= writes; ++i) {
        setup_tpc(&mock, &config, &io);
        config.tpc_clear = 1;
        config.reconfig_force = 1;
        mock.fail_write = i;
        CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        if (i <= 8)
            CHECK(!reg_at(&mock, tpc_cp[0])->writes && !mock.rollback_traces);
        if (i == 9 || i == 10) {
            CHECK(reg_at(&mock, tpc_cp[0])->value == 0x123400aa);
            CHECK(reg_at(&mock, 0x820760)->value == 0x55);
            CHECK(mock.rollback_traces == i - 8);
            CHECK(reg_at(&mock, 0x820a40)->writes == 1);
        }
        CHECK(!mock.forbidden);
    }
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    mock.drop_address = 0x820760;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(reg_at(&mock, tpc_cp[0])->value == 0x123400aa);
    CHECK(reg_at(&mock, 0x820760)->value == 0x55 && mock.rollback_traces == 2);
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    mock.once_bad_address = 0x820760;
    mock.once_bad_value = 0xbad00054;
    mock.once_bad_after = 10;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_IO_ERROR);
    CHECK(reg_at(&mock, tpc_cp[0])->value == 0x123400aa);
    CHECK(reg_at(&mock, 0x820760)->value == 0x55 && mock.rollback_traces == 2);
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    mock.drop_address = 0x820760;
    mock.fail_write = 12;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_ROLLBACK_FAILED);
    CHECK(mock.rollback_traces == 2);
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    mock.drop_address = 0x820a40;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(mock.writes == 1 && !reg_at(&mock, tpc_cp[0])->writes);
    setup_tpc(&mock, &config, &io);
    config.tpc128 = 1;
    mock.strobe_timeout = 1;
    reg_at(&mock, 0x820c48)->value = 1;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_OK);
    CHECK(mock.writes == 2 && reg_at(&mock, 0x820c48)->value == 1);
    setup_tpc(&mock, &config, &io);
    config.tpc128 = 1;
    mock.once_bad_address = 0x820c48;
    mock.once_bad_value = 0xbadf2010;
    mock.once_bad_after = 1;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_IO_ERROR);
    CHECK(mock.writes == 1 && !reg_at(&mock, 0x820a54)->writes);
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 0x0101;
    mock.drop_address = 0x820764;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(mock.rollback_traces == 4);
    CHECK(reg_at(&mock, tpc_cp[0])->value == 0x123400aa);
    CHECK(reg_at(&mock, tpc_cp[1])->value == 0x123400aa);
    CHECK(reg_at(&mock, 0x820760)->value == 0x55 && reg_at(&mock, 0x820764)->value == 0x55);
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    reg_at(&mock, tpc_cp[0])->value = 0xbad00054;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_IO_ERROR);
    CHECK(mock.writes == 8 && !reg_at(&mock, tpc_cp[0])->writes);
    setup_tpc(&mock, &config, &io);
    config.tpc_clear = 1;
    mock.once_bad_address = 0x820760;
    mock.once_bad_value = 0x54;
    mock.once_bad_after = 1;
    CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
    CHECK(mock.writes == 1 && !reg_at(&mock, tpc_cp[0])->writes);
    for (i = 0; i < 2; ++i) {
        setup_tpc(&mock, &config, &io);
        config.tpc128 = 1;
        mock.once_bad_address = 0x820c48;
        mock.once_bad_value = i ? 0x100 : 0xff;
        mock.once_bad_after = 1;
        CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_VERIFY_FAILED);
        CHECK(mock.writes == 1 && !reg_at(&mock, 0x820a54)->writes);
    }
    for (i = 0; i < 2; ++i) {
        setup_tpc(&mock, &config, &io);
        config.tpc_clear = 1;
        reg_at(&mock, 0x820040)->value = 0;
        if (i)
            reg_at(&mock, 0x82077c)->value = 0xbadf2010;
        else
            reg_at(&mock, 0x820350)->value = 0x80;
        CHECK(cmp_apply_tpc_actions(&config, &io) == CMP_INITIALIZE_IO_ERROR);
        CHECK(mock.writes == 7 && reg_at(&mock, 0x820040)->value == 0);
        CHECK(!reg_at(&mock, tpc_cp[0])->writes && !reg_at(&mock, 0x820760)->writes);
    }
    return 0;
}

int main(void)
{
    int result = memory_profiles();
    if (result)
        return result;
    result = phase_scope();
    if (result)
        return result;
    result = phase_validation();
    if (result)
        return result;
    result = memory_stage_failures();
    if (result)
        return result;
    result = relative_memory_order();
    if (result)
        return result;
    result = nafll_donor_values();
    if (result)
        return result;
    result = nafll_software_input_boundaries();
    if (result)
        return result;
    result = vram48_profile();
    if (result)
        return result;
    result = topology_success();
    if (result)
        return result;
    result = mig_topology_success();
    if (result)
        return result;
    result = mig_topology_failures();
    if (result)
        return result;
    result = independent_nafll_success();
    if (result)
        return result;
    result = independent_nafll_validation();
    if (result)
        return result;
    result = independent_nafll_failures();
    if (result)
        return result;
    result = initialize_with_nafll();
    if (result)
        return result;
    result = relative_tpc_success();
    if (result)
        return result;
    result = tpc_action_scope();
    if (result)
        return result;
    result = tpc_action_validation();
    if (result)
        return result;
    result = tpc_action_failures();
    if (result)
        return result;
    return failures();
}
