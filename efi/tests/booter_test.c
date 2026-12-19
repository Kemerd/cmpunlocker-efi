#include "booter.h"

#include <stdio.h>
#include <string.h>

#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); return __LINE__; } } while (0)
#define SEC2 0x00840000u
#define EMPTY_WPR 0x1ffffe00u
#define META 0x10000u
#define RADIX 0x11000u
#define BL 0x15000u
#define IMAGE_CODE 0x8700u
#define IMAGE_DATA 0x6400u
#define GUARD 32u
#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

extern const uint8_t cmp_booter_image[0xeb00];

struct step { uint32_t address, value; };

static const struct step steps[] = {
    {0x001fa7ccu, 0xfffff0ffu}, {0x009a0148u, 0xffffffffu},
    {0x001fa7c4u, 0xffffffffu}, {0x00823804u, 0xffffffffu},
    {0x00088ff4u, 0xffffffffu}, {0x00088ab4u, 0xffffffffu},
    {0x00088ff8u, 0xffffffffu}, {0x00823b00u, 0xffffffffu},
    {0x008200fcu, 0xffffffffu}, {0x008200d8u, 0xffffffffu},
    {0x008200dcu, 0xffffffffu}, {0x001200a0u, 0xffffffffu},
    {0x001200a4u, 0xffffffffu}, {0x0000c840u, 0xffffffffu},
    {0x0000c848u, 0xffffffffu}, {0x009a0168u, 0xffffffffu},
    {0x009a3c7cu, 0xffffffffu}, {0x00903c7cu, 0xffffffffu},
    {0x0008e1b0u, 0xffffffffu}, {0x0008e1b4u, 0xffffffffu},
    {0x0008e1b8u, 0xffffffffu}, {0x0008e1bcu, 0xffffffffu},
    {0x00088fe8u, 0xffffffffu}, {0x00088fecu, 0xffffffffu},
    {0x00088ff0u, 0xffffffffu}, {0x008200d0u, 0xffffffffu},
    {0x008200d4u, 0xffffffffu}, {0x008200e0u, 0xffffffffu},
    {0x008200e4u, 0xffffffffu}, {0x008200e8u, 0xffffffffu},
    {0x008200ecu, 0xffffffffu}, {0x008200f0u, 0xffffffffu},
    {0x008200f4u, 0xffffffffu},
    {0x001fa81cu, EMPTY_WPR}, {0x001fa820u, 0}, {0x001fa828u, 0}
};
#define PLMS (COUNT(steps) - 3u)

enum completion { HALTED, CPU_TIMEOUT, CPU_STOPPED, CPU_ALL_ONES, CPU_READ_FAIL,
                  BAD_MAILBOX, BAD_TARGET, BAD_WPR, BAD_RESET_PLM, LOST_GPU };
enum allocation { ALLOC_OK, ALLOC_FAIL, ALLOC_PARTIAL, ALLOC_NULL,
                  ALLOC_SHORT, ALLOC_UNALIGNED, ALLOC_OVERFLOW };

struct fake_gpu {
    uint8_t guarded[CMP_BOOTER_ARENA_SIZE + 2u * GUARD];
    uint8_t flushed[CMP_BOOTER_ARENA_SIZE];
    uint8_t expected[CMP_BOOTER_ARENA_SIZE];
    uint32_t sec2[0x1300 / 4];
    const struct step *recipe;
    size_t recipe_count;
    uint32_t values[COUNT(steps)];
    unsigned int completion_after_start, poison_after_start;
    uint32_t boot, gfw, gsp, wpr2_lo, mailbox_result;
    uint32_t permissions[2];
    uint32_t permission_fault_address;
    unsigned int permission_writes, ignore_permission, corrupt_permission, permission_read_fail;
    uint64_t dma_address;
    uint16_t device;
    uint32_t range;
    unsigned int reads, writes, allocations, flushes, releases, starts;
    unsigned int stalls, traces, protocol_error, next_step;
    unsigned int dma_reads;
    unsigned int reset_stage, imem, dmem, tags, imem_controls, dmem_controls, launch_stage;
    unsigned int signature_words, reset_reads, ready_reads, fuse_reads;
    unsigned int reset_delay, ready_delay, fuse_delay, cpu_delay, cpu_reads;
    unsigned int flush_fail, release_fail, fail_write_occurrence;
    unsigned int start_write_fail;
    unsigned int write_matches, fail_read_after_start;
    uint32_t fail_read_offset, fail_write_offset, poison_offset, poison;
    enum completion completion;
    enum allocation allocation;
    int live, running, dma_owned, extended_start, irq_active, reset_busy, ready_busy;
};

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t get64(const uint8_t *p)
{
    return get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void put32(uint8_t *p, size_t offset, uint32_t value)
{
    unsigned int i;
    for (i = 0; i < 4; ++i) p[offset + i] = (uint8_t)(value >> (i * 8));
}

static void put64(uint8_t *p, size_t offset, uint64_t value)
{
    put32(p, offset, (uint32_t)value);
    put32(p, offset + 4, (uint32_t)(value >> 32));
}

static void expect(struct fake_gpu *gpu, int condition)
{
    if (!condition) ++gpu->protocol_error;
}

static int guards_intact(const struct fake_gpu *gpu)
{
    size_t i;
    for (i = 0; i < GUARD; ++i)
        if (gpu->guarded[i] != 0xa5 ||
            gpu->guarded[GUARD + CMP_BOOTER_ARENA_SIZE + i] != 0xa5) return 0;
    return 1;
}

static void initialize(struct fake_gpu *gpu, uint16_t device)
{
    size_t i;
    *gpu = (struct fake_gpu){0};
    memset(gpu->guarded, 0xa5, sizeof(gpu->guarded));
    gpu->device = device;
    gpu->range = device == 0x2082 ? 0x288 : 0x208;
    gpu->recipe = steps;
    gpu->recipe_count = COUNT(steps);
    gpu->dma_address = UINT64_C(0x123456789000);
    gpu->boot = 0x170000a1u;
    gpu->gfw = 0x123400ffu;
    gpu->gsp = 0x10;
    gpu->wpr2_lo = 0x100;
    gpu->permissions[0] = 0xa5a558a5u;
    gpu->permissions[1] = 0x5a5aa85au;
    gpu->sec2[0x624 / 4] = 0x21;
    gpu->sec2[0x118 / 4] = 2u;
    gpu->fail_read_offset = UINT32_MAX;
    gpu->fail_write_offset = UINT32_MAX;
    gpu->poison_offset = UINT32_MAX;
    gpu->fail_write_occurrence = 1;
    for (i = 0; i < PLMS; ++i) gpu->values[i] = 0x11;
    gpu->values[PLMS] = 0x123400;
    gpu->values[PLMS + 1] = 0x567800;
}


static void expected_arena(struct fake_gpu *gpu, unsigned int step)
{
    static const struct { unsigned int offset; uint32_t value; } frame[] = {
        {0x00, 0x815a}, {0x04, 0x8e18}, {0x0c, 0x815a}, {0x18, 0x1fbd},
        {0x24, 0xffbc}, {0x2c, 0x582d}, {0x3c, 0xcbd}, {0x4c, 3},
        {0x54, 0x1fbd}, {0x68, 0xccb}, {0x6c, 0x7f2f}
    };
    static const struct { unsigned int offset; uint64_t delta; } relative[] = {
        {0x58, 0x08a00000}, {0x60, 0x08a00000}, {0x70, 0x08900000},
        {0x78, 0x08800000}, {0x88, 0x01e10000}, {0x90, 0x00101000},
        {0x98, 0x00100000}, {0xa8, 0x00100000}, {0xb8, 0x00100000}
    };
    uint8_t *data = gpu->expected;
    uint8_t *meta = data + META;
    uint64_t fb = (gpu->range == 0x308 ? UINT64_C(12) :
                   gpu->device == 0x2082 ? UINT64_C(10) : UINT64_C(8)) << 30;
    size_t i;
    memset(data, 0, CMP_BOOTER_ARENA_SIZE);
    put64(meta, 0x00, UINT64_C(0xdc3aae21371a60b3));
    put64(meta, 0x08, 1);
    put64(meta, 0x10, gpu->dma_address + RADIX);
    put64(meta, 0x18, 0x1000);
    put64(meta, 0x20, gpu->dma_address + BL);
    put64(meta, 0x28, 0x100);
    put64(meta, 0x48, gpu->dma_address);
    put64(meta, 0x50, 0xf800);
    for (i = 0; i < COUNT(relative); ++i)
        put64(meta, relative[i].offset, fb - relative[i].delta);
    put64(meta, 0x68, 0x100000);
    put64(meta, 0x80, 0x6900000);
    put64(meta, 0xb0, fb);
    put64(meta, 0xc0, 0x100000);
    put32(meta, 0xf0, 0x100);
    for (i = 0; i < 3; ++i)
        put64(data, RADIX + i * 0x1000, gpu->dma_address + RADIX + (i + 1) * 0x1000);
    put32(data, 0x1100, 7);
    put32(data, 0xf750, gpu->recipe[step].value);
    put32(data, 0xf754, gpu->recipe[step].address);
    put32(data, 0xf75c, 0x10b9);
    put32(data, 0xf768, EMPTY_WPR);
    put32(data, 0xf76c, 0x001fa824);
    put32(data, 0xf774, 0x10b9);
    for (i = 0; i < COUNT(frame); ++i)
        put32(data, 0xf78c + frame[i].offset, frame[i].value);
}

static int fake_allocate(void *context, size_t size, cmp_dma_buffer *buffer)
{
    struct fake_gpu *gpu = context;
    ++gpu->allocations;
    expect(gpu, size == CMP_BOOTER_ARENA_SIZE && !gpu->live);
    if (gpu->allocation == ALLOC_FAIL) return -1;
    buffer->cpu = gpu->allocation == ALLOC_NULL ? NULL : gpu->guarded + GUARD;
    buffer->address = gpu->dma_address;
    buffer->size = size;
    buffer->pages = size / 4096;
    buffer->mapping = gpu;
    gpu->live = 1;
    if (gpu->allocation == ALLOC_SHORT) --buffer->size;
    if (gpu->allocation == ALLOC_UNALIGNED) ++buffer->address;
    if (gpu->allocation == ALLOC_OVERFLOW) buffer->address = UINT64_MAX & ~UINT64_C(0xfff);
    return gpu->allocation == ALLOC_PARTIAL ? -1 : 0;
}

static int fake_flush(void *context, const cmp_dma_buffer *buffer)
{
    struct fake_gpu *gpu = context;
    size_t i;
    ++gpu->flushes;
    expect(gpu, gpu->live && !gpu->running && !gpu->dma_owned);
    expect(gpu, buffer->cpu == gpu->guarded + GUARD && buffer->address == gpu->dma_address);
    expect(gpu, buffer->size == CMP_BOOTER_ARENA_SIZE && buffer->pages == 23 && buffer->mapping == gpu);
    expect(gpu, gpu->flushes == gpu->starts + 1 && guards_intact(gpu));
    if (gpu->recipe == steps) {
        while (gpu->next_step < PLMS && gpu->values[gpu->next_step] == steps[gpu->next_step].value)
            ++gpu->next_step;
    }
    if (gpu->next_step >= gpu->recipe_count) {
        ++gpu->protocol_error;
        return -1;
    }
    expected_arena(gpu, gpu->next_step);
    expect(gpu, memcmp(buffer->cpu, gpu->expected, CMP_BOOTER_ARENA_SIZE) == 0);
    for (i = 0; i < 3; ++i) {
        uint64_t pointer = get64((const uint8_t *)buffer->cpu + RADIX + i * 0x1000);
        expect(gpu, pointer >= buffer->address && pointer - buffer->address + 0x1000 <= buffer->size);
        expect(gpu, !(pointer & 0xfff));
    }
    expect(gpu, get64((const uint8_t *)buffer->cpu + META + 0x20) + 0x100 <= buffer->address + buffer->size);
    memcpy(gpu->flushed, buffer->cpu, CMP_BOOTER_ARENA_SIZE);
    gpu->reset_stage = gpu->imem = gpu->dmem = gpu->tags = gpu->imem_controls = gpu->dmem_controls = 0;
    gpu->launch_stage = gpu->signature_words = gpu->reset_reads = gpu->ready_reads = gpu->fuse_reads = 0;
    return gpu->flush_fail == gpu->flushes ? -1 : 0;
}

static int fake_release(void *context, cmp_dma_buffer *buffer)
{
    struct fake_gpu *gpu = context;
    ++gpu->releases;
    expect(gpu, gpu->live && !gpu->running && !gpu->dma_owned && guards_intact(gpu));
    expect(gpu, buffer->mapping == gpu);
    if (gpu->release_fail) return -1;
    gpu->live = 0;
    *buffer = (cmp_dma_buffer){0};
    return 0;
}

static int fake_read(void *context, uint32_t offset, uint32_t *value)
{
    struct fake_gpu *gpu = context;
    size_t i;
    ++gpu->reads;
    if (offset == 0x100ce0) {
        *value = gpu->range;
        return 0;
    }
    if (offset == SEC2 + 0x118) {
        ++gpu->dma_reads;
        expect(gpu, gpu->live && !gpu->running && gpu->dma_owned);
    }
    if (offset == gpu->fail_read_offset && gpu->starts >= gpu->fail_read_after_start)
        return -1;
    if (offset == gpu->poison_offset && gpu->starts >= gpu->poison_after_start) {
        *value = gpu->poison;
        return 0;
    }
    if (offset == 0) {
        *value = gpu->completion == LOST_GPU && gpu->starts > gpu->completion_after_start ?
                 UINT32_MAX : gpu->boot;
        return 0;
    }
    if (offset == 0x00118234) { *value = gpu->gfw; return 0; }
    if (offset == 0x00110100) { *value = gpu->gsp; return 0; }
    if (offset == 0x001fa824) { *value = gpu->wpr2_lo; return 0; }
    if (offset == 0x001fa814 || offset == 0x001fa818) {
        if (gpu->permission_read_fail && gpu->permission_writes == gpu->permission_read_fail)
            return -1;
        *value = gpu->permissions[(offset - 0x001fa814) / 4];
        return 0;
    }
    for (i = 0; i < gpu->recipe_count; ++i)
        if (offset == gpu->recipe[i].address) { *value = gpu->values[i]; return 0; }
    if (offset < SEC2 || offset >= SEC2 + sizeof(gpu->sec2) || (offset & 3)) {
        ++gpu->protocol_error;
        return -1;
    }
    *value = gpu->sec2[(offset - SEC2) / 4];
    if (offset == SEC2 + 0x118 && (*value & 2u)) gpu->dma_owned = 0;
    if (offset == SEC2 + 0x10c && gpu->reset_stage == 2)
        *value = gpu->reset_busy || gpu->reset_reads++ < gpu->reset_delay ?
                 6u : 0;
    if (offset == SEC2 + 0x530)
        *value = gpu->ready_busy || gpu->ready_reads++ < gpu->ready_delay ? 0 : 8;
    if (offset == SEC2 + 0x11ec)
        *value = gpu->fuse_reads++ < gpu->fuse_delay ? 0 : 1;
    if (offset == SEC2 + 0x100 && gpu->running) {
        enum completion completion = gpu->starts > gpu->completion_after_start ? gpu->completion : HALTED;
        ++gpu->cpu_reads;
        if (completion == CPU_READ_FAIL) return -1;
        if (completion == CPU_ALL_ONES) { *value = UINT32_MAX; return 0; }
        if (completion == CPU_STOPPED) { *value = 0x20; return 0; }
        if (completion == CPU_TIMEOUT || gpu->cpu_reads <= gpu->cpu_delay) { *value = 2; return 0; }
        *value = 0x10;
        gpu->sec2[0x100 / 4] = 0x10;
        gpu->running = 0;
    }
    return 0;
}

static void execute_payload(struct fake_gpu *gpu)
{
    uint64_t metadata = gpu->sec2[0x040 / 4] | (uint64_t)gpu->sec2[0x044 / 4] << 32;
    uint32_t target = get32(gpu->flushed + 0xf754);
    uint32_t value = get32(gpu->flushed + 0xf750);
    enum completion completion = gpu->starts >= gpu->completion_after_start ? gpu->completion : HALTED;
    size_t i;
    expect(gpu, target != 0x00122780u && target != 0x008205f8u &&
                get32(gpu->flushed + 0xf76c) != 0x00122780u);
    expect(gpu, gpu->flushes == gpu->starts + 1 && gpu->live && !gpu->running && !gpu->dma_owned);
    expect(gpu, memcmp(gpu->flushed, gpu->guarded + GUARD, CMP_BOOTER_ARENA_SIZE) == 0);
    expect(gpu, metadata == gpu->dma_address + META && metadata >> 32 != 0);
    expect(gpu, gpu->reset_stage == 3 && gpu->imem == IMAGE_CODE && gpu->dmem == IMAGE_DATA);
    expect(gpu, gpu->imem_controls == 2 && gpu->tags == IMAGE_CODE / 0x100 && gpu->signature_words == 0x180 / 4);
    expect(gpu, gpu->dmem_controls == 1);
    expect(gpu, gpu->launch_stage == 9 && gpu->next_step < gpu->recipe_count);
    if (gpu->next_step >= gpu->recipe_count) return;
    expect(gpu, target == gpu->recipe[gpu->next_step].address &&
                value == gpu->recipe[gpu->next_step].value);
    expect(gpu, get32(gpu->flushed + 0xf76c) == 0x001fa824);
    /* Side-effect simulation, not a claim about the hardware's intermediate writes. */
    gpu->wpr2_lo = 0x027fee00u;
    gpu->permissions[0] = (gpu->permissions[0] & ~0xf00u) | 0x800u;
    gpu->permissions[1] = (gpu->permissions[1] & ~0xf00u) | 0x800u;
    for (i = 0; i < gpu->recipe_count; ++i)
        if (gpu->recipe[i].address == 0x001fa828u) gpu->values[i] = 0x027fee00u;
    gpu->values[gpu->next_step] = completion == BAD_TARGET ? value ^ 1u : value;
    gpu->wpr2_lo = completion == BAD_WPR ? 0 : get32(gpu->flushed + 0xf768);
    gpu->sec2[0x040 / 4] = completion == BAD_MAILBOX ? 1 : gpu->mailbox_result;
    gpu->sec2[0x3c4 / 4] = completion == BAD_RESET_PLM ? 0 : 0xff;
    ++gpu->next_step;
    ++gpu->starts;
    gpu->running = 1;
    gpu->dma_owned = 1;
    gpu->cpu_reads = 0;
}

static int fake_write(void *context, uint32_t offset, uint32_t value)
{
    static const uint32_t launch_offsets[] = {0x600, 0x604, 0x608, 0x624, 0x004, 0x10c, 0x104, 0x040, 0x044};
    struct fake_gpu *gpu = context;
    uint32_t reg;
    ++gpu->writes;
    if (offset == gpu->fail_write_offset &&
        ++gpu->write_matches == gpu->fail_write_occurrence) return -1;
    if (offset == 0x001fa814 || offset == 0x001fa818) {
        expect(gpu, gpu->live && !gpu->running && !gpu->dma_owned);
        expect(gpu, gpu->wpr2_lo == EMPTY_WPR && gpu->next_step == gpu->recipe_count);
        ++gpu->permission_writes;
        if (!gpu->ignore_permission || offset != gpu->permission_fault_address)
            gpu->permissions[(offset - 0x001fa814) / 4] =
                value ^ (offset == gpu->permission_fault_address ? gpu->corrupt_permission : 0);
        return 0;
    }
    expect(gpu, gpu->live && gpu->flushes == gpu->starts + 1);
    if (offset < SEC2 || offset >= SEC2 + sizeof(gpu->sec2) || (offset & 3)) {
        ++gpu->protocol_error;
        return -1;
    }
    reg = offset - SEC2;
    if (reg == 0x7c) {
        expect(gpu, gpu->irq_active && value == 1 && gpu->reset_stage == 0);
    } else if (reg == 0x3c0) {
        expect(gpu, value == (gpu->reset_stage == 0 ? 1u : 0u) && gpu->reset_stage < 2);
        ++gpu->reset_stage;
        if (!value) {
            gpu->sec2[0x100 / 4] = gpu->extended_start ? 0x40 : 0;
            gpu->sec2[0x3c4 / 4] = 0;
        }
    } else if (reg == 0x240) {
        expect(gpu, gpu->reset_stage == 2 && value == ((gpu->irq_active ? 2u : 0u) | (1u << 14)));
        expect(gpu, gpu->reset_reads > gpu->reset_delay &&
               gpu->ready_reads > gpu->ready_delay && gpu->fuse_reads > gpu->fuse_delay);
        gpu->reset_stage = 3;
    } else if (reg == 0x180) {
        expect(gpu, gpu->reset_stage == 3 &&
               ((gpu->imem == 0 && value == 0x01000000) ||
                (gpu->imem == 0x100 && value == 0x11000100)));
        ++gpu->imem_controls;
    } else if (reg == 0x188) {
        expect(gpu, gpu->imem < IMAGE_CODE && !(gpu->imem & 0xff) && value == gpu->imem / 0x100);
        ++gpu->tags;
    } else if (reg == 0x184) {
        expect(gpu, gpu->imem < IMAGE_CODE && gpu->imem_controls == (gpu->imem < 0x100 ? 1u : 2u));
        expect(gpu, gpu->tags == gpu->imem / 0x100 + 1);
        if (gpu->imem < IMAGE_CODE) expect(gpu, value == get32(cmp_booter_image + gpu->imem));
        gpu->imem += 4;
    } else if (reg == 0x1c0) {
        expect(gpu, gpu->imem == IMAGE_CODE && gpu->dmem == 0 && value == 0x01000000);
        ++gpu->dmem_controls;
    } else if (reg == 0x1c4) {
        expect(gpu, gpu->imem == IMAGE_CODE && gpu->dmem < IMAGE_DATA && gpu->dmem_controls == 1);
        if (gpu->dmem < IMAGE_DATA) expect(gpu, value == get32(cmp_booter_image + IMAGE_CODE + gpu->dmem));
        if (gpu->dmem >= 0x200 && gpu->dmem < 0x380) ++gpu->signature_words;
        gpu->dmem += 4;
    } else if (reg == 0x100 || reg == 0x130) {
        expect(gpu, reg == (gpu->extended_start ? 0x130u : 0x100u) && value == 2);
        execute_payload(gpu);
        if (gpu->start_write_fail) return -1;
    } else {
        expect(gpu, gpu->dmem == IMAGE_DATA && gpu->launch_stage < COUNT(launch_offsets));
        if (gpu->launch_stage < COUNT(launch_offsets)) expect(gpu, reg == launch_offsets[gpu->launch_stage]);
        if (reg >= 0x600 && reg <= 0x608) expect(gpu, value == 4 + (reg - 0x600) / 4);
        if (reg == 0x624) expect(gpu, value == 0xa1);
        if (reg == 0x004) expect(gpu, value == UINT32_MAX);
        if (reg == 0x10c || reg == 0x104) expect(gpu, value == 0);
        ++gpu->launch_stage;
    }
    if (reg != 0x100 && reg != 0x130) gpu->sec2[reg / 4] = value;
    return 0;
}

static void fake_stall(void *context, uint32_t microseconds)
{
    struct fake_gpu *gpu = context;
    expect(gpu, microseconds == 10 || microseconds == 100 || microseconds == 1000);
    ++gpu->stalls;
}

static void fake_trace(void *context, uint32_t offset, uint32_t expected, uint32_t actual, int rollback)
{
    struct fake_gpu *gpu = context;
    (void)offset; (void)expected; (void)actual;
    expect(gpu, rollback == 0);
    ++gpu->traces;
}

static cmp_gpu_io make_io(struct fake_gpu *gpu)
{
    cmp_gpu_io io = {{gpu, fake_read, fake_write, fake_trace}, fake_stall,
                     fake_allocate, fake_flush, fake_release};
    return io;
}

static int run(struct fake_gpu *gpu)
{
    cmp_gpu_io io = make_io(gpu);
    return cmp_booter_prepare(&io, gpu->device);
}

static int success_cases(void)
{
    static struct fake_gpu gpu;
    static const uint16_t devices[] = {0x2082, 0x20c2, 0x2082};
    size_t i, j;
    for (i = 0; i < COUNT(devices); ++i) {
        initialize(&gpu, devices[i]);
        if (i == 2) gpu.range = 0x308; /* all 12 partitions */
        if (i) gpu.dma_address = UINT64_C(0x1234ffff0000);
        gpu.extended_start = (int)i;
        gpu.irq_active = (int)i;
        gpu.sec2[0x240 / 4] = i ? 2 : 0;
        gpu.reset_delay = 2;
        gpu.ready_delay = 1;
        gpu.fuse_delay = 2;
        gpu.cpu_delay = 2;
        CHECK(run(&gpu) == CMP_BOOTER_OK);
        CHECK(!gpu.protocol_error && guards_intact(&gpu));
        CHECK(gpu.allocations == 1 && gpu.releases == 1 && !gpu.live);
        CHECK(gpu.starts == COUNT(steps) && gpu.flushes == gpu.starts);
        CHECK(gpu.dma_reads == gpu.starts && !gpu.dma_owned);
        CHECK(gpu.traces == gpu.starts * 5 + 4 && gpu.stalls > gpu.starts * 2);
        CHECK(gpu.wpr2_lo == EMPTY_WPR && gpu.sec2[0x040 / 4] == 0);
        CHECK(gpu.permissions[0] == 0xa5a550a5u && gpu.permissions[1] == 0x5a5aa05au);
        CHECK(gpu.permission_writes == 2);
        CHECK(gpu.sec2[0x100 / 4] == 0x10 && gpu.sec2[0x3c4 / 4] == 0xff);
        for (j = 0; j < COUNT(steps); ++j) CHECK(gpu.values[j] == steps[j].value);
    }
    for (i = 0; i < COUNT(devices); ++i) {
        initialize(&gpu, devices[i]);
        gpu.mailbox_result = 0x31;
        CHECK(run(&gpu) == CMP_BOOTER_OK);
        CHECK(gpu.starts == COUNT(steps) && gpu.flushes == gpu.starts);
        CHECK(gpu.traces == gpu.starts * 5 + 4 && gpu.releases == 1 && !gpu.live);
        CHECK(gpu.sec2[0x040 / 4] == 0x31 && gpu.sec2[0x100 / 4] == 0x10);
        CHECK(gpu.wpr2_lo == EMPTY_WPR && gpu.sec2[0x3c4 / 4] == 0xff);
        CHECK(!gpu.protocol_error && guards_intact(&gpu));
        for (j = 0; j < COUNT(steps); ++j) CHECK(gpu.values[j] == steps[j].value);
    }
    initialize(&gpu, 0x2082);
    for (i = 0; i < PLMS; ++i) gpu.values[i] = steps[i].value;
    CHECK(run(&gpu) == CMP_BOOTER_OK);
    CHECK(gpu.starts == 3 && gpu.flushes == 3 && !gpu.protocol_error);
    initialize(&gpu, 0x2082);
    for (i = 1; i < PLMS; i += 2) gpu.values[i] = steps[i].value;
    CHECK(run(&gpu) == CMP_BOOTER_OK);
    CHECK(gpu.starts == (PLMS + 1) / 2 + 3 && !gpu.protocol_error);
    initialize(&gpu, 0x2082);
    for (i = 0; i < PLMS; ++i) gpu.values[i] = 0xbadf0000u | (uint32_t)i;
    CHECK(run(&gpu) == CMP_BOOTER_OK);
    CHECK(gpu.starts == COUNT(steps) && !gpu.protocol_error);
    for (i = 0; i < PLMS; ++i) CHECK(gpu.values[i] == steps[i].value);
    return 0;
}

static int rejection_cases(void)
{
    static struct fake_gpu gpu;
    static const uint32_t preflight[] = {0, 0x00118234, 0x00110100, 0x001fa828};
    size_t i;
    cmp_gpu_io io;
    CHECK(cmp_booter_prepare(NULL, 0x2082) == CMP_BOOTER_UNSUPPORTED);
    for (i = 0; i < 6; ++i) {
        initialize(&gpu, 0x2082);
        io = make_io(&gpu);
        switch (i) {
        case 0: io.mmio.read = NULL; break;
        case 1: io.mmio.write = NULL; break;
        case 2: io.stall_us = NULL; break;
        case 3: io.allocate = NULL; break;
        case 4: io.flush = NULL; break;
        default: io.release = NULL; break;
        }
        CHECK(cmp_booter_prepare(&io, 0x2082) == CMP_BOOTER_UNSUPPORTED);
        CHECK(!gpu.reads && !gpu.writes && !gpu.allocations);
    }
    for (i = 0; i < 4; ++i) {
        initialize(&gpu, 0x2082);
        if (i == 0) gpu.boot = 0x180000a1;
        if (i == 1) gpu.gfw = 0xfe;
        if (i == 2) gpu.gsp = 2;
        if (i == 3) gpu.values[PLMS + 2] = 1;
        CHECK(run(&gpu) == CMP_BOOTER_UNSUPPORTED);
        CHECK(!gpu.writes && !gpu.allocations && !gpu.releases);
    }
    for (i = 0; i < COUNT(preflight); ++i) {
        initialize(&gpu, 0x2082);
        gpu.fail_read_offset = preflight[i];
        CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
        CHECK(!gpu.writes && !gpu.allocations && !gpu.releases);
        initialize(&gpu, 0x2082);
        gpu.poison_offset = preflight[i];
        gpu.poison = UINT32_MAX;
        CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
        CHECK(!gpu.writes && !gpu.allocations);
        initialize(&gpu, 0x2082);
        gpu.poison_offset = preflight[i];
        gpu.poison = 0xbadf1234;
        CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
        CHECK(!gpu.writes && !gpu.allocations);
    }
    return 0;
}

static int allocation_cases(void)
{
    static struct fake_gpu gpu;
    enum allocation allocation;
    for (allocation = ALLOC_FAIL; allocation <= ALLOC_OVERFLOW; ++allocation) {
        initialize(&gpu, 0x2082);
        gpu.allocation = allocation;
        CHECK(run(&gpu) == (allocation == ALLOC_PARTIAL ? CMP_BOOTER_UNSAFE : CMP_BOOTER_IO_ERROR));
        CHECK(gpu.allocations == 1 && !gpu.writes && !gpu.flushes && guards_intact(&gpu));
        CHECK(gpu.releases == (allocation == ALLOC_FAIL || allocation == ALLOC_PARTIAL ? 0u : 1u));
        CHECK(!gpu.protocol_error);
    }
    initialize(&gpu, 0x2082);
    gpu.release_fail = 1;
    CHECK(run(&gpu) == CMP_BOOTER_UNSAFE);
    CHECK(gpu.releases == 1 && gpu.live && gpu.starts == COUNT(steps) && !gpu.protocol_error);
    initialize(&gpu, 0x2082);
    gpu.flush_fail = 1;
    gpu.release_fail = 1;
    CHECK(run(&gpu) == CMP_BOOTER_UNSAFE);
    CHECK(gpu.releases == 1 && gpu.live && !gpu.writes && !gpu.starts && !gpu.protocol_error);
    return 0;
}

static int prestart_failure_cases(void)
{
    static struct fake_gpu gpu;
    static const uint32_t reads[] = {0x001fa7cc, SEC2 + 0x240, SEC2 + 0x3c0,
        SEC2 + 0x10c, SEC2 + 0x530, SEC2 + 0x11ec, SEC2 + 0x624, SEC2 + 0x100};
    static const struct { uint32_t offset; unsigned int occurrence; } writes[] = {
        {0x3c0, 1}, {0x3c0, 2}, {0x240, 1}, {0x180, 1}, {0x180, 2},
        {0x188, 1}, {0x188, IMAGE_CODE / 0x100}, {0x184, 1}, {0x184, IMAGE_CODE / 4},
        {0x1c0, 1}, {0x1c4, 1}, {0x1c4, IMAGE_DATA / 4}, {0x600, 1},
        {0x604, 1}, {0x608, 1}, {0x624, 1}, {0x004, 1}, {0x10c, 1},
        {0x104, 1}, {0x040, 1}, {0x044, 1}
    };
    size_t i;
    for (i = 0; i < COUNT(reads); ++i) {
        initialize(&gpu, 0x2082);
        gpu.fail_read_offset = reads[i];
        CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
        CHECK(gpu.releases == 1 && !gpu.live && !gpu.starts && !gpu.protocol_error);
    }
    for (i = 1; i < COUNT(reads); ++i) {
        initialize(&gpu, 0x2082);
        gpu.poison_offset = reads[i];
        gpu.poison = UINT32_MAX;
        CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
        CHECK(gpu.releases == 1 && !gpu.live && !gpu.starts && !gpu.protocol_error);
        initialize(&gpu, 0x2082);
        gpu.poison_offset = reads[i];
        gpu.poison = 0xbadf1234;
        CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
        CHECK(gpu.releases == 1 && !gpu.live && !gpu.starts && !gpu.protocol_error);
    }
    for (i = 0; i < COUNT(writes); ++i) {
        initialize(&gpu, 0x2082);
        gpu.fail_write_offset = SEC2 + writes[i].offset;
        gpu.fail_write_occurrence = writes[i].occurrence;
        CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
        CHECK(gpu.releases == 1 && !gpu.live && !gpu.starts && !gpu.protocol_error);
    }
    for (i = 1; i <= 2; ++i) {
        initialize(&gpu, 0x2082);
        gpu.flush_fail = (unsigned int)i;
        CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
        CHECK(gpu.flushes == i && gpu.starts == i - 1 && gpu.releases == 1 && !gpu.protocol_error);
        if (i == 1) CHECK(!gpu.writes);
    }
    for (i = 0; i < 2; ++i) {
        initialize(&gpu, 0x2082);
        gpu.reset_busy = i == 0;
        gpu.ready_busy = i == 1;
        CHECK(run(&gpu) == CMP_BOOTER_TIMEOUT);
        CHECK(gpu.releases == 1 && !gpu.starts && !gpu.live && !gpu.protocol_error);
        CHECK(gpu.stalls == 10002);
    }
    initialize(&gpu, 0x2082);
    gpu.irq_active = 1;
    gpu.sec2[0x240 / 4] = 2;
    gpu.fail_write_offset = SEC2 + 0x7c;
    CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
    CHECK(gpu.releases == 1 && !gpu.starts && !gpu.protocol_error);
    initialize(&gpu, 0x2082);
    gpu.irq_active = 1;
    gpu.sec2[0x240 / 4] = 2;
    gpu.fail_read_offset = SEC2 + 0x7c;
    CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
    CHECK(gpu.releases == 1 && !gpu.starts && !gpu.protocol_error);
    return 0;
}

static int completion_failure_cases(void)
{
    static struct fake_gpu gpu;
    enum completion completion;
    size_t i, j;
    static const uint32_t rejected_mailboxes[] = {1, 0x30, 0x32, 0xffff};
    static const struct { uint32_t offset; int result; } reads[] = {
        {SEC2 + 0x040, CMP_BOOTER_IO_ERROR}, {0, CMP_BOOTER_IO_ERROR},
        {0x001fa7cc, CMP_BOOTER_IO_ERROR}, {0x001fa824, CMP_BOOTER_IO_ERROR},
        {SEC2 + 0x3c4, CMP_BOOTER_IO_ERROR}
    };
    for (completion = CPU_TIMEOUT; completion <= LOST_GPU; ++completion) {
        int unsafe = completion <= CPU_READ_FAIL;
        initialize(&gpu, 0x2082);
        gpu.completion = completion;
        CHECK(run(&gpu) == (unsafe ? CMP_BOOTER_UNSAFE :
                            completion == LOST_GPU ? CMP_BOOTER_IO_ERROR : CMP_BOOTER_VERIFY_FAILED));
        CHECK(gpu.starts == 1 && gpu.flushes == 1 && !gpu.protocol_error && guards_intact(&gpu));
        CHECK(gpu.releases == (unsafe ? 0u : 1u) && gpu.live == unsafe);
        if (completion == CPU_TIMEOUT || completion == CPU_STOPPED)
            CHECK(gpu.cpu_reads == 5001 && gpu.stalls == 5002);
    }
    for (completion = BAD_TARGET; completion <= LOST_GPU; ++completion) {
        initialize(&gpu, 0x2082);
        gpu.mailbox_result = 0x31;
        gpu.completion = completion;
        CHECK(run(&gpu) == (completion == LOST_GPU ? CMP_BOOTER_IO_ERROR : CMP_BOOTER_VERIFY_FAILED));
        CHECK(gpu.starts == 1 && gpu.releases == 1 && !gpu.live && !gpu.protocol_error);
        CHECK(gpu.sec2[0x040 / 4] == 0x31);
        CHECK(gpu.traces == (completion == BAD_TARGET ? 3u :
                            completion == BAD_WPR ? 4u : completion == BAD_RESET_PLM ? 5u : 2u));
    }
    for (i = 0; i < COUNT(rejected_mailboxes); ++i) {
        initialize(&gpu, 0x2082);
        gpu.mailbox_result = rejected_mailboxes[i];
        CHECK(run(&gpu) == CMP_BOOTER_VERIFY_FAILED);
        CHECK(gpu.starts == 1 && gpu.releases == 1 && !gpu.live && !gpu.protocol_error);
        CHECK(gpu.traces == 5 && gpu.values[0] == steps[0].value);
        CHECK(gpu.wpr2_lo == EMPTY_WPR && gpu.sec2[0x3c4 / 4] == 0xff);
    }
    for (j = 0; j < 2; ++j) {
        for (i = 0; i < COUNT(reads); ++i) {
            initialize(&gpu, 0x2082);
            gpu.mailbox_result = j ? 0x31 : 0;
            gpu.fail_read_offset = reads[i].offset;
            gpu.fail_read_after_start = 1;
            CHECK(run(&gpu) == reads[i].result);
            CHECK(gpu.starts == 1 && gpu.releases == 1 && !gpu.live && !gpu.protocol_error);
        }
    }
    for (i = 0; i < 2; ++i) {
        initialize(&gpu, 0x2082);
        gpu.extended_start = (int)i;
        gpu.fail_write_offset = SEC2 + (i ? 0x130 : 0x100);
        CHECK(run(&gpu) == CMP_BOOTER_UNSAFE);
        CHECK(!gpu.starts && !gpu.releases && gpu.live && !gpu.protocol_error);
        initialize(&gpu, 0x2082);
        gpu.extended_start = (int)i;
        gpu.start_write_fail = 1;
        CHECK(run(&gpu) == CMP_BOOTER_UNSAFE);
        CHECK(gpu.starts == 1 && gpu.flushes == 1 && !gpu.dma_reads);
        CHECK(!gpu.releases && gpu.live && gpu.running && gpu.dma_owned);
        CHECK(!gpu.protocol_error && guards_intact(&gpu));
    }
    initialize(&gpu, 0x2082);
    gpu.fail_read_offset = SEC2 + 0x240;
    gpu.fail_read_after_start = 1;
    CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
    CHECK(gpu.starts == 1 && gpu.flushes == 2 && gpu.releases == 1 && !gpu.protocol_error);
    initialize(&gpu, 0x2082);
    gpu.poison_offset = steps[0].address;
    gpu.poison = 0xbadf0001;
    CHECK(run(&gpu) == CMP_BOOTER_IO_ERROR);
    CHECK(gpu.starts == 1 && gpu.releases == 1 && !gpu.live && !gpu.protocol_error);
    return 0;
}

static int dma_ownership_cases(void)
{
    static struct fake_gpu gpu;
    static const uint32_t rejected[] = {0, UINT32_MAX, 0xbadf0002u};
    size_t launch, step, fault;
    for (launch = 0; launch < 2; ++launch) {
        for (step = 0; step < COUNT(steps); ++step) {
            for (fault = 0; fault <= COUNT(rejected); ++fault) {
                initialize(&gpu, 0x2082);
                gpu.extended_start = (int)launch;
                if (fault == COUNT(rejected)) {
                    gpu.fail_read_offset = SEC2 + 0x118;
                    gpu.fail_read_after_start = (unsigned int)step + 1;
                } else {
                    gpu.poison_offset = SEC2 + 0x118;
                    gpu.poison = rejected[fault];
                    gpu.poison_after_start = (unsigned int)step + 1;
                }
                CHECK(run(&gpu) == CMP_BOOTER_UNSAFE);
                CHECK(gpu.starts == step + 1 && gpu.flushes == gpu.starts);
                CHECK(gpu.next_step == gpu.starts && gpu.dma_reads == gpu.starts);
                CHECK(gpu.sec2[0x100 / 4] == 0x10 && !gpu.running);
                CHECK(gpu.live && gpu.dma_owned && !gpu.releases);
                CHECK(!gpu.permission_writes && !gpu.protocol_error && guards_intact(&gpu));
                CHECK(gpu.traces == step * 5 + (fault == 0 ? 2u : 1u));
                CHECK(memcmp(gpu.flushed, gpu.guarded + GUARD, CMP_BOOTER_ARENA_SIZE) == 0);
            }
        }
    }
    return 0;
}

static int wpr2_permission_failure_cases(void)
{
    static struct fake_gpu gpu;
    size_t reg, mode;
    for (reg = 0; reg < 2; ++reg) {
        for (mode = 0; mode < 6; ++mode) {
            uint32_t address = 0x001fa814u + (uint32_t)reg * 4;
            initialize(&gpu, 0x2082);
            gpu.permission_fault_address = address;
            if (mode == 0) gpu.fail_read_offset = address;
            if (mode == 1) gpu.permission_read_fail = (unsigned int)reg + 1;
            if (mode == 5) {
                gpu.poison_offset = address;
                gpu.poison = 0xbadf0000u;
            }
            if (mode == 2) gpu.fail_write_offset = address;
            if (mode == 3) gpu.ignore_permission = 1;
            if (mode == 4) gpu.corrupt_permission = 0x10000u;
            CHECK(run(&gpu) == (mode == 0 || mode == 1 || mode == 2 || mode == 5 ?
                  CMP_BOOTER_IO_ERROR : CMP_BOOTER_VERIFY_FAILED));
            CHECK(!gpu.running && !gpu.dma_owned && gpu.releases == 1 && !gpu.live);
            CHECK(!gpu.protocol_error);
        }
    }
    initialize(&gpu, 0x2082);
    gpu.completion = CPU_TIMEOUT;
    CHECK(run(&gpu) == CMP_BOOTER_UNSAFE);
    CHECK(!gpu.permission_writes && !gpu.releases && gpu.live);
    return 0;
}

static int p2p_permission_cases(void)
{
    static struct fake_gpu gpu;
    static const uint32_t sources[] = {0xffffff8fu, 0xa5a50c8fu, UINT32_MAX};
    static const enum completion failures[] = {
        BAD_TARGET, BAD_WPR, BAD_RESET_PLM, BAD_MAILBOX, CPU_TIMEOUT, CPU_READ_FAIL
    };
    struct step recipe[] = {{0x0013affcu, 0}, {0x001fa828u, 0}};
    cmp_gpu_io io;
    size_t i;
    CHECK(cmp_booter_enable_p2p(NULL, 0x2082) == CMP_BOOTER_UNSUPPORTED);
    for (i = 0; i < COUNT(sources); ++i) {
        recipe[0].value = sources[i] | 0x70u;
        initialize(&gpu, 0x2082);
        gpu.recipe = recipe;
        gpu.recipe_count = COUNT(recipe);
        gpu.wpr2_lo = EMPTY_WPR;
        gpu.values[0] = sources[i];
        gpu.values[1] = 0;
        io = make_io(&gpu);
        CHECK(cmp_booter_enable_p2p(&io, gpu.device) == CMP_BOOTER_OK);
        CHECK(gpu.values[0] == recipe[0].value);
        CHECK(((gpu.values[0] ^ sources[i]) & ~0x70u) == 0);
        CHECK(gpu.starts == (sources[i] == UINT32_MAX ? 0u : 2u));
        CHECK(!gpu.protocol_error && !gpu.live);
        CHECK(cmp_booter_enable_p2p(&io, gpu.device) == CMP_BOOTER_OK);
        CHECK(gpu.starts == (sources[i] == UINT32_MAX ? 0u : 2u));
    }
    recipe[0].value = UINT32_MAX;
    for (i = 0; i < COUNT(failures); ++i) {
        int unsafe = failures[i] == CPU_TIMEOUT || failures[i] == CPU_READ_FAIL;
        initialize(&gpu, 0x2082);
        gpu.recipe = recipe;
        gpu.recipe_count = COUNT(recipe);
        gpu.wpr2_lo = EMPTY_WPR;
        gpu.values[0] = 0xffffff8fu;
        gpu.values[1] = 0;
        gpu.completion = failures[i];
        io = make_io(&gpu);
        CHECK(cmp_booter_enable_p2p(&io, gpu.device) ==
              (unsafe ? CMP_BOOTER_UNSAFE : CMP_BOOTER_VERIFY_FAILED));
        CHECK(gpu.starts == 1 && gpu.releases == (unsafe ? 0u : 1u));
        CHECK(!gpu.protocol_error);
    }
    initialize(&gpu, 0x2082);
    gpu.recipe = recipe;
    gpu.recipe_count = COUNT(recipe);
    gpu.wpr2_lo = EMPTY_WPR;
    gpu.values[0] = 0xbadf0000u;
    gpu.values[1] = 0;
    io = make_io(&gpu);
    CHECK(cmp_booter_enable_p2p(&io, gpu.device) == CMP_BOOTER_IO_ERROR);
    CHECK(!gpu.writes && !gpu.allocations);
    initialize(&gpu, 0x2082);
    gpu.recipe = recipe;
    gpu.recipe_count = COUNT(recipe);
    gpu.wpr2_lo = 0;
    gpu.values[0] = 0xffffff8fu;
    gpu.values[1] = 0;
    io = make_io(&gpu);
    CHECK(cmp_booter_enable_p2p(&io, gpu.device) == CMP_BOOTER_UNSUPPORTED);
    CHECK(!gpu.writes && !gpu.allocations);
    return 0;
}

int main(void)
{
    int result = success_cases();
    if (!result) result = rejection_cases();
    if (!result) result = allocation_cases();
    if (!result) result = prestart_failure_cases();
    if (!result) result = completion_failure_cases();
    if (!result) result = dma_ownership_cases();
    if (!result) result = wpr2_permission_failure_cases();
    if (!result) result = p2p_permission_cases();
    return result;
}
