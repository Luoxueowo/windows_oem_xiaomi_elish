/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Xiaomi Pad 5 Pro (elish) PM8150 RTC Kernel Time Sync Driver (elish-rtc.sys) */

#include <ntddk.h>

NTSYSAPI NTSTATUS NTAPI ZwSetSystemTime(
    _In_ PLARGE_INTEGER SystemTime,
    _Out_opt_ PLARGE_INTEGER PreviousTime
);

#define DEV_NAME            L"\\Device\\ElishRtc"

#define SPMI_CORE_PA        0x0c440000ULL
#define SPMI_CORE_SZ        0x1100u
#define SPMI_OBS_PA         0x0e600000ULL
#define SPMI_OBS_SZ         0x100000u

#define PM8150_SID          0u
#define PM8150_RTC_PPID     0x0060u
#define REG_RTC_CTRL        0x6046u
#define REG_RTC_READ        0x6048u

#define UNIX_EPOCH_DIFF     11644473600LL
#define MIN_VALID_UNIX_SEC  1704067200LL /* 2024-01-01 00:00:00 UTC */

static PUCHAR g_core = NULL;
static PUCHAR g_obs  = NULL;
static KSPIN_LOCK g_spmiLock;
static LONG g_apid_rtc = -1;

static UNICODE_STRING g_paramsPath = { 0, 0, NULL };
static PVOID g_cbObj = NULL;
static PVOID g_cbReg = NULL;
static PIO_WORKITEM g_workItem = NULL;
static volatile LONG g_workPending = 0;
static volatile LONG g_isSettingTime = 0;

static BOOLEAN g_hasOffset = FALSE;
static LONGLONG g_savedOffset = 0;

static ULONG rr32(PUCHAR b, ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(b + o)); }
static VOID  rw32(PUCHAR b, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v); }

static LONG spmi_apid_rtc(VOID)
{
    if (g_apid_rtc >= 0) return g_apid_rtc;
    if (!g_core) return -1;
    for (ULONG n = 0; 0x900 + 4 * n < SPMI_CORE_SZ; n++) {
        ULONG v = rr32(g_core, 0x900 + 4 * n);
        if (v && ((v >> 8) & 0xFFFu) == PM8150_RTC_PPID) {
            g_apid_rtc = (LONG)n;
            return (LONG)n;
        }
    }
    return -1;
}

static NTSTATUS spmi_read1(USHORT addr, UCHAR *val)
{
    LONG apid = spmi_apid_rtc();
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

static NTSTATUS read_pm8150_rtc(ULONG *seconds)
{
    KIRQL oldIrql;
    NTSTATUS st;
    UCHAR ctrl = 0, b[4] = {0}, again = 0;

    KeAcquireSpinLock(&g_spmiLock, &oldIrql);
    st = spmi_read1(REG_RTC_CTRL, &ctrl);
    if (NT_SUCCESS(st)) {
        if ((ctrl & 0x80u) == 0) {
            st = STATUS_DEVICE_NOT_READY;
        } else {
            for (ULONG i = 0; i < 4; i++) {
                st = spmi_read1((USHORT)(REG_RTC_READ + i), &b[i]);
                if (!NT_SUCCESS(st)) break;
            }
            if (NT_SUCCESS(st)) {
                st = spmi_read1(REG_RTC_READ, &again);
                if (NT_SUCCESS(st) && again < b[0]) {
                    for (ULONG i = 0; i < 4; i++) {
                        st = spmi_read1((USHORT)(REG_RTC_READ + i), &b[i]);
                        if (!NT_SUCCESS(st)) break;
                    }
                }
            }
        }
    }
    KeReleaseSpinLock(&g_spmiLock, oldIrql);

    if (NT_SUCCESS(st)) {
        *seconds = (ULONG)b[0] | ((ULONG)b[1] << 8) | ((ULONG)b[2] << 16) | ((ULONG)b[3] << 24);
    }
    return st;
}

static NTSTATUS reg_load_offset(LONGLONG *outOffset)
{
    if (!g_paramsPath.Buffer) return STATUS_INVALID_PARAMETER;

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &g_paramsPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    HANDLE hKey = NULL;
    NTSTATUS st = ZwOpenKey(&hKey, KEY_READ, &oa);
    if (!NT_SUCCESS(st)) return st;

    UNICODE_STRING valName;
    RtlInitUnicodeString(&valName, L"RtcOffset");

    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(LONGLONG)];
    ULONG retLen = 0;
    st = ZwQueryValueKey(hKey, &valName, KeyValuePartialInformation, buf, sizeof(buf), &retLen);
    ZwClose(hKey);

    if (NT_SUCCESS(st)) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_QWORD && info->DataLength == sizeof(LONGLONG)) {
            RtlCopyMemory(outOffset, info->Data, sizeof(LONGLONG));
            return STATUS_SUCCESS;
        }
        return STATUS_OBJECT_TYPE_MISMATCH;
    }
    return st;
}

static NTSTATUS reg_save_offset(LONGLONG offset)
{
    if (!g_paramsPath.Buffer) return STATUS_INVALID_PARAMETER;

    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &g_paramsPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    HANDLE hKey = NULL;
    NTSTATUS st = ZwCreateKey(&hKey, KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
    if (!NT_SUCCESS(st)) return st;

    UNICODE_STRING valName;
    RtlInitUnicodeString(&valName, L"RtcOffset");
    st = ZwSetValueKey(hKey, &valName, 0, REG_QWORD, &offset, sizeof(offset));
    ZwClose(hKey);
    return st;
}

static VOID learn_and_save_offset(VOID)
{
    LARGE_INTEGER nowFt;
    KeQuerySystemTime(&nowFt);
    LONGLONG nowUnix = (nowFt.QuadPart / 10000000LL) - UNIX_EPOCH_DIFF;
    if (nowUnix < MIN_VALID_UNIX_SEC) {
        return;
    }

    ULONG pmicSec = 0;
    if (!NT_SUCCESS(read_pm8150_rtc(&pmicSec))) {
        return;
    }

    LONGLONG newOffset = nowUnix - (LONGLONG)pmicSec;
    LONGLONG diff = newOffset - g_savedOffset;
    if (diff < 0) diff = -diff;

    if (!g_hasOffset || diff > 2) {
        if (NT_SUCCESS(reg_save_offset(newOffset))) {
            g_savedOffset = newOffset;
            g_hasOffset = TRUE;
        }
    }
}

static VOID RtcLearnWorkRoutine(PDEVICE_OBJECT DeviceObject, PVOID Context)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Context);
    learn_and_save_offset();
    InterlockedExchange(&g_workPending, 0);
}

static VOID SetSystemTimeCallback(PVOID CallbackContext, PVOID Argument1, PVOID Argument2)
{
    UNREFERENCED_PARAMETER(CallbackContext);
    UNREFERENCED_PARAMETER(Argument1);
    UNREFERENCED_PARAMETER(Argument2);

    if (InterlockedCompareExchange(&g_isSettingTime, 0, 0) != 0) {
        return;
    }
    if (g_workItem && InterlockedCompareExchange(&g_workPending, 1, 0) == 0) {
        IoQueueWorkItem(g_workItem, RtcLearnWorkRoutine, DelayedWorkQueue, NULL);
    }
}

static NTSTATUS RtcShutdown(PDEVICE_OBJECT Dev, PIRP Irp)
{
    UNREFERENCED_PARAMETER(Dev);
    learn_and_save_offset();
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static VOID RtcUnload(PDRIVER_OBJECT DriverObject)
{
    if (DriverObject->DeviceObject) {
        IoUnregisterShutdownNotification(DriverObject->DeviceObject);
    }
    if (g_cbReg) {
        ExUnregisterCallback(g_cbReg);
        g_cbReg = NULL;
    }
    if (g_cbObj) {
        ObDereferenceObject(g_cbObj);
        g_cbObj = NULL;
    }
    while (InterlockedCompareExchange(&g_workPending, 0, 0) != 0) {
        LARGE_INTEGER delay;
        delay.QuadPart = -10LL * 10000LL;
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    if (g_workItem) {
        IoFreeWorkItem(g_workItem);
        g_workItem = NULL;
    }
    if (DriverObject->DeviceObject) {
        IoDeleteDevice(DriverObject->DeviceObject);
    }
    if (g_paramsPath.Buffer) {
        ExFreePoolWithTag(g_paramsPath.Buffer, 'ctRE');
        g_paramsPath.Buffer = NULL;
    }
    if (g_core) { MmUnmapIoSpace(g_core, SPMI_CORE_SZ); g_core = NULL; }
    if (g_obs)  { MmUnmapIoSpace(g_obs,  SPMI_OBS_SZ);  g_obs  = NULL; }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    KeInitializeSpinLock(&g_spmiLock);

    if (RegistryPath && RegistryPath->Length > 0) {
        static const WCHAR suffix[] = L"\\Parameters";
        USHORT maxLen = RegistryPath->Length + sizeof(suffix);
        g_paramsPath.Buffer = (PWCH)ExAllocatePool2(POOL_FLAG_NON_PAGED, maxLen, 'ctRE');
        if (g_paramsPath.Buffer) {
            g_paramsPath.Length = 0;
            g_paramsPath.MaximumLength = maxLen;
            RtlCopyUnicodeString(&g_paramsPath, RegistryPath);
            RtlAppendUnicodeToString(&g_paramsPath, suffix);
        }
    }

    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)SPMI_CORE_PA; g_core = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_CORE_SZ, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)SPMI_OBS_PA;  g_obs  = (PUCHAR)MmMapIoSpaceEx(pa, SPMI_OBS_SZ,  PAGE_READWRITE | PAGE_NOCACHE);
    if (!g_core || !g_obs) {
        RtcUnload(DriverObject);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Apply saved PM8150 RTC offset on boot */
    ULONG pmicSec = 0;
    if (NT_SUCCESS(reg_load_offset(&g_savedOffset))) {
        g_hasOffset = TRUE;
        if (NT_SUCCESS(read_pm8150_rtc(&pmicSec))) {
            LONGLONG targetUnix = (LONGLONG)pmicSec + g_savedOffset;
            if (targetUnix >= MIN_VALID_UNIX_SEC) {
                LARGE_INTEGER targetFt;
                targetFt.QuadPart = (targetUnix + UNIX_EPOCH_DIFF) * 10000000LL;
                InterlockedExchange(&g_isSettingTime, 1);
                ZwSetSystemTime(&targetFt, NULL);
                InterlockedExchange(&g_isSettingTime, 0);
            }
        }
    }

    UNICODE_STRING devName;
    RtlInitUnicodeString(&devName, DEV_NAME);
    PDEVICE_OBJECT dev = NULL;
    NTSTATUS st = IoCreateDevice(DriverObject, 0, &devName, FILE_DEVICE_UNKNOWN, 0, FALSE, &dev);
    if (!NT_SUCCESS(st)) {
        RtcUnload(DriverObject);
        return st;
    }

    g_workItem = IoAllocateWorkItem(dev);
    IoRegisterShutdownNotification(dev);

    UNICODE_STRING cbName;
    OBJECT_ATTRIBUTES oa;
    RtlInitUnicodeString(&cbName, L"\\Callback\\SetSystemTime");
    InitializeObjectAttributes(&oa, &cbName, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(ExCreateCallback(&g_cbObj, &oa, FALSE, TRUE))) {
        g_cbReg = ExRegisterCallback(g_cbObj, SetSystemTimeCallback, NULL);
    }

    DriverObject->MajorFunction[IRP_MJ_SHUTDOWN] = RtcShutdown;
    DriverObject->DriverUnload = RtcUnload;
    return STATUS_SUCCESS;
}
