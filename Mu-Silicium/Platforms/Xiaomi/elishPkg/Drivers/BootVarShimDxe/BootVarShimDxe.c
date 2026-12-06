/** @file
  Runtime EFI Variable shim for Xiaomi Pad 5 Pro (elish) Mu-Silicium.

  At OS runtime (after ExitBootServices), if writing UEFI boot variables
  (BootOrder, BootNext, Timeout, BootXXXX) fails on the underlying variable
  store, return EFI_SUCCESS so Windows Setup (windeploy / bcdboot) does not
  abort during the specialize phase.
**/

#include <Uefi.h>
#include <Guid/GlobalVariable.h>
#include <Guid/EventGroup.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>

STATIC EFI_SET_VARIABLE  mOrigSetVariable = NULL;
STATIC BOOLEAN           mAtRuntime       = FALSE;
STATIC EFI_EVENT         mExitBootEvent   = NULL;
STATIC EFI_EVENT         mVirtualEvent    = NULL;

STATIC
BOOLEAN
IsHexDigit (
  IN CHAR16  Ch
  )
{
  return ((Ch >= L'0' && Ch <= L'9') ||
          (Ch >= L'A' && Ch <= L'F') ||
          (Ch >= L'a' && Ch <= L'f'));
}

STATIC
BOOLEAN
IsBootGlobalVariable (
  IN CONST CHAR16  *Name
  )
{
  if (Name == NULL) {
    return FALSE;
  }

  if (StrCmp (Name, L"BootOrder") == 0 ||
      StrCmp (Name, L"BootNext") == 0 ||
      StrCmp (Name, L"Timeout") == 0) {
    return TRUE;
  }

  // BootXXXX (4 hex digits)
  if (StrLen (Name) == 8 &&
      Name[0] == L'B' && Name[1] == L'o' && Name[2] == L'o' && Name[3] == L't' &&
      IsHexDigit (Name[4]) && IsHexDigit (Name[5]) &&
      IsHexDigit (Name[6]) && IsHexDigit (Name[7])) {
    return TRUE;
  }

  return FALSE;
}

STATIC
EFI_STATUS
EFIAPI
ShimSetVariable (
  IN CHAR16    *VariableName,
  IN EFI_GUID  *VendorGuid,
  IN UINT32    Attributes,
  IN UINTN     DataSize,
  IN VOID      *Data
  )
{
  EFI_STATUS  Status;

  Status = mOrigSetVariable (VariableName, VendorGuid, Attributes, DataSize, Data);

  if (mAtRuntime &&
      EFI_ERROR (Status) &&
      VendorGuid != NULL &&
      CompareGuid (VendorGuid, &gEfiGlobalVariableGuid) &&
      IsBootGlobalVariable (VariableName)) {
    return EFI_SUCCESS;
  }

  return Status;
}

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mAtRuntime = TRUE;
}

STATIC
VOID
EFIAPI
OnVirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mOrigSetVariable != NULL) {
    gRT->ConvertPointer (0x0, (VOID **)&mOrigSetVariable);
  }
}

EFI_STATUS
EFIAPI
BootVarShimDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  if (gRT == NULL || gRT->SetVariable == NULL) {
    return EFI_UNSUPPORTED;
  }

  mOrigSetVariable = gRT->SetVariable;
  gRT->SetVariable = ShimSetVariable;
  gRT->Hdr.CRC32   = 0;
  gBS->CalculateCrc32 (gRT, gRT->Hdr.HeaderSize, &gRT->Hdr.CRC32);

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  OnExitBootServices,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mExitBootEvent
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  OnVirtualAddressChange,
                  NULL,
                  &gEfiEventVirtualAddressChangeGuid,
                  &mVirtualEvent
                  );
  return Status;
}
