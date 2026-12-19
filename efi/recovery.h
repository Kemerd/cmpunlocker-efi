#ifndef CMP_RECOVERY_H
#define CMP_RECOVERY_H

#include "fuses.h"

typedef struct {
    cmp_io mmio;
    int (*pci_read)(void *context, uint32_t offset, unsigned int width_bits,
                    uint32_t *value);
    int (*pci_write)(void *context, uint32_t offset, unsigned int width_bits,
                     uint32_t value);
    void (*stall_us)(void *context, uint32_t microseconds);
} cmp_recovery_io;

enum cmp_recovery_result {
    CMP_RECOVERY_OK = 0,
    CMP_RECOVERY_UNSUPPORTED = -1,
    CMP_RECOVERY_IO_ERROR = -2,
    CMP_RECOVERY_TIMEOUT = -3,
    CMP_RECOVERY_RESTORE_FAILED = -4
};

int cmp_recover_gpu(const cmp_recovery_io *io);
/* Function-level reset of a healthy GPU that keeps EN_SW_OVERRIDE as it is, so an
 * armed SW-IFF overlay is replayed. */
int cmp_reset_gpu(const cmp_recovery_io *io);

#endif
