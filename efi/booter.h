#ifndef CMP_BOOTER_H
#define CMP_BOOTER_H

#include "gpu_io.h"

enum cmp_booter_result {
    CMP_BOOTER_OK = 0,
    CMP_BOOTER_UNSUPPORTED = -1,
    CMP_BOOTER_IO_ERROR = -2,
    CMP_BOOTER_TIMEOUT = -3,
    CMP_BOOTER_VERIFY_FAILED = -4,
    CMP_BOOTER_UNSAFE = -5
};

#define CMP_BOOTER_ARENA_SIZE 0x17000u

int cmp_booter_prepare(const cmp_gpu_io *io, uint16_t device);
int cmp_booter_enable_p2p(const cmp_gpu_io *io, uint16_t device);

#endif
