#include "pcie.h"

#define LINK_STATUS 0x00088088u
#define NATIVE_LINK_CONTROL2 0x000880a8u
#define IDLE_POLLS 500u
#define TRAIN_POLLS 2000u
#define BIT(n) (UINT32_C(1) << (n))

enum register_index {
    OPT, MISC, CYA, LINK_CONFIG, LINK_CONTROL2, HIERARCHY,
    SAFE_TIMING, XP3G_VAL0, XP3G_OVR0, XP3G_VAL3, XP3G_OVR3, VSEC_DEVICE,
    GEN4_RESTRICTION, GEN4_ENABLE, REGISTER_COUNT
};

static const uint32_t offsets[REGISTER_COUNT] = {
    0x0082057cu, 0x0008841cu, 0x0008c2c0u, 0x0008c040u,
    0x0008c1c0u, 0x00088610u, 0x0008b8c0u,
    0x0008e120u, 0x0008e110u, 0x0008e12cu, 0x0008e11cu, 0x0008860cu,
    0x00820520u, 0x00088708u
};

struct train_plan {
    const cmp_recovery_io *endpoint;
    const cmp_recovery_io *upstream;
    uint32_t saved[REGISTER_COUNT];
    uint32_t touched[REGISTER_COUNT];
    uint32_t tls_offset[2];
    uint32_t tls_saved[2];
    unsigned int tls_touched[2];
    unsigned int restore_order[REGISTER_COUNT + 2];
    unsigned int restore_count;
    unsigned int original_speed;
    unsigned int original_width;
};

static int mmio_read(const cmp_recovery_io *io, uint32_t offset,
                     uint32_t *value)
{
    *value = UINT32_MAX;
    if (io->mmio.read(io->mmio.context, offset, value) != 0 ||
        *value == UINT32_MAX || (*value >> 16) == 0xbadfu)
        return CMP_PCIE_IO_ERROR;
    return CMP_PCIE_OK;
}

static int pci_read(const cmp_recovery_io *io, uint32_t offset,
                    unsigned int width, uint32_t *value)
{
    uint32_t mask = width == 8 ? 0xffu : width == 16 ? 0xffffu : UINT32_MAX;
    *value = UINT32_MAX;
    if (io->pci_read(io->mmio.context, offset, width, value) != 0)
        return CMP_PCIE_IO_ERROR;
    *value &= mask;
    return *value == mask ? CMP_PCIE_IO_ERROR : CMP_PCIE_OK;
}

static int find_pcie(const cmp_recovery_io *io, int upstream,
                     uint32_t *capability)
{
    uint64_t occupied = 0;
    uint32_t header, status, pointer, flags;
    unsigned int steps;
    *capability = 0;
    if (pci_read(io, 0x0eu, 8, &header) != 0 ||
        pci_read(io, 0x06u, 16, &status) != 0 ||
        pci_read(io, 0x34u, 8, &pointer) != 0)
        return CMP_PCIE_IO_ERROR;
    if ((header & 0x7fu) != (upstream ? 1u : 0u) || !(status & 0x10u))
        return CMP_PCIE_UNSUPPORTED;
    for (steps = 0; pointer != 0 && steps < 48; ++steps) {
        uint32_t length = 4, slot;
        uint64_t slots = 0;
        if (pointer < 0x40u || pointer > 0xfcu || (pointer & 3u) ||
            (occupied & (UINT64_C(1) << (pointer / 4u))))
            return CMP_PCIE_UNSUPPORTED;
        if (pci_read(io, pointer, 16, &header) != 0)
            return CMP_PCIE_IO_ERROR;
        if ((header & 0xffu) == 0x10u) {
            unsigned int type;
            if (*capability != 0 || pointer > 0xc4u)
                return CMP_PCIE_UNSUPPORTED;
            if (pci_read(io, pointer + 2u, 16, &flags) != 0)
                return CMP_PCIE_IO_ERROR;
            type = (flags >> 4) & 0xfu;
            if ((flags & 0xfu) < 2u ||
                (upstream ? (type != 4u && type != 5u && type != 6u)
                          : (type != 0u && type != 1u)))
                return CMP_PCIE_UNSUPPORTED;
            *capability = pointer;
            length = 0x3cu;
        }
        for (slot = pointer / 4u; slot < (pointer + length) / 4u; ++slot)
            slots |= UINT64_C(1) << slot;
        if (occupied & slots)
            return CMP_PCIE_UNSUPPORTED;
        occupied |= slots;
        pointer = (header >> 8) & 0xffu;
    }
    return pointer == 0 && *capability != 0 ? CMP_PCIE_OK : CMP_PCIE_UNSUPPORTED;
}

static int mmio_write(struct train_plan *plan, unsigned int index,
                      uint32_t value, uint32_t verify_mask, int rollback)
{
    const cmp_recovery_io *io = plan->endpoint;
    uint32_t actual;
    int written = io->mmio.write(io->mmio.context, offsets[index], value);
    int result = mmio_read(io, offsets[index], &actual);
    if (io->mmio.trace != NULL)
        io->mmio.trace(io->mmio.context, offsets[index], value, actual, rollback);
    if (written != 0 || result != CMP_PCIE_OK)
        return CMP_PCIE_IO_ERROR;
    return ((actual ^ value) & verify_mask) == 0 ? CMP_PCIE_OK : CMP_PCIE_VERIFY_FAILED;
}

static int update(struct train_plan *plan, unsigned int index,
                  uint32_t mask, uint32_t value, int rollback)
{
    uint32_t current;
    int result = mmio_read(plan->endpoint, offsets[index], &current);
    if (result != CMP_PCIE_OK)
        return result;
    current = (current & ~mask) | (value & mask);
    /* These five bits are live LTSSM state/directives, not saved controls. */
    if (index == LINK_CONFIG)
        current &= ~0x1fu;
    if (plan->touched[index] == 0)
        plan->restore_order[plan->restore_count++] = index;
    plan->touched[index] |= mask;
    return mmio_write(plan, index, current,
                      index == LINK_CONFIG ? ~0x1fu : UINT32_MAX, rollback);
}

static int read_tls(const struct train_plan *plan, unsigned int side, uint32_t *value)
{
    if (side == 0)
        return mmio_read(plan->endpoint, NATIVE_LINK_CONTROL2, value);
    return pci_read(plan->upstream, plan->tls_offset[1], 16, value);
}

static int set_tls(struct train_plan *plan, unsigned int side, uint32_t target,
                   int rollback)
{
    const cmp_recovery_io *io = side == 0 ? plan->endpoint : plan->upstream;
    uint32_t current, actual;
    int written, result;
    result = read_tls(plan, side, &current);
    if (result != CMP_PCIE_OK)
        return result;
    /* Link Status 2 shares this DWORD; zero avoids clearing its W1C status. */
    current = (current & 0xfff0u) | (target & 0xfu);
    if (!plan->tls_touched[side])
        plan->restore_order[plan->restore_count++] = REGISTER_COUNT + side;
    plan->tls_touched[side] = 1;
    if (side == 0)
        written = io->mmio.write(io->mmio.context, NATIVE_LINK_CONTROL2, current);
    else
        written = io->pci_write(io->mmio.context, plan->tls_offset[side], 16, current);
    result = read_tls(plan, side, &actual);
    if (side == 0 && io->mmio.trace != NULL)
        io->mmio.trace(io->mmio.context, NATIVE_LINK_CONTROL2, current, actual, rollback);
    if (written != 0 || result != CMP_PCIE_OK)
        return CMP_PCIE_IO_ERROR;
    return (actual & 0xffffu) == current ? CMP_PCIE_OK : CMP_PCIE_VERIFY_FAILED;
}

static int ensure_upstream_tls(struct train_plan *plan, unsigned int speed,
                               int rollback)
{
    uint32_t current;
    int result = read_tls(plan, 1, &current);
    if (result != CMP_PCIE_OK)
        return result;
    current &= 0xfu;
    if (current < 1 || current > 4)
        return CMP_PCIE_VERIFY_FAILED;
    /* A higher upstream limit still permits the endpoint's requested speed. */
    return current >= speed ? CMP_PCIE_OK : set_tls(plan, 1, speed, rollback);
}

static int wait_idle(struct train_plan *plan, unsigned int *remaining, int rollback)
{
    uint32_t value;
    for (;;) {
        int result = mmio_read(plan->endpoint, offsets[LINK_CONFIG], &value);
        if (result != CMP_PCIE_OK)
            return result;
        if (!(value & 0x1fu))
            return CMP_PCIE_OK;
        if (*remaining == 0) {
            if (plan->endpoint->mmio.trace != NULL)
                plan->endpoint->mmio.trace(plan->endpoint->mmio.context,
                    offsets[LINK_CONFIG], value & ~0x1fu, value, rollback);
            return CMP_PCIE_TIMEOUT;
        }
        --*remaining;
        plan->endpoint->stall_us(plan->endpoint->mmio.context, CMP_PCIE_STALL_US);
    }
}

static int wait_link(struct train_plan *plan, unsigned int speed,
                     unsigned int *remaining, int rollback)
{
    uint32_t status;
    int result = CMP_PCIE_TIMEOUT;
    for (;;) {
        int read_result = mmio_read(plan->endpoint, LINK_STATUS, &status);
        if (read_result != CMP_PCIE_OK)
            return read_result;
        if (!(status & BIT(27)) && ((status >> 16) & 0xfu) == speed) {
            if (((status >> 20) & 0x3fu) != plan->original_width) {
                result = CMP_PCIE_VERIFY_FAILED;
                break;
            }
            return CMP_PCIE_OK;
        }
        if (*remaining == 0)
            break;
        --*remaining;
        plan->endpoint->stall_us(plan->endpoint->mmio.context, CMP_PCIE_STALL_US);
    }
    if (plan->endpoint->mmio.trace != NULL) {
        uint32_t expected = (status & ~(BIT(27) | (0xfu << 16) | (0x3fu << 20))) |
                            (speed << 16) | (plan->original_width << 20);
        plan->endpoint->mmio.trace(plan->endpoint->mmio.context,
                                  LINK_STATUS, expected, status, rollback);
    }
    return result;
}

static int change_speed(struct train_plan *plan, unsigned int speed, int rollback)
{
    uint32_t config;
    unsigned int remaining = IDLE_POLLS;
    int result = update(plan, SAFE_TIMING, BIT(2), BIT(2), rollback);
    int restored;
    if (result == CMP_PCIE_OK)
        result = wait_idle(plan, &remaining, rollback);
    if (result == CMP_PCIE_OK)
        result = mmio_read(plan->endpoint, offsets[LINK_CONFIG], &config);
    if (result == CMP_PCIE_OK) {
        result = mmio_write(plan, LINK_CONFIG, (config & ~0x1fu) | 1u,
                            ~0x1fu, rollback);
        remaining = TRAIN_POLLS;
        if (result == CMP_PCIE_OK)
            result = wait_idle(plan, &remaining, rollback);
        if (result == CMP_PCIE_OK)
            result = wait_link(plan, speed, &remaining, rollback);
    }
    restored = update(plan, SAFE_TIMING, BIT(2), plan->saved[SAFE_TIMING], rollback);
    return restored == CMP_PCIE_OK ? result : restored;
}

static int prepare(struct train_plan *plan, unsigned int generation)
{
    uint32_t value, cap[2];
    unsigned int i;
    int result;
    if (mmio_read(plan->endpoint, 0x00118234u, &value) != 0)
        return CMP_PCIE_IO_ERROR;
    if ((value & 0xffu) != 0xffu)
        return CMP_PCIE_UNSUPPORTED;
    if (mmio_read(plan->endpoint, 0x00820040u, &value) != 0)
        return CMP_PCIE_IO_ERROR;
    if (!(value & BIT(0)))
        return CMP_PCIE_UNSUPPORTED;
    if (mmio_read(plan->endpoint, 0x00820084u, &value) != 0)
        return CMP_PCIE_IO_ERROR;
    if (value & BIT(0))
        return CMP_PCIE_UNSUPPORTED;
    result = find_pcie(plan->endpoint, 0, &cap[0]);
    if (result != CMP_PCIE_OK)
        return result;
    result = find_pcie(plan->upstream, 1, &cap[1]);
    if (result != CMP_PCIE_OK)
        return result;
    if (pci_read(plan->upstream, cap[1] + 0x2cu, 32, &value) != 0)
        return CMP_PCIE_IO_ERROR;
    if (!(value & BIT(generation)) || (generation == 4 && !(value & BIT(3))))
        return CMP_PCIE_UNSUPPORTED;
    if (mmio_read(plan->endpoint, LINK_STATUS, &value) != 0)
        return CMP_PCIE_IO_ERROR;
    plan->original_speed = (value >> 16) & 0xfu;
    plan->original_width = (value >> 20) & 0x3fu;
    if (plan->original_speed < 1 || plan->original_speed > 4 ||
        plan->original_width == 0 || (value & BIT(27)))
        return CMP_PCIE_UNSUPPORTED;
    for (i = 0; i < REGISTER_COUNT; ++i) {
        if (generation != 4 && i >= GEN4_RESTRICTION)
            continue;
        if (mmio_read(plan->endpoint, offsets[i], &plan->saved[i]) != 0)
            return CMP_PCIE_IO_ERROR;
    }
    if (plan->saved[LINK_CONFIG] & 0x1fu)
        return CMP_PCIE_UNSUPPORTED;
    for (i = 0; i < 2; ++i) {
        plan->tls_offset[i] = i == 0 ? NATIVE_LINK_CONTROL2 : cap[i] + 0x30u;
        if (read_tls(plan, i, &plan->tls_saved[i]) != CMP_PCIE_OK)
            return CMP_PCIE_IO_ERROR;
    }
    if ((plan->tls_saved[1] & 0xfu) < 1 || (plan->tls_saved[1] & 0xfu) > 4)
        return CMP_PCIE_UNSUPPORTED;
    return CMP_PCIE_OK;
}

static int configure_stage(struct train_plan *plan, unsigned int stage)
{
    int result;
    uint32_t misc_mask = BIT(11) | BIT(12) | BIT(13) | BIT(14);
    uint32_t misc_value = BIT(11) | BIT(13);
    uint32_t cya_mask = BIT(2);
    uint32_t cya_value = 0;
    if (stage >= 3) {
        /* Leaving both speed overrides enabled can cap Gen3 training at Gen2.
         * GA100 615.71.09 initializer 0x4638e54 clears both enables. */
        misc_mask = BIT(13) | BIT(30);
        misc_value = 0;
        cya_mask = BIT(23) | BIT(2) | BIT(0) | BIT(13);
        cya_value = BIT(13);
    }
    result = update(plan, MISC, misc_mask, misc_value, 0);
    if (result == CMP_PCIE_OK)
        result = update(plan, CYA, cya_mask, cya_value, 0);
    if (result == CMP_PCIE_OK && stage >= 3) {
        uint32_t cya;
        result = mmio_read(plan->endpoint, offsets[CYA], &cya);
        if (result == CMP_PCIE_OK && (cya & 0x00780000u))
            result = update(plan, CYA, 0x00780000u, 0, 0);
    }
    if (result == CMP_PCIE_OK)
        result = update(plan, LINK_CONFIG, 3u << 18, (4u - stage) << 18, 0);
    if (result == CMP_PCIE_OK)
        result = update(plan, LINK_CONTROL2, 0xfu << 16, stage << 16, 0);
    if (result == CMP_PCIE_OK)
        result = update(plan, HIERARCHY, BIT(0) | (stage >= 3 ? BIT(12) : 0),
                        BIT(0) | (stage >= 3 ? BIT(12) : 0), 0);
    if (result == CMP_PCIE_OK)
        result = set_tls(plan, 0, stage, 0);
    if (result == CMP_PCIE_OK)
        result = ensure_upstream_tls(plan, stage, 0);
    if (result == CMP_PCIE_OK) {
        uint32_t offset;
        for (offset = 0x00088084u; offset <= 0x000880a4u; offset += 0x20u) {
            uint32_t value;
            result = mmio_read(plan->endpoint, offset, &value);
            if (result != CMP_PCIE_OK)
                break;
            if (plan->endpoint->mmio.trace != NULL)
                plan->endpoint->mmio.trace(plan->endpoint->mmio.context,
                                          offset, value, value, 0);
        }
    }
    return result;
}

static int restore_controls(struct train_plan *plan)
{
    unsigned int remaining = plan->restore_count;
    int failed = 0;
    while (remaining != 0) {
        unsigned int index = plan->restore_order[--remaining];
        int result;
        if (index < REGISTER_COUNT)
            result = update(plan, index, plan->touched[index], plan->saved[index], 1);
        else
            result = set_tls(plan, index - REGISTER_COUNT,
                             plan->tls_saved[index - REGISTER_COUNT], 1);
        if (result != CMP_PCIE_OK)
            failed = 1;
    }
    return failed;
}

static int rollback(struct train_plan *plan, int failure)
{
    unsigned int i;
    uint32_t status, actual;
    int failed = restore_controls(plan);
    if (mmio_read(plan->endpoint, LINK_STATUS, &status) != CMP_PCIE_OK) {
        failed = 1;
    } else if (((status >> 16) & 0xfu) != plan->original_speed ||
               ((status >> 20) & 0x3fu) != plan->original_width || (status & BIT(27))) {
        int result = failed ? CMP_PCIE_ROLLBACK_FAILED :
            update(plan, LINK_CONFIG, 3u << 18, (4u - plan->original_speed) << 18, 1);
        if (result == CMP_PCIE_OK)
            result = update(plan, LINK_CONTROL2, 0xfu << 16, plan->original_speed << 16, 1);
        if (result == CMP_PCIE_OK)
            result = set_tls(plan, 0, plan->original_speed, 1);
        if (result == CMP_PCIE_OK)
            result = ensure_upstream_tls(plan, plan->original_speed, 1);
        if (result == CMP_PCIE_OK)
            result = change_speed(plan, plan->original_speed, 1);
        if (result != CMP_PCIE_OK)
            failed = 1;
        if (restore_controls(plan))
            failed = 1;
    }
    if (mmio_read(plan->endpoint, LINK_STATUS, &status) != CMP_PCIE_OK ||
        ((status >> 16) & 0xfu) != plan->original_speed ||
        ((status >> 20) & 0x3fu) != plan->original_width || (status & BIT(27)))
        failed = 1;
    for (i = 0; i < 2; ++i) {
        if (read_tls(plan, i, &actual) != CMP_PCIE_OK ||
            (actual & 0xfu) != (plan->tls_saved[i] & 0xfu))
            failed = 1;
    }
    return failed ? CMP_PCIE_ROLLBACK_FAILED : failure;
}

int cmp_pcie_train(const cmp_recovery_io *endpoint,
                   const cmp_recovery_io *upstream, unsigned int generation)
{
    struct train_plan plan = {0};
    unsigned int stage;
    int result;
    if (generation < 2 || generation > 4 || endpoint == NULL || upstream == NULL ||
        endpoint->mmio.read == NULL || endpoint->mmio.write == NULL ||
        endpoint->pci_read == NULL || endpoint->pci_write == NULL ||
        endpoint->stall_us == NULL || upstream->pci_read == NULL || upstream->pci_write == NULL)
        return CMP_PCIE_UNSUPPORTED;
    plan.endpoint = endpoint;
    plan.upstream = upstream;
    result = prepare(&plan, generation);
    if (result != CMP_PCIE_OK)
        return result;
    result = update(&plan, OPT, BIT(0), 0, 0);
    if (result == CMP_PCIE_OK)
        result = update(&plan, XP3G_VAL0, UINT32_MAX, 0, 0);
    if (result == CMP_PCIE_OK)
        result = update(&plan, XP3G_OVR0, UINT32_MAX, 1, 0);
    if (result == CMP_PCIE_OK)
        result = update(&plan, XP3G_VAL3, UINT32_MAX, 0x00200000u, 0);
    if (result == CMP_PCIE_OK)
        result = update(&plan, XP3G_OVR3, UINT32_MAX, 4, 0);
    if (result == CMP_PCIE_OK)
        result = update(&plan, VSEC_DEVICE, BIT(0), BIT(0), 0);
    if (generation == 4) {
        if (result == CMP_PCIE_OK)
            result = update(&plan, GEN4_RESTRICTION, BIT(25), BIT(25), 0);
        if (result == CMP_PCIE_OK)
            result = update(&plan, GEN4_ENABLE, BIT(21), 0, 0);
    }
    for (stage = generation == 2 ? 2u : 1u;
         result == CMP_PCIE_OK && stage <= (generation == 2 ? 2u : 3u); ++stage) {
        result = configure_stage(&plan, stage);
        if (result == CMP_PCIE_OK)
            result = change_speed(&plan, stage, 0);
    }
    if (generation == 4) {
        if (result == CMP_PCIE_OK)
            result = update(&plan, GEN4_RESTRICTION, BIT(25), 0, 0);
        if (result == CMP_PCIE_OK)
            result = update(&plan, GEN4_ENABLE, BIT(21), BIT(21), 0);
        if (result == CMP_PCIE_OK)
            result = update(&plan, CYA, BIT(0) | BIT(2) | BIT(3) | BIT(13) | BIT(23), 0, 0);
        if (result == CMP_PCIE_OK)
            result = update(&plan, LINK_CONFIG, 3u << 18, 0, 0);
        if (result == CMP_PCIE_OK)
            result = update(&plan, LINK_CONTROL2, 0xfu << 16, 4u << 16, 0);
        if (result == CMP_PCIE_OK)
            result = set_tls(&plan, 0, 4, 0);
        if (result == CMP_PCIE_OK)
            result = ensure_upstream_tls(&plan, 4, 0);
        if (result == CMP_PCIE_OK)
            result = change_speed(&plan, 4, 0);
    }
    if (result == CMP_PCIE_OK) {
        uint32_t actual;
        unsigned int i;
        for (i = 0; i < 2; ++i) {
            result = read_tls(&plan, i, &actual);
            if (result != CMP_PCIE_OK)
                break;
            actual &= 0xfu;
            if ((i == 0 && actual != generation) ||
                (i == 1 && (actual < generation || actual > 4))) {
                result = CMP_PCIE_VERIFY_FAILED;
                break;
            }
        }
    }
    return result == CMP_PCIE_OK ? result : rollback(&plan, result);
}

struct subsystem_state {
    uint32_t pci[4];
    uint32_t bar[4];
    uint32_t command;
    uint32_t header;
    uint32_t boot0;
};

static int read_subsystem(const cmp_recovery_io *io, struct subsystem_state *state)
{
    static const uint32_t registers[] = { 0, 0x2c, 0x40, 0x70c };
    unsigned int i;
    if (pci_read(io, 4, 16, &state->command) ||
        pci_read(io, 0x0e, 8, &state->header))
        return CMP_PCIE_IO_ERROR;
    if (!(state->command & BIT(1)) || (state->header & 0x7fu))
        return CMP_PCIE_UNSUPPORTED;
    for (i = 0; i < 4; ++i) {
        if (pci_read(io, registers[i], 32, &state->pci[i]) ||
            mmio_read(io, 0x88000u + registers[i], &state->bar[i]))
            return CMP_PCIE_IO_ERROR;
        if (state->pci[i] != state->bar[i])
            return CMP_PCIE_VERIFY_FAILED;
    }
    if (mmio_read(io, 0, &state->boot0))
        return CMP_PCIE_IO_ERROR;
    if ((state->pci[0] & 0xffffu) != 0x10deu ||
        (state->pci[1] & 0xffffu) != 0x10deu ||
        (state->boot0 & 0xfff00000u) != 0x17000000u)
        return CMP_PCIE_UNSUPPORTED;
    if (state->pci[1] != state->pci[2])
        return CMP_PCIE_VERIFY_FAILED;
    return CMP_PCIE_OK;
}

int cmp_pcie_set_subsystem(const cmp_recovery_io *endpoint,
                           unsigned int subsystem_id)
{
    struct subsystem_state before, after;
    uint32_t target;
    int result;
    if (!endpoint || !endpoint->mmio.read ||
        !endpoint->pci_read || !endpoint->pci_write ||
        !subsystem_id || subsystem_id > 0xffffu)
        return CMP_PCIE_UNSUPPORTED;
    result = read_subsystem(endpoint, &before);
    if (result != CMP_PCIE_OK)
        return result;
    target = ((uint32_t)subsystem_id << 16) | 0x10deu;
    if (before.pci[1] == target)
        return CMP_PCIE_OK;
    if (before.pci[3] & BIT(3))
        return CMP_PCIE_UNSUPPORTED;
    /* The alias write latches DEBUG_1 bit 3; a second write cannot roll it back. */
    if (endpoint->pci_write(endpoint->mmio.context, 0x40, 32, target))
        return CMP_PCIE_COMMIT_UNVERIFIED;
    if (read_subsystem(endpoint, &after) != CMP_PCIE_OK ||
        after.pci[0] != before.pci[0] || after.pci[1] != target ||
        after.pci[3] != (before.pci[3] | BIT(3)) ||
        after.command != before.command || after.header != before.header ||
        after.boot0 != before.boot0)
        return CMP_PCIE_COMMIT_UNVERIFIED;
    return CMP_PCIE_OK;
}

static const uint32_t identity_pci_offsets[] = {0, 0x2c, 0x40, 0x5c, 0x70c, 0xab4};
static const uint32_t identity_mmio_offsets[] = {
    0, 0x8204d8, 0x82056c, 0x820584, 0x820040, 0x820084, 0x118234,
    0x8200f8, 0x8200fc
};

struct identity_state {
    uint32_t pci[6], bar[6], mmio[9], command, header;
};

static int identity_read_pci(const cmp_recovery_io *io, uint32_t offset,
                             unsigned int width, uint32_t *value, int rollback)
{
    int error;
    *value = UINT32_MAX;
    error = io->pci_read(io->mmio.context, offset, width, value);
    if (io->mmio.trace)
        io->mmio.trace(io->mmio.context, offset, *value, *value, rollback);
    return error ? CMP_PCIE_IO_ERROR : CMP_PCIE_OK;
}

static int identity_read_bar(const cmp_recovery_io *io, uint32_t offset,
                             uint32_t *value, int rollback)
{
    int error;
    *value = UINT32_MAX;
    error = io->mmio.read(io->mmio.context, offset, value);
    if (io->mmio.trace)
        io->mmio.trace(io->mmio.context, offset, *value, *value, rollback);
    return error ? CMP_PCIE_IO_ERROR : CMP_PCIE_OK;
}

static int identity_capture(const cmp_recovery_io *io, struct identity_state *state,
                             int rollback)
{
    unsigned int i;
    for (i = 0; i < 6; ++i) {
        if (identity_read_pci(io, identity_pci_offsets[i], 32, &state->pci[i], rollback) ||
            identity_read_bar(io, 0x88000 + identity_pci_offsets[i], &state->bar[i], rollback))
            return CMP_PCIE_IO_ERROR;
    }
    if (identity_read_pci(io, 4, 16, &state->command, rollback) ||
        identity_read_pci(io, 0xe, 8, &state->header, rollback))
        return CMP_PCIE_IO_ERROR;
    for (i = 0; i < 9; ++i)
        if (identity_read_bar(io, identity_mmio_offsets[i], &state->mmio[i], rollback))
            return CMP_PCIE_IO_ERROR;
    return CMP_PCIE_OK;
}

static int identity_matches(const struct identity_state *before,
                             const struct identity_state *after,
                             uint32_t id, uint32_t control, uint32_t disable)
{
    unsigned int i;
    for (i = 0; i < 6; ++i) {
        uint32_t expected = i == 0 ? id : i == 3 ? control : before->pci[i];
        if (after->pci[i] != expected || after->bar[i] != expected)
            return 0;
    }
    for (i = 0; i < 9; ++i)
        if ((i == 3 ? disable : before->mmio[i]) != after->mmio[i])
            return 0;
    return before->command == after->command && before->header == after->header;
}

static int identity_write_pci(const cmp_recovery_io *io, uint32_t offset,
                              uint32_t value, int rollback)
{
    int error = io->pci_write(io->mmio.context, offset, 32, value);
    if (io->mmio.trace)
        io->mmio.trace(io->mmio.context, offset, value,
                       error ? UINT32_MAX : value, rollback + 2);
    return error ? CMP_PCIE_IO_ERROR : CMP_PCIE_OK;
}

static int identity_write_gate(const cmp_recovery_io *io, uint32_t value, int rollback)
{
    int error = io->mmio.write(io->mmio.context, 0x820584, value);
    if (io->mmio.trace)
        io->mmio.trace(io->mmio.context, 0x820584, value,
                       error ? UINT32_MAX : value, rollback + 2);
    return error ? CMP_PCIE_IO_ERROR : CMP_PCIE_OK;
}

int cmp_pcie_set_device(const cmp_recovery_io *endpoint, unsigned int device_id)
{
    struct identity_state before, after;
    uint32_t control_pci, control_bar, disable, target;
    int result, rollback_error = 0, identity_attempted = 0, control_attempted = 0;
    if (!device_id || device_id > 0xffffu ||
        !endpoint || !endpoint->mmio.read ||
        !endpoint->mmio.write || !endpoint->pci_read || !endpoint->pci_write)
        return CMP_PCIE_UNSUPPORTED;
    target = ((uint32_t)device_id << 16) | 0x10deu;
    result = identity_capture(endpoint, &before, 0);
    if (result)
        return result;
    if (!identity_matches(&before, &before, before.pci[0], before.pci[3], before.mmio[3]) ||
        (before.header & 0x7f) != 0 || !(before.command & 2) ||
        (before.pci[0] & 0xffffu) != 0x10deu)
        return CMP_PCIE_UNSUPPORTED;
    if (before.pci[0] == target) return CMP_PCIE_OK;

    result = identity_write_gate(endpoint, 0, 0);
    if (result)
        goto rollback;
    result = identity_read_bar(endpoint, 0x820584, &disable, 0);
    if (result)
        goto rollback;
    if (disable != 0) {
        result = CMP_PCIE_VERIFY_FAILED;
        goto rollback;
    }
    control_attempted = 1;
    result = identity_write_pci(endpoint, 0x5c, before.pci[3] | 0x10, 0);
    if (result)
        goto rollback;
    if (identity_read_pci(endpoint, 0x5c, 32, &control_pci, 0) ||
        identity_read_bar(endpoint, 0x8805c, &control_bar, 0)) {
        result = CMP_PCIE_IO_ERROR;
        goto rollback;
    }
    if (control_pci != (before.pci[3] | 0x10u) || control_bar != control_pci) {
        result = CMP_PCIE_VERIFY_FAILED;
        goto rollback;
    }
    identity_attempted = 1;
    result = identity_write_pci(endpoint, 0, target, 0);
    if (result)
        goto rollback;
    result = identity_write_pci(endpoint, 0x5c, (before.pci[3] | 0x20) & ~0x10u, 0);
    if (result)
        goto rollback;
    result = identity_capture(endpoint, &after, 0);
    if (!result && !identity_matches(&before, &after, target, (before.pci[3] | 0x20u) & ~0x10u, 0))
        result = CMP_PCIE_VERIFY_FAILED;
    if (!result)
        return CMP_PCIE_OK;
rollback:
    if (identity_attempted) {
        /* Writes can apply even when the transport reports failure. */
        rollback_error |= identity_write_pci(endpoint, 0x5c, before.pci[3] | 0x10, 1);
        rollback_error |= identity_write_pci(endpoint, 0, before.pci[0], 1);
    }
    if (control_attempted)
        rollback_error |= identity_write_pci(endpoint, 0x5c, before.pci[3], 1);
    rollback_error |= identity_write_gate(endpoint, before.mmio[3], 1);
    rollback_error |= identity_capture(endpoint, &after, 1);
    if (rollback_error || !identity_matches(&before, &after, before.pci[0], before.pci[3], before.mmio[3]))
        return CMP_PCIE_ROLLBACK_FAILED;
    /* DEV_READ=0 hides the prior inactive latch; visible restoration cannot prove it. */
    if (identity_attempted)
        return CMP_PCIE_COMMIT_UNVERIFIED;
    return result;
}
