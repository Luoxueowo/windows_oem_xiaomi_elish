#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/KeypadDeviceLib.h>

//
// SM8250 (elish) SPMI PMIC Arbiter v5
//
#define SPMI_CORE             0x0C440000UL
#define SPMI_OBSRVR           0x0E600000UL
#define SPMI_CNFG             0x0C40A000UL
#define SPMI_EE               0U

#define SPMI_VERSION_V5       0x50000000U
#define SPMI_VERSION_V7       0x70000000U
#define SPMI_FEATURES         0x04U
#define SPMI_MAX_APIDS        512U
#define SPMI_APID_MAP         0x900U
#define SPMI_CNFG_OWNER       0x700U
#define SPMI_OBS_EE_STRIDE    0x10000U
#define SPMI_OBS_APID_STRIDE  0x80U

#define SPMI_CMD              0x00U
#define SPMI_STATUS           0x08U
#define SPMI_RDATA0           0x18U
#define SPMI_OP_EXT_READL     1U
#define SPMI_STATUS_DONE      BIT0
#define SPMI_STATUS_ERRORS    0x0EU
#define SPMI_POLLS            10000U

//
// PM8150 (SID 0) Key Peripherals from elish.dtb
//   PON (power-on@800): PPID 0x008, PON_RT_STS (0x10)
//     BIT0 = KPDPWR_N_SET (Power)
//     BIT1 = RESIN_N_SET  (Volume Down)
//   GPIO6 (pinctrl@c000, vol_up active-low): PPID 0x0C5, RT_STS (0x10)
//     !(Val & BIT0) = Volume Up
//
#define ELISH_PPID_PON        0x008U
#define ELISH_PPID_GPIO6      0x0C5U
#define PMIC_REG_RT_STS       0x10U
#define PON_KPDPWR_N_SET      BIT0
#define PON_RESIN_N_SET       BIT1

#define MS2NS(ms) (((UINT64)(ms)) * 1000000ULL)

typedef enum {
  ELISH_KEY_POWER = 0,
  ELISH_KEY_VOLDOWN,
  ELISH_KEY_VOLUP,
  ELISH_KEY_COUNT
} ELISH_KEY_ID;

typedef struct {
  KEY_CONTEXT  EfiKeyContext;
  ELISH_KEY_ID KeyId;
} KEY_CONTEXT_PRIVATE;

STATIC INTN    mPonApid   = -1;
STATIC INTN    mGpio6Apid = -1;
STATIC BOOLEAN mSpmiReady = FALSE;
STATIC UINT32  mKeyMask   = 0;

STATIC EFI_KEY_DATA mKeyDataPowerDown      = { .Key = { .ScanCode = SCAN_RIGHT, } };
STATIC EFI_KEY_DATA mKeyDataPowerUp        = { .Key = { .ScanCode = SCAN_LEFT,  } };
STATIC EFI_KEY_DATA mKeyDataPowerLongpress = { .Key = { .ScanCode = SCAN_ESC,   } };

STATIC KEY_CONTEXT_PRIVATE mKeyVolumeUp;
STATIC KEY_CONTEXT_PRIVATE mKeyVolumeDown;
STATIC KEY_CONTEXT_PRIVATE mKeyPower;

STATIC KEY_CONTEXT_PRIVATE *mKeyList[] = {
  &mKeyVolumeUp,
  &mKeyVolumeDown,
  &mKeyPower
};

STATIC
INTN
SpmiFindApid (
  IN UINT32 Ppid,
  IN UINT32 Apids
  )
{
  INTN Found = -1;

  for (UINT32 Index = 0; Index < Apids; Index++) {
    UINT32 Map = MmioRead32 (SPMI_CORE + SPMI_APID_MAP + 4U * Index);
    if (Map == 0 || ((Map >> 8) & 0xFFFU) != Ppid) {
      continue;
    }

    if (Found < 0 || (MmioRead32 (SPMI_CNFG + SPMI_CNFG_OWNER + 4U * Index) & 7U) == SPMI_EE) {
      Found = (INTN)Index;
    }
  }

  return Found;
}

STATIC
EFI_STATUS
SpmiRead8 (
  IN  INTN   Apid,
  IN  UINT8  Reg,
  OUT UINT8 *Value
  )
{
  UINTN Observer;

  if (Apid < 0 || Value == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Observer = SPMI_OBSRVR + SPMI_OBS_EE_STRIDE * SPMI_EE + SPMI_OBS_APID_STRIDE * (UINTN)Apid;
  MmioWrite32 (Observer + SPMI_CMD, (SPMI_OP_EXT_READL << 27) | ((UINT32)Reg << 4));

  for (UINT32 Poll = 0; Poll < SPMI_POLLS; Poll++) {
    UINT32 Status = MmioRead32 (Observer + SPMI_STATUS);
    if ((Status & SPMI_STATUS_DONE) != 0) {
      if ((Status & SPMI_STATUS_ERRORS) != 0) {
        return EFI_DEVICE_ERROR;
      }
      *Value = (UINT8)MmioRead32 (Observer + SPMI_RDATA0);
      return EFI_SUCCESS;
    }
  }

  return EFI_TIMEOUT;
}

STATIC
VOID
LibKeyInitializeKeyContext (
  OUT KEY_CONTEXT *Context
  )
{
  ZeroMem (&Context->KeyData, sizeof (Context->KeyData));
  Context->Time      = 0;
  Context->State     = KEYSTATE_RELEASED;
  Context->Repeat    = FALSE;
  Context->Longpress = FALSE;
}

STATIC
VOID
LibKeyUpdateKeyStatus (
  IN OUT KEY_CONTEXT       *Context,
  IN     KEYPAD_RETURN_API *KeypadReturnApi,
  IN     ELISH_KEY_ID       KeyId,
  IN     BOOLEAN            IsPressed,
  IN     UINT64             Delta
  )
{
  if (IsPressed) {
    mKeyMask |= (1U << KeyId);
  } else {
    mKeyMask &= ~(1U << KeyId);
  }

  Context->Time += Delta;

  switch (Context->State) {
    case KEYSTATE_RELEASED:
      if (IsPressed) {
        Context->Time  = 0;
        Context->State = KEYSTATE_PRESSED;
      }
      break;

    case KEYSTATE_PRESSED:
      if (IsPressed) {
        if (Context->Repeat && Context->Time >= MS2NS (100)) {
          KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &Context->KeyData);
          Context->Time   = 0;
          Context->Repeat = TRUE;
        } else if (!Context->Longpress && Context->Time >= MS2NS (500)) {
          if (Context->KeyData.Key.UnicodeChar == CHAR_CARRIAGE_RETURN) {
            if ((mKeyMask & (1U << ELISH_KEY_VOLDOWN)) != 0) {
              KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &mKeyDataPowerDown);
            } else if ((mKeyMask & (1U << ELISH_KEY_VOLUP)) != 0) {
              KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &mKeyDataPowerUp);
            } else {
              KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &mKeyDataPowerLongpress);
            }
          } else {
            if ((mKeyMask & (1U << ELISH_KEY_POWER)) == 0) {
              KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &Context->KeyData);
              Context->Time   = 0;
              Context->Repeat = TRUE;
            }
          }

          Context->Longpress = TRUE;
        }
      } else {
        if (!Context->Longpress) {
          KeypadReturnApi->PushEfikeyBufTail (KeypadReturnApi, &Context->KeyData);
          Context->State = KEYSTATE_LONGPRESS_RELEASE;
        } else if (Context->Time >= MS2NS (10)) {
          Context->Time      = 0;
          Context->Repeat    = FALSE;
          Context->Longpress = FALSE;
          Context->State     = KEYSTATE_RELEASED;
        }
      }
      break;

    case KEYSTATE_LONGPRESS_RELEASE:
      Context->Time      = 0;
      Context->Repeat    = FALSE;
      Context->Longpress = FALSE;
      Context->State     = KEYSTATE_RELEASED;
      break;

    default:
      Context->State = KEYSTATE_RELEASED;
      break;
  }
}

RETURN_STATUS
EFIAPI
KeypadDeviceConstructor (
  VOID
  )
{
  UINT32 Version = MmioRead32 (SPMI_CORE);
  UINT32 Apids   = MmioRead32 (SPMI_CORE + SPMI_FEATURES) & 0x7FFU;

  mKeyVolumeUp.KeyId   = ELISH_KEY_VOLUP;
  mKeyVolumeDown.KeyId = ELISH_KEY_VOLDOWN;
  mKeyPower.KeyId      = ELISH_KEY_POWER;

  if (Version < SPMI_VERSION_V5 || Version >= SPMI_VERSION_V7) {
    DEBUG ((EFI_D_ERROR, "elish KeypadDeviceLib: Unsupported SPMI version 0x%08x\n", Version));
    return RETURN_SUCCESS;
  }

  if (Apids == 0 || Apids > SPMI_MAX_APIDS) {
    DEBUG ((EFI_D_ERROR, "elish KeypadDeviceLib: Invalid SPMI APID count %u\n", Apids));
    return RETURN_SUCCESS;
  }

  mPonApid   = SpmiFindApid (ELISH_PPID_PON, Apids);
  mGpio6Apid = SpmiFindApid (ELISH_PPID_GPIO6, Apids);
  mSpmiReady = (mPonApid >= 0);

  DEBUG ((EFI_D_INFO, "elish KeypadDeviceLib: PON APID=%d GPIO6 APID=%d\n", (INT32)mPonApid, (INT32)mGpio6Apid));
  return RETURN_SUCCESS;
}

EFI_STATUS
EFIAPI
KeypadDeviceReset (
  IN KEYPAD_DEVICE_PROTOCOL *This
  )
{
  mKeyMask = 0;

  LibKeyInitializeKeyContext (&mKeyVolumeUp.EfiKeyContext);
  mKeyVolumeUp.EfiKeyContext.KeyData.Key.ScanCode = SCAN_UP;

  LibKeyInitializeKeyContext (&mKeyVolumeDown.EfiKeyContext);
  mKeyVolumeDown.EfiKeyContext.KeyData.Key.ScanCode = SCAN_DOWN;

  LibKeyInitializeKeyContext (&mKeyPower.EfiKeyContext);
  mKeyPower.EfiKeyContext.KeyData.Key.UnicodeChar = CHAR_CARRIAGE_RETURN;

  return EFI_SUCCESS;
}

EFI_STATUS
KeypadDeviceGetKeys (
  IN KEYPAD_DEVICE_PROTOCOL *This,
  IN KEYPAD_RETURN_API      *KeypadReturnApi,
  IN UINT64                  Delta
  )
{
  UINT8   PonSts  = 0;
  UINT8   GpioSts = 1;
  BOOLEAN PonOk   = FALSE;
  BOOLEAN GpioOk  = FALSE;

  if (!mSpmiReady || KeypadReturnApi == NULL) {
    return EFI_SUCCESS;
  }

  if (!EFI_ERROR (SpmiRead8 (mPonApid, PMIC_REG_RT_STS, &PonSts))) {
    PonOk = TRUE;
  }

  if (mGpio6Apid >= 0 && !EFI_ERROR (SpmiRead8 (mGpio6Apid, PMIC_REG_RT_STS, &GpioSts))) {
    GpioOk = TRUE;
  }

  for (UINTN Index = 0; Index < ARRAY_SIZE (mKeyList); Index++) {
    KEY_CONTEXT_PRIVATE *Context   = mKeyList[Index];
    BOOLEAN              IsPressed = FALSE;

    switch (Context->KeyId) {
      case ELISH_KEY_POWER:
        if (PonOk) {
          IsPressed = ((PonSts & PON_KPDPWR_N_SET) != 0);
        }
        break;

      case ELISH_KEY_VOLDOWN:
        if (PonOk) {
          IsPressed = ((PonSts & PON_RESIN_N_SET) != 0);
        }
        break;

      case ELISH_KEY_VOLUP:
        if (GpioOk) {
          IsPressed = ((GpioSts & BIT0) == 0);
        }
        break;

      default:
        break;
    }

    LibKeyUpdateKeyStatus (&Context->EfiKeyContext, KeypadReturnApi, Context->KeyId, IsPressed, Delta);
  }

  return EFI_SUCCESS;
}
