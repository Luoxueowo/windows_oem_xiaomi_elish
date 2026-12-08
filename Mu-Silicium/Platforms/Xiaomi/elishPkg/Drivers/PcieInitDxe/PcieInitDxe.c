/** @file
  PcieInitDxe - bring up PCIe0 on Xiaomi Pad 5 Pro (elish, SM8250-AC) so Windows' pci.sys can enumerate
  the QCA6390 Wi-Fi (17cb:1101) through the Kona MCFG (ECAM at 0x60000000, segment 0).

  The stock Android UEFI has no PcieDxe. This driver does what Linux does at boot:
    - clocks / GDSC / PHY reset through the Qcom ClockDxe (EFI_CLOCK_PROTOCOL, names as in its strings)
    - QMP gen3x1 PHY init      (drivers/phy/qualcomm/phy-qcom-qmp-pcie.c, sm8250 tables, see PhyTable.h)
    - PARF/controller init     (drivers/pci/controller/dwc/pcie-qcom.c, qcom_pcie_init_2_7_0 / 1_9_0 ops)
    - DesignWare RC setup      (pcie-designware-host.c: bus numbers, class, BAR, iATU outbound)
    - PERST# on gpio79, CLKREQ# gpio80 (pci_e0), WAKE# gpio81
  For ECAM, iATU region 0 maps 0x60100000-0x601FFFFF to config space of bus 1 in CFG shift mode
  (ECAM offset -> BDF), region 1 maps the memory window 0x60200000-0x61FEFFFF 1:1.

  Results are left in hardware (link status, bus-1 vendor ID) and in the variable PipaPcieStatus
  (vendor GUID below) so Windows/KD can read them.
**/

#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/DebugLib.h>
#include <Library/TimerLib.h>
#include <Library/BaseMemoryLib.h>
#include <Protocol/EFIClock.h>
#include <Protocol/AcpiTable.h>
#include <IndustryStandard/Acpi.h>
#include <IndustryStandard/MemoryMappedConfigurationSpaceAccessTable.h>

typedef struct { UINT16 Off; UINT8 Val; } PHY_REG;
#include "PhyTable.h"

#define PARF_BASE      0x01C00000ULL
#define PHY_BASE       0x01C06000ULL
#define DBI_BASE       0x60000000ULL
#define ELBI_BASE      0x60000F20ULL
#define ATU_BASE       0x60001000ULL
#define CFG_BASE       0x60100000ULL
#define MEM_BASE       0x60200000ULL
#define MEM_LIMIT      0x61FEFFFFULL
#define GCC_BASE       0x00100000ULL
#define TLMM_WEST      0x0F100000ULL
#define TLMM_SOUTH     0x0F500000ULL
#define TLMM_NORTH     0x0F900000ULL

/* PARF (pcie-qcom.c) */
#define PARF_SYS_CTRL                  0x00
#define PARF_PM_CTRL                   0x20
#define PARF_PHY_CTRL                  0x40
#define PARF_MHI_CLOCK_RESET_CTRL      0x174
#define PARF_AXI_MSTR_WR_ADDR_HALT_V2  0x1A8
#define PARF_LTSSM                     0x1B0
#define PARF_DBI_BASE_ADDR_V2          0x350
#define PARF_DBI_BASE_ADDR_V2_HI       0x354
#define PARF_SLV_ADDR_SPACE_SIZE_V2    0x358
#define PARF_SLV_ADDR_SPACE_SIZE_V2_HI 0x35C
#define SLV_ADDR_SPACE_SZ              0x80000000ULL
#define PARF_ECAM_BASE                 0x380
#define PARF_ECAM_BASE_HI              0x384
#define PARF_NO_SNOOP_OVERRIDE         0x3D4

/* APPS_SMMU (SM8250) Stage-1-disabled Context Bank identity bypass for QCA6390 SID 0x1C01 */
#define APPS_SMMU_BASE                 0x15000000ULL
#define SMMU_GR0_IDR0                  0x020
#define SMMU_GR0_IDR1                  0x024
#define SMMU_GR0_SMR(n)                (0x800 + ((n) * 4))
#define SMMU_GR0_S2CR(n)               (0xC00 + ((n) * 4))
#define SMMU_GR1_CBAR(n)               (0x000 + ((n) * 4))
#define SMMU_CB_SCTLR                  0x000
#define QCA6390_SID                    0x1C01u
#define PARF_ATU_BASE_ADDR             0x634
#define PARF_ATU_BASE_ADDR_HI          0x638
#define PARF_DEVICE_TYPE               0x1000
#define DEVICE_TYPE_RC                 0x4

/* DWC */
#define DBI_MISC_CONTROL_1             0x8BC
#define DBI_PORT_LINK_CONTROL          0x710
#define DBI_PL_DEBUG0                  0x728
#define ATU_REGION(i)                  (ATU_BASE + (i) * 0x200)
#define ATU_CTRL1  0x00
#define ATU_CTRL2  0x04
#define ATU_LBASE  0x08
#define ATU_UBASE  0x0C
#define ATU_LIMIT  0x10
#define ATU_LTGT   0x14
#define ATU_UTGT   0x18
#define ATU_ULIMIT 0x20
#define ATU_TYPE_MEM  0x0
#define ATU_TYPE_CFG0 0x4
#define ATU_ENABLE    BIT31
#define ATU_CFG_SHIFT BIT28

/* GCC block resets (gcc-sm8250.c) */
#define GCC_PCIE_0_BCR       0x6B000
#define GCC_PCIE_0_PHY_BCR   0x6C01C

#define PIPA_PCIE_VAR_GUID \
  { 0x7a5c3e10, 0x6390, 0x4c1f, { 0x9a, 0x2b, 0x50, 0x69, 0x70, 0x61, 0x00, 0x01 } }
STATIC EFI_GUID mVarGuid = PIPA_PCIE_VAR_GUID;

typedef struct {
  UINT32 Step;          /* last step reached */
  UINT32 PhyStatus;     /* PCS_STATUS1 after start */
  UINT32 LinkStatus;    /* PCIe cap Link Status|Control (dword at cap+0x10) */
  UINT32 Ltssm;         /* PL_DEBUG0 */
  UINT32 Bus1Id;        /* vendor/device read through ECAM bus 1 */
  UINT32 ClockErrors;   /* bitmask of clocks/power domains that failed */
} PIPA_PCIE_STATUS;

STATIC EFI_CLOCK_PROTOCOL *mClock;
STATIC VOID SaveStatus (VOID);
STATIC PIPA_PCIE_STATUS    mSt;

STATIC CONST CHAR8 mTlmmTileMap[] =
  "SSSSNNNNNNNNNNNNNNNNNNNNSSSSNNNNSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSNNNSSSSSSSS"
  "NNNNNNNNSSSSSSSNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNSSSSSSSSWWWWWWWWWWWWWWWWWWWWWWW"
  "WWWWWWWWWWWWWWWWWWWWWWWW";

STATIC VOID Tlmm (UINT32 Pin, UINT32 Ctl, INT32 Out)
{
  UINT64 Base = TLMM_NORTH;
  if (Pin < sizeof (mTlmmTileMap) - 1) {
    if (mTlmmTileMap[Pin] == 'W') Base = TLMM_WEST;
    else if (mTlmmTileMap[Pin] == 'S') Base = TLMM_SOUTH;
  }
  UINTN B = (UINTN)(Base + 0x1000ULL * Pin);
  if (Out >= 0) {
    MmioWrite32 (B + 4, Out ? 2 : 0);
  }
  MmioWrite32 (B, Ctl);
}

STATIC VOID ClkOn (CONST CHAR8 *Name, UINT32 Hz, UINT32 Bit)
{
  UINTN Id; UINT32 R; EFI_STATUS S;
  S = mClock->GetClockID (mClock, Name, &Id);
  if (!EFI_ERROR (S) && Hz) {
    S = mClock->SetClockFreqHz (mClock, Id, Hz, EFI_CLOCK_FREQUENCY_HZ_CLOSEST, &R);
  }
  if (!EFI_ERROR (S)) {
    S = mClock->EnableClock (mClock, Id);
  }
  if (EFI_ERROR (S)) {
    mSt.ClockErrors |= (1u << Bit);
    DEBUG ((EFI_D_ERROR, "PcieInit: clock %a failed %r\n", Name, S));
  }
}

STATIC VOID GccReset (UINT32 Off)
{
  MmioOr32 ((UINTN)(GCC_BASE + Off), 1);
  gBS->Stall (1000);
  MmioAnd32 ((UINTN)(GCC_BASE + Off), ~1u);
  gBS->Stall (1000);
}

STATIC UINT32 FindPcieCap (VOID)
{
  UINT32 P = MmioRead8 ((UINTN)(DBI_BASE + 0x34)), N = 0;
  while (P && N++ < 48) {
    if (MmioRead8 ((UINTN)(DBI_BASE + P)) == 0x10) {
      return P;
    }
    P = MmioRead8 ((UINTN)(DBI_BASE + P + 1));
  }
  return 0;
}

STATIC VOID AtuOutbound (UINT32 Idx, UINT32 Type, UINT32 Ctrl2Extra, UINT64 Base, UINT64 Limit, UINT64 Target)
{
  UINTN R = (UINTN)ATU_REGION (Idx);
  MmioWrite32 (R + ATU_LBASE,  (UINT32)Base);
  MmioWrite32 (R + ATU_UBASE,  (UINT32)(Base >> 32));
  MmioWrite32 (R + ATU_LIMIT,  (UINT32)Limit);
  MmioWrite32 (R + ATU_ULIMIT, (UINT32)(Limit >> 32));
  MmioWrite32 (R + ATU_LTGT,   (UINT32)Target);
  MmioWrite32 (R + ATU_UTGT,   (UINT32)(Target >> 32));
  MmioWrite32 (R + ATU_CTRL1,  Type);
  MmioWrite32 (R + ATU_CTRL2,  ATU_ENABLE | Ctrl2Extra);
  gBS->Stall (10);
}

STATIC VOID SaveStatus (VOID)
{
  gRT->SetVariable (L"ElishPcieStatus", &mVarGuid,
                    EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                    sizeof (mSt), &mSt);
}

#ifndef PCIE_STOP_AFTER
#define PCIE_STOP_AFTER 99
#endif
#define STOP_IF(n) do { DEBUG ((EFI_D_ERROR, "PcieInit: step %d done\n", (n))); if (PCIE_STOP_AFTER <= (n)) return; } while (0)
#define TRACE(x) DEBUG ((EFI_D_ERROR, "PcieInit: %a\n", x))

STATIC VOID HsPhyMask (UINTN Base, UINT32 Off, UINT32 Mask, UINT32 Val)
{
  UINT32 R = MmioRead32 (Base + Off);
  R = (R & ~Mask) | (Val & Mask);
  MmioWrite32 (Base + Off, R);
  (VOID)MmioRead32 (Base + Off);
}

STATIC VOID PcieInit (VOID)
{
  UINTN  Id, i;
  UINT32 Cap, T;

  /* 1. pins: PERST# asserted (low), CLKREQ# = pci_e0, WAKE# input pull-up */
  Tlmm (79, 0x1 | (0 << 2) | (0 << 6) | BIT9, 0);  /* gpio, pull-down, 2 mA, output low */
  Tlmm (80, 0x3 | (1 << 2), -1);                    /* pci_e0, pull-up */
  Tlmm (81, 0x3, -1);                               /* gpio input, pull-up */

  /* Enable Xiaomi magnetic keyboard VDD/RST (gpio127@SOUTH, gpio141/155@WEST). Do NOT touch gpio74. */
  Tlmm (155, 0x3 | (0 << 2) | (3 << 6), -1);        /* xiaomi_keyboard_active: pull-up, 8 mA, input */
  Tlmm (127, 0x3 | (0 << 2) | (0 << 6) | BIT9, 1);  /* xiaomi-keyboard,vdd-gpio: high */
  Tlmm (141, 0x1 | (0 << 2) | (0 << 6) | BIT9, 0);  /* xiaomi-keyboard,rst-gpio: low */
  gBS->Stall (10000);
  Tlmm (141, 0x3 | (0 << 2) | (0 << 6) | BIT9, 1);  /* xiaomi-keyboard,rst-gpio: high */

  /* Enable secondary USB (0x0A800000, URS1) GDSC + AXI/branch clocks in GCC (gcc-sm8250.c) */
  if (!EFI_ERROR (mClock->GetClockPowerDomainID (mClock, "usb30_sec_gdsc", &Id))) {
    mClock->EnableClockPowerDomain (mClock, Id);
  }
  {
    STATIC CONST CHAR8 * CONST Usb2Clks[] = {
      "gcc_aggre_usb3_sec_axi_clk",
      "gcc_cfg_noc_usb3_sec_axi_clk",
      "gcc_usb30_sec_master_clk",
      "gcc_usb30_sec_mock_utmi_clk",
      "gcc_usb30_sec_sleep_clk",
      "gcc_usb3_sec_clkref_en",
      "gcc_usb3_sec_phy_aux_clk",
      "gcc_usb3_sec_phy_com_aux_clk",
      "gcc_usb3_sec_phy_pipe_clk"
    };
    STATIC CONST UINT32 Usb2Cbcr[] = {
      0x10080 /* aggre_usb3_sec_axi */, 0x1007C /* cfg_noc_usb3_sec_axi */,
      0x10010 /* master */, 0x1001C /* mock_utmi */, 0x10018 /* sleep */,
      0x10054 /* phy_aux */, 0x10058 /* phy_com_aux */, 0x1005C /* phy_pipe */,
      0x8C010 /* clkref_en */
    };
    UINTN ug = (UINTN)(GCC_BASE + 0x10004);
    for (i = 0; i < ARRAY_SIZE (Usb2Clks); i++) {
      if (!EFI_ERROR (mClock->GetClockID (mClock, Usb2Clks[i], &Id))) {
        mClock->EnableClock (mClock, Id);
      }
    }
    MmioAnd32 (ug, ~BIT0);
    for (T = 0; T < 1000 && !(MmioRead32 (ug) & BIT31); T++) gBS->Stall (10);
    /* Configure gcc_usb30_sec_master_clk_src (0x10020) to 200MHz (GPLL0_OUT_MAIN=1, div=5) */
    MmioWrite32 ((UINTN)(GCC_BASE + 0x10024), (1u << 8) | 5u);
    MmioOr32 ((UINTN)(GCC_BASE + 0x10020), BIT0);
    for (T = 0; T < 200 && (MmioRead32 ((UINTN)(GCC_BASE + 0x10020)) & BIT0); T++) gBS->Stall (10);
    for (i = 0; i < ARRAY_SIZE (Usb2Cbcr); i++) {
      MmioOr32 ((UINTN)(GCC_BASE + Usb2Cbcr[i]), BIT0);
    }
    for (i = 0; i < 3; i++) {
      for (T = 0; T < 200 && (MmioRead32 ((UINTN)(GCC_BASE + Usb2Cbcr[i])) & BIT31); T++) gBS->Stall (10);
    }
    if ((MmioRead32 (ug) & BIT31) &&
        !(MmioRead32 ((UINTN)(GCC_BASE + 0x10010)) & BIT31) &&
        !(MmioRead32 ((UINTN)(GCC_BASE + 0x10080)) & BIT31) &&
        !(MmioRead32 ((UINTN)(GCC_BASE + 0x1007C)) & BIT31)) {
      /* Init secondary Femto HS PHY (hsphy@88e4000) per phy-qcom-snps-femto-v2.c + elish.dtb */
      UINTN Phy2 = (UINTN)0x088E4000ULL;
      MmioOr32 ((UINTN)(GCC_BASE + 0x12004), BIT0);   /* assert GCC_QUSB2PHY_SEC_BCR */
      gBS->Stall (150);
      MmioAnd32 ((UINTN)(GCC_BASE + 0x12004), ~BIT0); /* deassert GCC_QUSB2PHY_SEC_BCR */
      gBS->Stall (50);
      HsPhyMask (Phy2, 0x94, BIT1, BIT1);             /* CFG0: UTMI_PHY_CMN_CTRL_OVERRIDE_EN */
      HsPhyMask (Phy2, 0x50, BIT1, BIT1);             /* UTMI_CTRL5: POR */
      HsPhyMask (Phy2, 0x54, (7u << 4), 0);           /* HS_PHY_CTRL_COMMON0: FSEL=0 (bits 6:4, keep bit7=0x88) */
      HsPhyMask (Phy2, 0x58, BIT5, BIT5);             /* HS_PHY_CTRL_COMMON1: PLLBTUNE */
      HsPhyMask (Phy2, 0xA0, 3u, 2u);                 /* REFCLK_CTRL: REFCLK_SEL_DEFAULT=2 */
      HsPhyMask (Phy2, 0x58, BIT4, BIT4);             /* HS_PHY_CTRL_COMMON1: VBUSVLDEXTSEL0 */
      HsPhyMask (Phy2, 0x60, BIT0, BIT0);             /* HS_PHY_CTRL1: VBUSVLDEXT0 */
      HsPhyMask (Phy2, 0x5C, BIT0, BIT0);             /* HS_PHY_CTRL_COMMON2: VREGBYPASS */
      HsPhyMask (Phy2, 0x64, BIT3 | BIT2, BIT3 | BIT2); /* HS_PHY_CTRL2: SUSPEND_N_SEL | SUSPEND_N */
      HsPhyMask (Phy2, 0x3C, BIT0, BIT0);             /* UTMI_CTRL0: SLEEPM */
      MmioWrite32 (Phy2 + 0x70, 0x43);                /* elish.dtb qcom,param-override-seq = <0x43 0x70> */
      HsPhyMask (Phy2, 0x50, BIT1, 0);                /* UTMI_CTRL5: POR=0 */
      HsPhyMask (Phy2, 0x64, BIT3, 0);                /* HS_PHY_CTRL2: SUSPEND_N_SEL=0 */
      HsPhyMask (Phy2, 0x94, BIT1, 0);                /* CFG0: UTMI_PHY_CMN_CTRL_OVERRIDE_EN=0 */

      /* Switch USB30_SEC QSCRATCH (0x0A8F8800) to UTMI-as-PIPE clock (no SSPHY) matching Linux */
      UINTN Qs2 = (UINTN)0x0A8F8800ULL;
      MmioOr32  (Qs2 + 0x08, BIT8);                  /* PIPE_UTMI_CLK_DIS */
      gBS->Stall (200);
      MmioOr32  (Qs2 + 0x08, BIT0 | BIT2 | BIT3);    /* PIPE_UTMI_CLK_SEL | alt_sel | PIPE3_PHYSTATUS_SW (0x0D) */
      gBS->Stall (200);
      MmioAnd32 (Qs2 + 0x08, ~BIT8);                 /* clear PIPE_UTMI_CLK_DIS */
      MmioAnd32 (Qs2 + 0x30, ~BIT24);                /* clear LANE0_PWR_PRESENT */
      MmioWrite32 (Qs2 + 0x10, BIT28);               /* HS_PHY_CTRL: SW_SESSVLD_SEL=1, UTMI_OTG_VBUS_VALID=0 (0x10000000) */

      /* Match Linux DWC3 global/SOF/19.2MHz refclk registers for USB30_SEC (0x0A800000) */
      MmioWrite32 ((UINTN)0x0A80C200ULL, 0x00102400u); /* GUSB2PHYCFG(0): active UTMI 8-bit, no SUSPENDUSB20/ENBLSLPM */
      MmioWrite32 ((UINTN)0x0A80C110ULL, 0x00101000u); /* GCTL: PRTCAPDIR=Host | SOFITPSYNC */
      MmioWrite32 ((UINTN)0x0A80C11CULL, 0x81001808u); /* GUCTL1: match Linux sm8250 */
      MmioWrite32 ((UINTN)0x0A80C12CULL, 0x0D014802u); /* GUCTL: REFCLKPER=52ns (19.2MHz) + USBHSTINAUTORETRYEN */
      MmioWrite32 ((UINTN)0x0A80C630ULL, 0x8C80C8A0u); /* GFLADJ: 19.2MHz SOF/ITP frame length calibration */
      DEBUG ((EFI_D_ERROR, "PcieInit: USB30_SEC + hsphy2 powered on, GSNPSID=0x%08x\n", MmioRead32 ((UINTN)0x0A80C120)));
    }
  }

  /* Power up QCA6390 PMU and radio: BT_EN (gpio21) and WLAN_EN (gpio20) */
  Tlmm (21, 0x3 | (0 << 2) | (7 << 6) | BIT9, 1);  /* BT_EN: gpio, pull-up, 16 mA, output high */
  gBS->Stall (20000);                               /* 20 ms */
  Tlmm (20, 0x3 | (0 << 2) | (7 << 6) | BIT9, 1);  /* WLAN_EN: gpio, pull-up, 16 mA, output high */
  gBS->Stall (20000);                               /* 20 ms */
  DEBUG ((EFI_D_ERROR, "PcieInit: QCA6390 power-on (gpio20/21 high)\n"));
  mSt.Step = 1;
  STOP_IF (1);

  /* 2. power domain + clocks */
  if (EFI_ERROR (mClock->GetClockPowerDomainID (mClock, "pcie_0_gdsc", &Id)) ||
      EFI_ERROR (mClock->EnableClockPowerDomain (mClock, Id))) {
    mSt.ClockErrors |= BIT31;
    DEBUG ((EFI_D_ERROR, "PcieInit: pcie_0_gdsc failed\n"));
    return;
  }
  ClkOn ("gcc_pcie_0_aux_clk",          19200000, 0);
  ClkOn ("gcc_pcie_0_cfg_ahb_clk",      0,        1);
  ClkOn ("gcc_pcie_0_mstr_axi_clk",     0,        2);
  ClkOn ("gcc_pcie_0_slv_axi_clk",      0,        3);
  ClkOn ("gcc_pcie_0_slv_q2a_axi_clk",  0,        4);
  ClkOn ("gcc_aggre_noc_pcie_tbu_clk",  0,        5);
  ClkOn ("gcc_ddrss_pcie_sf_tbu_clk",   0,        6);
  ClkOn ("gcc_pcie_phy_aux_clk",        0,        7);
  ClkOn ("gcc_pcie_wifi_clkref_en",     0,        8);
  ClkOn ("gcc_pcie0_phy_refgen_clk",    100000000, 9);
  /* belt and braces: make sure the GDSC and the branches the controller/PHY registers need are really on,
     straight in GCC (gcc-sm8250.c), and wait for each branch to report running (CBCR bit31 CLK_OFF = 0) */
  {
    STATIC CONST UINT32 Cbcr[] = { 0x6b024 /* cfg_ahb */, 0x6b01c /* mstr_axi */, 0x6b014 /* slv_axi */,
                                   0x6b010 /* slv_q2a */, 0x6b028 /* aux */, 0x6f004 /* phy_aux */,
                                   0x6f02c /* refgen */, 0x9000c /* aggre tbu */, 0x8d058 /* ddrss sf tbu */,
                                   0x8c004 /* wifi clkref */ };
    UINTN g = (UINTN)(GCC_BASE + 0x6b004);
    MmioAnd32 (g, ~BIT0);                                                /* GDSCR SW_COLLAPSE off */
    for (T = 0; T < 1000 && !(MmioRead32 (g) & BIT31); T++) gBS->Stall (10);
    if (!(MmioRead32 (g) & BIT31)) mSt.ClockErrors |= BIT30;
    MmioOr32 ((UINTN)(GCC_BASE + 0x52008), BIT0 | BIT1 | BIT2 | BIT3 | BIT5); /* slv, mstr, cfg, aux, q2a votes */
    MmioOr32 ((UINTN)(GCC_BASE + 0x6f004), BIT0);
    MmioOr32 ((UINTN)(GCC_BASE + 0x6f02c), BIT0);
    MmioOr32 ((UINTN)(GCC_BASE + 0x9000c), BIT0);
    MmioOr32 ((UINTN)(GCC_BASE + 0x8d058), BIT0);
    MmioOr32 ((UINTN)(GCC_BASE + 0x8c004), BIT0);
    for (i = 0; i < ARRAY_SIZE (Cbcr); i++) {
      for (T = 0; T < 200 && (MmioRead32 ((UINTN)(GCC_BASE + Cbcr[i])) & BIT31); T++) gBS->Stall (10);
      if (MmioRead32 ((UINTN)(GCC_BASE + Cbcr[i])) & BIT31) mSt.ClockErrors |= (1u << (16 + i));
    }
    SaveStatus ();
    DEBUG ((EFI_D_ERROR, "PcieInit: gdscr %08x vote %08x cfg_ahb %08x mstr %08x slv %08x errs %08x\n",
            MmioRead32 (g), MmioRead32 ((UINTN)(GCC_BASE + 0x52008)), MmioRead32 ((UINTN)(GCC_BASE + 0x6b024)),
            MmioRead32 ((UINTN)(GCC_BASE + 0x6b01c)), MmioRead32 ((UINTN)(GCC_BASE + 0x6b014)), mSt.ClockErrors));
    if (mSt.ClockErrors & (BIT30 | BIT16)) {   /* GDSC or cfg_ahb not running: touching PARF would hang */
      DEBUG ((EFI_D_ERROR, "PcieInit: clocks not running (%x), giving up\n", mSt.ClockErrors));
      return;
    }
  }
  mSt.Step = 2;
  STOP_IF (2);

  /* 3. controller reset + PARF init (qcom_pcie_init_2_7_0) */
#ifndef PCIE_SKIP_BCR
  GccReset (GCC_PCIE_0_BCR);
#endif
  mSt.Step = 21;
  if (PCIE_STOP_AFTER == 21) return;
  TRACE ("read PARF_SYS_CTRL");
  DEBUG ((EFI_D_ERROR, "PcieInit: PARF_SYS_CTRL %08x\n", MmioRead32 ((UINTN)(PARF_BASE + PARF_SYS_CTRL))));
  TRACE ("write PARF_DEVICE_TYPE");
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_DEVICE_TYPE), DEVICE_TYPE_RC);
  TRACE ("PARF ok");
  MmioAnd32 ((UINTN)(PARF_BASE + PARF_PHY_CTRL), ~BIT0);                 /* PHY_TEST_PWR_DOWN off */
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_DBI_BASE_ADDR_V2),    (UINT32)DBI_BASE);
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_DBI_BASE_ADDR_V2_HI), 0);
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_ATU_BASE_ADDR),       (UINT32)ATU_BASE);
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_ATU_BASE_ADDR_HI),    0);
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_SLV_ADDR_SPACE_SIZE_V2), 0);
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_SLV_ADDR_SPACE_SIZE_V2_HI), (UINT32)SLV_ADDR_SPACE_SZ);
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_ECAM_BASE),           (UINT32)DBI_BASE);
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_ECAM_BASE_HI),        0);
  MmioAnd32 ((UINTN)(PARF_BASE + PARF_SYS_CTRL), ~BIT29);                /* MAC_PHY_POWERDOWN_IN_P2_D_MUX_EN */
  MmioOr32 ((UINTN)(PARF_BASE + PARF_MHI_CLOCK_RESET_CTRL), BIT4);       /* BYPASS */
  MmioAnd32 ((UINTN)(PARF_BASE + PARF_PM_CTRL), ~BIT5);                  /* allow L1 */
  MmioOr32 ((UINTN)(PARF_BASE + PARF_AXI_MSTR_WR_ADDR_HALT_V2), BIT31);
  MmioWrite32 ((UINTN)(PARF_BASE + PARF_NO_SNOOP_OVERRIDE), 0x0A);
  mSt.Step = 3;
  STOP_IF (3);

  /* 4. PHY: reset, tables, pipe clock, start (qmp_pcie_init + qmp_pcie_power_on) */
  GccReset (GCC_PCIE_0_PHY_BCR);
  MmioOr32 ((UINTN)(PHY_BASE + PHY_PCS_POWER_DOWN_CONTROL), BIT0 | BIT1); /* SW_PWRDN | REFCLK_DRV_DSBL */
  for (i = 0; i < ARRAY_SIZE (mPhyInit); i++) {
    MmioWrite32 ((UINTN)(PHY_BASE + mPhyInit[i].Off), mPhyInit[i].Val);
  }
  MmioAnd32 ((UINTN)(PHY_BASE + PHY_PCS_SW_RESET), ~BIT0);
  MmioOr32 ((UINTN)(PHY_BASE + PHY_PCS_START_CONTROL), BIT0 | BIT1);     /* SERDES_START | PCS_START */
  /* pipe clock comes from the PHY once it runs: vote the branch directly (Linux uses BRANCH_HALT_SKIP;
     ClockDxe's EnableClock would wait for a clock that only exists after PHY start) */
  MmioOr32 ((UINTN)(GCC_BASE + 0x52008), BIT4);
  gBS->Stall (1000);
  for (T = 0; T < 100 && (MmioRead32 ((UINTN)(PHY_BASE + PHY_PCS_PCS_STATUS1)) & BIT6); T++) {
    gBS->Stall (200);
  }
  mSt.PhyStatus = MmioRead32 ((UINTN)(PHY_BASE + PHY_PCS_PCS_STATUS1));
  if (mSt.PhyStatus & BIT6) {
    DEBUG ((EFI_D_ERROR, "PcieInit: PHY did not come up (status %x)\n", mSt.PhyStatus));
    return;
  }
  mSt.Step = 4;
  STOP_IF (4);

  /* 5. DWC root complex setup (dw_pcie_setup_rc subset) */
  DEBUG ((EFI_D_ERROR, "PcieInit: DBI_BASE read pre: %08x\n", MmioRead32 ((UINTN)DBI_BASE)));
  MmioOr32 ((UINTN)(DBI_BASE + DBI_MISC_CONTROL_1), BIT0);               /* DBI RO write enable */
  MmioWrite32 ((UINTN)(DBI_BASE + 0x10), 0x00000004);                    /* BAR0: 64-bit mem, unused */
  MmioWrite32 ((UINTN)(DBI_BASE + 0x14), 0);
  MmioWrite32 ((UINTN)(DBI_BASE + 0x18), 0x00FF0100);                    /* primary 0, secondary 1, subordinate ff */
  MmioWrite16 ((UINTN)(DBI_BASE + 0x0A), 0x0604);                        /* class: PCI-PCI bridge */
  MmioOr32 ((UINTN)(DBI_BASE + 0x04), BIT0 | BIT1 | BIT2 | BIT8);        /* IO, MEM, bus master, SERR */
  Cap = FindPcieCap ();
  DEBUG ((EFI_D_ERROR, "PcieInit: Cap %x DBI 0: %08x\n", Cap, MmioRead32 ((UINTN)DBI_BASE)));
  if (Cap) {                                                             /* qcom_pcie_clear_hpc / aspm L0s */
    MmioAnd32 ((UINTN)(DBI_BASE + Cap + 0x14), ~BIT6);                   /* SLTCAP.HPC */
    MmioAnd32 ((UINTN)(DBI_BASE + Cap + 0x0C), ~BIT10);                  /* LNKCAP ASPM L0s */
  }
  MmioAnd32 ((UINTN)(DBI_BASE + DBI_MISC_CONTROL_1), ~BIT0);
  /* shift mode forms BDF from address bits [27:12]; target 0x00100000 gives bus 1 whether the core
   uses the translated or untranslated address */
  AtuOutbound (0, ATU_TYPE_CFG0, ATU_CFG_SHIFT, CFG_BASE, CFG_BASE + 0xFFFFF, 0x00100000);
  AtuOutbound (1, ATU_TYPE_MEM, 0, MEM_BASE, MEM_LIMIT, MEM_BASE);
  mSt.Step = 5;
  STOP_IF (5);

  /* 6. release PERST# (>=100 ms after power), start link training, wait for DL_Active */
  gBS->Stall (100000);                                                    /* 100 ms T_PVPERL */
  Tlmm (79, 0x3 | (0 << 2) | (0 << 6) | BIT9, 1);                        /* PERST# high (pull-up, 2 mA) */
  gBS->Stall (50000);                                                     /* 50 ms endpoint boot delay */
  MmioOr32 ((UINTN)(PARF_BASE + PARF_LTSSM), BIT8);
  for (T = 0; T < 200; T++) {                                             /* up to ~2 s */
    if (Cap && (MmioRead16 ((UINTN)(DBI_BASE + Cap + 0x12)) & BIT13)) {
      break;
    }
    gBS->Stall (10000);
  }
  mSt.Ltssm = MmioRead32 ((UINTN)(DBI_BASE + DBI_PL_DEBUG0));
  mSt.LinkStatus = Cap ? MmioRead32 ((UINTN)(DBI_BASE + Cap + 0x10)) : 0;
  {
    UINT32 ParfLt = MmioRead32 ((UINTN)(PARF_BASE + PARF_LTSSM));
    DEBUG ((EFI_D_ERROR, "PcieInit: PARF_LTSSM %08x (state %02x)\n", ParfLt, ParfLt & 0x3F));
  }
  if (!(mSt.LinkStatus & (BIT13 << 16))) {
    DEBUG ((EFI_D_ERROR, "PcieInit: link down (ltssm %x lnk %x)\n", mSt.Ltssm, mSt.LinkStatus));
    return;
  }
  mSt.Step = 6;
  STOP_IF (6);

  /* 7. who is on bus 1? (expect 0x110117CB) */
  gBS->Stall (100000);
  mSt.Bus1Id = MmioRead32 ((UINTN)CFG_BASE);
  mSt.Step = 7;
  DEBUG ((EFI_D_ERROR, "PcieInit: link UP! bus1 id %08x\n", mSt.Bus1Id));
}


/* MCFG is installed only when the link came up: with a dead controller, pci.sys probing the ECAM window
   would stall the bus. Segment 0, buses 0-1 at 0x60000000 (bus 0 = DWC DBI, bus 1 = iATU CFG window). */
#pragma pack(1)
typedef struct {
  EFI_ACPI_MEMORY_MAPPED_CONFIGURATION_BASE_ADDRESS_TABLE_HEADER                    Header;
  EFI_ACPI_MEMORY_MAPPED_ENHANCED_CONFIGURATION_SPACE_BASE_ADDRESS_ALLOCATION_STRUCTURE Seg0;
} PIPA_MCFG;
#pragma pack()

STATIC VOID InstallMcfg (VOID)
{
  EFI_ACPI_TABLE_PROTOCOL *Acpi; UINTN Key; EFI_STATUS S;
  PIPA_MCFG M;
  ZeroMem (&M, sizeof (M));
  M.Header.Header.Signature = EFI_ACPI_6_3_PCI_EXPRESS_MEMORY_MAPPED_CONFIGURATION_SPACE_BASE_ADDRESS_DESCRIPTION_TABLE_SIGNATURE;
  M.Header.Header.Length = sizeof (M);
  M.Header.Header.Revision = 1;
  CopyMem (M.Header.Header.OemId, "QCOM  ", 6);
  M.Header.Header.OemTableId = SIGNATURE_64 ('Q', 'C', 'O', 'M', 'E', 'D', 'K', '2');
  M.Header.Header.OemRevision = 0x8250;
  M.Header.Header.CreatorId = SIGNATURE_32 ('E', 'L', 'I', 'S');
  M.Header.Header.CreatorRevision = 1;
  M.Seg0.BaseAddress = DBI_BASE;
  M.Seg0.PciSegmentGroupNumber = 0;
  M.Seg0.StartBusNumber = 0;
  M.Seg0.EndBusNumber = 1;
  S = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&Acpi);
  if (!EFI_ERROR (S)) S = Acpi->InstallAcpiTable (Acpi, &M, sizeof (M), &Key);
  DEBUG ((EFI_D_WARN, "PcieInit: MCFG %r\n", S));
}


STATIC VOID SetupPcieSmmuBypass (VOID)
{
  UINT32 Idr0, Idr1, NumSmrg, NumCb, PageSz, NumPages;
  UINTN  Gr1Base;
  UINT32 i, Hash = 0, Route;
  INT32  SmrIdx = -1;
  INT32  CbIdx  = -1;
  BOOLEAN Covered = FALSE;
  BOOLEAN CbUsed[128];
  const UINT8 Req[2] = { 1, 0 };

  /* 1. Clear BDF-to-SID table and program BDF 01:00.0 -> SID 0x1C01 (matches umi_pcie.c) */
  for (i = 0; i < 256; i++) {
    MmioWrite32 ((UINTN)(PARF_BASE + 0x2000u + 4u * i), 0u);
  }
  for (i = 0; i < 2; i++) {
    UINT32 bit;
    Hash ^= Req[i];
    for (bit = 0; bit < 8; bit++) {
      Hash = (Hash << 1) ^ ((Hash & 0x80u) ? 7u : 0u);
      Hash &= 0xFFu;
    }
  }
  Route = (UINT32)(PARF_BASE + 0x2000u + 4u * Hash);
  MmioWrite32 ((UINTN)Route, 0x01000100u);
  MmioAnd32 ((UINTN)(PARF_BASE + 0x2C00u), ~1u);
  MmioOr32 ((UINTN)(DBI_BASE + 0x04u), BIT1 | BIT2);

  /* 2. Inspect APPS_SMMU and install Stage-1-disabled identity bypass for SID 0x1C01 */
  Idr0 = MmioRead32 ((UINTN)(APPS_SMMU_BASE + SMMU_GR0_IDR0));
  Idr1 = MmioRead32 ((UINTN)(APPS_SMMU_BASE + SMMU_GR0_IDR1));
  NumSmrg  = Idr0 & 0xFFu;
  NumCb    = Idr1 & 0xFFu;
  PageSz   = (Idr1 & BIT31) ? 0x10000u : 0x1000u;
  NumPages = 2u << ((Idr1 >> 28) & 0x7u);
  Gr1Base  = (UINTN)(APPS_SMMU_BASE + PageSz);

  if (NumSmrg == 0 || NumCb == 0 || NumCb > 128) {
    DEBUG ((EFI_D_ERROR, "PcieInit: invalid SMMU IDR0=%08x IDR1=%08x\n", Idr0, Idr1));
    return;
  }

  ZeroMem (CbUsed, sizeof (CbUsed));
  for (i = 0; i < NumSmrg && i < 128u; i++) {
    UINT32 Smr  = MmioRead32 ((UINTN)(APPS_SMMU_BASE + SMMU_GR0_SMR (i)));
    UINT32 S2cr = MmioRead32 ((UINTN)(APPS_SMMU_BASE + SMMU_GR0_S2CR (i)));
    if (Smr & BIT31) {
      UINT32 Id   = Smr & 0x7FFFu;
      UINT32 Mask = (Smr >> 16) & 0x7FFFu;
      if ((S2cr & 0xFFu) < 128u) CbUsed[S2cr & 0xFFu] = TRUE;
      if (((Id ^ QCA6390_SID) & ~Mask) == 0) {
        Covered = TRUE;
      }
    } else if (SmrIdx < 0) {
      SmrIdx = (INT32)i;
    }
  }

  for (i = 0; i < NumCb && i < 128u; i++) {
    UINT32 CbOff = (NumPages + i) * PageSz;
    if (CbOff + 0x1000u > 0x000D0000u) break;
    if (!CbUsed[i] && (MmioRead32 ((UINTN)(APPS_SMMU_BASE + CbOff)) & 1u) == 0u) {
      CbIdx = (INT32)i;
      break;
    }
  }

  if (!Covered && SmrIdx >= 0 && CbIdx >= 0) {
    UINT32 CbOff = (NumPages + (UINT32)CbIdx) * PageSz;
    MmioWrite32 ((UINTN)(APPS_SMMU_BASE + CbOff + SMMU_CB_SCTLR), 0u);
    MmioWrite32 (Gr1Base + 0x800u + 4u * (UINT32)CbIdx, 1u);               /* CBA2R: VA64 */
    MmioWrite32 (Gr1Base + SMMU_GR1_CBAR ((UINT32)CbIdx), 0x0F210000u);     /* CBAR: S1+S2 bypass, ISH, WB-WB */
    MmioWrite32 ((UINTN)(APPS_SMMU_BASE + SMMU_GR0_S2CR ((UINT32)SmrIdx)), (UINT32)CbIdx);
    MmioWrite32 ((UINTN)(APPS_SMMU_BASE + SMMU_GR0_SMR ((UINT32)SmrIdx)), BIT31 | QCA6390_SID);
    DEBUG ((EFI_D_WARN, "PcieInit: SMMU bypass SID 0x%x -> SMR[%d] -> CB[%d]\n", QCA6390_SID, SmrIdx, CbIdx));
  }
}

STATIC VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  /* Switch USB30_PRIM (0x0A600000, Type-C) from UEFI device mode to Host UTMI mode at OS handoff
     so UEFI Mass Storage / Fastboot remain unaffected, and Type-C USB2 Hub/Mouse work without QCOM257D. */
  UINTN Qs0 = (UINTN)0x0A6F8800ULL;
  MmioAnd32 (Qs0 + 0x30, ~BIT24);                /* clear LANE0_PWR_PRESENT */
  MmioAnd32 (Qs0 + 0x10, ~(BIT20 | BIT28));      /* clear UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL */
  MmioOr32  (Qs0 + 0x08, BIT8);                  /* PIPE_UTMI_CLK_DIS */
  MicroSecondDelay (200);
  MmioOr32  (Qs0 + 0x08, BIT0 | BIT3);           /* PIPE_UTMI_CLK_SEL | PIPE3_PHYSTATUS_SW */
  MicroSecondDelay (200);
  MmioAnd32 (Qs0 + 0x08, ~BIT8);                 /* clear PIPE_UTMI_CLK_DIS */
  MmioAnd32 ((UINTN)0x0A60C200ULL, ~(BIT6 | BIT8));
  UINT32 Gctl = MmioRead32 ((UINTN)0x0A60C110ULL);
  MmioWrite32 ((UINTN)0x0A60C110ULL, (Gctl & ~(3u << 12)) | (1u << 12));
}

EFI_STATUS
EFIAPI
PcieInitDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS S = gBS->LocateProtocol (&gEfiClockProtocolGuid, NULL, (VOID **)&mClock);
  if (EFI_ERROR (S)) {
    DEBUG ((EFI_D_ERROR, "PcieInit: no clock protocol %r\n", S));
    return EFI_SUCCESS;
  }
  PcieInit ();
  if (mSt.Step >= 6) {
    SetupPcieSmmuBypass ();
    InstallMcfg ();
  }
  SaveStatus ();
  {
    EFI_EVENT ExitEvt;
    gBS->CreateEvent (EVT_SIGNAL_EXIT_BOOT_SERVICES, TPL_CALLBACK, OnExitBootServices, NULL, &ExitEvt);
  }
  return EFI_SUCCESS;
}
