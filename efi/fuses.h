#ifndef CMP_FUSES_H
#define CMP_FUSES_H

#include "config.h"

typedef struct {
    void *context;
    int (*read)(void *context, uint32_t offset, uint32_t *value);
    int (*write)(void *context, uint32_t offset, uint32_t value);
    void (*trace)(void *context, uint32_t offset, uint32_t expected,
                  uint32_t actual, int rollback);
} cmp_io;

enum cmp_fuses_result {
    CMP_FUSES_OK = 0,
    CMP_FUSES_UNSUPPORTED = -1,
    CMP_FUSES_IO_ERROR = -2,
    CMP_FUSES_VERIFY_FAILED = -3,
    CMP_FUSES_ROLLBACK_FAILED = -4
};

int cmp_apply_fuses(const cmp_config *config, const cmp_io *io);
int cmp_prepare_capabilities(const cmp_config *config, const cmp_io *io);

#endif
