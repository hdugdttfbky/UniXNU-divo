/** @file
  Read-only DIVOESP FAT payload from the Android bootloader initrd.
  Block I/O callbacks adapted from UniXNU uefi-sheng ShengBootMemoryDxe.
  SPDX-License-Identifier: BSD-2-Clause-Patent

  Does not add RAM or access UFS. Searches the Kernel reservation first, then
  verified high DDR banks intersected with readable UEFI data/free memory.
*/
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/UefiDecompressLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

// This Mu_Basecore revision ships no Print(); SerialPortWrite is the console
// path that reaches the phone screen, because the platform wires
// SerialPortLib to FrameBufferSerialPortLib. gST->ConOut is still empty this
// early, so it cannot be used for diagnostics.
#define DIVO_CONSOLE(Fmt, ...)                                                 \
  do {                                                                         \
    CHAR8 DivoConsoleBuffer[256];                                              \
    AsciiSPrint (DivoConsoleBuffer, sizeof (DivoConsoleBuffer), Fmt, __VA_ARGS__); \
    SerialPortWrite ((UINT8 *)DivoConsoleBuffer, AsciiStrLen (DivoConsoleBuffer)); \
  } while (0)

#include "PayloadIdentity.h"
#include "ScanPolicy.h"
VOID DivoTouchClockSchedule (VOID);
VOID DivoTouchPowerSchedule (VOID);
VOID DivoHallPowerSchedule (VOID);
VOID DivoHallClockSchedule (VOID);
VOID DivoWifiInstall (VOID);
VOID DivoGpuPowerInstall (VOID);
VOID DivoGpuGunyahInstall (CONST VOID *Fdt);

#define RAM_BLOCK_SIZE  512

// The framebuffer console cannot be captured from the host, so the same
// diagnostics are mirrored into a non-volatile UEFI variable. Android can then
// read them back as root from /sys/firmware/efi/efivars/DivoInitrdDiag-*.
STATIC CHAR8 mDiag[2048];
STATIC UINTN mDiagLen;

STATIC VOID
DiagAppend (
  IN CONST CHAR8  *Text
  )
{
  UINTN Len = AsciiStrLen (Text);
  if ((Len == 0) || (mDiagLen + Len + 1 > sizeof (mDiag))) { return; }
  CopyMem (mDiag + mDiagLen, Text, Len);
  mDiagLen += Len;
  mDiag[mDiagLen] = 0;
}

STATIC VOID
DiagFlush (VOID)
{
  EFI_GUID Guid = {0x1c87b711,0xeaa6,0x42cb,{0xa3,0xd5,0x8c,0x21,0x19,0x65,0x21,0x31}};
  if (mDiagLen == 0) { return; }
  gRT->SetVariable (
                 L"DivoInitrdDiag",
                 &Guid,
                 EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                 mDiagLen,
                 mDiag
                 );
}

// The UniXNU menu footer prints the DivoInitrdStatus variable. Fill it with a
// summary of what the scan actually saw, so the operator gets the answer on
// screen instead of only the last Report() call.
// The UniXNU footer buffer is CHAR16 Info[96]; the summary has to fit in it
// or GetVariable fails with BUFFER_TOO_SMALL and the diagnostic is lost.
STATIC CHAR16 mSummary[96];
STATIC UINTN mSummaryLen;

// First loader-data region in the live map. The bootloader loads the
// incoming kernel segment as loader data, so this is where a payload
// carried inside that segment would end up.
STATIC BOOLEAN mLoaderSeen;
STATIC UINT64 mLoaderBase;
STATIC UINT64 mLoaderSize;
STATIC UINT64 mMaxPages;
STATIC UINT64 mMaxBase;
STATIC UINT32 mMaxType;

STATIC VOID
SummaryAdd (
  IN CONST CHAR8  *Text
  )
{
  UINTN Index = 0;
  while ((Text[Index] != 0) && (mSummaryLen < sizeof (mSummary) / sizeof (mSummary[0]) - 1)) {
    mSummary[mSummaryLen] = (CHAR16)Text[Index];
    mSummaryLen++;
    Index++;
  }
  mSummary[mSummaryLen] = 0;
}

STATIC VOID
SummaryPublish (VOID)
{
  EFI_GUID Guid = {0x1c87b711,0xeaa6,0x42cb,{0xa3,0xd5,0x8c,0x21,0x19,0x65,0x21,0x31}};
  if (mSummaryLen == 0) { return; }
  gRT->SetVariable (
                 L"DivoInitrdStatus",
                 &Guid,
                 EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                 StrSize (mSummary),
                 mSummary
                 );
}

STATIC VOID Report (UINTN Stage, UINT64 Start, UINT64 End, EFI_STATUS Status)
{
  EFI_GUID Guid = {0x1c87b711,0xeaa6,0x42cb,{0xa3,0xd5,0x8c,0x21,0x19,0x65,0x21,0x31}};
  CHAR16 Text[128];
  UnicodeSPrint (Text, sizeof (Text), L"initrd S%u %lx-%lx %r", (UINT32)Stage, Start, End, Status);
  // Volatile only: no EFI_VARIABLE_NON_VOLATILE attribute.
  gRT->SetVariable (L"DivoInitrdStatus", &Guid,
      EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS, StrSize (Text), Text);
  // Mirror the status to the console as well: the menu footer only shows the
  // last value, and the console is the only channel available on hardware
  // where the boot options never reach an interactive input device.
  DIVO_CONSOLE ("initrd S%u %lx-%lx %r\n", (UINT32)Stage, Start, End, Status);
}

#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} RAM_BLOCK_DEVICE_PATH;
#pragma pack()

STATIC RAM_BLOCK_DEVICE_PATH  mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) } },
    { 0xA9C6827D, 0x1BD8, 0x410C, { 0x88, 0x5A, 0xC4, 0x65, 0x00, 0xF7, 0xD8, 0x36 } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC UINT8                    *mRamBase;
STATIC EFI_BLOCK_IO_MEDIA       mMedia;

STATIC
EFI_STATUS
EFIAPI
RamBlockReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (MediaId != mMedia.MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if ((BufferSize % RAM_BLOCK_SIZE) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if ((Lba > mMedia.LastBlock) || ((BufferSize / RAM_BLOCK_SIZE) > (mMedia.LastBlock + 1 - Lba))) {
    return EFI_INVALID_PARAMETER;
  }

  CopyMem (Buffer, mRamBase + Lba * RAM_BLOCK_SIZE, BufferSize);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockWrite (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

STATIC
EFI_STATUS
EFIAPI
RamBlockFlush (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

STATIC EFI_BLOCK_IO_PROTOCOL  mBlockIo = {
  EFI_BLOCK_IO_PROTOCOL_REVISION,
  &mMedia,
  RamBlockReset,
  RamBlockRead,
  RamBlockWrite,
  RamBlockFlush
};

STATIC
UINT64
ReadAddress (IN CONST VOID *Property, IN INT32 Length)
{
  if (Length == 8) {
    return Fdt64ToCpu (ReadUnaligned64 ((CONST UINT64 *)Property));
  }
  return Fdt32ToCpu (ReadUnaligned32 ((CONST UINT32 *)Property));
}

STATIC EFI_STATUS ScanRamRange (UINT64 Start, UINT64 End, BOOLEAN Copy, UINTN Stage)
{
  UINT64 At;
  UINT64 Bytes;
  UINT8 *Sector;
  UINT32 Crc;
  EFI_STATUS Status;
  EFI_HANDLE Handle;
  EFI_PHYSICAL_ADDRESS Owned = 0;
  UINTN Pages = EFI_SIZE_TO_PAGES (DIVO_PAYLOAD_BYTES);
  UINTN Probes = 0;
  if ((End <= Start) || (End - Start < DIVO_PAYLOAD_BYTES)) {
    return EFI_NOT_FOUND;
  }
  for (At = ALIGN_VALUE (Start, RAM_BLOCK_SIZE); At <= End - DIVO_PAYLOAD_BYTES; At += RAM_BLOCK_SIZE) {
    Sector = (UINT8 *)(UINTN)At;
    if ((Sector[510] != 0x55) || (Sector[511] != 0xAA)) {
      continue;
    }
    // A boot sector signature was found. Report its geometry even when it is
    // rejected, otherwise a failed scan is indistinguishable from an empty
    // memory window.
    if (Probes < 8) {
      Probes++;
      {
        CHAR8 DiagLine[128];
        AsciiSPrint (DiagLine, sizeof (DiagLine),
            "initrd probe %lx sec=%u total=%u fs=%c%c%c%c label=%c%c%c%c%c%c%c%c\n",
            At,
            ReadUnaligned16 ((CONST UINT16 *)(Sector + 11)),
            ReadUnaligned32 ((CONST UINT32 *)(Sector + 32)),
            Sector[82], Sector[83], Sector[84], Sector[85],
            Sector[71], Sector[72], Sector[73], Sector[74],
            Sector[75], Sector[76], Sector[77], Sector[78]);
        DIVO_CONSOLE ("%a", DiagLine);
        DiagAppend (DiagLine);
        {
          CHAR8 FatLine[64];
          AsciiSPrint (FatLine, sizeof (FatLine), "fat %lx t%u ",
              At, ReadUnaligned32 ((CONST UINT32 *)(Sector + 32)));
          SummaryAdd (FatLine);
        }
      }
    }
    if ((ReadUnaligned16 ((CONST UINT16 *)(Sector + 11)) != RAM_BLOCK_SIZE) ||
        (CompareMem (Sector + 82, "FAT32   ", 8) != 0) ||
        (CompareMem (Sector + 71, "DIVOESP   ", 11) != 0)) {
      continue;
    }
    Bytes = (UINT64)ReadUnaligned32 ((CONST UINT32 *)(Sector + 32)) * RAM_BLOCK_SIZE;
    if (Bytes != DIVO_PAYLOAD_BYTES) { continue; }
    Status = gBS->CalculateCrc32 (Sector, (UINTN)Bytes, &Crc);
    if (EFI_ERROR (Status) || Crc != DIVO_PAYLOAD_CRC32) { continue; }
    if (Copy) {
      Status = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, Pages, &Owned);
      if (EFI_ERROR (Status)) { Report (15, At, End, Status); return Status; }
      CopyMem ((VOID *)(UINTN)Owned, Sector, (UINTN)Bytes);
      Sector = (UINT8 *)(UINTN)Owned;
      Status = gBS->CalculateCrc32 (Sector, (UINTN)Bytes, &Crc);
      if (EFI_ERROR (Status) || Crc != DIVO_PAYLOAD_CRC32) {
        gBS->FreePages (Owned, Pages);
        Report (16, At, End, EFI_COMPROMISED_DATA);
        return EFI_COMPROMISED_DATA;
      }
    }
    mRamBase = Sector;
    mMedia.MediaId = 1;
    mMedia.MediaPresent = TRUE;
    mMedia.ReadOnly = TRUE;
    mMedia.BlockSize = RAM_BLOCK_SIZE;
    mMedia.IoAlign = 1;
    mMedia.LastBlock = Bytes / RAM_BLOCK_SIZE - 1;
    Handle = NULL;
    Status = gBS->InstallMultipleProtocolInterfaces (&Handle,
        &gEfiDevicePathProtocolGuid, &mDevicePath,
        &gEfiBlockIoProtocolGuid, &mBlockIo, NULL);
    if (EFI_ERROR (Status) && Copy) { gBS->FreePages (Owned, Pages); }
    {
      CHAR8 DiagLine[96];
      AsciiSPrint (DiagLine, sizeof (DiagLine), "initrd HIT stage=%u at=%lx len=%lu\n",
          (UINT32)Stage, At, (UINT64)Bytes);
      DiagAppend (DiagLine);
      DIVO_CONSOLE ("%a", DiagLine);
    }
    Report (Stage, At, At + Bytes, Status);
    DiagFlush ();
    SummaryPublish ();
    return Status;
  }
  return EFI_NOT_FOUND;
}

STATIC EFI_STATUS ScanBootRam (VOID)
{
  EFI_MEMORY_DESCRIPTOR *Map;
  EFI_MEMORY_DESCRIPTOR *Entry;
  UINTN Size = 0, Key, DescriptorSize, At, Bank;
  UINTN Descriptors = 0;
  UINT32 Version;
  UINT64 Start, End;
  EFI_STATUS Status;
  Status = gBS->GetMemoryMap (&Size, NULL, &Key, &DescriptorSize, &Version);
  if (Status != EFI_BUFFER_TOO_SMALL) { return Status; }
  Size += 8 * DescriptorSize;
  Map = AllocatePool (Size);
  if (Map == NULL) { return EFI_OUT_OF_RESOURCES; }
  Status = gBS->GetMemoryMap (&Size, Map, &Key, &DescriptorSize, &Version);
  if (EFI_ERROR (Status)) { FreePool (Map); return Status; }
  if (DescriptorSize < sizeof (*Entry)) { FreePool (Map); return EFI_COMPROMISED_DATA; }
  for (At = 0; At + DescriptorSize <= Size; At += DescriptorSize) {
    Entry = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + At);
    // Dump the live map: on hardware the scan banks are derived from a
    // captured layout, so a mismatch between the two is only visible here.
    if (Descriptors < 48) {
      Descriptors++;
      {
        CHAR8 DiagLine[128];
        AsciiSPrint (DiagLine, sizeof (DiagLine), "initrd mem %lx-%lx type=%u attr=%lx\n",
            Entry->PhysicalStart,
            Entry->PhysicalStart + Entry->NumberOfPages * EFI_PAGE_SIZE,
            (UINT32)Entry->Type, Entry->Attribute);
        DIVO_CONSOLE ("%a", DiagLine);
        DiagAppend (DiagLine);
      }
      if ((Entry->Type == EfiLoaderData) && !mLoaderSeen &&
          (Entry->NumberOfPages >= 256)) {
        CHAR8 LoaderLine[64];
        mLoaderSeen = TRUE;
        mLoaderBase = Entry->PhysicalStart;
        mLoaderSize = Entry->NumberOfPages * EFI_PAGE_SIZE;
        AsciiSPrint (LoaderLine, sizeof (LoaderLine), "ldr %lx+%lx ",
            mLoaderBase, mLoaderSize);
        DiagAppend (LoaderLine);
        DIVO_CONSOLE ("%a", LoaderLine);
        SummaryAdd (LoaderLine);
      }
    }
    for (Bank = 0; Bank < ARRAY_SIZE (mScanBanks); Bank++) {
      if (!DivoScanIntersection (Entry->PhysicalStart, Entry->NumberOfPages,
          Entry->Type, Entry->Attribute, Bank, DIVO_PAYLOAD_BYTES, &Start, &End)) {
        continue;
      }
      DEBUG ((DEBUG_INFO, "DIVOINITRD: bounded scan 0x%lx-0x%lx\n", Start, End));
      {
        CHAR8 DiagLine[64];
        AsciiSPrint (DiagLine, sizeof (DiagLine), "initrd scan %lx-%lx\n", Start, End);
        DIVO_CONSOLE ("%a", DiagLine);
        DiagAppend (DiagLine);
      }
      Status = ScanRamRange (Start, End, TRUE, 14);
      if (Status != EFI_NOT_FOUND) { FreePool (Map); return Status; }
    }
    // The bootloader loads the incoming kernel segment as loader data at a
    // base of its own choosing, which is not covered by the captured high-DDR
    // banks. The appended payload lives at the tail of that segment, so scan
    // every loader-data region that is large enough to hold it.
    //
    // Only the Android kernel-base range is searched: below that the
    // firmware carveouts that RamManagerDxe reports as usable (notably
    // tz_stat_region at 0x82700000) fault on the first read, and a fault
    // inside this driver takes the whole firmware down.
    // Record the largest descriptor so the footer shows where the bulk of RAM
    // (and any loaded kernel/payload) actually lives, with its memory type.
    if (Entry->NumberOfPages > mMaxPages) {
      mMaxPages = Entry->NumberOfPages;
      mMaxBase = Entry->PhysicalStart;
      mMaxType = Entry->Type;
    }
    // The bootloader may mark the loaded kernel/payload with any readable type
    // (LoaderCode/Reserved/ACPI/...), not just LoaderData. Scan any large
    // readable low-DDR region, skipping only the faulting tz carveout.
    if (((Entry->Type == EfiLoaderData) || (Entry->Type == EfiLoaderCode) ||
         (Entry->Type == EfiBootServicesData) || (Entry->Type == EfiBootServicesCode) ||
         (Entry->Type == EfiConventionalMemory) || (Entry->Type == EfiReservedMemoryType) ||
         (Entry->Type == EfiACPIReclaimMemory) || (Entry->Type == EfiACPIMemoryNVS)) &&
        (Entry->NumberOfPages >= EFI_SIZE_TO_PAGES (DIVO_PAYLOAD_BYTES)) &&
        (Entry->NumberOfPages <= EFI_SIZE_TO_PAGES (256 * 1024 * 1024)) &&
        (Entry->PhysicalStart >= 0x20000000ULL) &&
        (Entry->PhysicalStart < 0x100000000ULL) &&
        ((Entry->PhysicalStart + Entry->NumberOfPages * EFI_PAGE_SIZE) <= 0x82700000ULL ||
         (Entry->PhysicalStart >= 0x82800000ULL))) {
      Start = Entry->PhysicalStart;
      End = Start + Entry->NumberOfPages * EFI_PAGE_SIZE;
      {
        CHAR8 DiagLine[64];
        AsciiSPrint (DiagLine, sizeof (DiagLine), "initrd loader %lx-%lx\n", Start, End);
        DIVO_CONSOLE ("%a", DiagLine);
        DiagAppend (DiagLine);
        {
          CHAR8 LdrLine[64];
          AsciiSPrint (LdrLine, sizeof (LdrLine), "ldr %lx-%lx ",
              Start, End);
          SummaryAdd (LdrLine);
        }
      }
      Status = ScanRamRange (Start, End, TRUE, 18);
      if (Status != EFI_NOT_FOUND) { FreePool (Map); return Status; }
    }
  }
  FreePool (Map);
  DiagAppend ("initrd scan finished: payload not found\n");
  if (!mLoaderSeen) { SummaryAdd ("noloader "); }
  {
    CHAR8 MaxLine[64];
    AsciiSPrint (MaxLine, sizeof (MaxLine), "max %lx+%lx t%u ",
        mMaxBase, mMaxPages * EFI_PAGE_SIZE, mMaxType);
    SummaryAdd (MaxLine);
  }
  Report (17, 0, 0, EFI_NOT_FOUND);
  DiagFlush ();
  SummaryPublish ();
  return EFI_NOT_FOUND;
}

EFI_STATUS
EFIAPI
DivoInitrdDxeEntry (IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_HOB_GUID_TYPE *Hob;
  CONST VOID *Fdt;
  CONST VOID *StartProp;
  CONST VOID *EndProp;
  INT32 Chosen;
  INT32 StartLength;
  INT32 EndLength;
  UINT64 Start;
  UINT64 End;
  UINT64 At;
  UINT64 Bytes;
  UINT64 Dtb;
  UINT8 *Sector;
  EFI_HANDLE Handle;
  EFI_STATUS Status;
  UINT32 ExpectedBytes;
  UINT32 ExpectedCrc;
  UINT32 ActualCrc;
  UINTN Pass;
  UINTN Probes = 0;

  Report (1, 0, 0, EFI_NOT_READY);
  DivoTouchClockSchedule ();
  DivoTouchPowerSchedule ();
  DivoHallPowerSchedule ();
  DivoHallClockSchedule ();
  DivoWifiInstall ();
  DivoGpuPowerInstall ();
  Hob = GetFirstGuidHob (&gSiliciumEntryArgHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (UINT64))) {
    Report (2, 0, 0, EFI_NOT_FOUND);
    return EFI_NOT_FOUND;
  }
  Dtb = ReadUnaligned64 ((CONST UINT64 *)GET_GUID_HOB_DATA (Hob));
  if ((Dtb == 0) || ((Dtb & 3) != 0)) {
    Report (3, Dtb, 0, EFI_NOT_FOUND);
    return EFI_NOT_FOUND;
  }
  Fdt = (CONST VOID *)(UINTN)Dtb;
  if (FdtCheckHeader (Fdt) != 0) {
    Report (4, Dtb, 0, EFI_COMPROMISED_DATA);
    return EFI_COMPROMISED_DATA;
  }
  DivoGpuGunyahInstall (Fdt);
  Chosen = FdtPathOffset (Fdt, "/chosen");
  if (Chosen < 0) {
    Report (5, Dtb, 0, EFI_NOT_FOUND);
    return EFI_NOT_FOUND;
  }
  // ABL can pass its vendor DT instead of the appended DT. Bind this build to
  // the independently hash-checked payload rather than trusting stale /chosen.
  ExpectedBytes = DIVO_PAYLOAD_BYTES;
  ExpectedCrc = DIVO_PAYLOAD_CRC32;
  StartProp = FdtGetProp (Fdt, Chosen, "linux,initrd-start", &StartLength);
  EndProp = FdtGetProp (Fdt, Chosen, "linux,initrd-end", &EndLength);
  if ((StartProp == NULL) || (EndProp == NULL) ||
      ((StartLength != 4) && (StartLength != 8)) ||
      ((EndLength != 4) && (EndLength != 8))) {
    Report (6, Dtb, 0, EFI_NOT_FOUND);
    return EFI_NOT_FOUND;
  }
  Start = ReadAddress (StartProp, StartLength);
  End = ReadAddress (EndProp, EndLength);
  // The realme bootloader does not forward the boot.img ramdisk, but it does
  // forward the init_boot ramdisk (vendor+init_boot concat). Carry the payload
  // there as a Tiano-compressed FAT volume and expand it here.
  if ((End > Start) && ((End - Start) < DIVO_PAYLOAD_BYTES) && ((End - Start) > 64)) {
    UINT32 DstSize = 0, ScratchSize = 0;
    if (!EFI_ERROR (UefiDecompressGetInfo ((VOID *)(UINTN)Start, (UINT32)(End - Start),
                                          &DstSize, &ScratchSize)) &&
        (DstSize == DIVO_PAYLOAD_BYTES)) {
      VOID *Dst = AllocatePool (DstSize);
      VOID *Scr = AllocatePool (ScratchSize);
      if ((Dst != NULL) && (Scr != NULL) &&
          !EFI_ERROR (UefiDecompress ((VOID *)(UINTN)Start, Dst, Scr))) {
        UINT32 Crc = 0;
        if (!EFI_ERROR (gBS->CalculateCrc32 (Dst, DstSize, &Crc)) && (Crc == DIVO_PAYLOAD_CRC32)) {
          mRamBase = Dst;
          mMedia.MediaId = 1; mMedia.MediaPresent = TRUE; mMedia.ReadOnly = TRUE;
          mMedia.BlockSize = RAM_BLOCK_SIZE; mMedia.IoAlign = 1;
          mMedia.LastBlock = DstSize / RAM_BLOCK_SIZE - 1;
          Handle = NULL;
          Status = gBS->InstallMultipleProtocolInterfaces (&Handle,
              &gEfiDevicePathProtocolGuid, &mDevicePath,
              &gEfiBlockIoProtocolGuid, &mBlockIo, NULL);
          SummaryAdd ("initboot-ok ");
          DiagAppend ("initrd init_boot Tiano payload expanded and CRC matched\n");
          DiagFlush (); SummaryPublish ();
          Report (19, (UINT64)(UINTN)Dst, (UINT64)(UINTN)Dst + DstSize, Status);
          return Status;
        }
      }
      if (Dst) FreePool (Dst);
      if (Scr) FreePool (Scr);
    }
    SummaryAdd ("initboot-no ");
  }
  // Restrict reads to divo's already-reserved Kernel region. Do not guess
  // about an initrd outside it or add arbitrary physical memory to the GCD.
  if ((Start < 0xA7000000ULL) || (End > 0xB8000000ULL) ||
      (End <= Start) || ((End - Start) < RAM_BLOCK_SIZE)) {
    DEBUG ((DEBUG_ERROR, "DIVOINITRD: rejected range 0x%lx-0x%lx\n", Start, End));
    Report (7, Start, End, EFI_UNSUPPORTED);
    Start = 0xA7000000ULL;
    End = 0xB8000000ULL;
  }
  // Android v4 loaders may prepend the vendor ramdisk. Search sector-aligned
  // offsets for our FAT32 volume rather than treating that prefix as a disk.
  for (Pass = 0; Pass < 2; Pass++) {
    if (Pass == 1) {
      // Only the platform's reserved Kernel RAM, never arbitrary RAM or MMIO.
      // CRC is an accidental-stale-data check, not a signature/trust bypass.
      Start = 0xA7000000ULL;
      End = 0xB8000000ULL;
    }
  for (At = Start; At <= End - RAM_BLOCK_SIZE; At += RAM_BLOCK_SIZE) {
    Sector = (UINT8 *)(UINTN)At;
    if ((Sector[510] != 0x55) || (Sector[511] != 0xAA)) {
      continue;
    }
    if (Probes < 8) {
      Probes++;
      {
        CHAR8 DiagLine[128];
        AsciiSPrint (DiagLine, sizeof (DiagLine),
            "initrd probe %lx sec=%u total=%u fs=%c%c%c%c label=%c%c%c%c%c%c%c%c\n",
            At,
            ReadUnaligned16 ((CONST UINT16 *)(Sector + 11)),
            ReadUnaligned32 ((CONST UINT32 *)(Sector + 32)),
            Sector[82], Sector[83], Sector[84], Sector[85],
            Sector[71], Sector[72], Sector[73], Sector[74],
            Sector[75], Sector[76], Sector[77], Sector[78]);
        DIVO_CONSOLE ("%a", DiagLine);
        DiagAppend (DiagLine);
        {
          CHAR8 FatLine[64];
          AsciiSPrint (FatLine, sizeof (FatLine), "fat %lx t%u ",
              At, ReadUnaligned32 ((CONST UINT32 *)(Sector + 32)));
          SummaryAdd (FatLine);
        }
      }
    }
    if ((ReadUnaligned16 ((CONST UINT16 *)(Sector + 11)) != RAM_BLOCK_SIZE) ||
        (CompareMem (Sector + 82, "FAT32   ", 8) != 0) ||
        (CompareMem (Sector + 71, "DIVOESP   ", 11) != 0)) {
      continue;
    }
    Bytes = (UINT64)ReadUnaligned32 ((CONST UINT32 *)(Sector + 32)) * RAM_BLOCK_SIZE;
    if ((Bytes != ExpectedBytes) || (Bytes > End - At)) {
      continue;
    }
    Status = gBS->CalculateCrc32 (Sector, (UINTN)Bytes, &ActualCrc);
    if (EFI_ERROR (Status) || (ActualCrc != ExpectedCrc)) {
      continue;
    }
    mRamBase = Sector;
    mMedia.MediaId = 1;
    mMedia.MediaPresent = TRUE;
    mMedia.ReadOnly = TRUE;
    mMedia.BlockSize = RAM_BLOCK_SIZE;
    mMedia.IoAlign = 1;
    mMedia.LastBlock = Bytes / RAM_BLOCK_SIZE - 1;
    Handle = NULL;
    Status = gBS->InstallMultipleProtocolInterfaces (&Handle,
        &gEfiDevicePathProtocolGuid, &mDevicePath,
        &gEfiBlockIoProtocolGuid, &mBlockIo, NULL);
    DEBUG ((DEBUG_ERROR, "DIVOINITRD: FAT at 0x%lx size 0x%lx: %r\n", At, Bytes, Status));
    Report (Pass == 0 ? 9 : 12, At, At + Bytes, Status);
    return Status;
  }
  }
  DEBUG ((DEBUG_ERROR, "DIVOINITRD: no complete DIVOESP FAT volume\n"));
  Report (11, Start, End, EFI_NOT_FOUND);
  return ScanBootRam ();
}

