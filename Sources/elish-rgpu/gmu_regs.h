// elish: Adreno 650 GMU register offsets, from Linux v6.6 a6xx_gmu.xml.h and a6xx.xml.h
// (work/reference/linux-adreno-v6.6).  Linux counts in dwords; these are byte offsets,
// so every value is the Linux number shifted left by 2.
#pragma once

// Blocks, from the SM8250 device tree gmu node.
#define GMU_BASE            0x03D6A000ull
#define GMU_SIZE            0x30000u
#define GMU_RSCC_BASE       0x03DE0000ull
#define GMU_RSCC_SIZE       0x10000u
#define GMU_PDC_BASE        0x0B290000ull
#define GMU_PDC_SIZE        0x10000u

#define R(dword)            ((dword) << 2)

// GMU block.
#define GMU_CM3_ITCM_START          R(0x0C00u)
#define GMU_CM3_DTCM_START          R(0x1C00u)
#define GMU_ICACHE_CONFIG           R(0x4C00u)
#define GMU_DCACHE_CONFIG           R(0x4C01u)
#define GMU_SYS_BUS_CONFIG          R(0x4C0Fu)
#define GMU_CM3_SYSRESET            R(0x5000u)
#define GMU_CM3_BOOT_CONFIG         R(0x5001u)
#define GMU_CM3_FW_INIT_RESULT      R(0x501Cu)
#define GMU_CM3_CFG                 R(0x502Du)
#define GMU_PWR_COL_INTER_FRAME_CTRL R(0x50C0u)
#define GMU_SPTPRAC_PWR_CLK_STATUS  R(0x50D0u)
#define GMU_RPMH_CTRL               R(0x50E8u)
#define GMU_CX_FAL_INTF             R(0x50F0u)
#define GMU_CX_FALNEXT_INTF         R(0x50F1u)
#define GMU_PWR_COL_CP_MSG          R(0x5100u)
#define GMU_PWR_COL_CP_RESP         R(0x5101u)
#define GMU_ALWAYS_ON_COUNTER_L     R(0x5088u)
#define GMU_HFI_CTRL_STATUS         R(0x5180u)
#define GMU_HFI_VERSION_INFO        R(0x5181u)
#define GMU_HFI_SFR_ADDR            R(0x5182u)
#define GMU_HFI_QTBL_INFO           R(0x5184u)
#define GMU_HFI_QTBL_ADDR           R(0x5185u)
#define GMU_HFI_CTRL_INIT           R(0x5186u)
#define GMU_GENERAL_7               R(0x51CCu)
#define GMU_AO_HOST_INTERRUPT_CLR   R(0x9304u)
#define GMU_AO_HOST_INTERRUPT_MASK  R(0x9306u)
#define GMU_RSCC_CONTROL_REQ        R(0x9307u)
#define GMU_RSCC_CONTROL_ACK        R(0x9308u)
#define GMU_AHB_FENCE_RANGE_0       R(0x9311u)

// RPMH_CTRL bits.
#define GMU_RPMH_INTERFACE_ENABLE   0x00000001u
#define GMU_RPMH_LLC_VOTE_ENABLE    0x00000010u
#define GMU_RPMH_DDR_VOTE_ENABLE    0x00000100u
#define GMU_RPMH_MX_VOTE_ENABLE     0x00000200u
#define GMU_RPMH_CX_VOTE_ENABLE     0x00000400u
#define GMU_RPMH_GFX_VOTE_ENABLE    0x00000800u

// RSCC block.
#define RSCC_RSC_STATUS0_DRV0       R(0x0004u)
#define RSCC_PDC_SEQ_START_ADDR     R(0x0008u)
#define RSCC_PDC_MATCH_VALUE_LO     R(0x0009u)
#define RSCC_PDC_MATCH_VALUE_HI     R(0x000Au)
#define RSCC_PDC_SLAVE_ID_DRV0      R(0x000Bu)
#define RSCC_HIDDEN_TCS_CMD0_ADDR   R(0x000Du)
#define RSCC_HIDDEN_TCS_CMD0_DATA   R(0x000Eu)
#define RSCC_OVERRIDE_START_ADDR    R(0x0100u)
#define RSCC_SEQ_BUSY_DRV0          R(0x0101u)
#define RSCC_SEQ_MEM_0_DRV0         R(0x0180u)

// PDC block (a650: the sequence itself lives in the AOP, only these two are written).
#define PDC_GPU_ENABLE_PDC          R(0x1140u)
#define PDC_GPU_SEQ_START_ADDR      R(0x1148u)

// Values the boot sequence writes, named where Linux names them.
#define GMU_BOOT_CONFIG_VALUE       0x02u
#define GMU_CM3_CFG_VALUE           0x4052u     // keep the NMI bit clear
#define GMU_AHB_FENCE_RANGE_VALUE   ((1u << 31) | (0xAu << 18) | 0xA0u)
#define GMU_PWR_COL_IFC_ACTIVE      0x09C40400u // idle level ACTIVE: no IFPC, no SPTP
#define GMU_PDC_ENABLE_VALUE        0x80000001u
#define RSCC_PDC_SEQ_START_VALUE    0x4520u
#define RSCC_PDC_MATCH_LO_VALUE     0x4510u
#define RSCC_PDC_MATCH_HI_VALUE     0x4514u
#define RSCC_STATUS_SDE_CG_OFF      (1u << 24)
#define RSCC_STATUS_RSC_OFF         (1u << 16)
#define GMU_RSCC_REQ_WAKE           (1u << 1)
#define GMU_RSCC_REQ_SLEEP          (1u << 0)

// RSC sequencer microcode for the a650 family (five dwords at SEQ_MEM_0_DRV0).
#define RSCC_SEQ_MEM_A650_0         0xEAAAE5A0u
#define RSCC_SEQ_MEM_A650_1         0xE1A1EBABu
#define RSCC_SEQ_MEM_A650_2         0xA2E0A581u
#define RSCC_SEQ_MEM_A650_3         0xECAC82E2u
#define RSCC_SEQ_MEM_A650_4         0x0020EDADu

// FW_INIT_RESULT: which value means ready depends on the firmware version, read at
// DTCM + 0xFF8 (Linux a6xx_gmu_start).  Linux counts in dwords there too, so this is
// R(0xFF8); v0.13/v0.14 added it unshifted and read the wrong word.
#define GMU_FW_VERSION_AT_DTCM      R(0xFF8u)
#define GMU_FW_VERSION_OLD_MAX      0x20010004u
#define GMU_FW_READY_OLD            0xBABEFACEu
#define GMU_FW_READY_NEW            0x100u
#define GMU_FW_READY_NEW_MASK       0x1FFu
