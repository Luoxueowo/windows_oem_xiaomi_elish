/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * elishbl_ioctl.h -- user <-> elishbl.sys contract (KTZ8866 backlight on elish via SPB).
 * Device: \\.\ElishBacklight (Everyone RW SDDL, no admin required to adjust brightness).
 */
#pragma once

#define ELISHBL_DEVTYPE 0x8A11u

#define IOCTL_ELISHBL_GET_INFO    0x8A112400u   /* out ELISHBL_INFO (60 bytes) */
#define IOCTL_ELISHBL_SET_LEVEL   0x8A112404u   /* in  ELISHBL_SET  (8 bytes)  */
#define IOCTL_ELISHBL_READ_REG    0x8A112408u   /* in  ULONG reg (0x00..0x17), out ULONG value */
#define IOCTL_ELISHBL_SET_POWER   0x8A11240Cu   /* in  ULONG 0 = off (BL_EN bit6=0), 1 = on   */
#define IOCTL_ELISHBL_WAIT_PWRKEY 0x8A112410u   /* out ULONG ELISHBL_PWR_* (blocks until short press) */
/* f673 (2026-12-21): the short-press-power action is OFF by default (it fired on its own
 * because the PMIC's latched power-key status bit is also cleared by Windows' own PMIC
 * path, which made every unrelated clear look like a "short press").  These two IOCTLs
 * make it controllable and diagnosable without touching the driver again:
 *   SET_PWRKEY : in ULONG 0 = off / 1 = on, out ULONG = previous state.
 *   READ_PON   : out ULONG = raw PM8150 PON_RT_STS value (for mapping the status bits). */
#define IOCTL_ELISHBL_SET_PWRKEY  0x8A112414u   /* in  ULONG 0/1, out ULONG previous state */
#define IOCTL_ELISHBL_READ_PON    0x8A112418u   /* out ULONG raw PON_RT_STS */

#define ELISHBL_PWR_LOCK_OFF 1u
#define ELISHBL_PWR_WAKE_ON  2u

#define ELISHBL_MAX_LEVEL 2047u

#define ELISHBL_ST_SPB_OK    0x0001u
#define ELISHBL_ST_CHIP_OK   0x0010u
#define ELISHBL_ST_BL_EN     0x0040u
#define ELISHBL_ST_DISPCTL   0x0080u
#define ELISHBL_ST_BLANKED   0x0100u
#define ELISHBL_ST_PWRKEY    0x0200u
#define ELISHBL_ST_PWRKEY_EN 0x0400u   /* f673: the short-press action is currently enabled */

#pragma pack(push, 4)
typedef struct _ELISHBL_INFO {
    unsigned long Version;
    unsigned long State;
    unsigned long Level;
    unsigned long MaxLevel;
    unsigned long MinLevel;
    unsigned long LastError;
    unsigned long Xfers;
    unsigned long Errors;
    unsigned long Reserved;
    unsigned char Regs[24];
} ELISHBL_INFO;

typedef struct _ELISHBL_SET {
    unsigned long Level;
    unsigned long Flags;
} ELISHBL_SET;
#pragma pack(pop)

#define ELISHBL_SETF_PERSIST   0x1u
#define ELISHBL_SETF_BELOWMIN  0x2u
