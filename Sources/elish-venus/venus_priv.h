/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
/*
 * venus_priv.h - Internal shared declarations for elish-venus.sys
 */

#include <ntddk.h>
#include <ntstrsafe.h>
#include "venus_regs.h"
#include "win_iris_ioctl.h"

#define VENUS_TAG                           'snVd'

#define HFI_OUTPUT_ORDER_DISPLAY            0x01000001u
#define HFI_OUTPUT_ORDER_DECODE             0x01000002u

C_ASSERT(sizeof(WIN_IRIS_INFO) == 192);
C_ASSERT(sizeof(WIN_IRIS_OPEN_REQ) == 16);
C_ASSERT(sizeof(WIN_IRIS_OPEN_RESP) == 24);
C_ASSERT(sizeof(WIN_IRIS_CLOSE_REQ) == 8);
C_ASSERT(sizeof(WIN_IRIS_DECODE_REQ) == 24);
C_ASSERT(sizeof(WIN_IRIS_DECODE_RESP) == 48);

/* Common HFI packet headers */
typedef struct _HFI_PKT_HDR {
    ULONG size;
    ULONG pkt_type;
} HFI_PKT_HDR;

typedef struct _HFI_SESSION_HDR_PKT {
    HFI_PKT_HDR hdr;
    ULONG       session_id;
} HFI_SESSION_HDR_PKT;

/* Shared globals & functions in dbyvenus.c */
extern WIN_IRIS_INFO  g_info;
extern volatile UCHAR *g_venus;
extern UCHAR          g_hfiRxBuf[16384];

VOID    VLog(const CHAR *fmt, ...);
BOOLEAN HfiWriteCmd(const VOID *pkt, ULONG pktBytes);
BOOLEAN HfiReadQueue(ULONG qIdx, UCHAR *outBuf, ULONG maxBytes, ULONG *outBytes);
VOID    HfiDumpSfr(VOID);
VOID    VenusAckIrq(VOID);

/* Decoder session engine in venus_dec.c */
VOID     VenusDecInit(VOID);
VOID     VenusDecCleanupAll(VOID);
NTSTATUS VenusDecHandleIoctl(ULONG code, PVOID sysBuf, ULONG inLen, ULONG outLen, ULONG *infoBytes);
