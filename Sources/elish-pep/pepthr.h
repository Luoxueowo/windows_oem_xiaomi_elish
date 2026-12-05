// SPDX-License-Identifier: MIT
/*
 * pepthr.h — pure logic of the stepped thermal limiter, elishpep 3.0.0.18.
 *
 * No kernel/WDK dependencies: only int / unsigned int / unsigned char. The same file is included by elishpep.c
 * (driver, called from the PASSIVE timer once per tick) and test/thrsim.c (host simulation, gcc/clang). No state outside
 * PEPTHR_ST, no global variables.
 *
 * Model (PepThrMode=1), T = maximum of the decision sensors, degC*10, tick = 1 s:
 *   T > Hard            => ceiling 0 for all domains at once, Latch=1; Latch is left only at T <= Soft-Hyst => ceiling Floor;
 *   High < T <= Hard    => gold/prime -3, silver -1 (per tick);
 *   Mid  < T <= High    => gold/prime -2, silver -1;
 *   Soft < T <= Mid     => gold/prime -1, silver unchanged;
 *   Soft-Hyst < T <= Soft => hold;
 *   T <= Soft-Hyst      => +1 every UpS s, but not earlier than HoldS s after the last tick with T > Soft (LastDn);
 *                          ceiling >= MaxIdx => no ceiling (PEPTHR_NOCAP).
 *   Soft steps never go below Floor; the first step from "no ceiling" counts from the current LastIdx (not from MaxIdx).
 */
#ifndef PEPTHR_H
#define PEPTHR_H

#define PEPTHR_DOMS    3
#define PEPTHR_NOCAP   0xFFu
#define PEPTHR_BANDS   8

/* event reasons (ring Pep_ThrRing, field reason) */
#define PEPTHR_R_NONE  0u
#define PEPTHR_R_DN1   1u      /* Soft < T <= Mid */
#define PEPTHR_R_DN2   2u      /* Mid < T <= High */
#define PEPTHR_R_DN3   3u      /* High < T <= Hard */
#define PEPTHR_R_HARD  4u      /* T > Hard: all ceilings 0 */
#define PEPTHR_R_HEXIT 5u      /* exit from Hard: ceiling = Floor */
#define PEPTHR_R_UP    6u      /* +1 */
#define PEPTHR_R_LEG   8u      /* PepThrMode=0: legacy state change 0/1/2 (driver only) */

typedef struct _PEPTHR_CFG {
    int           Soft, Mid, High, Hard, Hyst;   /* °C*10; Soft <= Mid <= High <= Hard, Hyst > 0 */
    unsigned int  HoldS, UpS;                    /* s (ticks) */
    unsigned char Floor[PEPTHR_DOMS];            /* already min(Floor, MaxIdx) */
    unsigned char MaxIdx[PEPTHR_DOMS];           /* domain PepMaxIdx ceiling (<= Rows-1) */
} PEPTHR_CFG;

typedef struct _PEPTHR_ST {
    unsigned char Cap[PEPTHR_DOMS];              /* LUT index or PEPTHR_NOCAP */
    unsigned char Latch;                         /* 1 — Hard */
    unsigned int  LastDn, LastUp;                /* tick of the last T > Soft (downward pressure) / of the last upward step */
    int           Dir;                           /* direction of the last change: -1, +1, 0 = none yet */
    unsigned int  Rev;                           /* direction reversals */
} PEPTHR_ST;

/* steps down per tick: [band 0..2][silver, gold, prime] */
static const unsigned char gPepThrDn[3][PEPTHR_DOMS] = { { 0, 1, 1 }, { 1, 2, 2 }, { 1, 3, 3 } };

static void PepThrInit(PEPTHR_ST *s)
{
    unsigned int d;
    for (d = 0; d < PEPTHR_DOMS; d++) s->Cap[d] = (unsigned char)PEPTHR_NOCAP;
    s->Latch = 0;
    s->LastDn = 0;
    s->LastUp = 0;
    s->Dir = 0;
    s->Rev = 0;
}

/* Temperature band for Pep_ThrTBand: <60, 60-70, 70-75, 75-80, 80-85, 85-90, 90-95, >=95 degC. */
static unsigned int PepThrBand(int t)
{
    static const int lim[PEPTHR_BANDS - 1] = { 600, 700, 750, 800, 850, 900, 950 };
    unsigned int b = 0;
    while (b < PEPTHR_BANDS - 1 && t >= lim[b]) b++;
    return b;
}

/* One tick. last[d] = last written index of the domain (-1 = not written). Returns the reason (PEPTHR_R_*) if
 * at least one ceiling or Latch changed, else PEPTHR_R_NONE. Tick = monotonic seconds counter (overflow is
 * safe: only unsigned differences are used). */
static unsigned int PepThrStep(const PEPTHR_CFG *c, PEPTHR_ST *s, int t, unsigned int tick, const int *last)
{
    unsigned char nc[PEPTHR_DOMS];
    unsigned int d, reason = PEPTHR_R_NONE, changed = 0;
    int dir = 0;
    unsigned char latch0 = s->Latch;

    for (d = 0; d < PEPTHR_DOMS; d++) nc[d] = s->Cap[d];

    if (t > c->Hard) {
        for (d = 0; d < PEPTHR_DOMS; d++) nc[d] = 0;
        s->Latch = 1;
        s->LastDn = tick;
        reason = PEPTHR_R_HARD;
        dir = -1;
    } else if (s->Latch != 0) {
        if (t <= c->Soft - c->Hyst) {
            s->Latch = 0;
            for (d = 0; d < PEPTHR_DOMS; d++) {
                nc[d] = (unsigned char)((c->Floor[d] >= c->MaxIdx[d]) ? PEPTHR_NOCAP : c->Floor[d]);
            }
            s->LastUp = tick;
            reason = PEPTHR_R_HEXIT;
            dir = 1;
        }
        /* otherwise: hold 0 until T <= Soft-Hyst */
    } else if (t > c->Soft) {
        unsigned int band = (t > c->High) ? 2u : (t > c->Mid) ? 1u : 0u;
        for (d = 0; d < PEPTHR_DOMS; d++) {
            unsigned int step = gPepThrDn[band][d];
            unsigned int mx = c->MaxIdx[d], fl = c->Floor[d], base, v;
            if (step == 0) continue;
            if (fl > mx) fl = mx;
            if (s->Cap[d] == PEPTHR_NOCAP) {
                base = (last[d] < 0 || (unsigned int)last[d] > mx) ? mx : (unsigned int)last[d];
            } else {
                base = s->Cap[d];
                if (base > mx) base = mx;
            }
            v = (base >= fl + step) ? base - step : fl;
            /* an existing ceiling is only lowered here; from "no ceiling" set max(LastIdx-step, Floor) */
            if (s->Cap[d] == PEPTHR_NOCAP || v < s->Cap[d]) nc[d] = (unsigned char)v;
        }
        s->LastDn = tick;                        /* "downward pressure": HoldS counts from the last tick with T > Soft */
        reason = PEPTHR_R_DN1 + band;
        dir = -1;
    } else if (t > c->Soft - c->Hyst) {
        /* hold */
    } else {
        unsigned int any = 0;
        for (d = 0; d < PEPTHR_DOMS; d++) any |= (s->Cap[d] != PEPTHR_NOCAP) ? 1u : 0u;
        if (any != 0 && tick - s->LastDn >= c->HoldS && tick - s->LastUp >= c->UpS) {
            for (d = 0; d < PEPTHR_DOMS; d++) {
                unsigned int v;
                if (s->Cap[d] == PEPTHR_NOCAP) continue;
                v = (unsigned int)s->Cap[d] + 1u;
                nc[d] = (unsigned char)((v >= c->MaxIdx[d]) ? PEPTHR_NOCAP : v);
            }
            s->LastUp = tick;
            reason = PEPTHR_R_UP;
            dir = 1;
        }
    }

    for (d = 0; d < PEPTHR_DOMS; d++) {
        if (nc[d] != s->Cap[d]) changed = 1;
        s->Cap[d] = nc[d];
    }
    if (changed == 0 && s->Latch == latch0) return PEPTHR_R_NONE;
    if (changed != 0) {
        if (s->Dir != 0 && s->Dir != dir) s->Rev++;
        s->Dir = dir;
    }
    return reason;
}

#endif /* PEPTHR_H */
