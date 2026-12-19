#include "booter.h"
#include "booter_image.h"

#define SEC2 0x00840000u
#define META_OFFSET 0x10000u
#define RADIX_OFFSET 0x11000u
#define BL_OFFSET 0x15000u
#define PAYLOAD_SIZE 0xf800u
#define WPR1_LO 0x001fa81cu
#define WPR1_HI 0x001fa820u
#define WPR2_LO 0x001fa824u
#define WPR2_HI 0x001fa828u
#define EMPTY_WPR 0x1ffffe00u
#define P2P_PLM 0x0013affcu
#define P2P_WRITE_LEVELS 0x70u

enum booter_recipe {
    BOOTER_PREPARATION,
    BOOTER_P2P_PERMISSION
};

struct boot_context {
    const cmp_gpu_io *io;
    cmp_dma_buffer arena;
    int running;
};

static const struct { uint32_t address, value; } preparation[] = {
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
    {0x008200f4u, 0xffffffffu}
};

static void put32(uint8_t *data, size_t offset, uint32_t value)
{
    unsigned int i;
    for (i = 0; i < 4; i++) data[offset + i] = (uint8_t)(value >> (8 * i));
}

static void put64(uint8_t *data, size_t offset, uint64_t value)
{
    put32(data, offset, (uint32_t)value);
    put32(data, offset + 4, (uint32_t)(value >> 32));
}

static uint32_t get32(const uint8_t *data)
{
    return (uint32_t)data[0] | (uint32_t)data[1] << 8 |
           (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

static int read_reg(struct boot_context *ctx, uint32_t offset, uint32_t *value)
{
    *value = UINT32_MAX;
    if (ctx->io->mmio.read(ctx->io->mmio.context, offset, value) ||
        (*value >> 16) == 0xbadfu)
        return CMP_BOOTER_IO_ERROR;
    return CMP_BOOTER_OK;
}

static int read_control(struct boot_context *ctx, uint32_t offset, uint32_t *value)
{
    int result = read_reg(ctx, offset, value);
    return result != CMP_BOOTER_OK || *value == UINT32_MAX ?
           CMP_BOOTER_IO_ERROR : CMP_BOOTER_OK;
}

static int write_reg(struct boot_context *ctx, uint32_t offset, uint32_t value)
{
    return ctx->io->mmio.write(ctx->io->mmio.context, offset, value) ?
           CMP_BOOTER_IO_ERROR : CMP_BOOTER_OK;
}

static void trace(struct boot_context *ctx, uint32_t offset, uint32_t expected, uint32_t actual)
{
    if (ctx->io->mmio.trace)
        ctx->io->mmio.trace(ctx->io->mmio.context, offset, expected, actual, 0);
}

static int alive(struct boot_context *ctx)
{
    uint32_t value;
    if (read_control(ctx, 0, &value) != CMP_BOOTER_OK) return CMP_BOOTER_IO_ERROR;
    if ((value & 0xfff00000u) != 0x17000000u) {
        trace(ctx, 0, 0x17000000u, value);
        return CMP_BOOTER_UNSUPPORTED;
    }
    return CMP_BOOTER_OK;
}


static int wait_mask(struct boot_context *ctx, uint32_t offset, uint32_t mask,
                     uint32_t expected, unsigned int polls, uint32_t interval)
{
    uint32_t value;
    unsigned int i;
    for (i = 0; i <= polls; i++) {
        if (read_control(ctx, offset, &value) != CMP_BOOTER_OK) return CMP_BOOTER_IO_ERROR;
        if ((value & mask) == expected) return CMP_BOOTER_OK;
        if (i != polls) ctx->io->stall_us(ctx->io->mmio.context, interval);
    }
    trace(ctx, offset, expected, value);
    return CMP_BOOTER_TIMEOUT;
}

static int reset_sec2(struct boot_context *ctx)
{
    uint32_t value, scp, fuse;
    unsigned int i;
    int result;
    if (read_control(ctx, SEC2 + 0x240, &value) != CMP_BOOTER_OK) return CMP_BOOTER_IO_ERROR;
    if (value & 2u) {
        if (write_reg(ctx, SEC2 + 0x7c, 1)) return CMP_BOOTER_IO_ERROR;
        ctx->io->stall_us(ctx->io->mmio.context, 100);
        if (read_control(ctx, SEC2 + 0x7c, &value)) return CMP_BOOTER_IO_ERROR;
    }
    if (write_reg(ctx, SEC2 + 0x3c0, 1)) return CMP_BOOTER_IO_ERROR;
    ctx->io->stall_us(ctx->io->mmio.context, 10);
    if (read_control(ctx, SEC2 + 0x3c0, &value)) return CMP_BOOTER_IO_ERROR;
    if (write_reg(ctx, SEC2 + 0x3c0, 0)) return CMP_BOOTER_IO_ERROR;
    ctx->io->stall_us(ctx->io->mmio.context, 10);
    result = wait_mask(ctx, SEC2 + 0x10c, 6, 0, 10000, 1000);
    if (result != CMP_BOOTER_OK) return result;
    for (i = 0; i <= 10000; i++) {
        if (read_control(ctx, SEC2 + 0x530, &scp) ||
            read_control(ctx, SEC2 + 0x11ec, &fuse)) return CMP_BOOTER_IO_ERROR;
        if ((scp & 8u) && (fuse & 3u) == 1u) break;
        if (i != 10000) ctx->io->stall_us(ctx->io->mmio.context, 1000);
    }
    if (i > 10000) return CMP_BOOTER_TIMEOUT;
    if (read_control(ctx, SEC2 + 0x240, &value)) return CMP_BOOTER_IO_ERROR;
    return write_reg(ctx, SEC2 + 0x240, value | (1u << 14));
}

static int load_image(struct boot_context *ctx)
{
    size_t offset;
    for (offset = 0; offset < CMP_BOOTER_DATA_OFFSET; offset += 4) {
        if (offset == 0 || offset == CMP_BOOTER_NS_SIZE) {
            uint32_t control = (uint32_t)offset | (1u << 24);
            if (offset) control |= 1u << 28;
            if (write_reg(ctx, SEC2 + 0x180, control)) return CMP_BOOTER_IO_ERROR;
        }
        if (!(offset & 0xffu) && write_reg(ctx, SEC2 + 0x188, (uint32_t)(offset >> 8)))
            return CMP_BOOTER_IO_ERROR;
        if (write_reg(ctx, SEC2 + 0x184, get32(cmp_booter_image + offset)))
            return CMP_BOOTER_IO_ERROR;
    }
    if (write_reg(ctx, SEC2 + 0x1c0, 1u << 24)) return CMP_BOOTER_IO_ERROR;
    for (offset = 0; offset < CMP_BOOTER_DATA_SIZE; offset += 4)
        if (write_reg(ctx, SEC2 + 0x1c4,
                      get32(cmp_booter_image + CMP_BOOTER_DATA_OFFSET + offset)))
            return CMP_BOOTER_IO_ERROR;
    return CMP_BOOTER_OK;
}

static void prepare_arena(struct boot_context *ctx, uint16_t device)
{
    uint8_t *data = ctx->arena.cpu;
    uint8_t *meta = data + META_OFFSET;
    uint64_t address = ctx->arena.address;
    uint64_t framebuffer = (device == 0x2082 ? UINT64_C(10) : UINT64_C(8)) << 30;
    uint32_t range;
    size_t i;
    /* With all 12 partitions enabled a 10 GB card starts with a 12 GiB range. */
    if (device == 0x2082 && read_reg(ctx, 0x00100ce0u, &range) == CMP_BOOTER_OK &&
        range == 0x308u)
        framebuffer = UINT64_C(12) << 30;
    for (i = 0; i < CMP_BOOTER_ARENA_SIZE; i++) data[i] = 0;
    put64(data, RADIX_OFFSET, address + RADIX_OFFSET + 0x1000);
    put64(data, RADIX_OFFSET + 0x1000, address + RADIX_OFFSET + 0x2000);
    put64(data, RADIX_OFFSET + 0x2000, address + RADIX_OFFSET + 0x3000);
    put64(meta, 0x00, UINT64_C(0xdc3aae21371a60b3));
    put64(meta, 0x08, 1);
    put64(meta, 0x10, address + RADIX_OFFSET);
    put64(meta, 0x18, 0x1000);
    put64(meta, 0x20, address + BL_OFFSET);
    put64(meta, 0x28, 0x100);
    put64(meta, 0x48, address);
    put64(meta, 0x50, PAYLOAD_SIZE);
    put64(meta, 0x58, framebuffer - 0x08a00000);
    put64(meta, 0x60, framebuffer - 0x08a00000);
    put64(meta, 0x68, 0x00100000);
    put64(meta, 0x70, framebuffer - 0x08900000);
    put64(meta, 0x78, framebuffer - 0x08800000);
    put64(meta, 0x80, 0x06900000);
    put64(meta, 0x88, framebuffer - 0x01e10000);
    put64(meta, 0x90, framebuffer - 0x00101000);
    put64(meta, 0x98, framebuffer - 0x00100000);
    put64(meta, 0xa8, framebuffer - 0x00100000);
    put64(meta, 0xb0, framebuffer);
    put64(meta, 0xb8, framebuffer - 0x00100000);
    put64(meta, 0xc0, 0x00100000);
    put32(meta, 0xf0, 0x100);
}

static void prepare_payload(struct boot_context *ctx, uint32_t address, uint32_t value)
{
    static const struct { unsigned int offset; uint32_t value; } exit_frame[] = {
        {0x00, 0x815a}, {0x04, 0x8e18}, {0x08, 0}, {0x0c, 0x815a},
        {0x10, 0}, {0x14, 0}, {0x18, 0x1fbd}, {0x24, 0xffbc},
        {0x2c, 0x582d}, {0x38, 0}, {0x3c, 0xcbd}, {0x4c, 3},
        {0x54, 0x1fbd}, {0x68, 0xccb}, {0x6c, 0x7f2f}
    };
    uint8_t *data = ctx->arena.cpu;
    size_t i;
    for (i = 0; i < PAYLOAD_SIZE; i++) data[i] = 0;
    put32(data, 0x1100, 7);
    put32(data, 0xf750, value);
    put32(data, 0xf754, address);
    put32(data, 0xf75c, 0x10b9);
    put32(data, 0xf768, EMPTY_WPR);
    put32(data, 0xf76c, WPR2_LO);
    put32(data, 0xf774, 0x10b9);
    for (i = 0; i < sizeof(exit_frame) / sizeof(exit_frame[0]); i++)
        put32(data, 0xf78c + exit_frame[i].offset, exit_frame[i].value);
}


static int fire(struct boot_context *ctx, uint32_t address, uint32_t value)
{
    uint32_t control, actual, mailbox, fbif;
    uint64_t metadata = ctx->arena.address + META_OFFSET;
    unsigned int i;
    int result;
    prepare_payload(ctx, address, value);
    if (ctx->io->flush(ctx->io->mmio.context, &ctx->arena)) return CMP_BOOTER_IO_ERROR;
    result = reset_sec2(ctx);
    if (result != CMP_BOOTER_OK) return result;
    result = load_image(ctx);
    if (result != CMP_BOOTER_OK) return result;
    for (i = 0; i < 3; i++)
        if (write_reg(ctx, SEC2 + 0x600 + 4 * i, 4 + i)) return CMP_BOOTER_IO_ERROR;
    if (read_control(ctx, SEC2 + 0x624, &fbif) ||
        write_reg(ctx, SEC2 + 0x624, fbif | 0x80u) ||
        write_reg(ctx, SEC2 + 0x004, UINT32_MAX) ||
        write_reg(ctx, SEC2 + 0x10c, 0) ||
        write_reg(ctx, SEC2 + 0x104, 0) ||
        write_reg(ctx, SEC2 + 0x040, (uint32_t)metadata) ||
        write_reg(ctx, SEC2 + 0x044, (uint32_t)(metadata >> 32)))
        return CMP_BOOTER_IO_ERROR;
    if (read_control(ctx, SEC2 + 0x100, &control)) return CMP_BOOTER_IO_ERROR;
    ctx->running = 1;
    if (write_reg(ctx, SEC2 + ((control & 0x40u) ? 0x130 : 0x100),
                  (control & 0x40u) ? 2u : control | 2u)) return CMP_BOOTER_UNSAFE;
    for (i = 0; i <= 5000; i++) {
        if (read_control(ctx, SEC2 + 0x100, &control)) return CMP_BOOTER_UNSAFE;
        if (control & 0x10u) break;
        if (i != 5000) ctx->io->stall_us(ctx->io->mmio.context, 1000);
    }
    trace(ctx, SEC2 + 0x100, 0x10, control);
    if (i > 5000) return CMP_BOOTER_UNSAFE;
    /* CPU halt does not prove outstanding DMA has relinquished the arena. */
    result = wait_mask(ctx, SEC2 + 0x118, 2u, 2u, 0, 0);
    if (result != CMP_BOOTER_OK) return CMP_BOOTER_UNSAFE;
    ctx->running = 0;
    if (read_control(ctx, SEC2 + 0x040, &mailbox)) return CMP_BOOTER_IO_ERROR;
    trace(ctx, SEC2 + 0x040, 0, mailbox);
    if (alive(ctx) != CMP_BOOTER_OK || read_reg(ctx, address, &actual))
        return CMP_BOOTER_IO_ERROR;
    trace(ctx, address, value, actual);
    if (actual != value) return CMP_BOOTER_VERIFY_FAILED;
    if (read_control(ctx, WPR2_LO, &actual)) return CMP_BOOTER_IO_ERROR;
    trace(ctx, WPR2_LO, EMPTY_WPR, actual);
    if (actual != EMPTY_WPR) return CMP_BOOTER_VERIFY_FAILED;
    if (read_control(ctx, SEC2 + 0x3c4, &actual)) return CMP_BOOTER_IO_ERROR;
    trace(ctx, SEC2 + 0x3c4, 0xff, actual);
    if (actual != 0xffu) return CMP_BOOTER_VERIFY_FAILED;
    /* The re-entrant exit can report 0x31; it is accepted only with all write/cleanup postconditions. */
    return mailbox == 0 || mailbox == 0x31u ? CMP_BOOTER_OK : CMP_BOOTER_VERIFY_FAILED;
}

static int cleanup_wpr2_permissions(struct boot_context *ctx)
{
    static const uint32_t registers[] = {0x001fa814u, 0x001fa818u};
    uint32_t lo, hi, before, expected, actual;
    size_t i;
    if (ctx->running) return CMP_BOOTER_UNSAFE;
    if (read_control(ctx, WPR2_LO, &lo) || read_control(ctx, WPR2_HI, &hi))
        return CMP_BOOTER_IO_ERROR;
    if (lo != EMPTY_WPR || hi != 0) return CMP_BOOTER_VERIFY_FAILED;
    for (i = 0; i < sizeof(registers) / sizeof(registers[0]); ++i) {
        if (read_reg(ctx, registers[i], &before)) return CMP_BOOTER_IO_ERROR;
        expected = before & ~0x00000f00u;
        trace(ctx, registers[i], expected, before);
        if (write_reg(ctx, registers[i], expected) ||
            read_reg(ctx, registers[i], &actual)) return CMP_BOOTER_IO_ERROR;
        trace(ctx, registers[i], expected, actual);
        if (actual != expected) return CMP_BOOTER_VERIFY_FAILED;
    }
    return CMP_BOOTER_OK;
}

static int run_recipe(const cmp_gpu_io *io, uint16_t device, enum booter_recipe recipe)
{
    struct boot_context ctx = {0};
    uint32_t value, permission = 0, target_permission = 0;
    size_t i;
    int result;
    if (!io || !io->mmio.read || !io->mmio.write || !io->stall_us ||
        !io->allocate || !io->flush || !io->release)
        return CMP_BOOTER_UNSUPPORTED;
    ctx.io = io;
    result = alive(&ctx);
    if (result != CMP_BOOTER_OK) return result;
    if (read_control(&ctx, 0x00118234, &value)) return CMP_BOOTER_IO_ERROR;
    if ((value & 0xffu) != 0xffu) return CMP_BOOTER_UNSUPPORTED;
    if (read_control(&ctx, 0x00110100, &value)) return CMP_BOOTER_IO_ERROR;
    if (!(value & 0x30u)) return CMP_BOOTER_UNSUPPORTED;
    if (read_control(&ctx, WPR2_HI, &value)) return CMP_BOOTER_IO_ERROR;
    if (value != 0) return CMP_BOOTER_UNSUPPORTED;
    if (recipe == BOOTER_P2P_PERMISSION) {
        if (read_control(&ctx, WPR2_LO, &value)) return CMP_BOOTER_IO_ERROR;
        if (value != EMPTY_WPR) {
            trace(&ctx, WPR2_LO, EMPTY_WPR, value);
            return CMP_BOOTER_UNSUPPORTED;
        }
        result = read_reg(&ctx, P2P_PLM, &permission);
        if (result != CMP_BOOTER_OK) return result;
        target_permission = permission | P2P_WRITE_LEVELS;
        if (target_permission == permission) {
            trace(&ctx, P2P_PLM, target_permission, permission);
            return CMP_BOOTER_OK;
        }
    }
    if (io->allocate(io->mmio.context, CMP_BOOTER_ARENA_SIZE, &ctx.arena))
        return ctx.arena.cpu ? CMP_BOOTER_UNSAFE : CMP_BOOTER_IO_ERROR;
    if (!ctx.arena.cpu || ctx.arena.size < CMP_BOOTER_ARENA_SIZE ||
        (ctx.arena.address & 0xfffu) || ctx.arena.address > UINT64_MAX - CMP_BOOTER_ARENA_SIZE) {
        result = CMP_BOOTER_IO_ERROR;
        goto cleanup;
    }
    prepare_arena(&ctx, device);
    if (recipe == BOOTER_P2P_PERMISSION) {
        result = fire(&ctx, P2P_PLM, target_permission);
        if (result != CMP_BOOTER_OK) goto cleanup;
        result = fire(&ctx, WPR2_HI, 0);
        if (result != CMP_BOOTER_OK) goto cleanup;
        result = read_reg(&ctx, P2P_PLM, &value);
        if (result != CMP_BOOTER_OK) goto cleanup;
        trace(&ctx, P2P_PLM, target_permission, value);
        if (value != target_permission) result = CMP_BOOTER_VERIFY_FAILED;
        goto cleanup;
    }
    for (i = 0; i < sizeof(preparation) / sizeof(preparation[0]); i++) {
        if (io->mmio.read(io->mmio.context, preparation[i].address, &value)) {
            result = CMP_BOOTER_IO_ERROR;
            goto cleanup;
        }
        if (value == preparation[i].value) continue;
        result = fire(&ctx, preparation[i].address, preparation[i].value);
        if (result != CMP_BOOTER_OK) goto cleanup;
    }
    result = fire(&ctx, WPR1_LO, EMPTY_WPR);
    if (result != CMP_BOOTER_OK) goto cleanup;
    result = fire(&ctx, WPR1_HI, 0);
    if (result != CMP_BOOTER_OK) goto cleanup;
    result = fire(&ctx, WPR2_HI, 0);
    if (result != CMP_BOOTER_OK) goto cleanup;
    if (alive(&ctx) != CMP_BOOTER_OK) result = CMP_BOOTER_IO_ERROR;
cleanup:
    /* Each SEC2 invocation can recreate WPR2 permissions. */
    if (result == CMP_BOOTER_OK && !ctx.running)
        result = cleanup_wpr2_permissions(&ctx);
    /* Outstanding DMA must not be allowed to overwrite reallocated memory. */
    if (ctx.running) return CMP_BOOTER_UNSAFE;
    if (io->release(io->mmio.context, &ctx.arena)) return CMP_BOOTER_UNSAFE;
    return result;
}

int cmp_booter_prepare(const cmp_gpu_io *io, uint16_t device)
{
    return run_recipe(io, device, BOOTER_PREPARATION);
}

int cmp_booter_enable_p2p(const cmp_gpu_io *io, uint16_t device)
{
    return run_recipe(io, device, BOOTER_P2P_PERMISSION);
}
