/*
 * elishbl.c - KMDF SPB client for the Kinetic KTZ8866 backlight on Xiaomi Pad 5 Pro (elish).
 * Bus: elish i2c11 (\_SB.IC10, QUP1 SE3), 7-bit address 0x11 (from the stock DTB).
 *
 * Supports dynamic brightness control via \\.\ElishBacklight IOCTLs (elish-brightness.ps1),
 * BootLevel / Brightness persistence in Device Parameters, MinLevel/MaxLevel clamping,
 * and automatic display on/off tracking via GUID_CONSOLE_DISPLAY_STATE.
 */
#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <spb.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include "elishbl_ioctl.h"

#define BL_VER          2UL
#define KTZ_DEVICE_ID   0x01
#define KTZ_BL_CFG1     0x02
#define KTZ_BL_CFG2     0x03
#define KTZ_BRT_LSB     0x04
#define KTZ_BRT_MSB     0x05
#define KTZ_BL_EN       0x08
#define KTZ_BIAS_CFG1   0x09
#define KTZ_FLAG        0x0F
#define KTZ_MAX_BRT     2047

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "elishbl: " fmt "\n", __VA_ARGS__)

typedef struct _DEV_CTX {
    LARGE_INTEGER conn;
    BOOLEAN haveConn;
    WDFIOTARGET spb;
    WDFWAITLOCK ioLock;
    PVOID dispReg;
    UCHAR savedEn, savedLsb, savedMsb;
    BOOLEAN blanked;
    BOOLEAN symCreated;
    ULONG minLevel, maxLevel;
    ULONG xfers, errors, lastError;
} DEV_CTX, *PDEV_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEV_CTX, GetCtx)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD KtzDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE KtzPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE KtzRelease;
EVT_WDF_DEVICE_D0_ENTRY KtzD0Entry;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL KtzIoDeviceControl;

static const GUID KtzGuidDisplayState = { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };

typedef struct { SPB_TRANSFER_LIST list; SPB_TRANSFER_LIST_ENTRY second; } SEQ2;

static NTSTATUS KtzRead(PDEV_CTX c, UCHAR reg, UCHAR *val)
{
    SEQ2 s; WDF_MEMORY_DESCRIPTOR in; ULONG_PTR got = 0; NTSTATUS st;
    if (!c->spb) return STATUS_DEVICE_NOT_READY;
    RtlZeroMemory(&s, sizeof(s));
    SPB_TRANSFER_LIST_INIT(&s.list, 2);
    s.list.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, &reg, 1);
    s.list.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, val, 1);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, &s, sizeof(s));
    st = WdfIoTargetSendIoctlSynchronously(c->spb, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &in, NULL, NULL, &got);
    c->xfers++;
    if (!NT_SUCCESS(st)) { c->errors++; c->lastError = (ULONG)st; }
    return st;
}

static NTSTATUS KtzWrite(PDEV_CTX c, UCHAR reg, UCHAR val)
{
    UCHAR b[2] = { reg, val }; WDF_MEMORY_DESCRIPTOR m; ULONG_PTR n = 0; NTSTATUS st;
    if (!c->spb) return STATUS_DEVICE_NOT_READY;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&m, b, sizeof(b));
    st = WdfIoTargetSendWriteSynchronously(c->spb, NULL, &m, NULL, NULL, &n);
    c->xfers++;
    if (!NT_SUCCESS(st)) { c->errors++; c->lastError = (ULONG)st; }
    return st;
}

static NTSTATUS KtzSetBrightnessLocked(PDEV_CTX c, ULONG level)
{
    NTSTATUS st;
    if (level > c->maxLevel) level = c->maxLevel;
    if (level > KTZ_MAX_BRT) level = KTZ_MAX_BRT;
    /* Datasheet: write LSB first, then MSB */
    st = KtzWrite(c, KTZ_BRT_LSB, (UCHAR)(level & 7));
    if (NT_SUCCESS(st)) st = KtzWrite(c, KTZ_BRT_MSB, (UCHAR)((level >> 3) & 0xFF));
    return st;
}

static VOID KtzSaveDword(WDFDEVICE d, PCWSTR name, ULONG v)
{
    WDFKEY k; UNICODE_STRING n;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(d, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &k))) return;
    RtlInitUnicodeString(&n, name);
    WdfRegistryAssignULong(k, &n, v);
    WdfRegistryClose(k);
}

POWER_SETTING_CALLBACK KtzDisplayState;
NTSTATUS KtzDisplayState(LPCGUID g, PVOID val, ULONG len, PVOID ctx)
{
    PDEV_CTX c = (PDEV_CTX)ctx; ULONG on; NTSTATUS st = STATUS_SUCCESS;
    UNREFERENCED_PARAMETER(g);
    if (len < sizeof(ULONG) || !c->spb) return STATUS_SUCCESS;
    on = *(PULONG)val;
    WdfWaitLockAcquire(c->ioLock, NULL);
    if (on == 0 && !c->blanked) {
        if (NT_SUCCESS(KtzRead(c, KTZ_BL_EN, &c->savedEn)) &&
            NT_SUCCESS(KtzRead(c, KTZ_BRT_LSB, &c->savedLsb)) &&
            NT_SUCCESS(KtzRead(c, KTZ_BRT_MSB, &c->savedMsb))) {
            KtzWrite(c, KTZ_BRT_LSB, 0);
            KtzWrite(c, KTZ_BRT_MSB, 0);
            st = KtzWrite(c, KTZ_BL_EN, (UCHAR)(c->savedEn & ~0x40));
            c->blanked = TRUE;
        }
        LOG("display off -> backlight off (bl_en was 0x%02X) st=0x%08X", c->savedEn, st);
    } else if (on != 0 && c->blanked) {
        st = KtzWrite(c, KTZ_BL_EN, c->savedEn);
        KtzWrite(c, KTZ_BRT_LSB, c->savedLsb);
        KtzWrite(c, KTZ_BRT_MSB, c->savedMsb);
        c->blanked = FALSE;
        LOG("display on -> backlight restored st=0x%08X", st);
    }
    WdfWaitLockRelease(c->ioLock);
    return STATUS_SUCCESS;
}

VOID KtzIoDeviceControl(WDFQUEUE q, WDFREQUEST req, size_t outLen, size_t inLen, ULONG code)
{
    WDFDEVICE dev = WdfIoQueueGetDevice(q);
    PDEV_CTX c = GetCtx(dev);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;
    PVOID buf = NULL;
    UNREFERENCED_PARAMETER(outLen);
    UNREFERENCED_PARAMETER(inLen);

    WdfWaitLockAcquire(c->ioLock, NULL);
    switch (code) {
    case IOCTL_ELISHBL_GET_INFO: {
        ELISHBL_INFO *out;
        st = WdfRequestRetrieveOutputBuffer(req, sizeof(ELISHBL_INFO), (PVOID *)&out, NULL);
        if (NT_SUCCESS(st)) {
            RtlZeroMemory(out, sizeof(*out));
            out->Version = BL_VER;
            out->MaxLevel = c->maxLevel;
            out->MinLevel = c->minLevel;
            out->LastError = c->lastError;
            out->Xfers = c->xfers;
            out->Errors = c->errors;
            if (c->spb) out->State |= ELISHBL_ST_SPB_OK;
            if (c->dispReg) out->State |= ELISHBL_ST_DISPCTL;
            if (c->blanked) out->State |= ELISHBL_ST_BLANKED;
            for (UCHAR r = 0; r < 24; r++) {
                UCHAR v = 0;
                if (NT_SUCCESS(KtzRead(c, r, &v))) out->Regs[r] = v;
            }
            if (((out->Regs[KTZ_DEVICE_ID] >> 3) & 7) == 4) out->State |= ELISHBL_ST_CHIP_OK;
            if (out->Regs[KTZ_BL_EN] & 0x40) out->State |= ELISHBL_ST_BL_EN;
            out->Level = ((ULONG)out->Regs[KTZ_BRT_MSB] << 3) | (out->Regs[KTZ_BRT_LSB] & 7);
            info = sizeof(*out);
        }
        break;
    }
    case IOCTL_ELISHBL_SET_LEVEL: {
        ELISHBL_SET *in;
        st = WdfRequestRetrieveInputBuffer(req, sizeof(ELISHBL_SET), (PVOID *)&in, NULL);
        if (NT_SUCCESS(st)) {
            ULONG lvl = in->Level;
            if (lvl > c->maxLevel) lvl = c->maxLevel;
            if (!(in->Flags & ELISHBL_SETF_BELOWMIN) && lvl < c->minLevel) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                st = KtzSetBrightnessLocked(c, lvl);
                if (NT_SUCCESS(st)) {
                    c->savedLsb = (UCHAR)(lvl & 7);
                    c->savedMsb = (UCHAR)((lvl >> 3) & 0xFF);
                    if (in->Flags & ELISHBL_SETF_PERSIST) {
                        KtzSaveDword(dev, L"BootLevel", lvl);
                    }
                }
            }
        }
        break;
    }
    case IOCTL_ELISHBL_READ_REG: {
        PULONG regIn, valOut;
        st = WdfRequestRetrieveInputBuffer(req, sizeof(ULONG), (PVOID *)&regIn, NULL);
        if (NT_SUCCESS(st)) {
            st = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID *)&valOut, NULL);
            if (NT_SUCCESS(st)) {
                if (*regIn > 0x17u) st = STATUS_INVALID_PARAMETER;
                else {
                    UCHAR v = 0;
                    st = KtzRead(c, (UCHAR)*regIn, &v);
                    if (NT_SUCCESS(st)) { *valOut = v; info = sizeof(ULONG); }
                }
            }
        }
        break;
    }
    case IOCTL_ELISHBL_SET_POWER: {
        PULONG pwr;
        st = WdfRequestRetrieveInputBuffer(req, sizeof(ULONG), (PVOID *)&pwr, NULL);
        if (NT_SUCCESS(st)) {
            UCHAR en = 0;
            st = KtzRead(c, KTZ_BL_EN, &en);
            if (NT_SUCCESS(st)) {
                en = (*pwr != 0) ? (UCHAR)(en | 0x40) : (UCHAR)(en & ~0x40);
                st = KtzWrite(c, KTZ_BL_EN, en);
                if (NT_SUCCESS(st)) c->savedEn = en;
            }
        }
        break;
    }
    default:
        UNREFERENCED_PARAMETER(buf);
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    WdfWaitLockRelease(c->ioLock);
    WdfRequestCompleteWithInformation(req, st, info);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, KtzDeviceAdd);
    return WdfDriverCreate(drv, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

NTSTATUS KtzDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp; WDF_OBJECT_ATTRIBUTES a; WDFDEVICE dev;
    WDF_IO_QUEUE_CONFIG qc; PDEV_CTX c; NTSTATUS st;
    DECLARE_CONST_UNICODE_STRING(sym, L"\\DosDevices\\ElishBacklight");
    UNREFERENCED_PARAMETER(drv);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = KtzPrepare;
    pnp.EvtDeviceReleaseHardware = KtzRelease;
    pnp.EvtDeviceD0Entry = KtzD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, DEV_CTX);
    st = WdfDeviceCreate(&init, &a, &dev);
    if (!NT_SUCCESS(st)) return st;

    c = GetCtx(dev);
    c->minLevel = 50;
    c->maxLevel = KTZ_MAX_BRT;

    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfWaitLockCreate(&a, &c->ioLock);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
    qc.EvtIoDeviceControl = KtzIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfIoQueueCreate(dev, &qc, &a, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) return st;

    if (NT_SUCCESS(WdfDeviceCreateSymbolicLink(dev, &sym))) {
        c->symCreated = TRUE;
    }
    return STATUS_SUCCESS;
}

NTSTATUS KtzPrepare(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev); ULONG i; NTSTATUS st;
    WDF_OBJECT_ATTRIBUTES a; WDF_IO_TARGET_OPEN_PARAMS op; UNICODE_STRING path;
    DECLARE_UNICODE_STRING_SIZE(buf, RESOURCE_HUB_PATH_SIZE);
    UNREFERENCED_PARAMETER(raw);
    for (i = 0; i < WdfCmResourceListGetCount(xl); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(xl, i);
        if (r->Type == CmResourceTypeConnection && r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) {
            c->conn.LowPart = r->u.Connection.IdLowPart; c->conn.HighPart = r->u.Connection.IdHighPart;
            c->haveConn = TRUE; break;
        }
    }
    if (!c->haveConn) { LOG("no I2C connection resource"); return STATUS_INSUFFICIENT_RESOURCES; }
    st = RESOURCE_HUB_CREATE_PATH_FROM_ID(&buf, c->conn.LowPart, c->conn.HighPart);
    if (!NT_SUCCESS(st)) return st;
    path = buf;
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfIoTargetCreate(dev, &a, &c->spb);
    if (!NT_SUCCESS(st)) return st;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&op, &path, GENERIC_READ | GENERIC_WRITE);
    st = WdfIoTargetOpen(c->spb, &op);
    LOG("open SPB target st=0x%08X", st);
    if (NT_SUCCESS(st) && !c->dispReg) {
        NTSTATUS rs = PoRegisterPowerSettingCallback(WdfDeviceWdmGetDeviceObject(dev), &KtzGuidDisplayState,
                                                     KtzDisplayState, c, &c->dispReg);
        LOG("display-state callback st=0x%08X", rs);
    }
    return st;
}

NTSTATUS KtzRelease(WDFDEVICE dev, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev); UNREFERENCED_PARAMETER(xl);
    if (c->dispReg) { PoUnregisterPowerSettingCallback(c->dispReg); c->dispReg = NULL; }
    WdfWaitLockAcquire(c->ioLock, NULL);
    if (c->spb) { WdfIoTargetClose(c->spb); WdfObjectDelete(c->spb); c->spb = NULL; }
    WdfWaitLockRelease(c->ioLock);
    return STATUS_SUCCESS;
}

NTSTATUS KtzD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PDEV_CTX c = GetCtx(dev);
    static const UCHAR regs[] = { KTZ_DEVICE_ID, KTZ_BL_CFG1, KTZ_BL_CFG2, KTZ_BRT_LSB, KTZ_BRT_MSB, KTZ_BL_EN, KTZ_BIAS_CFG1, KTZ_FLAG };
    UCHAR v[sizeof(regs)] = { 0 }; ULONG i, okmask = 0, packed = 0; NTSTATUS st, first = STATUS_SUCCESS;
    WDFKEY k; UNICODE_STRING n; ULONG want;
    UNREFERENCED_PARAMETER(prev);

    WdfWaitLockAcquire(c->ioLock, NULL);
    for (i = 0; i < sizeof(regs); i++) {
        st = KtzRead(c, regs[i], &v[i]);
        if (NT_SUCCESS(st)) okmask |= 1u << i; else if (NT_SUCCESS(first)) first = st;
        LOG("reg 0x%02X = 0x%02X st=0x%08X", regs[i], v[i], st);
    }
    KtzSaveDword(dev, L"KtzReadOkMask", okmask);
    KtzSaveDword(dev, L"KtzFirstError", (ULONG)first);
    KtzSaveDword(dev, L"KtzDeviceId", v[0]);
    KtzSaveDword(dev, L"KtzBlEn", v[5]);
    packed = ((ULONG)v[4] << 3) | (v[3] & 7);
    KtzSaveDword(dev, L"KtzBrightnessNow", packed);
    LOG("id=0x%02X bl_en=0x%02X brightness=%lu okmask=0x%02X", v[0], v[5], packed, okmask);

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(dev, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        RtlInitUnicodeString(&n, L"MinLevel");
        if (NT_SUCCESS(WdfRegistryQueryULong(k, &n, &want)) && want <= KTZ_MAX_BRT) c->minLevel = want;
        RtlInitUnicodeString(&n, L"MaxLevel");
        if (NT_SUCCESS(WdfRegistryQueryULong(k, &n, &want)) && want >= 1 && want <= KTZ_MAX_BRT) c->maxLevel = want;
        if (c->minLevel > c->maxLevel) c->minLevel = c->maxLevel;

        RtlInitUnicodeString(&n, L"BootLevel");
        if (NT_SUCCESS(WdfRegistryQueryULong(k, &n, &want)) && want != 0xFFFFFFFFUL) {
            if (want == 0) want = 1;
            st = KtzSetBrightnessLocked(c, want);
            LOG("set BootLevel %lu st=0x%08X", want, st);
            KtzSaveDword(dev, L"KtzLastSetStatus", (ULONG)st);
        } else {
            RtlInitUnicodeString(&n, L"Brightness");
            if (NT_SUCCESS(WdfRegistryQueryULong(k, &n, &want))) {
                if (want == 0) want = 1;
                st = KtzSetBrightnessLocked(c, want);
                LOG("set brightness %lu st=0x%08X", want, st);
                KtzSaveDword(dev, L"KtzLastSetStatus", (ULONG)st);
            }
        }
        WdfRegistryClose(k);
    }
    WdfWaitLockRelease(c->ioLock);
    return STATUS_SUCCESS;
}
