/*
 * elishbatt - dual-cell battery miniclass & charger driver for Xiaomi Pad 5 Pro (elish).
 *
 * 1) Primary telemetry: Dual TI bq27z561 fuel gauges (0x55) via TLMM bit-bang I2C:
 *      - Cell 0: QUP0 SE0 (GPIO 28 SDA, GPIO 29 SCL, TLMM North)
 *      - Cell 1: QUP1 SE5 (GPIO 36 SDA, GPIO 37 SCL, TLMM South)
 *    Falls back to PM8150B FG (SPMI SID 2 @0x4000) if I2C gauges are unavailable.
 * 2) Charger control:
 *      - PM8150B SMB5 (SPMI SID 2 @0x1000/0x1300) with SOC/thermal-stepped curve.
 *      - FastCharge=3 (curve/pps): PM8150B PDPHY (@0x1700) 11V PPS Sink negotiation
 *        with <=8s keep-alive + dual bq25970 charge pumps (0x65/0x66 on GPIO 44/45).
 *
 * Binds to the ELISH\PM8150B_BATT child PDO created by elishpwr.
 */
#include <ntddk.h>
#include <wdf.h>
#include <batclass.h>
#include <ntstrsafe.h>

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "elishbatt: " fmt "\n", __VA_ARGS__)

#define SPMI_CORE       0x0c440000ull
#define SPMI_CORE_SZ    0x1100
#define SPMI_OBS        0x0e600000ull
#define SPMI_OBS_SZ     0x10000
#define SPMI_CHNLS_PA   0x0c600000ull
#define SPMI_CHN_SZ     0x10000u

#define TLMM_SOUTH_PA   0x0f500000ull
#define TLMM_NORTH_PA   0x0f900000ull
#define TLMM_TILE_SZ    0x00100000u
#define GPIO_CFG(pin)   ((pin) * 0x1000u)
#define GPIO_IO(pin)    ((pin) * 0x1000u + 4u)
#define CFG_OUTPUT      (1u << 9)

/* I2C addresses & bq27z561 registers */
#define BQ27_ADDR       0x55u
#define BQ27_REG_TEMP   0x06u   /* 0.1 K, u16 LE */
#define BQ27_REG_VOLT   0x08u   /* mV, u16 LE */
#define BQ27_REG_FLAGS  0x0Au   /* Flags, u16 LE */
#define BQ27_REG_RC     0x10u   /* RemainingCapacity, mAh, u16 LE */
#define BQ27_REG_FCC    0x12u   /* FullChargeCapacity, mAh, u16 LE */
#define BQ27_REG_AI     0x14u   /* AverageCurrent, mA, s16 LE (+ = charge, - = discharge) */
#define BQ27_REG_CYCT   0x2Au   /* CycleCount, u16 LE */
#define BQ27_REG_SOC    0x2Cu   /* RelativeStateOfCharge, %, u16 LE */

/* Dual bq25970 / sc8551 charge pumps (QUP2 SE1: GPIO 44/45, TLMM South) */
#define BQ2597X_MASTER_ADDR     0x65u
#define BQ2597X_SLAVE_ADDR      0x66u
#define BQ2597X_REG_BAT_OVP     0x00u
#define BQ2597X_REG_BAT_OVP_ALM 0x01u
#define BQ2597X_REG_BAT_OCP     0x02u
#define BQ2597X_REG_BAT_OCP_ALM 0x03u
#define BQ2597X_REG_BAT_UCP_ALM 0x04u
#define BQ2597X_REG_AC_OVP      0x05u
#define BQ2597X_REG_BUS_OVP     0x06u
#define BQ2597X_REG_BUS_OVP_ALM 0x07u
#define BQ2597X_REG_BUS_OCP     0x08u
#define BQ2597X_REG_BUS_OCP_ALM 0x09u
#define BQ2597X_REG_STAT        0x0Au
#define BQ2597X_REG_CTRL        0x0Bu
#define BQ2597X_REG_CHG_CTRL    0x0Cu
#define BQ2597X_REG_DEV_ID      0x13u
#define BQ2597X_REG_ADC_CTRL    0x14u
#define BQ2597X_REG_ADC_FN_DIS  0x15u
#define BQ2597X_REG_VBUS_ADC1   0x18u
#define BQ2597X_REG_VBUS_ADC0   0x19u
#define BQ2597X_REG_REG_CTRL    0x2Bu
#define BQ2597X_REG_REG_TH      0x2Cu
#define BQ2597X_REG_DG_CTRL     0x2Eu
#define SC8551_REG_ADC_IMP      0x34u

/* PM8150B PDPHY (@0x1700) registers */
#define PDPHY_BASE              0x1700u
#define PDPHY_INT_LATCHED_CLR   0x1714u
#define PDPHY_INT_LATCHED_STS   0x1718u
#define PDPHY_MSG_CONFIG        0x1740u
#define PDPHY_TX_SIZE           0x1742u
#define PDPHY_TX_CONTROL        0x1744u
#define PDPHY_EN_CONTROL        0x1746u
#define PDPHY_RX_SIZE           0x1748u
#define PDPHY_RX_STATUS         0x174Au
#define PDPHY_RX_ACKNOWLEDGE    0x174Bu
#define PDPHY_FRAME_FILTER      0x174Cu
#define PDPHY_TX_BUFFER_HDR     0x1760u
#define PDPHY_TX_BUFFER_DATA    0x1762u
#define PDPHY_RX_BUFFER         0x1780u

#define PD_IRQ_SIG_RX           (1u << 1)
#define PD_IRQ_MSG_TX           (1u << 2)
#define PD_IRQ_MSG_RX           (1u << 3)
#define PD_IRQ_MSG_TX_FAIL      (1u << 4)
#define PD_IRQ_MSG_TX_DISCARD   (1u << 5)

#define PD_REV20                1u
#define PD_REV30                2u
#define PD_CTRL_GOODCRC         0x01u
#define PD_CTRL_ACCEPT          0x03u
#define PD_CTRL_REJECT          0x04u
#define PD_CTRL_PS_RDY          0x06u
#define PD_CTRL_GET_SRC_CAP     0x07u
#define PD_DATA_SOURCE_CAP      0x01u
#define PD_DATA_REQUEST         0x02u

#define PPS_TARGET_MV           11000u
#define PPS_MAX_MA              4500u
#define PPS_HIGH_SOC_MA         1000u
#define PPS_SOC_HIGH_PCT        90u
#define PPS_PUMP_SOC_MAX        96u
#define PPS_SOC_MAX             97u
#define PPS_TEMP_ABORT_DC       415     /* 41.5 C */
#define PPS_KEEPALIVE_MS        7000u
#define PPS_VBUS_MIN_MV         6500u

#define DESIGN_MWH      33200u  /* elish.dtb //battery: 33.2 Wh (8600 mAh * 3.87 V) */
#define DESIGN_MV       3870u   /* nominal */
#define POLL_MS         15000

typedef struct _I2C_BUS_DESC {
    UCHAR tile;     /* 0 = North, 1 = South */
    ULONG sdaPin;
    ULONG sclPin;
} I2C_BUS_DESC;

static const I2C_BUS_DESC g_i2cBuses[3] = {
    { 0, 28u, 29u }, /* Bus 0: bq27z561-0 (QUP0 SE0, North) */
    { 1, 36u, 37u }, /* Bus 1: bq27z561-1 (QUP1 SE5, South) */
    { 1, 44u, 45u }, /* Bus 2: bq25970 master/slave (QUP2 SE1, South) */
};

typedef struct _CELL_SAMPLE {
    BOOLEAN ok;
    ULONG   mV;
    LONG    mA;         /* + = charging, - = discharging */
    LONG    tempDeciC;
    ULONG   remMah;
    ULONG   fccMah;
    ULONG   socPct;
    ULONG   cycles;
    USHORT  flags;
} CELL_SAMPLE;

typedef struct _BATT_SAMPLE {
    BOOLEAN     ok;
    BOOLEAN     online;
    UCHAR       dualCount;  /* 0 = PM8150B fallback, 1 = single cell scaled, 2 = dual bq27z561 */
    UCHAR       chgState;   /* BATTERY_CHARGER_STATUS_1 [2:0] */
    ULONG       socPermille;/* 0..1000 */
    ULONG       mV;
    LONG        chgMa;      /* + = charging, - = discharging */
    LONG        powerMw;    /* + = charging, - = discharging */
    LONG        tempDeciC;
    ULONG       remMwh;
    ULONG       fccMwh;
    ULONG       cycles;
    CELL_SAMPLE cells[2];
} BATT_SAMPLE;

typedef struct _BATT_CTX {
    WDFDEVICE   dev;
    PVOID       classHandle;
    PUCHAR      core, obs, chnChgr, chnUsbin, chnPdphy;
    PUCHAR      tlmm[2];    /* 0 = North, 1 = South */
    ULONG       fastChargeMode, lastIclMa, lastFccMa;
    BOOLEAN     pumpMasterAck, pumpSlaveAck, pumpInited, pumpActive;
    BOOLEAN     ppsActive;
    UCHAR       pdMsgId;
    ULONG       ppsApdoIdx, ppsApdoMaxMa, ppsApdoMaxMv;
    KEVENT      pdStopEvt;
    PETHREAD    pdThreadObj;
    WDFTIMER    timer;
    WDFSPINLOCK lock;
    ULONG       tag;
    BOOLEAN     notifyArmed;
    ULONG       ticks, ioctls;
    WDFWORKITEM ifWork;
    LONG        apidCache[8];
    ULONG       cachedFccMwh;
    ULONG       cachedCycles;
    BOOLEAN     usingDualGauge;
} BATT_CTX, *PBATT_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BATT_CTX, BattCtx)

static ULONG RR(PUCHAR b, ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(b + o)); }
static VOID  RW(PUCHAR b, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v); }

static PUCHAR MapPhys(ULONGLONG pa, SIZE_T len)
{
    PHYSICAL_ADDRESS a; a.QuadPart = (LONGLONG)pa;
    return (PUCHAR)MmMapIoSpaceEx(a, len, PAGE_READWRITE | PAGE_NOCACHE);
}

/* ---------------- TLMM GPIO bit-bang I2C ---------------- */

static VOID I2cPinLine(PUCHAR tlmmBase, ULONG pin, BOOLEAN release)
{
    RW(tlmmBase, GPIO_IO(pin), 0);
    RW(tlmmBase, GPIO_CFG(pin), release ? 0u : CFG_OUTPUT);
}

static BOOLEAN I2cPinLevel(PUCHAR tlmmBase, ULONG pin)
{
    return (RR(tlmmBase, GPIO_IO(pin)) & 1u) != 0;
}

static VOID I2cDelay(VOID)
{
    KeStallExecutionProcessor(3);
}

static BOOLEAN I2cSclHighWait(PUCHAR tlmmBase, ULONG sclPin)
{
    ULONG t;
    I2cPinLine(tlmmBase, sclPin, TRUE);
    for (t = 0; t < 100; t++) {
        if (I2cPinLevel(tlmmBase, sclPin)) {
            I2cDelay();
            return TRUE;
        }
        KeStallExecutionProcessor(2);
    }
    return FALSE;
}

static BOOLEAN I2cTake(PBATT_CTX c, ULONG busIdx, ULONG *savedCfg, ULONG *savedIo)
{
    PUCHAR base;
    ULONG sda, scl;
    if (busIdx >= RTL_NUMBER_OF(g_i2cBuses)) return FALSE;
    base = c->tlmm[g_i2cBuses[busIdx].tile];
    if (!base) return FALSE;
    sda = g_i2cBuses[busIdx].sdaPin;
    scl = g_i2cBuses[busIdx].sclPin;
    savedCfg[0] = RR(base, GPIO_CFG(sda));
    savedIo[0]  = RR(base, GPIO_IO(sda));
    savedCfg[1] = RR(base, GPIO_CFG(scl));
    savedIo[1]  = RR(base, GPIO_IO(scl));
    I2cPinLine(base, sda, TRUE);
    I2cPinLine(base, scl, TRUE);
    KeStallExecutionProcessor(8);
    if (!I2cPinLevel(base, sda) || !I2cPinLevel(base, scl)) {
        RW(base, GPIO_IO(sda), savedIo[0] & 2u);
        RW(base, GPIO_CFG(sda), savedCfg[0]);
        RW(base, GPIO_IO(scl), savedIo[1] & 2u);
        RW(base, GPIO_CFG(scl), savedCfg[1]);
        return FALSE;
    }
    return TRUE;
}

static VOID I2cRelease(PBATT_CTX c, ULONG busIdx, const ULONG *savedCfg, const ULONG *savedIo)
{
    PUCHAR base = c->tlmm[g_i2cBuses[busIdx].tile];
    ULONG sda = g_i2cBuses[busIdx].sdaPin;
    ULONG scl = g_i2cBuses[busIdx].sclPin;
    RW(base, GPIO_IO(sda), savedIo[0] & 2u);
    RW(base, GPIO_CFG(sda), savedCfg[0]);
    RW(base, GPIO_IO(scl), savedIo[1] & 2u);
    RW(base, GPIO_CFG(scl), savedCfg[1]);
}

static VOID I2cStart(PUCHAR base, ULONG sda, ULONG scl)
{
    I2cPinLine(base, sda, TRUE);
    I2cSclHighWait(base, scl);
    I2cPinLine(base, sda, FALSE);
    I2cDelay();
    I2cPinLine(base, scl, FALSE);
    I2cDelay();
}

static VOID I2cStop(PUCHAR base, ULONG sda, ULONG scl)
{
    I2cPinLine(base, sda, FALSE);
    I2cDelay();
    I2cSclHighWait(base, scl);
    I2cPinLine(base, sda, TRUE);
    I2cDelay();
}

static BOOLEAN I2cWriteByte(PUCHAR base, ULONG sda, ULONG scl, UCHAR byte)
{
    ULONG i;
    BOOLEAN ack;
    for (i = 0; i < 8; i++) {
        I2cPinLine(base, sda, (byte & 0x80u) != 0);
        I2cDelay();
        if (!I2cSclHighWait(base, scl)) return FALSE;
        I2cPinLine(base, scl, FALSE);
        I2cDelay();
        byte <<= 1;
    }
    I2cPinLine(base, sda, TRUE);
    I2cDelay();
    if (!I2cSclHighWait(base, scl)) return FALSE;
    ack = !I2cPinLevel(base, sda);
    I2cPinLine(base, scl, FALSE);
    I2cDelay();
    return ack;
}

static BOOLEAN I2cReadByte(PUCHAR base, ULONG sda, ULONG scl, BOOLEAN sendAck, UCHAR *out)
{
    ULONG i;
    UCHAR val = 0;
    I2cPinLine(base, sda, TRUE);
    for (i = 0; i < 8; i++) {
        I2cDelay();
        if (!I2cSclHighWait(base, scl)) return FALSE;
        val <<= 1;
        if (I2cPinLevel(base, sda)) val |= 1u;
        I2cPinLine(base, scl, FALSE);
    }
    I2cPinLine(base, sda, !sendAck);
    I2cDelay();
    if (!I2cSclHighWait(base, scl)) return FALSE;
    I2cPinLine(base, scl, FALSE);
    I2cPinLine(base, sda, TRUE);
    I2cDelay();
    *out = val;
    return TRUE;
}

static BOOLEAN I2cProbe7(PBATT_CTX c, ULONG busIdx, UCHAR addr7)
{
    ULONG savedCfg[2], savedIo[2];
    PUCHAR base;
    ULONG sda, scl;
    BOOLEAN ack;
    if (!I2cTake(c, busIdx, savedCfg, savedIo)) return FALSE;
    base = c->tlmm[g_i2cBuses[busIdx].tile];
    sda = g_i2cBuses[busIdx].sdaPin;
    scl = g_i2cBuses[busIdx].sclPin;
    I2cStart(base, sda, scl);
    ack = I2cWriteByte(base, sda, scl, (UCHAR)(addr7 << 1));
    I2cStop(base, sda, scl);
    I2cRelease(c, busIdx, savedCfg, savedIo);
    return ack;
}

static BOOLEAN I2cReadReg8(PBATT_CTX c, ULONG busIdx, UCHAR addr7, UCHAR reg, UCHAR *val)
{
    ULONG savedCfg[2], savedIo[2];
    PUCHAR base;
    ULONG sda, scl;
    UCHAR b = 0;
    BOOLEAN ok = FALSE;
    if (!I2cTake(c, busIdx, savedCfg, savedIo)) return FALSE;
    base = c->tlmm[g_i2cBuses[busIdx].tile];
    sda = g_i2cBuses[busIdx].sdaPin;
    scl = g_i2cBuses[busIdx].sclPin;
    I2cStart(base, sda, scl);
    if (I2cWriteByte(base, sda, scl, (UCHAR)(addr7 << 1)) &&
        I2cWriteByte(base, sda, scl, reg)) {
        I2cStart(base, sda, scl);
        if (I2cWriteByte(base, sda, scl, (UCHAR)((addr7 << 1) | 1u)) &&
            I2cReadByte(base, sda, scl, FALSE, &b)) {
            *val = b;
            ok = TRUE;
        }
    }
    I2cStop(base, sda, scl);
    I2cRelease(c, busIdx, savedCfg, savedIo);
    return ok;
}

static BOOLEAN I2cWriteReg8(PBATT_CTX c, ULONG busIdx, UCHAR addr7, UCHAR reg, UCHAR val)
{
    ULONG savedCfg[2], savedIo[2];
    PUCHAR base;
    ULONG sda, scl;
    BOOLEAN ok = FALSE;
    if (!I2cTake(c, busIdx, savedCfg, savedIo)) return FALSE;
    base = c->tlmm[g_i2cBuses[busIdx].tile];
    sda = g_i2cBuses[busIdx].sdaPin;
    scl = g_i2cBuses[busIdx].sclPin;
    I2cStart(base, sda, scl);
    if (I2cWriteByte(base, sda, scl, (UCHAR)(addr7 << 1)) &&
        I2cWriteByte(base, sda, scl, reg) &&
        I2cWriteByte(base, sda, scl, val)) {
        ok = TRUE;
    }
    I2cStop(base, sda, scl);
    I2cRelease(c, busIdx, savedCfg, savedIo);
    return ok;
}

static BOOLEAN I2cReadReg16(PBATT_CTX c, ULONG busIdx, UCHAR addr7, UCHAR reg, USHORT *val)
{
    ULONG savedCfg[2], savedIo[2];
    PUCHAR base;
    ULONG sda, scl;
    UCHAR lo = 0, hi = 0;
    BOOLEAN ok = FALSE;
    if (!I2cTake(c, busIdx, savedCfg, savedIo)) return FALSE;
    base = c->tlmm[g_i2cBuses[busIdx].tile];
    sda = g_i2cBuses[busIdx].sdaPin;
    scl = g_i2cBuses[busIdx].sclPin;
    I2cStart(base, sda, scl);
    if (I2cWriteByte(base, sda, scl, (UCHAR)(addr7 << 1)) &&
        I2cWriteByte(base, sda, scl, reg)) {
        I2cStart(base, sda, scl);
        if (I2cWriteByte(base, sda, scl, (UCHAR)((addr7 << 1) | 1u)) &&
            I2cReadByte(base, sda, scl, TRUE, &lo) &&
            I2cReadByte(base, sda, scl, FALSE, &hi)) {
            *val = (USHORT)((USHORT)lo | ((USHORT)hi << 8));
            ok = TRUE;
        }
    }
    I2cStop(base, sda, scl);
    I2cRelease(c, busIdx, savedCfg, savedIo);
    return ok;
}

/* ---------------- Dual bq25970 / sc8551 charge pumps ---------------- */

static BOOLEAN Bq2597xUpdateBits(PBATT_CTX c, UCHAR addr7, UCHAR reg, UCHAR mask, UCHAR val)
{
    UCHAR cur = 0;
    if (!I2cReadReg8(c, 2, addr7, reg, &cur)) return FALSE;
    cur = (UCHAR)((cur & (UCHAR)(~mask)) | (val & mask));
    return I2cWriteReg8(c, 2, addr7, reg, cur);
}

static BOOLEAN Bq2597xInitChip(PBATT_CTX c, UCHAR addr7, BOOLEAN isMaster)
{
    UCHAR devId = 0;
    UCHAR msBits = isMaster ? 0x40u : 0x20u; /* 2=Master, 1=Slave */
    UCHAR ocpReg = isMaster ? 0x0Bu : 0x0Au; /* 3800mA master, 3500mA slave */
    if (!I2cReadReg8(c, 2, addr7, BQ2597X_REG_DEV_ID, &devId)) return FALSE;

    /* Disable WDT (bit 2 = 1) */
    (VOID)Bq2597xUpdateBits(c, addr7, BQ2597X_REG_CTRL, 0x04u, 0x04u);
    /* SS_TIMEOUT=1500ms (6<<5), EN_REGULATION (bit 4), IBUS_UCP=300mA (bit 2=0), SNS_RES=2mOhm (bit 1=0) */
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_REG_CTRL, 0xD0u);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_REG_TH, 0x00u);
    (VOID)Bq2597xUpdateBits(c, addr7, BQ2597X_REG_DG_CTRL, 0x08u, 0x08u); /* IBUS_LOW_DG=5ms */

    /* DT thresholds (elish.dtb): BAT_OVP=4550mV, BUS_OVP=12000mV, BUS_OVP_ALM=11000mV, AC_OVP=14V */
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_BAT_OVP, 0x2Bu);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_BAT_OVP_ALM, 0x80u);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_BAT_OCP, 0x80u);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_BAT_OCP_ALM, 0x80u);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_BAT_UCP_ALM, 0x80u);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_AC_OVP, 0x1Bu);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_BUS_OVP, 0x79u);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_BUS_OVP_ALM, 0x64u);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_BUS_OCP, ocpReg);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_BUS_OCP_ALM, 0x80u);

    /* CHG_EN=0, Master/Slave role, thermistors disabled per DT */
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_CHG_CTRL, (UCHAR)(msBits | 0x07u));

    /* Enable 13-bit averaged ADC */
    if (devId == 0x00u || devId == 0x51u) {
        (VOID)I2cWriteReg8(c, 2, addr7, SC8551_REG_ADC_IMP, 0x01u);
    }
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_ADC_FN_DIS, 0x00u);
    (VOID)I2cWriteReg8(c, 2, addr7, BQ2597X_REG_ADC_CTRL, 0xA8u);

    LOG("bq2597x[0x%02X] init role=%s devId=0x%02X", addr7, isMaster ? "Master" : "Slave", devId);
    return TRUE;
}

static VOID Bq2597xSetCharge(PBATT_CTX c, BOOLEAN enable)
{
    UCHAR val = enable ? 0x80u : 0x00u;
    if (c->pumpMasterAck) (VOID)Bq2597xUpdateBits(c, BQ2597X_MASTER_ADDR, BQ2597X_REG_CHG_CTRL, 0x80u, val);
    if (c->pumpSlaveAck)  (VOID)Bq2597xUpdateBits(c, BQ2597X_SLAVE_ADDR, BQ2597X_REG_CHG_CTRL, 0x80u, val);
    c->pumpActive = enable;
}

static BOOLEAN Bq2597xReadVbusMv(PBATT_CTX c, UCHAR addr7, ULONG *mvOut)
{
    UCHAR hi = 0, lo = 0;
    if (!I2cReadReg8(c, 2, addr7, BQ2597X_REG_VBUS_ADC1, &hi)) return FALSE;
    if (!I2cReadReg8(c, 2, addr7, BQ2597X_REG_VBUS_ADC0, &lo)) return FALSE;
    *mvOut = ((ULONG)(hi & 0x7Fu) << 8) | (ULONG)lo;
    return TRUE;
}

/* ---------------- SPMI PMIC arbiter ---------------- */

static LONG SpmiApid(PBATT_CTX c, USHORT ppid)
{
    static const USHORT known[] = { 0x0240, 0x0241, 0x0242, 0x0213, 0x0210, 0x0217, 0x0215 };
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

static NTSTATUS SpmiReadBuf(PBATT_CTX c, UCHAR sid, USHORT addr, UCHAR *buf, ULONG len)
{
    ULONG pos = 0;
    while (pos < len) {
        ULONG chunk = len - pos;
        NTSTATUS st;
        if (chunk > 4u) chunk = 4u;
        st = SpmiRead(c, sid, (USHORT)(addr + pos), buf + pos, chunk);
        if (!NT_SUCCESS(st)) return st;
        pos += chunk;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS SpmiWrite1(PBATT_CTX c, PUCHAR chn, USHORT addr, UCHAR val)
{
    ULONG st = 0, t;
    UNREFERENCED_PARAMETER(c);
    if (!chn) return STATUS_NOT_FOUND;
    RW(chn, 0x10, (ULONG)val);
    RW(chn, 0x00, (0u << 27) | ((addr & 0xFFu) << 4));
    for (t = 0; t < 1000; t++) { st = RR(chn, 0x08); if (st) break; KeStallExecutionProcessor(1); }
    if (!(st & 1) || (st & 0xE)) return STATUS_IO_DEVICE_ERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS SpmiWriteN(PUCHAR chn, USHORT addr, const UCHAR *buf, ULONG len)
{
    ULONG st = 0, t, d = 0, i;
    if (!chn || len < 1 || len > 4) return STATUS_INVALID_PARAMETER;
    for (i = 0; i < len; i++) d |= ((ULONG)buf[i]) << (8 * i);
    RW(chn, 0x10, d);
    RW(chn, 0x00, (0u << 27) | ((addr & 0xFFu) << 4) | (len - 1u));
    for (t = 0; t < 1000; t++) { st = RR(chn, 0x08); if (st) break; KeStallExecutionProcessor(1); }
    if (!(st & 1) || (st & 0xE)) return STATUS_IO_DEVICE_ERROR;
    return STATUS_SUCCESS;
}

/* ---------------- PM8150B PDPHY (0x1700) 11V PPS Sink ---------------- */

static VOID PdphyInit(PBATT_CTX c)
{
    if (!c->chnPdphy) return;
    WdfSpinLockAcquire(c->lock);
    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_TX_CONTROL, 0x00u);
    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_FRAME_FILTER, 0x00u);
    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_EN_CONTROL, 0x00u);
    KeStallExecutionProcessor(450);
    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_MSG_CONFIG, (UCHAR)PD_REV30);
    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_EN_CONTROL, 0x01u);
    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_FRAME_FILTER, 0x21u); /* SOP | HARD_RESET */
    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_RX_ACKNOWLEDGE, 0x00u);
    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_INT_LATCHED_CLR, 0xFFu);
    WdfSpinLockRelease(c->lock);
    c->pdMsgId = 0;
}

static BOOLEAN PdphyWaitTxDone(PBATT_CTX c, ULONG timeoutMs)
{
    ULONG elapsed = 0;
    while (elapsed < timeoutMs) {
        UCHAR sts = 0;
        WdfSpinLockAcquire(c->lock);
        (VOID)SpmiRead(c, 2, PDPHY_INT_LATCHED_STS, &sts, 1);
        if (sts & (PD_IRQ_MSG_TX | PD_IRQ_MSG_TX_FAIL | PD_IRQ_MSG_TX_DISCARD)) {
            (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_INT_LATCHED_CLR,
                             (UCHAR)(sts & (PD_IRQ_MSG_TX | PD_IRQ_MSG_TX_FAIL | PD_IRQ_MSG_TX_DISCARD)));
            WdfSpinLockRelease(c->lock);
            return (sts & PD_IRQ_MSG_TX) != 0;
        }
        WdfSpinLockRelease(c->lock);
        KeStallExecutionProcessor(200);
        elapsed++;
    }
    return FALSE;
}

static BOOLEAN PdphyTransmit(PBATT_CTX c, UCHAR msgType, const ULONG *objs, ULONG numObj)
{
    USHORT hdr;
    UCHAR hdrBytes[2], rxAck = 0;
    ULONG txSize = 2u + numObj * 4u - 1u;
    ULONG i;
    NTSTATUS st;

    if (!c->chnPdphy || numObj > 7u) return FALSE;
    hdr = (USHORT)((msgType & 0x1Fu) | ((PD_REV30 & 0x3u) << 6) |
                   (((USHORT)(c->pdMsgId & 0x7u)) << 9) | ((numObj & 0x7u) << 12));
    hdrBytes[0] = (UCHAR)(hdr & 0xFFu);
    hdrBytes[1] = (UCHAR)(hdr >> 8);

    WdfSpinLockAcquire(c->lock);
    (VOID)SpmiRead(c, 2, PDPHY_RX_ACKNOWLEDGE, &rxAck, 1);
    if (rxAck) {
        (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_RX_ACKNOWLEDGE, 0x00u);
    }
    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_TX_CONTROL, 0x00u);
    (VOID)SpmiRead(c, 2, PDPHY_TX_CONTROL, &rxAck, 1);
    st = SpmiWriteN(c->chnPdphy, PDPHY_TX_BUFFER_HDR, hdrBytes, 2);
    if (NT_SUCCESS(st) && numObj > 0) {
        for (i = 0; i < numObj; i++) {
            UCHAR ob[4];
            ob[0] = (UCHAR)(objs[i] & 0xFFu);
            ob[1] = (UCHAR)((objs[i] >> 8) & 0xFFu);
            ob[2] = (UCHAR)((objs[i] >> 16) & 0xFFu);
            ob[3] = (UCHAR)((objs[i] >> 24) & 0xFFu);
            st = SpmiWriteN(c->chnPdphy, (USHORT)(PDPHY_TX_BUFFER_DATA + i * 4u), ob, 4);
            if (!NT_SUCCESS(st)) break;
        }
    }
    if (NT_SUCCESS(st)) {
        (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_TX_SIZE, (UCHAR)(txSize & 0x0Fu));
        (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_TX_CONTROL, 0x00u);
        (VOID)SpmiRead(c, 2, PDPHY_TX_CONTROL, &rxAck, 1);
        (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_INT_LATCHED_CLR,
                         PD_IRQ_MSG_TX | PD_IRQ_MSG_TX_FAIL | PD_IRQ_MSG_TX_DISCARD);
        /* Retry=2 for PD3.0 (bits 6:5), Frame=SOP (0), SEND_MSG (bit 0) */
        st = SpmiWrite1(c, c->chnPdphy, PDPHY_TX_CONTROL, (UCHAR)((2u << 5) | 1u));
    }
    WdfSpinLockRelease(c->lock);
    if (!NT_SUCCESS(st)) return FALSE;

    if (!PdphyWaitTxDone(c, 30)) return FALSE;
    c->pdMsgId = (UCHAR)((c->pdMsgId + 1u) & 0x7u);
    return TRUE;
}

static BOOLEAN PdphyReceive(PBATT_CTX c, USHORT *hdrOut, ULONG *objsOut, ULONG *numObjOut, ULONG timeoutMs)
{
    ULONG elapsed = 0;
    while (elapsed < timeoutMs) {
        UCHAR sts = 0, rxAck = 0, sz = 0;
        UCHAR buf[32];
        WdfSpinLockAcquire(c->lock);
        (VOID)SpmiRead(c, 2, PDPHY_INT_LATCHED_STS, &sts, 1);
        (VOID)SpmiRead(c, 2, PDPHY_RX_ACKNOWLEDGE, &rxAck, 1);
        if ((sts & PD_IRQ_MSG_RX) || (rxAck & 1u)) {
            if (sts & PD_IRQ_SIG_RX) {
                (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_INT_LATCHED_CLR, PD_IRQ_SIG_RX);
            }
            if (NT_SUCCESS(SpmiRead(c, 2, PDPHY_RX_SIZE, &sz, 1)) && sz >= 1u && sz < sizeof(buf)) {
                ULONG realSz = (ULONG)sz + 1u;
                if (NT_SUCCESS(SpmiReadBuf(c, 2, PDPHY_RX_BUFFER, buf, realSz))) {
                    USHORT hdr = (USHORT)buf[0] | ((USHORT)buf[1] << 8);
                    ULONG nObj = (hdr >> 12) & 0x7u;
                    ULONG i;
                    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_RX_ACKNOWLEDGE, 0x00u);
                    (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_INT_LATCHED_CLR, PD_IRQ_MSG_RX);
                    WdfSpinLockRelease(c->lock);

                    *hdrOut = hdr;
                    if (nObj * 4u + 2u > realSz) nObj = (realSz - 2u) / 4u;
                    if (nObj > 7u) nObj = 7u;
                    for (i = 0; i < nObj; i++) {
                        objsOut[i] = (ULONG)buf[2 + i * 4] |
                                     ((ULONG)buf[3 + i * 4] << 8) |
                                     ((ULONG)buf[4 + i * 4] << 16) |
                                     ((ULONG)buf[5 + i * 4] << 24);
                    }
                    *numObjOut = nObj;
                    return TRUE;
                }
            }
            (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_RX_ACKNOWLEDGE, 0x00u);
            (VOID)SpmiWrite1(c, c->chnPdphy, PDPHY_INT_LATCHED_CLR, PD_IRQ_MSG_RX);
        }
        WdfSpinLockRelease(c->lock);
        {
            LARGE_INTEGER wt;
            wt.QuadPart = -10000LL; /* 1 ms */
            KeDelayExecutionThread(KernelMode, FALSE, &wt);
        }
        elapsed++;
    }
    return FALSE;
}

static VOID SpmiForceSmb5Icl3A(PBATT_CTX c)
{
    if (!c->chnUsbin) return;
    WdfSpinLockAcquire(c->lock);
    (VOID)SpmiWrite1(c, c->chnUsbin, 0x1370, 60u);   /* 3000 mA */
    (VOID)SpmiWrite1(c, c->chnUsbin, 0x1342, 0x01u); /* USBIN_ICL_OVERRIDE */
    WdfSpinLockRelease(c->lock);
}

static ULONG ComputePpsTargetMa(const BATT_CTX *c, ULONG socPct, LONG tempDeciC)
{
    ULONG ma = c->ppsApdoMaxMa ? c->ppsApdoMaxMa : PPS_MAX_MA;
    if (ma > PPS_MAX_MA) ma = PPS_MAX_MA;
    if (socPct >= PPS_SOC_HIGH_PCT) {
        if (ma > PPS_HIGH_SOC_MA) ma = PPS_HIGH_SOC_MA;
    }
    if (tempDeciC >= 405) {
        ma = (ma * 55u) / 100u;
    } else if (tempDeciC >= 390) {
        ma = (ma * 75u) / 100u;
    }
    if (ma < 1000u) ma = 1000u;
    return ma;
}

static BOOLEAN PpsSendRequestAndWait(PBATT_CTX c, ULONG reqMa)
{
    ULONG rdo, i, nObj = 0, rxObjs[7];
    USHORT hdr = 0;
    ULONG volt20 = PPS_TARGET_MV / 20u;
    ULONG cur50  = reqMa / 50u;
    BOOLEAN gotAccept = FALSE, gotPsRdy = FALSE;

    if (cur50 > 0x7Fu) cur50 = 0x7Fu;
    rdo = ((c->ppsApdoIdx & 0x7u) << 28) |
          (1u << 24) | /* No USB Suspend */
          ((volt20 & 0x7FFu) << 9) |
          (cur50 & 0x7Fu);

    if (!PdphyTransmit(c, PD_DATA_REQUEST, &rdo, 1)) return FALSE;

    for (i = 0; i < 6; i++) {
        if (!PdphyReceive(c, &hdr, rxObjs, &nObj, 120)) break;
        if (nObj == 0) {
            UCHAR mtype = (UCHAR)(hdr & 0x1Fu);
            if (mtype == PD_CTRL_GOODCRC) continue;
            if (mtype == PD_CTRL_ACCEPT) { gotAccept = TRUE; continue; }
            if (mtype == PD_CTRL_PS_RDY) { gotPsRdy = TRUE; break; }
            if (mtype == PD_CTRL_REJECT) return FALSE;
        }
    }
    if (gotAccept || gotPsRdy) {
        SpmiForceSmb5Icl3A(c);
        return TRUE;
    }
    return FALSE;
}

static VOID Sample(PBATT_CTX c, BATT_SAMPLE *s);

KSTART_ROUTINE PdPpsThread;
VOID PdPpsThread(PVOID ctx)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    LARGE_INTEGER waitTime;

    LOG("PD/PPS worker thread started");
    for (;;) {
        BATT_SAMPLE s;
        ULONG socPct, vbusMv = 0;
        BOOLEAN allowPps;

        waitTime.QuadPart = c->ppsActive ? -((LONGLONG)PPS_KEEPALIVE_MS * 10000LL) : -15000000LL;
        if (KeWaitForSingleObject(&c->pdStopEvt, Executive, KernelMode, FALSE, &waitTime) == STATUS_SUCCESS) {
            break;
        }

        Sample(c, &s);
        socPct = s.socPermille / 10u;
        allowPps = (c->fastChargeMode >= 3u) && s.online &&
                   (socPct < PPS_SOC_MAX) && (s.tempDeciC < PPS_TEMP_ABORT_DC) && (s.tempDeciC >= 50);

        if (!allowPps) {
            if (c->pumpActive) {
                WdfSpinLockAcquire(c->lock);
                Bq2597xSetCharge(c, FALSE);
                WdfSpinLockRelease(c->lock);
                LOG("bq2597x disabled (online=%u soc=%lu%% temp=%ld.%ldC)",
                    s.online, socPct, s.tempDeciC / 10, s.tempDeciC % 10);
            }
            c->ppsActive = FALSE;
            c->ppsApdoIdx = 0;
            continue;
        }

        if (c->chnPdphy && !c->ppsActive) {
            ULONG rxObjs[7], nObj = 0, i;
            USHORT hdr = 0;
            PdphyInit(c);
            if (PdphyTransmit(c, PD_CTRL_GET_SRC_CAP, NULL, 0)) {
                for (i = 0; i < 4; i++) {
                    if (!PdphyReceive(c, &hdr, rxObjs, &nObj, 250)) break;
                    if (nObj > 0 && (hdr & 0x1Fu) == PD_DATA_SOURCE_CAP) {
                        ULONG k;
                        for (k = 0; k < nObj; k++) {
                            ULONG pdo = rxObjs[k];
                            if ((pdo >> 30) == 3u && ((pdo >> 28) & 3u) == 0u) {
                                ULONG minMv = ((pdo >> 8) & 0xFFu) * 100u;
                                ULONG maxMv = ((pdo >> 17) & 0xFFu) * 100u;
                                ULONG maxMa = (pdo & 0x7Fu) * 50u;
                                if (minMv <= 5000u && maxMv >= PPS_TARGET_MV && maxMa >= 2000u) {
                                    c->ppsApdoIdx = k + 1u;
                                    c->ppsApdoMaxMv = maxMv;
                                    c->ppsApdoMaxMa = maxMa;
                                    break;
                                }
                            }
                        }
                        if (c->ppsApdoIdx) break;
                    }
                }
            }
            if (c->ppsApdoIdx) {
                ULONG reqMa = ComputePpsTargetMa(c, socPct, s.tempDeciC);
                if (PpsSendRequestAndWait(c, reqMa)) {
                    c->ppsActive = TRUE;
                    LOG("PPS 11V contract active: apdo=%lu (%lumV/%lumA) req=%lumA",
                        c->ppsApdoIdx, c->ppsApdoMaxMv, c->ppsApdoMaxMa, reqMa);
                }
            }
        } else if (c->ppsActive && c->ppsApdoIdx) {
            ULONG reqMa = ComputePpsTargetMa(c, socPct, s.tempDeciC);
            if (!PpsSendRequestAndWait(c, reqMa)) {
                LOG("PPS keep-alive failed, resetting PD state");
                c->ppsActive = FALSE;
                c->ppsApdoIdx = 0;
            }
        }

        if (c->pumpMasterAck || c->pumpSlaveAck) {
            BOOLEAN vbusOk = FALSE;
            WdfSpinLockAcquire(c->lock);
            if (!c->pumpInited) {
                if (c->pumpMasterAck) (VOID)Bq2597xInitChip(c, BQ2597X_MASTER_ADDR, TRUE);
                if (c->pumpSlaveAck)  (VOID)Bq2597xInitChip(c, BQ2597X_SLAVE_ADDR, FALSE);
                c->pumpInited = TRUE;
            }
            if (c->pumpMasterAck && Bq2597xReadVbusMv(c, BQ2597X_MASTER_ADDR, &vbusMv)) {
                vbusOk = (vbusMv >= PPS_VBUS_MIN_MV);
            } else if (c->pumpSlaveAck && Bq2597xReadVbusMv(c, BQ2597X_SLAVE_ADDR, &vbusMv)) {
                vbusOk = (vbusMv >= PPS_VBUS_MIN_MV);
            }
            if (vbusOk && c->ppsActive && socPct < PPS_PUMP_SOC_MAX && !c->pumpActive) {
                Bq2597xSetCharge(c, TRUE);
                WdfSpinLockRelease(c->lock);
                LOG("bq2597x dual pumps ENABLED (vbus=%lumV soc=%lu%%)", vbusMv, socPct);
            } else if ((!vbusOk || !c->ppsActive || socPct >= PPS_PUMP_SOC_MAX) && c->pumpActive) {
                Bq2597xSetCharge(c, FALSE);
                WdfSpinLockRelease(c->lock);
                LOG("bq2597x dual pumps DISABLED (vbus=%lumV pps=%u soc=%lu%%)", vbusMv, c->ppsActive, socPct);
            } else {
                WdfSpinLockRelease(c->lock);
            }
        }
    }
    LOG("PD/PPS worker thread exiting");
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static ULONG ReadFastChargeReg(VOID)
{
    UNICODE_STRING kp, vn; OBJECT_ATTRIBUTES oa; HANDLE h = NULL;
    UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    ULONG len = 0, mode = 1; /* 0=off(1.5A), 1=15W(3.0A), 2=18W(3.5A), 3=auto SOC/thermal + 11V PPS */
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
        if ((apsd & 0x7Cu) || (typec & 0x06u) || c->fastChargeMode >= 2) {
            targetIcl = 3000;
            if (c->fastChargeMode >= 3) {
                /* SOC-stepped curve aligned with Linux smb5 patches (0010-0013) */
                ULONG socPct = s->socPermille / 10u;
                if (socPct < 60u)      targetFcc = 6000;
                else if (socPct < 75u) targetFcc = 4000;
                else if (socPct < 85u) targetFcc = 2500;
                else if (socPct < 93u) targetFcc = 1500;
                else                   targetFcc = 1000;

                if (s->tempDeciC >= 415 || s->tempDeciC < 50) {
                    targetIcl = 1500; targetFcc = 1500;
                } else if (s->tempDeciC >= 405) {
                    targetIcl = 2000; if (targetFcc > 2000) targetFcc = 2000;
                } else if (s->tempDeciC >= 390) {
                    if (targetFcc > 3000) targetFcc = 3000;
                }
            } else {
                targetFcc = (c->fastChargeMode == 2) ? 3500 : 3000;
                if (s->tempDeciC > 430 || s->tempDeciC < 50) {
                    targetIcl = 1500; targetFcc = 1500;
                } else if (s->tempDeciC > 400) {
                    targetIcl = 2000; targetFcc = 2000;
                }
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
            LOG("fastchg mode=%lu apsd=0x%02X typec=0x%02X icl_sts=%lumA cfg=%u/%u temp=%ld.%ldC -> target=%lu/%lumA (st=%08X/%08X/%08X)",
                c->fastChargeMode, apsd, typec, (ULONG)iclSts * 50u, iclCfg * 50u, fccCfg * 50u,
                s->tempDeciC / 10, s->tempDeciC % 10, targetIcl, targetFcc, st1, st2, st3);
            return;
        }
    }
    WdfSpinLockRelease(c->lock);
}

/* ---------------- Dual bq27z561 + PM8150B sampling ---------------- */

static VOID SampleBq27Cell(PBATT_CTX c, ULONG busIdx, CELL_SAMPLE *cell)
{
    USHORT v = 0, t = 0, ai = 0, soc = 0, rc = 0, fcc = 0, flg = 0, cyc = 0;
    RtlZeroMemory(cell, sizeof(*cell));
    if (!I2cReadReg16(c, busIdx, BQ27_ADDR, BQ27_REG_VOLT, &v)) return;
    if (v < 1500u || v > 5000u) return;
    if (!I2cReadReg16(c, busIdx, BQ27_ADDR, BQ27_REG_AI, &ai)) return;
    if (!I2cReadReg16(c, busIdx, BQ27_ADDR, BQ27_REG_TEMP, &t)) return;
    if (t < 2000u || t > 3700u) return;
    if (!I2cReadReg16(c, busIdx, BQ27_ADDR, BQ27_REG_SOC, &soc)) return;
    if (soc > 100u) return;
    (VOID)I2cReadReg16(c, busIdx, BQ27_ADDR, BQ27_REG_RC, &rc);
    (VOID)I2cReadReg16(c, busIdx, BQ27_ADDR, BQ27_REG_FCC, &fcc);
    (VOID)I2cReadReg16(c, busIdx, BQ27_ADDR, BQ27_REG_FLAGS, &flg);
    (VOID)I2cReadReg16(c, busIdx, BQ27_ADDR, BQ27_REG_CYCT, &cyc);

    cell->ok = TRUE;
    cell->mV = v;
    cell->mA = (LONG)(SHORT)ai;
    cell->tempDeciC = (LONG)t - 2731;
    cell->socPct = soc;
    cell->remMah = rc;
    cell->fccMah = fcc;
    cell->flags = flg;
    cell->cycles = cyc;
}

static VOID Sample(PBATT_CTX c, BATT_SAMPLE *s)
{
    UCHAR b[4] = { 0 };
    NTSTATUS st;
    ULONG raw;
    RtlZeroMemory(s, sizeof(*s));

    WdfSpinLockAcquire(c->lock);

    if (NT_SUCCESS(SpmiRead(c, 2, 0x1310, b, 1)))
        s->online = (b[0] & 0x10) != 0;
    if (NT_SUCCESS(SpmiRead(c, 2, 0x1006, b, 1)))
        s->chgState = b[0] & 7;

    SampleBq27Cell(c, 0, &s->cells[0]);
    SampleBq27Cell(c, 1, &s->cells[1]);

    if (s->cells[0].ok && s->cells[1].ok) {
        ULONG remMah = s->cells[0].remMah + s->cells[1].remMah;
        ULONG fccMah = s->cells[0].fccMah + s->cells[1].fccMah;
        s->dualCount = 2;
        s->mV = (s->cells[0].mV + s->cells[1].mV) / 2u;
        s->chgMa = s->cells[0].mA + s->cells[1].mA;
        s->powerMw = (LONG)(((LONGLONG)s->cells[0].mA * (LONGLONG)s->cells[0].mV +
                             (LONGLONG)s->cells[1].mA * (LONGLONG)s->cells[1].mV) / 1000);
        s->tempDeciC = (s->cells[0].tempDeciC > s->cells[1].tempDeciC) ? s->cells[0].tempDeciC : s->cells[1].tempDeciC;
        s->cycles = (s->cells[0].cycles + s->cells[1].cycles) / 2u;
        if (fccMah >= 1000u && fccMah <= 20000u) {
            s->fccMwh = (ULONG)(((ULONGLONG)fccMah * DESIGN_MV) / 1000u);
            s->remMwh = (ULONG)(((ULONGLONG)remMah * DESIGN_MV) / 1000u);
            s->socPermille = (ULONG)(((ULONGLONG)remMah * 1000u) / fccMah);
        } else {
            s->fccMwh = DESIGN_MWH;
            s->socPermille = (s->cells[0].socPct + s->cells[1].socPct) * 5u;
            s->remMwh = (ULONG)(((ULONGLONG)s->socPermille * s->fccMwh) / 1000u);
        }
        if (s->socPermille > 1000u) s->socPermille = 1000u;
        if (s->remMwh > s->fccMwh) s->remMwh = s->fccMwh;
        s->ok = TRUE;
        c->cachedFccMwh = s->fccMwh;
        c->cachedCycles = s->cycles;
        c->usingDualGauge = TRUE;
    } else if (s->cells[0].ok || s->cells[1].ok) {
        const CELL_SAMPLE *p = s->cells[0].ok ? &s->cells[0] : &s->cells[1];
        s->dualCount = 1;
        s->mV = p->mV;
        s->chgMa = p->mA * 2;
        s->powerMw = (LONG)(((LONGLONG)p->mA * (LONGLONG)p->mV * 2) / 1000);
        s->tempDeciC = p->tempDeciC;
        s->cycles = p->cycles;
        s->fccMwh = (p->fccMah >= 500u && p->fccMah <= 10000u)
                    ? (ULONG)(((ULONGLONG)p->fccMah * 2u * DESIGN_MV) / 1000u)
                    : DESIGN_MWH;
        s->socPermille = p->socPct * 10u;
        if (s->socPermille > 1000u) s->socPermille = 1000u;
        s->remMwh = (ULONG)(((ULONGLONG)s->socPermille * s->fccMwh) / 1000u);
        s->ok = TRUE;
        c->cachedFccMwh = s->fccMwh;
        c->cachedCycles = s->cycles;
        c->usingDualGauge = TRUE;
    } else {
        /* Fallback to PM8150B FG (SPMI SID 2 @0x4000) */
        ULONG r;
        st = STATUS_IO_DEVICE_ERROR;
        for (r = 0; r < 5 && !NT_SUCCESS(st); r++) {
            if (r) KeStallExecutionProcessor(200);
            st = SpmiRead(c, 2, 0x4009, b, 2);
        }
        if (NT_SUCCESS(st)) {
            raw = b[0] < b[1] ? b[0] : b[1];
            s->socPermille = raw <= 1 ? 0 : ((raw - 1) * 1000 + 126) / 253;
            if (s->socPermille > 1000) s->socPermille = 1000;
            s->ok = TRUE;
        }
        if (NT_SUCCESS(SpmiRead(c, 2, 0x41A0, b, 2)))
            s->mV = (ULONG)(((ULONGLONG)(b[1] << 8 | b[0]) * 122070) / 1000000);
        if (NT_SUCCESS(SpmiRead(c, 2, 0x41A2, b, 2))) {
            /* PM8150B FG convention: + = discharge -> invert so + = charging */
            LONG pmicMa = (LONG)(((LONGLONG)(SHORT)(b[1] << 8 | b[0]) * 488281) / 1000000);
            s->chgMa = -pmicMa;
        }
        if (NT_SUCCESS(SpmiRead(c, 2, 0x4288, b, 2)))
            s->tempDeciC = (LONG)(SHORT)(b[1] << 8 | b[0]) * 10;
        s->fccMwh = DESIGN_MWH;
        s->remMwh = (ULONG)(((ULONGLONG)s->socPermille * s->fccMwh) / 1000u);
        s->powerMw = (LONG)(((LONGLONG)s->chgMa * (LONGLONG)(s->mV ? s->mV : DESIGN_MV)) / 1000);
    }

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
        ULONG fccMwh = c->cachedFccMwh ? c->cachedFccMwh : DESIGN_MWH;
        RtlZeroMemory(&bi, sizeof(bi));
        bi.Capabilities = BATTERY_SYSTEM_BATTERY;
        RtlCopyMemory(bi.Chemistry, "LION", 4);
        bi.Technology = 1;
        bi.DesignedCapacity = DESIGN_MWH;
        bi.FullChargedCapacity = fccMwh;
        bi.DefaultAlert1 = fccMwh * 7u / 100u;
        bi.DefaultAlert2 = fccMwh * 4u / 100u;
        bi.CriticalBias = 0;
        bi.CycleCount = c->cachedCycles;
        return CopyOut(buf, bufLen, &bi, sizeof(bi), ret);
    }
    case BatteryTemperature: {
        ULONG k;
        Sample(c, &s);
        k = (ULONG)(s.tempDeciC + 2731);
        return CopyOut(buf, bufLen, &k, sizeof(k), ret);
    }
    case BatteryDeviceName:       { static const WCHAR n[] = L"elish Dual-Cell Battery"; return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret); }
    case BatteryManufactureName:  { static const WCHAR n[] = L"Xiaomi";                  return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret); }
    case BatteryUniqueID: {
        if (c->usingDualGauge) {
            static const WCHAR n[] = L"ELISH-DUAL-BQ27Z561";
            return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret);
        } else {
            static const WCHAR n[] = L"ELISH-PM8150B-FG";
            return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret);
        }
    }
    case BatteryGranularityInformation: {
        ULONG fccMwh = c->cachedFccMwh ? c->cachedFccMwh : DESIGN_MWH;
        BATTERY_REPORTING_SCALE sc = { fccMwh, fccMwh / 1000u + 1u };
        return CopyOut(buf, bufLen, &sc, sizeof(sc), ret);
    }
    case BatteryEstimatedTime: {
        ULONG t = BATTERY_UNKNOWN_TIME;
        Sample(c, &s);
        if (s.ok && s.chgMa < -20 && s.powerMw < -50) {
            ULONGLONG disMw = (ULONGLONG)(-s.powerMw);
            if (disMw) t = (ULONG)(((ULONGLONG)s.remMwh * 3600ull) / disMw);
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
    { static ULONG n; if (n++ < 3) LOG("QueryStatus dual=%u soc=%lu.%lu%% online=%u mV=%lu mA=%ld mW=%ld",
                                       s.dualCount, s.socPermille / 10, s.socPermille % 10, s.online, s.mV, s.chgMa, s.powerMw); }
    if (!s.ok) {
        bs->Capacity = BATTERY_UNKNOWN_CAPACITY;
        bs->Voltage  = BATTERY_UNKNOWN_VOLTAGE;
        bs->Rate     = BATTERY_UNKNOWN_RATE;
        return STATUS_SUCCESS;
    }
    /* Trust current direction over latched FC flag (Linux patch 0016) */
    if (!s.online || s.chgMa < -5) {
        bs->PowerState = BATTERY_DISCHARGING;
        if (s.online) bs->PowerState |= BATTERY_POWER_ON_LINE;
    } else if (s.chgMa > 5) {
        bs->PowerState = BATTERY_POWER_ON_LINE | BATTERY_CHARGING;
    } else {
        bs->PowerState = BATTERY_POWER_ON_LINE;
    }
    bs->Capacity = s.remMwh;
    bs->Voltage  = s.mV ? s.mV : BATTERY_UNKNOWN_VOLTAGE;
    bs->Rate     = s.powerMw; /* signed mW, + = charging, - = discharging */
    return STATUS_SUCCESS;
}

static NTSTATUS SetStatusNotify(PVOID ctx, ULONG tag, PBATTERY_NOTIFY n)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    UNREFERENCED_PARAMETER(n);
    if (tag != c->tag) return STATUS_NO_SUCH_DEVICE;
    c->notifyArmed = TRUE;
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

static const GUID ElishGuidBattery = { 0x72631e54, 0x78a4, 0x11d0, { 0xbc, 0xf7, 0x00, 0xaa, 0x00, 0xb7, 0xb3, 0x2a } };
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
    if (c->ticks++ == 0 && c->ifWork) WdfWorkItemEnqueue(c->ifWork);
}

NTSTATUS BattIoctlPre(WDFDEVICE dev, PIRP irp)
{
    PBATT_CTX c = BattCtx(dev);
    NTSTATUS st;
    if (c->classHandle) {
        c->ioctls++;
        { static ULONG n; if (n++ < 3) LOG("ioctl %08lX", IoGetCurrentIrpStackLocation(irp)->Parameters.DeviceIoControl.IoControlCode); }
        st = BatteryClassIoctl(c->classHandle, irp);
        if (st != STATUS_NOT_SUPPORTED) return st;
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
    if (!c->core || !c->obs) { LOG("spmi map failed"); return STATUS_INSUFFICIENT_RESOURCES; }
    if (!c->tlmm[0]) c->tlmm[0] = MapPhys(TLMM_NORTH_PA, TLMM_TILE_SZ);
    if (!c->tlmm[1]) c->tlmm[1] = MapPhys(TLMM_SOUTH_PA, TLMM_TILE_SZ);
    c->fastChargeMode = ReadFastChargeReg();
    {
        LONG apChgr = SpmiApid(c, 0x0210), apUsb = SpmiApid(c, 0x0213), apPd = SpmiApid(c, 0x0217);
        if (apChgr >= 0 && !c->chnChgr)  c->chnChgr  = MapPhys(SPMI_CHNLS_PA + 0x10000ull * (ULONG)apChgr, SPMI_CHN_SZ);
        if (apUsb >= 0  && !c->chnUsbin) c->chnUsbin = MapPhys(SPMI_CHNLS_PA + 0x10000ull * (ULONG)apUsb, SPMI_CHN_SZ);
        if (apPd >= 0   && !c->chnPdphy) c->chnPdphy = MapPhys(SPMI_CHNLS_PA + 0x10000ull * (ULONG)apPd, SPMI_CHN_SZ);
    }
    WdfSpinLockAcquire(c->lock);
    c->pumpMasterAck = I2cProbe7(c, 2, BQ2597X_MASTER_ADDR);
    c->pumpSlaveAck  = I2cProbe7(c, 2, BQ2597X_SLAVE_ADDR);
    WdfSpinLockRelease(c->lock);
    LOG("spmi arb=%08X tlmmN=%p tlmmS=%p pdphy=%p bq2597x(0x65=%u,0x66=%u)",
        RR(c->core, 0), c->tlmm[0], c->tlmm[1], c->chnPdphy, c->pumpMasterAck, c->pumpSlaveAck);

    Sample(c, &s);
    LOG("ok=%u dual=%u soc=%lu.%lu%% %lu mV %ld mA %ld mW %ld.%ld C fcc=%lu mWh cyc=%lu online=%u chg=%u",
        s.ok, s.dualCount, s.socPermille / 10, s.socPermille % 10,
        s.mV, s.chgMa, s.powerMw, s.tempDeciC / 10, s.tempDeciC % 10,
        s.fccMwh, s.cycles, s.online, s.chgState);
    if (s.dualCount == 2) {
        LOG("  cell0=%lumV/%ldmA/%lu%% cell1=%lumV/%ldmA/%lu%%",
            s.cells[0].mV, s.cells[0].mA, s.cells[0].socPct,
            s.cells[1].mV, s.cells[1].mA, s.cells[1].socPct);
    }
    UpdateFastCharge(c, &s);

    if (c->fastChargeMode >= 3u && !c->pdThreadObj && (c->chnPdphy || c->pumpMasterAck || c->pumpSlaveAck)) {
        HANDLE hThread = NULL;
        KeResetEvent(&c->pdStopEvt);
        st = PsCreateSystemThread(&hThread, THREAD_ALL_ACCESS, NULL, NULL, NULL, PdPpsThread, c);
        if (NT_SUCCESS(st) && hThread) {
            (VOID)ObReferenceObjectByHandle(hThread, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                            (PVOID *)&c->pdThreadObj, NULL);
            ZwClose(hThread);
        }
    }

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
    if (c->pdThreadObj) {
        KeSetEvent(&c->pdStopEvt, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(c->pdThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(c->pdThreadObj);
        c->pdThreadObj = NULL;
    }
    if (c->pumpActive) {
        WdfSpinLockAcquire(c->lock);
        Bq2597xSetCharge(c, FALSE);
        WdfSpinLockRelease(c->lock);
    }
    if (c->classHandle) { BatteryClassUnload(c->classHandle); c->classHandle = NULL; }
    if (c->core)     { MmUnmapIoSpace(c->core, SPMI_CORE_SZ); c->core = NULL; }
    if (c->obs)      { MmUnmapIoSpace(c->obs, SPMI_OBS_SZ); c->obs = NULL; }
    if (c->chnChgr)  { MmUnmapIoSpace(c->chnChgr, SPMI_CHN_SZ); c->chnChgr = NULL; }
    if (c->chnUsbin) { MmUnmapIoSpace(c->chnUsbin, SPMI_CHN_SZ); c->chnUsbin = NULL; }
    if (c->chnPdphy) { MmUnmapIoSpace(c->chnPdphy, SPMI_CHN_SZ); c->chnPdphy = NULL; }
    if (c->tlmm[0])  { MmUnmapIoSpace(c->tlmm[0], TLMM_TILE_SZ); c->tlmm[0] = NULL; }
    if (c->tlmm[1])  { MmUnmapIoSpace(c->tlmm[1], TLMM_TILE_SZ); c->tlmm[1] = NULL; }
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
    st = WdfDeviceInitAssignWdmIrpPreprocessCallback(init, BattIoctlPre, IRP_MJ_DEVICE_CONTROL, NULL, 0);
    if (!NT_SUCCESS(st)) return st;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, BATT_CTX);
    st = WdfDeviceCreate(&init, &a, &dev);
    if (!NT_SUCCESS(st)) return st;
    c = BattCtx(dev);
    c->dev = dev;
    c->tag = BATTERY_TAG_INVALID;
    KeInitializeEvent(&c->pdStopEvt, NotificationEvent, FALSE);
    { ULONG k; for (k = 0; k < RTL_NUMBER_OF(c->apidCache); k++) c->apidCache[k] = -1; }

    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfSpinLockCreate(&a, &c->lock);
    if (!NT_SUCCESS(st)) return st;

    WDF_TIMER_CONFIG_INIT_PERIODIC(&tc, BattTimer, POLL_MS);
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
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
