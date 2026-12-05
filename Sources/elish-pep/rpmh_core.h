// SPDX-License-Identifier: MIT
/*
 * rpmh_core.h -- 3.0.0.25: pure cmd-db (Qualcomm command DB) parser, no WDK and no direct MMIO.
 * Included by elishpep_rpmh.h (driver) and test/rpmhtest.c (host): the SAME code is tested.
 *
 * Written from scratch. Format facts: Linux drivers/soc/qcom/cmd-db.c (struct cmd_db_header / rsc_hdr / entry_header;
 * the GPL-2.0 code itself was NOT copied); QualcommPEP SystemLibs/CmdDb (MIT, (c) 2026 Nika Okromtchedlishvili) -- only as a second
 * source of the same numbers, no lines of code taken.
 *
 *   +0 u32 version, +4 DB bytes 30 03 0C, +8 8 x rsc_hdr, +136 checksum (unused), +140 reserved, +144 data[]
 *   rsc_hdr (16):  u16 slv_id, header_offset, data_offset, cnt, version, rsv[3]; slv_id 0 = end of list (as in Linux)
 *   entry   (24):  u8 id[8], u32 priority[2], u32 addr, u16 len, u16 offset; offsets are relative to data[]
 *
 * All reads go through Rd (offset and length multiples of 4) and only where validated headers point; every range is
 * checked against Size BEFORE reading. The rest of the 0x20000 area is not touched. Header error => header skipped, Rc = RPDB_E_HDR;
 * entry error => flag in the record. "Fit for voting" is decided only by RpDbUsable().
 */
#pragma once

#define RPDB_MAGIC        0x0C0330DBu
#define RPDB_HDR_BYTES    144u
#define RPDB_ENT_BYTES    24u
#define RPDB_SLV_N        8u
#define RPDB_SIZE_MAX     0x20000u
#define RPDB_REC_MAX      384u           /* more records => RPDB_E_MANY, no record is read */
#define RPDB_AUX_MAX      32u

#define RPDB_SLV_ARC      3u
#define RPDB_SLV_VRM      4u
#define RPDB_SLV_BCM      5u

#define RPDB_OK           0u
#define RPDB_E_ARG        1u
#define RPDB_E_SIZE       2u
#define RPDB_E_MAGIC      3u
#define RPDB_E_HDR        4u             /* corrupt headers present (HdrErr); the rest was parsed */
#define RPDB_E_MANY       5u
#define RPDB_E_EMPTY      6u
#define RPDB_E_READ       7u             /* Rd refused (time / shutdown): table incomplete */

#define RPDB_F_DUP_SAME   0x01u          /* same name again, same address -- acceptable */
#define RPDB_F_DUP_DIFF   0x02u          /* same name with a DIFFERENT address -- reject */
#define RPDB_F_NAME       0x04u          /* empty / non-printable name */
#define RPDB_F_ADDR       0x08u          /* address 0, not a multiple of 4, or slave in address (bits 19:16) != header slv_id */
#define RPDB_F_AUX        0x10u          /* aux out of bounds; not read */
#define RPDB_F_BAD        (RPDB_F_DUP_DIFF | RPDB_F_NAME | RPDB_F_ADDR | RPDB_F_AUX)

typedef int (*RPDB_RD)(void *Ctx, unsigned int Off, unsigned int *Dst, unsigned int Words);   /* 0 => refused */

typedef struct RPDB_REC {                /* 28 bytes; REG_BINARY Rpmh_Tab */
    unsigned char  Id[8];
    unsigned int   Addr;
    unsigned char  Hdr, Slv;             /* header index 0..7, slv_id */
    unsigned short Flags, AuxLen, AuxOff;
    unsigned char  Aux[8];               /* first aux bytes */
} RPDB_REC;

typedef struct RPDB_WANT {               /* 52 bytes; REG_BINARY Rpmh_Want */
    unsigned char  Id[8];
    unsigned int   Addr;                 /* first match; 0 = none */
    unsigned short N, Flags, AuxLen, Usable;
    unsigned char  Aux[RPDB_AUX_MAX];
} RPDB_WANT;

typedef struct RPDB_STAT {               /* 20 DWORD; REG_BINARY Rpmh_Stat */
    unsigned int Rc, Version, Magic, HdrN, HdrErr;      /* HdrErr = mask of corrupt headers */
    unsigned int SlvRep;                 /* mask of headers whose slv_id was already seen (duplicate slave header) */
    unsigned int Total, Arc, Vrm, Bcm, Other;
    unsigned int VrmF;                   /* VRMs whose PMIC letter is 'f' (smpfN/ldofN = PM8009): 0 => no F rails in cmd-db */
    unsigned int DupSame, DupDiff, BadEnt;              /* records with the matching flag (both duplicates are counted) */
    unsigned int WantOk, WantMiss, WantBad;
    unsigned int MaxOff;                 /* farthest byte read + 1 */
    unsigned int Rsv;
} RPDB_STAT;

static unsigned int RpU16(const unsigned int *W, unsigned int Byte)
{
    return (W[Byte / 4u] >> ((Byte & 2u) * 8u)) & 0xFFFFu;
}

/* The only path to memory: Size bounds, alignment, MaxOff. */
static int RpRd(RPDB_RD Rd, void *Ctx, unsigned int Size, unsigned int Off, unsigned int *Dst, unsigned int Words,
                RPDB_STAT *St)
{
    if ((Off & 3u) != 0 || Off > Size || Words > (Size - Off) / 4u) return 0;
    if (!Rd(Ctx, Off, Dst, Words)) return 0;
    if (Off + Words * 4u > St->MaxOff) St->MaxOff = Off + Words * 4u;
    return 1;
}

static int RpIdEq(const unsigned char *A, const unsigned char *B)
{
    unsigned int i;
    for (i = 0; i < 8u; i++) if (A[i] != B[i]) return 0;
    return 1;
}

static int RpNameBad(const unsigned char *Id)
{
    unsigned int i, end = 0;
    if (Id[0] == 0) return 1;
    for (i = 0; i < 8u; i++) {
        if (Id[i] == 0) end = 1;
        else if (end != 0 || Id[i] < 0x21u || Id[i] > 0x7Eu) return 1;
    }
    return 0;
}

/* The resource could be used: found, no bad flags, address validated. */
static int RpDbUsable(const RPDB_WANT *W)
{
    return W->N != 0 && W->Addr != 0 && (W->Flags & RPDB_F_BAD) == 0;
}

/*
 * Hdr -- where to put the raw header (36 DWORD). Rec -- RPDB_REC_MAX records. Want[i].Id is filled by the caller.
 * Size -- area size (multiple of 4, <= RPDB_SIZE_MAX). Returns St->Rc.
 */
static unsigned int RpDbScan(RPDB_RD Rd, void *Ctx, unsigned int Size, unsigned int *Hdr, RPDB_REC *Rec, RPDB_WANT *Want,
                             unsigned int WantN, RPDB_STAT *St)
{
    unsigned int h, i, j, k, seen = 0, sum = 0, e[6], aw[(RPDB_AUX_MAX + 8u) / 4u];
    unsigned char *z;

    if (Rd == 0 || Hdr == 0 || Rec == 0 || St == 0 || (Want == 0 && WantN != 0)) return RPDB_E_ARG;
    z = (unsigned char *)St;
    for (i = 0; i < sizeof(*St); i++) z[i] = 0;
    for (i = 0; i < WantN; i++) {
        Want[i].Addr = 0;
        Want[i].N = Want[i].Flags = Want[i].AuxLen = Want[i].Usable = 0;
        for (j = 0; j < RPDB_AUX_MAX; j++) Want[i].Aux[j] = 0;
    }
    for (i = 0; i < RPDB_HDR_BYTES / 4u; i++) Hdr[i] = 0;
    if (Size < RPDB_HDR_BYTES || Size > RPDB_SIZE_MAX || (Size & 3u) != 0) return St->Rc = RPDB_E_SIZE;

    /* first only version+magic: wrong area => nothing else is read */
    if (!RpRd(Rd, Ctx, Size, 0, Hdr, 2, St)) return St->Rc = RPDB_E_READ;
    St->Version = Hdr[0];
    St->Magic = Hdr[1];
    if (Hdr[1] != RPDB_MAGIC) return St->Rc = RPDB_E_MAGIC;
    if (!RpRd(Rd, Ctx, Size, 8, Hdr + 2, RPDB_HDR_BYTES / 4u - 2u, St)) return St->Rc = RPDB_E_READ;

    for (h = 0; h < RPDB_SLV_N; h++) {                       /* pass 1: headers only, no record reads */
        unsigned int b = 8u + 16u * h, slv = RpU16(Hdr, b), ent = RPDB_HDR_BYTES + RpU16(Hdr, b + 2u);
        unsigned int aux = RPDB_HDR_BYTES + RpU16(Hdr, b + 4u), cnt = RpU16(Hdr, b + 6u);
        if (slv == 0) break;
        St->HdrN++;
        if (slv > 7u || (ent & 3u) != 0 || ent > Size || aux > Size || cnt > (Size - ent) / RPDB_ENT_BYTES) {
            St->HdrErr |= 1u << h;
            continue;
        }
        if ((seen & (1u << slv)) != 0) St->SlvRep |= 1u << h;
        seen |= 1u << slv;
        sum += cnt;
    }
    if (sum > RPDB_REC_MAX) return St->Rc = RPDB_E_MANY;

    for (h = 0; h < St->HdrN; h++) {
        unsigned int b = 8u + 16u * h, slv = RpU16(Hdr, b), ent = RPDB_HDR_BYTES + RpU16(Hdr, b + 2u);
        unsigned int aux = RPDB_HDR_BYTES + RpU16(Hdr, b + 4u), cnt = RpU16(Hdr, b + 6u);
        if ((St->HdrErr & (1u << h)) != 0) continue;
        for (i = 0; i < cnt; i++) {
            RPDB_REC *r = &Rec[St->Total];
            unsigned int n = 0, sh = 0;
            if (!RpRd(Rd, Ctx, Size, ent + i * RPDB_ENT_BYTES, e, 6, St)) return St->Rc = RPDB_E_READ;
            for (k = 0; k < 8u; k++) {
                r->Id[k] = (unsigned char)(e[k / 4u] >> (8u * (k & 3u)));
                r->Aux[k] = 0;
            }
            r->Addr = e[4];
            r->Hdr = (unsigned char)h;
            r->Slv = (unsigned char)slv;
            r->AuxLen = (unsigned short)(e[5] & 0xFFFFu);
            r->AuxOff = (unsigned short)(e[5] >> 16);
            r->Flags = 0;
            if (RpNameBad(r->Id)) r->Flags |= RPDB_F_NAME;
            if (r->Addr == 0 || (r->Addr & 3u) != 0 || (r->Addr >> 16) != slv) r->Flags |= RPDB_F_ADDR;
            for (k = 0; k < sizeof(aw) / sizeof(aw[0]); k++) aw[k] = 0;
            if (r->AuxLen != 0) {
                unsigned int a = aux + r->AuxOff;            /* <= 144 + 2 * 65535: no overflow */
                if (a > Size || r->AuxLen > Size - a) {
                    r->Flags |= RPDB_F_AUX;
                } else {
                    n = (r->AuxLen < RPDB_AUX_MAX) ? r->AuxLen : RPDB_AUX_MAX;
                    sh = a & 3u;
                    /* Size is a multiple of 4, so rounding up stays in bounds (RpRd checks anyway) */
                    if (!RpRd(Rd, Ctx, Size, a - sh, aw, (sh + n + 3u) / 4u, St)) return St->Rc = RPDB_E_READ;
                }
            }
#define RP_AUXB(k) ((unsigned char)(aw[(sh + (k)) / 4u] >> (8u * ((sh + (k)) & 3u))))
            for (k = 0; k < 8u && k < n; k++) r->Aux[k] = RP_AUXB(k);
            St->Total++;
            if (slv == RPDB_SLV_ARC) St->Arc++;
            else if (slv == RPDB_SLV_VRM) {
                St->Vrm++;
                if (r->Id[3] == 'f' && ((r->Id[0] == 's' && r->Id[1] == 'm' && r->Id[2] == 'p') ||
                                        (r->Id[0] == 'l' && r->Id[1] == 'd' && r->Id[2] == 'o'))) St->VrmF++;
            } else if (slv == RPDB_SLV_BCM) St->Bcm++;
            else St->Other++;
            for (j = 0; j < WantN; j++) {
                if (!RpIdEq(Want[j].Id, r->Id)) continue;
                if (Want[j].N == 0) {                        /* first match -- as Linux; duplicates -- via flags below */
                    Want[j].Addr = r->Addr;
                    Want[j].AuxLen = r->AuxLen;
                    for (k = 0; k < n; k++) Want[j].Aux[k] = RP_AUXB(k);
                }
                Want[j].N++;
            }
#undef RP_AUXB
        }
    }

    for (i = 0; i < St->Total; i++) {
        for (j = i + 1u; j < St->Total; j++) {
            unsigned short f;
            if (!RpIdEq(Rec[i].Id, Rec[j].Id)) continue;
            f = (unsigned short)((Rec[i].Addr == Rec[j].Addr) ? RPDB_F_DUP_SAME : RPDB_F_DUP_DIFF);
            Rec[i].Flags |= f;
            Rec[j].Flags |= f;
        }
        if ((Rec[i].Flags & RPDB_F_DUP_SAME) != 0) St->DupSame++;
        if ((Rec[i].Flags & RPDB_F_DUP_DIFF) != 0) St->DupDiff++;
        if ((Rec[i].Flags & (RPDB_F_NAME | RPDB_F_ADDR | RPDB_F_AUX)) != 0) St->BadEnt++;
        for (j = 0; j < WantN; j++) if (RpIdEq(Want[j].Id, Rec[i].Id)) Want[j].Flags |= Rec[i].Flags;
    }
    St->Rc = (St->HdrErr != 0) ? RPDB_E_HDR : ((St->Total == 0) ? RPDB_E_EMPTY : RPDB_OK);
    for (j = 0; j < WantN; j++) {
        /* corrupt headers => a duplicate may have stayed unread, so nothing is considered usable */
        Want[j].Usable = (unsigned short)(St->Rc == RPDB_OK && RpDbUsable(&Want[j]));
        if (Want[j].Usable != 0) St->WantOk++;
        else if (Want[j].N == 0) St->WantMiss++;
        else St->WantBad++;
    }
    return St->Rc;
}
