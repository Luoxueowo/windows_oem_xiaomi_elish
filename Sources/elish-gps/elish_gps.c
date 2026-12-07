/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * elish_gps.c - Xiaomi Pad 5 Pro (elish, SM8250) Airoha AG3335 GNSS Driver
 *
 * Exposes a standard Windows COM port (Ports class + GUID_DEVINTERFACE_COMPORT + SERIALCOMM)
 * backed by QUP0 SE5 GENI UART (0x00994000) @ 921600 8N1.
 *
 * Hardware (from elish.dtb & Linux airoha_gps_driver.c / airoha-gnssd.c):
 *   - QUP0 SE5 UART : 0x00994000 (size 0x4000), GCC vote 0x00152008 bit 15, RCG 0x00117600
 *   - UART pins     : TLMM_NORTH (0x0F900000) GPIO 12,13,14,15 func=1 (qup5), 2mA, no-pull
 *   - GPS LDO       : TLMM_SOUTH (0x0F500000) GPIO 46 (active high)
 *   - GPS_EN        : TLMM_WEST  (0x0F100000) GPIO 158 (active high)
 *   - GPS clock     : PMIC PM8150 (SPMI SID 0) GPIO3 @ 0xC200 (func1)
 *
 * Boot/Init sequence:
 *   1. Power off -> configure pins & UART @ 921600 8N1 -> Power on (LDO=1, GPS_EN=1)
 *   2. Within 900ms window, send $PAIR002*38\r\n every 60ms until $PAIR001,002,0*39
 *   3. Send runtime init: $PAIR021*39, $PAIR066,1,1,1,1,0,0*3A, $PAIR062,0..6,1,
 *      $PAIR086,0*28, $PAIR003*39 (cold start)
 *   4. Continuously poll GENI RX FIFO, filter valid $G* NMEA sentences (dropping
 *      firmware debug lines like $DACFOC_info/$TCFOC/$dopa), push to COM RX ring.
 */

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <ntddser.h>
#include <ntstrsafe.h>

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "elish-gps: " fmt "\n", __VA_ARGS__)

/* ---- Physical Addresses (SM8250 / elish) ---- */
#define TLMM_WEST       0x0F100000ull
#define TLMM_SOUTH      0x0F500000ull
#define TLMM_NORTH      0x0F900000ull

#define SE5_BASE        0x00994000ull
#define SE5_SIZE        0x4000u
#define QUP0_WRAP       0x009C0000ull
#define GCC_VOTE_PAGE   0x00152000ull
#define GCC_RCG_PAGE    0x00117000ull

#define SPMI_CORE_PA    0x0C440000ull
#define SPMI_CORE_SZ    0x1100u
#define SPMI_CHNLS_PA   0x0C600000ull
#define SPMI_CHNLS_SZ   0x2000000u
#define SPMI_OBS_PA     0x0E600000ull
#define SPMI_OBS_SZ     0x100000u

/* ---- GENI SE Registers ---- */
#define GENI_FORCE_DEFAULT_REG      0x20
#define GENI_OUTPUT_CTRL            0x24
#define GENI_CGC_CTRL               0x28
#define SE_GENI_STATUS              0x40
#define GENI_SER_M_CLK_CFG          0x48
#define GENI_SER_S_CLK_CFG          0x4C
#define GENI_FW_REVISION_RO         0x68
#define SE_GENI_CLK_SEL             0x7C
#define SE_UART_LOOPBACK_CFG        0x22C
#define SE_GENI_DMA_MODE_EN         0x258
#define SE_UART_TX_TRANS_CFG        0x25C
#define SE_GENI_TX_PACKING_CFG0     0x260
#define SE_GENI_TX_PACKING_CFG1     0x264
#define SE_UART_TX_WORD_LEN         0x268
#define SE_UART_TX_STOP_BIT_LEN     0x26C
#define SE_UART_TX_TRANS_LEN        0x270
#define SE_UART_RX_TRANS_CFG        0x280
#define SE_GENI_RX_PACKING_CFG0     0x284
#define SE_GENI_RX_PACKING_CFG1     0x288
#define SE_UART_RX_WORD_LEN         0x28C
#define SE_UART_RX_STALE_CNT        0x294
#define SE_UART_TX_PARITY_CFG       0x2A4
#define SE_UART_RX_PARITY_CFG       0x2A8
#define SE_UART_MANUAL_RFR          0x2AC
#define SE_GENI_M_CMD0              0x600
#define SE_GENI_M_CMD_CTRL_REG      0x604
#define SE_GENI_M_IRQ_STATUS        0x610
#define SE_GENI_M_IRQ_EN            0x614
#define SE_GENI_M_IRQ_CLEAR         0x618
#define SE_GENI_S_CMD0              0x630
#define SE_GENI_S_CMD_CTRL_REG      0x634
#define SE_GENI_S_IRQ_STATUS        0x640
#define SE_GENI_S_IRQ_EN            0x644
#define SE_GENI_S_IRQ_CLEAR         0x648
#define SE_GENI_TX_FIFOn            0x700
#define SE_GENI_RX_FIFOn            0x780
#define SE_GENI_TX_FIFO_STATUS      0x800
#define SE_GENI_RX_FIFO_STATUS      0x804
#define SE_GENI_RX_WATERMARK_REG    0x810
#define SE_GENI_RX_RFR_WATERMARK_REG 0x814
#define SE_GENI_IOS                 0x908
#define SE_GSI_EVENT_EN             0xE18
#define SE_IRQ_EN                   0xE1C
#define SE_HW_PARAM_1               0xE28
#define SE_DMA_GENERAL_CFG          0xE30

#define RX_RING_SIZE    32768u
#define LINE_BUF_SIZE   512u

typedef struct _GPS_CTX {
    WDFDEVICE       Device;
    WDFQUEUE        IoQueue;
    WDFQUEUE        ReadQueue;
    WDFQUEUE        WaitQueue;
    WDFSPINLOCK     Lock;
    WDFWAITLOCK     TxLock;
    LONG            SpmiApidCache;

    PUCHAR          Se5;
    PUCHAR          SpmiCore;
    PUCHAR          SpmiObs;
    PUCHAR          SpmiChn;

    WCHAR           PortName[32];
    WCHAR           DosLinkName[64];
    BOOLEAN         DosLinkCreated;
    BOOLEAN         SerialCommCreated;

    /* Serial emulation state */
    SERIAL_BAUD_RATE    BaudRate;
    SERIAL_LINE_CONTROL LineControl;
    SERIAL_TIMEOUTS     Timeouts;
    SERIAL_HANDFLOW     HandFlow;
    SERIAL_CHARS        SpecialChars;
    ULONG               WaitMask;
    ULONG               EventMask;

    /* RX circular buffer (clean NMEA output to COM port) */
    UCHAR               RxRing[RX_RING_SIZE];
    ULONG               RxHead;
    ULONG               RxTail;

    /* Line assembler for raw UART stream */
    CHAR                LineBuf[LINE_BUF_SIZE];
    ULONG               LineLen;

    /* Worker thread */
    PKTHREAD            ThreadObj;
    volatile BOOLEAN    StopThread;
    volatile BOOLEAN    ForceReinit;
    BOOLEAN             Initialized;
    BOOLEAN             SawAck002;
    BOOLEAN             SawRuntimeInit;
    ULONG               NmeaCount;
    ULONG               DebugDropped;
    ULONG               RawRxBytes;
    LARGE_INTEGER       LastNmeaTick;
} GPS_CTX, *PGPS_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(GPS_CTX, GpsGetCtx)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD GpsDeviceAdd;
EVT_WDF_DEVICE_D0_ENTRY GpsD0Entry;
EVT_WDF_DEVICE_D0_EXIT GpsD0Exit;
EVT_WDF_IO_QUEUE_IO_READ GpsIoRead;
EVT_WDF_IO_QUEUE_IO_WRITE GpsIoWrite;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL GpsIoDeviceControl;

static PUCHAR MapPhys(ULONGLONG pa, SIZE_T len)
{
    PHYSICAL_ADDRESS a;
    a.QuadPart = (LONGLONG)pa;
    return (PUCHAR)MmMapIoSpaceEx(a, len, PAGE_READWRITE | PAGE_NOCACHE);
}

static ULONG rr32(PUCHAR b, ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(b + o)); }
static VOID  rw32(PUCHAR b, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v); }

static VOID MsSleep(ULONG ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -10000LL * (LONGLONG)ms;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

/* ---- TLMM Helpers ---- */
static VOID TlmmSetFunc(ULONGLONG tile, ULONG pin, ULONG func, ULONG pull, ULONG drv)
{
    PUCHAR p = MapPhys(tile + 0x1000ull * pin, 0x1000);
    if (!p) return;
    rw32(p, 0, pull | (func << 2) | (drv << 6));
    MmUnmapIoSpace(p, 0x1000);
}

static VOID TlmmSetOut(ULONGLONG tile, ULONG pin, ULONG val)
{
    PUCHAR p = MapPhys(tile + 0x1000ull * pin, 0x1000);
    if (!p) return;
    rw32(p, 4, val ? 2u : 0u);
    rw32(p, 0, 0u | (0u << 2) | (0u << 6) | (1u << 9)); /* no-pull, gpio, 2mA, OE=1 */
    MmUnmapIoSpace(p, 0x1000);
}

static VOID TlmmLog(PCSTR tag, ULONGLONG tile, ULONG pin)
{
    PUCHAR p = MapPhys(tile + 0x1000ull * pin, 0x1000);
    if (!p) return;
    LOG("tlmm %s gpio%lu ctl=%08X io=%08X", tag, pin, rr32(p, 0), rr32(p, 4));
    MmUnmapIoSpace(p, 0x1000);
}

/* ---- SPMI Helpers (PM8150 SID 0 GPIO3 @ 0xC200) ---- */
static LONG SpmiApid(PGPS_CTX ctx, USHORT ppid)
{
    if (ppid == 0x00C2u && ctx->SpmiApidCache >= 0) return ctx->SpmiApidCache;
    if (!ctx->SpmiCore) return -1;
    for (ULONG n = 0; 0x900 + 4 * n < SPMI_CORE_SZ; n++) {
        ULONG v = rr32(ctx->SpmiCore, 0x900 + 4 * n);
        if (v && ((v >> 8) & 0xFFFu) == ppid) {
            if (ppid == 0x00C2u) ctx->SpmiApidCache = (LONG)n;
            return (LONG)n;
        }
    }
    return -1;
}

static NTSTATUS SpmiRead1(PGPS_CTX ctx, UCHAR sid, USHORT addr, UCHAR *val)
{
    LONG apid = SpmiApid(ctx, (USHORT)((sid << 8) | (addr >> 8)));
    if (apid < 0 || !ctx->SpmiObs) return STATUS_NOT_FOUND;
    ULONG off = 0x80u * (ULONG)apid;
    rw32(ctx->SpmiObs, off + 0x00, (15u << 27) | ((addr & 0xFFu) << 4));
    ULONG st = 0;
    for (ULONG t = 0; t < 1000; t++) {
        st = rr32(ctx->SpmiObs, off + 0x08);
        if (st) break;
        KeStallExecutionProcessor(1);
    }
    if (!(st & 1u) || (st & 0xEu)) return STATUS_IO_DEVICE_ERROR;
    *val = (UCHAR)(rr32(ctx->SpmiObs, off + 0x18) & 0xFFu);
    return STATUS_SUCCESS;
}

static NTSTATUS SpmiWrite1(PGPS_CTX ctx, UCHAR sid, USHORT addr, UCHAR val)
{
    LONG apid = SpmiApid(ctx, (USHORT)((sid << 8) | (addr >> 8)));
    if (apid < 0 || !ctx->SpmiChn) return STATUS_NOT_FOUND;
    ULONG off = 0x10000u * (ULONG)apid;
    rw32(ctx->SpmiChn, off + 0x10, (ULONG)val);
    rw32(ctx->SpmiChn, off + 0x00, (0u << 27) | ((addr & 0xFFu) << 4)); /* PMIC_ARB_OP_EXT_WRITEL */
    ULONG st = 0;
    for (ULONG t = 0; t < 1000; t++) {
        st = rr32(ctx->SpmiChn, off + 0x08);
        if (st) break;
        KeStallExecutionProcessor(1);
    }
    if (!(st & 1u) || (st & 0xEu)) return STATUS_IO_DEVICE_ERROR;
    return STATUS_SUCCESS;
}

static VOID ConfigurePm8150Gpio3Clock(PGPS_CTX ctx)
{
    /* PM8150 SID 0, GPIO3 base = 0xC000 + 2 * 0x100 = 0xC200 */
    UCHAR regs[7] = {0};
    for (USHORT i = 0; i < 7; i++) {
        SpmiRead1(ctx, 0, (USHORT)(0xC240 + i), &regs[i]);
    }
    LOG("pm8150 gpio3 before: 40=%02X 41=%02X 42=%02X 43=%02X 44=%02X 45=%02X 46=%02X",
        regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6]);

    /* If not already enabled or not func1, configure LV/MV GPIO3:
     * 0x40 MODE_CTL: output (1)
     * 0x41 DIG_VIN_CTL: power-source 0
     * 0x42 DIG_PULL_CTL: NO_PULL (5)
     * 0x44 LV_MV_DIG_OUT_SOURCE_CTL: func1 (2)
     * 0x46 EN_CTL: enable (0x80)
     */
    LONG apid = SpmiApid(ctx, (0u << 8) | 0xC2u);
    NTSTATUS ws1 = SpmiWrite1(ctx, 0, 0xC241, 0x00);
    NTSTATUS ws2 = SpmiWrite1(ctx, 0, 0xC242, 0x05);
    NTSTATUS ws3 = SpmiWrite1(ctx, 0, 0xC244, 0x02);
    NTSTATUS ws4 = SpmiWrite1(ctx, 0, 0xC240, 0x01);
    NTSTATUS ws5 = SpmiWrite1(ctx, 0, 0xC246, 0x80);
    LOG("pm8150 gpio3 apid=%ld wr=(%08X,%08X,%08X,%08X,%08X)", apid, ws1, ws2, ws3, ws4, ws5);

    for (USHORT i = 0; i < 7; i++) {
        SpmiRead1(ctx, 0, (USHORT)(0xC240 + i), &regs[i]);
    }
    LOG("pm8150 gpio3 after : 40=%02X 41=%02X 42=%02X 43=%02X 44=%02X 45=%02X 46=%02X",
        regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6]);
}

/* ---- GCC Clock Setup for QUP0 SE5 (0x00994000) ---- */
static ULONG SetS5Clock(ULONG m, ULONG n, ULONG hz)
{
    PUCHAR rcg = MapPhys(GCC_RCG_PAGE, 0x1000);
    ULONG ok = 0;
    if (rcg) {
        volatile ULONG *r = (volatile ULONG *)(rcg + 0x600); /* gcc_qupv3_wrap0_s5_clk_src @ 0x17600 */
        ULONG dfs = READ_REGISTER_ULONG(r + 5);
        ULONG cfg0 = READ_REGISTER_ULONG(r + 1);
        ULONG t;
        if (!(dfs & 1)) {
            WRITE_REGISTER_ULONG(r + 2, m);
            WRITE_REGISTER_ULONG(r + 3, (~(n - m)) & 0xFFFF);
            WRITE_REGISTER_ULONG(r + 4, (~n) & 0xFFFF);
            WRITE_REGISTER_ULONG(r + 1, (cfg0 & ~0x37FFu) | 1u | (6u << 8) | 0x2000u);
            WRITE_REGISTER_ULONG(r, READ_REGISTER_ULONG(r) | 1u);
            for (t = 0; t < 500 && (READ_REGISTER_ULONG(r) & 1u); t++) KeStallExecutionProcessor(1);
            if (!(READ_REGISTER_ULONG(r) & 1u)) ok = hz;
        }
        LOG("s5 clock %lu Hz: cfg %08X -> %08X dfs %08X %s",
            hz, cfg0, READ_REGISTER_ULONG(r + 1), dfs, ok ? "ok" : "FAILED");
        MmUnmapIoSpace(rcg, 0x1000);
    }
    return ok;
}

static VOID UartSetup(PUCHAR se, ULONG div)
{
    ULONG v;
    if (rr32(se, SE_GENI_STATUS) & (1u << 12)) { rw32(se, SE_GENI_S_CMD_CTRL_REG, 1u << 1); KeStallExecutionProcessor(1000); }
    if (rr32(se, SE_GENI_STATUS) & 1u)         { rw32(se, SE_GENI_M_CMD_CTRL_REG, 1u << 1); KeStallExecutionProcessor(1000); }
    rw32(se, SE_GSI_EVENT_EN, 0);
    rw32(se, SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF);
    rw32(se, SE_GENI_S_IRQ_CLEAR, 0xFFFFFFFF);
    rw32(se, GENI_CGC_CTRL, rr32(se, GENI_CGC_CTRL) | 0x7F);
    rw32(se, SE_DMA_GENERAL_CFG, rr32(se, SE_DMA_GENERAL_CFG) | 0xF);
    rw32(se, GENI_OUTPUT_CTRL, 0x7F);
    rw32(se, GENI_FORCE_DEFAULT_REG, 1);
    rw32(se, SE_IRQ_EN, rr32(se, SE_IRQ_EN) | 0xC);
    rw32(se, SE_GENI_M_IRQ_EN, 0);
    rw32(se, SE_GENI_S_IRQ_EN, 0);
    rw32(se, SE_GENI_DMA_MODE_EN, rr32(se, SE_GENI_DMA_MODE_EN) & ~1u);
    rw32(se, SE_GENI_TX_PACKING_CFG0, 0x4380E);
    rw32(se, SE_GENI_TX_PACKING_CFG1, 0xC3E0E);
    rw32(se, SE_GENI_RX_PACKING_CFG0, 0x4380E);
    rw32(se, SE_GENI_RX_PACKING_CFG1, 0xC3E0E);
    v = (rr32(se, SE_HW_PARAM_1) >> 16) & 0x3F;
    if (v < 4) v = 16;
    rw32(se, SE_GENI_RX_WATERMARK_REG, 2);
    rw32(se, SE_GENI_RX_RFR_WATERMARK_REG, v - 2);
    rw32(se, SE_UART_RX_STALE_CNT, 10 * 16);
    rw32(se, SE_UART_LOOPBACK_CFG, 0);
    /* 8N1, ignore CTS (no hardware flow control for AG3335) */
    rw32(se, SE_UART_TX_TRANS_CFG, (rr32(se, SE_UART_TX_TRANS_CFG) & ~1u) | (1u << 1));
    rw32(se, SE_UART_RX_TRANS_CFG, rr32(se, SE_UART_RX_TRANS_CFG) & ~(1u << 3));
    rw32(se, SE_UART_TX_PARITY_CFG, rr32(se, SE_UART_TX_PARITY_CFG) & ~1u);
    rw32(se, SE_UART_RX_PARITY_CFG, rr32(se, SE_UART_RX_PARITY_CFG) & ~1u);
    rw32(se, SE_UART_TX_WORD_LEN, 8);
    rw32(se, SE_UART_RX_WORD_LEN, 8);
    rw32(se, SE_UART_TX_STOP_BIT_LEN, 0);
    rw32(se, SE_UART_MANUAL_RFR, 0);
    rw32(se, SE_GENI_CLK_SEL, 0);
    rw32(se, GENI_SER_M_CLK_CFG, 1u | (div << 4));
    rw32(se, GENI_SER_S_CLK_CFG, 1u | (div << 4));
    rw32(se, SE_GENI_S_CMD0, 1u << 27);
}

static VOID UartTx(PGPS_CTX ctx, const UCHAR *b, ULONG n)
{
    PUCHAR se = ctx->Se5;
    if (!se || !n) return;
    WdfWaitLockAcquire(ctx->TxLock, NULL);
    rw32(se, SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF);
    rw32(se, SE_UART_TX_TRANS_LEN, n);
    rw32(se, SE_GENI_M_CMD0, 1u << 27);
    for (ULONG i = 0; i < n; i += 4) {
        ULONG w = 0;
        for (ULONG t = 0; t < 4 && i + t < n; t++) w |= (ULONG)b[i + t] << (8 * t);
        for (ULONG t = 0; t < 20000 && (rr32(se, SE_GENI_TX_FIFO_STATUS) & 0x0FFFFFFF) >= 14; t++)
            KeStallExecutionProcessor(50);
        rw32(se, SE_GENI_TX_FIFOn, w);
    }
    for (ULONG t = 0; t < 20000 && !(rr32(se, SE_GENI_M_IRQ_STATUS) & 1u); t++)
        KeStallExecutionProcessor(50);
    if (!(rr32(se, SE_GENI_M_IRQ_STATUS) & 1u)) {
        rw32(se, SE_GENI_M_CMD_CTRL_REG, 1u << 2);
        KeStallExecutionProcessor(1000);
    }
    rw32(se, SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF);
    WdfWaitLockRelease(ctx->TxLock);
}

static VOID UartTxStr(PGPS_CTX ctx, PCSTR s)
{
    UartTx(ctx, (const UCHAR *)s, (ULONG)strlen(s));
}

/* ---- NMEA Checksum & Line Processing ---- */
static BOOLEAN ValidNmeaChecksum(PCSTR line, ULONG len)
{
    /* Expect "$...*HH" */
    if (len < 6 || line[0] != '$') return FALSE;
    ULONG star = 0;
    for (ULONG i = 1; i < len; i++) {
        if (line[i] == '*') { star = i; break; }
    }
    if (star == 0 || star + 2 >= len) return FALSE;
    UCHAR x = 0;
    for (ULONG i = 1; i < star; i++) x ^= (UCHAR)line[i];

    UCHAR hi = (UCHAR)line[star + 1], lo = (UCHAR)line[star + 2];
    UCHAR v1 = (hi >= '0' && hi <= '9') ? (hi - '0') : ((hi >= 'A' && hi <= 'F') ? (hi - 'A' + 10) : ((hi >= 'a' && hi <= 'f') ? (hi - 'a' + 10) : 0xFF));
    UCHAR v2 = (lo >= '0' && lo <= '9') ? (lo - '0') : ((lo >= 'A' && lo <= 'F') ? (lo - 'A' + 10) : ((lo >= 'a' && lo <= 'f') ? (lo - 'a' + 10) : 0xFF));
    if (v1 > 15 || v2 > 15) return FALSE;
    return x == (UCHAR)((v1 << 4) | v2);
}

static ULONG RxAvailLocked(PGPS_CTX ctx)
{
    if (ctx->RxHead >= ctx->RxTail) return ctx->RxHead - ctx->RxTail;
    return RX_RING_SIZE - ctx->RxTail + ctx->RxHead;
}

static VOID PushRxBytes(PGPS_CTX ctx, const UCHAR *data, ULONG len);

static VOID CompletePendingReads(PGPS_CTX ctx)
{
    WDFREQUEST req;
    while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->ReadQueue, &req))) {
        PVOID buf = NULL;
        size_t reqLen = 0;
        if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(req, 1, &buf, &reqLen))) {
            WdfRequestComplete(req, STATUS_INVALID_PARAMETER);
            continue;
        }
        ULONG avail, copied = 0;
        WdfSpinLockAcquire(ctx->Lock);
        avail = RxAvailLocked(ctx);
        if (avail == 0) {
            /* Requeue if still empty */
            WdfSpinLockRelease(ctx->Lock);
            if (!NT_SUCCESS(WdfRequestRequeue(req))) {
                WdfRequestComplete(req, STATUS_CANCELLED);
            }
            break;
        }
        ULONG toCopy = (avail < (ULONG)reqLen) ? avail : (ULONG)reqLen;
        for (ULONG i = 0; i < toCopy; i++) {
            ((UCHAR *)buf)[i] = ctx->RxRing[ctx->RxTail];
            ctx->RxTail = (ctx->RxTail + 1) % RX_RING_SIZE;
            copied++;
        }
        WdfSpinLockRelease(ctx->Lock);
        WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, copied);
    }
}

static VOID CompleteWaitRequests(PGPS_CTX ctx, ULONG events)
{
    WdfSpinLockAcquire(ctx->Lock);
    ctx->EventMask |= events;
    ULONG triggered = ctx->EventMask & ctx->WaitMask;
    WdfSpinLockRelease(ctx->Lock);

    if (triggered) {
        WDFREQUEST req;
        while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->WaitQueue, &req))) {
            PULONG out = NULL;
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID *)&out, NULL))) {
                WdfSpinLockAcquire(ctx->Lock);
                *out = ctx->EventMask & ctx->WaitMask;
                ctx->EventMask &= ~ctx->WaitMask;
                WdfSpinLockRelease(ctx->Lock);
                WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, sizeof(ULONG));
            } else {
                WdfRequestComplete(req, STATUS_INVALID_PARAMETER);
            }
        }
    }
}

static VOID PushRxBytes(PGPS_CTX ctx, const UCHAR *data, ULONG len)
{
    WdfSpinLockAcquire(ctx->Lock);
    for (ULONG i = 0; i < len; i++) {
        ULONG next = (ctx->RxHead + 1) % RX_RING_SIZE;
        if (next == ctx->RxTail) {
            ctx->RxTail = (ctx->RxTail + 1) % RX_RING_SIZE; /* drop oldest */
        }
        ctx->RxRing[ctx->RxHead] = data[i];
        ctx->RxHead = next;
    }
    WdfSpinLockRelease(ctx->Lock);

    CompletePendingReads(ctx);
    CompleteWaitRequests(ctx, SERIAL_EV_RXCHAR);
}

static VOID ProcessLine(PGPS_CTX ctx, PCSTR line, ULONG len)
{
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) len--;
    if (len == 0) return;

    if (strncmp(line, "$PAIR001,002,0", 14) == 0) {
        ctx->SawAck002 = TRUE;
        LOG("ACK $PAIR002 ok: %.*s", len, line);
    } else if (strncmp(line, "$PAIR021,", 9) == 0) {
        LOG("FW version: %.*s", len, line);
    } else if (strncmp(line, "$PAIR001,", 9) == 0) {
        LOG("PAIR ACK: %.*s", len, line);
    }

    /* Forward valid $G* NMEA sentences to COM port */
    if (len >= 6 && line[0] == '$' && line[1] == 'G' && ValidNmeaChecksum(line, len)) {
        CHAR out[LINE_BUF_SIZE + 4];
        if (len + 2 < sizeof(out)) {
            RtlCopyMemory(out, line, len);
            out[len] = '\r';
            out[len + 1] = '\n';
            PushRxBytes(ctx, (const UCHAR *)out, len + 2);
            ctx->NmeaCount++;
            KeQueryTickCount(&ctx->LastNmeaTick);
            if (ctx->NmeaCount <= 10 || (ctx->NmeaCount % 35) == 0) {
                LOG("nmea[%lu]: %.*s", ctx->NmeaCount, len, line);
            }
        }
    } else {
        ctx->DebugDropped++;
    }
}

static VOID DrainUartRx(PGPS_CTX ctx)
{
    PUCHAR se = ctx->Se5;
    if (!se) return;
    ULONG st = rr32(se, SE_GENI_RX_FIFO_STATUS);
    ULONG wc = st & 0x1FFFFFFu;
    if (!wc) return;

    for (ULONG i = 0; i < wc; i++) {
        ULONG w = rr32(se, SE_GENI_RX_FIFOn);
        ULONG nb = 4;
        if (i == wc - 1 && (st & 0x80000000u)) {
            nb = (st >> 28) & 7u;
            if (!nb) nb = 4;
        }
        for (ULONG k = 0; k < nb; k++) {
            CHAR ch = (CHAR)((w >> (8 * k)) & 0xFF);
            ctx->RawRxBytes++;

            if (ch == '\n') {
                ctx->LineBuf[ctx->LineLen] = '\0';
                ProcessLine(ctx, ctx->LineBuf, ctx->LineLen);
                ctx->LineLen = 0;
            } else if (ch != '\r') {
                if (ctx->LineLen + 1 < LINE_BUF_SIZE) {
                    ctx->LineBuf[ctx->LineLen++] = ch;
                } else {
                    ctx->LineLen = 0;
                }
            }
        }
    }
    rw32(se, SE_GENI_S_IRQ_CLEAR, 0xFFFFFFFF);
}

/* ---- Power Cycle + Init Sequence ---- */
static VOID GpsPowerOff(PGPS_CTX ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    TlmmSetOut(TLMM_WEST, 158, 0);  /* GPS_EN = 0 */
    TlmmSetOut(TLMM_SOUTH, 46, 0);  /* GPS LDO = 0 */
}

static VOID GpsPowerOn(PGPS_CTX ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    TlmmSetOut(TLMM_SOUTH, 46, 1);  /* GPS LDO = 1 */
    MsSleep(10);
    TlmmSetOut(TLMM_WEST, 158, 1);  /* GPS_EN = 1 */
}

static BOOLEAN InitChipOnce(PGPS_CTX ctx, ULONG attempt)
{
    LOG("init attempt %lu/4: power cycle...", attempt);
    GpsPowerOff(ctx);
    MsSleep(150);

    ctx->SawAck002 = FALSE;
    ctx->SawRuntimeInit = FALSE;
    ctx->LineLen = 0;
    DrainUartRx(ctx);

    GpsPowerOn(ctx);

    /* Send $PAIR002 every 60 ms within 900 ms boot window */
    for (ULONG elapsed = 0; elapsed < 1200 && !ctx->StopThread; elapsed += 60) {
        UartTxStr(ctx, "$PAIR002*38\r\n");
        for (ULONG s = 0; s < 6; s++) {
            DrainUartRx(ctx);
            if (ctx->SawAck002) break;
            MsSleep(10);
        }
        if (ctx->SawAck002) break;
    }

    if (!ctx->SawAck002) {
        LOG("init attempt %lu: no $PAIR002 ACK (ios=%08X st=%08X s_irq=%08X raw=%lu)",
            attempt, rr32(ctx->Se5, SE_GENI_IOS), rr32(ctx->Se5, SE_GENI_STATUS),
            rr32(ctx->Se5, SE_GENI_S_IRQ_STATUS), ctx->RawRxBytes);
        if (attempt == 1) {
            TlmmLog("poweron ldo   ", TLMM_SOUTH, 46);
            TlmmLog("poweron gps_en", TLMM_WEST, 158);
        }
        return FALSE;
    }

    /* Runtime constellation / NMEA / cold-start setup (from airoha-gnssd.c) */
    UartTxStr(ctx, "$PAIR021*39\r\n");
    MsSleep(30); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR066,1,1,1,1,0,0*3A\r\n");
    MsSleep(30); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR062,0,1*3F\r\n");
    MsSleep(20); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR062,1,1*3E\r\n");
    MsSleep(20); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR062,2,1*3D\r\n");
    MsSleep(20); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR062,3,1*3C\r\n");
    MsSleep(20); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR062,4,1*3B\r\n");
    MsSleep(20); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR062,5,1*3A\r\n");
    MsSleep(20); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR062,6,1*39\r\n");
    MsSleep(20); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR086,0*28\r\n");
    MsSleep(20); DrainUartRx(ctx);
    UartTxStr(ctx, "$PAIR003*39\r\n"); /* Cold start */
    MsSleep(30); DrainUartRx(ctx);

    ctx->SawRuntimeInit = TRUE;
    KeQueryTickCount(&ctx->LastNmeaTick);
    LOG("runtime init sent: PAIR021/066/062/086/003-cold");
    return TRUE;
}

static BOOLEAN SetupHardware(PGPS_CTX ctx)
{
    PUCHAR gcc, wrap;
    ULONG qver, samp, sclk, fw;

    TlmmLog("before uart_tx", TLMM_NORTH, 14);
    TlmmLog("before uart_rx", TLMM_NORTH, 15);
    TlmmLog("before ldo    ", TLMM_SOUTH, 46);
    TlmmLog("before gps_en ", TLMM_WEST, 158);

    /* 1. Configure TLMM QUP5 UART pins (GPIO 12,13,14,15 func=1 qup5, 2mA, no-pull) */
    for (ULONG p = 12; p <= 15; p++) {
        TlmmSetFunc(TLMM_NORTH, p, 1u, 0u, 0u);
    }

    /* 2. Configure PM8150 GPIO3 GPS clock */
    ConfigurePm8150Gpio3Clock(ctx);

    /* 3. Vote GCC_QUPV3_WRAP0_S5_CLK (0x152008 bit 15) & set RCG to 921600*samp */
    gcc = MapPhys(GCC_VOTE_PAGE, 0x1000);
    if (!gcc) { LOG("map gcc failed"); return FALSE; }
    rw32(gcc, 0x8, rr32(gcc, 0x8) | (1u << 15));
    KeStallExecutionProcessor(100);
    MmUnmapIoSpace(gcc, 0x1000);

    wrap = MapPhys(QUP0_WRAP, 0x1000);
    qver = wrap ? rr32(wrap, 0x4) : 0;
    if (wrap) MmUnmapIoSpace(wrap, 0x1000);
    samp = (qver >= 0x20050000) ? 16 : 32;
    LOG("qup0 wrap ver=%08X samp=%lu", qver, samp);

    /* 29,491,200 Hz = 300MHz * 1536 / 15625 -> div=2 for samp=16, div=1 for samp=32 */
    sclk = SetS5Clock(1536u, 15625u, 29491200u);
    if (!sclk) return FALSE;

    ctx->Se5 = MapPhys(SE5_BASE, SE5_SIZE);
    if (!ctx->Se5) { LOG("map se5 failed"); return FALSE; }
    fw = rr32(ctx->Se5, GENI_FW_REVISION_RO);
    LOG("se5 fw_rev=%08X", fw);
    if (((fw >> 8) & 0xFF) != 2) {
        LOG("se5 is NOT UART firmware (%08X) - abort", fw);
        MmUnmapIoSpace(ctx->Se5, SE5_SIZE);
        ctx->Se5 = NULL;
        return FALSE;
    }

    UartSetup(ctx->Se5, sclk / (921600u * samp));
    return TRUE;
}

static BOOLEAN GpsIsEnabled(VOID)
{
    UNICODE_STRING keyPath, valName;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG resLen = 0;
    BOOLEAN enabled = FALSE;

    RtlInitUnicodeString(&keyPath, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\elish-gps\\Parameters");
    InitializeObjectAttributes(&oa, &keyPath, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&hKey, KEY_READ, &oa))) {
        return FALSE;
    }

    RtlInitUnicodeString(&valName, L"Enabled");
    if (NT_SUCCESS(ZwQueryValueKey(hKey, &valName, KeyValuePartialInformation, buf, sizeof(buf), &resLen))) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
        if (info->Type == REG_DWORD && info->DataLength == sizeof(ULONG)) {
            enabled = (*(PULONG)info->Data != 0);
        }
    }
    ZwClose(hKey);
    return enabled;
}

static VOID GpsWorkerThread(PVOID Context)
{
    PGPS_CTX ctx = (PGPS_CTX)Context;
    BOOLEAN hwActive = FALSE;
    LOG("worker thread started (default OFF; set Services\\elish-gps\\Parameters\\Enabled=1 to start)");

    while (!ctx->StopThread) {
        if (!GpsIsEnabled()) {
            if (hwActive) {
                LOG("disabled via registry switch - powering off GNSS");
                GpsPowerOff(ctx);
                if (ctx->Se5) { MmUnmapIoSpace(ctx->Se5, SE5_SIZE); ctx->Se5 = NULL; }
                ctx->Initialized = FALSE;
                hwActive = FALSE;
            }
            MsSleep(500);
            continue;
        }

        if (!hwActive) {
            LOG("enabled via registry switch - powering on GNSS");
            if (!SetupHardware(ctx)) {
                LOG("SetupHardware failed!");
                MsSleep(1000);
                continue;
            }
            hwActive = TRUE;
            ctx->Initialized = FALSE;
            for (ULONG attempt = 1; attempt <= 4 && !ctx->StopThread && GpsIsEnabled(); attempt++) {
                if (InitChipOnce(ctx, attempt)) {
                    ctx->Initialized = TRUE;
                    break;
                }
                MsSleep(300);
            }
        }

        DrainUartRx(ctx);

        if (ctx->ForceReinit) {
            ctx->ForceReinit = FALSE;
            for (ULONG attempt = 1; attempt <= 4 && !ctx->StopThread && GpsIsEnabled(); attempt++) {
                if (InitChipOnce(ctx, attempt)) {
                    ctx->Initialized = TRUE;
                    break;
                }
            }
        }

        /* Health check: if no NMEA for 20s after init, re-init */
        if (ctx->Initialized) {
            LARGE_INTEGER now;
            KeQueryTickCount(&now);
            ULONG inc = KeQueryTimeIncrement();
            ULONGLONG ms = ((ULONGLONG)(now.QuadPart - ctx->LastNmeaTick.QuadPart) * inc) / 10000ull;
            if (ms > 20000) {
                LOG("no NMEA for %llu ms (dropped=%lu), re-initializing", ms, ctx->DebugDropped);
                ctx->Initialized = FALSE;
                for (ULONG attempt = 1; attempt <= 4 && !ctx->StopThread && GpsIsEnabled(); attempt++) {
                    if (InitChipOnce(ctx, attempt)) {
                        ctx->Initialized = TRUE;
                        break;
                    }
                }
            }
        }

        MsSleep(20);
    }

    if (hwActive) {
        GpsPowerOff(ctx);
    }
    LOG("worker thread exiting");
}

/* ---- WDF / Serial Port Interface ---- */
static VOID RegisterComPortNames(PGPS_CTX ctx)
{
    WDFKEY key = NULL;
    NTSTATUS st = WdfDeviceOpenRegistryKey(ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
    UNICODE_STRING valName, portUs;
    WCHAR buf[32] = {0};
    portUs.Buffer = buf;
    portUs.Length = 0;
    portUs.MaximumLength = sizeof(buf);

    if (NT_SUCCESS(st)) {
        RtlInitUnicodeString(&valName, L"PortName");
        st = WdfRegistryQueryUnicodeString(key, &valName, NULL, &portUs);
        WdfRegistryClose(key);
    }
    if (!NT_SUCCESS(st) || portUs.Length == 0) {
        RtlStringCchCopyW(ctx->PortName, RTL_NUMBER_OF(ctx->PortName), L"COM9");
    } else {
        RtlStringCchCopyNW(ctx->PortName, RTL_NUMBER_OF(ctx->PortName), portUs.Buffer, portUs.Length / sizeof(WCHAR));
    }

    RtlStringCchPrintfW(ctx->DosLinkName, RTL_NUMBER_OF(ctx->DosLinkName), L"\\DosDevices\\%ws", ctx->PortName);

    UNICODE_STRING devName, dosName;
    RtlInitUnicodeString(&devName, L"\\Device\\ElishGps0");
    RtlInitUnicodeString(&dosName, ctx->DosLinkName);
    st = IoCreateSymbolicLink(&dosName, &devName);
    if (NT_SUCCESS(st)) {
        ctx->DosLinkCreated = TRUE;
        RtlWriteRegistryValue(RTL_REGISTRY_DEVICEMAP, L"SERIALCOMM", L"\\Device\\ElishGps0",
                              REG_SZ, ctx->PortName, (ULONG)((wcslen(ctx->PortName) + 1) * sizeof(WCHAR)));
        ctx->SerialCommCreated = TRUE;
        LOG("COM port registered: %ws (\\Device\\ElishGps0)", ctx->PortName);
    } else {
        LOG("IoCreateSymbolicLink(%ws) failed st=%08X", ctx->DosLinkName, st);
    }

    WdfDeviceCreateDeviceInterface(ctx->Device, &GUID_DEVINTERFACE_COMPORT, NULL);
}

static VOID GpsIoRead(WDFQUEUE Queue, WDFREQUEST Request, size_t Length)
{
    PGPS_CTX ctx = GpsGetCtx(WdfIoQueueGetDevice(Queue));
    PVOID buf = NULL;
    NTSTATUS st = WdfRequestRetrieveOutputBuffer(Request, 1, &buf, NULL);
    if (!NT_SUCCESS(st)) {
        WdfRequestComplete(Request, st);
        return;
    }

    WdfSpinLockAcquire(ctx->Lock);
    ULONG avail = RxAvailLocked(ctx);
    if (avail > 0) {
        ULONG toCopy = (avail < (ULONG)Length) ? avail : (ULONG)Length;
        for (ULONG i = 0; i < toCopy; i++) {
            ((UCHAR *)buf)[i] = ctx->RxRing[ctx->RxTail];
            ctx->RxTail = (ctx->RxTail + 1) % RX_RING_SIZE;
        }
        WdfSpinLockRelease(ctx->Lock);
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, toCopy);
        return;
    }
    /* Return immediately if ReadIntervalTimeout == MAXULONG and multipliers == 0 */
    BOOLEAN immediate = (ctx->Timeouts.ReadIntervalTimeout == MAXULONG &&
                         ctx->Timeouts.ReadTotalTimeoutMultiplier == 0 &&
                         ctx->Timeouts.ReadTotalTimeoutConstant == 0);
    WdfSpinLockRelease(ctx->Lock);

    if (immediate) {
        WdfRequestCompleteWithInformation(Request, STATUS_TIMEOUT, 0);
        return;
    }
    st = WdfRequestForwardToIoQueue(Request, ctx->ReadQueue);
    if (!NT_SUCCESS(st)) WdfRequestComplete(Request, st);
}

static VOID GpsIoWrite(WDFQUEUE Queue, WDFREQUEST Request, size_t Length)
{
    PGPS_CTX ctx = GpsGetCtx(WdfIoQueueGetDevice(Queue));
    PVOID buf = NULL;
    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, 1, &buf, NULL))) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    if (Length > 0 && Length <= 4096) {
        UartTx(ctx, (const UCHAR *)buf, (ULONG)Length);
    }
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, Length);
}

static VOID GpsIoDeviceControl(WDFQUEUE Queue, WDFREQUEST Request,
                               size_t OutLen, size_t InLen, ULONG Code)
{
    PGPS_CTX ctx = GpsGetCtx(WdfIoQueueGetDevice(Queue));
    NTSTATUS st = STATUS_SUCCESS;
    ULONG info = 0;
    PVOID buf = NULL;

    UNREFERENCED_PARAMETER(OutLen);
    UNREFERENCED_PARAMETER(InLen);

    switch (Code) {
    case IOCTL_SERIAL_SET_BAUD_RATE:
        if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_BAUD_RATE), &buf, NULL))) {
            ctx->BaudRate = *(PSERIAL_BAUD_RATE)buf;
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_GET_BAUD_RATE:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_BAUD_RATE), &buf, NULL))) {
            *(PSERIAL_BAUD_RATE)buf = ctx->BaudRate;
            info = sizeof(SERIAL_BAUD_RATE);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_SET_LINE_CONTROL:
        if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_LINE_CONTROL), &buf, NULL))) {
            ctx->LineControl = *(PSERIAL_LINE_CONTROL)buf;
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_GET_LINE_CONTROL:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_LINE_CONTROL), &buf, NULL))) {
            *(PSERIAL_LINE_CONTROL)buf = ctx->LineControl;
            info = sizeof(SERIAL_LINE_CONTROL);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_SET_TIMEOUTS:
        if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_TIMEOUTS), &buf, NULL))) {
            ctx->Timeouts = *(PSERIAL_TIMEOUTS)buf;
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_GET_TIMEOUTS:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_TIMEOUTS), &buf, NULL))) {
            *(PSERIAL_TIMEOUTS)buf = ctx->Timeouts;
            info = sizeof(SERIAL_TIMEOUTS);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_SET_HANDFLOW:
        if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_HANDFLOW), &buf, NULL))) {
            ctx->HandFlow = *(PSERIAL_HANDFLOW)buf;
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_GET_HANDFLOW:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_HANDFLOW), &buf, NULL))) {
            *(PSERIAL_HANDFLOW)buf = ctx->HandFlow;
            info = sizeof(SERIAL_HANDFLOW);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_SET_CHARS:
        if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(SERIAL_CHARS), &buf, NULL))) {
            ctx->SpecialChars = *(PSERIAL_CHARS)buf;
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_GET_CHARS:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_CHARS), &buf, NULL))) {
            *(PSERIAL_CHARS)buf = ctx->SpecialChars;
            info = sizeof(SERIAL_CHARS);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_GET_COMMSTATUS:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_STATUS), &buf, NULL))) {
            PSERIAL_STATUS ss = (PSERIAL_STATUS)buf;
            RtlZeroMemory(ss, sizeof(*ss));
            WdfSpinLockAcquire(ctx->Lock);
            ss->AmountInInQueue = RxAvailLocked(ctx);
            WdfSpinLockRelease(ctx->Lock);
            info = sizeof(SERIAL_STATUS);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_GET_MODEMSTATUS:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), &buf, NULL))) {
            *(PULONG)buf = SERIAL_CTS_STATE | SERIAL_DSR_STATE | SERIAL_DCD_STATE;
            info = sizeof(ULONG);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_PURGE:
        if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), &buf, NULL))) {
            ULONG flags = *(PULONG)buf;
            if (flags & SERIAL_PURGE_RXCLEAR) {
                WdfSpinLockAcquire(ctx->Lock);
                ctx->RxHead = ctx->RxTail = 0;
                WdfSpinLockRelease(ctx->Lock);
            }
            if (flags & SERIAL_PURGE_RXABORT) {
                WDFREQUEST r;
                while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->ReadQueue, &r))) {
                    WdfRequestComplete(r, STATUS_CANCELLED);
                }
            }
        }
        break;
    case IOCTL_SERIAL_SET_WAIT_MASK:
        if (NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), &buf, NULL))) {
            WdfSpinLockAcquire(ctx->Lock);
            ctx->WaitMask = *(PULONG)buf;
            ctx->EventMask = 0;
            WdfSpinLockRelease(ctx->Lock);
            {
                WDFREQUEST r;
                while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->WaitQueue, &r))) {
                    WdfRequestComplete(r, STATUS_CANCELLED);
                }
            }
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_GET_WAIT_MASK:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), &buf, NULL))) {
            *(PULONG)buf = ctx->WaitMask;
            info = sizeof(ULONG);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_WAIT_ON_MASK:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), &buf, NULL))) {
            WdfSpinLockAcquire(ctx->Lock);
            ULONG trig = ctx->EventMask & ctx->WaitMask;
            if (trig) {
                *(PULONG)buf = trig;
                ctx->EventMask &= ~ctx->WaitMask;
                WdfSpinLockRelease(ctx->Lock);
                info = sizeof(ULONG);
                break;
            }
            WdfSpinLockRelease(ctx->Lock);
            st = WdfRequestForwardToIoQueue(Request, ctx->WaitQueue);
            if (NT_SUCCESS(st)) return;
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_SET_QUEUE_SIZE:
    case IOCTL_SERIAL_SET_DTR:
    case IOCTL_SERIAL_CLR_DTR:
    case IOCTL_SERIAL_SET_RTS:
    case IOCTL_SERIAL_CLR_RTS:
    case IOCTL_SERIAL_SET_BREAK_OFF:
    case IOCTL_SERIAL_SET_BREAK_ON:
    case IOCTL_SERIAL_RESET_DEVICE:
        st = STATUS_SUCCESS;
        break;
    case IOCTL_SERIAL_GET_PROPERTIES:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(SERIAL_COMMPROP), &buf, NULL))) {
            PSERIAL_COMMPROP cp = (PSERIAL_COMMPROP)buf;
            RtlZeroMemory(cp, sizeof(*cp));
            cp->PacketLength = sizeof(SERIAL_COMMPROP);
            cp->PacketVersion = 2;
            cp->ServiceMask = SERIAL_SP_SERIALCOMM;
            cp->MaxTxQueue = 4096;
            cp->MaxRxQueue = RX_RING_SIZE;
            cp->MaxBaud = SERIAL_BAUD_USER;
            cp->ProvSubType = SERIAL_SP_RS232;
            cp->ProvCapabilities = SERIAL_PCF_DTRDSR | SERIAL_PCF_RTSCTS | SERIAL_PCF_CD |
                                   SERIAL_PCF_PARITY_CHECK | SERIAL_PCF_SETXCHAR |
                                   SERIAL_PCF_INTTIMEOUTS | SERIAL_PCF_TOTALTIMEOUTS;
            cp->SettableParams = SERIAL_SP_PARITY | SERIAL_SP_BAUD | SERIAL_SP_DATABITS |
                                 SERIAL_SP_STOPBITS | SERIAL_SP_HANDSHAKING |
                                 SERIAL_SP_PARITY_CHECK;
            cp->SettableBaud = SERIAL_BAUD_USER | SERIAL_BAUD_115200 | SERIAL_BAUD_9600;
            cp->SettableData = SERIAL_DATABITS_8 | SERIAL_DATABITS_7;
            cp->SettableStopParity = SERIAL_STOPBITS_10 | SERIAL_PARITY_NONE;
            cp->CurrentTxQueue = 4096;
            cp->CurrentRxQueue = RX_RING_SIZE;
            info = sizeof(SERIAL_COMMPROP);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_GET_DTRRTS:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), &buf, NULL))) {
            *(PULONG)buf = SERIAL_DTR_STATE | SERIAL_RTS_STATE;
            info = sizeof(ULONG);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    case IOCTL_SERIAL_CONFIG_SIZE:
        if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), &buf, NULL))) {
            *(PULONG)buf = 0;
            info = sizeof(ULONG);
        } else st = STATUS_BUFFER_TOO_SMALL;
        break;
    default:
        LOG("unhandled serial ioctl 0x%08X", Code);
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(Request, st, info);
}

static NTSTATUS GpsD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(PreviousState);
    PGPS_CTX ctx = GpsGetCtx(Device);

    if (!ctx->SpmiCore) ctx->SpmiCore = MapPhys(SPMI_CORE_PA, SPMI_CORE_SZ);
    if (!ctx->SpmiObs)  ctx->SpmiObs  = MapPhys(SPMI_OBS_PA, SPMI_OBS_SZ);
    if (!ctx->SpmiChn)  ctx->SpmiChn  = MapPhys(SPMI_CHNLS_PA, SPMI_CHNLS_SZ);

    if (!ctx->DosLinkCreated) {
        RegisterComPortNames(ctx);
    }

    if (!ctx->ThreadObj) {
        HANDLE hThread = NULL;
        ctx->StopThread = FALSE;
        NTSTATUS st = PsCreateSystemThread(&hThread, THREAD_ALL_ACCESS, NULL, NULL, NULL, GpsWorkerThread, ctx);
        if (NT_SUCCESS(st)) {
            ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, NULL, KernelMode, (PVOID *)&ctx->ThreadObj, NULL);
            ZwClose(hThread);
        } else {
            LOG("PsCreateSystemThread failed st=%08X", st);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS GpsD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(TargetState);
    PGPS_CTX ctx = GpsGetCtx(Device);

    if (ctx->ThreadObj) {
        ctx->StopThread = TRUE;
        KeWaitForSingleObject(ctx->ThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ctx->ThreadObj);
        ctx->ThreadObj = NULL;
    }
    if (ctx->Se5)      { MmUnmapIoSpace(ctx->Se5, SE5_SIZE);          ctx->Se5 = NULL; }
    if (ctx->SpmiCore) { MmUnmapIoSpace(ctx->SpmiCore, SPMI_CORE_SZ); ctx->SpmiCore = NULL; }
    if (ctx->SpmiObs)  { MmUnmapIoSpace(ctx->SpmiObs, SPMI_OBS_SZ);   ctx->SpmiObs = NULL; }
    if (ctx->SpmiChn)  { MmUnmapIoSpace(ctx->SpmiChn, SPMI_CHNLS_SZ); ctx->SpmiChn = NULL; }
    if (ctx->DosLinkCreated) {
        UNICODE_STRING dos;
        RtlInitUnicodeString(&dos, ctx->DosLinkName);
        IoDeleteSymbolicLink(&dos);
        ctx->DosLinkCreated = FALSE;
    }
    if (ctx->SerialCommCreated) {
        RtlDeleteRegistryValue(RTL_REGISTRY_DEVICEMAP, L"SERIALCOMM", L"\\Device\\ElishGps0");
        ctx->SerialCommCreated = FALSE;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS GpsDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);
    NTSTATUS st;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDFDEVICE dev;
    PGPS_CTX ctx;
    UNICODE_STRING devName;

    RtlInitUnicodeString(&devName, L"\\Device\\ElishGps0");
    WdfDeviceInitAssignName(DeviceInit, &devName);
    WdfDeviceInitSetDeviceType(DeviceInit, FILE_DEVICE_SERIAL_PORT);
    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = GpsD0Entry;
    pnp.EvtDeviceD0Exit  = GpsD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, GPS_CTX);
    st = WdfDeviceCreate(&DeviceInit, &attrs, &dev);
    if (!NT_SUCCESS(st)) return st;

    ctx = GpsGetCtx(dev);
    RtlZeroMemory(ctx, sizeof(*ctx));
    ctx->Device = dev;
    ctx->BaudRate.BaudRate = 921600;
    ctx->LineControl.WordLength = 8;
    ctx->LineControl.StopBits = STOP_BIT_1;
    ctx->LineControl.Parity = NO_PARITY;
    ctx->SpmiApidCache = -1;

    WdfSpinLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->Lock);
    WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->TxLock);

    WDF_IO_QUEUE_CONFIG qcfg;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoRead          = GpsIoRead;
    qcfg.EvtIoWrite         = GpsIoWrite;
    qcfg.EvtIoDeviceControl = GpsIoDeviceControl;
    st = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->IoQueue);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    st = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->ReadQueue);
    if (!NT_SUCCESS(st)) return st;

    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    st = WdfIoQueueCreate(dev, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->WaitQueue);
    if (!NT_SUCCESS(st)) return st;

    RegisterComPortNames(ctx);
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, GpsDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
