#ifndef CMP_PCIE_H
#define CMP_PCIE_H

#include "recovery.h"

enum cmp_pcie_result {
    CMP_PCIE_OK = 0,
    CMP_PCIE_UNSUPPORTED = -1,
    CMP_PCIE_IO_ERROR = -2,
    CMP_PCIE_TIMEOUT = -3,
    CMP_PCIE_VERIFY_FAILED = -4,
    CMP_PCIE_ROLLBACK_FAILED = -5,
    CMP_PCIE_COMMIT_UNVERIFIED = -6
};

#define CMP_PCIE_STALL_US 1000u

int cmp_pcie_train(const cmp_recovery_io *endpoint,
                   const cmp_recovery_io *upstream, unsigned int generation);

int cmp_pcie_set_subsystem(const cmp_recovery_io *endpoint,
                           unsigned int subsystem_id);

int cmp_pcie_set_device(const cmp_recovery_io *endpoint,
                        unsigned int device_id);

#endif
