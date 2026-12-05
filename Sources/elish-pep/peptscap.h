// SPDX-License-Identifier: MIT
/*
 * peptscap.h — pure logic of the "TSENS cap" module, elishpep 3.0.0.26.
 *
 * No kernel/WDK dependencies (only int / unsigned int / unsigned char), like pepthr.h. The same file is included by
 * elishpep_tscap.h (driver, PASSIVE timer, once per tick = 1 s) and test/tscapsim.c (host). No MMIO here: the input is the raw
 * TSENS0 STATUS values already read by PepTsSample this tick.
 *
 * Domain levels (each domain uses ITS OWN core sensors, GPU is not counted):
 *   0 = no cap; 1 = T >= T1 => ceiling Idx1; 2 = T >= T2 => ceiling Idx2 (<= Idx1). The level goes up at once, down one step at a
 *   time, only after MinS CONSECUTIVE good ticks with T <= threshold - Hyst.
 *   Fault = BadRun bad ticks in a row (at least one domain sensor invalid / out of range / stuck, or all of TSENS0
 *   frozen): ceiling = min(safe index PepFailSafe, level ceiling), i.e. the ceiling in Fault is NEVER higher than before it.
 *   A bad tick, even before BadRun, does not allow lifting the cap, but good sensors can still TIGHTEN it.
 *   Exit from Fault = MinS good ticks in a row, always to level 2, then the normal release.
 * The values here only limit from above: PepDomCap takes the minimum of PepMaxIdx and the old 85/95 degC limiter.
 */
#ifndef PEPTSCAP_H
#define PEPTSCAP_H

#define TSC_DOMS      3
#define TSC_SENS      16
#define TSC_S_FIRST   1u                 /* CPU sensors: 1..14 (0 aoss, 15 gpu-top are not ours) */
#define TSC_S_LAST    14u
#define TSC_NOCAP     0xFFu
#define TSC_ROWS_MAX  40u

#define TSC_KEY       0x32504143u        /* TsCapKey: double key of mode 2 (ASCII "CAP2", little-endian) */
#ifndef TSC_CAP_ALLOWED
#define TSC_CAP_ALLOWED 0                /* 0: no mode 2 (cap) in this build, TsCapMode=2 acts as 1 (log only); 1 = host tests or a separate build only */
#endif
#define TSC_ST_VALID  (1u << 21)         /* TSENS v2 Sn_STATUS: 11:0 = signed degC*10, 21 = valid */
#define TSC_T_MIN     (-200)             /* degC*10: plausible die limits (narrower than the old code's -40..150) */
#define TSC_T_MAX     1250
#define TSC_NONE      (-100000)

/* ---------------- parameters ---------------- */

/* bits of TSC_RAW.Have (value present and of the right type/length) and TSC_CFG.Rej (rejected => default) */
#define TSC_P_MODE    0x0001u
#define TSC_P_KEY     0x0002u
#define TSC_P_T1      0x0004u
#define TSC_P_T2      0x0008u
#define TSC_P_HYST    0x0010u
#define TSC_P_MINS    0x0020u
#define TSC_P_STUCK   0x0040u
#define TSC_P_IDX1    0x0080u
#define TSC_P_IDX2    0x0100u
#define TSC_P_ORDER   0x0200u            /* Rej only: T2 < T1 + 2 degC => both defaults, or Idx2 > Idx1 => clamped */

typedef struct _TSC_RAW {
    unsigned int  Have;
    unsigned int  Mode, Key, T1, T2, Hyst, MinS, StuckS;
    unsigned char Idx1[TSC_DOMS], Idx2[TSC_DOMS];
} TSC_RAW;

typedef struct _TSC_CFG {
    unsigned int  Mode;                  /* 0 off, 1 log only, 2 cap */
    int           T1, T2, Hyst;          /* °C*10 */
    unsigned int  MinS, BadRun, StuckS;
    int           StuckD;                /* degC*10: how much the other sensors had to change while this one was "stuck" */
    unsigned char Idx1[TSC_DOMS], Idx2[TSC_DOMS];
    unsigned int  Rej;
} TSC_CFG;

static unsigned int TscOneOf(const TSC_RAW *r, unsigned int bit, unsigned int v, unsigned int lo, unsigned int hi,
                             unsigned int def, unsigned int *rej)
{
    if ((r->Have & bit) == 0) return def;
    if (v < lo || v > hi) {
        *rej |= bit;
        return def;
    }
    return v;
}

/* Mode: 1 => 1; 2 => 1 (TSC_CAP_ALLOWED 0), otherwise 2 only with TsCapKey == TSC_KEY, 1 without it; everything else => 0. */
static unsigned int TscMode(const TSC_RAW *r)
{
    if ((r->Have & TSC_P_MODE) == 0) return 0;
    if (r->Mode == 1) return 1;
#if TSC_CAP_ALLOWED
    if (r->Mode == 2) return ((r->Have & TSC_P_KEY) != 0 && r->Key == TSC_KEY) ? 2u : 1u;
#else
    if (r->Mode == 2) return 1;
#endif
    return 0;
}

/* rows[d] = rows of the domain's expected LUT (17/18/21). */
static void TscParse(const TSC_RAW *r, const unsigned int *rows, TSC_CFG *c)
{
    static const unsigned char def1[TSC_DOMS] = { 13, 9, 8 };      /* 1516 / 1670 / 1747 MHz */
    static const unsigned char def2[TSC_DOMS] = { 10, 7, 6 };      /* 1248 / 1478 / 1516 MHz (= PepThrFloor) */
    unsigned int d, ok1, ok2;

    c->Rej = 0;
    c->Mode = TscMode(r);
    if ((r->Have & TSC_P_MODE) != 0 && r->Mode > 2) c->Rej |= TSC_P_MODE;
    if ((r->Have & TSC_P_MODE) != 0 && r->Mode == 2 && c->Mode != 2) c->Rej |= TSC_P_KEY;
    c->T1 = (int)TscOneOf(r, TSC_P_T1, r->T1, 600, 900, 750, &c->Rej);
    c->T2 = (int)TscOneOf(r, TSC_P_T2, r->T2, 600, 900, 800, &c->Rej);
    if (c->T2 < c->T1 + 20) {
        c->T1 = 750;
        c->T2 = 800;
        c->Rej |= TSC_P_ORDER;
    }
    c->Hyst = (int)TscOneOf(r, TSC_P_HYST, r->Hyst, 20, 150, 50, &c->Rej);
    c->MinS = TscOneOf(r, TSC_P_MINS, r->MinS, 5, 300, 10, &c->Rej);
    c->StuckS = TscOneOf(r, TSC_P_STUCK, r->StuckS, 30, 600, 60, &c->Rej);
    c->StuckD = 60;
    c->BadRun = 2;

    ok1 = ((r->Have & TSC_P_IDX1) != 0) ? 1u : 0u;
    ok2 = ((r->Have & TSC_P_IDX2) != 0) ? 1u : 0u;
    for (d = 0; d < TSC_DOMS; d++) {
        if (ok1 != 0 && r->Idx1[d] >= rows[d]) { ok1 = 0; c->Rej |= TSC_P_IDX1; }
        if (ok2 != 0 && r->Idx2[d] >= rows[d]) { ok2 = 0; c->Rej |= TSC_P_IDX2; }
    }
    for (d = 0; d < TSC_DOMS; d++) {
        c->Idx1[d] = (ok1 != 0) ? r->Idx1[d] : def1[d];
        c->Idx2[d] = (ok2 != 0) ? r->Idx2[d] : def2[d];
        if (c->Idx2[d] > c->Idx1[d]) {                             /* level 2 is never higher than level 1 */
            c->Idx2[d] = c->Idx1[d];
            c->Rej |= TSC_P_ORDER;
        }
    }
}

/* ---------------- sensors ---------------- */

/* TSENS0 sensor => domain (as gTsDomOf in elishpep.c): 1-5 silver (cpu0-3, cluster0); 6-9, 11-13 gold; 10, 14 prime. */
static const unsigned char gTscDomOf[TSC_SENS] = { 0xFF, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 1, 1, 1, 2, 0xFF };

typedef struct _TSC_SENSOR {
    int          Last;                   /* last good value, TSC_NONE = none yet */
    unsigned int Same;                   /* consecutive ticks with exactly this value */
    int          Lo, Hi;                 /* span of the maximum of the OTHER CPU sensors while this value does not change */
} TSC_SENSOR;

typedef struct _TSC_SAMPLE {
    int          T[TSC_DOMS];            /* maximum of the domain's good sensors or TSC_NONE */
    unsigned int Bad[TSC_DOMS];          /* 1 = the domain has no complete good readings this tick */
    unsigned int BadMask;                /* sensors: invalid / out of range / stuck */
    unsigned int StuckMask;              /* stuck only */
    unsigned int Frozen;                 /* all of TSENS0 frozen */
} TSC_SAMPLE;

static int TscDecode(unsigned int raw)
{
    int t = (int)(raw & 0xFFFu);
    if ((raw & TSC_ST_VALID) == 0) return TSC_NONE;
    if ((t & 0x800) != 0) t -= 0x1000;
    if (t < TSC_T_MIN || t > TSC_T_MAX) return TSC_NONE;
    return t;
}

static void TscSensInit(TSC_SENSOR *s)
{
    unsigned int n;
    for (n = 0; n < TSC_SENS; n++) {
        s[n].Last = TSC_NONE;
        s[n].Same = 0;
        s[n].Lo = 0;
        s[n].Hi = 0;
    }
}

/* One sensor tick. raw[0..15] = TSENS0 STATUS. Stuck = exactly the same value for >= StuckS ticks while the maximum
 * of the remaining sensors moved by >= StuckD in that time (on pipa under Linux the longest repeat is 4 samples of 1 s). The whole
 * controller frozen = NO CPU sensor changed for >= StuckS ticks. */
static void TscSensStep(const TSC_CFG *c, TSC_SENSOR *s, const unsigned int *raw, TSC_SAMPLE *o)
{
    int t[TSC_SENS];
    unsigned int n, k, d, minSame = 0xFFFFFFFFu, seen = 0;

    for (d = 0; d < TSC_DOMS; d++) {
        o->T[d] = TSC_NONE;
        o->Bad[d] = 0;
    }
    o->BadMask = 0;
    o->StuckMask = 0;
    o->Frozen = 0;
    for (n = 0; n < TSC_SENS; n++) {
        t[n] = (n >= TSC_S_FIRST && n <= TSC_S_LAST) ? TscDecode(raw[n]) : TSC_NONE;
    }
    for (n = TSC_S_FIRST; n <= TSC_S_LAST; n++) {
        int ref = TSC_NONE;

        d = gTscDomOf[n];
        if (t[n] == TSC_NONE) {
            o->BadMask |= 1u << n;
            o->Bad[d] = 1;
            continue;                                              /* the Same history is not touched: a gap does not "heal" it */
        }
        for (k = TSC_S_FIRST; k <= TSC_S_LAST; k++) {
            if (k != n && t[k] > ref) ref = t[k];
        }
        if (s[n].Last != t[n]) {
            s[n].Last = t[n];
            s[n].Same = 0;
            s[n].Lo = ref;
            s[n].Hi = ref;
        } else {
            if (s[n].Same < 0xFFFFFFFFu) s[n].Same++;
            if (ref != TSC_NONE) {
                if (s[n].Lo == TSC_NONE || ref < s[n].Lo) s[n].Lo = ref;
                if (s[n].Hi == TSC_NONE || ref > s[n].Hi) s[n].Hi = ref;
            }
            if (s[n].Same >= c->StuckS && s[n].Hi - s[n].Lo >= c->StuckD) {
                o->StuckMask |= 1u << n;
                o->BadMask |= 1u << n;
                o->Bad[d] = 1;
            }
        }
        seen++;
        if (s[n].Same < minSame) minSame = s[n].Same;
        /* A stuck sensor also takes part in the maximum: its value can only tighten the cap, not loosen it. */
        if (t[n] > o->T[d]) o->T[d] = t[n];
    }
    if (seen != 0 && minSame >= c->StuckS) {
        o->Frozen = 1;
        for (d = 0; d < TSC_DOMS; d++) o->Bad[d] = 1;
    }
}

/* ---------------- domain state machine ---------------- */

typedef struct _TSC_DOM {
    unsigned int Lvl;                    /* 0..2 */
    unsigned int Fault;                  /* 1 = hold the safe index */
    unsigned int BadRun, GoodRun, CoolRun;
} TSC_DOM;

static void TscDomInit(TSC_DOM *s)
{
    s->Lvl = 0;
    s->Fault = 0;
    s->BadRun = 0;
    s->GoodRun = 0;
    s->CoolRun = 0;
}

/* Returns 1 if the level or Fault changed. */
static unsigned int TscDomStep(const TSC_CFG *c, TSC_DOM *s, int t, unsigned int bad)
{
    unsigned int l0 = s->Lvl, f0 = s->Fault;

    if (t != TSC_NONE) {                                           /* up -- at once, even on a bad tick */
        unsigned int want = (t >= c->T2) ? 2u : (t >= c->T1) ? 1u : 0u;
        if (want > s->Lvl) {
            s->Lvl = want;
            s->CoolRun = 0;
        }
    }
    if (bad != 0 || t == TSC_NONE) {
        s->GoodRun = 0;
        s->CoolRun = 0;
        if (s->BadRun < 0xFFFFFFFFu) s->BadRun++;
        if (s->BadRun >= c->BadRun) s->Fault = 1;
    } else {
        s->BadRun = 0;
        if (s->Fault != 0) {
            if (++s->GoodRun >= c->MinS) {
                s->Fault = 0;
                s->Lvl = 2;                                        /* exit from Fault -- always via the lowest ceiling */
                s->GoodRun = 0;
                s->CoolRun = 0;
            }
        } else if (s->Lvl != 0) {
            int thr = (s->Lvl == 2) ? c->T2 : c->T1;
            if (t <= thr - c->Hyst) {
                if (++s->CoolRun >= c->MinS) {
                    s->Lvl--;
                    s->CoolRun = 0;
                }
            } else {
                s->CoolRun = 0;
            }
        }
    }
    return (s->Lvl != l0 || s->Fault != f0) ? 1u : 0u;
}

/* Domain ceiling (LUT index or TSC_NOCAP). safe = safe index PepFailSafe; safe >= rows (unknown) => 0. */
static unsigned int TscDomCap(const TSC_CFG *c, const TSC_DOM *s, unsigned int d, unsigned int safe, unsigned int rows)
{
    unsigned int cap = (s->Lvl == 2) ? c->Idx2[d] : (s->Lvl == 1) ? c->Idx1[d] : TSC_NOCAP;
    if (s->Fault != 0) {
        if (safe >= rows) safe = 0;
        if (safe < cap) cap = safe;
    }
    return cap;
}

/* ---------------- permission to act and readback ---------------- */

#define TSC_W_ON      0u                 /* cap allowed */
#define TSC_W_OFF     1u                 /* TsCapMode 0 */
#define TSC_W_LOG     2u                 /* mode 1 (or 2 without the key) */
#define TSC_W_KILL    3u                 /* TsCap_AutoKill != 0 */
#define TSC_W_E2      4u                 /* E2 disabled => log only */
#define TSC_W_FS      5u                 /* PepFailSafe already fired: no more writes, hardware on safe indices */
#define TSC_W_TRY     6u                 /* E2_TryIdx confirmation in progress: the cap would break it */
#define TSC_W_PEND    7u                 /* TsCap_Pend not yet on disk (or attempts exhausted) */
#define TSC_W_SHUT    8u                 /* shutdown has started: the boot's first ceiling is no longer set */

static unsigned int TscGate(unsigned int mode, unsigned int kill, unsigned int e2on, unsigned int fs, unsigned int tryPend)
{
    if (mode == 0) return TSC_W_OFF;
    if (kill != 0) return TSC_W_KILL;
    if (mode != 2) return TSC_W_LOG;
    if (fs != 0) return TSC_W_FS;
    if (e2on == 0) return TSC_W_E2;
    if (tryPend != 0) return TSC_W_TRY;
    return TSC_W_ON;
}

/* Mode at runtime -- only downwards until reboot. */
static unsigned int TscModeDown(unsigned int cur, unsigned int live)
{
    return (live < cur) ? live : cur;
}

#define TSC_RB_SKIP   0u                 /* a foreign write in progress -- no verdict */
#define TSC_RB_OK     1u
#define TSC_RB_BAD    2u
#define TSC_RB_RUN    3u                 /* in a row => PepFailSafe(FS_TSCAP) */

/* before/after = LastIdx before and after reading +0x320; busy = gInFlight != 0 before or after. */
static unsigned int TscRbVerdict(int before, unsigned int rb, int after, unsigned int busy)
{
    if (busy != 0 || before < 0 || before != after) return TSC_RB_SKIP;
    return (rb == (unsigned int)before) ? TSC_RB_OK : TSC_RB_BAD;
}

/* Returns 1 when TSC_RB_RUN mismatches in a row. SKIP does not change the counter. */
static unsigned int TscRbStep(unsigned int *run, unsigned int v)
{
    if (v == TSC_RB_OK) *run = 0;
    else if (v == TSC_RB_BAD) (*run)++;
    return (v == TSC_RB_BAD && *run >= TSC_RB_RUN) ? 1u : 0u;
}

#endif /* PEPTSCAP_H */
