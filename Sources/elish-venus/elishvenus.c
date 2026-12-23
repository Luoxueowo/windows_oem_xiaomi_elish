/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * elishvenus.c - Venus (IRIS2 / HFI v6xx) hardware video decoder driver for the
 * Xiaomi Pad 5 Pro (elish, SM8250-AC).
 *
 * Ported from the dby-gpu-v2 reference implementation (others/dby-gpu-v2/venus),
 * with the firmware moved to the project's own location
 * (System32\drivers\elish-gpu\venus.*) and the service/driver naming aligned to
 * the other elish drivers.  The user-mode side is the QcomIris compatible
 * \Device\QcomIris contract (win_iris_ioctl.h), so the D3D11VA decoder in the
 * elish DXVK UMD can talk to it unchanged.
 *
 * The Venus IP is a separate power domain with its own firmware, its own SMMU
 * stage-2 programming and its own HFI queues, which is why it is a separate driver
 * instead of part of elishrgpu (the display driver must stay untouched).
 */
#include "venus_priv.h"

/* External ARM64 SMC helper from kmd/hw_a650/smc.asm */
extern VOID ElishSmc(ULONG64 *regs);

/* Yielding / Standard SMC64 SIP call (exact match to kmd/hw_a650/gpu_cp.c) */
#define SCM_SIP_STD(svc, cmd)   (0x42000000ull | (((ULONG64)(svc) & 0xFFull) << 8) | ((ULONG64)(cmd) & 0xFFull))

#define SMMU_sCR0               0x000u
#define SMMU_SIDR0              0x020u
#define SMMU_SIDR1              0x024u
#define SMMU_SMR(n)             (0x800u + (n) * 4u)
#define SMMU_S2CR(n)            (0xC00u + (n) * 4u)
#define SMMU_SMR_VALID          (1u << 31)
#define SMMU_S2CR_TYPE_TRANS    (0u << 16)
#define SMMU_S2CR_TYPE_BYPASS   (1u << 16) /* ARM SMMUv2: 0=TRANS, 1=BYPASS, 2=FAULT */
#define SMMU_CBAR_S1_S2_BYPASS  (1u << 16) /* Stage-1 trans (M=0 -> bypass), Stage-2 bypass */

typedef struct _ELF32_PHDR {
    ULONG Type;
    ULONG Offset;
    ULONG Vaddr;
    ULONG Paddr;
    ULONG Filesz;
    ULONG Memsz;
    ULONG Flags;
    ULONG Align;
} ELF32_PHDR;

static PDEVICE_OBJECT g_devObj = NULL;
WIN_IRIS_INFO         g_info;
static volatile UCHAR *g_gcc = NULL;
static volatile UCHAR *g_videocc = NULL;
volatile UCHAR        *g_venus = NULL;
static volatile UCHAR *g_smmu = NULL;
static PVOID           g_fwMd = NULL;
static ULONG           g_fwMdSize = 0;
static PVOID           g_fwRegion = NULL;
static ULONG           g_fwRegionSize = 0;
static BOOLEAN         g_fwRegionIsMmio = FALSE;
static BOOLEAN         g_pasBooted = FALSE;
static PVOID           g_hfiAlloc = NULL;
static ULONG           g_hfiAllocSize = 0;
static PVOID           g_hfiMem = NULL;
static ULONG           g_hfiMemSize = 0;
static ULONG64         g_hfiMemPa = 0;
static ULONG           g_sfrOffset = 0;
static HANDLE          g_logFile = NULL;
static ULONG           g_logOffset = 0;
UCHAR                  g_hfiRxBuf[16384];

static __forceinline ULONG RegRd(volatile UCHAR *b, ULONG o)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(b + o));
}

static __forceinline VOID RegWr(volatile UCHAR *b, ULONG o, ULONG v)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v);
}

VOID VenusAckIrq(VOID)
{
    ULONG intr = RegRd(g_venus, WRAPPER_INTR_STATUS);
    if (intr != 0) {
        g_info.irq_count++;
        RegWr(g_venus, CPU_CS_A2HSOFTINTCLR, 1u);
        RegWr(g_venus, WRAPPER_INTR_CLEAR, intr);
    }
}

typedef struct _HFI_QUEUE_TABLE_HEADER {
    ULONG version;
    ULONG size;
    ULONG qhdr0_offset;
    ULONG qhdr_size;
    ULONG num_q;
    ULONG num_active_q;
} HFI_QUEUE_TABLE_HEADER;

typedef struct _HFI_QUEUE_HEADER {
    ULONG status;
    ULONG start_addr;
    ULONG type;
    ULONG q_size;
    ULONG pkt_size;
    ULONG pkt_drop_cnt;
    ULONG rx_wm;
    ULONG tx_wm;
    ULONG rx_req;
    ULONG tx_req;
    ULONG rx_irq_status;
    ULONG tx_irq_status;
    ULONG read_idx;
    ULONG write_idx;
} HFI_QUEUE_HEADER;

typedef struct _HFI_SFR_HEADER {
    ULONG buf_size;
    CHAR  data[1];
} HFI_SFR_HEADER;

typedef struct _HFI_SYS_INIT_PKT {
    HFI_PKT_HDR hdr;
    ULONG       arch_type;
} HFI_SYS_INIT_PKT;

typedef struct _HFI_SYS_GET_PROPERTY_PKT {
    HFI_PKT_HDR hdr;
    ULONG       num_properties;
    ULONG       data[1];
} HFI_SYS_GET_PROPERTY_PKT;

C_ASSERT(sizeof(HFI_QUEUE_TABLE_HEADER) == 24);
C_ASSERT(sizeof(HFI_QUEUE_HEADER) == 56);

#define HFI_TABLE_SIZE \
    ((ULONG)(sizeof(HFI_QUEUE_TABLE_HEADER) + HFI_IFACEQ_NUM * sizeof(HFI_QUEUE_HEADER)))

static volatile HFI_QUEUE_HEADER *HfiGetQhdr(ULONG idx)
{
    return (volatile HFI_QUEUE_HEADER *)((UCHAR *)g_hfiMem + sizeof(HFI_QUEUE_TABLE_HEADER) +
                                         idx * sizeof(HFI_QUEUE_HEADER));
}

static UCHAR *HfiGetQBuf(ULONG idx)
{
    return (UCHAR *)g_hfiMem + HFI_TABLE_SIZE + idx * HFI_IFACEQ_QUEUE_SIZE;
}

static BOOLEAN VenusInitHfiQueues(VOID)
{
    PHYSICAL_ADDRESS low, high, boundary, pa;
    ULONG alignedQueueSize, alignOff, i;
    ULONG64 rawPa, alignedPa;
    volatile HFI_QUEUE_TABLE_HEADER *tbl;
    volatile HFI_SFR_HEADER *sfr;

    alignedQueueSize = (HFI_TABLE_SIZE + HFI_IFACEQ_NUM * HFI_IFACEQ_QUEUE_SIZE + 0xFFFu) & ~0xFFFu;
    g_sfrOffset = alignedQueueSize;
    g_hfiMemSize = 0x100000u; /* SHARED_QSIZE must be 1 MB aligned */
    g_hfiAllocSize = 0x200000u; /* 2 MB so we can align base up to 1 MB boundary */

    low.QuadPart = 0x8C000000ull; /* Clean non-secure DRAM above cp_size (0x25800000) */
    high.QuadPart = 0x9BFFFFFFull; /* Strictly below SM8250 Venus dma_mask (0xD9000000) */
    boundary.QuadPart = 0;
    g_hfiAlloc = MmAllocateContiguousMemorySpecifyCache(g_hfiAllocSize, low, high, boundary, MmNonCached);
    if (g_hfiAlloc == NULL) {
        VLog("[hfi] alloc shared queues (%u bytes) failed\r\n", g_hfiAllocSize);
        return FALSE;
    }

    RtlZeroMemory(g_hfiAlloc, g_hfiAllocSize);
    pa = MmGetPhysicalAddress(g_hfiAlloc);
    rawPa = (ULONG64)pa.QuadPart;
    alignedPa = (rawPa + 0xFFFFFull) & ~0xFFFFFull;
    alignOff = (ULONG)(alignedPa - rawPa);
    g_hfiMem = (UCHAR *)g_hfiAlloc + alignOff;
    g_hfiMemPa = alignedPa;

    tbl = (volatile HFI_QUEUE_TABLE_HEADER *)g_hfiMem;
    tbl->version = 0;
    tbl->size = HFI_TABLE_SIZE;
    tbl->qhdr0_offset = sizeof(HFI_QUEUE_TABLE_HEADER);
    tbl->qhdr_size = sizeof(HFI_QUEUE_HEADER);
    tbl->num_q = HFI_IFACEQ_NUM;
    tbl->num_active_q = HFI_IFACEQ_NUM;

    for (i = 0; i < HFI_IFACEQ_NUM; i++) {
        volatile HFI_QUEUE_HEADER *qh = HfiGetQhdr(i);
        ULONG qOff = HFI_TABLE_SIZE + i * HFI_IFACEQ_QUEUE_SIZE;
        qh->status = 1u;
        qh->start_addr = (ULONG)(g_hfiMemPa + qOff);
        qh->type = HFI_IFACEQ_DFLT_QHDR | i;
        qh->q_size = HFI_IFACEQ_QUEUE_SIZE / 4u;
        qh->pkt_size = 0;
        qh->pkt_drop_cnt = 0;
        qh->rx_wm = 1u;
        qh->tx_wm = 1u;
        qh->rx_req = (i == HFI_IFACEQ_DBG_IDX) ? 0u : 1u;
        qh->tx_req = 0u;
        qh->rx_irq_status = 0u;
        qh->tx_irq_status = 0u;
        qh->read_idx = 0u;
        qh->write_idx = 0u;
    }

    sfr = (volatile HFI_SFR_HEADER *)((UCHAR *)g_hfiMem + g_sfrOffset);
    sfr->buf_size = HFI_SFR_SIZE;

    KeMemoryBarrier();
    VLog("[hfi] shared queues pa=0x%llX size=0x%X sfrPa=0x%llX\r\n",
         g_hfiMemPa, g_hfiMemSize, g_hfiMemPa + g_sfrOffset);
    return TRUE;
}

BOOLEAN HfiWriteCmd(const VOID *pkt, ULONG pktBytes)
{
    volatile HFI_QUEUE_HEADER *qh = HfiGetQhdr(HFI_IFACEQ_CMD_IDX);
    UCHAR *qbuf = HfiGetQBuf(HFI_IFACEQ_CMD_IDX);
    ULONG words = pktBytes >> 2;
    ULONG rd, wr, qsz, empty, newWr;

    if (words == 0 || (pktBytes & 3u) != 0) {
        return FALSE;
    }

    KeMemoryBarrier();
    rd = qh->read_idx;
    wr = qh->write_idx;
    qsz = qh->q_size;
    empty = (wr >= rd) ? (qsz - (wr - rd)) : (rd - wr);
    if (empty <= words) {
        qh->tx_req = 1u;
        return FALSE;
    }
    qh->tx_req = 0u;

    newWr = wr + words;
    if (newWr < qsz) {
        RtlCopyMemory(qbuf + (wr << 2), pkt, words << 2);
    } else {
        ULONG firstWords = qsz - wr;
        newWr -= qsz;
        RtlCopyMemory(qbuf + (wr << 2), pkt, firstWords << 2);
        if (newWr > 0) {
            RtlCopyMemory(qbuf, (const UCHAR *)pkt + (firstWords << 2), newWr << 2);
        }
    }

    KeMemoryBarrier();
    qh->write_idx = newWr;
    KeMemoryBarrier();

    RegWr(g_venus, CPU_IC_SOFTINT_V6, 1u);
    return TRUE;
}

BOOLEAN HfiReadQueue(ULONG qIdx, UCHAR *outBuf, ULONG maxBytes, ULONG *outBytes)
{
    volatile HFI_QUEUE_HEADER *qh = HfiGetQhdr(qIdx);
    UCHAR *qbuf = HfiGetQBuf(qIdx);
    ULONG rd, wr, qsz, pktBytes, words, newRd;
    ULONG rxReq = (qIdx == HFI_IFACEQ_MSG_IDX) ? 1u : 0u;

    KeMemoryBarrier();
    rd = qh->read_idx;
    wr = qh->write_idx;
    qsz = qh->q_size;
    if (rd == wr) {
        qh->rx_req = rxReq;
        return FALSE;
    }

    pktBytes = *(volatile ULONG *)(qbuf + (rd << 2));
    words = pktBytes >> 2;
    if (words == 0 || pktBytes > maxBytes || rd >= qsz) {
        VLog("[hfi] q%u bad pkt size=%u rd=%u wr=%u\r\n", qIdx, pktBytes, rd, wr);
        qh->read_idx = wr;
        qh->rx_req = rxReq;
        return FALSE;
    }

    newRd = rd + words;
    if (newRd < qsz) {
        RtlCopyMemory(outBuf, qbuf + (rd << 2), words << 2);
    } else {
        ULONG firstWords = qsz - rd;
        newRd -= qsz;
        RtlCopyMemory(outBuf, qbuf + (rd << 2), firstWords << 2);
        if (newRd > 0) {
            RtlCopyMemory(outBuf + (firstWords << 2), qbuf, newRd << 2);
        }
    }

    KeMemoryBarrier();
    qh->read_idx = newRd;
    qh->rx_req = (newRd != qh->write_idx) ? 0u : rxReq;
    KeMemoryBarrier();

    if (qh->tx_req == 1u) {
        RegWr(g_venus, CPU_IC_SOFTINT_V6, 1u);
    }
    *outBytes = pktBytes;
    return TRUE;
}

VOID HfiDumpSfr(VOID)
{
    volatile HFI_SFR_HEADER *sfr = (volatile HFI_SFR_HEADER *)((UCHAR *)g_hfiMem + g_sfrOffset);
    CHAR msg[240];
    ULONG i;

    if (!g_hfiMem) {
        return;
    }
    KeMemoryBarrier();
    for (i = 0; i < sizeof(msg) - 1 && i < HFI_SFR_SIZE - 4; i++) {
        CHAR c = sfr->data[i];
        if (c == '\0') break;
        msg[i] = (c >= 0x20 && c < 0x7F) ? c : '.';
    }
    msg[i] = '\0';
    if (i > 0) {
        VLog("[hfi] SFR: \"%s\"\r\n", msg);
    }
}

static BOOLEAN VenusHfiSysInit(VOID)
{
    HFI_SYS_INIT_PKT initPkt;
    HFI_SYS_GET_PROPERTY_PKT propPkt;
    UCHAR *rxBuf = g_hfiRxBuf;
    ULONG rxBufSize = sizeof(g_hfiRxBuf);
    ULONG rxBytes = 0, i;
    BOOLEAN gotSysInit = FALSE;
    BOOLEAN gotFwVer = FALSE;

    RtlZeroMemory(&initPkt, sizeof(initPkt));
    initPkt.hdr.size = sizeof(initPkt);
    initPkt.hdr.pkt_type = HFI_CMD_SYS_INIT;
    initPkt.arch_type = HFI_VIDEO_ARCH_OX;

    if (!HfiWriteCmd(&initPkt, sizeof(initPkt))) {
        VLog("[hfi] HfiWriteCmd(SYS_INIT) failed\r\n");
        return FALSE;
    }

    RtlZeroMemory(&propPkt, sizeof(propPkt));
    propPkt.hdr.size = sizeof(propPkt);
    propPkt.hdr.pkt_type = HFI_CMD_SYS_GET_PROPERTY;
    propPkt.num_properties = 1u;
    propPkt.data[0] = HFI_PROPERTY_SYS_IMAGE_VERSION;

    if (!HfiWriteCmd(&propPkt, sizeof(propPkt))) {
        VLog("[hfi] HfiWriteCmd(GET_PROPERTY IMAGE_VERSION) failed\r\n");
    }

    VLog("[hfi] sent SYS_INIT + GET_PROPERTY(IMAGE_VERSION), polling MSGQ...\r\n");

    for (i = 0; i < 500; i++) {
        ULONG intr = RegRd(g_venus, WRAPPER_INTR_STATUS);
        if (intr != 0) {
            g_info.irq_count++;
            RegWr(g_venus, CPU_CS_A2HSOFTINTCLR, 1u);
            RegWr(g_venus, WRAPPER_INTR_CLEAR, intr);
        }

        while (HfiReadQueue(HFI_IFACEQ_MSG_IDX, rxBuf, rxBufSize, &rxBytes)) {
            ULONG *dw = (ULONG *)rxBuf;
            ULONG pktType = (rxBytes >= 8) ? dw[1] : 0;
            VLog("[hfi] MSG pktType=0x%08X size=%u d2=0x%08X d3=0x%08X\r\n",
                 pktType, rxBytes, (rxBytes >= 12) ? dw[2] : 0, (rxBytes >= 16) ? dw[3] : 0);

            if (pktType == HFI_MSG_SYS_INIT) {
                ULONG errType = (rxBytes >= 12) ? dw[2] : 0xFFFFFFFFu;
                VLog("[hfi] SYS_INIT_DONE error_type=0x%08X\r\n", errType);
                if (errType == 0) {
                    gotSysInit = TRUE;
                } else {
                    g_info.last_error = errType;
                }
            } else if (pktType == HFI_MSG_SYS_PROPERTY_INFO && rxBytes >= 20) {
                ULONG propId = dw[3];
                VLog("[hfi] SYS_PROPERTY_INFO num=%u propId=0x%08X\r\n", dw[2], propId);
                if (propId == HFI_PROPERTY_SYS_IMAGE_VERSION) {
                    const UCHAR *strStart = rxBuf + 16;
                    ULONG strMax = rxBytes - 16;
                    CHAR ver[128];
                    ULONG k = 0, s = 0;
                    /* Skip leading non-printable length/header bytes if present */
                    while (s < strMax && (strStart[s] < 0x20 || strStart[s] >= 0x7F)) {
                        s++;
                    }
                    while (s < strMax && k < sizeof(ver) - 1 && strStart[s] >= 0x20 && strStart[s] < 0x7F) {
                        ver[k++] = (CHAR)strStart[s++];
                    }
                    ver[k] = '\0';
                    if (k > 0) {
                        RtlStringCbCopyA(g_info.fw_version, sizeof(g_info.fw_version), ver);
                        VLog("[hfi] FW_VERSION = \"%s\"\r\n", ver);
                        gotFwVer = TRUE;
                    }
                }
            }
        }

        while (HfiReadQueue(HFI_IFACEQ_DBG_IDX, rxBuf, rxBufSize, &rxBytes)) {
            if (rxBytes > 20) {
                ULONG msgLen = rxBytes - 20;
                if (msgLen > 120) msgLen = 120;
                rxBuf[20 + msgLen] = '\0';
                VLog("[hfi-dbg] %s\r\n", (CHAR *)(rxBuf + 20));
            }
        }

        if (gotSysInit && gotFwVer) {
            break;
        }
        {
            LARGE_INTEGER delay;
            delay.QuadPart = -20000ll; /* 2 ms sleep at PASSIVE_LEVEL */
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
        }
    }

    if (!gotSysInit) {
        VLog("[hfi] timeout waiting for SYS_INIT_DONE (SCIACMDARG0=0x%08X intr=0x%08X)\r\n",
             RegRd(g_venus, CPU_CS_SCIACMDARG0), RegRd(g_venus, WRAPPER_INTR_STATUS));
        HfiDumpSfr();
        return FALSE;
    }

    g_info.core_state = 2u; /* HFI initialized */
    return TRUE;
}

VOID VLog(const CHAR *fmt, ...)
{
    CHAR buf[256];
    va_list ap;
    size_t len = 0;
    IO_STATUS_BLOCK io;
    LARGE_INTEGER at;

    va_start(ap, fmt);
    if (!NT_SUCCESS(RtlStringCbVPrintfA(buf, sizeof(buf), fmt, ap))) {
        va_end(ap);
        return;
    }
    va_end(ap);

    RtlStringCbLengthA(buf, sizeof(buf), &len);
    if (len == 0) {
        return;
    }

    if (g_logFile == NULL) {
        UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\SystemRoot\\elish-venus.log");
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        if (!NT_SUCCESS(ZwCreateFile(&g_logFile, GENERIC_WRITE | SYNCHRONIZE, &oa, &io, NULL,
                                     FILE_ATTRIBUTE_NORMAL,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     FILE_OVERWRITE_IF,
                                     FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH,
                                     NULL, 0))) {
            g_logFile = NULL;
            return;
        }
        g_logOffset = 0;
    }

    at.QuadPart = g_logOffset;
    if (NT_SUCCESS(ZwWriteFile(g_logFile, NULL, NULL, NULL, &io, buf, (ULONG)len, &at, NULL))) {
        g_logOffset += (ULONG)len;
    }
}

/* Exact match to proven gpu_cp.c ScmCall: standard SMC64 SIP + interrupt resume + EBUSY retry */
static BOOLEAN ScmCall4(const CHAR *tag, ULONG64 fn, ULONG64 arginfo,
                        ULONG64 a0, ULONG64 a1, ULONG64 a2, ULONG64 a3,
                        ULONG64 *x1Out, LONG64 *x0Out)
{
    ULONG64 r[7];
    ULONG n = 0, busy;
    LARGE_INTEGER ms30;

    VLog("[scm] %s fn=0x%llX arginfo=0x%llX\r\n", tag, fn, arginfo);
    ms30.QuadPart = -300000ll; /* 30 ms */
    for (busy = 0; busy < 20; busy++) {
        r[0] = fn;
        r[6] = 0;
        for (n = 0; n < 1000; n++) {
            r[1] = arginfo;
            r[2] = a0;
            r[3] = a1;
            r[4] = a2;
            r[5] = a3;
            ElishSmc(r);
            if (r[0] != 1) {
                break;
            }
            r[0] = 1; /* QCOM_SCM_INTERRUPTED: resume keeping r[6] session */
        }
        if ((LONG)r[0] != -12) { /* QCOM_SCM_V2_EBUSY */
            break;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &ms30);
    }
    VLog("  -> x0=0x%llX x1=0x%llX resumes=%u busy=%u\r\n", r[0], r[1], n, busy);
    if (x0Out != NULL) {
        *x0Out = (LONG64)r[0];
    }
    if (x1Out != NULL) {
        *x1Out = r[1];
    }
    return r[0] == 0;
}

static BOOLEAN ScmCall(const CHAR *tag, ULONG64 fn, ULONG64 arginfo,
                       ULONG64 a0, ULONG64 a1, ULONG64 a2,
                       ULONG64 *x1Out, LONG64 *x0Out)
{
    return ScmCall4(tag, fn, arginfo, a0, a1, a2, 0, x1Out, x0Out);
}

static NTSTATUS ReadFwFile(PCWSTR name, PVOID *outBuf, ULONG *outSize)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    HANDLE h = NULL;
    FILE_STANDARD_INFORMATION fsi;
    NTSTATUS st;
    PVOID buf = NULL;

    RtlInitUnicodeString(&us, name);
    InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &io, NULL,
                      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                      FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    st = ZwQueryInformationFile(h, &io, &fsi, sizeof(fsi), FileStandardInformation);
    if (!NT_SUCCESS(st) || fsi.EndOfFile.QuadPart == 0 || fsi.EndOfFile.QuadPart > 8 * 1024 * 1024) {
        ZwClose(h);
        return NT_SUCCESS(st) ? STATUS_INVALID_IMAGE_FORMAT : st;
    }

    *outSize = fsi.EndOfFile.LowPart;
    buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, *outSize, VENUS_TAG);
    if (buf == NULL) {
        ZwClose(h);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    st = ZwReadFile(h, NULL, NULL, NULL, &io, buf, *outSize, NULL, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(st) || io.Information != *outSize) {
        ExFreePoolWithTag(buf, VENUS_TAG);
        return NT_SUCCESS(st) ? STATUS_END_OF_FILE : st;
    }

    *outBuf = buf;
    return STATUS_SUCCESS;
}

static NTSTATUS ReadFwFileInto(PCWSTR name, PVOID dst, ULONG maxLen, ULONG *bytesRead)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    HANDLE h = NULL;
    NTSTATUS st;

    RtlInitUnicodeString(&us, name);
    InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &io, NULL,
                      FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                      FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    st = ZwReadFile(h, NULL, NULL, NULL, &io, dst, maxLen, NULL, NULL);
    ZwClose(h);
    if (NT_SUCCESS(st) && bytesRead != NULL) {
        *bytesRead = (ULONG)io.Information;
    }
    return st;
}

static BOOLEAN EnableCbcr(volatile UCHAR *base, ULONG reg, const CHAR *name)
{
    ULONG val = RegRd(base, reg);
    ULONG wait;

    if ((val & CBCR_ENABLE) == 0) {
        RegWr(base, reg, val | CBCR_ENABLE);
    }
    for (wait = 0; wait < 200; wait++) {
        val = RegRd(base, reg);
        if ((val & CBCR_CLK_OFF) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    VLog("  clk %-24s = 0x%08X (%s)\r\n", name, val, (val & CBCR_CLK_OFF) ? "OFF" : "ON");
    return (val & CBCR_CLK_OFF) == 0;
}

static BOOLEAN EnableGdsc(volatile UCHAR *base, ULONG reg, const CHAR *name)
{
    ULONG before = RegRd(base, reg);
    ULONG val = before;
    ULONG wait;

    VLog("  gdsc %-23s before=0x%08X\r\n", name, before);
    if ((val & GDSC_SW_COLLAPSE) != 0) {
        RegWr(base, reg, val & ~GDSC_SW_COLLAPSE);
    }
    for (wait = 0; wait < 200; wait++) {
        val = RegRd(base, reg);
        if ((val & GDSC_PWR_ON) != 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    VLog("  gdsc %-23s after =0x%08X (%s)\r\n", name, val, (val & GDSC_PWR_ON) ? "ON" : "OFF");
    return (val & GDSC_PWR_ON) != 0;
}

static BOOLEAN VenusPowerUpClocks(VOID)
{
    ULONG fail = 0;
    ULONG axi0, wait;

    VLog("[clocks] initial GCC_VIDEO_AHB=0x%08X XO=0x%08X AXI0=0x%08X VOTE=0x%08X\r\n",
         RegRd(g_gcc, GCC_VIDEO_AHB_CBCR),
         RegRd(g_gcc, GCC_VIDEO_XO_CBCR),
         RegRd(g_gcc, GCC_VIDEO_AXI0_CBCR),
         RegRd(g_gcc, GCC_VIDEO_AXI0_VOTE));

    /* MUST enable GCC_VIDEO_AHB first before touching VIDEO_CC! */
    if (!EnableCbcr(g_gcc, GCC_VIDEO_AHB_CBCR, "GCC_VIDEO_AHB_CLK")) {
        fail |= (1u << 7);
    }
    (VOID)EnableCbcr(g_gcc, GCC_VIDEO_XO_CBCR, "GCC_VIDEO_XO_CLK");

    /* Enable GCC_VIDEO_AXI0_CLK via vote register (0x52018 BIT 0), fallback to CBCR */
    axi0 = RegRd(g_gcc, GCC_VIDEO_AXI0_CBCR);
    if ((axi0 & CBCR_CLK_OFF) != 0) {
        ULONG vote = RegRd(g_gcc, GCC_VIDEO_AXI0_VOTE);
        RegWr(g_gcc, GCC_VIDEO_AXI0_VOTE, vote | 1u);
        for (wait = 0; wait < 200; wait++) {
            axi0 = RegRd(g_gcc, GCC_VIDEO_AXI0_CBCR);
            if ((axi0 & CBCR_CLK_OFF) == 0) {
                break;
            }
            KeStallExecutionProcessor(10);
        }
        if ((axi0 & CBCR_CLK_OFF) != 0) {
            RegWr(g_gcc, GCC_VIDEO_AXI0_CBCR, axi0 | CBCR_ENABLE);
            for (wait = 0; wait < 200; wait++) {
                axi0 = RegRd(g_gcc, GCC_VIDEO_AXI0_CBCR);
                if ((axi0 & CBCR_CLK_OFF) == 0) {
                    break;
                }
                KeStallExecutionProcessor(10);
            }
        }
    }
    VLog("  clk GCC_VIDEO_AXI0           = 0x%08X (%s)\r\n", axi0, (axi0 & CBCR_CLK_OFF) ? "OFF" : "ON");
    if ((axi0 & CBCR_CLK_OFF) != 0) {
        fail |= (1u << 0);
    }

    if ((fail & (1u << 7)) != 0) {
        VLog("[clocks] GCC_VIDEO_AHB still OFF, refusing to touch VIDEO_CC\r\n");
        g_info.videocc_fail = fail;
        return FALSE;
    }

    if (!EnableGdsc(g_videocc, VIDEO_CC_MVS0C_GDSCR, "VIDEO_CC_MVS0C_GDSC")) {
        fail |= (1u << 1);
    }
    if (!EnableGdsc(g_videocc, VIDEO_CC_MVS0_GDSCR, "VIDEO_CC_MVS0_GDSC")) {
        fail |= (1u << 2);
    }
    if (!EnableCbcr(g_videocc, VIDEO_CC_AHB_CBCR, "VIDEO_CC_AHB_CLK")) {
        fail |= (1u << 3);
    }
    if (!EnableCbcr(g_videocc, VIDEO_CC_XO_CBCR, "VIDEO_CC_XO_CLK")) {
        fail |= (1u << 4);
    }

    /* Configure VIDEO_CC_PLL0 (Trion) to 400 MHz (L=0x14, ALPHA=0xD555) and switch MVS0_CLK_SRC */
    {
        ULONG pllMode = RegRd(g_videocc, VIDEO_CC_PLL0 + 0x00u);
        ULONG cmdRcgr = RegRd(g_videocc, VIDEO_CC_MVS0_CLK_SRC);
        ULONG cfgRcgr = RegRd(g_videocc, VIDEO_CC_MVS0_CFG_RCGR);
        VLog("  clk VIDEO_PLL0 before mode=0x%08X cmd=0x%08X cfg=0x%08X\r\n", pllMode, cmdRcgr, cfgRcgr);

        if (((cfgRcgr >> 8) & 0x7u) == 0u) {
            ULONG t;
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x00u, 0x0u);          /* PLL_MODE = 0 (off) */
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x38u, 0x0u);          /* OPMODE = 0 (standby) */
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x04u, 0x00440025u);   /* CAL_L=0x44, L_VAL=0x25 (720 MHz) */
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x08u, 0x8000u);       /* ALPHA_VAL = 0x8000 */
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x0Cu, 0x00000001u);   /* USER_CTL: PLLOUT_MAIN */
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x10u, 0x00000805u);   /* USER_CTL_U */
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x18u, 0x20485699u);   /* CONFIG_CTL */
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x1Cu, 0x00002261u);   /* CONFIG_CTL_U */
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x20u, 0x329A699Cu);   /* CONFIG_CTL_U1 */
            KeMemoryBarrier();

            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x00u, 0x2u);          /* BYPASSNL */
            KeStallExecutionProcessor(5);
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x00u, 0x6u);          /* BYPASSNL | RESET_N */
            KeStallExecutionProcessor(5);
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x38u, 0x1u);          /* OPMODE = 1 (PLL_RUN) */
            for (t = 0; t < 200u; t++) {
                if ((RegRd(g_videocc, VIDEO_CC_PLL0 + 0x00u) & 0x80000000u) != 0u) {
                    break;
                }
                KeStallExecutionProcessor(10);
            }
            RegWr(g_videocc, VIDEO_CC_PLL0 + 0x00u,
                  RegRd(g_videocc, VIDEO_CC_PLL0 + 0x00u) | 0x1u);  /* OUTCTRL */
            KeMemoryBarrier();

            pllMode = RegRd(g_videocc, VIDEO_CC_PLL0 + 0x00u);
            if ((pllMode & 0x80000000u) != 0u) {
                RegWr(g_videocc, VIDEO_CC_MVS0_CFG_RCGR, 0x00000101u); /* SRC_SEL=1 (PLL0), HID_DIV=1 (/1) */
                RegWr(g_videocc, VIDEO_CC_MVS0_CLK_SRC, 0x00000001u);  /* UPDATE */
                for (t = 0; t < 100u; t++) {
                    if ((RegRd(g_videocc, VIDEO_CC_MVS0_CLK_SRC) & 0x1u) == 0u) {
                        break;
                    }
                    KeStallExecutionProcessor(10);
                }
            }
            VLog("  clk VIDEO_PLL0 after  mode=0x%08X status=0x%08X cmd=0x%08X cfg=0x%08X\r\n",
                 RegRd(g_videocc, VIDEO_CC_PLL0 + 0x00u),
                 RegRd(g_videocc, VIDEO_CC_PLL0 + 0x38u),
                 RegRd(g_videocc, VIDEO_CC_MVS0_CLK_SRC),
                 RegRd(g_videocc, VIDEO_CC_MVS0_CFG_RCGR));
        }
    }

    if (!EnableCbcr(g_videocc, VIDEO_CC_MVS0C_CBCR, "VIDEO_CC_MVS0C_CLK")) {
        fail |= (1u << 5);
    }
    if (!EnableCbcr(g_videocc, VIDEO_CC_MVS0_CBCR, "VIDEO_CC_MVS0_CLK")) {
        fail |= (1u << 6);
    }

    g_info.videocc_fail = fail;
    return fail == 0;
}

static VOID VenusSetupSmmu(VOID)
{
    ULONG scr0 = RegRd(g_smmu, SMMU_sCR0);
    ULONG sidr0 = RegRd(g_smmu, SMMU_SIDR0);
    ULONG sidr1 = RegRd(g_smmu, SMMU_SIDR1);
    ULONG numSmr = sidr0 & 0xFFu;
    ULONG numCb = sidr1 & 0xFFu;
    ULONG pgShift = ((sidr1 & (1u << 31)) != 0) ? 16u : 12u;
    ULONG pgSize = 1u << pgShift;
    ULONG numPage = 1u << (((sidr1 >> 28) & 0x7u) + 1u);
    ULONG gr1Off = pgSize;
    ULONG cbBaseOff = numPage * pgSize;
    ULONG i, smrIdx = 0xFFFFFFFFu, freeSmr = 0xFFFFFFFFu;
    ULONG cbUsed[4] = { 0, 0, 0, 0 };
    ULONG bypassCb = 0xFFFFFFFFu;
    ULONG s2crVal;

    VLog("[smmu] sCR0=0x%08X SIDR0=0x%08X SIDR1=0x%08X numSmr=%u numCb=%u cbOff=0x%X\r\n",
         scr0, sidr0, sidr1, numSmr, numCb, cbBaseOff);

    for (i = 0; i < numSmr && i < 128; i++) {
        ULONG smr = RegRd(g_smmu, SMMU_SMR(i));
        if ((smr & SMMU_SMR_VALID) != 0) {
            ULONG s2cr = RegRd(g_smmu, SMMU_S2CR(i));
            ULONG sid = smr & 0xFFFFu;
            if (((s2cr >> 16) & 3u) == 0u) {
                ULONG cb = s2cr & 0xFFu;
                if (cb < 128u) {
                    cbUsed[cb >> 5] |= (1u << (cb & 31u));
                }
            }
            if ((sid & ~VENUS_SMMU_SID_MASK) == VENUS_SMMU_SID) {
                smrIdx = i;
                VLog("  existing Venus SMR[%u]=0x%08X S2CR=0x%08X\r\n", i, smr, s2cr);
                if (((s2cr >> 16) & 3u) == 0u) {
                    ULONG cb = s2cr & 0xFFu;
                    if (cb < numCb) {
                        ULONG cbar = RegRd(g_smmu, gr1Off + cb * 4u);
                        ULONG sctlr = RegRd(g_smmu, cbBaseOff + cb * pgSize);
                        if (((cbar >> 16) & 3u) == 1u && (sctlr & 1u) == 0u) {
                            bypassCb = cb;
                        }
                    }
                }
            }
        } else if (freeSmr == 0xFFFFFFFFu) {
            freeSmr = i;
        }
    }

    if (smrIdx == 0xFFFFFFFFu) {
        smrIdx = freeSmr;
    }
    if (smrIdx == 0xFFFFFFFFu) {
        VLog("[smmu] no free SMR!\r\n");
        return;
    }

    if (bypassCb != 0xFFFFFFFFu) {
        VLog("  reusing existing qcom bypass_cb=%u\r\n", bypassCb);
        g_info.smmu_bank = bypassCb;
        return;
    }

    /* Try native S2CR_TYPE_BYPASS first; Qualcomm SM8250 EL2 traps it to FAULT (0x20000) */
    RegWr(g_smmu, SMMU_S2CR(smrIdx), SMMU_S2CR_TYPE_BYPASS);
    KeMemoryBarrier();
    s2crVal = RegRd(g_smmu, SMMU_S2CR(smrIdx));

    if (((s2crVal >> 16) & 3u) != 1u) {
        /* Qualcomm arm-smmu-qcom bypass_cb workaround: use an unused CB with SCTLR.M=0 */
        for (i = numCb; i > 0; i--) {
            ULONG cb = i - 1u;
            if (cb < 128u && (cbUsed[cb >> 5] & (1u << (cb & 31u))) == 0) {
                ULONG cbarOff = gr1Off + cb * 4u;
                ULONG cbOff = cbBaseOff + cb * pgSize;
                if (cbOff + pgSize <= APPS_SMMU_SIZE) {
                    RegWr(g_smmu, cbarOff, SMMU_CBAR_S1_S2_BYPASS);
                    KeMemoryBarrier();
                    if (((RegRd(g_smmu, cbarOff) >> 16) & 3u) == 1u) {
                        RegWr(g_smmu, cbOff + 0x000u, 0u); /* SCTLR: M=0 (bypass!) */
                        RegWr(g_smmu, cbOff + 0x058u, 0xFFFFFFFFu); /* clear FSR */
                        KeMemoryBarrier();
                        bypassCb = cb;
                        break;
                    }
                }
            }
        }
        if (bypassCb != 0xFFFFFFFFu) {
            RegWr(g_smmu, SMMU_S2CR(smrIdx), SMMU_S2CR_TYPE_TRANS | bypassCb);
            KeMemoryBarrier();
            s2crVal = RegRd(g_smmu, SMMU_S2CR(smrIdx));
            VLog("  qcom bypass_cb=%u CBAR=0x%08X SCTLR=0x%08X S2CR=0x%08X\r\n",
                 bypassCb,
                 RegRd(g_smmu, gr1Off + bypassCb * 4u),
                 RegRd(g_smmu, cbBaseOff + bypassCb * pgSize),
                 s2crVal);
        } else {
            VLog("  [smmu] WARNING: no writable bypass_cb found (s2cr=0x%08X)\r\n", s2crVal);
        }
    }

    RegWr(g_smmu, SMMU_SMR(smrIdx),
          SMMU_SMR_VALID | ((VENUS_SMMU_SID_MASK & 0x7FFFu) << 16) | VENUS_SMMU_SID);
    KeMemoryBarrier();
    VLog("  final Venus SMR[%u]=0x%08X S2CR=0x%08X\r\n",
         smrIdx, RegRd(g_smmu, SMMU_SMR(smrIdx)), RegRd(g_smmu, SMMU_S2CR(smrIdx)));
    g_info.smmu_bank = (bypassCb != 0xFFFFFFFFu) ? bypassCb : smrIdx;
}

static NTSTATUS VenusLoadAndAuthTz(VOID)
{
    PVOID mdtBuf = NULL;
    ULONG mdtLen = 0;
    NTSTATUS st;
    ULONG phoff, phnum, i;
    ULONG minPa = 0xFFFFFFFFu, maxPa = 0;
    ELF32_PHDR *ph;
    PHYSICAL_ADDRESS low, high, boundary, mdPa, regPa;
    ULONG64 x1 = 0;
    LONG64 x0 = 0;

    ULONG pasMask = 0;

    VLog("[core] pre-TZ WRAPPER_HW_VERSION=0x%08X\r\n", RegRd(g_venus, WRAPPER_HW_VERSION));
    (VOID)ScmCall("is_call_available(PAS_INIT)", SCM_SIP_STD(6, 1), 1, 0x02000201ull, 0, 0, &x1, &x0);
    for (i = 0; i < 32; i++) {
        ULONG64 px1 = 0;
        LONG64 px0 = 0;
        ULONG64 r[7] = { SCM_SIP_STD(2, 7), 1, i, 0, 0, 0, 0 };
        ElishSmc(r);
        px0 = (LONG64)r[0];
        px1 = r[1];
        if (px0 == 0 && px1 != 0) {
            pasMask |= (1u << i);
        }
    }
    VLog("[tz] supported PAS mask (0..31) = 0x%08X\r\n", pasMask);
    g_info.rpmh_mask = pasMask;

    if (!ScmCall("pas_is_supported(9)", SCM_SIP_STD(2, 7), 1, VENUS_PAS_ID, 0, 0, &x1, &x0) || x1 == 0) {
        VLog("[tz] pas_is_supported(9) returned 0, trying PAS_INIT_IMAGE(9) anyway...\r\n");
    }

    st = ReadFwFile(L"\\SystemRoot\\System32\\drivers\\elish-gpu\\venus.mdt", &mdtBuf, &mdtLen);
    if (!NT_SUCCESS(st)) {
        VLog("[fw] Read venus.mdt failed: 0x%08X\r\n", st);
        g_info.fw_load_rc = (LONG)st;
        return st;
    }

    if (mdtLen < 52 || *(ULONG *)mdtBuf != 0x464C457Fu || ((UCHAR *)mdtBuf)[4] != 1) {
        ExFreePoolWithTag(mdtBuf, VENUS_TAG);
        g_info.fw_load_rc = (LONG)STATUS_INVALID_IMAGE_FORMAT;
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    phoff = *(ULONG *)((UCHAR *)mdtBuf + 28);
    phnum = *(USHORT *)((UCHAR *)mdtBuf + 44);
    if (*(USHORT *)((UCHAR *)mdtBuf + 42) != sizeof(ELF32_PHDR) || phnum == 0 || phnum > 32 ||
        phoff + phnum * sizeof(ELF32_PHDR) > mdtLen) {
        ExFreePoolWithTag(mdtBuf, VENUS_TAG);
        g_info.fw_load_rc = (LONG)STATUS_INVALID_IMAGE_FORMAT;
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    ph = (ELF32_PHDR *)((UCHAR *)mdtBuf + phoff);
    for (i = 0; i < phnum; i++) {
        if (ph[i].Type == 1 && ph[i].Memsz != 0) {
            if (ph[i].Paddr < minPa) minPa = ph[i].Paddr;
            if (((ph[i].Paddr + ph[i].Memsz + 0xFFFu) & ~0xFFFu) > maxPa) {
                maxPa = (ph[i].Paddr + ph[i].Memsz + 0xFFFu) & ~0xFFFu;
            }
        }
    }
    if (maxPa <= minPa || (maxPa - minPa) > VENUS_FW_REGION_SIZE) {
        VLog("[fw] bad ELF PA range 0x%08X..0x%08X\r\n", minPa, maxPa);
        ExFreePoolWithTag(mdtBuf, VENUS_TAG);
        g_info.fw_load_rc = (LONG)STATUS_INVALID_IMAGE_FORMAT;
        return STATUS_INVALID_IMAGE_FORMAT;
    }

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFull;
    boundary.QuadPart = 0;
    regPa.QuadPart = 0;

    g_fwMdSize = (mdtLen + 0xFFFu) & ~0xFFFu;
    g_fwMd = MmAllocateContiguousMemorySpecifyCache(g_fwMdSize, low, high, boundary, MmNonCached);
    g_fwRegionSize = maxPa - minPa;

    /* Check if SM8250 video_mem carveout (0x86E00000, 5 MB) is outside Windows RAM */
    {
        const ULONGLONG carveoutPa = 0x86E00000ull;
        BOOLEAN inRam = FALSE;
        PPHYSICAL_MEMORY_RANGE ranges = MmGetPhysicalMemoryRanges();
        if (ranges != NULL) {
            for (i = 0; ranges[i].BaseAddress.QuadPart != 0 || ranges[i].NumberOfBytes.QuadPart != 0; i++) {
                ULONGLONG base = (ULONGLONG)ranges[i].BaseAddress.QuadPart;
                ULONGLONG end  = base + (ULONGLONG)ranges[i].NumberOfBytes.QuadPart;
                if (base < 0x98000000ull && end > 0x80000000ull) {
                    VLog("[mem] RAM range 0x%llX..0x%llX\r\n", base, end);
                }
                if (base < carveoutPa + VENUS_FW_REGION_SIZE && end > carveoutPa) {
                    inRam = TRUE;
                }
            }
            ExFreePool(ranges);
        }
        VLog("[fw] video_mem 0x%llX inRam=%u\r\n", carveoutPa, inRam ? 1u : 0u);
        if (!inRam) {
            regPa.QuadPart = (LONGLONG)carveoutPa;
            g_fwRegion = MmMapIoSpaceEx(regPa, g_fwRegionSize, PAGE_READWRITE | PAGE_NOCACHE);
            g_fwRegionIsMmio = TRUE;
        } else {
            g_fwRegion = MmAllocateContiguousMemorySpecifyCache(g_fwRegionSize, low, high, boundary, MmNonCached);
            g_fwRegionIsMmio = FALSE;
            if (g_fwRegion != NULL) {
                regPa = MmGetPhysicalAddress(g_fwRegion);
            }
        }
    }

    if (g_fwMd == NULL || g_fwRegion == NULL) {
        ExFreePoolWithTag(mdtBuf, VENUS_TAG);
        g_info.fw_load_rc = (LONG)STATUS_INSUFFICIENT_RESOURCES;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(g_fwMd, g_fwMdSize);
    RtlCopyMemory(g_fwMd, mdtBuf, mdtLen);
    RtlZeroMemory(g_fwRegion, g_fwRegionSize);

    mdPa = MmGetPhysicalAddress(g_fwMd);
    VLog("[fw] mdPa=0x%llX regPa=0x%llX regionSize=0x%X (mmio=%u)\r\n",
         mdPa.QuadPart, regPa.QuadPart, g_fwRegionSize, g_fwRegionIsMmio ? 1u : 0u);

    if (!ScmCall("pas_init_image(9)", SCM_SIP_STD(2, 1), 0x82,
                 VENUS_PAS_ID, (ULONG64)mdPa.QuadPart, 0, &x1, &x0) || x1 != 0) {
        ExFreePoolWithTag(mdtBuf, VENUS_TAG);
        g_info.scm_x0 = (LONG)x0;
        g_info.scm_x1 = (ULONG)x1;
        g_info.fw_load_rc = -1;
        return STATUS_UNSUCCESSFUL;
    }

    if (!ScmCall("pas_mem_setup(9)", SCM_SIP_STD(2, 2), 3,
                 VENUS_PAS_ID, (ULONG64)regPa.QuadPart, g_fwRegionSize, &x1, &x0) || x1 != 0) {
        ExFreePoolWithTag(mdtBuf, VENUS_TAG);
        g_info.scm_x0 = (LONG)x0;
        g_info.scm_x1 = (ULONG)x1;
        g_info.fw_load_rc = -2;
        return STATUS_UNSUCCESSFUL;
    }

    for (i = 0; i < phnum; i++) {
        if (ph[i].Type == 1 && ph[i].Memsz != 0 && ph[i].Filesz != 0) {
            WCHAR segPath[128];
            ULONG readBytes = 0;
            ULONG off = ph[i].Paddr - minPa;
            if (off + ph[i].Filesz > g_fwRegionSize) {
                ExFreePoolWithTag(mdtBuf, VENUS_TAG);
                g_info.fw_load_rc = (LONG)STATUS_BUFFER_OVERFLOW;
                return STATUS_BUFFER_OVERFLOW;
            }
            RtlStringCbPrintfW(segPath, sizeof(segPath),
                               L"\\SystemRoot\\System32\\drivers\\elish-gpu\\venus.b%02u", i);
            st = ReadFwFileInto(segPath, (UCHAR *)g_fwRegion + off, ph[i].Filesz, &readBytes);
            if (!NT_SUCCESS(st)) {
                VLog("[fw] read seg %u failed: 0x%08X\r\n", i, st);
                ExFreePoolWithTag(mdtBuf, VENUS_TAG);
                g_info.fw_load_rc = (LONG)st;
                return st;
            }
            VLog("[fw] seg %02u: off=0x%06X size=%u\r\n", i, off, readBytes);
        }
    }
    ExFreePoolWithTag(mdtBuf, VENUS_TAG);
    KeMemoryBarrier();

    /* Un-halt NOC LPI & X2RPMH BEFORE pas_auth_and_reset (required for warm reload!) */
    RegWr(g_venus, AON_WRAPPER_MVP_NOC_LPI_CTRL, 0x0u);
    RegWr(g_venus, CPU_CS_X2RPMH_V6, 0x0u);
    RegWr(g_venus, VENUS_WRAPPER_BASE + 0x88u, 0x0u);
    for (i = 0; i < 200; i++) {
        if ((RegRd(g_venus, AON_WRAPPER_MVP_NOC_LPI_STATUS) & 1u) == 0) break;
        KeStallExecutionProcessor(10);
    }

    /* Program UC_REGION + HFI queue table + SFR BEFORE pas_auth_and_reset releases Venus CPU */
    RegWr(g_venus, CPU_CS_SCIACMDARG0, 0u);
    RegWr(g_venus, CPU_CS_VIDC_CTRL_INIT, 0u);
    RegWr(g_venus, CPU_CS_UC_REGION_ADDR, (ULONG)g_hfiMemPa);
    RegWr(g_venus, CPU_CS_UC_REGION_SIZE, g_hfiMemSize);
    RegWr(g_venus, CPU_CS_SCIACMDARG2, (ULONG)g_hfiMemPa);
    RegWr(g_venus, CPU_CS_SCIACMDARG1, 0x01u);
    RegWr(g_venus, CPU_CS_SFR_ADDR, (ULONG)(g_hfiMemPa + g_sfrOffset));
    KeMemoryBarrier();

    if (!ScmCall("pas_auth_and_reset(9)", SCM_SIP_STD(2, 5), 1,
                 VENUS_PAS_ID, 0, 0, &x1, &x0) || x1 != 0) {
        g_info.scm_x0 = (LONG)x0;
        g_info.scm_x1 = (ULONG)x1;
        g_info.fw_load_rc = -3;
        return STATUS_UNSUCCESSFUL;
    }

    g_pasBooted = TRUE;
    g_info.fw_load_rc = 0;

    /* Program TZ video CP/non-pixel ranges so firmware accepts UC_REGION in non-secure RAM */
    (VOID)ScmCall4("mem_protect_video_var", SCM_SIP_STD(0x0C, 0x08), 4,
                   0ull, 0x25800000ull, 0x01000000ull, 0x24800000ull, &x1, &x0);
    VLog("[fw] post-TZ SCIACMDARG0=0x%08X UC_ADDR=0x%08X UC_SIZE=0x%08X CPU_STATUS=0x%08X\r\n",
         RegRd(g_venus, CPU_CS_SCIACMDARG0),
         RegRd(g_venus, CPU_CS_UC_REGION_ADDR),
         RegRd(g_venus, CPU_CS_UC_REGION_SIZE),
         RegRd(g_venus, WRAPPER_TZ_CPU_STATUS_V6));
    return STATUS_SUCCESS;
}

static BOOLEAN VenusBootCore(VOID)
{
    ULONG hwVer, ctrlStatus = 0, cpuStatus = 0, i;

    hwVer = RegRd(g_venus, WRAPPER_HW_VERSION);
    VLog("[core] WRAPPER_HW_VERSION=0x%08X\r\n", hwVer);

    /* Ensure NOC LPI is NOT halted (LPI_CTRL=1 is venus_halt_axi, NOT boot!) */
    RegWr(g_venus, AON_WRAPPER_MVP_NOC_LPI_CTRL, 0x0u);
    /* kona-vidc.dtsi qcom,reg-presets = <0xB0088 0x0> */
    RegWr(g_venus, VENUS_WRAPPER_BASE + 0x88u, 0x0u);

    /* Program UC_REGION + HFI queue table + SFR before VIDC_CTRL_INIT */
    RegWr(g_venus, CPU_CS_UC_REGION_ADDR, (ULONG)g_hfiMemPa);
    RegWr(g_venus, CPU_CS_UC_REGION_SIZE, g_hfiMemSize);
    RegWr(g_venus, CPU_CS_SCIACMDARG2, (ULONG)g_hfiMemPa);
    RegWr(g_venus, CPU_CS_SCIACMDARG1, 0x01u);
    RegWr(g_venus, CPU_CS_SFR_ADDR, (ULONG)(g_hfiMemPa + g_sfrOffset));
    KeMemoryBarrier();

    /* IRIS2 (V6) boot sequence: enable H2X softint, unmask X2RPMH, assert VIDC_CTRL_INIT */
    RegWr(g_venus, CPU_CS_H2XSOFTINTEN_V6, 0x1u);
    RegWr(g_venus, CPU_CS_X2RPMH_V6, 0x0u);
    RegWr(g_venus, CPU_CS_VIDC_CTRL_INIT, (1u << VIDC_CTRL_INIT_CTRL_SHIFT));
    KeMemoryBarrier();

    for (i = 0; i < 250; i++) {
        LARGE_INTEGER ms2;
        ctrlStatus = RegRd(g_venus, CPU_CS_SCIACMDARG0);
        if ((ctrlStatus & 0xFEu) == 0x4u || (ctrlStatus & 1u) != 0) {
            break;
        }
        ms2.QuadPart = -20000ll; /* 2 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &ms2);
    }
    cpuStatus = RegRd(g_venus, WRAPPER_TZ_CPU_STATUS_V6);

    VLog("[core] CPU_CS_SCIACMDARG0=0x%08X WRAPPER_TZ_CPU_STATUS_V6=0x%08X (polls=%u)\r\n",
         ctrlStatus, cpuStatus, i);

    g_info.reserved = hwVer;
    g_info.last_error = (ctrlStatus & 0xFEu);
    if ((ctrlStatus & 0xFEu) == 0x4u) {
        VLog("[core] invalid UC_REGION setting!\r\n");
        HfiDumpSfr();
        g_info.core_state = 0u;
        return FALSE;
    }
    if ((ctrlStatus & 1u) == 0) {
        VLog("[diag] INTR_ST=0x%08X INTR_MASK=0x%08X PWR_ST=0x%08X\r\n",
             RegRd(g_venus, WRAPPER_INTR_STATUS),
             RegRd(g_venus, WRAPPER_INTR_MASK),
             RegRd(g_venus, VENUS_WRAPPER_BASE + 0x80u));
        VLog("[diag] SMMU GFSR=0x%08X GFSYNR0=0x%08X GFSYNR1=0x%08X\r\n",
             RegRd(g_smmu, 0x048u),
             RegRd(g_smmu, 0x050u),
             RegRd(g_smmu, 0x054u));
        HfiDumpSfr();
    }
    g_info.core_state = ((ctrlStatus & 1u) != 0) ? 1u : 0u;
    return (ctrlStatus & 1u) != 0;
}

static VOID VenusBringUp(VOID)
{
    PHYSICAL_ADDRESS pa;
    NTSTATUS st;

    RtlZeroMemory(&g_info, sizeof(g_info));
    g_info.abi_version = WIN_IRIS_ABI_VERSION;
    g_info.codec_mask = (1u << 0) | (1u << 1) | (1u << 2); /* H264 | HEVC | VP9 */
    RtlStringCbCopyA(g_info.fw_version, sizeof(g_info.fw_version), "SM8250-IRIS2-Phase1");

    pa.QuadPart = GCC_BASE_PA;
    g_gcc = (volatile UCHAR *)MmMapIoSpaceEx(pa, GCC_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = VIDEOCC_BASE_PA;
    g_videocc = (volatile UCHAR *)MmMapIoSpaceEx(pa, VIDEOCC_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = VENUS_BASE_PA;
    g_venus = (volatile UCHAR *)MmMapIoSpaceEx(pa, VENUS_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = APPS_SMMU_BASE_PA;
    g_smmu = (volatile UCHAR *)MmMapIoSpaceEx(pa, APPS_SMMU_SIZE, PAGE_READWRITE | PAGE_NOCACHE);

    if (!g_gcc || !g_videocc || !g_venus || !g_smmu) {
        VLog("[init] MmMapIoSpaceEx failed\r\n");
        g_info.init_rc = (LONG)STATUS_INSUFFICIENT_RESOURCES;
        return;
    }

    if (!VenusPowerUpClocks()) {
        VLog("[init] VenusPowerUpClocks failed mask=0x%08X, aborting before Venus MMIO\r\n",
             g_info.videocc_fail);
        g_info.init_rc = (LONG)STATUS_DEVICE_POWER_FAILURE;
        return;
    }

    VenusSetupSmmu();

    if (!VenusInitHfiQueues()) {
        g_info.init_rc = (LONG)STATUS_INSUFFICIENT_RESOURCES;
        return;
    }

    st = VenusLoadAndAuthTz();
    if (!NT_SUCCESS(st)) {
        g_info.init_rc = (LONG)st;
        return;
    }

    if (!VenusBootCore()) {
        g_info.init_rc = (LONG)STATUS_DEVICE_NOT_READY;
        return;
    }

    if (!VenusHfiSysInit()) {
        g_info.init_rc = (LONG)STATUS_IO_TIMEOUT;
        return;
    }

    g_info.init_rc = 0;
    VLog("[init] Venus Phase 2 HFI SYS_INIT SUCCESS! fw=\"%s\"\r\n", g_info.fw_version);
}

static NTSTATUS DispatchCreateClose(PDEVICE_OBJECT dev, PIRP irp)
{
    UNREFERENCED_PARAMETER(dev);
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS DispatchIoctl(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG infoBytes = 0;

    UNREFERENCED_PARAMETER(dev);

    if (code == IOCTL_IRIS_GET_INFO) {
        if (outLen < sizeof(WIN_IRIS_INFO)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            RtlCopyMemory(irp->AssociatedIrp.SystemBuffer, &g_info, sizeof(WIN_IRIS_INFO));
            infoBytes = sizeof(WIN_IRIS_INFO);
            st = STATUS_SUCCESS;
        }
    } else {
        st = VenusDecHandleIoctl(code, irp->AssociatedIrp.SystemBuffer, inLen, outLen, &infoBytes);
    }

    irp->IoStatus.Status = st;
    irp->IoStatus.Information = infoBytes;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static VOID DriverUnload(PDRIVER_OBJECT drv)
{
    UNICODE_STRING link1 = RTL_CONSTANT_STRING(L"\\DosDevices\\QcomIris");
    UNICODE_STRING link2 = RTL_CONSTANT_STRING(L"\\DosDevices\\WinQcomIris");

    UNREFERENCED_PARAMETER(drv);

    VenusDecCleanupAll();

    IoDeleteSymbolicLink(&link1);
    IoDeleteSymbolicLink(&link2);
    if (g_devObj != NULL) {
        IoDeleteDevice(g_devObj);
        g_devObj = NULL;
    }

    if (g_pasBooted) {
        ULONG64 x1 = 0;
        LONG64 x0 = 0;
        ULONG i;
        if (g_venus) {
            /* Proper V6 venus_halt_axi before pas_shutdown */
            RegWr(g_venus, CPU_CS_X2RPMH_V6, 0x3u);
            RegWr(g_venus, AON_WRAPPER_MVP_NOC_LPI_CTRL, 0x1u);
            for (i = 0; i < 200; i++) {
                if ((RegRd(g_venus, AON_WRAPPER_MVP_NOC_LPI_STATUS) & 1u) != 0) break;
                KeStallExecutionProcessor(10);
            }
        }
        (VOID)ScmCall("pas_shutdown(9)", SCM_SIP_STD(2, 6), 1, VENUS_PAS_ID, 0, 0, &x1, &x0);
        g_pasBooted = FALSE;
    }

    if (g_venus)   { MmUnmapIoSpace((PVOID)g_venus, VENUS_SIZE); g_venus = NULL; }
    if (g_videocc) { MmUnmapIoSpace((PVOID)g_videocc, VIDEOCC_SIZE); g_videocc = NULL; }
    if (g_gcc)     { MmUnmapIoSpace((PVOID)g_gcc, GCC_SIZE); g_gcc = NULL; }
    if (g_smmu)    { MmUnmapIoSpace((PVOID)g_smmu, APPS_SMMU_SIZE); g_smmu = NULL; }
    if (g_fwMd)     { MmFreeContiguousMemorySpecifyCache(g_fwMd, g_fwMdSize, MmNonCached); g_fwMd = NULL; }
    if (g_hfiAlloc) { MmFreeContiguousMemorySpecifyCache(g_hfiAlloc, g_hfiAllocSize, MmNonCached); g_hfiAlloc = NULL; g_hfiMem = NULL; }
    if (g_fwRegion) {
        if (g_fwRegionIsMmio) {
            MmUnmapIoSpace(g_fwRegion, g_fwRegionSize);
        } else {
            MmFreeContiguousMemorySpecifyCache(g_fwRegion, g_fwRegionSize, MmNonCached);
        }
        g_fwRegion = NULL;
    }
    if (g_logFile) { ZwClose(g_logFile); g_logFile = NULL; }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING regPath)
{
    UNICODE_STRING devName = RTL_CONSTANT_STRING(L"\\Device\\QcomIris");
    UNICODE_STRING link1 = RTL_CONSTANT_STRING(L"\\DosDevices\\QcomIris");
    UNICODE_STRING link2 = RTL_CONSTANT_STRING(L"\\DosDevices\\WinQcomIris");
    NTSTATUS st;

    UNREFERENCED_PARAMETER(regPath);

    st = IoCreateDevice(drv, 0, &devName, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &g_devObj);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    IoCreateSymbolicLink(&link1, &devName);
    IoCreateSymbolicLink(&link2, &devName);

    drv->MajorFunction[IRP_MJ_CREATE]         = DispatchCreateClose;
    drv->MajorFunction[IRP_MJ_CLOSE]          = DispatchCreateClose;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchIoctl;
    drv->DriverUnload                         = DriverUnload;

    VenusDecInit();
    VenusBringUp();

    g_devObj->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}
