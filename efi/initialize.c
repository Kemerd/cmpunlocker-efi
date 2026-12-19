#include "initialize.h"

#define TRY(operation) do { int result = (operation); if (result != 0) return result; } while (0)

static int read_register(const cmp_gpu_io *io, uint32_t address, uint32_t *value)
{
    if (io->mmio.read(io->mmio.context, address, value) != 0)
        return CMP_INITIALIZE_IO_ERROR;
    if (*value == 0xffffffffU || (*value & 0xfff00000U) == 0xbad00000U)
        return CMP_INITIALIZE_IO_ERROR;
    return CMP_INITIALIZE_OK;
}

static int write_register(const cmp_gpu_io *io, uint32_t address, uint32_t value)
{
    return io->mmio.write(io->mmio.context, address, value) == 0
        ? CMP_INITIALIZE_OK : CMP_INITIALIZE_IO_ERROR;
}

static int write_checked(const cmp_gpu_io *io, uint32_t address, uint32_t value,
                         uint32_t mask)
{
    uint32_t actual = UINT32_MAX;
    int result = write_register(io, address, value);
    if (result == CMP_INITIALIZE_OK)
        result = read_register(io, address, &actual);
    if (io->mmio.trace)
        io->mmio.trace(io->mmio.context, address, value, actual, 0);
    if (result != CMP_INITIALIZE_OK)
        return result;
    return (actual & mask) == (value & mask)
        ? CMP_INITIALIZE_OK : CMP_INITIALIZE_VERIFY_FAILED;
}

static int poll_register(const cmp_gpu_io *io, uint32_t address, uint32_t mask,
                         uint32_t expected, unsigned attempts, uint32_t delay)
{
    uint32_t value = UINT32_MAX;
    int result = CMP_INITIALIZE_TIMEOUT;
    unsigned i;
    for (i = 0; i < attempts; ++i) {
        value = UINT32_MAX;
        result = read_register(io, address, &value);
        if (result != CMP_INITIALIZE_OK)
            break;
        if ((value & mask) == expected)
            return CMP_INITIALIZE_OK;
        io->stall_us(io->mmio.context, delay);
    }
    if (io->mmio.trace)
        io->mmio.trace(io->mmio.context, address, expected, value, 0);
    return result == CMP_INITIALIZE_OK ? CMP_INITIALIZE_TIMEOUT : result;
}

static int speed_select(const cmp_gpu_io *io)
{
    TRY(write_checked(io, 0x0082381cU, 0x88888888U, 0xffffffffU));
    return write_checked(io, 0x00823820U, 8U, 0xffffffffU);
}

static int repair_nafll(const cmp_gpu_io *io, uint32_t disabled)
{
    static const uint32_t clone_offsets[] = {
        0x204U, 0x208U, 0x20cU, 0x210U, 0x214U,
        0x218U, 0x21cU, 0x220U, 0x224U, 0x254U, 0x258U
    };
    uint32_t cfg[8] = {0}, clone[sizeof(clone_offsets) / sizeof(clone_offsets[0])], repair = 0;
    unsigned g, i, reference = 8;
    for (g = 0; g < 8; ++g) {
        uint32_t selected;
        if (disabled & (1U << g))
            continue;
        TRY(read_register(io, 0x001e0200U + g * 0x400U, &cfg[g]));
        TRY(read_register(io, 0x001e0054U + g * 0x400U, &selected));
        if ((cfg[g] & 0x10003U) == 0x10001U && (selected & 1U)) {
            if (reference == 8)
                reference = g;
        } else {
            repair |= 1U << g;
        }
    }
    if (!repair)
        return CMP_INITIALIZE_OK;
    if (reference == 8)
        return CMP_INITIALIZE_VERIFY_FAILED;
    for (i = 0; i < sizeof(clone_offsets) / sizeof(clone_offsets[0]); ++i)
        TRY(read_register(io, 0x001e0000U + reference * 0x400U + clone_offsets[i],
                          &clone[i]));
    for (g = 0; g < 8; ++g) {
        uint32_t base = 0x001e0000U + g * 0x400U;
        uint32_t enable = 1U | (cfg[reference] & 0xfff00000U);
        if (!(repair & (1U << g)))
            continue;
        /* CFG1 bits 19:16 are live lock/DVCO status, not writable controls. */
        TRY(write_checked(io, base + 0x200U, 0x40U, 0xfff0ffffU));
        for (i = 0; i < sizeof(clone_offsets) / sizeof(clone_offsets[0]); ++i)
            TRY(write_checked(io, base + clone_offsets[i], clone[i], 0xffffffffU));
        TRY(write_checked(io, base + 0x200U, enable, 0xfff0ffffU));
        TRY(poll_register(io, base + 0x200U, 0x10001U, 0x10001U, 500, 10000));
        TRY(write_checked(io, base + 0x58U, 5U, 0xffffffffU));
        TRY(write_checked(io, base + 0x44U, 3U, 0xffffffffU));
        TRY(poll_register(io, base + 0x54U, 1U, 1U, 1000, 100));
        TRY(poll_register(io, base + 0x200U, 0x10001U, 0x10001U, 500, 10000));
    }
    return CMP_INITIALIZE_OK;
}

int cmp_repair_nafll(const cmp_config *config, const cmp_gpu_io *io)
{
    uint32_t disabled;
    if (!config)
        return CMP_INITIALIZE_UNSUPPORTED;
    if (!io || !io->mmio.read || !io->mmio.write || !io->stall_us)
        return CMP_INITIALIZE_IO_ERROR;
    TRY(read_register(io, 0x00820350U, &disabled));
    if ((disabled & ~0xffU) || disabled == 0xffU)
        return CMP_INITIALIZE_VERIFY_FAILED;
    return repair_nafll(io, disabled);
}

static int enumerate_ring(const cmp_gpu_io *io, unsigned active)
{
    static const uint32_t addresses[] = {
        0x00120050U, 0x00120078U, 0x00120058U, 0x0012005cU
    };
    uint32_t values[4], expected[4] = {1U, active, 0U, 0U};
    unsigned i;
    int result = poll_register(io, 0x0012004cU, 0x3fU, 0U, 10000, 100);
    if (result == CMP_INITIALIZE_OK)
        result = write_register(io, 0x0012004cU, 4U);
    if (result == CMP_INITIALIZE_OK)
        result = poll_register(io, 0x0012004cU, 0x3fU, 0U, 10000, 100);
    for (i = 0; i < 4; ++i) {
        int diagnostic_result;
        values[i] = UINT32_MAX;
        diagnostic_result = read_register(io, addresses[i], &values[i]);
        if (io->mmio.trace)
            io->mmio.trace(io->mmio.context, addresses[i], expected[i], values[i], 0);
        if (result == CMP_INITIALIZE_OK)
            result = diagnostic_result;
    }
    if (result != CMP_INITIALIZE_OK)
        return result;
    if (!(values[0] & 1U) || (values[1] & 0x1fU) != active)
        return CMP_INITIALIZE_VERIFY_FAILED;
    return CMP_INITIALIZE_OK;
}

static int verify_mig_tpc_constraints(const cmp_gpu_io *io, uint32_t disabled,
                                      const uint32_t opt[8], const uint32_t ctrl[8])
{
    unsigned g;
    for (g = 0; g < 8; ++g) {
        uint32_t actual_opt, actual_ctrl, status, ctrl_again;
        if (disabled & (1U << g))
            continue;
        TRY(read_register(io, 0x00820838U + g * 4U, &actual_ctrl));
        TRY(read_register(io, 0x00820760U + g * 4U, &actual_opt));
        TRY(read_register(io, 0x00820c38U + g * 4U, &status));
        TRY(read_register(io, 0x00820838U + g * 4U, &ctrl_again));
        if (io->mmio.trace)
            io->mmio.trace(io->mmio.context, 0x00820c38U + g * 4U,
                           opt[g] | ctrl[g], status, 0);
        if (actual_ctrl != ctrl[g] || ctrl_again != ctrl[g] ||
            actual_opt != opt[g] || status != (opt[g] | ctrl[g]))
            return CMP_INITIALIZE_VERIFY_FAILED;
    }
    return CMP_INITIALIZE_OK;
}

static int initialize_topology(const cmp_config *config, const cmp_gpu_io *io)
{
    uint32_t disabled, pes, reset, opt[8], ctrl[8] = {0};
    int preserve_ctrl = config->mig_prepare == 1;
    unsigned g, active = 0;
    TRY(read_register(io, 0x00820350U, &disabled));
    if (disabled & ~0xffU)
        return CMP_INITIALIZE_VERIFY_FAILED;
    if ((config->present & (1U << CMP_FIELD_GPC)) &&
        disabled != config->values[CMP_FIELD_GPC])
        return CMP_INITIALIZE_VERIFY_FAILED;
    for (g = 0; g < 8; ++g) {
        if (disabled & (1U << g))
            continue;
        ++active;
        TRY(read_register(io, 0x00820760U + g * 4U, &opt[g]));
        if (opt[g] > 0xffU || opt[g] == 0xffU)
            return CMP_INITIALIZE_VERIFY_FAILED;
        if ((config->present & (1U << (CMP_FIELD_TPC0 + g))) &&
            opt[g] != config->values[CMP_FIELD_TPC0 + g])
            return CMP_INITIALIZE_VERIFY_FAILED;
        if (preserve_ctrl) {
            uint32_t again;
            TRY(read_register(io, 0x00820838U + g * 4U, &ctrl[g]));
            TRY(read_register(io, 0x00820838U + g * 4U, &again));
            if (ctrl[g] != again || (ctrl[g] & ~0xffU) ||
                (opt[g] | ctrl[g]) == 0xffU)
                return CMP_INITIALIZE_VERIFY_FAILED;
        }
    }
    if (!active)
        return CMP_INITIALIZE_VERIFY_FAILED;
    TRY(read_register(io, 0x00820690U, &pes));
    for (g = 0; g < 8; ++g)
        if (!(disabled & (1U << g)))
            pes &= ~(7U << (g * 3U));
    TRY(write_checked(io, 0x00820690U, pes, 0xffffffffU));
    TRY(read_register(io, 0x00120060U, &reset));
    TRY(write_checked(io, 0x00120060U, reset | 1U, 0xffffffffU));
    io->stall_us(io->mmio.context, 100);
    TRY(write_checked(io, 0x00120060U, reset & ~1U, 0xffffffffU));
    io->stall_us(io->mmio.context, 100);
    TRY(enumerate_ring(io, active));
    /* GA100 MIG software TPC floorsweeping resides in CTRL and survives
     * partition destruction. Preserve it rather than force STATUS back to OPT. */
    if (preserve_ctrl)
        TRY(verify_mig_tpc_constraints(io, disabled, opt, ctrl));
    for (g = 0; !preserve_ctrl && g < 8; ++g) {
        uint32_t status, override;
        if (disabled & (1U << g))
            continue;
        TRY(read_register(io, 0x00820c38U + g * 4U, &status));
        if ((status & 0xffU) == opt[g])
            continue;
        TRY(read_register(io, 0x00820a40U + g * 4U, &override));
        TRY(write_register(io, 0x00820a40U + g * 4U, 0xffU));
        TRY(poll_register(io, 0x00820c38U + g * 4U, 0xffU, opt[g], 1000, 100));
        TRY(read_register(io, 0x00820760U + g * 4U, &status));
        if (status != opt[g])
            return CMP_INITIALIZE_VERIFY_FAILED;
    }
    TRY(repair_nafll(io, disabled));
    TRY(speed_select(io));
    if (preserve_ctrl)
        TRY(verify_mig_tpc_constraints(io, disabled, opt, ctrl));
    return CMP_INITIALIZE_OK;
}

/* The masks were replayed before the card's own start-up, which enumerated the ring
 * with them. Only check the result and re-strobe a stale TPC status latch. */
static int settle_topology(const cmp_config *config, const cmp_gpu_io *io)
{
    uint32_t disabled, opt, status;
    unsigned g;
    TRY(read_register(io, 0x00820350U, &disabled));
    if ((disabled & ~0xffU) || disabled == 0xffU ||
        ((config->present & (1U << CMP_FIELD_GPC)) &&
         disabled != config->values[CMP_FIELD_GPC]))
        return CMP_INITIALIZE_VERIFY_FAILED;
    for (g = 0; g < 8; ++g) {
        if (disabled & (1U << g))
            continue;
        TRY(read_register(io, 0x00820760U + g * 4U, &opt));
        if (opt >= 0xffU || ((config->present & (1U << (CMP_FIELD_TPC0 + g))) &&
                             opt != config->values[CMP_FIELD_TPC0 + g]))
            return CMP_INITIALIZE_VERIFY_FAILED;
        TRY(read_register(io, 0x00820c38U + g * 4U, &status));
        if ((status & 0xffU) == opt)
            continue;
        TRY(write_register(io, 0x00820a40U + g * 4U, 0xffU));
        TRY(poll_register(io, 0x00820c38U + g * 4U, 0xffU, opt, 1000, 100));
    }
    TRY(repair_nafll(io, disabled));
    return speed_select(io);
}

int cmp_initialize_memory(const cmp_config *config, const cmp_gpu_io *io)
{
    uint32_t cfg1, lmr, disabled;
    unsigned station;
    if (!config)
        return CMP_INITIALIZE_UNSUPPORTED;
    if (!config->initialize)
        return CMP_INITIALIZE_OK;
    if (config->initialize != 1)
        return CMP_INITIALIZE_UNSUPPORTED;
    if (!io || !io->mmio.read || !io->mmio.write || !io->stall_us)
        return CMP_INITIALIZE_IO_ERROR;
    cfg1 = 0x02669000U;
    lmr = 0x28aU;
    TRY(read_register(io, 0x00820368U, &disabled));
    if ((disabled & ~0xffffffU) || disabled == 0xffffffU)
        return CMP_INITIALIZE_VERIFY_FAILED;
    if (config->vram48) {
        uint32_t fbp;
        TRY(read_register(io, 0x00820364U, &fbp));
        if (disabled || fbp)
            return CMP_INITIALIZE_VERIFY_FAILED;
        lmr = 0x30aU;
    }
    TRY(speed_select(io));
    TRY(write_checked(io, 0x009a0204U, cfg1, 0xffffffffU));
    for (station = 0; station < 24; ++station) {
        uint32_t value, address = 0x00900204U + station * 0x4000U;
        if (disabled & (1U << station))
            continue;
        TRY(read_register(io, address, &value));
        TRY(write_checked(io, address, cfg1, 0xffffffffU));
    }
    TRY(write_checked(io, 0x00100ce0U, lmr, 0xffffffffU));
    return CMP_INITIALIZE_OK;
}

int cmp_initialize_topology(const cmp_config *config, const cmp_gpu_io *io)
{
    if (!config)
        return CMP_INITIALIZE_UNSUPPORTED;
    if (!config->initialize)
        return CMP_INITIALIZE_OK;
    if (config->initialize != 1)
        return CMP_INITIALIZE_UNSUPPORTED;
    if (!io || !io->mmio.read || !io->mmio.write || !io->stall_us)
        return CMP_INITIALIZE_IO_ERROR;
    if (config->vram48)
        TRY(settle_topology(config, io));
    else if (config->present & 0x1ffU)
        TRY(initialize_topology(config, io));
    else if (config->nafll_repair)
        TRY(cmp_repair_nafll(config, io));
    return CMP_INITIALIZE_OK;
}

static int tpc_bad_value(uint32_t value)
{
    return value == UINT32_MAX || (value & 0xfff00000U) == 0xbad00000U;
}

static int tpc_candidate(const cmp_gpu_io *io, unsigned g, uint32_t *opt,
                         int post)
{
    uint32_t status, override;
    if (io->mmio.read(io->mmio.context, 0x00820760U + g * 4U, opt))
        return CMP_INITIALIZE_IO_ERROR;
    if (tpc_bad_value(*opt) || *opt == 0xffU)
        return 1;
    if (*opt > 0xffU)
        return CMP_INITIALIZE_VERIFY_FAILED;
    if (io->mmio.read(io->mmio.context, 0x00820c38U + g * 4U, &status) ||
        io->mmio.read(io->mmio.context, 0x00820a40U + g * 4U, &override))
        return CMP_INITIALIZE_IO_ERROR;
    if (tpc_bad_value(status) || tpc_bad_value(override) ||
        (post && status == 0xffU))
        return 1;
    if (status > 0xffU || override > 0xffU)
        return CMP_INITIALIZE_VERIFY_FAILED;
    return CMP_INITIALIZE_OK;
}

static int tpc_strobe(const cmp_gpu_io *io, unsigned g, uint32_t opt)
{
    uint32_t actual;
    TRY(write_checked(io, 0x00820a40U + g * 4U, 0xffU, 0xffffffffU));
    TRY(read_register(io, 0x00820c38U + g * 4U, &actual));
    if (actual >= 0xffU)
        return CMP_INITIALIZE_VERIFY_FAILED;
    TRY(read_register(io, 0x00820760U + g * 4U, &actual));
    return actual == opt ? CMP_INITIALIZE_OK : CMP_INITIALIZE_VERIFY_FAILED;
}

static int tpc_transaction_read(void *context, uint32_t address, uint32_t *value)
{
    return read_register(context, address, value);
}

static int tpc_transaction_write(void *context, uint32_t address, uint32_t value)
{
    return write_register(context, address, value);
}

static void tpc_transaction_trace(void *context, uint32_t address, uint32_t expected,
                                  uint32_t actual, int rollback)
{
    const cmp_gpu_io *io = context;
    if (io->mmio.trace)
        io->mmio.trace(io->mmio.context, address, expected, actual, rollback);
}

int cmp_apply_tpc_actions(const cmp_config *config, const cmp_gpu_io *io)
{
    cmp_config relative = {0};
    uint32_t disabled, value, opt[8] = {0}, live = 0;
    unsigned g;
    int clear, result;
    if (!config)
        return CMP_INITIALIZE_UNSUPPORTED;
    clear = config->tpc_clear || config->tpc_clear2;
    if (config->reconfig_force > 1 || config->tpc128 > 1 ||
        (config->reconfig_force && !clear) || (clear && (config->present & 0x1ffU)))
        return CMP_INITIALIZE_UNSUPPORTED;
    if (!clear && !config->tpc128)
        return CMP_INITIALIZE_OK;
    if (!io || !io->mmio.read || !io->mmio.write)
        return CMP_INITIALIZE_IO_ERROR;
    TRY(read_register(io, 0x00820084U, &value));
    if (value & 1U)
        return CMP_INITIALIZE_UNSUPPORTED;
    TRY(read_register(io, 0x00118234U, &value));
    if ((value & 0xffU) != 0xffU)
        return CMP_INITIALIZE_UNSUPPORTED;
    TRY(read_register(io, 0x00820350U, &disabled));
    if (disabled > 0xffU || disabled == 0xffU)
        return CMP_INITIALIZE_VERIFY_FAILED;
    relative = *config;
    for (g = 0; g < 8; ++g) {
        uint32_t mask = (g < 4 ? config->tpc_clear >> (g * 8U) :
                         config->tpc_clear2 >> ((g - 4) * 8U)) & 0xffU;
        if (!clear && (g < 4 || g > 5))
            continue;
        if (disabled & (1U << g)) {
            if (mask)
                return CMP_INITIALIZE_VERIFY_FAILED;
            continue;
        }
        result = tpc_candidate(io, g, &opt[g], 0);
        if (result < 0)
            return result;
        if (result != CMP_INITIALIZE_OK) {
            if (mask)
                return CMP_INITIALIZE_VERIFY_FAILED;
            continue;
        }
        live |= 1U << g;
        if (mask) {
            relative.present |= 1U << (CMP_FIELD_TPC0 + g);
            relative.values[CMP_FIELD_TPC0 + g] = opt[g] & ~mask;
        }
    }
    if (clear) {
        cmp_io transaction_io = {
            (void *)io, tpc_transaction_read, tpc_transaction_write, tpc_transaction_trace
        };
        /* A strobe is not reversible; finish preflight before touching any station. */
        for (g = 0; g < 8; ++g)
            if (live & (1U << g))
                TRY(tpc_strobe(io, g, opt[g]));
        result = cmp_apply_fuses(&relative, &transaction_io);
        if (result == CMP_FUSES_ROLLBACK_FAILED)
            return CMP_INITIALIZE_ROLLBACK_FAILED;
        if (result == CMP_FUSES_UNSUPPORTED)
            return CMP_INITIALIZE_UNSUPPORTED;
        if (result == CMP_FUSES_IO_ERROR)
            return CMP_INITIALIZE_IO_ERROR;
        if (result != CMP_FUSES_OK)
            return CMP_INITIALIZE_VERIFY_FAILED;
        for (g = 0; g < 8 && config->reconfig_force; ++g) {
            if (disabled & (1U << g))
                continue;
            result = tpc_candidate(io, g, &opt[g], 1);
            if (result < 0)
                return result;
            if (result == CMP_INITIALIZE_OK)
                TRY(tpc_strobe(io, g, opt[g]));
        }
    }
    if (config->tpc128) {
        for (g = 4; g <= 5; ++g) {
            if (disabled & (1U << g))
                continue;
            result = tpc_candidate(io, g, &opt[g], 0);
            if (result < 0)
                return result;
            if (result == CMP_INITIALIZE_OK)
                TRY(tpc_strobe(io, g, opt[g]));
        }
    }
    return CMP_INITIALIZE_OK;
}
