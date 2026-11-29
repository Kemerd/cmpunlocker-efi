#ifndef CMP_MAIN_TEST_EFI_H
#define CMP_MAIN_TEST_EFI_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

typedef void VOID;
typedef void *EFI_HANDLE;
typedef uint8_t UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef uintptr_t UINTN;
typedef char CHAR8;
typedef wchar_t CHAR16;
typedef int BOOLEAN;
typedef UINTN EFI_STATUS;
typedef struct { UINT32 value; } EFI_GUID;
typedef struct { UINT16 Year; UINT8 Month, Day, Hour, Minute, Second; } EFI_TIME;
typedef struct text_output SIMPLE_TEXT_OUTPUT_INTERFACE;
typedef struct {
    EFI_HANDLE ConsoleOutHandle;
    SIMPLE_TEXT_OUTPUT_INTERFACE *ConOut;
} EFI_SYSTEM_TABLE;

#define TRUE 1
#define FALSE 0
#define EFI_SUCCESS 0
#define EFI_NOT_FOUND 1
#define EFI_DEVICE_ERROR 2
#define EFI_UNSUPPORTED 3
#define EFI_SECURITY_VIOLATION 4
#define EFI_OUT_OF_RESOURCES 5
#define EFI_INVALID_PARAMETER 6
#define EFI_BAD_BUFFER_SIZE 7
#define EFI_ABORTED 8
#define EFI_NOT_READY 9
#define EFI_ERROR(status) ((status) != EFI_SUCCESS)
#define EFI_FILE_MODE_READ 1u
#define EFI_FILE_MODE_WRITE 2u
#define EFI_FILE_MODE_CREATE 4u
#define EFI_FILE_DIRECTORY 16u
#define EFI_PCI_IO_PROTOCOL_GUID {1}
#define EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID {2}
#define EFI_LOADED_IMAGE_PROTOCOL_GUID {3}
#define EFI_GLOBAL_VARIABLE {4}
#define EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID {5}
#define ByProtocol 0
#define uefi_call_wrapper(function, count, ...) function(__VA_ARGS__)

typedef struct efi_file *EFI_FILE_HANDLE;
struct efi_file {
    EFI_STATUS (*Open)(EFI_FILE_HANDLE, EFI_FILE_HANDLE *, CHAR16 *, UINT64, UINT64);
    EFI_STATUS (*Close)(EFI_FILE_HANDLE);
    EFI_STATUS (*Read)(EFI_FILE_HANDLE, UINTN *, VOID *);
    EFI_STATUS (*Write)(EFI_FILE_HANDLE, UINTN *, VOID *);
    EFI_STATUS (*Flush)(EFI_FILE_HANDLE);
    EFI_STATUS (*SetPosition)(EFI_FILE_HANDLE, UINT64);
};
typedef struct efi_fs EFI_FILE_IO_INTERFACE;
struct efi_fs { EFI_STATUS (*OpenVolume)(EFI_FILE_IO_INTERFACE *, EFI_FILE_HANDLE *); };
typedef struct { UINT8 Type, SubType, Length[2]; } EFI_DEVICE_PATH;
typedef struct {
    EFI_HANDLE DeviceHandle;
    EFI_DEVICE_PATH *FilePath;
    VOID *LoadOptions;
    UINT32 LoadOptionsSize;
} EFI_LOADED_IMAGE;
typedef struct { BOOLEAN CursorVisible; } SIMPLE_TEXT_OUTPUT_MODE;
struct text_output {
    EFI_STATUS (*ClearScreen)(SIMPLE_TEXT_OUTPUT_INTERFACE *);
    EFI_STATUS (*EnableCursor)(SIMPLE_TEXT_OUTPUT_INTERFACE *, BOOLEAN);
    SIMPLE_TEXT_OUTPUT_MODE *Mode;
};
typedef struct { UINT32 RedMask, GreenMask, BlueMask, ReservedMask; } EFI_PIXEL_BITMASK;
typedef enum {
    PixelRedGreenBlueReserved8BitPerColor,
    PixelBlueGreenRedReserved8BitPerColor,
    PixelBitMask, PixelBltOnly, PixelFormatMax
} EFI_GRAPHICS_PIXEL_FORMAT;
typedef struct {
    UINT32 Version, HorizontalResolution, VerticalResolution;
    EFI_GRAPHICS_PIXEL_FORMAT PixelFormat;
    EFI_PIXEL_BITMASK PixelInformation;
    UINT32 PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;
typedef struct { UINT8 Blue, Green, Red, Reserved; } EFI_GRAPHICS_OUTPUT_BLT_PIXEL;
typedef enum {
    EfiBltVideoFill, EfiBltVideoToBltBuffer, EfiBltBufferToVideo,
    EfiBltVideoToVideo, EfiGraphicsOutputBltOperationMax
} EFI_GRAPHICS_OUTPUT_BLT_OPERATION;
typedef struct {
    UINT32 MaxMode, Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *Info;
    UINTN SizeOfInfo;
    UINT64 FrameBufferBase;
    UINTN FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;
typedef struct graphics_output EFI_GRAPHICS_OUTPUT_PROTOCOL;
struct graphics_output {
    EFI_STATUS (*QueryMode)(EFI_GRAPHICS_OUTPUT_PROTOCOL *, UINT32, UINTN *,
                            EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **);
    EFI_STATUS (*SetMode)(EFI_GRAPHICS_OUTPUT_PROTOCOL *, UINT32);
    EFI_STATUS (*Blt)(EFI_GRAPHICS_OUTPUT_PROTOCOL *, EFI_GRAPHICS_OUTPUT_BLT_PIXEL *,
                      EFI_GRAPHICS_OUTPUT_BLT_OPERATION, UINTN, UINTN, UINTN, UINTN,
                      UINTN, UINTN, UINTN);
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *Mode;
};
typedef struct {
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE, EFI_GUID *, VOID **);
    EFI_STATUS (*Stall)(UINTN);
    EFI_STATUS (*LoadImage)(BOOLEAN, EFI_HANDLE, EFI_DEVICE_PATH *, VOID *, UINTN, EFI_HANDLE *);
    EFI_STATUS (*UnloadImage)(EFI_HANDLE);
    EFI_STATUS (*StartImage)(EFI_HANDLE, UINTN *, CHAR16 **);
} EFI_BOOT_SERVICES;
typedef struct { EFI_STATUS (*GetTime)(EFI_TIME *, VOID *); } EFI_RUNTIME_SERVICES;
extern EFI_BOOT_SERVICES *BS;
extern EFI_RUNTIME_SERVICES *RT;

#endif
