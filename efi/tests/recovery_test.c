#include "recovery.h"

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)
#define EN_SW_OVERRIDE 0x00820040u
#define DISABLE_SW_OVERRIDE 0x00820084u
#define GFW_STATUS 0x00118234u
#define PCIE 0x78u
#define COMMAND_MASK 0x0547u
#define DEVICE_CONTROL_MASK 0x7dffu
#define DEVICE_CONTROL2_MASK 0x741fu

struct write_event {
    uint32_t offset;
    uint32_t value;
    unsigned int width;
    int mmio;
};

struct fake_gpu {
    unsigned int keep_enable;
    uint8_t pci[256];
    uint8_t before[256];
    uint32_t enable;
    uint32_t disabled;
    uint32_t gfw;
    uint32_t now;
    uint32_t reset_time;
    uint32_t quiet_until;
    uint32_t pending_until;
    uint32_t vendor_delay;
    uint32_t gfw_delay;
    unsigned int reads;
    unsigned int writes;
    unsigned int pci_reads;
    unsigned int mmio_writes;
    unsigned int first_write_reads;
    unsigned int fail_read;
    unsigned int fail_write;
    unsigned int fail_write2;
    unsigned int drop_write;
    unsigned int corrupt_after_write;
    unsigned int traces;
    unsigned int rollback_traces;
    unsigned int stalls;
    unsigned int trigger_attempts;
    unsigned int gfw_reads;
    int fail_applies;
    int corrupted;
    int pending_forever;
    int absent_forever;
    int gfw_forever;
    int flr;
    int invalid_access;
    struct write_event events[64];
};

static uint32_t get_config(const uint8_t *bytes, uint32_t offset,
                           unsigned int width)
{
    unsigned int index;
    uint32_t value = 0;
    for (index = 0; index < width / 8; ++index)
        value |= (uint32_t)bytes[offset + index] << (index * 8);
    return value;
}

static void put_config(uint8_t *bytes, uint32_t offset, unsigned int width,
                       uint32_t value)
{
    unsigned int index;
    for (index = 0; index < width / 8; ++index)
        bytes[offset + index] = (uint8_t)(value >> (index * 8));
}

static uint32_t writable_mask(uint32_t offset, unsigned int width)
{
    if (offset == 4 && width == 16)
        return COMMAND_MASK;
    if (offset == 0x0cu && width == 16)
        return 0xffu;
    if (offset == 0x10u && width == 32)
        return 0xfffffff0u;
    if ((offset == 0x14u || offset == 0x1cu) && width == 32)
        return 0xfffffff0u;
    if ((offset == 0x18u || offset == 0x20u) && width == 32)
        return UINT32_MAX;
    if (offset == 0x24u && width == 32)
        return 0xfffffffcu;
    if (offset == 0x30u && width == 32)
        return 0xfffff801u;
    if (offset == 0x3cu && width == 8)
        return 0xffu;
    if (offset == PCIE + 8u && width == 16)
        return DEVICE_CONTROL_MASK;
    if (offset == PCIE + 0x28u && width == 16)
        return DEVICE_CONTROL2_MASK;
    return 0;
}

static void initialize(struct fake_gpu *gpu)
{
    unsigned int index;
    *gpu = (struct fake_gpu){0};
    gpu->enable = 0xa5u;
    gpu->disabled = 0x40u;
    gpu->gfw = 0x12340001u;
    put_config(gpu->pci, 0, 32, 0x20c210deu);
    put_config(gpu->pci, 4, 16, COMMAND_MASK);
    put_config(gpu->pci, 6, 16, 0xf910u);
    put_config(gpu->pci, 0x0c, 16, 0x40u);
    put_config(gpu->pci, 0x0e, 8, 0x80u);
    put_config(gpu->pci, 0x0f, 8, 0x5au);
    put_config(gpu->pci, 0x10, 32, 0xc0000000u);
    put_config(gpu->pci, 0x14, 32, 0x0000000cu);
    put_config(gpu->pci, 0x18, 32, 0x80u);
    put_config(gpu->pci, 0x1c, 32, 0x1000000cu);
    put_config(gpu->pci, 0x20, 32, 0x90u);
    put_config(gpu->pci, 0x24, 32, 0xc001u);
    put_config(gpu->pci, 0x30, 32, 0xd8000051u);
    put_config(gpu->pci, 0x34, 8, 0x40u);
    put_config(gpu->pci, 0x3c, 8, 0x0bu);
    put_config(gpu->pci, 0x3d, 8, 0x01u);
    put_config(gpu->pci, 0x40, 16, 0x6001u);
    put_config(gpu->pci, 0x60, 16, 0x7805u);
    put_config(gpu->pci, 0x62, 16, 0x80u);
    put_config(gpu->pci, PCIE, 16, 0xb010u);
    put_config(gpu->pci, PCIE + 2, 16, 2u);
    put_config(gpu->pci, PCIE + 4, 32, 1u << 28);
    put_config(gpu->pci, PCIE + 8, 16, 0x29b3u);
    put_config(gpu->pci, PCIE + 10, 16, 0x1fu);
    put_config(gpu->pci, PCIE + 0x28, 16, 0x5416u);
    put_config(gpu->pci, PCIE + 0x2a, 16, 0x1357u);
    put_config(gpu->pci, 0xb0, 16, 0x0011u);
    for (index = 0; index < 256; ++index)
        gpu->before[index] = gpu->pci[index];
}

static int read_fault(struct fake_gpu *gpu)
{
    ++gpu->reads;
    return gpu->reads == gpu->fail_read;
}

static int record_write(struct fake_gpu *gpu, uint32_t offset,
                        unsigned int width, uint32_t value, int mmio)
{
    if (gpu->writes == 0)
        gpu->first_write_reads = gpu->reads;
    if (gpu->writes >= 64) {
        gpu->invalid_access = 1;
        return 1;
    }
    gpu->events[gpu->writes] = (struct write_event){offset, value, width, mmio};
    ++gpu->writes;
    return gpu->writes == gpu->fail_write || gpu->writes == gpu->fail_write2;
}

static void corrupt_read(struct fake_gpu *gpu, uint32_t offset,
                         unsigned int width, int mmio, uint32_t *value)
{
    uint32_t mask;
    const struct write_event *last;
    if (gpu->writes == 0 || gpu->corrupted ||
        gpu->writes != gpu->corrupt_after_write)
        return;
    last = &gpu->events[gpu->writes - 1];
    if (last->offset != offset || last->mmio != mmio)
        return;
    mask = mmio ? 1u : writable_mask(offset, width);
    *value ^= mask & (0u - mask);
    gpu->corrupted = 1;
}

static int fake_mmio_read(void *context, uint32_t offset, uint32_t *value)
{
    struct fake_gpu *gpu = context;
    if (read_fault(gpu))
        return -1;
    if (offset == EN_SW_OVERRIDE) {
        *value = gpu->enable;
    } else if (offset == DISABLE_SW_OVERRIDE) {
        *value = gpu->disabled;
    } else if (offset == GFW_STATUS) {
        ++gpu->gfw_reads;
        *value = gpu->gfw;
        if (gpu->flr && (gpu->enable & 1u) == 0 && !gpu->gfw_forever &&
            gpu->now - gpu->reset_time >= gpu->gfw_delay)
            *value = 0x123400ffu;
        if (gpu->flr && get_config(gpu->pci, 4, 16) !=
            get_config(gpu->before, 4, 16))
            gpu->invalid_access = 1;
    } else {
        gpu->invalid_access = 1;
        return -1;
    }
    corrupt_read(gpu, offset, 32, 1, value);
    return 0;
}

static int fake_mmio_write(void *context, uint32_t offset, uint32_t value)
{
    struct fake_gpu *gpu = context;
    int fail = record_write(gpu, offset, 32, value, 1);
    ++gpu->mmio_writes;
    if (offset != EN_SW_OVERRIDE || gpu->trigger_attempts != 0) {
        gpu->invalid_access = 1;
        return -1;
    }
    if (gpu->writes != gpu->drop_write && (!fail || gpu->fail_applies)) {
        if (fail && gpu->fail_applies == 2)
            gpu->enable = (gpu->enable & ~1u) | (value & 1u);
        else
            gpu->enable = value;
    }
    return fail ? -1 : 0;
}

static int fake_pci_read(void *context, uint32_t offset, unsigned int width,
                         uint32_t *value)
{
    struct fake_gpu *gpu = context;
    ++gpu->pci_reads;
    if (gpu->now < gpu->quiet_until ||
        (width != 8 && width != 16 && width != 32) ||
        offset + width / 8 > 256 || offset % (width / 8) != 0) {
        gpu->invalid_access = 1;
        return -1;
    }
    if (read_fault(gpu))
        return -1;
    *value = get_config(gpu->pci, offset, width);
    if (offset == PCIE + 10 && width == 16 &&
        (gpu->pending_forever || gpu->now < gpu->pending_until))
        *value |= 0x20u;
    if (offset == 0 && width == 16 && gpu->trigger_attempts != 0 &&
        (gpu->absent_forever ||
         gpu->now - gpu->reset_time < 100000u + gpu->vendor_delay))
        *value = 0xffffu;
    corrupt_read(gpu, offset, width, 0, value);
    return 0;
}

static void reset_config(struct fake_gpu *gpu)
{
    static const uint32_t offsets[] = {
        4, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x30,
        0x3c, PCIE + 8, PCIE + 0x28
    };
    unsigned int index;
    for (index = 0; index < sizeof(offsets) / sizeof(offsets[0]); ++index) {
        uint32_t offset = offsets[index];
        unsigned int width = offset == 0x3c ? 8 :
            (offset >= 0x10 && offset <= 0x30 ? 32 : 16);
        uint32_t mask = writable_mask(offset, width);
        if (offset == PCIE + 0x28 && (gpu->pci[PCIE + 2] & 0xfu) < 2)
            continue;
        put_config(gpu->pci, offset, width,
                   get_config(gpu->pci, offset, width) & ~mask);
    }
}

static int fake_pci_write(void *context, uint32_t offset, unsigned int width,
                          uint32_t value)
{
    struct fake_gpu *gpu = context;
    uint32_t mask = writable_mask(offset, width);
    int fail = record_write(gpu, offset, width, value, 0);
    int trigger = offset == PCIE + 8 && (value & 0x8000u) != 0;
    if (mask == 0 || gpu->now < gpu->quiet_until ||
        (value & ~(mask | (trigger ? 0x8000u : 0u))) != 0) {
        gpu->invalid_access = 1;
        return -1;
    }
    if (trigger) {
        ++gpu->trigger_attempts;
        gpu->reset_time = gpu->now;
        gpu->quiet_until = gpu->now + 100000u;
        if ((gpu->enable & 1u) != gpu->keep_enable || (get_config(gpu->pci, 4, 16) & 4u) != 0)
            gpu->invalid_access = 1;
    }
    if (gpu->writes != gpu->drop_write && (!fail || gpu->fail_applies)) {
        if (trigger) {
            gpu->flr = 1;
            reset_config(gpu);
        } else {
            if (fail && gpu->fail_applies == 2)
                mask &= 0xffu;
            put_config(gpu->pci, offset, width,
                       (get_config(gpu->pci, offset, width) & ~mask) | (value & mask));
        }
    }
    return fail ? -1 : 0;
}

static void fake_stall(void *context, uint32_t microseconds)
{
    struct fake_gpu *gpu = context;
    if (microseconds != 1000 && microseconds != 10000 &&
        microseconds != 20000 && microseconds != 100000)
        gpu->invalid_access = 1;
    gpu->now += microseconds;
    ++gpu->stalls;
    if (gpu->now > 3200000u || gpu->stalls > 301)
        gpu->invalid_access = 1;
}

static void fake_trace(void *context, uint32_t offset, uint32_t expected,
                       uint32_t actual, int rollback)
{
    struct fake_gpu *gpu = context;
    (void)expected;
    (void)actual;
    if (offset != EN_SW_OVERRIDE)
        gpu->invalid_access = 1;
    ++gpu->traces;
    if (rollback)
        ++gpu->rollback_traces;
}

static cmp_recovery_io interface(struct fake_gpu *gpu)
{
    cmp_recovery_io io = {
        {gpu, fake_mmio_read, fake_mmio_write, fake_trace},
        fake_pci_read, fake_pci_write, fake_stall
    };
    return io;
}

static int unchanged(const struct fake_gpu *gpu)
{
    unsigned int index;
    for (index = 0; index < 256; ++index)
        if (gpu->pci[index] != gpu->before[index])
            return 0;
    return 1;
}

static int run(struct fake_gpu *gpu)
{
    cmp_recovery_io io = interface(gpu);
    return cmp_recover_gpu(&io);
}

static int test_noop_and_gating(void)
{
    struct fake_gpu gpu;
    unsigned int index;
    static const uint32_t invalid[] = {UINT32_MAX, 0xbadf00ffu, 0xbadf0001u};
    initialize(&gpu);
    gpu.gfw = 0x125600ffu;
    CHECK(run(&gpu) == CMP_RECOVERY_OK);
    CHECK(gpu.writes == 0 && gpu.pci_reads == 0 && gpu.stalls == 0);
    for (index = 0; index < sizeof(invalid) / sizeof(invalid[0]); ++index) {
        initialize(&gpu);
        gpu.gfw = invalid[index];
        CHECK(run(&gpu) == CMP_RECOVERY_IO_ERROR);
        CHECK(gpu.writes == 0 && gpu.pci_reads == 0);
    }
    initialize(&gpu);
    gpu.enable &= ~1u;
    CHECK(run(&gpu) == CMP_RECOVERY_UNSUPPORTED && gpu.writes == 0);
    initialize(&gpu);
    gpu.disabled |= 1u;
    CHECK(run(&gpu) == CMP_RECOVERY_UNSUPPORTED && gpu.writes == 0);
    initialize(&gpu);
    gpu.enable = 0xbadf0001u;
    CHECK(run(&gpu) == CMP_RECOVERY_IO_ERROR && gpu.writes == 0);
    initialize(&gpu);
    gpu.disabled = UINT32_MAX;
    CHECK(run(&gpu) == CMP_RECOVERY_IO_ERROR && gpu.writes == 0);
    CHECK(cmp_recover_gpu(NULL) == CMP_RECOVERY_UNSUPPORTED);
    return 0;
}

static int test_rejected_capabilities(void)
{
    struct fake_gpu gpu;
    unsigned int index;
    static const struct {
        uint32_t offset;
        unsigned int width;
        uint32_t value;
    } cases[] = {
        {6, 16, 0}, {0x0e, 8, 1}, {0x34, 8, 0}, {0x34, 8, 0x3c},
        {0x34, 8, 0x41}, {0x34, 8, 0xff}, {0x41, 8, 0x40},
        {0x61, 8, 0x40}, {0x61, 8, 0x60}, {PCIE + 1, 8, PCIE + 8},
        {PCIE + 2, 16, 0}, {PCIE + 2, 16, 0x42},
        {PCIE + 4, 32, 0}, {PCIE + 4, 32, UINT32_MAX},
        {PCIE + 8, 16, 0x8000}, {0x62, 16, 0x81}, {0xb2, 16, 0x8000},
        {0x10, 32, 6}, {0x24, 32, 4}
    };
    for (index = 0; index < sizeof(cases) / sizeof(cases[0]); ++index) {
        initialize(&gpu);
        put_config(gpu.pci, cases[index].offset, cases[index].width, cases[index].value);
        CHECK(run(&gpu) == CMP_RECOVERY_UNSUPPORTED);
        CHECK(gpu.writes == 0 && gpu.stalls == 0 && !gpu.invalid_access);
    }
    initialize(&gpu);
    put_config(gpu.pci, 0xb0, 16, 0x0010);
    put_config(gpu.pci, 0xb2, 16, 2);
    CHECK(run(&gpu) == CMP_RECOVERY_UNSUPPORTED && gpu.writes == 0);
    initialize(&gpu);
    put_config(gpu.pci, 0x34, 8, 0xe0);
    put_config(gpu.pci, 0xe0, 16, 0x10);
    put_config(gpu.pci, 0xe2, 16, 2);
    CHECK(run(&gpu) == CMP_RECOVERY_UNSUPPORTED && gpu.writes == 0);
    initialize(&gpu);
    put_config(gpu.pci, 0x34, 8, 0xfc);
    put_config(gpu.pci, 0xfc, 16, 5);
    CHECK(run(&gpu) == CMP_RECOVERY_UNSUPPORTED && gpu.writes == 0);
    initialize(&gpu);
    put_config(gpu.pci, 0x34, 8, 0xf8);
    put_config(gpu.pci, 0xf8, 16, 0x11);
    CHECK(run(&gpu) == CMP_RECOVERY_UNSUPPORTED && gpu.writes == 0);
    initialize(&gpu);
    put_config(gpu.pci, 0x34, 8, 0x80);
    put_config(gpu.pci, 0x80, 16, 0x7801);
    CHECK(run(&gpu) == CMP_RECOVERY_UNSUPPORTED && gpu.writes == 0);
    initialize(&gpu);
    for (index = 0x40; index <= 0xfc; index += 4)
        put_config(gpu.pci, index, 16, index == 0xfc ? 1 : ((index + 4) << 8) | 1);
    CHECK(run(&gpu) == CMP_RECOVERY_UNSUPPORTED && gpu.writes == 0);
    CHECK(gpu.pci_reads <= 51 && !gpu.invalid_access);
    return 0;
}

static int test_success(void)
{
    struct fake_gpu gpu;
    const struct write_event *last;
    initialize(&gpu);
    gpu.pending_until = 3000;
    gpu.vendor_delay = 20000;
    gpu.gfw_delay = 180000;
    CHECK(run(&gpu) == CMP_RECOVERY_OK);
    CHECK(gpu.enable == 0xa4 && gpu.flr && gpu.trigger_attempts == 1);
    CHECK(gpu.writes == 15 && gpu.mmio_writes == 1 && gpu.traces == 1);
    CHECK(gpu.rollback_traces == 0 && gpu.now == 183000);
    CHECK(unchanged(&gpu) && !gpu.invalid_access);
    CHECK(gpu.events[0].mmio && gpu.events[0].offset == EN_SW_OVERRIDE);
    CHECK(gpu.events[1].offset == 4 && gpu.events[1].value == (COMMAND_MASK & ~4u));
    CHECK(gpu.events[2].offset == PCIE + 8 && (gpu.events[2].value & 0x8000u));
    CHECK(gpu.events[3].offset == 0x10 && gpu.events[8].offset == 0x24);
    CHECK(gpu.events[9].offset == 0x30 && gpu.events[10].offset == 0x0c);
    CHECK(gpu.events[11].offset == 0x3c && gpu.events[11].width == 8);
    CHECK(gpu.events[12].offset == PCIE + 8 && !(gpu.events[12].value & 0x8000u));
    CHECK(gpu.events[13].offset == PCIE + 0x28);
    last = &gpu.events[gpu.writes - 1];
    CHECK(last->offset == 4 && last->width == 16 && last->value == COMMAND_MASK);
    initialize(&gpu);
    gpu.pci[PCIE + 2] = gpu.before[PCIE + 2] = 1;
    CHECK(run(&gpu) == CMP_RECOVERY_OK);
    CHECK(gpu.writes == 14 && unchanged(&gpu) && !gpu.invalid_access);
    initialize(&gpu);
    gpu.pci[0x62] = gpu.before[0x62] = 0;
    gpu.pci[0x63] = gpu.before[0x63] = 1;
    CHECK(run(&gpu) == CMP_RECOVERY_OK);
    CHECK(unchanged(&gpu) && !gpu.invalid_access);
    return 0;
}

static int test_reset_keeps_override(void)
{
    struct fake_gpu gpu;
    cmp_recovery_io io = interface(&gpu);
    unsigned int enabled, fault;
    for (enabled = 0; enabled < 2; ++enabled) {
        initialize(&gpu);
        gpu.gfw = 0x123400ffu;
        gpu.keep_enable = enabled;
        gpu.enable = 0xa4u | enabled;
        CHECK(cmp_reset_gpu(&io) == CMP_RECOVERY_OK);
        CHECK(gpu.enable == (0xa4u | enabled) && gpu.flr && gpu.trigger_attempts == 1);
        CHECK(!gpu.mmio_writes && unchanged(&gpu) && !gpu.invalid_access);
    }
    for (fault = 1; fault <= 14; ++fault) {
        initialize(&gpu);
        gpu.gfw = 0x123400ffu;
        gpu.keep_enable = 1;
        gpu.fail_write = fault;
        CHECK(cmp_reset_gpu(&io) != CMP_RECOVERY_OK);
        CHECK(!gpu.mmio_writes && (gpu.enable & 1u));
    }
    CHECK(cmp_reset_gpu(NULL) == CMP_RECOVERY_UNSUPPORTED);
    return 0;
}

static int test_write_failures(void)
{
    struct fake_gpu gpu;
    unsigned int write, mode;
    for (write = 1; write <= 15; ++write) {
        for (mode = 0; mode <= 2; ++mode) {
            int result;
            initialize(&gpu);
            gpu.fail_write = write;
            gpu.fail_applies = (int)mode;
            result = run(&gpu);
            CHECK(result == (write >= 4 ? CMP_RECOVERY_RESTORE_FAILED : CMP_RECOVERY_IO_ERROR));
            CHECK(!gpu.invalid_access && gpu.now <= 100000);
            if (write <= 2) {
                CHECK(gpu.enable == 0xa5 && gpu.trigger_attempts == 0);
                CHECK(unchanged(&gpu) && gpu.rollback_traces == 1);
            } else {
                CHECK(gpu.enable == 0xa4 && gpu.trigger_attempts == 1);
                CHECK(gpu.rollback_traces == 0);
                if (write < 15 && write >= 4)
                    CHECK((get_config(gpu.pci, 4, 16) & 7u) == 0);
                if (write == 3)
                    CHECK(unchanged(&gpu) && gpu.now == 100000);
            }
        }
    }
    initialize(&gpu);
    gpu.fail_write = 1;
    gpu.fail_write2 = 2;
    CHECK(run(&gpu) == CMP_RECOVERY_RESTORE_FAILED);
    CHECK(!gpu.invalid_access);
    initialize(&gpu);
    gpu.fail_write = 2;
    gpu.fail_write2 = 3;
    CHECK(run(&gpu) == CMP_RECOVERY_RESTORE_FAILED);
    CHECK(!gpu.invalid_access);
    initialize(&gpu);
    gpu.fail_write = 2;
    gpu.fail_write2 = 4;
    CHECK(run(&gpu) == CMP_RECOVERY_RESTORE_FAILED);
    CHECK(!gpu.invalid_access);
    return 0;
}

static int test_verification_failures(void)
{
    struct fake_gpu gpu;
    unsigned int write;
    for (write = 1; write <= 15; ++write) {
        if (write == 3)
            continue;
        initialize(&gpu);
        gpu.corrupt_after_write = write;
        CHECK(run(&gpu) == (write < 3 ? CMP_RECOVERY_IO_ERROR : CMP_RECOVERY_RESTORE_FAILED));
        CHECK(gpu.corrupted && !gpu.invalid_access);
        CHECK(gpu.enable == (write < 3 ? 0xa5u : 0xa4u));
    }
    initialize(&gpu);
    gpu.drop_write = 1;
    CHECK(run(&gpu) == CMP_RECOVERY_IO_ERROR && gpu.enable == 0xa5);
    CHECK(gpu.trigger_attempts == 0 && unchanged(&gpu));
    initialize(&gpu);
    gpu.drop_write = 2;
    CHECK(run(&gpu) == CMP_RECOVERY_IO_ERROR && gpu.enable == 0xa5);
    CHECK(gpu.trigger_attempts == 0 && unchanged(&gpu));
    initialize(&gpu);
    gpu.drop_write = 4;
    CHECK(run(&gpu) == CMP_RECOVERY_RESTORE_FAILED);
    CHECK((get_config(gpu.pci, 4, 16) & 7u) == 0 && !gpu.invalid_access);
    initialize(&gpu);
    gpu.fail_write = 1;
    gpu.fail_applies = 2;
    gpu.drop_write = 2;
    CHECK(run(&gpu) == CMP_RECOVERY_RESTORE_FAILED && gpu.enable == 0xa4);
    CHECK(gpu.trigger_attempts == 0 && !gpu.invalid_access);
    return 0;
}

static int test_read_failures(void)
{
    struct fake_gpu gpu;
    unsigned int read, planning_reads, all_reads;
    initialize(&gpu);
    CHECK(run(&gpu) == CMP_RECOVERY_OK);
    planning_reads = gpu.first_write_reads;
    all_reads = gpu.reads;
    for (read = 1; read <= all_reads; ++read) {
        initialize(&gpu);
        gpu.fail_read = read;
        CHECK(run(&gpu) < 0);
        CHECK(!gpu.invalid_access && gpu.now <= 100000);
        if (read <= planning_reads)
            CHECK(gpu.writes == 0 && unchanged(&gpu));
        else if (gpu.trigger_attempts == 0)
            CHECK(gpu.enable == 0xa5 && unchanged(&gpu));
        else
            CHECK(gpu.enable == 0xa4 && gpu.rollback_traces == 0);
    }
    return 0;
}

static int test_timeouts_and_boundaries(void)
{
    struct fake_gpu gpu;
    initialize(&gpu);
    gpu.pending_forever = 1;
    CHECK(run(&gpu) == CMP_RECOVERY_TIMEOUT);
    CHECK(gpu.now == 100000 && gpu.trigger_attempts == 0);
    CHECK(gpu.enable == 0xa5 && unchanged(&gpu) && !gpu.invalid_access);
    initialize(&gpu);
    gpu.absent_forever = 1;
    CHECK(run(&gpu) == CMP_RECOVERY_TIMEOUT);
    CHECK(gpu.now == 1100000 && gpu.writes == 3 && gpu.enable == 0xa4);
    CHECK(!gpu.invalid_access && gpu.gfw_reads == 1);
    initialize(&gpu);
    gpu.gfw_forever = 1;
    CHECK(run(&gpu) == CMP_RECOVERY_TIMEOUT);
    CHECK(gpu.now == 2100000 && gpu.gfw_reads == 102);
    CHECK(gpu.enable == 0xa4 && unchanged(&gpu) && !gpu.invalid_access);
    initialize(&gpu);
    gpu.pending_until = 100000;
    gpu.vendor_delay = 1000000;
    gpu.gfw_delay = 3100000;
    CHECK(run(&gpu) == CMP_RECOVERY_OK);
    CHECK(gpu.now == 3200000 && gpu.stalls == 301);
    CHECK(unchanged(&gpu) && !gpu.invalid_access);
    return 0;
}

int main(void)
{
    int result;
    result = test_noop_and_gating();
    if (result != 0)
        return result;
    result = test_rejected_capabilities();
    if (result != 0)
        return result;
    result = test_success();
    if (result != 0)
        return result;
    result = test_reset_keeps_override();
    if (result != 0)
        return result;
    result = test_write_failures();
    if (result != 0)
        return result;
    result = test_verification_failures();
    if (result != 0)
        return result;
    result = test_read_failures();
    if (result != 0)
        return result;
    return test_timeouts_and_boundaries();
}
