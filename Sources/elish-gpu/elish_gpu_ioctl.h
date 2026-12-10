/*
 * elish_gpu_ioctl.h - Public device interface and buffered IOCTL contract for elish-gpu.sys
 * (Xiaomi Pad 5 Pro / elish boot-start Adreno 650 GPU bring-up and SCM Zap helper).
 *
 * Usable from both kernel-mode drivers (<ntddk.h>/<wdm.h>) and user-mode tools
 * (<windows.h> + <winioctl.h>).
 */
#ifndef ELISH_GPU_IOCTL_H
#define ELISH_GPU_IOCTL_H

#define ELISHGPU_NT_DEVICE_NAME      L"\\Device\\ElishGpu"
#define ELISHGPU_NT_DEVICE_SYMLINK   L"\\DosDevices\\ElishGpu"
#define ELISHGPU_WIN32_DEVICE_PATH   L"\\\\.\\ElishGpu"

#define ELISHGPU_STATUS_MAGIC        0x55504745u /* 'EGPU' */
#define ELISHGPU_STATUS_NOT_RUN      0xFFFFFFFFu

/*
 * IOCTL_ELISHGPU_GET_STATUS
 *   Output: ELISHGPU_STATUS containing live GPUCC/GMU-CX MMIO readback (CX/GX GDSCR,
 *           CX_HW_CTRL, FAL_INTF, FALNEXT_INTF, GMU_GENERAL_7), cached boot telemetry,
 *           async ZapProbeThread state (including ZapMdtSize), and ZapAuth fields.
 */
#define IOCTL_ELISHGPU_GET_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * IOCTL_ELISHGPU_AUTH_ZAP
 *   Output: ELISHGPU_AUTH_ZAP_RESULT receiving PAS_AUTH_AND_RESET(13) and
 *           SET_REMOTE_STATE(0, 13) SCM status/results (also persisted under
 *           <service>\Status and cached in ELISHGPU_STATUS).
 */
#define IOCTL_ELISHGPU_AUTH_ZAP \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef struct _ELISHGPU_STATUS {
    ULONG Magic;                /* ELISHGPU_STATUS_MAGIC ('PGPU') */
    ULONG StructSize;           /* sizeof(ELISHGPU_STATUS) */
    ULONG CxGdscrBefore;        /* GPU_CC_CX_GDSCR before clearing SW_COLLAPSE */
    ULONG CxGdscrAfter;         /* GPU_CC_CX_GDSCR after CX/GMU init */
    ULONG CxHwCtrl;             /* GPU_CC_CX_GDSCR HW_CTRL status (0x1540) */
    ULONG GmuClkRcgCmd;         /* gpu_cc_gmu_clk_src CMD_RCGR (0x1120) */
    ULONG GmuClkCxCbcr;         /* gpu_cc_cx_gmu_clk CBCR (0x1098) */
    ULONG SmmuScr0;             /* GPU SMMU sCR0 (0x03DA0000) */
    ULONG SmmuIdr0;             /* GPU SMMU IDR0 (0x03DA0020) */
    ULONG MdssHwVersion;        /* MDSS HW_VERSION (0x0AE00000) */
    ULONG MdpHwVersion;         /* MDP HW_VERSION (0x0AE01000) */
    ULONG GxGdscr;              /* GPU_CC_GX_GDSCR (0x100C) */
    ULONG ForceGxOn;            /* Runtime ForceGxOn value read from service key */
    ULONG FalIntf;              /* GPU_GMU_CX_GMU_CX_FAL_INTF (0x03D7E3C0) */
    ULONG FalNextIntf;          /* GPU_GMU_CX_GMU_CX_FALNEXT_INTF (0x03D7E3C4) */
    ULONG GmuGeneral7;          /* GMU_GENERAL_7 (0x03D7E730) */
    ULONG ScmPasSupported;      /* pas_is_supported(13) result (1 = supported, 0 = no) */
    ULONG ZapMdtStatus;         /* NTSTATUS reading a650_zap.mdt (NOT_RUN if pending) */
    ULONG ZapMdtSize;           /* Size in bytes loaded from a650_zap.mdt (0 if not loaded) */
    ULONG ZapInitStatus;        /* Combined PAS_INIT_IMAGE(13) status/result */
    ULONG ZapMemSetupStatus;    /* Combined PAS_MEM_SETUP(13) status/result */
    ULONG ZapSegmentsLoaded;    /* Number of a650_zap loadable segments staged */
    ULONG ZapAuthStatus;        /* SCM x0 from PAS_AUTH_AND_RESET(13) */
    ULONG ZapAuthRes;           /* SCM x1 from PAS_AUTH_AND_RESET(13) */
    ULONG ZapRemoteStateStatus; /* SCM x0 from SET_REMOTE_STATE(0, 13) */
    ULONG ZapRemoteStateRes;    /* SCM x1 from SET_REMOTE_STATE(0, 13) */
} ELISHGPU_STATUS, *PELISHGPU_STATUS;

typedef struct _ELISHGPU_AUTH_ZAP_RESULT {
    ULONG StructSize;           /* sizeof(ELISHGPU_AUTH_ZAP_RESULT) */
    ULONG ZapAuthStatus;        /* SCM x0 from PAS_AUTH_AND_RESET(13) */
    ULONG ZapAuthRes;           /* SCM x1 from PAS_AUTH_AND_RESET(13) */
    ULONG ZapRemoteStateStatus; /* SCM x0 from SET_REMOTE_STATE(0, 13) */
    ULONG ZapRemoteStateRes;    /* SCM x1 from SET_REMOTE_STATE(0, 13) */
} ELISHGPU_AUTH_ZAP_RESULT, *PELISHGPU_AUTH_ZAP_RESULT;

#endif /* ELISH_GPU_IOCTL_H */
