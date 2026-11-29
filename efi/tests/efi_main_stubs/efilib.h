#ifndef CMP_MAIN_TEST_EFILIB_H
#define CMP_MAIN_TEST_EFILIB_H
#include "efi.h"
VOID InitializeLib(EFI_HANDLE image, EFI_SYSTEM_TABLE *table);
VOID Print(CHAR16 *format, ...);
VOID VSPrint(CHAR16 *text, UINTN size, CHAR16 *format, va_list args);
EFI_STATUS LibLocateHandle(int type, EFI_GUID *guid, VOID *key,
                           UINTN *count, EFI_HANDLE **handles);
VOID FreePool(VOID *allocation);
VOID *AllocatePool(UINTN size);
EFI_DEVICE_PATH *FileDevicePath(EFI_HANDLE device, CHAR16 *path);
UINTN DevicePathSize(EFI_DEVICE_PATH *path);
VOID *LibGetVariableAndSize(CHAR16 *name, EFI_GUID *guid, UINTN *size);
EFI_DEVICE_PATH *DevicePathFromHandle(EFI_HANDLE handle);
EFI_DEVICE_PATH *AppendDevicePath(EFI_DEVICE_PATH *left, EFI_DEVICE_PATH *right);
#endif
