#ifndef CMP_IFF_H
#define CMP_IFF_H

#include "gpu_io.h"

enum cmp_iff_result {
    CMP_IFF_OK = 0,
    CMP_IFF_UNSUPPORTED = -1,
    CMP_IFF_IO_ERROR = -2,
    CMP_IFF_TIMEOUT = -3,
    CMP_IFF_VERIFY_FAILED = -4
};

/* Volatile only: records go to the SW-IFF SRAM overlay, which a function-level
 * reset replays before the card's own start-up. No fuse is ever programmed. */
int cmp_iff_arm(const cmp_config *config, const cmp_gpu_io *io);
/* After the reset: are all 12 memory partitions and the requested cores up? */
int cmp_iff_verify(const cmp_config *config, const cmp_gpu_io *io);
/* Back to the factory records; takes effect at the next function-level reset. */
int cmp_iff_disarm(const cmp_gpu_io *io);

#endif
