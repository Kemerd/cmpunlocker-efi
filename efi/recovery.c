#include "recovery.h"

#define EN_SW_OVERRIDE 0x00820040u
#define DISABLE_SW_OVERRIDE 0x00820084u
#define GFW_STATUS 0x00118234u
/* GA100 writable fields; status and constant fields are deliberately excluded. */
#define COMMAND_MASK 0x0547u
#define DEVICE_CONTROL_MASK 0x7dffu
#define DEVICE_CONTROL2_MASK 0x741fu

struct saved_config {
    uint32_t offset;
    uint32_t value;
    uint32_t mask;
    unsigned int width;
};

struct recovery_plan {
    struct saved_config config[11];
    unsigned int count;
    uint32_t command;
    uint32_t enable;
    uint32_t pcie;
    uint32_t device_control;
    unsigned int version;
};

static int mmio_read(const cmp_recovery_io *io, uint32_t offset,
                     uint32_t *value)
{
    *value = UINT32_MAX;
    if (io->mmio.read(io->mmio.context, offset, value) != 0 ||
        *value == UINT32_MAX || (*value >> 16) == 0xbadfu)
        return CMP_RECOVERY_IO_ERROR;
    return CMP_RECOVERY_OK;
}

static int pci_read(const cmp_recovery_io *io, uint32_t offset,
                    unsigned int width, uint32_t *value)
{
    *value = UINT32_MAX;
    if (io->pci_read(io->mmio.context, offset, width, value) != 0)
        return CMP_RECOVERY_IO_ERROR;
    if (width == 8)
        *value &= 0xffu;
    else if (width == 16)
        *value &= 0xffffu;
    return CMP_RECOVERY_OK;
}

static int pci_write_verified(const cmp_recovery_io *io, uint32_t offset,
                              unsigned int width, uint32_t value,
                              uint32_t mask)
{
    uint32_t actual;
    int written = io->pci_write(io->mmio.context, offset, width, value & mask);
    int read_result = pci_read(io, offset, width, &actual);
    if (written != 0 || read_result != CMP_RECOVERY_OK ||
        ((actual ^ value) & mask) != 0)
        return CMP_RECOVERY_IO_ERROR;
    return CMP_RECOVERY_OK;
}

static int set_enable(const cmp_recovery_io *io, uint32_t value, int rollback)
{
    uint32_t actual;
    int written = io->mmio.write(io->mmio.context, EN_SW_OVERRIDE, value);
    int read_result = mmio_read(io, EN_SW_OVERRIDE, &actual);
    if (io->mmio.trace != NULL)
        io->mmio.trace(io->mmio.context, EN_SW_OVERRIDE, value, actual, rollback);
    if (written != 0 || read_result != CMP_RECOVERY_OK || actual != value)
        return CMP_RECOVERY_IO_ERROR;
    return CMP_RECOVERY_OK;
}

static int find_capabilities(const cmp_recovery_io *io,
                             struct recovery_plan *plan)
{
    uint64_t occupied = 0;
    uint32_t status, pointer, header, control, flags, capability;
    unsigned int steps;

    if (pci_read(io, 0x0eu, 8, &header) != 0 ||
        pci_read(io, 0x06u, 16, &status) != 0)
        return CMP_RECOVERY_IO_ERROR;
    if ((header & 0x7fu) != 0 || (status & 0x10u) == 0)
        return CMP_RECOVERY_UNSUPPORTED;
    if (pci_read(io, 0x34u, 8, &pointer) != 0)
        return CMP_RECOVERY_IO_ERROR;
    plan->pcie = 0;
    for (steps = 0; pointer != 0 && steps < 48; ++steps) {
        uint32_t length = 2;
        uint32_t end, slot;
        uint64_t slots = 0;

        if (pointer < 0x40u || pointer > 0xfcu || (pointer & 3u) != 0 ||
            (occupied & (UINT64_C(1) << (pointer / 4u))) != 0)
            return CMP_RECOVERY_UNSUPPORTED;
        if (pci_read(io, pointer, 16, &header) != 0)
            return CMP_RECOVERY_IO_ERROR;
        if ((header & 0xffu) == 0x10u) {
            if (plan->pcie != 0)
                return CMP_RECOVERY_UNSUPPORTED;
            if (pci_read(io, pointer + 2u, 16, &flags) != 0)
                return CMP_RECOVERY_IO_ERROR;
            plan->version = flags & 0xfu;
            if (plan->version == 0 || ((flags >> 4) & 0xfu) > 1u)
                return CMP_RECOVERY_UNSUPPORTED;
            length = plan->version >= 2 ? 0x2cu : 0x14u;
            plan->pcie = pointer;
        } else if ((header & 0xffu) == 0x05u ||
                   (header & 0xffu) == 0x11u) {
            if (pci_read(io, pointer + 2u, 16, &control) != 0)
                return CMP_RECOVERY_IO_ERROR;
            if ((header & 0xffu) == 0x05u) {
                if ((control & 1u) != 0)
                    return CMP_RECOVERY_UNSUPPORTED;
                length = (control & 0x80u) != 0 ? 14u : 10u;
                if ((control & 0x100u) != 0)
                    length += 10u;
            } else {
                if ((control & 0x8000u) != 0)
                    return CMP_RECOVERY_UNSUPPORTED;
                length = 12u;
            }
        }
        end = pointer + length;
        if (end > 0x100u)
            return CMP_RECOVERY_UNSUPPORTED;
        for (slot = pointer / 4u; slot < (end + 3u) / 4u; ++slot)
            slots |= UINT64_C(1) << slot;
        if ((occupied & slots) != 0)
            return CMP_RECOVERY_UNSUPPORTED;
        occupied |= slots;
        pointer = (header >> 8) & 0xffu;
    }
    if (pointer != 0 || plan->pcie == 0)
        return CMP_RECOVERY_UNSUPPORTED;
    if (pci_read(io, plan->pcie + 4u, 32, &capability) != 0)
        return CMP_RECOVERY_IO_ERROR;
    if (capability == UINT32_MAX || (capability & (1u << 28)) == 0)
        return CMP_RECOVERY_UNSUPPORTED;
    return CMP_RECOVERY_OK;
}

static int save_config(const cmp_recovery_io *io, struct recovery_plan *plan,
                       uint32_t offset, unsigned int width, uint32_t mask)
{
    struct saved_config *saved = &plan->config[plan->count];
    saved->offset = offset;
    saved->width = width;
    saved->mask = mask;
    if (pci_read(io, offset, width, &saved->value) != 0)
        return CMP_RECOVERY_IO_ERROR;
    ++plan->count;
    return CMP_RECOVERY_OK;
}

static int make_plan(const cmp_recovery_io *io, struct recovery_plan *plan)
{
    unsigned int bar;
    int high = 0;
    int result = find_capabilities(io, plan);
    if (result != CMP_RECOVERY_OK)
        return result;
    if (pci_read(io, 0x04u, 16, &plan->command) != 0)
        return CMP_RECOVERY_IO_ERROR;
    plan->count = 0;
    for (bar = 0; bar < 6; ++bar) {
        struct saved_config *saved;
        if (save_config(io, plan, 0x10u + bar * 4u, 32, UINT32_MAX) != 0)
            return CMP_RECOVERY_IO_ERROR;
        saved = &plan->config[plan->count - 1];
        if (high) {
            high = 0;
        } else if ((saved->value & 1u) != 0) {
            saved->mask = 0xfffffffcu;
        } else {
            uint32_t type = saved->value & 6u;
            if (type != 0 && type != 4u)
                return CMP_RECOVERY_UNSUPPORTED;
            high = type == 4u;
            saved->mask = 0xfffffff0u;
        }
    }
    if (high)
        return CMP_RECOVERY_UNSUPPORTED;
    if (save_config(io, plan, 0x30u, 32, 0xfffff801u) != 0 ||
        save_config(io, plan, 0x0cu, 16, 0x00ffu) != 0 ||
        save_config(io, plan, 0x3cu, 8, 0xffu) != 0 ||
        save_config(io, plan, plan->pcie + 8u, 16, DEVICE_CONTROL_MASK) != 0)
        return CMP_RECOVERY_IO_ERROR;
    plan->device_control = plan->config[plan->count - 1].value;
    if ((plan->device_control & 0x8000u) != 0)
        return CMP_RECOVERY_UNSUPPORTED;
    if (plan->version >= 2 &&
        save_config(io, plan, plan->pcie + 0x28u, 16,
                    DEVICE_CONTROL2_MASK) != 0)
        return CMP_RECOVERY_IO_ERROR;
    return CMP_RECOVERY_OK;
}

static int rollback(const cmp_recovery_io *io, const struct recovery_plan *plan,
                    int command_attempted, int failure)
{
    int failed = set_enable(io, plan->enable, 1) != CMP_RECOVERY_OK;
    if (command_attempted &&
        pci_write_verified(io, 0x04u, 16, plan->command, COMMAND_MASK) != 0)
        failed = 1;
    return failed ? CMP_RECOVERY_RESTORE_FAILED : failure;
}

static int wait_transactions(const cmp_recovery_io *io, uint32_t pcie)
{
    unsigned int poll;
    uint32_t status;
    for (poll = 0; poll <= 100; ++poll) {
        if (pci_read(io, pcie + 0x0au, 16, &status) != 0)
            return CMP_RECOVERY_IO_ERROR;
        if (status == 0xffffu)
            return CMP_RECOVERY_IO_ERROR;
        if ((status & 0x20u) == 0)
            return CMP_RECOVERY_OK;
        if (poll != 100)
            io->stall_us(io->mmio.context, 1000);
    }
    return CMP_RECOVERY_TIMEOUT;
}

static int wait_vendor(const cmp_recovery_io *io)
{
    unsigned int poll;
    uint32_t vendor;
    for (poll = 0; poll <= 100; ++poll) {
        if (pci_read(io, 0, 16, &vendor) != 0)
            return CMP_RECOVERY_IO_ERROR;
        if (vendor != 0xffffu && vendor != 0 && vendor != 1)
            return CMP_RECOVERY_OK;
        if (poll != 100)
            io->stall_us(io->mmio.context, 10000);
    }
    return CMP_RECOVERY_TIMEOUT;
}

static int restore_config(const cmp_recovery_io *io,
                          const struct recovery_plan *plan)
{
    unsigned int index;
    int failed = 0;
    for (index = 0; index < plan->count; ++index) {
        const struct saved_config *saved = &plan->config[index];
        if (pci_write_verified(io, saved->offset, saved->width,
                               saved->value, saved->mask) != 0)
            failed = 1;
    }
    /* Never re-enable DMA or decoding after an incomplete BAR restore. */
    if (pci_write_verified(io, 0x04u, 16,
                           failed ? plan->command & ~7u : plan->command,
                           COMMAND_MASK) != 0)
        failed = 1;
    return failed ? CMP_RECOVERY_RESTORE_FAILED : CMP_RECOVERY_OK;
}

static int wait_gfw(const cmp_recovery_io *io)
{
    unsigned int poll;
    uint32_t status;
    for (poll = 0; poll <= 100; ++poll) {
        if (mmio_read(io, GFW_STATUS, &status) != 0)
            return CMP_RECOVERY_IO_ERROR;
        if ((status & 0xffu) == 0xffu)
            return CMP_RECOVERY_OK;
        if (poll != 100)
            io->stall_us(io->mmio.context, 20000);
    }
    return CMP_RECOVERY_TIMEOUT;
}

static int abandon(const cmp_recovery_io *io, const struct recovery_plan *plan,
                   int restore_enable, int failure)
{
    if (restore_enable)
        return rollback(io, plan, 1, failure);
    return pci_write_verified(io, 0x04u, 16, plan->command, COMMAND_MASK) != 0 ?
        CMP_RECOVERY_RESTORE_FAILED : failure;
}

static int reset_function(const cmp_recovery_io *io,
                          const struct recovery_plan *plan, int restore_enable)
{
    int result, trigger_result;

    if (pci_write_verified(io, 0x04u, 16, plan->command & ~4u,
                           COMMAND_MASK) != 0)
        return abandon(io, plan, restore_enable, CMP_RECOVERY_IO_ERROR);
    result = wait_transactions(io, plan->pcie);
    if (result != CMP_RECOVERY_OK)
        return abandon(io, plan, restore_enable, result);

    /* A failed write can still initiate FLR; never restore EN_SW after this. */
    trigger_result = io->pci_write(io->mmio.context, plan->pcie + 8u, 16,
                                   (plan->device_control & DEVICE_CONTROL_MASK) |
                                   0x8000u);
    io->stall_us(io->mmio.context, 100000);
    result = wait_vendor(io);
    if (result != CMP_RECOVERY_OK)
        return result;
    result = restore_config(io, plan);
    if (result != CMP_RECOVERY_OK)
        return result;
    if (trigger_result != 0)
        return CMP_RECOVERY_IO_ERROR;
    return wait_gfw(io);
}

int cmp_recover_gpu(const cmp_recovery_io *io)
{
    struct recovery_plan plan;
    uint32_t status, disabled;
    int result;

    if (io == NULL || io->mmio.read == NULL || io->mmio.write == NULL ||
        io->pci_read == NULL || io->pci_write == NULL || io->stall_us == NULL)
        return CMP_RECOVERY_UNSUPPORTED;
    if (mmio_read(io, GFW_STATUS, &status) != 0)
        return CMP_RECOVERY_IO_ERROR;
    if ((status & 0xffu) == 0xffu)
        return CMP_RECOVERY_OK;
    if (mmio_read(io, EN_SW_OVERRIDE, &plan.enable) != 0 ||
        mmio_read(io, DISABLE_SW_OVERRIDE, &disabled) != 0)
        return CMP_RECOVERY_IO_ERROR;
    if ((plan.enable & 1u) == 0 || (disabled & 1u) != 0)
        return CMP_RECOVERY_UNSUPPORTED;
    result = make_plan(io, &plan);
    if (result != CMP_RECOVERY_OK)
        return result;
    if (set_enable(io, plan.enable & ~1u, 0) != 0)
        return rollback(io, &plan, 0, CMP_RECOVERY_IO_ERROR);
    return reset_function(io, &plan, 1);
}

int cmp_reset_gpu(const cmp_recovery_io *io)
{
    struct recovery_plan plan;
    uint32_t status;
    int result;

    if (io == NULL || io->mmio.read == NULL || io->mmio.write == NULL ||
        io->pci_read == NULL || io->pci_write == NULL || io->stall_us == NULL)
        return CMP_RECOVERY_UNSUPPORTED;
    if (mmio_read(io, GFW_STATUS, &status) != 0)
        return CMP_RECOVERY_IO_ERROR;
    result = make_plan(io, &plan);
    if (result != CMP_RECOVERY_OK)
        return result;
    result = reset_function(io, &plan, 0);
    /* Start-up with the overlay also trains the extra memory; allow it 6 s in all. */
    if (result == CMP_RECOVERY_TIMEOUT) result = wait_gfw(io);
    if (result == CMP_RECOVERY_TIMEOUT) result = wait_gfw(io);
    return result;
}
