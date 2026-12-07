/*
 * elishbatt - battery miniclass for Xiaomi Pad 5 Pro (elish).
 *
 * Reads the PM8150B fuel gauge (FG gen4, SPMI SID 2 @0x4000) and charger (@0x1000) through the
 * SPMI PMIC arbiter v5 EE0 observer channel (read-only, same as Linux spmi-pmic-arb.c), and reports
 * them to Windows via battc.sys. Register meanings from elish-mainline drivers/power/supply/qcom_fg.c
 * and qcom_pm8150b_charger.c. Binds to the ELISH\PM8150B_BATT child PDO created by elishpwr.
 */
#include <ntddk.h>
#include <wdf.h>
#include <batclass.h>
#include <ntstrsafe.h>

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "elishbatt: " fmt "\n", __VA_ARGS__)

#define SPMI_CORE     0x0c440000ull
#define SPMI_CORE_SZ  0x1100
#define SPMI_OBS      0x0e600000ull
#define SPMI_OBS_SZ   0x10000
#define SPMI_CHNLS_PA 0x0c600000ull
#define SPMI_CHN_SZ   0x10000u

#define DESIGN_MWH    34300     /* energy-full-design 34.3 Wh (elish-mainline dts) */
#define DESIGN_MV     3870      /* nominal */
#define POLL_MS       15000

typedef struct _BATT_CTX {
    WDFDEVICE dev;
    PVOID     classHandle;
    PUCHAR    core, obs, chnChgr, chnUsbin;
    ULONG     fastChargeMode, lastIclMa, lastFccMa;
    WDFTIMER  timer;
    WDFSPINLOCK lock;
    ULONG     tag;
    BOOLEAN   notifyArmed;
    ULONG     ticks, ioctls;
    WDFWORKITEM ifWork;
    LONG      apidCache[6];
} BATT_CTX, *PBATT_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BATT_CTX, BattCtx)

typedef struct _BATT_SAMPLE {
    BOOLEAN ok, online;
    ULONG   socPermille;   /* 0..1000 */
    ULONG   mV;
    LONG    mA;            /* positive = discharging (PMIC convention) */
    LONG    tempDeciC;
    UCHAR   chgState;      /* BATTERY_CHARGER_STATUS_1 [2:0] */
} BATT_SAMPLE;

static ULONG RR(PUCHAR b, ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(b + o)); }
static VOID  RW(PUCHAR b, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v); }

static PUCHAR MapPhys(ULONGLONG pa, SIZE_T len)
{
    PHYSICAL_ADDRESS a; a.QuadPart = (LONGLONG)pa;
    return (PUCHAR)MmMapIoSpaceEx(a, len, PAGE_READWRITE | PAGE_NOCACHE);
}

static LONG SpmiApid(PBATT_CTX c, USHORT ppid)
{
    static const USHORT known[] = { 0x0240, 0x0241, 0x0242, 0x0213, 0x0210 };
    ULONG n, v, k;
    for (k = 0; k < RTL_NUMBER_OF(known); k++) {
        if (known[k] == ppid && c->apidCache[k] >= 0) return c->apidCache[k];
    }
    for (n = 0; 0x900 + 4 * n < SPMI_CORE_SZ; n++) {
        v = RR(c->core, 0x900 + 4 * n);
        if (v && ((v >> 8) & 0xFFF) == ppid) {
            for (k = 0; k < RTL_NUMBER_OF(known); k++) {
                if (known[k] == ppid) c->apidCache[k] = (LONG)n;
            }
            return (LONG)n;
        }
    }
    return -1;
}

static NTSTATUS SpmiRead(PBATT_CTX c, UCHAR sid, USHORT addr, UCHAR *buf, ULONG len)
{
    LONG apid = SpmiApid(c, (USHORT)((sid << 8) | (addr >> 8)));
    ULONG off, st = 0, i, d, t;
    if (apid < 0 || len < 1 || len > 4) return STATUS_NOT_FOUND;
    off = 0x80 * (ULONG)apid;
    RW(c->obs, off + 0x00, (15u << 27) | ((addr & 0xFFu) << 4) | (len - 1));
    for (t = 0; t < 1000; t++) { st = RR(c->obs, off + 0x08); if (st) break; KeStallExecutionProcessor(1); }
    if (!(st & 1) || (st & 0xE)) return STATUS_IO_DEVICE_ERROR;
    d = RR(c->obs, off + 0x18);
    for (i = 0; i < len; i++) buf[i] = (UCHAR)(d >> (8 * i));
    return STATUS_SUCCESS;
}


static NTSTATUS SpmiWrite1(PBATT_CTX c, PUCHAR chn, USHORT addr, UCHAR val)
{
    ULONG st = 0, t;
    if (!chn) return STATUS_NOT_FOUND;
    RW(chn, 0x10, (ULONG)val);
    RW(chn, 0x00, (0u << 27) | ((addr & 0xFFu) << 4));
    for (t = 0; t < 1000; t++) { st = RR(chn, 0x08); if (st) break; KeStallExecutionProcessor(1); }
    if (!(st & 1) || (st & 0xE)) return STATUS_IO_DEVICE_ERROR;
    return STATUS_SUCCESS;
}

static ULONG ReadFastChargeReg(VOID)
{
    UNICODE_STRING kp, vn; OBJECT_ATTRIBUTES oa; HANDLE h = NULL;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG len = 0, mode = 1; /* default: 1 = safe 15W (3000mA) */
    RtlInitUnicodeString(&kp, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\elishbatt\\Parameters");
    InitializeObjectAttributes(&oa, &kp, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(ZwOpenKey(&h, KEY_READ, &oa))) {
        RtlInitUnicodeString(&vn, L"FastCharge");
        if (NT_SUCCESS(ZwQueryValueKey(h, &vn, KeyValuePartialInformation, buf, sizeof(buf), &len))) {
            PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
            if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) mode = *(PULONG)info->Data;
        }
        ZwClose(h);
    }
    return mode;
}

static VOID UpdateFastCharge(PBATT_CTX c, const BATT_SAMPLE *s)
{
    UCHAR apsd = 0, iclSts = 0, typec = 0, iclCfg = 0, fccCfg = 0;
    ULONG targetIcl = 1500, targetFcc = 1500;
    if (!c->chnChgr || !c->chnUsbin) {
        if (s->online && c->lastIclMa == 0) {
            c->lastIclMa = 1;
            LOG("fastchg skipped: chnChgr=%p chnUsbin=%p", c->chnChgr, c->chnUsbin);
        }
        return;
    }
    if (!s->online || c->fastChargeMode == 0) {
        c->lastIclMa = 0; c->lastFccMa = 0;
        return;
    }
    WdfSpinLockAcquire(c->lock);
    if (NT_SUCCESS(SpmiRead(c, 2, 0x1307, &apsd, 1))) {
        (VOID)SpmiRead(c, 2, 0x1308, &iclSts, 1);
        (VOID)SpmiRead(c, 2, 0x1506, &typec, 1);
        if ((apsd & 0x7Cu) || (typec & 0x06u) || c->fastChargeMode >= 2) { /* CDP/DCP/FLOAT/QC, Type-C Rp>=1.5A, or explicit 18W wall-charger mode */
            targetIcl = 3000;
            targetFcc = (c->fastChargeMode >= 2) ? 3500 : 3000;
            if (s->tempDeciC > 430 || s->tempDeciC < 50) {
                targetIcl = 1500; targetFcc = 1500;
            } else if (s->tempDeciC > 400) {
                targetIcl = 2000; targetFcc = 2000;
            }
        }
        if (targetIcl != c->lastIclMa || targetFcc != c->lastFccMa) {
            UCHAR iclVal = (UCHAR)(targetIcl / 50u);
            UCHAR fccVal = (UCHAR)(targetFcc / 50u);
            NTSTATUS st1 = SpmiWrite1(c, c->chnUsbin, 0x1370, iclVal);
            NTSTATUS st2 = SpmiWrite1(c, c->chnUsbin, 0x1342, (targetIcl > 1500) ? 0x01 : 0x00);
            NTSTATUS st3 = SpmiWrite1(c, c->chnChgr, 0x1061, fccVal);
            (VOID)SpmiRead(c, 2, 0x1370, &iclCfg, 1);
            (VOID)SpmiRead(c, 2, 0x1061, &fccCfg, 1);
            (VOID)SpmiRead(c, 2, 0x1308, &iclSts, 1);
            c->lastIclMa = targetIcl;
            c->lastFccMa = targetFcc;
            WdfSpinLockRelease(c->lock);
            LOG("fastchg apsd=0x%02X typec=0x%02X icl_sts=%lumA cfg=%u/%u temp=%ld.%ldC -> target=%lu/%lumA (st=%08X/%08X/%08X)",
                apsd, typec, (ULONG)iclSts * 50u, iclCfg * 50u, fccCfg * 50u,
                s->tempDeciC / 10, s->tempDeciC % 10, targetIcl, targetFcc, st1, st2, st3);
            return;
        }
    }
    WdfSpinLockRelease(c->lock);
}

static VOID Sample(PBATT_CTX c, BATT_SAMPLE *s)
{
    UCHAR b[4] = { 0 }; NTSTATUS st; ULONG raw;
    RtlZeroMemory(s, sizeof(*s));
    WdfSpinLockAcquire(c->lock);
    {   ULONG r; st = STATUS_IO_DEVICE_ERROR;                 /* BATT_MONOTONIC_SOC; the bus is shared, retry */
        for (r = 0; r < 5 && !NT_SUCCESS(st); r++) { if (r) KeStallExecutionProcessor(200); st = SpmiRead(c, 2, 0x4009, b, 2); } }
    if (NT_SUCCESS(st)) {
        raw = b[0] < b[1] ? b[0] : b[1];
        s->socPermille = raw <= 1 ? 0 : ((raw - 1) * 1000 + 126) / 253;
        if (s->socPermille > 1000) s->socPermille = 1000;
        s->ok = TRUE;
    }
    if (NT_SUCCESS(SpmiRead(c, 2, 0x41A0, b, 2)))             /* voltage, 122.07 uV/LSB */
        s->mV = (ULONG)(((ULONGLONG)(b[1] << 8 | b[0]) * 122070) / 1000000);
    if (NT_SUCCESS(SpmiRead(c, 2, 0x41A2, b, 2)))             /* current, 488.281 uA/LSB, + = discharge */
        s->mA = (LONG)(((LONGLONG)(SHORT)(b[1] << 8 | b[0]) * 488281) / 1000000);
    if (NT_SUCCESS(SpmiRead(c, 2, 0x4288, b, 2)))             /* ADC_RR batt temp, degC */
        s->tempDeciC = (LONG)(SHORT)(b[1] << 8 | b[0]) * 10;
    if (NT_SUCCESS(SpmiRead(c, 2, 0x1310, b, 1)))             /* USBIN_INT_RT_STS: plugin bit4 */
        s->online = (b[0] & 0x10) != 0;
    if (NT_SUCCESS(SpmiRead(c, 2, 0x1006, b, 1)))
        s->chgState = b[0] & 7;
    WdfSpinLockRelease(c->lock);
}

/* ---------------- battery class callbacks ---------------- */

static NTSTATUS QueryTag(PVOID ctx, PULONG tag)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    if (c->tag == BATTERY_TAG_INVALID) return STATUS_NO_SUCH_DEVICE;
    *tag = c->tag;
    return STATUS_SUCCESS;
}

static NTSTATUS CopyOut(PVOID buf, ULONG bufLen, PVOID src, ULONG srcLen, PULONG ret)
{
    *ret = srcLen;
    if (bufLen < srcLen) return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(buf, src, srcLen);
    return STATUS_SUCCESS;
}

static NTSTATUS QueryInformation(PVOID ctx, ULONG tag, BATTERY_QUERY_INFORMATION_LEVEL level, LONG atRate,
                                 PVOID buf, ULONG bufLen, PULONG ret)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    BATT_SAMPLE s;
    UNREFERENCED_PARAMETER(atRate);
    *ret = 0;
    if (tag != c->tag) return STATUS_NO_SUCH_DEVICE;
    switch (level) {
    case BatteryInformation: {
        BATTERY_INFORMATION bi;
        RtlZeroMemory(&bi, sizeof(bi));
        bi.Capabilities = BATTERY_SYSTEM_BATTERY;
        RtlCopyMemory(bi.Chemistry, "LION", 4);
        bi.Technology = 1;                       /* rechargeable */
        bi.DesignedCapacity = DESIGN_MWH;
        bi.FullChargedCapacity = DESIGN_MWH;
        bi.DefaultAlert1 = DESIGN_MWH * 7 / 100;
        bi.DefaultAlert2 = DESIGN_MWH * 4 / 100;
        bi.CriticalBias = 0;
        bi.CycleCount = 0;
        return CopyOut(buf, bufLen, &bi, sizeof(bi), ret);
    }
    case BatteryTemperature: {
        ULONG k;                                  /* tenths of a Kelvin */
        Sample(c, &s);
        k = (ULONG)(s.tempDeciC + 2731);
        return CopyOut(buf, bufLen, &k, sizeof(k), ret);
    }
    case BatteryDeviceName:       { static const WCHAR n[] = L"elish Battery";   return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret); }
    case BatteryManufactureName:  { static const WCHAR n[] = L"Xiaomi";         return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret); }
    case BatteryUniqueID:         { static const WCHAR n[] = L"ELISH-PM8150B-FG"; return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret); }
    case BatteryGranularityInformation: {
        BATTERY_REPORTING_SCALE sc = { DESIGN_MWH, DESIGN_MWH / 1000 + 1 };
        return CopyOut(buf, bufLen, &sc, sizeof(sc), ret);
    }
    case BatteryEstimatedTime: {
        ULONG t = BATTERY_UNKNOWN_TIME;
        Sample(c, &s);
        if (s.ok && !s.online && s.mA > 20 && s.mV) {
            /* remaining mWh / discharge mW * 3600 */
            ULONGLONG mWh = (ULONGLONG)s.socPermille * DESIGN_MWH / 1000, mW = (ULONGLONG)s.mA * s.mV / 1000;
            if (mW) t = (ULONG)(mWh * 3600 / mW);
        }
        return CopyOut(buf, bufLen, &t, sizeof(t), ret);
    }
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

static NTSTATUS QueryStatus(PVOID ctx, ULONG tag, PBATTERY_STATUS bs)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    BATT_SAMPLE s;
    if (tag != c->tag) return STATUS_NO_SUCH_DEVICE;
    Sample(c, &s);
    RtlZeroMemory(bs, sizeof(*bs));
    { static ULONG n; if (n++ < 3) LOG("QueryStatus soc=%lu online=%u mA=%ld", s.socPermille, s.online, s.mA); }
    if (!s.ok) {
        bs->Capacity = BATTERY_UNKNOWN_CAPACITY; bs->Voltage = BATTERY_UNKNOWN_VOLTAGE; bs->Rate = BATTERY_UNKNOWN_RATE;
        return STATUS_SUCCESS;
    }
    if (s.online) {
        bs->PowerState = BATTERY_POWER_ON_LINE;
        if (s.chgState <= 4 && s.mA < 0) bs->PowerState |= BATTERY_CHARGING;   /* trickle..taper and current flowing in */
    } else {
        bs->PowerState = BATTERY_DISCHARGING;
    }
    bs->Capacity = (ULONG)((ULONGLONG)s.socPermille * DESIGN_MWH / 1000);
    bs->Voltage  = s.mV ? s.mV : BATTERY_UNKNOWN_VOLTAGE;
    bs->Rate     = (LONG)(-(LONGLONG)s.mA * (LONGLONG)(s.mV ? s.mV : DESIGN_MV) / 1000);   /* mW, + = charging */
    return STATUS_SUCCESS;
}

static NTSTATUS SetStatusNotify(PVOID ctx, ULONG tag, PBATTERY_NOTIFY n)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    UNREFERENCED_PARAMETER(n);
    if (tag != c->tag) return STATUS_NO_SUCH_DEVICE;
    c->notifyArmed = TRUE;    /* the poll timer notifies battc periodically; battc re-checks the thresholds */
    return STATUS_SUCCESS;
}

static NTSTATUS DisableStatusNotify(PVOID ctx)
{
    ((PBATT_CTX)ctx)->notifyArmed = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS SetInformation(PVOID ctx, ULONG tag, BATTERY_SET_INFORMATION_LEVEL level, PVOID buf)
{
    UNREFERENCED_PARAMETER(ctx); UNREFERENCED_PARAMETER(tag); UNREFERENCED_PARAMETER(level); UNREFERENCED_PARAMETER(buf);
    return STATUS_NOT_SUPPORTED;
}

/* ---------------- WDF plumbing ---------------- */

EVT_WDF_DRIVER_DEVICE_ADD BattDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BattPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BattRelease;
EVT_WDF_TIMER BattTimer;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS BattIoctlPre;

static const GUID ElishGuidBattery = { 0x72631e54, 0x78a4, 0x11d0, { 0xbc, 0xf7, 0x00, 0xaa, 0x00, 0xb7, 0xb3, 0x2a } };   /* GUID_DEVICE_BATTERY */
static ULONG DumpInterfaces(PBATT_CTX c)
{
    PWSTR list = NULL, p; NTSTATUS st; ULONG n = 0;
    st = IoGetDeviceInterfaces(&ElishGuidBattery, NULL, 0, &list);
    LOG("GUID_DEVICE_BATTERY interfaces st=%08X, ioctls so far %lu", st, c->ioctls);
    if (NT_SUCCESS(st) && list) {
        for (p = list; *p; p += wcslen(p) + 1) { LOG("  [%lu] %ws", n, p); n++; }
        if (!n) LOG("  (none enabled)");
        ExFreePool(list);
    }
    return n;
}

/* battc registered nothing visible: publish GUID_DEVICE_BATTERY on our PDO ourselves so the power manager opens us */
EVT_WDF_WORKITEM BattIfWork;
VOID BattIfWork(WDFWORKITEM w)
{
    PBATT_CTX c = BattCtx(WdfWorkItemGetParentObject(w));
    UNICODE_STRING link; NTSTATUS st;
    if (DumpInterfaces(c)) return;
    st = IoRegisterDeviceInterface(WdfDeviceWdmGetPhysicalDevice(c->dev), &ElishGuidBattery, NULL, &link);
    LOG("IoRegisterDeviceInterface st=%08X", st);
    if (NT_SUCCESS(st)) {
        st = IoSetDeviceInterfaceState(&link, TRUE);
        LOG("IoSetDeviceInterfaceState %wZ st=%08X", &link, st);
        RtlFreeUnicodeString(&link);
    }
    DumpInterfaces(c);
}

VOID BattTimer(WDFTIMER t)
{
    PBATT_CTX c = BattCtx(WdfTimerGetParentObject(t));
    BATT_SAMPLE s;
    Sample(c, &s);
    UpdateFastCharge(c, &s);
    if (c->classHandle) BatteryClassStatusNotify(c->classHandle);
    if (c->ticks++ == 0 && c->ifWork) WdfWorkItemEnqueue(c->ifWork);   /* ~2 s after start */
}



NTSTATUS BattIoctlPre(WDFDEVICE dev, PIRP irp)
{
    PBATT_CTX c = BattCtx(dev);
    NTSTATUS st;
    if (c->classHandle) {
        c->ioctls++;
        { static ULONG n; if (n++ < 3) LOG("ioctl %08lX", IoGetCurrentIrpStackLocation(irp)->Parameters.DeviceIoControl.IoControlCode); }
        st = BatteryClassIoctl(c->classHandle, irp);
        if (st != STATUS_NOT_SUPPORTED) return st;   /* battc completed it */
    }
    IoSkipCurrentIrpStackLocation(irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(dev, irp);
}

NTSTATUS BattPrepare(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xlat)
{
    PBATT_CTX c = BattCtx(dev);
    BATTERY_MINIPORT_INFO mi;
    BATT_SAMPLE s;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(raw); UNREFERENCED_PARAMETER(xlat);
    if (!c->core) c->core = MapPhys(SPMI_CORE, SPMI_CORE_SZ);
    if (!c->obs)  c->obs  = MapPhys(SPMI_OBS, SPMI_OBS_SZ);
    if (!c->core || !c->obs) { LOG("map failed"); return STATUS_INSUFFICIENT_RESOURCES; }
    c->fastChargeMode = ReadFastChargeReg();
    {
        LONG apChgr = SpmiApid(c, 0x0210), apUsb = SpmiApid(c, 0x0213);
        if (apChgr >= 0 && !c->chnChgr)  c->chnChgr  = MapPhys(SPMI_CHNLS_PA + 0x10000ull * (ULONG)apChgr, SPMI_CHN_SZ);
        if (apUsb >= 0  && !c->chnUsbin) c->chnUsbin = MapPhys(SPMI_CHNLS_PA + 0x10000ull * (ULONG)apUsb, SPMI_CHN_SZ);
    }
    LOG("spmi arb version %08X (kdquick)", RR(c->core, 0));
    Sample(c, &s);
    LOG("ok=%u soc=%lu.%lu%% %lu mV %ld mA %ld.%ld C online=%u chg=%u", s.ok, s.socPermille / 10, s.socPermille % 10,
        s.mV, s.mA, s.tempDeciC / 10, s.tempDeciC % 10, s.online, s.chgState);
    if (!s.ok) LOG("first SOC read failed - starting anyway, later polls will update");
    UpdateFastCharge(c, &s);
    c->tag = 1;
    if (!c->classHandle) {
        RtlZeroMemory(&mi, sizeof(mi));
        mi.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
        mi.MinorVersion = BATTERY_CLASS_MINOR_VERSION;
        mi.Context = c;
        mi.QueryTag = QueryTag;
        mi.QueryInformation = QueryInformation;
        mi.SetInformation = SetInformation;
        mi.QueryStatus = QueryStatus;
        mi.SetStatusNotify = SetStatusNotify;
        mi.DisableStatusNotify = DisableStatusNotify;
        mi.Pdo = WdfDeviceWdmGetPhysicalDevice(dev);
        mi.DeviceName = NULL;
        st = BatteryClassInitializeDevice(&mi, &c->classHandle);
        LOG("BatteryClassInitializeDevice st=%08X", st);
        if (!NT_SUCCESS(st)) { c->classHandle = NULL; return st; }
    }
    DumpInterfaces(c);
    WdfTimerStart(c->timer, WDF_REL_TIMEOUT_IN_MS(2000));
    return STATUS_SUCCESS;
}

NTSTATUS BattRelease(WDFDEVICE dev, WDFCMRESLIST xlat)
{
    PBATT_CTX c = BattCtx(dev);
    UNREFERENCED_PARAMETER(xlat);
    WdfTimerStop(c->timer, TRUE);
    if (c->classHandle) { BatteryClassUnload(c->classHandle); c->classHandle = NULL; }
    if (c->core) { MmUnmapIoSpace(c->core, SPMI_CORE_SZ); c->core = NULL; }
    if (c->obs)      { MmUnmapIoSpace(c->obs, SPMI_OBS_SZ); c->obs = NULL; }
    if (c->chnChgr)  { MmUnmapIoSpace(c->chnChgr, SPMI_CHN_SZ); c->chnChgr = NULL; }
    if (c->chnUsbin) { MmUnmapIoSpace(c->chnUsbin, SPMI_CHN_SZ); c->chnUsbin = NULL; }
    return STATUS_SUCCESS;
}

NTSTATUS BattDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_TIMER_CONFIG tc;
    WDFDEVICE dev;
    PBATT_CTX c;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(drv);

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_BATTERY);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = BattPrepare;
    pnp.EvtDeviceReleaseHardware = BattRelease;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    st = WdfDeviceInitAssignWdmIrpPreprocessCallback(init, BattIoctlPre, IRP_MJ_DEVICE_CONTROL, NULL, 0);   /* no minor-function filter: IOCTL IRPs have minor 0 */
    if (!NT_SUCCESS(st)) return st;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, BATT_CTX);
    st = WdfDeviceCreate(&init, &a, &dev);
    if (!NT_SUCCESS(st)) return st;
    c = BattCtx(dev);
    c->dev = dev;
    c->tag = BATTERY_TAG_INVALID;
    { ULONG k; for (k = 0; k < RTL_NUMBER_OF(c->apidCache); k++) c->apidCache[k] = -1; }

    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfSpinLockCreate(&a, &c->lock);
    if (!NT_SUCCESS(st)) return st;

    WDF_TIMER_CONFIG_INIT_PERIODIC(&tc, BattTimer, POLL_MS);
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;   /* DISPATCH: KMDF rejects periodic passive timers (C00000BB) */
    tc.AutomaticSerialization = FALSE;
    st = WdfTimerCreate(&tc, &a, &c->timer);
    if (NT_SUCCESS(st)) {
        WDF_WORKITEM_CONFIG wc;
        WDF_WORKITEM_CONFIG_INIT(&wc, BattIfWork);
        WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
        st = WdfWorkItemCreate(&wc, &a, &c->ifWork);
    }
    LOG("device add st=%08X", st);
    return st;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, BattDeviceAdd);
    return WdfDriverCreate(drv, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
