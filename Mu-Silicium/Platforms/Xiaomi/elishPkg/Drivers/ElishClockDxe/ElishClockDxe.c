/** @file
  Real date/time for Xiaomi Pad 5 Pro (elish), built on the PM8150 RTC counter.
  Adapted from MunchClockDxe (edk2-msm-munch).
**/

#include <Uefi.h>

#include <Guid/EventGroup.h>
#include <Guid/FileInfo.h>
#include <Protocol/SimpleFileSystem.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

#define PMIC_ARB_CORE_BASE        0x0C440000U
#define PMIC_ARB_OBSERVER_BASE    0x0E600000U
#define PMIC_ARB_FEATURES         0x0004U
#define PMIC_ARB_APID_MAP_BASE    0x0900U
#define PMIC_ARB_MAX_APIDS        512U
#define PMIC_ARB_CMD              0x00U
#define PMIC_ARB_STATUS           0x08U
#define PMIC_ARB_RDATA0           0x18U
#define PMIC_ARB_OP_EXT_READL     1U
#define PMIC_ARB_STATUS_DONE      BIT0
#define PMIC_ARB_STATUS_ERROR     (BIT1 | BIT2 | BIT3)

#define PM8150_SID                0U
#define RTC_CTRL                  0x6046U
#define RTC_READ                  0x6048U

#define CLOCK_FILE                L"\\EFI\\elish\\clock.txt"
#define RTC_FILE                  L"\\EFI\\elish\\rtc.txt"
#define ELISH_DIR                 L"\\EFI\\elish"

STATIC EFI_GUID  mElishRtcGuid = { 0x62c5d410, 0x3b81, 0x4e79, { 0x8a, 0x11, 0x65, 0x6c, 0x69, 0x73, 0x68, 0x22 } };

#pragma pack(1)
typedef struct {
  UINT64  PmicSeconds;
  UINT64  Counter;
  UINT64  Frequency;
} ELISH_RTC_INFO;
#pragma pack()

STATIC
INT32
FindApid (
  IN UINT16  Ppid
  )
{
  UINT32 Count;
  UINT32 Index;

  Count = MmioRead32 (PMIC_ARB_CORE_BASE + PMIC_ARB_FEATURES) & 0x7FFU;
  if ((Count == 0) || (Count > PMIC_ARB_MAX_APIDS)) {
    Count = PMIC_ARB_MAX_APIDS;
  }

  for (Index = 0; Index < Count; Index++) {
    UINT32 Map;

    Map = MmioRead32 (PMIC_ARB_CORE_BASE + PMIC_ARB_APID_MAP_BASE + (Index * sizeof (UINT32)));
    if ((Map != 0) && (((Map >> 8) & 0xFFFU) == Ppid)) {
      return (INT32)Index;
    }
  }

  return -1;
}

STATIC
EFI_STATUS
SpmiRead (
  IN  UINT16  Address,
  OUT UINT8   *Value
  )
{
  INT32   Apid;
  UINTN   Channel;
  UINT32  Retry;
  UINT32  Status;

  Apid = FindApid ((UINT16)((PM8150_SID << 8) | (Address >> 8)));
  if (Apid < 0) {
    return EFI_NOT_FOUND;
  }

  Channel = PMIC_ARB_OBSERVER_BASE + (0x80U * (UINT32)Apid);
  MmioWrite32 (Channel + PMIC_ARB_CMD, (PMIC_ARB_OP_EXT_READL << 27) | ((Address & 0xFFU) << 4));
  for (Retry = 0; Retry < 1000; Retry++) {
    Status = MmioRead32 (Channel + PMIC_ARB_STATUS);
    if ((Status & PMIC_ARB_STATUS_DONE) != 0) {
      if ((Status & PMIC_ARB_STATUS_ERROR) != 0) {
        return EFI_DEVICE_ERROR;
      }
      *Value = (UINT8)MmioRead32 (Channel + PMIC_ARB_RDATA0);
      return EFI_SUCCESS;
    }
    MicroSecondDelay (1);
  }

  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
ReadRtcCounter (
  OUT UINT32  *Seconds
  )
{
  UINT8       B[4];
  UINT8       Again;
  UINT8       Ctrl;
  UINTN       I;
  EFI_STATUS  Status;

  Status = SpmiRead (RTC_CTRL, &Ctrl);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if ((Ctrl & BIT7) == 0) {
    return EFI_NOT_READY;
  }

  for (I = 0; I < 4; I++) {
    Status = SpmiRead ((UINT16)(RTC_READ + I), &B[I]);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  Status = SpmiRead (RTC_READ, &Again);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (Again < B[0]) {
    for (I = 0; I < 4; I++) {
      Status = SpmiRead ((UINT16)(RTC_READ + I), &B[I]);
      if (EFI_ERROR (Status)) {
        return Status;
      }
    }
  }

  *Seconds = (UINT32)B[0] | ((UINT32)B[1] << 8) | ((UINT32)B[2] << 16) | ((UINT32)B[3] << 24);
  return EFI_SUCCESS;
}

STATIC
VOID
EpochToTime (
  IN  INT64     Seconds,
  OUT EFI_TIME  *Time
  )
{
  INT64 Days;
  INT64 Rest;
  INT64 Z;
  INT64 Era;
  INT64 Doe;
  INT64 Yoe;
  INT64 Y;
  INT64 Doy;
  INT64 Mp;

  Days = Seconds / 86400;
  Rest = Seconds % 86400;
  if (Rest < 0) {
    Rest += 86400;
    Days--;
  }

  Z   = Days + 719468;
  Era = (Z >= 0 ? Z : Z - 146096) / 146097;
  Doe = Z - Era * 146097;
  Yoe = (Doe - Doe / 1460 + Doe / 36524 - Doe / 146096) / 365;
  Y   = Yoe + Era * 400;
  Doy = Doe - (365 * Yoe + Yoe / 4 - Yoe / 100);
  Mp  = (5 * Doy + 2) / 153;

  ZeroMem (Time, sizeof (*Time));
  Time->Day      = (UINT8)(Doy - (153 * Mp + 2) / 5 + 1);
  Time->Month    = (UINT8)(Mp < 10 ? Mp + 3 : Mp - 9);
  Time->Year     = (UINT16)(Y + (Time->Month <= 2 ? 1 : 0));
  Time->Hour     = (UINT8)(Rest / 3600);
  Time->Minute   = (UINT8)((Rest % 3600) / 60);
  Time->Second   = (UINT8)(Rest % 60);
  Time->TimeZone = EFI_UNSPECIFIED_TIMEZONE;
}

STATIC
BOOLEAN
ParseInt (
  IN OUT CONST CHAR8  **Cursor,
  IN     CONST CHAR8  *End,
  OUT    INT64        *Value
  )
{
  CONST CHAR8  *P;
  BOOLEAN      Neg;
  BOOLEAN      Any;
  INT64        V;

  P = *Cursor;
  while ((P < End) && ((*P == ' ') || (*P == '\t') || (*P == '\r') || (*P == '\n'))) {
    P++;
  }
  Neg = FALSE;
  if ((P < End) && (*P == '-')) {
    Neg = TRUE;
    P++;
  }
  V   = 0;
  Any = FALSE;
  while ((P < End) && (*P >= '0') && (*P <= '9')) {
    V   = V * 10 + (*P - '0');
    Any = TRUE;
    P++;
  }
  if (!Any) {
    return FALSE;
  }
  *Cursor = P;
  *Value  = Neg ? -V : V;
  return TRUE;
}

STATIC
BOOLEAN
ReadClockFile (
  OUT INT64  *Offset,
  OUT INT64  *TzMinutes
  )
{
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            I;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;
  CHAR8                            Buffer[128];
  UINTN                            Size;
  CONST CHAR8                      *Cursor;
  BOOLEAN                          Ok;

  Ok      = FALSE;
  Handles = NULL;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles))) {
    return FALSE;
  }

  for (I = 0; (I < Count) && !Ok; I++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
        EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
      continue;
    }

    if (!EFI_ERROR (Root->Open (Root, &File, CLOCK_FILE, EFI_FILE_MODE_READ, 0))) {
      Size = sizeof (Buffer) - 1;
      if (!EFI_ERROR (File->Read (File, &Size, Buffer)) && (Size > 0)) {
        Cursor = Buffer;
        Ok     = ParseInt (&Cursor, Buffer + Size, Offset);
        if (Ok && !ParseInt (&Cursor, Buffer + Size, TzMinutes)) {
          *TzMinutes = 0;
        }
      }
      File->Close (File);
    }
    Root->Close (Root);
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }
  return Ok;
}

STATIC
VOID
WriteRtcFile (
  IN UINT32  Pmic
  )
{
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            I;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *Dir;
  EFI_FILE_PROTOCOL                *File;
  CHAR8                            Text[24];
  UINTN                            Len;
  UINT32                           V;
  UINTN                            N;
  CHAR8                            Rev[12];
  EFI_STATUS                       Status;
  BOOLEAN                          Done;

  N = 0;
  V = Pmic;
  do {
    Rev[N++] = (CHAR8)('0' + (V % 10));
    V       /= 10;
  } while (V != 0);
  Len = 0;
  while (N > 0) {
    Text[Len++] = Rev[--N];
  }
  Text[Len++] = '\r';
  Text[Len++] = '\n';

  Done    = FALSE;
  Handles = NULL;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles))) {
    return;
  }

  for (I = 0; (I < Count) && !Done; I++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
        EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
      continue;
    }

    if (!EFI_ERROR (Root->Open (Root, &Dir, L"\\EFI", EFI_FILE_MODE_READ, 0))) {
      Dir->Close (Dir);
      if (!EFI_ERROR (Root->Open (Root, &Dir, ELISH_DIR, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                                  EFI_FILE_DIRECTORY))) {
        Dir->Close (Dir);
      }
      if (!EFI_ERROR (Root->Open (Root, &File, RTC_FILE, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
        File->Delete (File);
      }
      Status = Root->Open (Root, &File, RTC_FILE, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
      if (!EFI_ERROR (Status)) {
        N      = Len;
        Status = File->Write (File, &N, Text);
        if (!EFI_ERROR (Status)) {
          File->Flush (File);
          Done = TRUE;
        }
        File->Close (File);
      }
    }
    Root->Close (Root);
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }
}

STATIC
VOID
EFIAPI
ElishClockReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT32          Pmic;
  EFI_STATUS      Status;
  INT64           Offset;
  INT64           Tz;
  EFI_TIME        Time;
  ELISH_RTC_INFO  Info;

  (VOID)Context;
  gBS->CloseEvent (Event);

  Status = ReadRtcCounter (&Pmic);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "ElishClockDxe: ReadRtcCounter failed: %r\n", Status));
    return;
  }
  DEBUG ((DEBUG_INFO, "ElishClockDxe: PM8150 RTC=%u\n", Pmic));

  Info.PmicSeconds = Pmic;
  Info.Counter     = GetPerformanceCounter ();
  Info.Frequency   = GetPerformanceCounterProperties (NULL, NULL);
  gRT->SetVariable (L"ElishRtc", &mElishRtcGuid, EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                    sizeof (Info), &Info);
  WriteRtcFile (Pmic);

  Offset = 0;
  Tz     = 0;
  if (!ReadClockFile (&Offset, &Tz)) {
    DEBUG ((DEBUG_INFO, "ElishClockDxe: no clock.txt found\n"));
    return;
  }

  EpochToTime ((INT64)Pmic + Offset + Tz * 60, &Time);
  Status = gRT->SetTime (&Time);
  DEBUG ((DEBUG_INFO, "ElishClockDxe: SetTime %04u-%02u-%02u %02u:%02u -> %r\n", Time.Year, Time.Month, Time.Day, Time.Hour, Time.Minute, Status));
}

EFI_STATUS
EFIAPI
ElishClockDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT Event;

  (VOID)ImageHandle;
  (VOID)SystemTable;

  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_CALLBACK,
                ElishClockReadyToBoot,
                NULL,
                &gEfiEventReadyToBootGuid,
                &Event
                );
}
