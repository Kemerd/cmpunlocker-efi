#include "../iff.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Models the fuse window, the SW-IFF overlay and the replay done by a reset. */
struct card {
    uint32_t en, record, dsov, plm_e0, plm_f4, gfw, addr, data, wdata, lmr, boot0;
    uint32_t opt[0x400], array[512], overlay[512];
    unsigned writes, fail_write, stuck, corrupt_row;
    int forbidden;
};

static uint32_t *reg(struct card *c, uint32_t a)
{
    switch (a) {
    case 0: return &c->boot0;
    case 0x820004: return &c->addr;
    case 0x820008: return &c->data;
    case 0x82000c: return &c->wdata;
    case 0x820040: return &c->en;
    case 0x820050: return &c->record;
    case 0x820084: return &c->dsov;
    case 0x8200e0: return &c->plm_e0;
    case 0x8200f4: return &c->plm_f4;
    case 0x118234: return &c->gfw;
    case 0x100ce0: return &c->lmr;
    }
    assert(a >= 0x820100 && a < 0x821000);
    return &c->opt[(a - 0x820000) / 4];
}

static int in_window(struct card *c, uint32_t row)
{ return row >= (c->record & 0x1ff) && row <= (c->record >> 16 & 0x1ff); }

static int mock_read(void *context, uint32_t a, uint32_t *v)
{
    struct card *c = context;
    if (a == 0x820000) *v = (c->stuck == 1 ? 2u : 4u) << 16;
    else if (a == 0x820088) *v = c->stuck == 2;
    else *v = *reg(c, a);
    return 0;
}

static int mock_write(void *context, uint32_t a, uint32_t v)
{
    struct card *c = context;
    if (++c->writes == c->fail_write) return -1;
    if (a == 0x820000) {
        if (v != 1) c->forbidden = 1; /* anything but READ, above all PROGRAM */
        assert(c->addr < 512);
        c->data = (c->en & 1) && in_window(c, c->addr) ? c->overlay[c->addr] : c->array[c->addr];
        return 0;
    }
    if (a == 0x820088) {
        if (v == 1) {
            assert(in_window(c, c->addr) && (c->en & 1));
            c->overlay[c->addr] = c->wdata ^ (c->addr == c->corrupt_row);
        }
        return 0;
    }
    /* Only the latches and the two overlay controls may be written by this code. */
    if (a != 0x820004 && a != 0x82000c && a != 0x820040 && a != 0x820050) c->forbidden = 1;
    *reg(c, a) = v;
    return 0;
}
static void mock_stall(void *context, uint32_t us) { (void)context; (void)us; }

static void fresh(struct card *c)
{
    unsigned i;
    memset(c, 0, sizeof(*c));
    c->boot0 = 0x170000a1; c->record = 0x01fb01e8; c->gfw = 0x3ff; c->lmr = 0x288;
    c->plm_e0 = c->plm_f4 = UINT32_MAX;
    for (i = 488; i < 508; ++i) c->array[i] = i;
    c->array[488] = 0x000d56bd; c->array[507] = 0xa0802007;
    *reg(c, 0x820350) = 0x25; *reg(c, 0x820690) = 0x381c7; *reg(c, 0x820364) = 0x600;
    *reg(c, 0x820368) = *reg(c, 0x82036c) = *reg(c, 0x8202c4) = 0x3c0000;
}

static unsigned replay(struct card *c)
{
    unsigned row = c->record & 0x1ff, factory = 0;
    assert(c->en & 1);
    while (row <= 507) {
        uint32_t word = c->overlay[row];
        if (word == c->array[488 + factory] && factory < 20) { ++factory; ++row; continue; }
        assert((word & 0x3f) == 0x3d);
        *reg(c, word >> 6 << 2) = c->overlay[row + 1];
        row += 2;
    }
    c->lmr = 0x308;
    return factory;
}

int main(void)
{
    static const uint32_t memory[] = {0x820364, 0x820368, 0x82036c, 0x8202c4};
    struct card c;
    cmp_gpu_io io = {{&c, mock_read, mock_write, NULL}, mock_stall, NULL, NULL, NULL};
    cmp_config config = {0};
    unsigned i, total;
    config.device = 0x2082; config.vram48 = config.initialize = 1;
    config.present = 0x1ff; config.values[CMP_FIELD_TPC5] = 0x10;

    fresh(&c);
    assert(cmp_iff_arm(&config, &io) == CMP_IFF_OK && !c.forbidden);
    total = c.writes;
    assert(c.en == 1 && c.record == 0x01fb01ca); /* 50 slots, as on the tested card */
    assert(replay(&c) == 20);
    for (i = 0; i < 4; ++i) assert(*reg(&c, memory[i]) == 0);
    assert(*reg(&c, 0x820350) == 0 && *reg(&c, 0x820690) == 0);
    assert(*reg(&c, 0x820774) == 0x10 && *reg(&c, 0x820768) == 0);
    assert(cmp_iff_verify(&config, &io) == CMP_IFF_OK);
    /* Arming an already armed card (warm restart) gives the same window. */
    assert(cmp_iff_arm(&config, &io) == CMP_IFF_OK && c.record == 0x01fb01ca && !c.forbidden);
    assert(cmp_iff_disarm(&io) == CMP_IFF_OK && c.en == 0 && c.record == 0x01fb01e8);

    /* A partition or a core that did not come up is reported. */
    for (i = 0; i < 4; ++i) {
        fresh(&c); assert(!cmp_iff_arm(&config, &io)); replay(&c);
        *reg(&c, memory[i]) = 0x400;
        assert(cmp_iff_verify(&config, &io) == CMP_IFF_VERIFY_FAILED);
    }
    fresh(&c); assert(!cmp_iff_arm(&config, &io)); replay(&c); c.lmr = 0x288;
    assert(cmp_iff_verify(&config, &io) == CMP_IFF_VERIFY_FAILED);
    fresh(&c); assert(!cmp_iff_arm(&config, &io)); replay(&c); *reg(&c, 0x820774) = 0;
    assert(cmp_iff_verify(&config, &io) == CMP_IFF_VERIFY_FAILED);

    /* Memory only; and a disabled GPC keeps its PES mask. */
    fresh(&c); config.present = 0;
    assert(!cmp_iff_arm(&config, &io) && replay(&c) == 20 && *reg(&c, 0x820350) == 0x25);
    fresh(&c); config.present = 1; config.values[CMP_FIELD_GPC] = 0x20;
    assert(!cmp_iff_arm(&config, &io) && replay(&c) == 20 && *reg(&c, 0x820690) == 0x38000);
    config.present = 0x1ff; config.values[CMP_FIELD_GPC] = 0;

    /* Refused before any write. */
    fresh(&c); c.dsov = 1; assert(cmp_iff_arm(&config, &io) == CMP_IFF_UNSUPPORTED && !c.writes);
    fresh(&c); c.plm_e0 = 0xffffff8f; assert(cmp_iff_arm(&config, &io) == CMP_IFF_UNSUPPORTED && !c.writes);
    fresh(&c); c.plm_f4 = 0xffffff8f; assert(cmp_iff_arm(&config, &io) == CMP_IFF_UNSUPPORTED && !c.writes);
    fresh(&c); c.gfw = 1; assert(cmp_iff_arm(&config, &io) == CMP_IFF_UNSUPPORTED && !c.writes);
    fresh(&c); c.boot0 = 0x1b2000a1; assert(cmp_iff_arm(&config, &io) == CMP_IFF_UNSUPPORTED && !c.writes);
    fresh(&c); config.device = 0x20c2; assert(cmp_iff_arm(&config, &io) == CMP_IFF_UNSUPPORTED && !c.writes);
    config.device = 0x2082;

    /* Unknown factory records, a bad overlay slot and stuck hardware all end disarmed. */
    fresh(&c); c.array[507] = 1; assert(cmp_iff_arm(&config, &io) == CMP_IFF_UNSUPPORTED && !c.en);
    fresh(&c); c.corrupt_row = 470;
    assert(cmp_iff_arm(&config, &io) == CMP_IFF_VERIFY_FAILED && !c.en && c.record == 0x01fb01e8);
    fresh(&c); c.stuck = 1; assert(cmp_iff_arm(&config, &io) == CMP_IFF_TIMEOUT && !c.en);
    fresh(&c); c.stuck = 2; assert(cmp_iff_arm(&config, &io) == CMP_IFF_TIMEOUT && !c.en);
    for (i = 1; i <= total; ++i) {
        fresh(&c); c.fail_write = i;
        assert(cmp_iff_arm(&config, &io) == CMP_IFF_IO_ERROR && !c.forbidden);
        assert(cmp_iff_disarm(&io) == CMP_IFF_OK && !c.en && c.record == 0x01fb01e8);
    }
    puts("SW-IFF overlay, replay and refusal PASS");
    return 0;
}
