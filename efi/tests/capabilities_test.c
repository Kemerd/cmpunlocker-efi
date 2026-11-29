#include <assert.h>
#include <string.h>
#include "../fuses.h"

enum { BOOT, DEVICE, OVERRIDE, LOCK, GFW, FSW_PERMISSION, OPT_PERMISSION,
       PIPE, VGX, CP, DEFECTIVE, CTRL, SMC, STATUS, REG_COUNT };
static const uint32_t offsets[REG_COUNT] = {
    0, 0x88000,
    0x820040, 0x820084, 0x118234, 0x8200dc, 0x8200fc,
    0x8203a4, 0x820510, 0x8203a8, 0x8203ac, 0x820bc4, 0x82029c, 0x820e30
};
struct fake {
    uint32_t regs[REG_COUNT], original[REG_COUNT];
    unsigned reads, writes, fail_read, fail_write, fail_write2;
    uint32_t partial_mask;
    unsigned frozen_status;
    int fail_commits;
};

static unsigned index_of(uint32_t offset)
{
    unsigned i;
    for (i = 0; i < REG_COUNT; ++i)
        if (offsets[i] == offset)
            return i;
    assert(0);
    return 0;
}

static int fake_read(void *context, uint32_t offset, uint32_t *value)
{
    struct fake *f = context;
    unsigned i = index_of(offset);
    ++f->reads;
    if (f->reads == f->fail_read)
        return -1;
    *value = f->regs[i];
    return 0;
}

static int fake_write(void *context, uint32_t offset, uint32_t value)
{
    struct fake *f = context;
    unsigned i = index_of(offset);
    int fails;
    assert(i == PIPE || i == VGX);
    ++f->writes;
    fails = f->writes == f->fail_write || f->writes == f->fail_write2;
    if (!fails || f->fail_commits) {
        f->regs[i] = fails && f->partial_mask ?
            (f->regs[i] & ~f->partial_mask) | (value & f->partial_mask) : value;
        if (i == PIPE && !f->frozen_status)
            f->regs[STATUS] = (f->regs[i] | f->regs[CP] | f->regs[DEFECTIVE] | f->regs[CTRL]) & 0xff;
    }
    return fails ? -1 : 0;
}

static void fake_trace(void *context, uint32_t offset, uint32_t expected,
                       uint32_t actual, int rollback)
{
    (void)context; (void)offset; (void)expected; (void)actual; (void)rollback;
}

static void init(struct fake *f)
{
    memset(f, 0, sizeof(*f));
    f->regs[BOOT] = 0x170000a1;
    f->regs[DEVICE] = 0x208210de;
    f->regs[OVERRIDE] = 1;
    f->regs[GFW] = 0xff;
    f->regs[FSW_PERMISSION] = f->regs[OPT_PERMISSION] = UINT32_MAX;
    f->regs[PIPE] = 0x123400fe;
    f->regs[VGX] = 0x87654320;
    f->regs[STATUS] = 0xfe;
    memcpy(f->original, f->regs, sizeof(f->regs));
}

static int prepare(struct fake *f, unsigned mig)
{
    cmp_config config = { .device = 0x2082, .scope_all = 1, .mig_prepare = mig };
    cmp_io io = { f, fake_read, fake_write, fake_trace };
    return cmp_prepare_capabilities(&config, &io);
}

static void unchanged(const struct fake *f)
{
    assert(memcmp(f->regs, f->original, sizeof(f->regs)) == 0);
}


int main(void)
{
    struct fake f;
    unsigned reads;
    init(&f);
    assert(prepare(&f, 0) == CMP_FUSES_OK && !f.reads && !f.writes);
    assert(prepare(&f, 1) == CMP_FUSES_OK);
    assert(f.writes == 1 && f.regs[PIPE] == 0x12340000u && f.regs[STATUS] == 0);
    assert(f.regs[VGX] == f.original[VGX]);
    reads = f.reads;
    f.writes = 0;
    assert(prepare(&f, 1) == CMP_FUSES_OK && !f.writes);
    init(&f);
    f.regs[DEVICE] = 0x123410de;
    f.regs[CP] = 2;
    f.regs[DEFECTIVE] = 4;
    f.regs[CTRL] = 8;
    assert(prepare(&f, 1) == CMP_FUSES_OK);
    assert(f.regs[PIPE] == 0x1234000eu && f.regs[STATUS] == 14);
    assert(f.regs[CP] == 2 && f.regs[DEFECTIVE] == 4 && f.regs[CTRL] == 8);
    for (unsigned i = 1; i <= reads; ++i) {
        init(&f);
        f.fail_read = i;
        assert(prepare(&f, 1) == CMP_FUSES_IO_ERROR);
        unchanged(&f);
    }
    for (unsigned committed = 0; committed <= 1; ++committed) {
        init(&f);
        f.fail_write = 1;
        f.fail_commits = committed;
        assert(prepare(&f, 1) == CMP_FUSES_IO_ERROR);
        unchanged(&f);
    }
    init(&f);
    f.frozen_status = 1;
    assert(prepare(&f, 1) == CMP_FUSES_VERIFY_FAILED);
    unchanged(&f);
    init(&f);
    f.fail_write = 1;
    f.fail_write2 = 2;
    f.fail_commits = 1;
    assert(prepare(&f, 1) == CMP_FUSES_ROLLBACK_FAILED);
    init(&f);
    f.regs[LOCK] = 1;
    assert(prepare(&f, 1) == CMP_FUSES_UNSUPPORTED && !f.writes);
    init(&f);
    f.regs[FSW_PERMISSION] = 1;
    assert(prepare(&f, 1) == CMP_FUSES_UNSUPPORTED && !f.writes);
    init(&f);
    f.regs[SMC] = 1;
    assert(prepare(&f, 1) == CMP_FUSES_UNSUPPORTED && !f.writes);
    return 0;
}
