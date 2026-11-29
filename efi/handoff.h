#ifndef CMP_HANDOFF_H
#define CMP_HANDOFF_H

#include <efi.h>

typedef VOID (*cmp_handoff_log)(CHAR16 *, ...);

EFI_STATUS cmp_handoff_load(EFI_HANDLE image);
BOOLEAN cmp_handoff_enabled(VOID);
EFI_STATUS cmp_handoff_arm(cmp_handoff_log log);
VOID cmp_handoff_cancel(VOID);
EFI_STATUS cmp_handoff_start(VOID);

#endif
