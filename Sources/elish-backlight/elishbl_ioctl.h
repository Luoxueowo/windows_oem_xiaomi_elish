/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * elishbl_ioctl.h -- user <-> elishbl.sys contract (KTZ8866 backlight on elish via SPB).
 * Device: \\.\ElishBacklight (Everyone RW SDDL, no admin required to adjust brightness).
 */
#pragma once

#define ELISHBL_DEVTYPE 0x8A11u

#define IOCTL_ELISHBL_GET_INFO   0x8A112400u   /* out ELISHBL_INFO (60 bytes) */
#define IOCTL_ELISHBL_SET_LEVEL  0x8A112404u   /* in  ELISHBL_SET  (8 bytes)  */
#define IOCTL_ELISHBL_READ_REG   0x8A112408u   /* in  ULONG reg (0x00..0x17), out ULONG value */
#define IOCTL_ELISHBL_SET_POWER  0x8A11240Cu   /* in  ULONG 0 = off (BL_EN bit6=0), 1 = on   */

#define ELISHBL_MAX_LEVEL 2047u

#define ELISHBL_ST_SPB_OK    0x0001u
#define ELISHBL_ST_CHIP_OK   0x0010u
#define ELISHBL_ST_BL_EN     0x0040u
#define ELISHBL_ST_DISPCTL   0x0080u
#define ELISHBL_ST_BLANKED   0x0100u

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
