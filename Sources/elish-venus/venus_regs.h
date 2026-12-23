/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
/*
 * venus_regs.h - SM8250 (Kona) Venus IRIS2 / HFI v6xx hardware registers
 */

/* Physical base addresses (SM8250) */
#define GCC_BASE_PA                     0x00100000ull
#define GCC_SIZE                        0x00090000u

#define VENUS_BASE_PA                   0x0AA00000ull
#define VENUS_SIZE                      0x00100000u

#define VIDEOCC_BASE_PA                 0x0AAF0000ull
#define VIDEOCC_SIZE                    0x00010000u

#define APPS_SMMU_BASE_PA               0x15000000ull
#define APPS_SMMU_SIZE                  0x00100000u

/* GCC video clocks (gcc-sm8250.c) */
#define GCC_VIDEO_AXI0_CBCR             0x0B024u
#define GCC_VIDEO_AXI0_VOTE             0x52018u    /* BIT(0) */
#define GCC_VIDEO_AHB_CBCR              0x0B004u    /* critical/always-on */
#define GCC_VIDEO_XO_CBCR               0x0B02Cu    /* critical/always-on */

/* VIDEO_CC registers (videocc-sm8250.c, base 0x0AAF0000) */
#define VIDEO_CC_PLL0                   0x0042Cu
#define VIDEO_CC_MVS0_CLK_SRC           0x00B94u
#define VIDEO_CC_MVS0_CFG_RCGR          0x00B98u
#define VIDEO_CC_CVP_MVS0C_BCR          0x00BF4u
#define VIDEO_CC_MVS0C_GDSCR            0x00BF8u
#define VIDEO_CC_MVS0C_CBCR             0x00C34u
#define VIDEO_CC_CVP_MVS0_BCR           0x00D14u
#define VIDEO_CC_MVS0_GDSCR             0x00D18u
#define VIDEO_CC_MVS0_CBCR              0x00D34u
#define VIDEO_CC_CVP_MVS1_BCR           0x00D94u
#define VIDEO_CC_MVS1_GDSCR             0x00D98u
#define VIDEO_CC_CVP_INTERFACE_BCR      0x00E54u
#define VIDEO_CC_AHB_CBCR               0x00E58u
#define VIDEO_CC_XO_CBCR                0x00EECu

#define CBCR_ENABLE                     (1u << 0)
#define CBCR_HW_CTL                     (1u << 1)
#define CBCR_CLK_OFF                    (1u << 31)
#define GDSC_SW_COLLAPSE                (1u << 0)
#define GDSC_HW_CTRL                    (1u << 1)
#define GDSC_PWR_ON                     (1u << 31)
#define BCR_BLK_ARES                    (1u << 0)

/* Venus V6 / IRIS2 MMIO offsets (hfi_venus_io.h, base 0x0AA00000) */
#define VENUS_CPU_CS_BASE               0x000A0000u
#define VENUS_CPU_IC_BASE               0x000A0138u
#define VENUS_WRAPPER_BASE              0x000B0000u
#define VENUS_WRAPPER_TZ_BASE           0x000C0000u
#define VENUS_AON_BASE                  0x000E0000u

/* CPU_CS (0xA0000 + offset) */
#define CPU_CS_A2HSOFTINTCLR            (VENUS_CPU_CS_BASE + 0x01Cu)
#define CPU_CS_VIDC_CTRL_INIT           (VENUS_CPU_CS_BASE + 0x048u)
#define CPU_CS_SCIACMDARG0              (VENUS_CPU_CS_BASE + 0x04Cu)
#define CPU_CS_SCIACMDARG1              (VENUS_CPU_CS_BASE + 0x050u)
#define CPU_CS_SCIACMDARG2              (VENUS_CPU_CS_BASE + 0x054u)
#define CPU_CS_SCIACMDARG3              (VENUS_CPU_CS_BASE + 0x058u)
#define CPU_CS_SFR_ADDR                 (VENUS_CPU_CS_BASE + 0x05Cu)
#define CPU_CS_UC_REGION_ADDR           (VENUS_CPU_CS_BASE + 0x064u)
#define CPU_CS_UC_REGION_SIZE           (VENUS_CPU_CS_BASE + 0x068u)
#define CPU_CS_MMAP_ADDR                (VENUS_CPU_CS_BASE + 0x06Cu)
#define CPU_CS_H2XSOFTINTEN_V6          (VENUS_CPU_CS_BASE + 0x148u)
#define CPU_IC_SOFTINT_V6               (VENUS_CPU_CS_BASE + 0x150u)
#define CPU_CS_X2RPMH_V6                (VENUS_CPU_CS_BASE + 0x168u)

#define VIDC_CTRL_INIT_CTRL_SHIFT       0u
#define CPU_CS_SCIACMDARG0_PC_READY     (1u << 8)
#define CPU_CS_SCIACMDARG0_INIT_IDLE    (1u << 30)
#define CPU_CS_SCIACMDARG0_ERROR_MASK   (0xFu)

/* WRAPPER (0xB0000 + offset) */
#define WRAPPER_HW_VERSION              (VENUS_WRAPPER_BASE + 0x000u)
#define WRAPPER_INTR_STATUS             (VENUS_WRAPPER_BASE + 0x00Cu)
#define WRAPPER_INTR_MASK               (VENUS_WRAPPER_BASE + 0x010u)
#define WRAPPER_INTR_CLEAR              (VENUS_WRAPPER_BASE + 0x014u)
#define WRAPPER_INTR_MASK_A2HVCODEC     (1u << 3)
#define WRAPPER_INTR_MASK_A2HWD         (1u << 4)

/* WRAPPER_TZ (0xC0000 + offset) */
#define WRAPPER_TZ_CPU_STATUS_V6        (VENUS_WRAPPER_TZ_BASE + 0x010u)

/* AON (0xE0000 + offset) */
#define AON_WRAPPER_MVP_NOC_LPI_CTRL    (VENUS_AON_BASE + 0x000u)
#define AON_WRAPPER_MVP_NOC_LPI_STATUS  (VENUS_AON_BASE + 0x004u)

/* TrustZone SCM / PAS */
#define VENUS_PAS_ID                    9u
#define VENUS_FW_REGION_SIZE            0x00500000u  /* 5 MB */
#define VENUS_SMMU_SID                  0x2100u
#define VENUS_SMMU_SID_MASK             0x0400u

/* Venus HFI v6xx interface queues */
#define HFI_IFACEQ_NUM                  3u
#define HFI_IFACEQ_CMD_IDX              0u
#define HFI_IFACEQ_MSG_IDX              1u
#define HFI_IFACEQ_DBG_IDX              2u
#define HFI_IFACEQ_DFLT_QHDR            0x01010000u
#define HFI_IFACEQ_QUEUE_SIZE           0x00010000u  /* 64 KB (16384 dwords) per queue */
#define HFI_SFR_SIZE                    0x00001000u  /* 4 KB SFR */

/* HFI system commands & messages */
#define HFI_VIDEO_ARCH_OX                       0x00000001u
#define HFI_CMD_SYS_INIT                        0x00010001u
#define HFI_CMD_SYS_PC_PREP                     0x00010002u
#define HFI_CMD_SYS_SET_PROPERTY                0x00010005u
#define HFI_CMD_SYS_GET_PROPERTY                0x00010006u
#define HFI_CMD_SYS_SESSION_INIT                0x00010007u
#define HFI_CMD_SYS_SESSION_END                 0x00010008u
#define HFI_CMD_SYS_PING                        0x00210002u

/* HFI session commands (v4xx/v6xx OX) */
#define HFI_CMD_SESSION_SET_PROPERTY            0x00011001u
#define HFI_CMD_SESSION_SET_BUFFERS             0x00011002u
#define HFI_CMD_SESSION_RELEASE_BUFFERS         0x00011004u
#define HFI_CMD_SESSION_LOAD_RESOURCES          0x00211001u
#define HFI_CMD_SESSION_START                   0x00211002u
#define HFI_CMD_SESSION_STOP                    0x00211003u
#define HFI_CMD_SESSION_EMPTY_BUFFER            0x00211004u
#define HFI_CMD_SESSION_FILL_BUFFER             0x00211005u
#define HFI_CMD_SESSION_FLUSH                   0x00211008u
#define HFI_CMD_SESSION_GET_PROPERTY            0x00211009u
#define HFI_CMD_SESSION_RELEASE_RESOURCES       0x0021100Cu
#define HFI_CMD_SESSION_CONTINUE                0x0021100Du

/* HFI messages */
#define HFI_MSG_SYS_INIT                        0x00020001u
#define HFI_MSG_SYS_PC_PREP                     0x00020002u
#define HFI_MSG_SYS_SESSION_INIT                0x00020006u
#define HFI_MSG_SYS_SESSION_END                 0x00020007u
#define HFI_MSG_SYS_IDLE                        0x00020008u
#define HFI_MSG_SYS_PROPERTY_INFO               0x0002000Au
#define HFI_MSG_SYS_DEBUG                       0x00220001u
#define HFI_MSG_SYS_PING_ACK                    0x00220002u
#define HFI_MSG_EVENT_NOTIFY                    0x00021001u

#define HFI_MSG_SESSION_LOAD_RESOURCES          0x00221001u
#define HFI_MSG_SESSION_START                   0x00221002u
#define HFI_MSG_SESSION_STOP                    0x00221003u
#define HFI_MSG_SESSION_FLUSH                   0x00221006u
#define HFI_MSG_SESSION_EMPTY_BUFFER            0x00221007u
#define HFI_MSG_SESSION_FILL_BUFFER             0x00221008u
#define HFI_MSG_SESSION_PROPERTY_INFO           0x00221009u
#define HFI_MSG_SESSION_RELEASE_RESOURCES       0x0022100Au
#define HFI_MSG_SESSION_RELEASE_BUFFERS         0x00221005u

/* HFI properties, codecs, buffers & events */
#define HFI_PROPERTY_SYS_IMAGE_VERSION          0x00000006u
#define HFI_PROPERTY_PARAM_FRAME_SIZE           0x00001001u
#define HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT 0x00001003u
#define HFI_PROPERTY_PARAM_WORK_MODE            0x00001015u
#define HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL  0x00201001u
#define HFI_PROPERTY_PARAM_BUFFER_ALLOC_MODE    0x00201008u
#define HFI_PROPERTY_PARAM_BUFFER_SIZE_ACTUAL   0x0020100Cu
#define HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS 0x00202001u
#define HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM    0x01003001u
#define HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER    0x01203005u

#define HFI_BUFFER_MODE_STATIC                  0x01000001u
#define HFI_BUFFER_MODE_RING                    0x01000002u
#define HFI_BUFFER_MODE_DYNAMIC                 0x01000003u

#define HFI_SESSION_TYPE_ENC                    1u
#define HFI_SESSION_TYPE_DEC                    2u

#define HFI_VIDEO_CODEC_H264                    0x00000002u
#define HFI_VIDEO_CODEC_HEVC                    0x00002000u
#define HFI_VIDEO_CODEC_VP9                     0x00004000u

#define HFI_BUFFER_INPUT                        0x00000001u
#define HFI_BUFFER_OUTPUT                       0x00000002u
#define HFI_BUFFER_OUTPUT2                      0x00000003u
#define HFI_BUFFER_INTERNAL_PERSIST             0x00000004u
#define HFI_BUFFER_INTERNAL_PERSIST_1           0x00000005u
#define HFI_BUFFER_INTERNAL_SCRATCH             0x00000006u
#define HFI_BUFFER_INTERNAL_SCRATCH_1           0x00000007u
#define HFI_BUFFER_INTERNAL_SCRATCH_2           0x00000008u

#define HFI_COLOR_FORMAT_NV12                   0x00000002u
#define HFI_COLOR_FORMAT_NV12_UBWC              0x00008002u
#define HFI_FLUSH_ALL                           0x01000003u
#define HFI_BUFFERFLAG_EOS                      0x00000001u

#define HFI_EVENT_SYS_ERROR                     1u
#define HFI_EVENT_SESSION_ERROR                 2u
#define HFI_EVENT_DATA_SEQUENCE_CHANGED_SUFFICIENT   0x01000001u
#define HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT 0x01000002u
#define HFI_EVENT_RELEASE_BUFFER_REFERENCE      0x01000003u
