#ifndef CMP_INITIALIZE_H
#define CMP_INITIALIZE_H

#include "config.h"
#include "gpu_io.h"

enum cmp_initialize_result {
    CMP_INITIALIZE_OK = 0,
    CMP_INITIALIZE_UNSUPPORTED = -1,
    CMP_INITIALIZE_IO_ERROR = -2,
    CMP_INITIALIZE_TIMEOUT = -3,
    CMP_INITIALIZE_VERIFY_FAILED = -4,
    CMP_INITIALIZE_ROLLBACK_FAILED = -5
};

int cmp_initialize_memory(const cmp_config *config, const cmp_gpu_io *io);
int cmp_initialize_topology(const cmp_config *config, const cmp_gpu_io *io);
int cmp_repair_nafll(const cmp_config *config, const cmp_gpu_io *io);
int cmp_apply_tpc_actions(const cmp_config *config, const cmp_gpu_io *io);

#endif
