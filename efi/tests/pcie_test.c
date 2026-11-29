#include "pcie.h"

/* At most 12,500 one-millisecond stalls, including a Gen4 rollback. */
#define CMP_PCIE_MAX_STALLS 12500u

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)
#define BIT(n) (UINT32_C(1) << (n))
#define EP_CAP 0x60u
#define UP_CAP 0x80u
#define REG_COUNT 19u

enum {
    OPT, MISC, CYA, CONFIG, CONTROL2, HIERARCHY, SAFE,
    XP3G_VAL0, XP3G_OVR0, XP3G_VAL3, XP3G_OVR3, VSEC_DEVICE,
    RESTRICTION, ENABLE4, STATUS, GFW, ENABLE_SW, DISABLE_SW, NATIVE_TLS
};

static const uint32_t addresses[REG_COUNT] = {
    0x0082057cu, 0x0008841cu, 0x0008c2c0u, 0x0008c040u,
    0x0008c1c0u, 0x00088610u, 0x0008b8c0u,
    0x0008e120u, 0x0008e110u, 0x0008e12cu, 0x0008e11cu, 0x0008860cu,
    0x00820520u, 0x00088708u, 0x00088088u, 0x00118234u,
    0x00820040u, 0x00820084u, 0x000880a8u
};

struct fake_bus;
struct fake_function {
    struct fake_bus *bus;
    unsigned int side;
    uint8_t config[256];
};

struct fake_bus {
    struct fake_function functions[2];
    uint32_t registers[REG_COUNT];
    uint32_t before[REG_COUNT];
    uint32_t capabilities[2];
    unsigned int capability_traces[2];
    uint32_t cya_values[32];
    unsigned int cya_writes[32];
    unsigned int cya_write_count;
    uint32_t seen;
    unsigned int tls_seen;
    unsigned int requested;
    unsigned int reads;
    unsigned int writes;
    unsigned int pci_writes;
    unsigned int upstream_readonly;
    uint32_t upstream_before;
    unsigned int mmio_writes;
    unsigned int first_changed_native_write;
    uint32_t native_status_toggle;
    uint32_t native_high_written;
    unsigned int corrupt_native_readback;
    unsigned int fail_read;
    unsigned int fail_write;
    unsigned int fail_write2;
    unsigned int drop_write;
    unsigned int corrupt_write;
    unsigned int fail_readback;
    unsigned int fail_pci_readback;
    unsigned int lost_after_write;
    unsigned int idle_busy;
    unsigned int completion_busy;
    unsigned int completion_delay;
    unsigned int retry_completion_delay;
    unsigned int retry_no_link_change;
    unsigned int no_link_change;
    unsigned int stuck_stage;
    unsigned int wrong_width;
    unsigned int wrong_width_forever;
    unsigned int stall_count;
    unsigned int trace_count;
    unsigned int rollback_traces;
    unsigned int diagnostic_count[2];
    uint32_t diagnostic_offset[2];
    uint32_t diagnostic_expected[2];
    uint32_t diagnostic_actual[2];
    uint32_t first_touch[REG_COUNT];
    unsigned int first_touch_count;
    uint32_t rollback_order[REG_COUNT];
    unsigned int trigger_count;
    unsigned int stages[5];
    unsigned int upstream_stages[5];
    unsigned int protocol_error;
};

static uint32_t get_pci(const struct fake_function *function, uint32_t offset,
                        unsigned int width)
{
    uint32_t value = 0;
    unsigned int i;
    for (i = 0; i < width / 8u; ++i)
        value |= (uint32_t)function->config[offset + i] << (i * 8u);
    return value;
}

static void put_pci(struct fake_function *function, uint32_t offset,
                    unsigned int width, uint32_t value)
{
    unsigned int i;
    for (i = 0; i < width / 8u; ++i)
        function->config[offset + i] = (uint8_t)(value >> (i * 8u));
}

static void initialize(struct fake_bus *bus, unsigned int generation)
{
    unsigned int i;
    *bus = (struct fake_bus){0};
    bus->requested = generation;
    bus->registers[OPT] = 0x55aa5501u;
    bus->registers[MISC] = 0x95555000u;
    bus->registers[CYA] = 0x55a0200du;
    bus->registers[CONFIG] = 0x5a5c0000u;
    bus->registers[CONTROL2] = 0x5a510055u;
    bus->registers[HIERARCHY] = 0x5a5a0000u;
    bus->registers[SAFE] = 0x5a5a0000u;
    bus->registers[XP3G_VAL0] = 0x55aa55aau;
    bus->registers[XP3G_OVR0] = 0xa55aa55au;
    bus->registers[XP3G_VAL3] = 0x5aa55aa5u;
    bus->registers[XP3G_OVR3] = 0xaa55aa55u;
    bus->registers[VSEC_DEVICE] = 0x5aa55aa4u;
    bus->registers[RESTRICTION] = 0x55aa55aau & ~BIT(25);
    bus->registers[ENABLE4] = 0x55aa55aau | BIT(21);
    bus->registers[STATUS] = (1u << 16) | (16u << 20) | 0x44u;
    bus->registers[GFW] = 0x123400ffu;
    bus->registers[ENABLE_SW] = 0x81u;
    bus->registers[DISABLE_SW] = 0x80u;
    bus->registers[NATIVE_TLS] = 0x5a5aa501u;
    for (i = 0; i < REG_COUNT; ++i)
        bus->before[i] = bus->registers[i];
    for (i = 0; i < 2; ++i) {
        struct fake_function *function = &bus->functions[i];
        uint32_t cap = i == 0 ? EP_CAP : UP_CAP;
        function->bus = bus;
        function->side = i;
        put_pci(function, 0x0eu, 8, i);
        put_pci(function, 0x06u, 16, 0x10u);
        put_pci(function, 0x34u, 8, cap);
        put_pci(function, cap, 16, 0x10u);
        put_pci(function, cap + 2u, 16, i == 0 ? 2u : 0x42u);
        put_pci(function, cap + 0x2cu, 32, 0x1eu);
        put_pci(function, cap + 0x30u, 16, 0xa501u);
    }
}

static int fake_mmio_read(void *context, uint32_t offset, uint32_t *value)
{
    struct fake_function *function = context;
    struct fake_bus *bus = function->bus;
    unsigned int i;
    ++bus->reads;
    if (bus->reads == bus->fail_read ||
        (bus->lost_after_write && bus->writes >= bus->lost_after_write))
        return -1;
    if (bus->fail_readback && bus->writes == bus->fail_readback) {
        bus->fail_readback = 0;
        return -1;
    }
    if (offset == 0x00088084u || offset == 0x000880a4u) {
        *value = bus->capabilities[offset == 0x000880a4u];
        return 0;
    }
    for (i = 0; i < REG_COUNT; ++i) {
        if (addresses[i] != offset)
            continue;
        bus->seen |= BIT(i);
        if (i == NATIVE_TLS) {
            bus->tls_seen |= BIT(0);
            bus->registers[i] ^= bus->native_status_toggle;
        }
        *value = bus->registers[i];
        if (i == NATIVE_TLS && bus->writes != 0 &&
            bus->writes == bus->corrupt_native_readback) {
            *value ^= BIT(8);
            bus->corrupt_native_readback = 0;
        }
        if (i == CONFIG && (bus->registers[SAFE] & BIT(2))) {
            if (bus->idle_busy && bus->trigger_count == 0) {
                --bus->idle_busy;
                *value |= BIT(4);
            } else if (bus->completion_busy) {
                --bus->completion_busy;
                *value |= BIT(4) | 1u;
            }
        }
        return 0;
    }
    bus->protocol_error = 1;
    return -1;
}

static void check_snapshots(struct fake_bus *bus)
{
    uint32_t mask = (BIT(REG_COUNT) - 1u);
    if (bus->requested != 4)
        mask &= ~(BIT(RESTRICTION) | BIT(ENABLE4));
    if ((bus->seen & mask) != mask || bus->tls_seen != 3u)
        bus->protocol_error = 1;
}

static int fake_mmio_write(void *context, uint32_t offset, uint32_t value)
{
    struct fake_function *function = context;
    struct fake_bus *bus = function->bus;
    unsigned int i;
    if (bus->writes == 0)
        check_snapshots(bus);
    ++bus->writes;
    ++bus->mmio_writes;
    for (i = 0; i < REG_COUNT; ++i) {
        if (addresses[i] != offset)
            continue;
        if (i == CYA) {
            if (bus->cya_write_count < 32) {
                bus->cya_writes[bus->cya_write_count] = bus->writes;
                bus->cya_values[bus->cya_write_count++] = value;
            } else {
                bus->protocol_error = 1;
            }
        }
        if ((i >= STATUS && i != NATIVE_TLS) || (i == CONFIG && (value & BIT(4))))
            bus->protocol_error = 1;
        if (i == NATIVE_TLS && bus->first_changed_native_write == 0 &&
            ((value ^ bus->registers[i]) & 0xfu) != 0)
            bus->first_changed_native_write = bus->writes;
        if (bus->writes != bus->drop_write) {
            if (i == NATIVE_TLS) {
                bus->native_high_written |= value & 0xffff0000u;
                bus->registers[i] = (bus->registers[i] & 0xffff0000u &
                                     ~(value & BIT(21))) | (value & 0xffffu);
            } else {
                bus->registers[i] = value;
            }
            if (bus->writes == bus->corrupt_write)
                bus->registers[i] ^= BIT(31);
            if (i == CONFIG && (value & 0xfu) == 1u) {
                unsigned int speed = (bus->registers[CONTROL2] >> 16) & 0xfu;
                unsigned int width = 16;
                unsigned int n = bus->trigger_count++;
                if (n < 5) {
                    bus->stages[n] = speed;
                    bus->upstream_stages[n] =
                        get_pci(&bus->functions[1], UP_CAP + 0x30u, 16) & 0xfu;
                }
                if (!(bus->registers[SAFE] & BIT(2)) ||
                    (bus->registers[NATIVE_TLS] & 0xfu) != speed ||
                    (get_pci(&bus->functions[1], UP_CAP + 0x30u, 16) & 0xfu) < speed ||
                    (get_pci(&bus->functions[1], UP_CAP + 0x30u, 16) & 0xfu) > 4 ||
                    ((bus->registers[CONFIG] >> 18) & 3u) != 4u - speed)
                    bus->protocol_error = 1;
                if (bus->requested == 4 && n == 0 &&
                    (speed != 1 || !(bus->registers[RESTRICTION] & BIT(25)) ||
                     (bus->registers[ENABLE4] & BIT(21))))
                    bus->protocol_error = 1;
                if (speed == 4 && ((bus->registers[RESTRICTION] & BIT(25)) ||
                                   !(bus->registers[ENABLE4] & BIT(21))))
                    bus->protocol_error = 1;
                if (bus->wrong_width == n + 1u || bus->wrong_width_forever)
                    width = 8;
                if (!bus->no_link_change && bus->stuck_stage != n + 1u &&
                    !(bus->rollback_traces != 0 && bus->retry_no_link_change))
                    bus->registers[STATUS] = (speed << 16) | (width << 20) | 0x44u;
                bus->completion_busy = bus->rollback_traces != 0 && bus->retry_completion_delay ?
                    bus->retry_completion_delay : bus->completion_delay;
                bus->registers[i] &= ~0x1fu;
            }
        }
        return bus->writes == bus->fail_write || bus->writes == bus->fail_write2 ? -1 : 0;
    }
    bus->protocol_error = 1;
    return -1;
}

static int fake_pci_read(void *context, uint32_t offset, unsigned int width,
                         uint32_t *value)
{
    struct fake_function *function = context;
    struct fake_bus *bus = function->bus;
    uint32_t cap = function->side == 0 ? EP_CAP : UP_CAP;
    ++bus->reads;
    if (bus->reads == bus->fail_read)
        return -1;
    if (bus->fail_pci_readback && bus->pci_writes == bus->fail_pci_readback) {
        bus->fail_pci_readback = 0;
        return -1;
    }
    if (offset + width / 8u > 256u) {
        bus->protocol_error = 1;
        return -1;
    }
    if (function->side == 1 && offset == cap + 0x30u && width == 16)
        bus->tls_seen |= BIT(function->side);
    *value = get_pci(function, offset, width);
    return 0;
}

static int fake_pci_write(void *context, uint32_t offset, unsigned int width,
                          uint32_t value)
{
    struct fake_function *function = context;
    struct fake_bus *bus = function->bus;
    uint32_t cap = function->side == 0 ? EP_CAP : UP_CAP;
    if (bus->writes == 0)
        check_snapshots(bus);
    ++bus->writes;
    ++bus->pci_writes;
    if (function->side != 1 || width != 16 || offset != cap + 0x30u) {
        bus->protocol_error = 1;
        return -1;
    }
    if (bus->writes != bus->drop_write && !bus->upstream_readonly)
        put_pci(function, offset, width, value);
    return bus->writes == bus->fail_write || bus->writes == bus->fail_write2 ? -1 : 0;
}

static void fake_stall(void *context, uint32_t microseconds)
{
    struct fake_function *function = context;
    struct fake_bus *bus = function->bus;
    ++bus->stall_count;
    if (microseconds != CMP_PCIE_STALL_US || bus->stall_count > CMP_PCIE_MAX_STALLS)
        bus->protocol_error = 1;
}

static void fake_trace(void *context, uint32_t offset, uint32_t expected,
                       uint32_t actual, int rollback)
{
    struct fake_function *function = context;
    struct fake_bus *bus = function->bus;
    unsigned int i;
    ++bus->trace_count;
    if (offset == 0x00088084u || offset == 0x000880a4u) {
        unsigned int index = offset == 0x000880a4u;
        ++bus->capability_traces[index];
        if (rollback || expected != actual || actual != bus->capabilities[index])
            bus->protocol_error = 1;
        return;
    }
    if (offset == addresses[STATUS] ||
        (offset == addresses[CONFIG] && !(expected & 0x1fu) && (actual & 0x1fu))) {
        unsigned int side = rollback != 0;
        ++bus->diagnostic_count[side];
        bus->diagnostic_offset[side] = offset;
        bus->diagnostic_expected[side] = expected;
        bus->diagnostic_actual[side] = actual;
        return;
    }
    if (rollback) {
        if (bus->rollback_traces < REG_COUNT)
            bus->rollback_order[bus->rollback_traces] = offset;
        ++bus->rollback_traces;
    } else {
        for (i = 0; i < bus->first_touch_count; ++i)
            if (bus->first_touch[i] == offset)
                return;
        if (bus->first_touch_count < REG_COUNT)
            bus->first_touch[bus->first_touch_count++] = offset;
        else
            bus->protocol_error = 1;
    }
}

static int run(struct fake_bus *bus)
{
    cmp_recovery_io endpoint = {
        {&bus->functions[0], fake_mmio_read, fake_mmio_write, fake_trace},
        fake_pci_read, fake_pci_write, fake_stall
    };
    cmp_recovery_io upstream = {
        {&bus->functions[1], NULL, NULL, NULL}, fake_pci_read, fake_pci_write, NULL
    };
    bus->upstream_before = get_pci(&bus->functions[1], UP_CAP + 0x30u, 16);
    return cmp_pcie_train(&endpoint, &upstream, bus->requested);
}

static int restored(const struct fake_bus *bus)
{
    unsigned int i;
    for (i = 0; i < REG_COUNT; ++i) {
        uint32_t mask = i == NATIVE_TLS ? 0xffffu : UINT32_MAX;
        if (((bus->registers[i] ^ bus->before[i]) & mask) != 0)
            return 0;
    }
    return get_pci(&bus->functions[0], EP_CAP + 0x30u, 16) == 0xa501u &&
           get_pci(&bus->functions[1], UP_CAP + 0x30u, 16) == bus->upstream_before;
}

static int success_cases(void)
{
    struct fake_bus bus;
    unsigned int generation, i;
    for (generation = 2; generation <= 4; ++generation) {
        uint32_t masks[STATUS] = {
            BIT(0), BIT(11) | BIT(12) | BIT(13) | BIT(14), BIT(2),
            3u << 18, 0xfu << 16, BIT(0), 0,
            UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, BIT(0), 0, 0
        };
        initialize(&bus, generation);
        bus.completion_delay = 4;
        CHECK(run(&bus) == CMP_PCIE_OK);
        CHECK(bus.protocol_error == 0);
        CHECK(bus.native_high_written == 0);
        CHECK((bus.registers[MISC] & (BIT(30) | BIT(31))) ==
              (bus.before[MISC] & (generation >= 3 ? BIT(31) : BIT(30) | BIT(31))));
        CHECK(bus.capability_traces[0] == (generation == 2 ? 1u : 3u));
        CHECK(bus.capability_traces[1] == (generation == 2 ? 1u : 3u));
        CHECK(bus.trace_count == bus.mmio_writes +
              bus.capability_traces[0] + bus.capability_traces[1]);
        CHECK(bus.stall_count > 0 && bus.stall_count <= CMP_PCIE_MAX_STALLS);
        CHECK(((bus.registers[STATUS] >> 16) & 0xfu) == generation);
        CHECK(((bus.registers[STATUS] >> 20) & 0x3fu) == 16);
        CHECK(bus.registers[SAFE] == bus.before[SAFE]);
        CHECK(bus.registers[XP3G_VAL0] == 0);
        CHECK(bus.registers[XP3G_OVR0] == 1);
        CHECK(bus.registers[XP3G_VAL3] == 0x00200000u);
        CHECK(bus.registers[XP3G_OVR3] == 4);
        CHECK(bus.registers[VSEC_DEVICE] == (bus.before[VSEC_DEVICE] | BIT(0)));
        CHECK(bus.first_touch[1] == addresses[XP3G_VAL0]);
        CHECK(bus.first_touch[2] == addresses[XP3G_OVR0]);
        CHECK(bus.first_touch[3] == addresses[XP3G_VAL3]);
        CHECK(bus.first_touch[4] == addresses[XP3G_OVR3]);
        CHECK(bus.first_touch[5] == addresses[VSEC_DEVICE]);
        CHECK(bus.trigger_count == (generation == 2 ? 1u : generation));
        CHECK(bus.pci_writes == generation - 1u);
        for (i = 0; i < bus.trigger_count; ++i) {
            unsigned int speed = generation == 2 ? 2u : i + 1u;
            CHECK(bus.stages[i] == speed);
            CHECK(bus.upstream_stages[i] == speed);
        }
        CHECK(get_pci(&bus.functions[0], EP_CAP + 0x30u, 16) == 0xa501u);
        CHECK(bus.registers[NATIVE_TLS] == (0x5a5aa500u | generation));
        CHECK(get_pci(&bus.functions[1], UP_CAP + 0x30u, 16) == (0xa500u | generation));
        if (generation >= 3) {
            masks[MISC] |= BIT(30);
            masks[CYA] |= BIT(0) | BIT(13) | BIT(23) | 0x00780000u;
            CHECK((bus.registers[MISC] & (BIT(13) | BIT(30))) == 0);
            CHECK((bus.registers[MISC] & BIT(11)) != 0);
            CHECK((bus.registers[CYA] & 0x00780000u) == 0);
            if (generation == 3) {
                CHECK((bus.registers[CYA] & (BIT(0) | BIT(2) | BIT(23))) == 0);
                CHECK((bus.registers[CYA] & BIT(13)) != 0);
                CHECK((bus.registers[CYA] & BIT(3)) == (bus.before[CYA] & BIT(3)));
            }
            masks[HIERARCHY] |= BIT(12);
        }
        if (generation == 4) {
            masks[CYA] |= BIT(0) | BIT(3) | BIT(13) | BIT(23);
            masks[RESTRICTION] = BIT(25);
            masks[ENABLE4] = BIT(21);
        }
        for (i = 0; i < STATUS; ++i)
            CHECK(((bus.registers[i] ^ bus.before[i]) & ~masks[i]) == 0);
    }
    initialize(&bus, 2);
    bus.registers[VSEC_DEVICE] |= BIT(0);
    bus.before[VSEC_DEVICE] = bus.registers[VSEC_DEVICE];
    CHECK(run(&bus) == CMP_PCIE_OK);
    CHECK(bus.registers[VSEC_DEVICE] == bus.before[VSEC_DEVICE]);
    initialize(&bus, 3);
    bus.registers[SAFE] |= BIT(2);
    bus.before[SAFE] = bus.registers[SAFE];
    CHECK(run(&bus) == CMP_PCIE_OK);
    CHECK(bus.registers[SAFE] == bus.before[SAFE]);
    initialize(&bus, 4);
    bus.completion_delay = 2001;
    CHECK(run(&bus) == CMP_PCIE_OK);
    CHECK(bus.stall_count == 8000);
    CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
    CHECK(bus.trigger_count == 4);
    CHECK(bus.protocol_error == 0);
    return 0;
}

static int gen3_preparation_cases(void)
{
    struct fake_bus bus;
    unsigned int kind, index;
    for (kind = 0; kind < 2; ++kind) {
        uint32_t staged, configured;
        initialize(&bus, 3);
        bus.registers[MISC] |= BIT(30) | BIT(31);
        bus.before[MISC] = bus.registers[MISC];
        bus.registers[CYA] &= ~(0x00780000u | BIT(3) | BIT(13));
        if (kind)
            bus.registers[CYA] |= 0x00780000u | BIT(3);
        bus.before[CYA] = bus.registers[CYA];
        staged = bus.before[CYA] & ~BIT(2);
        configured = (staged & ~(BIT(23) | BIT(2) | BIT(0))) | BIT(13);
        CHECK(run(&bus) == CMP_PCIE_OK);
        CHECK(bus.cya_write_count == (kind ? 4u : 3u));
        CHECK(bus.cya_values[0] == staged && bus.cya_values[1] == staged);
        CHECK(bus.cya_values[2] == configured);
        if (kind)
            CHECK(bus.cya_values[3] == (configured & ~0x00780000u));
        CHECK(bus.registers[CYA] == (configured & ~0x00780000u));
        CHECK(bus.registers[MISC] ==
              ((bus.before[MISC] & ~(BIT(12) | BIT(14) | BIT(13) | BIT(30))) | BIT(11)));
        CHECK(bus.protocol_error == 0);
    }
    initialize(&bus, 3);
    CHECK(run(&bus) == CMP_PCIE_OK);
    unsigned int tail_write = bus.cya_writes[3];
    CHECK(bus.cya_write_count == 4);
    initialize(&bus, 3);
    bus.drop_write = tail_write;
    CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
    CHECK(restored(&bus));
    CHECK(bus.protocol_error == 0);
    initialize(&bus, 3);
    bus.fail_readback = tail_write;
    CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
    CHECK(restored(&bus));
    CHECK(bus.protocol_error == 0);
    initialize(&bus, 3);
    bus.capabilities[0] = 0x12345678u;
    bus.capabilities[1] = 0x87654321u;
    CHECK(run(&bus) == CMP_PCIE_OK);
    CHECK(bus.capability_traces[0] == 3 && bus.capability_traces[1] == 3);
    CHECK(bus.protocol_error == 0);
    for (index = 0; index < 2; ++index) {
        for (kind = 0; kind < 2; ++kind) {
            initialize(&bus, 3);
            bus.capabilities[index] = kind == 0 ? UINT32_MAX : 0xbadf1234u;
            CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
            CHECK(restored(&bus));
            CHECK(bus.trigger_count == 0);
            CHECK(bus.capability_traces[0] == index && bus.capability_traces[1] == 0);
            CHECK(bus.protocol_error == 0);
        }
    }
    return 0;
}

static int native_tls_status_cases(void)
{
    struct fake_bus bus;
    unsigned int native_write;
    initialize(&bus, 3);
    bus.registers[NATIVE_TLS] |= BIT(21);
    bus.before[NATIVE_TLS] = bus.registers[NATIVE_TLS];
    bus.native_status_toggle = BIT(16);
    CHECK(run(&bus) == CMP_PCIE_OK);
    CHECK(bus.protocol_error == 0);
    CHECK(bus.native_high_written == 0);
    CHECK(bus.registers[NATIVE_TLS] & BIT(21));
    CHECK((bus.registers[NATIVE_TLS] & 0xffffu) == 0xa503u);
    native_write = bus.first_changed_native_write;
    CHECK(native_write != 0);
    initialize(&bus, 3);
    bus.registers[NATIVE_TLS] |= BIT(21);
    bus.before[NATIVE_TLS] = bus.registers[NATIVE_TLS];
    bus.native_status_toggle = BIT(16);
    bus.fail_readback = native_write;
    CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
    CHECK(restored(&bus));
    CHECK(bus.native_high_written == 0);
    CHECK(bus.registers[NATIVE_TLS] & BIT(21));
    CHECK(bus.protocol_error == 0);
    initialize(&bus, 3);
    bus.registers[NATIVE_TLS] |= BIT(21);
    bus.before[NATIVE_TLS] = bus.registers[NATIVE_TLS];
    bus.native_status_toggle = BIT(16);
    bus.drop_write = native_write;
    CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
    CHECK(restored(&bus));
    CHECK(bus.native_high_written == 0);
    CHECK(bus.registers[NATIVE_TLS] & BIT(21));
    CHECK(bus.protocol_error == 0);
    initialize(&bus, 3);
    bus.native_status_toggle = BIT(16);
    bus.corrupt_native_readback = native_write;
    CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
    CHECK(restored(&bus));
    CHECK(bus.native_high_written == 0);
    CHECK(bus.protocol_error == 0);
    return 0;
}

static int upstream_tls_cases(void)
{
    struct fake_bus bus;
    unsigned int generation, tls, failure, reads, writes, i;
    for (generation = 2; generation <= 4; ++generation) {
        initialize(&bus, generation);
        put_pci(&bus.functions[1], UP_CAP + 0x30u, 16, 0xa504u);
        bus.upstream_readonly = 1;
        CHECK(run(&bus) == CMP_PCIE_OK);
        CHECK(bus.pci_writes == 0);
        CHECK(bus.protocol_error == 0);
        CHECK(get_pci(&bus.functions[1], UP_CAP + 0x30u, 16) == 0xa504u);
        CHECK(bus.registers[NATIVE_TLS] == (0x5a5aa500u | generation));
        CHECK(((bus.registers[STATUS] >> 16) & 0xfu) == generation);
        CHECK(((bus.registers[STATUS] >> 20) & 0x3fu) == 16);
        CHECK(bus.trigger_count == (generation == 2 ? 1u : generation));
        for (i = 0; i < bus.trigger_count; ++i) {
            CHECK(bus.stages[i] == (generation == 2 ? 2u : i + 1u));
            CHECK(bus.upstream_stages[i] == 4);
        }
    }
    initialize(&bus, 3);
    put_pci(&bus.functions[1], UP_CAP + 0x30u, 16, 0xa503u);
    bus.upstream_readonly = 1;
    CHECK(run(&bus) == CMP_PCIE_OK);
    CHECK(bus.pci_writes == 0);
    CHECK(bus.protocol_error == 0);
    initialize(&bus, 3);
    put_pci(&bus.functions[1], UP_CAP + 0x30u, 16, 0xa504u);
    bus.upstream_readonly = 1;
    bus.wrong_width = 1;
    CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
    CHECK(bus.trigger_count == 2 && bus.stages[1] == 1);
    CHECK(bus.pci_writes == 0);
    CHECK(restored(&bus));
    CHECK(bus.protocol_error == 0);
    initialize(&bus, 3);
    bus.upstream_readonly = 1;
    CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
    CHECK(bus.pci_writes == 2);
    CHECK(bus.trigger_count == 1 && bus.stages[0] == 1);
    CHECK(restored(&bus));
    CHECK(bus.protocol_error == 0);
    for (tls = 0; tls < 16; ++tls) {
        if (tls >= 1 && tls <= 4)
            continue;
        initialize(&bus, 3);
        put_pci(&bus.functions[1], UP_CAP + 0x30u, 16, 0xa500u | tls);
        CHECK(run(&bus) == CMP_PCIE_UNSUPPORTED);
        CHECK(bus.writes == 0);
        CHECK(restored(&bus));
    }
    initialize(&bus, 4);
    put_pci(&bus.functions[1], UP_CAP + 0x30u, 16, 0xa504u);
    bus.upstream_readonly = 1;
    CHECK(run(&bus) == CMP_PCIE_OK);
    reads = bus.reads;
    writes = bus.writes;
    for (failure = 1; failure <= reads; ++failure) {
        initialize(&bus, 4);
        put_pci(&bus.functions[1], UP_CAP + 0x30u, 16, 0xa504u);
        bus.upstream_readonly = 1;
        bus.fail_read = failure;
        CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
        CHECK(restored(&bus));
        CHECK(bus.pci_writes == 0);
        CHECK(bus.protocol_error == 0);
        CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
    }
    for (failure = 1; failure <= writes; ++failure) {
        initialize(&bus, 4);
        put_pci(&bus.functions[1], UP_CAP + 0x30u, 16, 0xa504u);
        bus.upstream_readonly = 1;
        bus.fail_write = failure;
        CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
        CHECK(restored(&bus));
        CHECK(bus.pci_writes == 0);
        CHECK(bus.protocol_error == 0);
        CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
    }
    return 0;
}

static int rejection_cases(void)
{
    struct fake_bus bus;
    unsigned int side, kind;
    for (kind = 0; kind < 12; ++kind) {
        initialize(&bus, 4);
        switch (kind) {
        case 0: put_pci(&bus.functions[1], UP_CAP + 0x2cu, 32, 0x0eu); break;
        case 1: put_pci(&bus.functions[1], UP_CAP + 0x2cu, 32, 0x16u); break;
        case 2: bus.registers[GFW] &= ~1u; break;
        case 3: bus.registers[ENABLE_SW] &= ~BIT(0); break;
        case 4: bus.registers[DISABLE_SW] |= BIT(0); break;
        case 5: bus.registers[STATUS] |= BIT(27); break;
        case 6: bus.registers[STATUS] &= ~(0x3fu << 20); break;
        case 7: bus.registers[STATUS] &= ~(0xfu << 16); break;
        case 8: bus.registers[CONFIG] |= 1u; break;
        case 9: bus.requested = 1; break;
        case 10: bus.requested = 5; break;
        case 11: bus.registers[STATUS] = (5u << 16) | (16u << 20); break;
        }
        CHECK(run(&bus) == CMP_PCIE_UNSUPPORTED);
        CHECK(bus.writes == 0);
    }
    for (side = 0; side < 2; ++side) {
        uint32_t cap = side == 0 ? EP_CAP : UP_CAP;
        for (kind = 0; kind < 7; ++kind) {
            initialize(&bus, 3);
            switch (kind) {
            case 0: put_pci(&bus.functions[side], cap, 16, (cap << 8) | 0x10u); break;
            case 1: put_pci(&bus.functions[side], 0x34u, 8, 0x41u); break;
            case 2: put_pci(&bus.functions[side], cap + 2u, 16, side == 0 ? 1u : 0x41u); break;
            case 3: put_pci(&bus.functions[side], cap + 2u, 16, 0x92u); break;
            case 4: put_pci(&bus.functions[side], 0x34u, 8, 0); break;
            case 5: put_pci(&bus.functions[side], 0x06u, 16, 0); break;
            case 6:
                put_pci(&bus.functions[side], cap, 16, (0x40u << 8) | 0x10u);
                put_pci(&bus.functions[side], 0x40u, 16, (0x44u << 8) | 1u);
                put_pci(&bus.functions[side], 0x44u, 16, (0x40u << 8) | 1u);
                break;
            }
            CHECK(run(&bus) == CMP_PCIE_UNSUPPORTED);
            CHECK(bus.writes == 0);
        }
    }
    for (kind = 0; kind < REG_COUNT; ++kind) {
        initialize(&bus, 4);
        bus.registers[kind] = UINT32_MAX;
        CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
        CHECK(bus.writes == 0);
        initialize(&bus, 4);
        bus.registers[kind] = 0xbadf1234u;
        CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
        CHECK(bus.writes == 0);
    }
    return 0;
}

static int rollback_cases(void)
{
    struct fake_bus bus;
    unsigned int failure, writes, native_write, i;
    initialize(&bus, 4);
    CHECK(run(&bus) == CMP_PCIE_OK);
    writes = bus.writes;
    for (failure = 1; failure <= writes; ++failure) {
        initialize(&bus, 4);
        bus.fail_write = failure;
        CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
        CHECK(restored(&bus));
        CHECK(bus.protocol_error == 0);
        CHECK(bus.rollback_traces > 0);
        CHECK(bus.rollback_traces >= bus.first_touch_count);
        for (i = 0; i < bus.first_touch_count; ++i)
            CHECK(bus.rollback_order[i] == bus.first_touch[bus.first_touch_count - i - 1u]);
        CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
    }
    for (failure = 2; failure <= 6; ++failure) {
        initialize(&bus, 3);
        bus.drop_write = failure;
        CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
        CHECK(restored(&bus));
        CHECK(bus.protocol_error == 0);
        initialize(&bus, 3);
        bus.corrupt_write = failure;
        CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
        if (failure == 6)
            bus.before[VSEC_DEVICE] ^= BIT(31);
        CHECK(restored(&bus));
        CHECK(bus.protocol_error == 0);
        initialize(&bus, 3);
        bus.fail_readback = failure;
        CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
        CHECK(restored(&bus));
        CHECK(bus.protocol_error == 0);
        initialize(&bus, 3);
        bus.fail_write = failure;
        bus.fail_write2 = failure + 1u;
        CHECK(run(&bus) == CMP_PCIE_ROLLBACK_FAILED);
        CHECK(bus.protocol_error == 0);
    }
    initialize(&bus, 3);
    bus.drop_write = 1;
    CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
    CHECK(restored(&bus));
    initialize(&bus, 3);
    bus.fail_readback = 1;
    CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
    CHECK(restored(&bus));
    initialize(&bus, 3);
    bus.fail_pci_readback = 1;
    CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
    CHECK(restored(&bus));
    initialize(&bus, 3);
    bus.fail_write = 1;
    bus.fail_write2 = 2;
    CHECK(run(&bus) == CMP_PCIE_ROLLBACK_FAILED);
    CHECK(bus.rollback_traces > 0);
    initialize(&bus, 4);
    bus.lost_after_write = 1;
    CHECK(run(&bus) == CMP_PCIE_ROLLBACK_FAILED);
    CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
    initialize(&bus, 3);
    CHECK(run(&bus) == CMP_PCIE_OK);
    native_write = bus.first_changed_native_write;
    CHECK(native_write != 0);
    initialize(&bus, 3);
    bus.fail_write = native_write;
    CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
    CHECK(restored(&bus));
    CHECK(bus.protocol_error == 0);
    initialize(&bus, 3);
    bus.drop_write = native_write;
    CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
    CHECK(restored(&bus));
    CHECK(bus.protocol_error == 0);
    initialize(&bus, 3);
    bus.fail_readback = native_write;
    CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
    CHECK(restored(&bus));
    CHECK(bus.protocol_error == 0);
    initialize(&bus, 3);
    bus.fail_write = native_write;
    bus.fail_write2 = native_write + 1u;
    CHECK(run(&bus) == CMP_PCIE_ROLLBACK_FAILED);
    CHECK(bus.rollback_traces > 0);
    CHECK(bus.protocol_error == 0);
    return 0;
}

static int stage_failure_cases(void)
{
    struct fake_bus bus;
    unsigned int generation, stage, i;
    for (generation = 3; generation <= 4; ++generation) {
        for (stage = 1; stage <= generation; ++stage) {
            initialize(&bus, generation);
            put_pci(&bus.functions[1], UP_CAP + 0x30u, 16, 0xa504u);
            bus.upstream_readonly = 1;
            bus.wrong_width = stage;
            CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
            CHECK(restored(&bus));
            CHECK(bus.protocol_error == 0);
            CHECK(bus.pci_writes == 0);
            CHECK(bus.trigger_count == stage + 1u);
            for (i = 0; i < stage; ++i)
                CHECK(bus.stages[i] == i + 1u);
            CHECK(bus.stages[stage] == 1);
            CHECK(bus.diagnostic_count[0] == 1);
            CHECK(((bus.diagnostic_expected[0] >> 16) & 0xfu) == stage);
            CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
            initialize(&bus, generation);
            put_pci(&bus.functions[1], UP_CAP + 0x30u, 16, 0xa504u);
            bus.upstream_readonly = 1;
            if (stage == 1) {
                bus.registers[STATUS] = (2u << 16) | (16u << 20) | 0x44u;
                bus.before[STATUS] = bus.registers[STATUS];
            }
            bus.stuck_stage = stage;
            CHECK(run(&bus) == CMP_PCIE_TIMEOUT);
            CHECK(restored(&bus));
            CHECK(bus.protocol_error == 0);
            CHECK(bus.pci_writes == 0);
            CHECK(bus.trigger_count == stage + (stage >= 3 ? 1u : 0u));
            for (i = 0; i < stage; ++i)
                CHECK(bus.stages[i] == i + 1u);
            if (stage >= 3)
                CHECK(bus.stages[stage] == 1);
            CHECK(bus.diagnostic_count[0] == 1);
            CHECK(((bus.diagnostic_expected[0] >> 16) & 0xfu) == stage);
            CHECK(bus.stall_count == 2000);
            CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
        }
    }
    return 0;
}

static int read_error_cases(void)
{
    struct fake_bus bus;
    unsigned int reads, failure;
    initialize(&bus, 4);
    CHECK(run(&bus) == CMP_PCIE_OK);
    reads = bus.reads;
    for (failure = 1; failure <= reads; ++failure) {
        initialize(&bus, 4);
        bus.fail_read = failure;
        CHECK(run(&bus) == CMP_PCIE_IO_ERROR);
        CHECK(restored(&bus));
        CHECK(bus.protocol_error == 0);
        CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
    }
    return 0;
}

static int timeout_cases(void)
{
    struct fake_bus bus;
    initialize(&bus, 3);
    bus.idle_busy = 501;
    CHECK(run(&bus) == CMP_PCIE_TIMEOUT);
    CHECK(bus.stall_count == 500);
    CHECK(bus.trigger_count == 0);
    CHECK(restored(&bus));
    CHECK(bus.diagnostic_count[0] == 1);
    CHECK(bus.diagnostic_offset[0] == addresses[CONFIG]);
    CHECK((bus.diagnostic_actual[0] & 0x1fu) == BIT(4));
    CHECK(bus.diagnostic_expected[0] == (bus.diagnostic_actual[0] & ~0x1fu));
    initialize(&bus, 3);
    bus.completion_delay = 2002;
    bus.no_link_change = 1;
    CHECK(run(&bus) == CMP_PCIE_TIMEOUT);
    CHECK(bus.stall_count == 2000);
    CHECK(restored(&bus));
    CHECK(bus.diagnostic_count[0] == 1);
    CHECK(bus.diagnostic_offset[0] == addresses[CONFIG]);
    CHECK((bus.diagnostic_actual[0] & 0x1fu) == (BIT(4) | 1u));
    CHECK(bus.diagnostic_expected[0] == (bus.diagnostic_actual[0] & ~0x1fu));
    initialize(&bus, 3);
    bus.no_link_change = 1;
    CHECK(run(&bus) == CMP_PCIE_TIMEOUT);
    CHECK(bus.stall_count == 2000);
    CHECK(restored(&bus));
    CHECK(bus.diagnostic_count[0] == 1);
    CHECK(bus.diagnostic_offset[0] == addresses[STATUS]);
    CHECK(bus.diagnostic_expected[0] == ((2u << 16) | (16u << 20) | 0x44u));
    CHECK(bus.diagnostic_actual[0] == bus.before[STATUS]);
    initialize(&bus, 3);
    bus.wrong_width = 1;
    CHECK(run(&bus) == CMP_PCIE_VERIFY_FAILED);
    CHECK(bus.trigger_count == 2 && bus.stages[1] == 1);
    CHECK(restored(&bus));
    CHECK(bus.diagnostic_count[0] == 1);
    CHECK(bus.diagnostic_offset[0] == addresses[STATUS]);
    CHECK(bus.diagnostic_expected[0] == ((1u << 16) | (16u << 20) | 0x44u));
    CHECK(bus.diagnostic_actual[0] == ((1u << 16) | (8u << 20) | 0x44u));
    CHECK(bus.diagnostic_count[1] == 0);
    initialize(&bus, 4);
    bus.wrong_width_forever = 1;
    CHECK(run(&bus) == CMP_PCIE_ROLLBACK_FAILED);
    CHECK(bus.registers[SAFE] == bus.before[SAFE]);
    CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
    CHECK(bus.diagnostic_count[0] == 1 && bus.diagnostic_count[1] == 1);
    CHECK(bus.diagnostic_offset[1] == addresses[STATUS]);
    CHECK(bus.diagnostic_expected[1] == ((1u << 16) | (16u << 20) | 0x44u));
    CHECK(bus.diagnostic_actual[1] == ((1u << 16) | (8u << 20) | 0x44u));
    initialize(&bus, 3);
    bus.wrong_width = 1;
    bus.retry_completion_delay = 2002;
    CHECK(run(&bus) == CMP_PCIE_ROLLBACK_FAILED);
    CHECK(bus.diagnostic_count[0] == 1 && bus.diagnostic_count[1] == 1);
    CHECK(bus.diagnostic_offset[1] == addresses[CONFIG]);
    CHECK((bus.diagnostic_actual[1] & 0x1fu) == (BIT(4) | 1u));
    CHECK(bus.diagnostic_expected[1] == (bus.diagnostic_actual[1] & ~0x1fu));
    CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
    initialize(&bus, 3);
    bus.wrong_width = 2;
    bus.retry_no_link_change = 1;
    CHECK(run(&bus) == CMP_PCIE_ROLLBACK_FAILED);
    CHECK(bus.diagnostic_count[0] == 1 && bus.diagnostic_count[1] == 1);
    CHECK(bus.diagnostic_offset[1] == addresses[STATUS]);
    CHECK(bus.diagnostic_expected[1] == ((1u << 16) | (16u << 20) | 0x44u));
    CHECK(bus.diagnostic_actual[1] == ((2u << 16) | (8u << 20) | 0x44u));
    CHECK(bus.stall_count <= CMP_PCIE_MAX_STALLS);
    return 0;
}

enum {
    SUB_PCI_ID, SUB_PCI_VALUE, SUB_PCI_ALIAS, SUB_PCI_DEBUG,
    SUB_BAR_ID, SUB_BAR_VALUE, SUB_BAR_ALIAS, SUB_BAR_DEBUG,
    SUB_COMMAND, SUB_HEADER, SUB_BOOT0, SUB_COUNT
};

struct subsystem_bus {
    uint32_t values[SUB_COUNT];
    uint32_t expected_value;
    unsigned int reads;
    unsigned int fail_read;
    unsigned int writes;
    unsigned int bad_writes;
    unsigned int write_failure;
    unsigned int corrupt;
};

static void subsystem_initialize(struct subsystem_bus *bus)
{
    *bus = (struct subsystem_bus){0};
    bus->values[SUB_PCI_ID] = bus->values[SUB_BAR_ID] = 0x208210de;
    bus->expected_value = 0x145010de;
    bus->values[SUB_PCI_VALUE] = bus->values[SUB_BAR_VALUE] = 0x155710de;
    bus->values[SUB_PCI_ALIAS] = bus->values[SUB_BAR_ALIAS] = 0x155710de;
    bus->values[SUB_PCI_DEBUG] = bus->values[SUB_BAR_DEBUG] = 0x00100000;
    bus->values[SUB_COMMAND] = 0x106;
    bus->values[SUB_BOOT0] = 0x170000a1;
    bus->corrupt = SUB_COUNT;
}

static int subsystem_read(struct subsystem_bus *bus, unsigned int index,
                           uint32_t *value)
{
    if (++bus->reads == bus->fail_read)
        return -1;
    if (index >= SUB_COUNT)
        return -1;
    *value = bus->values[index];
    return 0;
}

static int subsystem_pci_read(void *context, uint32_t offset,
                              unsigned int width, uint32_t *value)
{
    unsigned int index = SUB_COUNT;
    if (width == 32) {
        if (offset == 0) index = SUB_PCI_ID;
        if (offset == 0x2c) index = SUB_PCI_VALUE;
        if (offset == 0x40) index = SUB_PCI_ALIAS;
        if (offset == 0x70c) index = SUB_PCI_DEBUG;
    }
    if (offset == 4 && width == 16) index = SUB_COMMAND;
    if (offset == 0x0e && width == 8) index = SUB_HEADER;
    return subsystem_read(context, index, value);
}

static int subsystem_mmio_read(void *context, uint32_t offset, uint32_t *value)
{
    unsigned int index = SUB_COUNT;
    if (offset == 0x88000) index = SUB_BAR_ID;
    if (offset == 0x8802c) index = SUB_BAR_VALUE;
    if (offset == 0x88040) index = SUB_BAR_ALIAS;
    if (offset == 0x8870c) index = SUB_BAR_DEBUG;
    if (offset == 0) index = SUB_BOOT0;
    return subsystem_read(context, index, value);
}

static int subsystem_pci_write(void *context, uint32_t offset,
                               unsigned int width, uint32_t value)
{
    struct subsystem_bus *bus = context;
    ++bus->writes;
    if (offset != 0x40 || width != 32 || value != bus->expected_value ||
        bus->writes != 1 || (bus->values[SUB_PCI_DEBUG] & BIT(3))) {
        ++bus->bad_writes;
        return -1;
    }
    if (bus->write_failure == 1)
        return -1;
    if (bus->write_failure == 4)
        return 0;
    bus->values[SUB_PCI_VALUE] = bus->values[SUB_PCI_ALIAS] = value;
    bus->values[SUB_BAR_VALUE] = bus->values[SUB_BAR_ALIAS] = value;
    bus->values[SUB_PCI_DEBUG] |= BIT(3);
    bus->values[SUB_BAR_DEBUG] |= BIT(3);
    if (bus->corrupt < SUB_COUNT)
        bus->values[bus->corrupt] ^= 1;
    if (bus->write_failure == 3) {
        bus->values[SUB_PCI_DEBUG] &= ~BIT(3);
        bus->values[SUB_BAR_DEBUG] &= ~BIT(3);
    }
    if (bus->write_failure == 5)
        bus->values[SUB_PCI_ID] = bus->values[SUB_BAR_ID] = 0x20b010de;
    if (bus->write_failure == 6) {
        bus->values[SUB_PCI_DEBUG] ^= BIT(2);
        bus->values[SUB_BAR_DEBUG] ^= BIT(2);
    }
    return bus->write_failure == 2 ? -1 : 0;
}

static int subsystem_cases(void)
{
    struct subsystem_bus bus;
    cmp_recovery_io io = {
        { &bus, subsystem_mmio_read, 0, 0 },
        subsystem_pci_read, subsystem_pci_write, 0
    };
    unsigned int i;
    subsystem_initialize(&bus);
    CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_OK);
    CHECK(bus.writes == 1 && bus.bad_writes == 0);
    CHECK(bus.values[SUB_PCI_ID] == 0x208210de);
    CHECK(bus.values[SUB_COMMAND] == 0x106);
    CHECK(bus.values[SUB_PCI_VALUE] == 0x145010de);
    CHECK(bus.values[SUB_PCI_DEBUG] == 0x00100008);
    CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_OK);
    CHECK(bus.writes == 1);
    bus.writes = 0;
    CHECK(cmp_pcie_set_subsystem(&io, 0x1557) == CMP_PCIE_UNSUPPORTED);
    CHECK(bus.writes == 0);
    subsystem_initialize(&bus);
    CHECK(cmp_pcie_set_subsystem(0, 0x1450) == CMP_PCIE_UNSUPPORTED);
    CHECK(cmp_pcie_set_subsystem(&io, 0) == CMP_PCIE_UNSUPPORTED);
    bus.expected_value = 0xffff10de;
    CHECK(cmp_pcie_set_subsystem(&io, 0xffff) == CMP_PCIE_OK);
    subsystem_initialize(&bus);
    CHECK(cmp_pcie_set_subsystem(&io, 0x10000) == CMP_PCIE_UNSUPPORTED);
    io.mmio.read = 0;
    CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_UNSUPPORTED);
    io.mmio.read = subsystem_mmio_read;
    io.pci_read = 0;
    CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_UNSUPPORTED);
    io.pci_read = subsystem_pci_read;
    io.pci_write = 0;
    CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_UNSUPPORTED);
    io.pci_write = subsystem_pci_write;
    CHECK(bus.writes == 0);
    for (i = 0; i < SUB_COUNT; ++i) {
        subsystem_initialize(&bus);
        bus.values[i] ^= i == SUB_COMMAND ? BIT(1) :
                         i == SUB_BOOT0 ? BIT(20) : 1;
        CHECK(cmp_pcie_set_subsystem(&io, 0x1450) != CMP_PCIE_OK);
        CHECK(bus.writes == 0);
    }
    subsystem_initialize(&bus);
    bus.values[SUB_PCI_ID] = bus.values[SUB_BAR_ID] = 0x20821234;
    CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_UNSUPPORTED);
    CHECK(bus.writes == 0);
    subsystem_initialize(&bus);
    bus.values[SUB_PCI_VALUE] = bus.values[SUB_PCI_ALIAS] = 0x15571234;
    bus.values[SUB_BAR_VALUE] = bus.values[SUB_BAR_ALIAS] = 0x15571234;
    CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_UNSUPPORTED);
    CHECK(bus.writes == 0);
    subsystem_initialize(&bus);
    bus.values[SUB_PCI_ALIAS] = bus.values[SUB_BAR_ALIAS] = 0x145010de;
    CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_VERIFY_FAILED);
    CHECK(bus.writes == 0);
    for (i = 1; i <= SUB_COUNT; ++i) {
        subsystem_initialize(&bus);
        bus.fail_read = i;
        CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_IO_ERROR);
        CHECK(bus.writes == 0);
        subsystem_initialize(&bus);
        bus.fail_read = SUB_COUNT + i;
        CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_COMMIT_UNVERIFIED);
        CHECK(bus.writes == 1 && bus.bad_writes == 0);
    }
    for (i = 0; i < SUB_COUNT; ++i) {
        subsystem_initialize(&bus);
        bus.corrupt = i;
        CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_COMMIT_UNVERIFIED);
        CHECK(bus.writes == 1 && bus.bad_writes == 0);
    }
    for (i = 1; i <= 6; ++i) {
        subsystem_initialize(&bus);
        bus.write_failure = i;
        CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_COMMIT_UNVERIFIED);
        CHECK(bus.writes == 1 && bus.bad_writes == 0);
    }
    subsystem_initialize(&bus);
    bus.values[SUB_PCI_ID] = bus.values[SUB_BAR_ID] = 0x20b010de;
    CHECK(cmp_pcie_set_subsystem(&io, 0x1450) == CMP_PCIE_OK);
    CHECK(bus.values[SUB_PCI_ID] == 0x20b010de && bus.writes == 1);
    subsystem_initialize(&bus);
    bus.values[SUB_PCI_ID] = bus.values[SUB_BAR_ID] = 0x20f110de;
    bus.expected_value = 0x145f10de;
    CHECK(cmp_pcie_set_subsystem(&io, 0x145f) == CMP_PCIE_OK);
    CHECK(bus.values[SUB_PCI_ID] == 0x20f110de && bus.writes == 1);
    CHECK(bus.values[SUB_PCI_VALUE] == 0x145f10de &&
          bus.values[SUB_PCI_ALIAS] == 0x145f10de &&
          bus.values[SUB_BAR_VALUE] == 0x145f10de &&
          bus.values[SUB_BAR_ALIAS] == 0x145f10de && !bus.bad_writes);
    return 0;
}

int main(void)
{
    int result = success_cases();
    if (result == 0)
        result = gen3_preparation_cases();
    if (result == 0)
        result = native_tls_status_cases();
    if (result == 0)
        result = upstream_tls_cases();
    if (result == 0)
        result = rejection_cases();
    if (result == 0)
        result = rollback_cases();
    if (result == 0)
        result = stage_failure_cases();
    if (result == 0)
        result = read_error_cases();
    if (result == 0)
        result = timeout_cases();
    if (result == 0)
        result = subsystem_cases();
    return result;
}
