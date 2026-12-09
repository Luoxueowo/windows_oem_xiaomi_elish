/** @file
  USB host bring-up for Xiaomi Pad 5 Pro (elish, SM8250-AC): primary DWC3 controller (usb30_prim).
  Adapted from MunchUsbDxe (edk2-msm-munch).
**/

#include <Uefi.h>

#include <Guid/EventGroup.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#define GCC_BASE                       0x00100000U
#define GCC_QUSB2PHY_PRIM_BCR          0x12000U
#define GCC_USB30_PRIM_GDSCR           0x0F004U
#define GCC_USB30_PRIM_MOCK_UTMI_CBCR  0x0F01CU

#define USB_BASE                       0x0A600000U
#define DWC3_GCTL                      0xC110U
#define DWC3_GSTS                      0xC118U
#define DWC3_DCTL                      0xC704U
#define DWC3_DSTS                      0xC70CU
#define DWC3_GCTL_PRTCAPDIR_MASK       (BIT12 | BIT13)
#define DWC3_GCTL_PRTCAP_HOST          (1U << 12)
#define DWC3_DCTL_RUN_STOP             BIT31
#define DWC3_DSTS_DEVCTRLHLT           BIT22

#define HSPHY_BASE                     0x088E3000U
#define PHY_UTMI_CTRL0                 0x3CU
#define PHY_UTMI_CTRL5                 0x50U
#define PHY_CTRL_COMMON0               0x54U
#define PHY_CTRL_COMMON1               0x58U
#define PHY_CTRL_COMMON2               0x5CU
#define PHY_CTRL1                      0x60U
#define PHY_CTRL2                      0x64U
#define PHY_OVERRIDE_X0                0x6CU
#define PHY_OVERRIDE_X1                0x70U
#define PHY_OVERRIDE_X2                0x74U
#define PHY_CFG0                       0x94U
#define PHY_REFCLK_CTRL                0xA0U

#define QSCRATCH_BASE                  (USB_BASE + 0xF8800U)
#define QSCRATCH_GENERAL_CFG           0x08U
#define PIPE_UTMI_CLK_SEL              BIT0
#define PIPE3_PHYSTATUS_SW             BIT3
#define PIPE_UTMI_CLK_DIS              BIT8

STATIC
BOOLEAN
WaitClockOn (
  IN UINT32  CbcrOffset
  )
{
  UINT32 Retry;

  for (Retry = 0; Retry < 1000; Retry++) {
    if ((MmioRead32 (GCC_BASE + CbcrOffset) & BIT31) == 0) {
      return TRUE;
    }
    MicroSecondDelay (10);
  }

  return FALSE;
}

STATIC
VOID
PhyMask (
  IN UINT32  Offset,
  IN UINT32  Mask,
  IN UINT32  Value
  )
{
  UINT32 V;

  V = MmioRead32 (HSPHY_BASE + Offset);
  V = (V & ~Mask) | (Value & Mask);
  MmioWrite32 (HSPHY_BASE + Offset, V);
  MmioRead32 (HSPHY_BASE + Offset);
}

STATIC
VOID
InitHsPhy (
  VOID
  )
{
  MmioOr32 (GCC_BASE + GCC_QUSB2PHY_PRIM_BCR, BIT0);
  MicroSecondDelay (150);
  MmioAnd32 (GCC_BASE + GCC_QUSB2PHY_PRIM_BCR, ~(UINT32)BIT0);
  MicroSecondDelay (150);

  PhyMask (PHY_CFG0, BIT1, BIT1);
  PhyMask (PHY_UTMI_CTRL5, BIT1, BIT1);
  PhyMask (PHY_CTRL_COMMON0, 0x70, 0);
  PhyMask (PHY_CTRL_COMMON1, BIT5, BIT5);
  PhyMask (PHY_REFCLK_CTRL, 0x3, 0x2);
  PhyMask (PHY_CTRL_COMMON1, BIT4, BIT4);
  PhyMask (PHY_CTRL1, BIT0, BIT0);

  MmioWrite32 (HSPHY_BASE + PHY_OVERRIDE_X0, 0xE7);
  MmioWrite32 (HSPHY_BASE + PHY_OVERRIDE_X1, 0xC9);
  MmioWrite32 (HSPHY_BASE + PHY_OVERRIDE_X2, 0x21);

  PhyMask (PHY_CTRL_COMMON2, BIT0, BIT0);
  PhyMask (PHY_CTRL2, BIT3 | BIT2, BIT3 | BIT2);
  PhyMask (PHY_UTMI_CTRL0, BIT0, BIT0);
  PhyMask (PHY_CTRL_COMMON0, BIT2, 0);
  PhyMask (PHY_UTMI_CTRL5, BIT1, 0);
  PhyMask (PHY_CTRL2, BIT3, 0);
  PhyMask (PHY_CFG0, BIT1, 0);
}

STATIC
EFI_STATUS
EnableUsbHost (
  OUT UINT32  *XhciCaps
  )
{
  UINT32 Value;
  UINT32 Retry;

  if ((MmioRead32 (GCC_BASE + GCC_USB30_PRIM_GDSCR) & BIT31) == 0) {
    return EFI_NOT_READY;
  }

  InitHsPhy ();
  MicroSecondDelay (1000);

  MmioOr32 (GCC_BASE + GCC_USB30_PRIM_MOCK_UTMI_CBCR, BIT0);
  if (!WaitClockOn (GCC_USB30_PRIM_MOCK_UTMI_CBCR)) {
    return EFI_TIMEOUT;
  }

  MmioOr32 (QSCRATCH_BASE + QSCRATCH_GENERAL_CFG, PIPE_UTMI_CLK_DIS);
  MicroSecondDelay (500);
  MmioOr32 (QSCRATCH_BASE + QSCRATCH_GENERAL_CFG, PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW);
  MicroSecondDelay (500);
  MmioAnd32 (QSCRATCH_BASE + QSCRATCH_GENERAL_CFG, ~(UINT32)PIPE_UTMI_CLK_DIS);

  if ((MmioRead32 (USB_BASE + DWC3_DCTL) & DWC3_DCTL_RUN_STOP) != 0) {
    MmioAnd32 (USB_BASE + DWC3_DCTL, ~(UINT32)DWC3_DCTL_RUN_STOP);
    for (Retry = 0; Retry < 1000; Retry++) {
      if ((MmioRead32 (USB_BASE + DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) != 0) {
        break;
      }
      MicroSecondDelay (10);
    }
  }

  Value = MmioRead32 (USB_BASE + DWC3_GCTL);
  Value = (Value & ~DWC3_GCTL_PRTCAPDIR_MASK) | DWC3_GCTL_PRTCAP_HOST;
  MmioWrite32 (USB_BASE + DWC3_GCTL, Value);
  MicroSecondDelay (1000);

  if ((MmioRead32 (USB_BASE + DWC3_GSTS) & 3) != 1) {
    return EFI_DEVICE_ERROR;
  }

  *XhciCaps = MmioRead32 (USB_BASE + 0x00);
  return ((*XhciCaps >> 16) >= 0x0100) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

STATIC
VOID
EFIAPI
ElishUsbReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS Status;
  UINT32     Caps;

  (VOID)Context;
  gBS->CloseEvent (Event);

  Caps   = 0;
  Status = EnableUsbHost (&Caps);
  if (!EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "ElishUsbDxe: host mode enabled (xHCI %x.%02x)\n",
            (Caps >> 24) & 0xFF, (Caps >> 16) & 0xFF));
  } else {
    DEBUG ((DEBUG_ERROR, "ElishUsbDxe: EnableUsbHost failed: %r\n", Status));
  }
}

EFI_STATUS
EFIAPI
ElishUsbDxeEntryPoint (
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
                ElishUsbReadyToBoot,
                NULL,
                &gEfiEventReadyToBootGuid,
                &Event
                );
}
