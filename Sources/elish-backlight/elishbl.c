/*
 * elishbl.c - KMDF SPB client for the Kinetic KTZ8866 backlight on Xiaomi Pad 5 Pro (elish).
 * Bus: elish i2c11 (\_SB.IC10, QUP1 SE3), 7-bit address 0x11 (from the stock DTB).
 *
 * Supports dynamic brightness control via \\.\ElishBacklight IOCTLs (elish-brightness.ps1),
 * BootLevel / Brightness persistence in Device Parameters, MinLevel/MaxLevel clamping,
 * automatic display on/off tracking via GUID_CONSOLE_DISPLAY_STATE, and PM8150 PON
 * short-press power button backlight toggle + kernel-level Win+L lock screen via VHF.
 */
#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <spb.h>
#include <vhf.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include "elishbl_ioctl.h"

#define BL_VER          3UL
#define KTZ_DEVICE_ID   0x01
#define KTZ_BL_CFG1     0x02
#define KTZ_BL_CFG2     0x03
#define KTZ_BRT_LSB     0x04
#define KTZ_BRT_MSB     0x05
#define KTZ_BL_EN       0x08
#define KTZ_BIAS_CFG1   0x09
#define KTZ_FLAG        0x0F
#define KTZ_MAX_BRT     2047

/* PM8150 PON (power-on@800) via SPMI PMIC Arbiter v5 EE0 observer (read-only) */
#define SPMI_CORE_PA    0x0C440000ull
#define SPMI_CORE_SZ    0x1100u
#define SPMI_OBS_PA     0x0E600000ull
#define SPMI_OBS_SZ     0x10000u
#define ELISH_PPID_PON  0x008u
#define PON_RT_STS_REG  0x10u
#define PON_KPDPWR_BIT  0x01u
#define PWRKEY_POLL_MS  40u
/* f673 (2026-12-21): the power-key level has to be seen this many polls in a row
 * (3 x 40 ms = 120 ms) before it counts, so a single glitchy SPMI read can no longer
 * look like a short press. */
#define PWRKEY_DEBOUNCE 3u

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "elishbl: " fmt "\n", __VA_ARGS__)

/* Standard 8-byte USB HID Boot Keyboard descriptor (for Win+L lock screen injection) */
static const UCHAR g_KbdHidDesc[] = {
    0x05, 0x01, /* Usage Page (Generic Desktop) */
    0x09, 0x06, /* Usage (Keyboard) */
    0xA1, 0x01, /* Collection (Application) */
    0x05, 0x07, /*   Usage Page (Key Codes) */
    0x19, 0xE0, /*   Usage Minimum (224 - Left Control) */
    0x29, 0xE7, /*   Usage Maximum (231 - Right GUI) */
    0x15, 0x00, /*   Logical Minimum (0) */
    0x25, 0x01, /*   Logical Maximum (1) */
    0x75, 0x01, /*   Report Size (1) */
    0x95, 0x08, /*   Report Count (8) */
    0x81, 0x02, /*   Input (Data, Variable, Absolute) - Modifier byte */
    0x95, 0x01, /*   Report Count (1) */
    0x75, 0x08, /*   Report Size (8) */
    0x81, 0x01, /*   Input (Constant) - Reserved byte */
    0x95, 0x06, /*   Report Count (6) */
    0x75, 0x08, /*   Report Size (8) */
    0x15, 0x00, /*   Logical Minimum (0) */
    0x25, 0x65, /*   Logical Maximum (101) */
    0x05, 0x07, /*   Usage Page (Key Codes) */
    0x19, 0x00, /*   Usage Minimum (0) */
    0x29, 0x65, /*   Usage Maximum (101) */
    0x81, 0x00, /*   Input (Data, Array) - Key array */
    0xC0        /* End Collection */
};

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

    /* Power button (PM8150 PON KPDPWR_N_SET) + VHF virtual keyboard */
    PUCHAR spmiCore, spmiObs;
    LONG ponApid;
    WDFTIMER pwrTimer;
    WDFWORKITEM pwrWork;
    WDFQUEUE pwrWaitQueue;
    VHFHANDLE vhf;
    BOOLEAN pwrPressed;
    ULONG pwrPressTicks;
    ULONG pwrCooldownTicks;
    ULONG pwrPressCount;
    /* f673 (2026-12-21): the short-press-power action is OFF by default.  It used to fire
     * on its own: the PMIC's PON power-key status bit is latched and is also cleared by
     * Windows' own PMIC/ACPI path, so every unrelated clear of that bit looked to this
     * driver like a 40 ms "press" and the backlight+Win+L action ran at random times.
     * The action is now behind pwrKeyEnabled (runtime IOCTL) and the level has to be
     * stable for PWRKEY_DEBOUNCE polls before it counts as a press. */
    BOOLEAN pwrKeyEnabled;
    BOOLEAN pwrLastLevel;
    ULONG pwrDebounce;
} DEV_CTX, *PDEV_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEV_CTX, GetCtx)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD KtzDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE KtzPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE KtzRelease;
EVT_WDF_DEVICE_D0_ENTRY KtzD0Entry;
EVT_WDF_DEVICE_D0_EXIT KtzD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL KtzIoDeviceControl;
EVT_WDF_TIMER KtzPwrTimer;
EVT_WDF_WORKITEM KtzPwrWorkItem;

static const GUID KtzGuidDisplayState = { 0x6fe69556, 0x704a, 0x47a0, { 0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47 } };

typedef struct { SPB_TRANSFER_LIST list; SPB_TRANSFER_LIST_ENTRY second; } SEQ2;

static LONG KtzSpmiFindApid(PUCHAR core, USHORT ppid)
{
    ULONG n, v;
    if (!core) return -1;
    for (n = 0; 0x900u + 4u * n < SPMI_CORE_SZ; n++) {
        v = READ_REGISTER_ULONG((volatile ULONG *)(core + 0x900u + 4u * n));
        if (v != 0 && ((v >> 8) & 0xFFFu) == ppid) {
            return (LONG)n;
        }
    }
    return -1;
}

static BOOLEAN KtzSpmiObsRead1(PUCHAR obs, LONG apid, UCHAR reg, UCHAR *val)
{
    ULONG off, st = 0, t;
    if (!obs || apid < 0) return FALSE;
    off = 0x80u * (ULONG)apid;
    WRITE_REGISTER_ULONG((volatile ULONG *)(obs + off + 0x00u), (1u << 27) | ((ULONG)reg << 4));
    for (t = 0; t < 500u; t++) {
        st = READ_REGISTER_ULONG((volatile ULONG *)(obs + off + 0x08u));
        if (st != 0) break;
        KeStallExecutionProcessor(1);
    }
    if (!(st & 1u) || (st & 0xEu)) return FALSE;
    *val = (UCHAR)(READ_REGISTER_ULONG((volatile ULONG *)(obs + off + 0x18u)) & 0xFFu);
    return TRUE;
}

static NTSTATUS KtzInjectWinL(PDEV_CTX c)
{
    UCHAR down[8] = { 0x08u /* Left GUI (Win) */, 0x00u, 0x0Fu /* 'L' */, 0, 0, 0, 0, 0 };
    UCHAR up[8]   = { 0, 0, 0, 0, 0, 0, 0, 0 };
    HID_XFER_PACKET pkt;
    LARGE_INTEGER delay;
    NTSTATUS st;

    if (!c->vhf) return STATUS_DEVICE_NOT_READY;

    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.reportId = 0;
    pkt.reportBuffer = down;
    pkt.reportBufferLen = sizeof(down);
    st = VhfReadReportSubmit(c->vhf, &pkt);
    if (!NT_SUCCESS(st)) return st;

    delay.QuadPart = -200000LL; /* 20 ms */
    KeDelayExecutionThread(KernelMode, FALSE, &delay);

    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.reportId = 0;
    pkt.reportBuffer = up;
    pkt.reportBufferLen = sizeof(up);
    return VhfReadReportSubmit(c->vhf, &pkt);
}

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

static VOID KtzNotifyPwrWaiters(PDEV_CTX c, ULONG action)
{
    WDFREQUEST req;
    if (!c->pwrWaitQueue) return;
    while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(c->pwrWaitQueue, &req))) {
        PULONG out = NULL;
        NTSTATUS st = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID *)&out, NULL);
        if (NT_SUCCESS(st)) {
            *out = action;
            WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, sizeof(ULONG));
        } else {
            WdfRequestComplete(req, st);
        }
    }
}

VOID KtzPwrTimer(WDFTIMER timer)
{
    WDFDEVICE dev = (WDFDEVICE)WdfTimerGetParentObject(timer);
    PDEV_CTX c = GetCtx(dev);
    UCHAR sts = 0;
    BOOLEAN pressed;

    /* f673 (2026-12-21): the action is off unless it was explicitly enabled.  Nothing is
     * even read from the PMIC in that state, so no path can reach the backlight/Win+L
     * action any more. */
    if (!c->pwrKeyEnabled) {
        c->pwrPressed = FALSE;
        c->pwrPressTicks = 0;
        c->pwrDebounce = 0;
        return;
    }
    if (c->ponApid < 0 || !c->spmiObs) return;
    if (!KtzSpmiObsRead1(c->spmiObs, c->ponApid, PON_RT_STS_REG, &sts)) return;

    pressed = ((sts & PON_KPDPWR_BIT) != 0);

    if (c->pwrCooldownTicks > 0) {
        c->pwrCooldownTicks--;
    }

    /* f673: debounce.  The level has to stay the same for PWRKEY_DEBOUNCE polls before it
     * is accepted; a one-off reading (or the latched status bit being cleared by Windows'
     * PMIC path) can therefore never be counted as a press. */
    if (pressed != c->pwrLastLevel) {
        c->pwrLastLevel = pressed;
        c->pwrDebounce = 1;
        if (!pressed) {
            /* the level fell: the press is over */
            c->pwrPressed = FALSE;
            c->pwrPressTicks = 0;
        }
        return;
    }
    if (c->pwrDebounce < PWRKEY_DEBOUNCE) {
        c->pwrDebounce++;
        return;
    }

    if (!c->pwrPressed && pressed) {
        c->pwrPressed = TRUE;
        c->pwrPressTicks = 1;
    } else if (c->pwrPressed && pressed) {
        if (c->pwrPressTicks < 1000u) c->pwrPressTicks++;
    } else if (c->pwrPressed && !pressed) {
        ULONG held = c->pwrPressTicks;
        c->pwrPressed = FALSE;
        c->pwrPressTicks = 0;
        /* Short press: ~120ms..1.2s (ignore >1.2s long press for force shutdown) */
        if (held >= PWRKEY_DEBOUNCE && held <= 30u && c->pwrCooldownTicks == 0u) {
            c->pwrCooldownTicks = 7u; /* ~280ms debounce */
            if (c->pwrWork) WdfWorkItemEnqueue(c->pwrWork);
        }
    }
}

VOID KtzPwrWorkItem(WDFWORKITEM work)
{
    WDFDEVICE dev = (WDFDEVICE)WdfWorkItemGetParentObject(work);
    PDEV_CTX c = GetCtx(dev);
    UCHAR en = 0;
    NTSTATUS st = STATUS_SUCCESS;
    NTSTATUS lockSt = STATUS_SUCCESS;
    ULONG action = 0;
    BOOLEAN isOn;

    if (!c->spb) return;

    WdfWaitLockAcquire(c->ioLock, NULL);
    if (NT_SUCCESS(KtzRead(c, KTZ_BL_EN, &en))) {
        isOn = (!c->blanked) && ((en & 0x40u) != 0);
    } else {
        isOn = !c->blanked;
    }

    if (isOn) {
        if (NT_SUCCESS(KtzRead(c, KTZ_BL_EN, &c->savedEn)) &&
            NT_SUCCESS(KtzRead(c, KTZ_BRT_LSB, &c->savedLsb)) &&
            NT_SUCCESS(KtzRead(c, KTZ_BRT_MSB, &c->savedMsb))) {
            KtzWrite(c, KTZ_BRT_LSB, 0);
            KtzWrite(c, KTZ_BRT_MSB, 0);
            st = KtzWrite(c, KTZ_BL_EN, (UCHAR)(c->savedEn & ~0x40u));
            c->blanked = TRUE;
            action = ELISHBL_PWR_LOCK_OFF;
        }
        c->pwrPressCount++;
        WdfWaitLockRelease(c->ioLock);

        lockSt = KtzInjectWinL(c);
        LOG("pwrkey #%lu -> backlight off st=0x%08X lock(Win+L)=0x%08X", c->pwrPressCount, st, lockSt);
    } else {
        UCHAR restoreEn = (c->savedEn & 0x40u) ? c->savedEn : (UCHAR)(en | 0x40u);
        st = KtzWrite(c, KTZ_BL_EN, restoreEn);
        if (c->savedLsb == 0 && c->savedMsb == 0) {
            ULONG fallback = (c->minLevel > 50u) ? c->minLevel : 400u;
            KtzSetBrightnessLocked(c, fallback);
        } else {
            KtzWrite(c, KTZ_BRT_LSB, c->savedLsb);
            KtzWrite(c, KTZ_BRT_MSB, c->savedMsb);
        }
        c->blanked = FALSE;
        action = ELISHBL_PWR_WAKE_ON;
        c->pwrPressCount++;
        WdfWaitLockRelease(c->ioLock);

        LOG("pwrkey #%lu -> backlight on st=0x%08X", c->pwrPressCount, st);
    }

    if (action != 0) {
        KtzNotifyPwrWaiters(c, action);
    }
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

    if (code == IOCTL_ELISHBL_WAIT_PWRKEY) {
        PULONG out = NULL;
        /* f673 (2026-12-21): the short-press action is off by default, so nothing would
         * ever complete this request.  Fail fast instead of blocking the caller. */
        if (!c->pwrKeyEnabled) {
            WdfRequestComplete(req, STATUS_DEVICE_NOT_READY);
            return;
        }
        st = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID *)&out, NULL);
        if (!NT_SUCCESS(st)) {
            WdfRequestComplete(req, st);
            return;
        }
        st = WdfRequestForwardToIoQueue(req, c->pwrWaitQueue);
        if (!NT_SUCCESS(st)) {
            WdfRequestComplete(req, st);
        }
        return;
    }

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
            out->Reserved = c->pwrPressCount;
            if (c->spb) out->State |= ELISHBL_ST_SPB_OK;
            if (c->dispReg) out->State |= ELISHBL_ST_DISPCTL;
            if (c->blanked) out->State |= ELISHBL_ST_BLANKED;
            if (c->ponApid >= 0 && c->spmiObs) out->State |= ELISHBL_ST_PWRKEY;
            if (c->pwrKeyEnabled) out->State |= ELISHBL_ST_PWRKEY_EN;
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
    /* f673 (2026-12-21): enable / disable the short-press-power action at runtime and
     * expose the raw PMIC PON status so the power-key bits can be mapped for real. */
    case IOCTL_ELISHBL_SET_PWRKEY: {
        PULONG en, prev;
        st = WdfRequestRetrieveInputBuffer(req, sizeof(ULONG), (PVOID *)&en, NULL);
        if (NT_SUCCESS(st)) {
            st = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID *)&prev, NULL);
            if (NT_SUCCESS(st)) {
                BOOLEAN was = c->pwrKeyEnabled;
                c->pwrKeyEnabled = (*en != 0u) ? TRUE : FALSE;
                c->pwrPressed = FALSE;
                c->pwrPressTicks = 0;
                c->pwrDebounce = 0;
                c->pwrLastLevel = FALSE;
                *prev = was ? 1u : 0u;
                info = sizeof(ULONG);
                /* f673: the poll timer follows the feature state (no periodic wakeups
                 * while the action is off). */
                if (c->pwrTimer) {
                    if (c->pwrKeyEnabled) {
                        if (c->ponApid >= 0 && c->spmiObs)
                            WdfTimerStart(c->pwrTimer, WDF_REL_TIMEOUT_IN_MS(PWRKEY_POLL_MS));
                    } else {
                        WdfTimerStop(c->pwrTimer, FALSE);
                    }
                }
                LOG("pwrkey action %s (was %s)",
                    c->pwrKeyEnabled ? "ENABLED" : "disabled", was ? "enabled" : "disabled");
            }
        }
        break;
    }
    case IOCTL_ELISHBL_READ_PON: {
        PULONG valOut;
        st = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID *)&valOut, NULL);
        if (NT_SUCCESS(st)) {
            UCHAR sts = 0;
            if (c->ponApid < 0 || !c->spmiObs) {
                st = STATUS_DEVICE_NOT_READY;
            } else if (!KtzSpmiObsRead1(c->spmiObs, c->ponApid, PON_RT_STS_REG, &sts)) {
                st = STATUS_DEVICE_DATA_ERROR;
            } else {
                *valOut = (ULONG)sts;
                info = sizeof(ULONG);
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
                if (NT_SUCCESS(st)) {
                    c->savedEn = en;
                    c->blanked = (*pwr == 0);
                }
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
    WDF_IO_QUEUE_CONFIG qc; WDF_TIMER_CONFIG tc; WDF_WORKITEM_CONFIG wc;
    PDEV_CTX c; NTSTATUS st;
    DECLARE_CONST_UNICODE_STRING(sym, L"\\DosDevices\\ElishBacklight");
    UNREFERENCED_PARAMETER(drv);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = KtzPrepare;
    pnp.EvtDeviceReleaseHardware = KtzRelease;
    pnp.EvtDeviceD0Entry = KtzD0Entry;
    pnp.EvtDeviceD0Exit = KtzD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, DEV_CTX);
    st = WdfDeviceCreate(&init, &a, &dev);
    if (!NT_SUCCESS(st)) return st;

    c = GetCtx(dev);
    c->minLevel = 50;
    c->maxLevel = KTZ_MAX_BRT;
    c->ponApid = -1;
    /* f673 (2026-12-21): the short-press-power action used to fire on its own, because the
     * PMIC's latched power-key status bit is also cleared by Windows' own PMIC path and every
     * unrelated clear looked like a 40 ms "press".  That is fixed by the debounce below
     * (the level has to stay stable for PWRKEY_DEBOUNCE polls), so the action is enabled by
     * default again - it is the only usable way to turn the panel off on this tablet while
     * S0ix sleep/wake is still broken.  IOCTL_ELISHBL_SET_PWRKEY can switch it off at
     * runtime (not persisted: a reboot brings it back on). */
    c->pwrKeyEnabled = TRUE;

    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfWaitLockCreate(&a, &c->ioLock);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
    qc.EvtIoDeviceControl = KtzIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfIoQueueCreate(dev, &qc, &a, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG_INIT(&qc, WdfIoQueueDispatchManual);
    qc.PowerManaged = WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfIoQueueCreate(dev, &qc, &a, &c->pwrWaitQueue);
    if (!NT_SUCCESS(st)) return st;

    WDF_WORKITEM_CONFIG_INIT(&wc, KtzPwrWorkItem);
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfWorkItemCreate(&wc, &a, &c->pwrWork);
    if (!NT_SUCCESS(st)) return st;

    WDF_TIMER_CONFIG_INIT_PERIODIC(&tc, KtzPwrTimer, PWRKEY_POLL_MS);
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfTimerCreate(&tc, &a, &c->pwrTimer);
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
    PHYSICAL_ADDRESS pa;
    VHF_CONFIG vhfCfg;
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

    if (NT_SUCCESS(st)) {
        pa.QuadPart = (LONGLONG)SPMI_CORE_PA;
        c->spmiCore = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_CORE_SZ, PAGE_READWRITE | PAGE_NOCACHE);
        pa.QuadPart = (LONGLONG)SPMI_OBS_PA;
        c->spmiObs = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_OBS_SZ, PAGE_READWRITE | PAGE_NOCACHE);
        c->ponApid = KtzSpmiFindApid(c->spmiCore, ELISH_PPID_PON);
        LOG("spmi ponApid=%ld", c->ponApid);

        if (!c->vhf) {
            VHF_CONFIG_INIT(&vhfCfg, WdfDeviceWdmGetDeviceObject(dev), sizeof(g_KbdHidDesc), (PUCHAR)g_KbdHidDesc);
            vhfCfg.VendorID = 0x2717;
            vhfCfg.ProductID = 0x8866;
            vhfCfg.VersionNumber = 3;
            NTSTATUS vst = VhfCreate(&vhfCfg, &c->vhf);
            if (NT_SUCCESS(vst)) {
                vst = VhfStart(c->vhf);
            }
            LOG("vhf keyboard init st=0x%08X", vst);
            if (!NT_SUCCESS(vst) && c->vhf) {
                VhfDelete(c->vhf, TRUE);
                c->vhf = NULL;
            }
        }
    }
    return st;
}

NTSTATUS KtzRelease(WDFDEVICE dev, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev); UNREFERENCED_PARAMETER(xl);
    if (c->pwrTimer) WdfTimerStop(c->pwrTimer, TRUE);
    if (c->pwrWork) WdfWorkItemFlush(c->pwrWork);
    if (c->pwrWaitQueue) WdfIoQueuePurgeSynchronously(c->pwrWaitQueue);
    if (c->vhf) { VhfDelete(c->vhf, TRUE); c->vhf = NULL; }
    if (c->dispReg) { PoUnregisterPowerSettingCallback(c->dispReg); c->dispReg = NULL; }
    if (c->spmiCore) { MmUnmapIoSpace(c->spmiCore, SPMI_CORE_SZ); c->spmiCore = NULL; }
    if (c->spmiObs)  { MmUnmapIoSpace(c->spmiObs, SPMI_OBS_SZ); c->spmiObs = NULL; }
    c->ponApid = -1;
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

    /* f673 (2026-12-21): the PMIC poll timer only runs while the short-press action is
     * enabled, so the default (off) costs no periodic wakeups. */
    if (c->ponApid >= 0 && c->spmiObs && c->pwrTimer && c->pwrKeyEnabled) {
        WdfTimerStart(c->pwrTimer, WDF_REL_TIMEOUT_IN_MS(PWRKEY_POLL_MS));
    }
    return STATUS_SUCCESS;
}

NTSTATUS KtzD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE target)
{
    PDEV_CTX c = GetCtx(dev);
    UNREFERENCED_PARAMETER(target);
    if (c->pwrTimer) WdfTimerStop(c->pwrTimer, FALSE);
    return STATUS_SUCCESS;
}
