#include "iff.h"

#define TRY(operation) do { int result = (operation); if (result != 0) return result; } while (0)

#define FUSECTRL 0x00820000u
#define FUSEADDR 0x00820004u
#define FUSERDATA 0x00820008u
#define FUSEWDATA 0x0082000cu
#define EN_SW_OVERRIDE 0x00820040u
#define IFF_RECORD 0x00820050u
#define DISABLE_SW_OVERRIDE 0x00820084u
#define IFF_SW_FUSING 0x00820088u
#define DEBUGCTRL_PLM 0x008200e0u
#define FUSEWDATA_PLM 0x008200f4u
#define GFW_STATUS 0x00118234u
#define OPT_GPC 0x00820350u
#define OPT_PES 0x00820690u
#define OPT_TPC0 0x00820760u

/* The only FUSECTRL command this file may issue. Programming (2) is never used. */
#define CMD_READ 1u
#define STATE_IDLE 4u
#define STOCK_START 488u
#define STOCK_LAST 507u
#define STOCK_COUNT (STOCK_LAST - STOCK_START + 1u)
#define STOCK_RECORD 0x01fb01e8u
#define STOCK_FIRST_WORD 0x000d56bdu
#define STOCK_LAST_WORD 0xa0802007u
#define MAX_RECORDS 15u

static const uint32_t memory_disable[] = {
    0x0082036cu, 0x00820368u, 0x008202c4u, 0x00820364u
};

static int rd(const cmp_gpu_io *io, uint32_t address, uint32_t *value)
{
    *value = UINT32_MAX;
    if (io->mmio.read(io->mmio.context, address, value) || (*value >> 16) == 0xbadfu)
        return CMP_IFF_IO_ERROR;
    return CMP_IFF_OK;
}

static int wr(const cmp_gpu_io *io, uint32_t address, uint32_t value)
{
    return io->mmio.write(io->mmio.context, address, value) ? CMP_IFF_IO_ERROR : CMP_IFF_OK;
}

static void trace(const cmp_gpu_io *io, uint32_t address, uint32_t expected, uint32_t actual)
{
    if (io->mmio.trace)
        io->mmio.trace(io->mmio.context, address, expected, actual, 0);
}

static int expect(const cmp_gpu_io *io, uint32_t address, uint32_t mask, uint32_t expected)
{
    uint32_t actual;
    TRY(rd(io, address, &actual));
    trace(io, address, expected, actual);
    return (actual & mask) == expected ? CMP_IFF_OK : CMP_IFF_VERIFY_FAILED;
}

static int wr_checked(const cmp_gpu_io *io, uint32_t address, uint32_t value)
{
    TRY(wr(io, address, value));
    return expect(io, address, UINT32_MAX, value);
}

static int wait_for(const cmp_gpu_io *io, uint32_t address, uint32_t mask, uint32_t expected)
{
    uint32_t value;
    unsigned int i;
    for (i = 0; i <= 2000; ++i) {
        TRY(rd(io, address, &value));
        if ((value & mask) == expected)
            return CMP_IFF_OK;
        io->stall_us(io->mmio.context, 1000);
    }
    trace(io, address, expected, value);
    return CMP_IFF_TIMEOUT;
}

static int read_row(const cmp_gpu_io *io, uint32_t row, uint32_t *value)
{
    TRY(wr(io, FUSEADDR, row));
    TRY(wr(io, FUSECTRL, CMD_READ));
    TRY(wait_for(io, FUSECTRL, 0x1fu << 16, STATE_IDLE << 16));
    return rd(io, FUSERDATA, value);
}

static int write_overlay(const cmp_gpu_io *io, uint32_t row, uint32_t value)
{
    TRY(wait_for(io, IFF_SW_FUSING, 1u, 0u));
    TRY(wr(io, FUSEADDR, row));
    TRY(wr(io, FUSEWDATA, value));
    TRY(wr(io, IFF_SW_FUSING, 1u));
    return wait_for(io, IFF_SW_FUSING, 1u, 0u);
}

static int usable(const cmp_gpu_io *io)
{
    return io && io->mmio.read && io->mmio.write && io->stall_us;
}

static int has(const cmp_config *config, unsigned int field)
{
    return (config->present >> field) & 1u;
}

int cmp_iff_disarm(const cmp_gpu_io *io)
{
    if (!usable(io))
        return CMP_IFF_IO_ERROR;
    TRY(wr(io, IFF_SW_FUSING, 0));
    TRY(wr_checked(io, IFF_RECORD, STOCK_RECORD));
    return wr_checked(io, EN_SW_OVERRIDE, 0);
}

static int load(const cmp_gpu_io *io, const uint32_t *words, unsigned int count)
{
    uint32_t start = STOCK_LAST + 1u - count, value;
    unsigned int i;
    TRY(wr_checked(io, EN_SW_OVERRIDE, 1));
    TRY(wr_checked(io, IFF_RECORD, start | STOCK_LAST << 16));
    for (i = 0; i < count; ++i)
        TRY(write_overlay(io, start + i, words[i]));
    for (i = 0; i < count; ++i) {
        TRY(read_row(io, start + i, &value));
        if (value != words[i]) {
            trace(io, start + i, words[i], value);
            return CMP_IFF_VERIFY_FAILED;
        }
    }
    return CMP_IFF_OK;
}

int cmp_iff_arm(const cmp_config *config, const cmp_gpu_io *io)
{
    uint32_t words[2 * MAX_RECORDS + STOCK_COUNT], value, pes;
    unsigned int count = 0, i;
    int result;
    if (!config || !config->vram48 || config->device != 0x2082)
        return CMP_IFF_UNSUPPORTED;
    if (!usable(io))
        return CMP_IFF_IO_ERROR;
    TRY(rd(io, 0, &value));
    if ((value & 0xfff00000u) != 0x17000000u)
        return CMP_IFF_UNSUPPORTED;
    TRY(rd(io, DISABLE_SW_OVERRIDE, &value));
    if (value & 1u)
        return CMP_IFF_UNSUPPORTED;
    TRY(rd(io, GFW_STATUS, &value));
    if ((value & 0xffu) != 0xffu)
        return CMP_IFF_UNSUPPORTED;
    TRY(rd(io, DEBUGCTRL_PLM, &value));
    if (!(value & 0x10u))
        return CMP_IFF_UNSUPPORTED;
    TRY(rd(io, FUSEWDATA_PLM, &value));
    if (!(value & 0x10u))
        return CMP_IFF_UNSUPPORTED;
    TRY(rd(io, OPT_PES, &pes));

    /* Every slot of the window must be filled, so the factory records are copied
     * from the array. They run before the payload, which needs the units they start. */
    TRY(cmp_iff_disarm(io));
#define RECORD(address, data) do { \
        words[count++] = ((address) >> 2) << 6 | 0x3du; words[count++] = (data); } while (0)
    RECORD(EN_SW_OVERRIDE, 1u);
    for (i = 0; i < STOCK_COUNT; ++i) {
        TRY(read_row(io, STOCK_START + i, &words[count]));
        ++count;
    }
    if (words[2] != STOCK_FIRST_WORD || words[count - 1] != STOCK_LAST_WORD)
        return CMP_IFF_UNSUPPORTED;
    if (has(config, CMP_FIELD_GPC)) {
        uint32_t disabled = config->values[CMP_FIELD_GPC];
        for (i = 0; i < 8; ++i)
            if (!(disabled & (1u << i)))
                pes &= ~(7u << (i * 3u));
        RECORD(OPT_GPC, disabled);
        RECORD(OPT_PES, pes);
    }
    for (i = 0; i < 8; ++i)
        if (has(config, CMP_FIELD_TPC0 + i))
            RECORD(OPT_TPC0 + 4u * i, config->values[CMP_FIELD_TPC0 + i]);
    for (i = 0; i < sizeof(memory_disable) / sizeof(memory_disable[0]); ++i)
        RECORD(memory_disable[i], 0u);
#undef RECORD
    result = load(io, words, count);
    if (result != CMP_IFF_OK)
        (void)cmp_iff_disarm(io);
    return result;
}

int cmp_iff_verify(const cmp_config *config, const cmp_gpu_io *io)
{
    unsigned int i;
    if (!config)
        return CMP_IFF_UNSUPPORTED;
    if (!usable(io))
        return CMP_IFF_IO_ERROR;
    TRY(expect(io, GFW_STATUS, 0xffu, 0xffu));
    TRY(expect(io, EN_SW_OVERRIDE, 1u, 1u));
    for (i = 0; i < sizeof(memory_disable) / sizeof(memory_disable[0]); ++i)
        TRY(expect(io, memory_disable[i], UINT32_MAX, 0));
    TRY(expect(io, 0x00820d38u, UINT32_MAX, 0)); /* FBP status */
    TRY(expect(io, 0x00820c18u, UINT32_MAX, 0)); /* FBPA status */
    TRY(expect(io, 0x00100ce0u, UINT32_MAX, 0x308u)); /* 12 x 1 GiB before the resize */
    if (has(config, CMP_FIELD_GPC))
        TRY(expect(io, OPT_GPC, UINT32_MAX, config->values[CMP_FIELD_GPC]));
    for (i = 0; i < 8; ++i)
        if (has(config, CMP_FIELD_TPC0 + i) &&
            !(has(config, CMP_FIELD_GPC) && (config->values[CMP_FIELD_GPC] & (1u << i))))
            TRY(expect(io, OPT_TPC0 + 4u * i, UINT32_MAX, config->values[CMP_FIELD_TPC0 + i]));
    return CMP_IFF_OK;
}
