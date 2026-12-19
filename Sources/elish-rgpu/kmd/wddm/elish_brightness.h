/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Elish brightness percentage <-> KTZ8866 hardware level conversion.
 * Kept in the WDDM KMD so DXGK_BRIGHTNESS_INTERFACE and the standalone
 * elish-backlight driver use the same 0..2047 transfer curve.
 */
#pragma once

#define ELISH_BL_MAX      2047u
#define ELISH_BL_MIN_LIT  8u

static __inline ULONG EgBrightnessPctToLevel(UCHAR pct)
{
    if (pct == 0u) return 0u;
    if (pct > 100u) pct = 100u;
    return ELISH_BL_MIN_LIT +
        ((ELISH_BL_MAX - ELISH_BL_MIN_LIT) * (ULONG)pct * (ULONG)pct) / 10000u;
}

static __inline UCHAR EgBrightnessLevelToPct(ULONG level)
{
    UCHAR pct = 0u;
    if (level >= ELISH_BL_MAX) return 100u;
    while (pct < 100u && EgBrightnessPctToLevel((UCHAR)(pct + 1u)) <= level) {
        pct++;
    }
    return pct;
}
