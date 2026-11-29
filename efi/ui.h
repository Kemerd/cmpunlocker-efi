#ifndef CMP_UI_H
#define CMP_UI_H

#include <efi.h>

BOOLEAN cmp_ui_init(EFI_SYSTEM_TABLE *system_table);
BOOLEAN cmp_ui_write(const CHAR16 *text);
VOID cmp_ui_finish(VOID);

#endif
