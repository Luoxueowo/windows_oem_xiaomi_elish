/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Xiaomi Pad 5 Pro (elish) Auto & Manual 5V Type-C OTG VBUS Driver (elish-otg.sys) */

#include <ntddk.h>

#define DEV_NAME    L"\\Device\\ElishOtg"
#define SYM_NAME    L"\\DosDevices\\ElishOtg"

#define IOCTL_ELISH_OTG_STATUS     CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ELISH_OTG_ON         CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ELISH_OTG_OFF        CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ELISH_OTG_AUTO       CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ELISH_OTG_STATUS_EX  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define SPMI_CORE_PA    0x0c440000ULL
#define SPMI_CORE_SZ    0x1100u
#define SPMI_CHNLS_PA   0x0c600000ULL
#define SPMI_CHNLS_SZ   0x2000000u
#define SPMI_OBS_PA     0x0e600000ULL
#define SPMI_OBS_SZ     0x100000u

#define PM8150B_SID         2u
#define REG_CMD_OTG         0x1140u
#define REG_OTG_CFG         0x1153u
#define REG_USBIN_STS       0x1310u
#define REG_TYPEC_SRC_STS   0x1508u
#define REG_TYPEC_MISC_STS  0x150Bu
#define REG_TYPEC_MODE_CFG  0x1544u

#define OTG_EN_BIT          0x01u
#define OTG_EN_SRC_CFG_BIT  0x02u
#define USBIN_SRC_PRESENT   0x10u

/* PM8150B TYPEC_MISC_STATUS_REG (0x150B) */
#define TYPEC_CC_ATTACHED       0x01u
#define TYPEC_DEBOUNCE_DONE     0x08u
#define TYPEC_VBUS_ERROR_STS    0x10u
#define TYPEC_VBUS_DETECT       0x20u
#define TYPEC_SNK_SRC_MODE      0x40u /* 1 = Source (DFP), 0 = Sink (UFP) */

/* PM8150B TYPEC_SRC_STATUS_REG (0x1508) */
#define SRC_RD_RA_VCONN         0x04u
#define SRC_RD_OPEN             0x08u

typedef struct _OTG_STATUS_OUT {
    UCHAR cmd_otg;
    UCHAR usbin_sts;
    UCHAR apid_ok;
    UCHAR reserved;
} OTG_STATUS_OUT;

typedef struct _OTG_STATUS_EX_OUT {
    UCHAR cmd_otg;
    UCHAR usbin_sts;
    UCHAR typec_misc;
    UCHAR typec_src;
    UCHAR apid_ok;
    UCHAR auto_mode;
    UCHAR reserved[2];
} OTG_STATUS_EX_OUT;

static PUCHAR g_core = NULL;
static PUCHAR g_obs  = NULL;
static PUCHAR g_chn  = NULL;
static KSPIN_LOCK g_spmiLock;
static LONG g_apid_11 = -1;
static LONG g_apid_13 = -1;
static LONG g_apid_15 = -1;

static volatile LONG g_autoMode = 1;
static KEVENT g_stopEvent;
static PETHREAD g_threadObj = NULL;

static ULONG rr32(PUCHAR b, ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(b + o)); }
static VOID  rw32(PUCHAR b, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v); }

static LONG spmi_apid(USHORT ppid)
{
    if (ppid == 0x0211u && g_apid_11 >= 0) return g_apid_11;
    if (ppid == 0x0213u && g_apid_13 >= 0) return g_apid_13;
    if (ppid == 0x0215u && g_apid_15 >= 0) return g_apid_15;
    if (!g_core) return -1;
    for (ULONG n = 0; 0x900 + 4 * n < SPMI_CORE_SZ; n++) {
        ULONG v = rr32(g_core, 0x900 + 4 * n);
        if (v && ((v >> 8) & 0xFFFu) == ppid) {
            if (ppid == 0x0211u) g_apid_11 = (LONG)n;
            if (ppid == 0x0213u) g_apid_13 = (LONG)n;
            if (ppid == 0x0215u) g_apid_15 = (LONG)n;
            return (LONG)n;
        }
    }
    return -1;
}

static NTSTATUS spmi_read1(UCHAR sid, USHORT addr, UCHAR *val)
{
    LONG apid = spmi_apid((USHORT)((sid << 8) | (addr >> 8)));
    if (apid < 0 || !g_obs) return STATUS_NOT_FOUND;
    ULONG off = 0x80u * (ULONG)apid;
    rw32(g_obs, off + 0x00, (15u << 27) | ((addr & 0xFFu) << 4));
    ULONG st = 0;
    for (ULONG t = 0; t < 1000; t++) {
        st = rr32(g_obs, off + 0x08);
        if (st) break;
        KeStallExecutionProcessor(1);
    }
    if (!(st & 1u) || (st & 0xEu)) return STATUS_IO_DEVICE_ERROR;
    *val = (UCHAR)(rr32(g_obs, off + 0x18) & 0xFFu);
    return STATUS_SUCCESS;
}

static NTSTATUS spmi_write1(UCHAR sid, USHORT addr, UCHAR val)
{
    LONG apid = spmi_apid((USHORT)((sid << 8) | (addr >> 8)));
    if (apid < 0 || !g_chn) return STATUS_NOT_FOUND;
    ULONG off = 0x10000u * (ULONG)apid;
    rw32(g_chn, off + 0x10, (ULONG)val);
    rw32(g_chn, off + 0x00, (0u << 27) | ((addr & 0xFFu) << 4));
    ULONG st = 0;
    for (ULONG t = 0; t < 1000; t++) {
        st = rr32(g_chn, off + 0x08);
        if (st) break;
        KeStallExecutionProcessor(1);
    }
    if (!(st & 1u) || (st & 0xEu)) return STATUS_IO_DEVICE_ERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS spmi_enable_otg_sw(VOID)
{
    UCHAR cfg = 0;
    NTSTATUS st = spmi_read1(PM8150B_SID, REG_OTG_CFG, &cfg);
    if (NT_SUCCESS(st) && (cfg & OTG_EN_SRC_CFG_BIT)) {
        st = spmi_write1(PM8150B_SID, REG_OTG_CFG, (UCHAR)(cfg & ~OTG_EN_SRC_CFG_BIT));
        if (!NT_SUCCESS(st)) return st;
    }
    return spmi_write1(PM8150B_SID, REG_CMD_OTG, OTG_EN_BIT);
}

static VOID OtgAutoStep(VOID)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&g_spmiLock, &oldIrql);
    if (g_autoMode) {
        UCHAR mode = 0;
        if (NT_SUCCESS(spmi_read1(PM8150B_SID, REG_TYPEC_MODE_CFG, &mode)) && (mode & 0x07u) != 0) {
            spmi_write1(PM8150B_SID, REG_TYPEC_MODE_CFG, (UCHAR)(mode & ~0x07u));
        }

        UCHAR misc = 0, src = 0, usbin = 0, cmd = 0;
        NTSTATUS s1 = spmi_read1(PM8150B_SID, REG_TYPEC_MISC_STS, &misc);
        NTSTATUS s2 = spmi_read1(PM8150B_SID, REG_TYPEC_SRC_STS, &src);
        NTSTATUS s3 = spmi_read1(PM8150B_SID, REG_USBIN_STS, &usbin);
        NTSTATUS s4 = spmi_read1(PM8150B_SID, REG_CMD_OTG, &cmd);
        if (NT_SUCCESS(s1) && NT_SUCCESS(s2) && NT_SUCCESS(s3) && NT_SUCCESS(s4)) {
            BOOLEAN otgOn = ((cmd & OTG_EN_BIT) != 0);
            BOOLEAN extVbus = ((usbin & USBIN_SRC_PRESENT) != 0) ||
                              ((misc & TYPEC_VBUS_ERROR_STS) != 0) ||
                              (!otgOn && ((misc & TYPEC_VBUS_DETECT) != 0));
            BOOLEAN dfpReady = ((misc & TYPEC_CC_ATTACHED) != 0) &&
                               (((misc & TYPEC_SNK_SRC_MODE) != 0) || ((src & (SRC_RD_OPEN | SRC_RD_RA_VCONN)) != 0));

            if (extVbus) {
                if (otgOn) {
                    spmi_write1(PM8150B_SID, REG_CMD_OTG, 0x00u);
                }
            } else if (dfpReady) {
                if (!otgOn) {
                    spmi_enable_otg_sw();
                }
            } else {
                if (otgOn) {
                    spmi_write1(PM8150B_SID, REG_CMD_OTG, 0x00u);
                }
            }
        }
    }
    KeReleaseSpinLock(&g_spmiLock, oldIrql);
}

static VOID OtgAutoThread(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    LARGE_INTEGER interval;
    interval.QuadPart = -500LL * 10000LL; /* 500 ms */

    for (;;) {
        OtgAutoStep();
        NTSTATUS wt = KeWaitForSingleObject(&g_stopEvent, Executive, KernelMode, FALSE, &interval);
        if (wt == STATUS_WAIT_0) {
            break;
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS OtgCreateClose(PDEVICE_OBJECT Dev, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Dev);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS OtgDeviceControl(PDEVICE_OBJECT Dev, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Dev);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG info = 0;

    KIRQL oldIrql;
    KeAcquireSpinLock(&g_spmiLock, &oldIrql);
    if (code == IOCTL_ELISH_OTG_STATUS) {
        if (sp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(OTG_STATUS_OUT)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            OTG_STATUS_OUT *out = (OTG_STATUS_OUT *)Irp->AssociatedIrp.SystemBuffer;
            RtlZeroMemory(out, sizeof(*out));
            NTSTATUS s1 = spmi_read1(PM8150B_SID, REG_CMD_OTG, &out->cmd_otg);
            NTSTATUS s2 = spmi_read1(PM8150B_SID, REG_USBIN_STS, &out->usbin_sts);
            out->apid_ok = (NT_SUCCESS(s1) && NT_SUCCESS(s2)) ? 1 : 0;
            out->reserved = (UCHAR)(g_autoMode ? 1 : 0);
            st = (NT_SUCCESS(s1) && NT_SUCCESS(s2)) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
            info = sizeof(*out);
        }
    } else if (code == IOCTL_ELISH_OTG_STATUS_EX) {
        if (sp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(OTG_STATUS_EX_OUT)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            OTG_STATUS_EX_OUT *out = (OTG_STATUS_EX_OUT *)Irp->AssociatedIrp.SystemBuffer;
            RtlZeroMemory(out, sizeof(*out));
            NTSTATUS s1 = spmi_read1(PM8150B_SID, REG_CMD_OTG, &out->cmd_otg);
            NTSTATUS s2 = spmi_read1(PM8150B_SID, REG_USBIN_STS, &out->usbin_sts);
            NTSTATUS s3 = spmi_read1(PM8150B_SID, REG_TYPEC_MISC_STS, &out->typec_misc);
            NTSTATUS s4 = spmi_read1(PM8150B_SID, REG_TYPEC_SRC_STS, &out->typec_src);
            out->apid_ok = (NT_SUCCESS(s1) && NT_SUCCESS(s2) && NT_SUCCESS(s3) && NT_SUCCESS(s4)) ? 1 : 0;
            out->auto_mode = (UCHAR)(g_autoMode ? 1 : 0);
            st = out->apid_ok ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
            info = sizeof(*out);
        }
    } else if (code == IOCTL_ELISH_OTG_ON) {
        UCHAR usbin = 0, misc = 0, cmd = 0;
        st = spmi_read1(PM8150B_SID, REG_USBIN_STS, &usbin);
        if (NT_SUCCESS(st)) {
            spmi_read1(PM8150B_SID, REG_TYPEC_MISC_STS, &misc);
            spmi_read1(PM8150B_SID, REG_CMD_OTG, &cmd);
            BOOLEAN otgOn = ((cmd & OTG_EN_BIT) != 0);
            if ((usbin & USBIN_SRC_PRESENT) || (!otgOn && (misc & TYPEC_VBUS_DETECT))) {
                st = STATUS_DEVICE_BUSY;
            } else {
                InterlockedExchange(&g_autoMode, 0);
                st = spmi_enable_otg_sw();
            }
        }
    } else if (code == IOCTL_ELISH_OTG_OFF) {
        InterlockedExchange(&g_autoMode, 0);
        st = spmi_write1(PM8150B_SID, REG_CMD_OTG, 0x00u);
    } else if (code == IOCTL_ELISH_OTG_AUTO) {
        if (sp->Parameters.DeviceIoControl.InputBufferLength < 1) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            UCHAR en = *((UCHAR *)Irp->AssociatedIrp.SystemBuffer);
            InterlockedExchange(&g_autoMode, en ? 1 : 0);
            st = STATUS_SUCCESS;
        }
    }
    KeReleaseSpinLock(&g_spmiLock, oldIrql);

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static VOID OtgUnload(PDRIVER_OBJECT DriverObject)
{
    KeSetEvent(&g_stopEvent, 0, FALSE);
    if (g_threadObj) {
        KeWaitForSingleObject(g_threadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_threadObj);
        g_threadObj = NULL;
    }

    UNICODE_STRING sym;
    RtlInitUnicodeString(&sym, SYM_NAME);
    IoDeleteSymbolicLink(&sym);
    if (DriverObject->DeviceObject) IoDeleteDevice(DriverObject->DeviceObject);
    if (g_core) { MmUnmapIoSpace(g_core, SPMI_CORE_SZ); g_core = NULL; }
    if (g_obs)  { MmUnmapIoSpace(g_obs,  SPMI_OBS_SZ);  g_obs  = NULL; }
    if (g_chn)  { MmUnmapIoSpace(g_chn,  SPMI_CHNLS_SZ); g_chn = NULL; }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    UNREFERENCED_PARAMETER(RegistryPath);
    KeInitializeSpinLock(&g_spmiLock);
    KeInitializeEvent(&g_stopEvent, NotificationEvent, FALSE);

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)SPMI_CORE_PA;  g_core = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_CORE_SZ,  PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)SPMI_OBS_PA;   g_obs  = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_OBS_SZ,   PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)SPMI_CHNLS_PA; g_chn  = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_CHNLS_SZ, PAGE_READWRITE | PAGE_NOCACHE);
    if (!g_core || !g_obs || !g_chn) {
        OtgUnload(DriverObject);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    UNICODE_STRING devName, symName;
    RtlInitUnicodeString(&devName, DEV_NAME);
    RtlInitUnicodeString(&symName, SYM_NAME);
    PDEVICE_OBJECT dev = NULL;
    NTSTATUS st = IoCreateDevice(DriverObject, 0, &devName, FILE_DEVICE_UNKNOWN, 0, FALSE, &dev);
    if (!NT_SUCCESS(st)) { OtgUnload(DriverObject); return st; }

    st = IoCreateSymbolicLink(&symName, &devName);
    if (!NT_SUCCESS(st)) { OtgUnload(DriverObject); return st; }

    HANDLE hThread = NULL;
    st = PsCreateSystemThread(&hThread, THREAD_ALL_ACCESS, NULL, NULL, NULL, OtgAutoThread, NULL);
    if (NT_SUCCESS(st)) {
        ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&g_threadObj, NULL);
        ZwClose(hThread);
    }

    DriverObject->MajorFunction[IRP_MJ_CREATE] = OtgCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]  = OtgCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = OtgDeviceControl;
    DriverObject->DriverUnload = OtgUnload;
    return STATUS_SUCCESS;
}
