#include "fuses.h"

#define EN_SW_OVERRIDE 0x00820040u
#define DISABLE_SW_OVERRIDE 0x00820084u
#define GFW_STATUS 0x00118234u

static const struct {
    unsigned int field;
    uint32_t cp;
    uint32_t opt;
    uint32_t mask;
    unsigned int shift;
    uint32_t invert;
} fuse_regs[] = {
    { CMP_FIELD_GPC,      0x0082022c, 0x00820350, 0x000000ff, 0, 0 },
    { CMP_FIELD_TPC0,     0x00820230, 0x00820760, 0x000000ff, 0, 0 },
    { CMP_FIELD_TPC1,     0x00820504, 0x00820764, 0x000000ff, 0, 0 },
    { CMP_FIELD_TPC2,     0x008205f4, 0x00820768, 0x000000ff, 0, 0 },
    { CMP_FIELD_TPC3,     0x008205a0, 0x0082076c, 0x000000ff, 0, 0 },
    { CMP_FIELD_TPC4,     0x008204c4, 0x00820770, 0x000000ff, 0, 0 },
    { CMP_FIELD_TPC5,     0x008204cc, 0x00820774, 0x000000ff, 0, 0 },
    { CMP_FIELD_TPC6,     0x00820b8c, 0x00820778, 0x000000ff, 0, 0 },
    { CMP_FIELD_TPC7,     0x00820b88, 0x0082077c, 0x000000ff, 0, 0 },
    /* Enabling CP selection also selects NVLink CP; seed it from OPT unchanged. */
    { CMP_FIELD_NVLINK_PRESERVE, 0x00820688, 0x00820684, 0x0000ffff, 0, 0 },
    { CMP_FIELD_GEN3,     0,          0x00820250, 0x00000001, 0, 0 },
    { CMP_FIELD_GEN3,     0,          0x00820580, 0x00000001, 0, 0 },
    { CMP_FIELD_GEN4,     0,          0x00820520, 0x02000000, 25, 0 },
    { CMP_FIELD_GEN4,     0,          0x00088708, 0x00200000, 21, 0x00200000 },
    { CMP_FIELD_GEN3_DISABLE,      0, 0x00820250, 0x00000001, 0, 0 },
    { CMP_FIELD_GEN3_BOOT_DISABLE, 0, 0x00820580, 0x00000001, 0, 0 },
    /* The secure-only P2P PLM fuse is active high; p2p=1 clears it. */
    { CMP_FIELD_P2P,               0, 0x00821030, 0x00000001, 0, 0x00000001 },
    { CMP_FIELD_DEV_ID,         0, 0x008204d8, 0x0000ffff, 0, 0 },
    { CMP_FIELD_IDDQ,           0, 0x008202d4, UINT32_MAX, 0, 0 },
    { CMP_FIELD_SPEEDO,         0, 0x008204a8, UINT32_MAX, 0, 0 },
    { CMP_FIELD_SPEEDO,         0, 0x008204ac, UINT32_MAX, 0, 0 },
};

#define FUSE_REG_COUNT (sizeof(fuse_regs) / sizeof(fuse_regs[0]))

struct saved_reg {
    uint32_t offset;
    uint32_t before;
    uint32_t expected;
    uint32_t mask;
    int touched;
};

struct write_step {
    unsigned int reg;
    uint32_t value;
};

struct transaction {
    struct saved_reg regs[1 + 2 * FUSE_REG_COUNT];
    struct write_step steps[1 + 3 * FUSE_REG_COUNT];
    unsigned int reg_count;
    unsigned int step_count;
};

static int read_value(const cmp_io *io, uint32_t offset, uint32_t *value)
{
    *value = UINT32_MAX;
    if (io->read(io->context, offset, value) != 0)
        return CMP_FUSES_IO_ERROR;
    if (*value == UINT32_MAX || (*value >> 16) == 0xbadf)
        return CMP_FUSES_IO_ERROR;
    return CMP_FUSES_OK;
}

static int plan_write(struct transaction *tx, const cmp_io *io,
                      uint32_t offset, uint32_t mask, uint32_t value)
{
    unsigned int i;
    struct saved_reg *reg;
    for (i = 0; i < tx->reg_count; ++i)
        if (tx->regs[i].offset == offset)
            break;
    reg = &tx->regs[i];
    if (i == tx->reg_count) {
        if (read_value(io, offset, &reg->before) != CMP_FUSES_OK)
            return CMP_FUSES_IO_ERROR;
        reg->offset = offset;
        reg->mask = mask;
        reg->expected = reg->before;
        reg->touched = 0;
        ++tx->reg_count;
    }
    reg->expected = (reg->expected & ~mask) | (value & mask);
    tx->steps[tx->step_count].reg = i;
    tx->steps[tx->step_count].value = reg->expected;
    ++tx->step_count;
    return CMP_FUSES_OK;
}

static int verify(const cmp_io *io, uint32_t offset, uint32_t expected,
                  uint32_t mask, int rollback)
{
    uint32_t actual;
    int result = read_value(io, offset, &actual);
    if (io->trace != NULL)
        io->trace(io->context, offset, expected, actual, rollback);
    if (result != CMP_FUSES_OK)
        return result;
    return ((actual ^ expected) & mask) == 0 ?
        CMP_FUSES_OK : CMP_FUSES_VERIFY_FAILED;
}

static int restore_reg(struct saved_reg *reg, const cmp_io *io)
{
    int write_result = io->write(io->context, reg->offset, reg->before);
    int read_result = verify(io, reg->offset, reg->before, UINT32_MAX, 1);
    reg->touched = 0;
    return write_result == 0 && read_result == CMP_FUSES_OK;
}

static int rollback(struct transaction *tx, const cmp_io *io,
                    unsigned int attempted, int failure)
{
    int complete = 1;
    while (attempted != 0) {
        struct saved_reg *reg = &tx->regs[tx->steps[--attempted].reg];
        if (reg->touched && !restore_reg(reg, io))
            complete = 0;
    }
    return complete ? failure : CMP_FUSES_ROLLBACK_FAILED;
}

int cmp_apply_fuses(const cmp_config *config, const cmp_io *io)
{
    struct transaction tx = { 0 };
    uint32_t value;
    unsigned int i;
    int result;
    int has_cp = 0;

    if (config == NULL)
        return CMP_FUSES_UNSUPPORTED;
    if (config->present == 0 && !config->initialize)
        return CMP_FUSES_OK;
    if (config->present & ~CMP_PREBOOT_FIELDS)
        return CMP_FUSES_UNSUPPORTED;
    if ((config->present & (UINT32_C(1) << CMP_FIELD_DEV_ID)) &&
        config->values[CMP_FIELD_DEV_ID] == 0)
        return CMP_FUSES_UNSUPPORTED;
    for (i = 0; i < sizeof(fuse_regs) / sizeof(fuse_regs[0]); ++i) {
        if (!(config->present & (1u << fuse_regs[i].field)))
            continue;
        if (config->values[fuse_regs[i].field] &
            ~(fuse_regs[i].mask >> fuse_regs[i].shift))
            return CMP_FUSES_UNSUPPORTED;
        if (fuse_regs[i].cp != 0)
            has_cp = 1;
    }
    if (io == NULL || io->read == NULL || io->write == NULL)
        return CMP_FUSES_IO_ERROR;
    if (read_value(io, DISABLE_SW_OVERRIDE, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    if (value & 1u)
        return CMP_FUSES_UNSUPPORTED;
    if (read_value(io, GFW_STATUS, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    if ((value & 0xffu) != 0xffu)
        return CMP_FUSES_UNSUPPORTED;

    if (read_value(io, EN_SW_OVERRIDE, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    if (!(value & 1u)) {
        if (plan_write(&tx, io, EN_SW_OVERRIDE, 1u, 1u) != CMP_FUSES_OK)
            return CMP_FUSES_IO_ERROR;
        if (has_cp) {
            /* Snapshot OPT before enabling the selector can change its readback. */
            for (i = 0; i < sizeof(fuse_regs) / sizeof(fuse_regs[0]); ++i) {
                if (fuse_regs[i].cp == 0)
                    continue;
                if (read_value(io, fuse_regs[i].opt, &value) != CMP_FUSES_OK ||
                    plan_write(&tx, io, fuse_regs[i].cp, fuse_regs[i].mask,
                               value) != CMP_FUSES_OK)
                    return CMP_FUSES_IO_ERROR;
            }
        }
    }
    for (i = 0; i < sizeof(fuse_regs) / sizeof(fuse_regs[0]); ++i) {
        if (!(config->present & (1u << fuse_regs[i].field)))
            continue;
        value = (config->values[fuse_regs[i].field] << fuse_regs[i].shift) ^
            fuse_regs[i].invert;
        if (fuse_regs[i].cp != 0 &&
            plan_write(&tx, io, fuse_regs[i].cp, fuse_regs[i].mask,
                       value) != CMP_FUSES_OK)
            return CMP_FUSES_IO_ERROR;
        if (plan_write(&tx, io, fuse_regs[i].opt, fuse_regs[i].mask,
                       value) != CMP_FUSES_OK)
            return CMP_FUSES_IO_ERROR;
    }

    for (i = 0; i < tx.step_count; ++i) {
        struct saved_reg *reg = &tx.regs[tx.steps[i].reg];
        reg->touched = 1;
        result = io->write(io->context, reg->offset, tx.steps[i].value);
        if (result != 0)
            return rollback(&tx, io, i + 1, CMP_FUSES_IO_ERROR);
        result = verify(io, reg->offset, tx.steps[i].value, reg->mask, 0);
        if (result != CMP_FUSES_OK)
            return rollback(&tx, io, i + 1, result);
    }
    for (i = 0; i < sizeof(fuse_regs) / sizeof(fuse_regs[0]); ++i) {
        if (!(config->present & (1u << fuse_regs[i].field)))
            continue;
        value = (config->values[fuse_regs[i].field] << fuse_regs[i].shift) ^
            fuse_regs[i].invert;
        result = verify(io, fuse_regs[i].opt, value, fuse_regs[i].mask, 0);
        if (result != CMP_FUSES_OK)
            return rollback(&tx, io, tx.step_count, result);
    }
    return CMP_FUSES_OK;
}

#define CAP_FLOORSWEEP_PERMISSION 0x008200dcu
#define CAP_OPT_PERMISSION 0x008200fcu

enum capability_register {
    CAP_SYS_PIPE, CAP_VGX, CAP_CP, CAP_DEFECTIVE, CAP_CTRL, CAP_SMC,
    CAP_STATUS, CAP_REGISTER_COUNT
};

static const uint32_t capability_offsets[CAP_REGISTER_COUNT] = {
    0x008203a4u, 0x00820510u, 0x008203a8u, 0x008203acu,
    0x00820bc4u, 0x0082029cu, 0x00820e30u
};

static int capability_read(const cmp_io *io, uint32_t offset, uint32_t *value)
{
    *value = UINT32_MAX;
    if (io->read(io->context, offset, value) || (*value >> 16) == 0xbadfu)
        return CMP_FUSES_IO_ERROR;
    return CMP_FUSES_OK;
}

static int capability_device(const cmp_io *io)
{
    uint32_t value;
    if (read_value(io, 0, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    if ((value & 0xfff00000u) != 0x17000000u)
        return CMP_FUSES_UNSUPPORTED;
    if (read_value(io, 0x00088000u, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    if ((value & 0xffffu) != 0x10deu)
        return CMP_FUSES_UNSUPPORTED;
    return CMP_FUSES_OK;
}

static int capability_guard(const cmp_config *config, const cmp_io *io)
{
    uint32_t value;
    uint32_t floorsweep = config->mig_prepare ? 0x11u : 1u;
    uint32_t opt = 1u;
    if (read_value(io, EN_SW_OVERRIDE, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    if (!(value & 1u))
        return CMP_FUSES_UNSUPPORTED;
    if (read_value(io, DISABLE_SW_OVERRIDE, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    if (value & 1u)
        return CMP_FUSES_UNSUPPORTED;
    if (read_value(io, GFW_STATUS, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    if ((value & 0xffu) != 0xffu)
        return CMP_FUSES_UNSUPPORTED;
    /* GA100 PLM level-zero read/write enables are bits 0/4; all ones is valid. */
    if (capability_read(io, CAP_FLOORSWEEP_PERMISSION, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    if ((value & floorsweep) != floorsweep)
        return CMP_FUSES_UNSUPPORTED;
    if (capability_read(io, CAP_OPT_PERMISSION, &value) != CMP_FUSES_OK)
        return CMP_FUSES_IO_ERROR;
    return (value & opt) == opt ? CMP_FUSES_OK : CMP_FUSES_UNSUPPORTED;
}

static int capability_verify(const cmp_io *io, const uint32_t *expected, int restoring)
{
    unsigned int i;
    int result, failure = CMP_FUSES_OK;
    uint32_t actual;
    for (i = 0; i < CAP_REGISTER_COUNT; ++i) {
        result = capability_read(io, capability_offsets[i], &actual);
        if (io->trace)
            io->trace(io->context, capability_offsets[i], expected[i], actual, restoring);
        if (result != CMP_FUSES_OK)
            failure = result;
        else if (actual != expected[i] && failure == CMP_FUSES_OK)
            failure = CMP_FUSES_VERIFY_FAILED;
    }
    return failure;
}

static int capability_rollback(const cmp_config *config, const cmp_io *io,
                               const uint32_t *before, unsigned int touched, int failure)
{
    unsigned int i = 2;
    int complete = 1;
    while (i--) {
        if (!(touched & (1u << i)))
            continue;
        if (capability_guard(config, io) != CMP_FUSES_OK)
            return CMP_FUSES_ROLLBACK_FAILED;
        if (io->write(io->context, capability_offsets[i], before[i]))
            complete = 0;
    }
    if (capability_verify(io, before, 1) != CMP_FUSES_OK ||
        capability_guard(config, io) != CMP_FUSES_OK)
        complete = 0;
    return complete ? failure : CMP_FUSES_ROLLBACK_FAILED;
}

int cmp_prepare_capabilities(const cmp_config *config, const cmp_io *io)
{
    uint32_t before[CAP_REGISTER_COUNT], expected[CAP_REGISTER_COUNT], targets[2], constraints;
    unsigned int i, touched = 0;
    int result;
    if (!config)
        return CMP_FUSES_UNSUPPORTED;
    if (!config->mig_prepare)
        return CMP_FUSES_OK;
    if (config->mig_prepare > 1)
        return CMP_FUSES_UNSUPPORTED;
    if (!io || !io->read || !io->write)
        return CMP_FUSES_IO_ERROR;
    result = capability_device(io);
    if (result != CMP_FUSES_OK)
        return result;
    result = capability_guard(config, io);
    if (result != CMP_FUSES_OK)
        return result;
    for (i = 0; i < CAP_REGISTER_COUNT; ++i) {
        result = capability_read(io, capability_offsets[i], &before[i]);
        if (result != CMP_FUSES_OK)
            return result;
        expected[i] = before[i];
    }
    result = capability_verify(io, before, 0);
    if (result != CMP_FUSES_OK)
        return result;
    targets[CAP_SYS_PIPE] = before[CAP_SYS_PIPE];
    targets[CAP_VGX] = before[CAP_VGX];
    if (config->mig_prepare) {
        if (before[CAP_SMC] != 0 ||
            ((before[CAP_CTRL] | before[CAP_STATUS]) & ~0xffu))
            return CMP_FUSES_UNSUPPORTED;
        constraints = (before[CAP_CP] | before[CAP_DEFECTIVE] | before[CAP_CTRL]) & 0xffu;
        if (before[CAP_STATUS] != ((before[CAP_SYS_PIPE] & 0xffu) | constraints))
            return CMP_FUSES_VERIFY_FAILED;
        targets[CAP_SYS_PIPE] = (before[CAP_SYS_PIPE] & ~0xffu) | constraints;
    }
    for (i = 0; i < 2; ++i) {
        result = capability_guard(config, io);
        if (result != CMP_FUSES_OK)
            goto failed;
        result = capability_verify(io, expected, 0);
        if (result != CMP_FUSES_OK)
            goto failed;
        if (targets[i] == before[i])
            continue;
        expected[i] = targets[i];
        touched |= 1u << i;
        if (io->write(io->context, capability_offsets[i], expected[i])) {
            result = CMP_FUSES_IO_ERROR;
            goto failed;
        }
        if (i == CAP_SYS_PIPE)
            expected[CAP_STATUS] = expected[CAP_SYS_PIPE] & 0xffu;
        result = capability_verify(io, expected, 0);
        if (result != CMP_FUSES_OK)
            goto failed;
    }
    result = capability_verify(io, expected, 0);
    if (result == CMP_FUSES_OK)
        result = capability_guard(config, io);
    if (result == CMP_FUSES_OK)
        return CMP_FUSES_OK;
failed:
    return touched ? capability_rollback(config, io, before, touched, result) : result;
}
