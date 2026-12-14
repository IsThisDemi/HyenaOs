/* efi.h — the parts of the UEFI 2.x interfaces hyenaboot uses (layouts as in
 * the UEFI specification; unused members are kept as void * to hold their
 * place).  AArch64 UEFI uses the ordinary AAPCS64 calling convention. */
#pragma once
#include <stdint.h>

typedef uint64_t UINTN;
typedef uint64_t EFI_STATUS;
typedef void *EFI_HANDLE;
typedef uint16_t CHAR16;
typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } EFI_GUID;

#define EFI_SUCCESS            0
#define EFI_ERR(n)             (0x8000000000000000ull | (n))
#define EFI_BUFFER_TOO_SMALL   EFI_ERR(5)
#define EFI_INVALID_PARAMETER  EFI_ERR(2)

typedef struct { uint64_t Signature; uint32_t Revision, HeaderSize, CRC32, Reserved; } EFI_TABLE_HEADER;

typedef struct EFI_SIMPLE_TEXT_OUTPUT {
    EFI_STATUS (*Reset)(struct EFI_SIMPLE_TEXT_OUTPUT *, uint8_t);
    EFI_STATUS (*OutputString)(struct EFI_SIMPLE_TEXT_OUTPUT *, const CHAR16 *);
    void *TestString, *QueryMode, *SetMode, *SetAttribute;
    EFI_STATUS (*ClearScreen)(struct EFI_SIMPLE_TEXT_OUTPUT *);
    void *SetCursorPosition, *EnableCursor, *Mode;
} EFI_SIMPLE_TEXT_OUTPUT;

enum { AllocateAnyPages, AllocateMaxAddress, AllocateAddress };
enum { EfiReservedMemoryType, EfiLoaderCode, EfiLoaderData };

typedef struct {
    uint32_t Type, Pad;
    uint64_t PhysicalStart, VirtualStart, NumberOfPages, Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void *RaiseTPL, *RestoreTPL;
    EFI_STATUS (*AllocatePages)(int type, int memtype, UINTN pages, uint64_t *addr);
    EFI_STATUS (*FreePages)(uint64_t addr, UINTN pages);
    EFI_STATUS (*GetMemoryMap)(UINTN *size, EFI_MEMORY_DESCRIPTOR *map, UINTN *key, UINTN *descsize, uint32_t *descver);
    EFI_STATUS (*AllocatePool)(int memtype, UINTN size, void **buf);
    EFI_STATUS (*FreePool)(void *buf);
    void *CreateEvent, *SetTimer, *WaitForEvent, *SignalEvent, *CloseEvent, *CheckEvent;
    void *InstallProtocolInterface, *ReinstallProtocolInterface, *UninstallProtocolInterface;
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE, const EFI_GUID *, void **);
    void *Reserved, *RegisterProtocolNotify, *LocateHandle, *LocateDevicePath, *InstallConfigurationTable;
    void *LoadImage, *StartImage, *Exit, *UnloadImage;
    EFI_STATUS (*ExitBootServices)(EFI_HANDLE, UINTN key);
    void *GetNextMonotonicCount;
    EFI_STATUS (*Stall)(UINTN microseconds);
    EFI_STATUS (*SetWatchdogTimer)(UINTN, uint64_t, UINTN, CHAR16 *);
    void *ConnectController, *DisconnectController, *OpenProtocol, *CloseProtocol;
    void *OpenProtocolInformation, *ProtocolsPerHandle, *LocateHandleBuffer;
    EFI_STATUS (*LocateProtocol)(const EFI_GUID *, void *registration, void **iface);
    /* … (not used) */
} EFI_BOOT_SERVICES;

/* Graphics output: the firmware's framebuffer (any UEFI machine has one). */
typedef struct {
    uint32_t Version, HorizontalResolution, VerticalResolution;
    uint32_t PixelFormat;                             /* 0 RGBX, 1 BGRX, 2 bit mask, 3 blt only */
    uint32_t PixelInformation[4];                     /* red, green, blue, reserved masks */
    uint32_t PixelsPerScanLine;
} EFI_GOP_MODE_INFO;
typedef struct {
    uint32_t MaxMode, Mode;
    EFI_GOP_MODE_INFO *Info;
    UINTN SizeOfInfo;
    uint64_t FrameBufferBase;
    UINTN FrameBufferSize;
} EFI_GOP_MODE;
typedef struct EFI_GOP {
    EFI_STATUS (*QueryMode)(struct EFI_GOP *, uint32_t mode, UINTN *size, EFI_GOP_MODE_INFO **info);
    EFI_STATUS (*SetMode)(struct EFI_GOP *, uint32_t mode);
    void *Blt;
    EFI_GOP_MODE *Mode;
} EFI_GOP;

typedef struct { EFI_GUID VendorGuid; void *VendorTable; } EFI_CONFIGURATION_TABLE;

typedef struct {
    uint16_t Year; uint8_t Month, Day, Hour, Minute, Second, Pad1;
    uint32_t Nanosecond; int16_t TimeZone; uint8_t Daylight, Pad2;
} EFI_TIME;
typedef struct {
    EFI_TABLE_HEADER Hdr;
    EFI_STATUS (*GetTime)(EFI_TIME *time, void *capabilities);
} EFI_RUNTIME_SERVICES;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    CHAR16 *FirmwareVendor;
    uint32_t FirmwareRevision;
    EFI_HANDLE ConsoleInHandle; void *ConIn;
    EFI_HANDLE ConsoleOutHandle; EFI_SIMPLE_TEXT_OUTPUT *ConOut;
    EFI_HANDLE StandardErrorHandle; EFI_SIMPLE_TEXT_OUTPUT *StdErr;
    EFI_RUNTIME_SERVICES *RuntimeServices;
    EFI_BOOT_SERVICES *BootServices;
    UINTN NumberOfTableEntries;
    EFI_CONFIGURATION_TABLE *ConfigurationTable;
} EFI_SYSTEM_TABLE;

typedef struct {
    uint32_t Revision; EFI_HANDLE ParentHandle; EFI_SYSTEM_TABLE *SystemTable;
    EFI_HANDLE DeviceHandle; void *FilePath; void *Reserved;
    uint32_t LoadOptionsSize; void *LoadOptions;
    void *ImageBase; uint64_t ImageSize; int ImageCodeType, ImageDataType; void *Unload;
} EFI_LOADED_IMAGE;

typedef struct EFI_FILE {
    uint64_t Revision;
    EFI_STATUS (*Open)(struct EFI_FILE *, struct EFI_FILE **, const CHAR16 *name, uint64_t mode, uint64_t attr);
    EFI_STATUS (*Close)(struct EFI_FILE *);
    void *Delete;
    EFI_STATUS (*Read)(struct EFI_FILE *, UINTN *size, void *buf);
    void *Write, *GetPosition, *SetPosition;
    EFI_STATUS (*GetInfo)(struct EFI_FILE *, const EFI_GUID *, UINTN *size, void *buf);
} EFI_FILE;

typedef struct EFI_SIMPLE_FILE_SYSTEM {
    uint64_t Revision;
    EFI_STATUS (*OpenVolume)(struct EFI_SIMPLE_FILE_SYSTEM *, EFI_FILE **root);
} EFI_SIMPLE_FILE_SYSTEM;

typedef struct {
    uint64_t Size, FileSize, PhysicalSize;
    uint8_t CreateTime[16], LastAccessTime[16], ModificationTime[16];
    uint64_t Attribute;
    CHAR16 FileName[1];
} EFI_FILE_INFO;

/* Device paths: a chain of nodes; type 4/1 is a hard-drive partition. */
typedef struct { uint8_t Type, SubType, Length[2]; } EFI_DEVICE_PATH;
typedef struct __attribute__((packed)) {
    EFI_DEVICE_PATH Header;
    uint32_t PartitionNumber;
    uint64_t PartitionStart, PartitionSize;
    uint8_t Signature[16];
    uint8_t MBRType, SignatureType;                   /* 2, 2: GPT, GUID */
} EFI_HARDDRIVE_DEVICE_PATH;

#define EFI_FILE_MODE_READ 1ull
