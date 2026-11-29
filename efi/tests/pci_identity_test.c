#include "pcie.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define CMP_PCIE_IDENTITY_MAX_WRITES 8u
#define CMP_PCIE_IDENTITY_MAX_READS 72u

struct model {
    uint32_t pci[1024], mmio[9], latch;
    unsigned int reads, writes, fail_read, fail_read2, fail_write;
    unsigned int ignore_control, ignore_id, mismatch, mismatch_after, corrupt_after;
    unsigned int mutate_mmio, mutate_pci, ignore_fuse_write;
    unsigned int offsets[8];
    uint32_t values[8];
};
static const uint32_t offsets[] = {0, 0x8204d8, 0x82056c, 0x820584,
                                   0x820040, 0x820084, 0x118234, 0x8200f8, 0x8200fc};
static int fail_read(struct model *m)
{
    ++m->reads;
    assert(m->reads <= CMP_PCIE_IDENTITY_MAX_READS);
    return m->reads == m->fail_read || m->reads == m->fail_read2;
}
static uint32_t visible(const struct model *m)
{
    return !m->mmio[3] && (m->pci[0x5c / 4] & 0x20) ? m->latch : m->pci[0];
}
static int pci_read(void *context, uint32_t offset, unsigned int width, uint32_t *value)
{
    struct model *m = context;
    if (fail_read(m)) return -1;
    if (offset == 4) { assert(width == 16); *value = m->pci[1] & 0xffff; }
    else if (offset == 0xe) { assert(width == 8); *value = (m->pci[3] >> 16) & 0xff; }
    else { assert(width == 32 && offset % 4 == 0); *value = offset ? m->pci[offset / 4] : visible(m); }
    return 0;
}
static int mmio_read(void *context, uint32_t offset, uint32_t *value)
{
    struct model *m = context;
    unsigned int i;
    if (fail_read(m)) return -1;
    if (offset >= 0x88000 && offset <= 0x88ffc) {
        *value = offset == 0x88000 ? visible(m) : m->pci[(offset - 0x88000) / 4];
        if (m->mismatch == offset || (m->writes == 4 && m->mismatch_after == offset))
            *value ^= 1;
        return 0;
    }
    for (i = 0; i < 9; ++i) if (offsets[i] == offset) {
        *value = m->mmio[i];
        if (m->corrupt_after && m->corrupt_after == offset && m->writes == 4) *value ^= 1;
        return 0;
    }
    assert(0);
    return -1;
}
static int pci_write(void *context, uint32_t offset, unsigned int width, uint32_t value)
{
    struct model *m = context;
    assert(width == 32 && (offset == 0 || offset == 0x5c || offset == 0x40));
    assert(m->writes < CMP_PCIE_IDENTITY_MAX_WRITES);
    m->offsets[m->writes] = offset;
    m->values[m->writes++] = value;
    if (offset == 0x40) {
        if (!(m->pci[0x70c/4] & 8)) {
            m->pci[0x2c/4] = m->pci[0x40/4] = value;
            m->pci[0x70c/4] |= 8;
        }
    } else if (offset == 0x5c) {
        if (!m->ignore_control) m->pci[offset / 4] = value;
    } else if ((m->pci[0x5c / 4] & 0x10) && !m->mmio[3] && !m->ignore_id) m->latch = value;
    if (m->writes == 4) {
        if (m->mutate_mmio) m->mmio[m->mutate_mmio - 1] ^= 1;
        if (m->mutate_pci) m->pci[m->mutate_pci] ^= m->mutate_pci == 1 ? 1 : 0x10000;
    }
    /* Failure is deliberately reported after the write has taken effect. */
    return m->writes == m->fail_write ? -1 : 0;
}
static int mmio_write(void *context, uint32_t offset, uint32_t value)
{
    struct model *m = context;
    assert(offset == 0x820584 && value <= 1);
    assert(m->writes < CMP_PCIE_IDENTITY_MAX_WRITES);
    m->offsets[m->writes] = offset;
    m->values[m->writes++] = value;
    if (m->writes != m->ignore_fuse_write) m->mmio[3] = value;
    return m->writes == m->fail_write ? -1 : 0;
}
static void init(struct model *m)
{
    memset(m, 0, sizeof(*m));
    m->pci[0] = 0x208210de;
    m->latch = 0x123410de;
    m->pci[1] = 6;
    m->pci[0x2c / 4] = m->pci[0x40 / 4] = 0x155710de;
    m->pci[0xab4 / 4] = UINT32_MAX;
    m->mmio[0] = 0x170000a1;
    m->mmio[1] = 0x2082;
    m->mmio[2] = 0x20c2;
    m->mmio[3] = m->mmio[4] = 1;
    m->mmio[6] = 0x3ff;
    m->mmio[7] = m->mmio[8] = UINT32_MAX;
}
static int run(struct model *m, unsigned int device_id)
{
    cmp_recovery_io io = {{m, mmio_read, mmio_write, NULL}, pci_read, pci_write, NULL};
    return cmp_pcie_set_device(&io, device_id);
}
static void restored(const struct model *m, const struct model *before, int identity_attempted)
{
    assert(memcmp(m->pci, before->pci, sizeof(m->pci)) == 0);
    assert(memcmp(m->mmio, before->mmio, sizeof(m->mmio)) == 0);
    assert(visible(m) == 0x208210de);
    if (identity_attempted) {
        assert(m->writes >= 7);
        assert(m->offsets[m->writes - 4] == 0x5c && m->values[m->writes - 4] == 0x10);
        assert(m->offsets[m->writes - 3] == 0 && m->values[m->writes - 3] == 0x208210de);
        assert(m->offsets[m->writes - 2] == 0x5c && m->values[m->writes - 2] == 0);
    } else {
        unsigned int i;
        assert(m->latch == before->latch);
        for (i = 0; i < m->writes; ++i) assert(m->offsets[i] != 0);
        assert(m->writes == 2 || m->writes == 4);
    }
    assert(m->offsets[m->writes - 1] == 0x820584 && m->values[m->writes - 1] == 1);
}
static void test_device(unsigned int device_id, unsigned int subsystem_id)
{
    struct model m, before, expected;
    unsigned int i;
    uint32_t target = ((uint32_t)device_id << 16) | 0x10deu;
    uint32_t subsystem = ((uint32_t)subsystem_id << 16) | 0x10deu;
    cmp_recovery_io missing = {{0, 0, 0, 0}, 0, 0, 0};
    assert(cmp_pcie_set_device(NULL, device_id) == CMP_PCIE_UNSUPPORTED);
    assert(cmp_pcie_set_device(&missing, device_id) == CMP_PCIE_UNSUPPORTED);
    init(&m); before = m;
    assert(run(&m, device_id) == CMP_PCIE_OK);
    assert(m.writes == 4 && m.reads == 49 && visible(&m) == target);
    assert(m.offsets[0] == 0x820584 && m.values[0] == 0);
    assert(m.offsets[1] == 0x5c && m.values[1] == 0x10);
    assert(m.offsets[2] == 0 && m.values[2] == target);
    assert(m.offsets[3] == 0x5c && m.values[3] == 0x20);
    expected = before; expected.pci[0x5c/4] = 0x20; expected.mmio[3] = 0;
    assert(memcmp(m.pci, expected.pci, sizeof(m.pci)) == 0);
    assert(memcmp(m.mmio, expected.mmio, sizeof(m.mmio)) == 0);
    for (i = 1; i <= 49; ++i) {
        init(&m); before = m; m.fail_read = i;
        assert(run(&m, device_id) == (i <= 26 ? CMP_PCIE_IO_ERROR : CMP_PCIE_COMMIT_UNVERIFIED));
        if (i <= 23) {
            assert(m.writes == 0 && m.latch == before.latch);
            assert(memcmp(m.pci, before.pci, sizeof(m.pci)) == 0);
            assert(memcmp(m.mmio, before.mmio, sizeof(m.mmio)) == 0);
        } else restored(&m, &before, i > 26);
    }
    for (i = 1; i <= 4; ++i) {
        init(&m); before = m; m.fail_write = i;
        assert(run(&m, device_id) == (i <= 2 ? CMP_PCIE_IO_ERROR : CMP_PCIE_COMMIT_UNVERIFIED));
        restored(&m, &before, i > 2);
    }
    for (i = 5; i <= 8; ++i) {
        init(&m); before = m; m.fail_read = 49; m.fail_write = i;
        assert(run(&m, device_id) == CMP_PCIE_ROLLBACK_FAILED);
        restored(&m, &before, 1);
    }
    for (i = 50; i <= 72; ++i) {
        init(&m); before = m; m.fail_read = 49; m.fail_read2 = i;
        assert(run(&m, device_id) == CMP_PCIE_ROLLBACK_FAILED);
        restored(&m, &before, 1);
    }
    init(&m); before = m; m.fail_read = 24; m.fail_write = 2;
    assert(run(&m, device_id) == CMP_PCIE_ROLLBACK_FAILED); restored(&m, &before, 0);
    for (i = 25; i <= 47; ++i) {
        init(&m); before = m; m.fail_read = 24; m.fail_read2 = i;
        assert(run(&m, device_id) == CMP_PCIE_ROLLBACK_FAILED); restored(&m, &before, 0);
    }
    for (i = 3; i <= 4; ++i) {
        init(&m); before = m; m.fail_read = 25; m.fail_write = i;
        assert(run(&m, device_id) == CMP_PCIE_ROLLBACK_FAILED); restored(&m, &before, 0);
    }
    init(&m); before = m; m.ignore_fuse_write = 1;
    assert(run(&m, device_id) == CMP_PCIE_VERIFY_FAILED); restored(&m, &before, 0);
    init(&m); m.fail_read = 49; m.ignore_fuse_write = 8;
    assert(run(&m, device_id) == CMP_PCIE_ROLLBACK_FAILED && m.mmio[3] == 0);
    init(&m); before = m; m.ignore_control = 1;
    assert(run(&m, device_id) == CMP_PCIE_VERIFY_FAILED); restored(&m, &before, 0);
    init(&m); before = m; m.ignore_id = 1;
    assert(run(&m, device_id) == CMP_PCIE_COMMIT_UNVERIFIED); restored(&m, &before, 1);
    assert(m.latch == before.latch);
    init(&m); m.pci[3] = 0x0000ffff;
    assert(run(&m, device_id) == CMP_PCIE_OK);
    for (i = 0; i < 9; ++i) {
        init(&m); m.mmio[i] ^= 1;
        assert(run(&m, device_id) == CMP_PCIE_OK);
    }
    {
        const unsigned int bad[] = {0, 1, 3};
        for (i = 0; i < sizeof(bad)/sizeof(bad[0]); ++i) {
            init(&m); m.pci[bad[i]] ^= bad[i] == 1 ? 2 : bad[i] == 3 ? 0x10000 : bad[i] == 0x70c/4 ? 8 : 1;
            assert(run(&m, device_id) == CMP_PCIE_UNSUPPORTED && m.writes == 0);
        }
    }
    init(&m); m.pci[0] = target;
    assert(run(&m, device_id) == CMP_PCIE_OK && m.writes == 0);
    init(&m); m.pci[0xab4/4] = 0xffffff8f;
    assert(run(&m, device_id) == CMP_PCIE_OK);
    {
        const unsigned int mirrors[] = {0x88000, 0x8802c, 0x88040, 0x8805c, 0x8870c, 0x88ab4};
        for (i = 0; i < sizeof(mirrors)/sizeof(mirrors[0]); ++i) {
            init(&m); m.mismatch = mirrors[i];
            assert(run(&m, device_id) == CMP_PCIE_UNSUPPORTED && m.writes == 0);
            init(&m); before = m; m.mismatch_after = mirrors[i];
            assert(run(&m, device_id) == CMP_PCIE_COMMIT_UNVERIFIED);
            restored(&m, &before, 1);
        }
    }
    for (i = 1; i < 9; ++i) {
        init(&m); before = m; m.corrupt_after = offsets[i];
        assert(run(&m, device_id) == CMP_PCIE_COMMIT_UNVERIFIED); restored(&m, &before, 1);
    }
    for (i = 1; i <= 9; ++i) {
        init(&m); before = m; m.mutate_mmio = i;
        assert(run(&m, device_id) == (i == 4 ? CMP_PCIE_COMMIT_UNVERIFIED : CMP_PCIE_ROLLBACK_FAILED));
        if (i == 4) restored(&m, &before, 1);
    }
    {
        const unsigned int mutated[] = {1, 3, 0x2c/4, 0x40/4, 0x70c/4, 0xab4/4};
        for (i = 0; i < sizeof(mutated)/sizeof(mutated[0]); ++i) {
            init(&m); m.mutate_pci = mutated[i];
            assert(run(&m, device_id) == CMP_PCIE_ROLLBACK_FAILED);
        }
    }
    {
        const unsigned int rejected[] = {
            0, 0x120b0, 0x120f1, UINT32_MAX
        };
        cmp_recovery_io io = {{&m, mmio_read, mmio_write, NULL}, pci_read, pci_write, NULL};
        for (i = 0; i < sizeof(rejected)/sizeof(rejected[0]); ++i) {
            init(&m);
            assert(cmp_pcie_set_device(&io, rejected[i]) == CMP_PCIE_UNSUPPORTED);
            assert(!m.reads && !m.writes);
        }
        for (i = 0; i < 2; ++i) {
            init(&m);
            assert(cmp_pcie_set_device(&io, device_id) == CMP_PCIE_OK);
            if (i) m.fail_write = 5;
            assert(cmp_pcie_set_subsystem(&io, subsystem_id) ==
                   (i ? CMP_PCIE_COMMIT_UNVERIFIED : CMP_PCIE_OK));
            assert(m.writes == 5 && m.offsets[4] == 0x40 && m.values[4] == subsystem);
            assert(visible(&m) == target && m.pci[0x5c/4] == 0x20);
            assert(m.pci[0x2c/4] == subsystem && m.pci[0x40/4] == subsystem);
            assert(m.pci[0x70c/4] == 8 && m.mmio[1] == 0x2082 && !m.mmio[3]);
        }
    }
}

int main(void)
{
    test_device(0x20b0, 0x1450);
    test_device(0x20f1, 0x145f);
    test_device(0x1235, 0x5678);
    puts("PCI hardware identity fault injection and combined subsystem PASS");
    return 0;
}
