/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Xiaomi Pad 5 Pro (elish) PM8150L Rear Flashlight / Torch Driver (elish-torch.sys)
 *
 * Hardware (from sm8250-xiaomi-elish DTB):
 *   SPMI Slave ID : 5 (PM8150L)
 *   Peripheral    : 0xD300 (PPID = 0x05D3, qcom,pm8150l-flash-led, MVFLASH_3CH)
 *   LED Source    : Channel 1 (0-based chan_id = 0)
 *   Torch Mode    : 5 mA/step resolution, capped at 200 mA (Linux TORCH_CURRENT_DEFAULT_UA)
 */

#include <ntddk.h>
#include <wdf.h>

#define DEV_NAME    L"\\Device\\ElishTorch"
#define SYM_NAME    L"\\DosDevices\\ElishTorch"

#define IOCTL_ELISH_TORCH_STATUS    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ELISH_TORCH_SET       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ELISH_TORCH_ON        CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ELISH_TORCH_OFF       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ELISH_TORCH_TOGGLE    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* SM8250 SPMI Arbiter MMIO */
#define SPMI_CORE_PA                0x0c440000ULL
#define SPMI_CORE_SZ                0x1100u
#define SPMI_CHNLS_PA               0x0c600000ULL
#define SPMI_CHNLS_SZ               0x2000000u
#define SPMI_OBS_PA                 0x0e600000ULL
#define SPMI_OBS_SZ                 0x100000u

/* PM8150L Flash LED Peripheral (0x05D3) */
#define PM8150L_SID                 5u
#define FLASH_BASE                  0xD300u
#define FLASH_PPID                  0x05D3u
#define FLASH_CHAN_ID               0u      /* led-sources = <1> -> 0-based chan_id = 0 */
#define FLASH_CHAN_BIT              (1u << FLASH_CHAN_ID)

#define FLASH_TYPE_REG              (FLASH_BASE + 0x04u)
#define FLASH_TYPE_VAL              0x18u
#define FLASH_SUBTYPE_REG           (FLASH_BASE + 0x05u)
#define FLASH_STATUS1_REG           (FLASH_BASE + 0x08u)
#define FLASH_CHAN_TIMER_REG        (FLASH_BASE + 0x40u + FLASH_CHAN_ID)
#define FLASH_ITARGET_REG           (FLASH_BASE + 0x43u + FLASH_CHAN_ID)
#define FLASH_MODULE_EN_REG         (FLASH_BASE + 0x46u)
#define FLASH_IRESOLUTION_REG       (FLASH_BASE + 0x47u)
#define FLASH_CHAN_STROBE_REG       (FLASH_BASE + 0x49u + FLASH_CHAN_ID)
#define FLASH_CHAN_EN_REG           (FLASH_BASE + 0x4Cu)

#define FLASH_MODULE_EN_BIT         0x80u
#define FLASH_IRES_CH0_MASK         0x03u
#define FLASH_IRES_5MA_VAL_3CH      0x03u   /* 5 mA/step for 3CH MVFLASH */
#define FLASH_SW_STROBE_ACTIVE_HI   0x01u   /* SW_STROBE=0, LEVEL=0, POLARITY=1 */

#define TORCH_MAX_CURRENT_MA        200u
#define TORCH_IRES_MA               5u
#define TORCH_DEFAULT_BRIGHTNESS    128u

typedef struct _TORCH_STATUS_OUT {
    UCHAR type;
    UCHAR subtype;
    UCHAR module_en;
    UCHAR chan_en;
    UCHAR itarget;
    UCHAR iresolution;
    UCHAR status1;
    UCHAR apid_ok;
    UCHAR enabled;
    UCHAR brightness;
    UCHAR reserved0;
    UCHAR reserved1;
    ULONG current_ma;
} TORCH_STATUS_OUT;

typedef struct _TORCH_CTX {
    WDFDEVICE Device;
    PUCHAR Core;
    PUCHAR Obs;
    PUCHAR Chn;
    KSPIN_LOCK SpmiLock;
    LONG ApidCache;
    UCHAR LastBrightness;
} TORCH_CTX, *PTORCH_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(TORCH_CTX, TorchGetCtx)

EVT_WDF_DRIVER_DEVICE_ADD TorchDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE TorchPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE TorchReleaseHardware;
EVT_WDF_DEVICE_D0_EXIT TorchD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL TorchIoDeviceControl;

static __forceinline ULONG rr32(PUCHAR b, ULONG o)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(b + o));
}

static __forceinline VOID rw32(PUCHAR b, ULONG o, ULONG v)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v);
}

static LONG spmi_apid(PTORCH_CTX ctx, USHORT ppid)
{
    if (ppid == FLASH_PPID && ctx->ApidCache >= 0) {
        return ctx->ApidCache;
    }
    if (!ctx->Core) {
        return -1;
    }
    for (ULONG n = 0; 0x900u + 4u * n < SPMI_CORE_SZ; n++) {
        ULONG v = rr32(ctx->Core, 0x900u + 4u * n);
        if (v && ((v >> 8) & 0xFFFu) == ppid) {
            if (ppid == FLASH_PPID) {
                ctx->ApidCache = (LONG)n;
            }
            return (LONG)n;
        }
    }
    return -1;
}

static NTSTATUS spmi_read1(PTORCH_CTX ctx, UCHAR sid, USHORT addr, UCHAR *val)
{
    LONG apid = spmi_apid(ctx, (USHORT)((sid << 8) | (addr >> 8)));
    if (apid < 0 || !ctx->Obs) {
        return STATUS_NOT_FOUND;
    }
    ULONG off = 0x80u * (ULONG)apid;
    rw32(ctx->Obs, off + 0x00u, (15u << 27) | ((addr & 0xFFu) << 4));
    ULONG st = 0;
    for (ULONG t = 0; t < 1000; t++) {
        st = rr32(ctx->Obs, off + 0x08u);
        if (st) break;
        KeStallExecutionProcessor(1);
    }
    if (!(st & 1u) || (st & 0xEu)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    *val = (UCHAR)(rr32(ctx->Obs, off + 0x18u) & 0xFFu);
    return STATUS_SUCCESS;
}

static NTSTATUS spmi_write1(PTORCH_CTX ctx, UCHAR sid, USHORT addr, UCHAR val)
{
    LONG apid = spmi_apid(ctx, (USHORT)((sid << 8) | (addr >> 8)));
    if (apid < 0 || !ctx->Chn) {
        return STATUS_NOT_FOUND;
    }
    ULONG off = 0x10000u * (ULONG)apid;
    rw32(ctx->Chn, off + 0x10u, (ULONG)val);
    rw32(ctx->Chn, off + 0x00u, (0u << 27) | ((addr & 0xFFu) << 4));
    ULONG st = 0;
    for (ULONG t = 0; t < 1000; t++) {
        st = rr32(ctx->Chn, off + 0x08u);
        if (st) break;
        KeStallExecutionProcessor(1);
    }
    if (!(st & 1u) || (st & 0xEu)) {
        return STATUS_IO_DEVICE_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS spmi_update_bits(PTORCH_CTX ctx, UCHAR sid, USHORT addr, UCHAR mask, UCHAR val)
{
    UCHAR cur = 0;
    NTSTATUS st = spmi_read1(ctx, sid, addr, &cur);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    UCHAR next = (UCHAR)((cur & (UCHAR)(~mask)) | (val & mask));
    if (next == cur) {
        return STATUS_SUCCESS;
    }
    return spmi_write1(ctx, sid, addr, next);
}

static NTSTATUS TorchDisableLocked(PTORCH_CTX ctx)
{
    NTSTATUS st;
    st = spmi_update_bits(ctx, PM8150L_SID, FLASH_CHAN_EN_REG, FLASH_CHAN_BIT, 0x00u);
    if (!NT_SUCCESS(st)) return st;

    st = spmi_write1(ctx, PM8150L_SID, FLASH_CHAN_STROBE_REG, FLASH_SW_STROBE_ACTIVE_HI);
    if (!NT_SUCCESS(st)) return st;

    st = spmi_update_bits(ctx, PM8150L_SID, FLASH_MODULE_EN_REG, FLASH_MODULE_EN_BIT, 0x00u);
    if (!NT_SUCCESS(st)) return st;

    ctx->LastBrightness = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS TorchSetBrightnessLocked(PTORCH_CTX ctx, UCHAR brightness)
{
    UCHAR ftype = 0;
    NTSTATUS st = spmi_read1(ctx, PM8150L_SID, FLASH_TYPE_REG, &ftype);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    if (ftype != FLASH_TYPE_VAL) {
        return STATUS_NO_SUCH_DEVICE;
    }

    /* Always turn off cleanly before reconfiguring current (matches leds-qcom-flash.c) */
    st = TorchDisableLocked(ctx);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    if (brightness == 0) {
        return STATUS_SUCCESS;
    }

    ULONG current_ma = ((ULONG)brightness * TORCH_MAX_CURRENT_MA) / 255u;
    if (current_ma < TORCH_IRES_MA) {
        current_ma = TORCH_IRES_MA;
    }
    if (current_ma > TORCH_MAX_CURRENT_MA) {
        current_ma = TORCH_MAX_CURRENT_MA;
    }

    ULONG itarg_ua = current_ma * 1000u + 1u;
    UCHAR itarget = 0;
    if (itarg_ua > 5000u) {
        itarget = (UCHAR)(itarg_ua / 5000u - 1u);
    }
    if (itarget > 0x7Fu) {
        itarget = 0x7Fu;
    }

    /* Disable safety timer for continuous torch mode */
    st = spmi_write1(ctx, PM8150L_SID, FLASH_CHAN_TIMER_REG, 0x00u);
    if (!NT_SUCCESS(st)) return st;

    st = spmi_write1(ctx, PM8150L_SID, FLASH_ITARGET_REG, itarget);
    if (!NT_SUCCESS(st)) return st;

    st = spmi_update_bits(ctx, PM8150L_SID, FLASH_IRESOLUTION_REG,
                          FLASH_IRES_CH0_MASK, FLASH_IRES_5MA_VAL_3CH);
    if (!NT_SUCCESS(st)) return st;

    st = spmi_update_bits(ctx, PM8150L_SID, FLASH_MODULE_EN_REG,
                          FLASH_MODULE_EN_BIT, FLASH_MODULE_EN_BIT);
    if (!NT_SUCCESS(st)) return st;

    st = spmi_write1(ctx, PM8150L_SID, FLASH_CHAN_STROBE_REG, FLASH_SW_STROBE_ACTIVE_HI);
    if (!NT_SUCCESS(st)) return st;

    st = spmi_update_bits(ctx, PM8150L_SID, FLASH_CHAN_EN_REG,
                          FLASH_CHAN_BIT, FLASH_CHAN_BIT);
    if (!NT_SUCCESS(st)) return st;

    ctx->LastBrightness = brightness;
    return STATUS_SUCCESS;
}

static NTSTATUS TorchReadStatusLocked(PTORCH_CTX ctx, TORCH_STATUS_OUT *out)
{
    RtlZeroMemory(out, sizeof(*out));
    NTSTATUS s0 = spmi_read1(ctx, PM8150L_SID, FLASH_TYPE_REG, &out->type);
    NTSTATUS s1 = spmi_read1(ctx, PM8150L_SID, FLASH_SUBTYPE_REG, &out->subtype);
    NTSTATUS s2 = spmi_read1(ctx, PM8150L_SID, FLASH_MODULE_EN_REG, &out->module_en);
    NTSTATUS s3 = spmi_read1(ctx, PM8150L_SID, FLASH_CHAN_EN_REG, &out->chan_en);
    NTSTATUS s4 = spmi_read1(ctx, PM8150L_SID, FLASH_ITARGET_REG, &out->itarget);
    NTSTATUS s5 = spmi_read1(ctx, PM8150L_SID, FLASH_IRESOLUTION_REG, &out->iresolution);
    NTSTATUS s6 = spmi_read1(ctx, PM8150L_SID, FLASH_STATUS1_REG, &out->status1);

    if (!NT_SUCCESS(s0) || !NT_SUCCESS(s1) || !NT_SUCCESS(s2) ||
        !NT_SUCCESS(s3) || !NT_SUCCESS(s4) || !NT_SUCCESS(s5) || !NT_SUCCESS(s6)) {
        out->apid_ok = 0;
        return STATUS_IO_DEVICE_ERROR;
    }

    out->apid_ok = 1;
    out->enabled = ((out->module_en & FLASH_MODULE_EN_BIT) && (out->chan_en & FLASH_CHAN_BIT)) ? 1u : 0u;
    if (out->enabled) {
        ULONG step_ma = ((out->iresolution & FLASH_IRES_CH0_MASK) == FLASH_IRES_5MA_VAL_3CH) ? 5u : 12u;
        out->current_ma = ((ULONG)(out->itarget & 0x7Fu) + 1u) * step_ma;
        out->brightness = ctx->LastBrightness ? ctx->LastBrightness
                          : (UCHAR)((out->current_ma * 255u) / TORCH_MAX_CURRENT_MA);
    } else {
        out->current_ma = 0;
        out->brightness = 0;
    }
    return STATUS_SUCCESS;
}

VOID TorchIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode)
{
    WDFDEVICE dev = WdfIoQueueGetDevice(Queue);
    PTORCH_CTX ctx = TorchGetCtx(dev);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    UCHAR *inBuf = NULL;
    size_t inLen = 0;
    if (InputBufferLength > 0) {
        if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, 1, (PVOID *)&inBuf, &inLen))) {
            inBuf = NULL;
            inLen = 0;
        }
    }

    TORCH_STATUS_OUT statusOut;
    RtlZeroMemory(&statusOut, sizeof(statusOut));

    KIRQL oldIrql;
    KeAcquireSpinLock(&ctx->SpmiLock, &oldIrql);

    if (IoControlCode == IOCTL_ELISH_TORCH_STATUS) {
        if (OutputBufferLength < sizeof(TORCH_STATUS_OUT)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            st = TorchReadStatusLocked(ctx, &statusOut);
        }
    } else if (IoControlCode == IOCTL_ELISH_TORCH_SET) {
        if (!inBuf || inLen < 1) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            st = TorchSetBrightnessLocked(ctx, inBuf[0]);
            if (NT_SUCCESS(st) && OutputBufferLength >= sizeof(TORCH_STATUS_OUT)) {
                (void)TorchReadStatusLocked(ctx, &statusOut);
            }
        }
    } else if (IoControlCode == IOCTL_ELISH_TORCH_ON) {
        UCHAR level = (inBuf && inLen >= 1 && inBuf[0] > 0) ? inBuf[0] : TORCH_DEFAULT_BRIGHTNESS;
        st = TorchSetBrightnessLocked(ctx, level);
        if (NT_SUCCESS(st) && OutputBufferLength >= sizeof(TORCH_STATUS_OUT)) {
            (void)TorchReadStatusLocked(ctx, &statusOut);
        }
    } else if (IoControlCode == IOCTL_ELISH_TORCH_OFF) {
        st = TorchSetBrightnessLocked(ctx, 0);
        if (NT_SUCCESS(st) && OutputBufferLength >= sizeof(TORCH_STATUS_OUT)) {
            (void)TorchReadStatusLocked(ctx, &statusOut);
        }
    } else if (IoControlCode == IOCTL_ELISH_TORCH_TOGGLE) {
        UCHAR modEn = 0, chEn = 0;
        st = spmi_read1(ctx, PM8150L_SID, FLASH_MODULE_EN_REG, &modEn);
        if (NT_SUCCESS(st)) {
            st = spmi_read1(ctx, PM8150L_SID, FLASH_CHAN_EN_REG, &chEn);
        }
        if (NT_SUCCESS(st)) {
            BOOLEAN isOn = ((modEn & FLASH_MODULE_EN_BIT) && (chEn & FLASH_CHAN_BIT));
            UCHAR level = (inBuf && inLen >= 1 && inBuf[0] > 0) ? inBuf[0] : TORCH_DEFAULT_BRIGHTNESS;
            st = TorchSetBrightnessLocked(ctx, isOn ? 0 : level);
            if (NT_SUCCESS(st) && OutputBufferLength >= sizeof(TORCH_STATUS_OUT)) {
                (void)TorchReadStatusLocked(ctx, &statusOut);
            }
        }
    }

    KeReleaseSpinLock(&ctx->SpmiLock, oldIrql);

    if (NT_SUCCESS(st) && OutputBufferLength >= sizeof(TORCH_STATUS_OUT)) {
        PVOID outBuf = NULL;
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(TORCH_STATUS_OUT), &outBuf, NULL))) {
            RtlCopyMemory(outBuf, &statusOut, sizeof(TORCH_STATUS_OUT));
            info = sizeof(TORCH_STATUS_OUT);
        }
    }

    WdfRequestCompleteWithInformation(Request, st, info);
}

NTSTATUS TorchPrepareHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesRaw,
    WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    PTORCH_CTX ctx = TorchGetCtx(Device);
    PHYSICAL_ADDRESS pa;

    pa.QuadPart = (LONGLONG)SPMI_CORE_PA;
    ctx->Core = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_CORE_SZ, PAGE_READWRITE | PAGE_NOCACHE);

    pa.QuadPart = (LONGLONG)SPMI_OBS_PA;
    ctx->Obs = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_OBS_SZ, PAGE_READWRITE | PAGE_NOCACHE);

    pa.QuadPart = (LONGLONG)SPMI_CHNLS_PA;
    ctx->Chn = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_CHNLS_SZ, PAGE_READWRITE | PAGE_NOCACHE);

    if (!ctx->Core || !ctx->Obs || !ctx->Chn) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    return STATUS_SUCCESS;
}

NTSTATUS TorchD0Exit(
    WDFDEVICE Device,
    WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(TargetState);
    PTORCH_CTX ctx = TorchGetCtx(Device);

    if (ctx->Core && ctx->Obs && ctx->Chn) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&ctx->SpmiLock, &oldIrql);
        (void)TorchDisableLocked(ctx);
        KeReleaseSpinLock(&ctx->SpmiLock, oldIrql);
    }
    return STATUS_SUCCESS;
}

NTSTATUS TorchReleaseHardware(
    WDFDEVICE Device,
    WDFCMRESLIST ResourcesTranslated)
{
    UNREFERENCED_PARAMETER(ResourcesTranslated);
    PTORCH_CTX ctx = TorchGetCtx(Device);

    if (ctx->Core && ctx->Obs && ctx->Chn) {
        KIRQL oldIrql;
        KeAcquireSpinLock(&ctx->SpmiLock, &oldIrql);
        (void)TorchDisableLocked(ctx);
        KeReleaseSpinLock(&ctx->SpmiLock, oldIrql);
    }

    if (ctx->Core) { MmUnmapIoSpace(ctx->Core, SPMI_CORE_SZ);  ctx->Core = NULL; }
    if (ctx->Obs)  { MmUnmapIoSpace(ctx->Obs,  SPMI_OBS_SZ);   ctx->Obs  = NULL; }
    if (ctx->Chn)  { MmUnmapIoSpace(ctx->Chn,  SPMI_CHNLS_SZ); ctx->Chn  = NULL; }
    ctx->ApidCache = -1;

    return STATUS_SUCCESS;
}

NTSTATUS TorchDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);

    NTSTATUS st;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDFDEVICE dev;
    PTORCH_CTX ctx;
    UNICODE_STRING devName, symName;

    RtlInitUnicodeString(&devName, DEV_NAME);
    st = WdfDeviceInitAssignName(DeviceInit, &devName);
    if (!NT_SUCCESS(st)) return st;

    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = TorchPrepareHardware;
    pnp.EvtDeviceReleaseHardware = TorchReleaseHardware;
    pnp.EvtDeviceD0Exit          = TorchD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, TORCH_CTX);
    st = WdfDeviceCreate(&DeviceInit, &attrs, &dev);
    if (!NT_SUCCESS(st)) return st;

    ctx = TorchGetCtx(dev);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = dev;
    ctx->ApidCache = -1;
    KeInitializeSpinLock(&ctx->SpmiLock);

    RtlInitUnicodeString(&symName, SYM_NAME);
    st = WdfDeviceCreateSymbolicLink(dev, &symName);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoDeviceControl = TorchIoDeviceControl;
    st = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) return st;

    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, TorchDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
