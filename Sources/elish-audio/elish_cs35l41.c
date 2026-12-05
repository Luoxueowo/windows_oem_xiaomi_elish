/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Xiaomi Mi Pad 5 Pro (elish, SM8250-AC) Octal Cirrus Logic CS35L41 Speaker Driver (Windows ARM64)
 *
 * Bus 0 (QUP0 SE1 / i2c@984000): GPIO 4 (SDA), GPIO 5 (SCL) on TLMM NORTH
 *   - 0x40 BRH (Bottom-Right High, right) : reset GPIO 6   (NORTH)
 *   - 0x41 BLH (Bottom-Left High,  left)  : reset GPIO 62  (SOUTH)
 *   - 0x42 BRL (Bottom-Right Low,  right) : reset GPIO 69  (SOUTH)
 *   - 0x43 BLL (Bottom-Left Low,   left)  : reset GPIO 49  (SOUTH)
 * Bus 1 (QUP0 SE3 / i2c@98c000): GPIO 119 (SDA), GPIO 120 (SCL) on TLMM NORTH
 *   - 0x40 TRH (Top-Right High,    right) : reset GPIO 50  (SOUTH)
 *   - 0x41 TLH (Top-Left High,     left)  : reset GPIO 78  (NORTH)
 *   - 0x42 TLL (Top-Left Low,      left)  : reset GPIO 30  (SOUTH)
 *   - 0x43 TRL (Top-Right Low,     right) : reset GPIO 144 (WEST)
 */
#include "elish_hw.h"
#include "elish_cs35l41_otp.h"
#include "elish_cs35l41_audio.h"

#define TLMM_WEST_PHYS      0x0F100000ULL
#define TLMM_SOUTH_PHYS     0x0F500000ULL
#define TLMM_NORTH_PHYS     0x0F900000ULL
#define TLMM_TILE_SIZE      0x00100000u
#define ELISH_CS35L41_ID    0x00035A40u
#define ELISH_NUM_AMPS      8u

#define GPIO_CFG(pin)       ((pin) * 0x1000u)
#define GPIO_IO(pin)        ((pin) * 0x1000u + 4u)
#define CFG_OUTPUT          (1u << 9)

typedef struct {
    u8         bus;
    u8         addr;
    const char *name;
    u32        rst_pin;
    BOOLEAN    is_right;
} ELISH_AMP_DESC;

static const ELISH_AMP_DESC g_amps[ELISH_NUM_AMPS] = {
    { 0, 0x40, "brh", 6u,   TRUE  },
    { 0, 0x41, "blh", 62u,  FALSE },
    { 0, 0x42, "brl", 69u,  TRUE  },
    { 0, 0x43, "bll", 49u,  FALSE },
    { 1, 0x40, "trh", 50u,  TRUE  },
    { 1, 0x41, "tlh", 78u,  FALSE },
    { 1, 0x42, "tll", 30u,  FALSE },
    { 1, 0x43, "trl", 144u, TRUE  },
};

static const struct { u32 sda, scl; } g_i2c_bus[2] = {
    { 4u,   5u   }, /* QUP0 SE1 */
    { 119u, 120u }, /* QUP0 SE3 */
};

static const char g_tlmm_tile_map[] =
    "SSSSNNNNNNNNNNNNNNNNNNNNSSSSNNNNSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSNNNSSSSSSSS"
    "NNNNNNNNSSSSSSSNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNSSSSSSSSWWWWWWWWWWWWWWWWWWWWWWW"
    "WWWWWWWWWWWWWWWWWWWWWWWW";

static volatile u8 *g_tlmm[3]; /* 0=WEST, 1=SOUTH, 2=NORTH */
static u32 g_saved_cfg[2][2], g_saved_io[2][2];
static u32 g_reset_cfg[ELISH_NUM_AMPS], g_reset_io[ELISH_NUM_AMPS];
static u32 g_halo_xm[ELISH_NUM_AMPS], g_cspl_xm[ELISH_NUM_AMPS];
static BOOLEAN g_unit_cal[ELISH_NUM_AMPS];
static BOOLEAN g_output_ready, g_output_on, g_reset_asserted;
static u32 g_volume_atten = 320; /* -40 dB initial */

static volatile u8 *pin_tile(u32 pin)
{
    if (pin >= sizeof(g_tlmm_tile_map) - 1) return g_tlmm[2];
    char t = g_tlmm_tile_map[pin];
    if (t == 'W') return g_tlmm[0];
    if (t == 'S') return g_tlmm[1];
    return g_tlmm[2];
}

static u32 pin_rd_cfg(u32 pin) { return elish_rd32(pin_tile(pin), GPIO_CFG(pin)); }
static u32 pin_rd_io(u32 pin)  { return elish_rd32(pin_tile(pin), GPIO_IO(pin)); }
static void pin_wr_cfg(u32 pin, u32 v) { elish_wr32(pin_tile(pin), GPIO_CFG(pin), v); }
static void pin_wr_io(u32 pin, u32 v)  { elish_wr32(pin_tile(pin), GPIO_IO(pin), v); }

static u32 le32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static u32 be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

static void i2c_line(u32 pin, BOOLEAN release)
{
    pin_wr_io(pin, 0);
    pin_wr_cfg(pin, release ? 0 : CFG_OUTPUT);
}

static BOOLEAN i2c_level(u32 pin)
{
    return (pin_rd_io(pin) & 1u) != 0;
}

static BOOLEAN i2c_take(u8 bus)
{
    u32 pins[2] = { g_i2c_bus[bus].sda, g_i2c_bus[bus].scl };
    for (u32 i = 0; i < 2; i++) {
        g_saved_cfg[bus][i] = pin_rd_cfg(pins[i]);
        g_saved_io[bus][i]  = pin_rd_io(pins[i]);
    }
    i2c_line(pins[0], TRUE);
    i2c_line(pins[1], TRUE);
    elish_spin_us(10);
    if (!i2c_level(pins[0]) || !i2c_level(pins[1])) {
        for (u32 i = 0; i < 2; i++) {
            pin_wr_io(pins[i], g_saved_io[bus][i] & 2u);
            pin_wr_cfg(pins[i], g_saved_cfg[bus][i]);
        }
        return FALSE;
    }
    return TRUE;
}

static void i2c_give(u8 bus)
{
    u32 pins[2] = { g_i2c_bus[bus].sda, g_i2c_bus[bus].scl };
    for (u32 i = 0; i < 2; i++) {
        pin_wr_io(pins[i], g_saved_io[bus][i] & 2u);
        pin_wr_cfg(pins[i], g_saved_cfg[bus][i]);
    }
}

static void i2c_start(u8 bus)
{
    u32 sda = g_i2c_bus[bus].sda, scl = g_i2c_bus[bus].scl;
    i2c_line(sda, TRUE);
    i2c_line(scl, TRUE);
    elish_spin_us(5);
    i2c_line(sda, FALSE);
    elish_spin_us(5);
    i2c_line(scl, FALSE);
    elish_spin_us(5);
}

static void i2c_stop(u8 bus)
{
    u32 sda = g_i2c_bus[bus].sda, scl = g_i2c_bus[bus].scl;
    i2c_line(sda, FALSE);
    elish_spin_us(5);
    i2c_line(scl, TRUE);
    elish_spin_us(5);
    i2c_line(sda, TRUE);
    elish_spin_us(5);
}

static BOOLEAN i2c_bit(u8 bus, BOOLEAN out)
{
    u32 sda = g_i2c_bus[bus].sda, scl = g_i2c_bus[bus].scl;
    i2c_line(sda, out);
    elish_spin_us(5);
    i2c_line(scl, TRUE);
    for (u32 t = 0; t < 200 && !i2c_level(scl); t++) elish_spin_us(5);
    if (!i2c_level(scl)) return FALSE;
    elish_spin_us(5);
    i2c_line(scl, FALSE);
    elish_spin_us(5);
    return TRUE;
}

static BOOLEAN i2c_tx(u8 bus, u8 byte)
{
    u32 sda = g_i2c_bus[bus].sda, scl = g_i2c_bus[bus].scl;
    for (int b = 7; b >= 0; b--) {
        if (!i2c_bit(bus, ((byte >> b) & 1) != 0)) return FALSE;
    }
    i2c_line(sda, TRUE);
    elish_spin_us(5);
    i2c_line(scl, TRUE);
    for (u32 t = 0; t < 200 && !i2c_level(scl); t++) elish_spin_us(5);
    if (!i2c_level(scl)) return FALSE;
    BOOLEAN ack = !i2c_level(sda);
    elish_spin_us(5);
    i2c_line(scl, FALSE);
    elish_spin_us(5);
    return ack;
}

static BOOLEAN i2c_rx(u8 bus, u8 *byte, BOOLEAN ack)
{
    u32 sda = g_i2c_bus[bus].sda, scl = g_i2c_bus[bus].scl;
    u8 v = 0;
    i2c_line(sda, TRUE);
    for (int b = 7; b >= 0; b--) {
        elish_spin_us(5);
        i2c_line(scl, TRUE);
        for (u32 t = 0; t < 200 && !i2c_level(scl); t++) elish_spin_us(5);
        if (!i2c_level(scl)) return FALSE;
        if (i2c_level(sda)) v |= (u8)(1u << b);
        elish_spin_us(5);
        i2c_line(scl, FALSE);
        elish_spin_us(5);
    }
    *byte = v;
    return i2c_bit(bus, !ack);
}

static BOOLEAN cs_read(u32 idx, u32 reg, u32 *val)
{
    u8 bus = g_amps[idx].bus, addr = g_amps[idx].addr;
    if (!i2c_take(bus)) return FALSE;
    i2c_start(bus);
    BOOLEAN ok = i2c_tx(bus, (u8)(addr << 1)) &&
                 i2c_tx(bus, (u8)(reg >> 24)) && i2c_tx(bus, (u8)(reg >> 16)) &&
                 i2c_tx(bus, (u8)(reg >> 8))  && i2c_tx(bus, (u8)reg);
    if (ok) {
        u8 b[4] = { 0 };
        i2c_start(bus);
        ok = i2c_tx(bus, (u8)((addr << 1) | 1)) &&
             i2c_rx(bus, &b[0], TRUE) && i2c_rx(bus, &b[1], TRUE) &&
             i2c_rx(bus, &b[2], TRUE) && i2c_rx(bus, &b[3], FALSE);
        if (ok) *val = be32(b);
    }
    i2c_stop(bus);
    i2c_give(bus);
    return ok;
}

static BOOLEAN cs_write_bytes(u32 idx, u32 reg, const u8 *data, u32 len)
{
    u8 bus = g_amps[idx].bus, addr = g_amps[idx].addr;
    if (!i2c_take(bus)) return FALSE;
    i2c_start(bus);
    BOOLEAN ok = i2c_tx(bus, (u8)(addr << 1)) &&
                 i2c_tx(bus, (u8)(reg >> 24)) && i2c_tx(bus, (u8)(reg >> 16)) &&
                 i2c_tx(bus, (u8)(reg >> 8))  && i2c_tx(bus, (u8)reg);
    for (u32 i = 0; ok && i < len; i++) ok = i2c_tx(bus, data[i]);
    i2c_stop(bus);
    i2c_give(bus);
    return ok;
}

static BOOLEAN cs_write(u32 idx, u32 reg, u32 val)
{
    u8 b[4] = { (u8)(val >> 24), (u8)(val >> 16), (u8)(val >> 8), (u8)val };
    return cs_write_bytes(idx, reg, b, 4);
}

static BOOLEAN cs_update(u32 idx, u32 reg, u32 mask, u32 val)
{
    u32 cur = 0;
    return cs_read(idx, reg, &cur) && cs_write(idx, reg, (cur & ~mask) | (val & mask));
}

static BOOLEAN cs_region(u32 type, u32 off, u32 len, BOOLEAN coeff, u32 *reg)
{
    u32 base = 0, limit = 0, scale = 1;
    switch (type) {
    case 0x05: base = 0x02800000; limit = 0x18000; break;
    case 0x10: base = 0x02000000; limit = 0x18000; scale = 4; break;
    case 0x11: base = 0x02400000; limit = 0x18000; scale = 4; break;
    case 0x12: base = 0x02c00000; limit = 0x10000; scale = 4; break;
    case 0x20: base = 0x03400000; limit = 0x0c000; break;
    default: return FALSE;
    }
    u64 at = (u64)off * scale;
    if (type == 0x11 || type == 0x12) at &= ~3ULL;
    if ((type == 0x10 && (len % 20)) || ((type == 0x11 || type == 0x12) && (len % 12))) return FALSE;
    if (coeff) at = off;
    if ((at & 3) || (len & 3) || len == 0 || at > limit || len > limit - at) return FALSE;
    *reg = base + (u32)at;
    return TRUE;
}

static BOOLEAN cs_trims(u32 idx)
{
    u32 id = 0, words[32];
    if (!cs_read(idx, 0x10, &id)) return FALSE;
    const struct elish_cs_otp_entry *map;
    u32 count;
    if (id == 1 || id == 8) {
        map = elish_otp_map_1;
        count = (u32)(sizeof(elish_otp_map_1) / sizeof(elish_otp_map_1[0]));
    } else if (id == 2 || id == 6) {
        map = elish_otp_map_2;
        count = (u32)(sizeof(elish_otp_map_2) / sizeof(elish_otp_map_2[0]));
    } else {
        elish_log("cs35l41: %s unsupported OTP map 0x%x\n", g_amps[idx].name, id);
        return FALSE;
    }
    for (u32 i = 0; i < 32; i++) {
        if (!cs_read(idx, 0x400 + 4 * i, &words[i])) return FALSE;
    }
    if (!cs_write(idx, 0x40, 0x55) || !cs_write(idx, 0x40, 0xaa)) return FALSE;
    BOOLEAN ok = TRUE;
    u32 bit = 80;
    for (u32 i = 0; i < count; i++) {
        u32 sz = map[i].size, sh = map[i].shift;
        if (!sz || sz > 32 || sh + sz > 32 || bit + sz > 1024) { ok = FALSE; break; }
        u64 pair = words[bit / 32];
        if ((bit % 32) + sz > 32) pair |= (u64)words[bit / 32 + 1] << 32;
        u32 mask = (u32)((1ULL << sz) - 1);
        u32 val  = (u32)(pair >> (bit % 32)) & mask;
        bit += sz;
        if (map[i].reg && !cs_update(idx, map[i].reg, mask << sh, val << sh)) { ok = FALSE; break; }
    }
    BOOLEAN lock = cs_write(idx, 0x40, 0xcc) && cs_write(idx, 0x40, 0x33);
    elish_log("cs35l41: %s OTP map 0x%x (%u fields): %s\n", g_amps[idx].name, id, count, (ok && lock) ? "ok" : "FAIL");
    return ok && lock;
}

static BOOLEAN cs_board_setup(u32 idx)
{
    u32 st = 0, w;
    for (w = 0; w < 100; w++) {
        if (!cs_read(idx, 0x1001c, &st)) return FALSE;
        if (st & 2) break;
        elish_sleep_ms(1);
    }
    if (w == 100 || !cs_read(idx, 0x10018, &st) || (st & 0x80000000u)) return FALSE;
    static const struct { u32 reg, val; } patch[] = {
        {0x40, 0x5555}, {0x40, 0xaaaa}, {0x4100, 0}, {0x4310, 0}, {0x4400, 0},
        {0x381c, 0x51}, {0x02bc20e0, 0}, {0x02bc2020, 0}, {0x4854, 0x01010000},
        {0x40, 0xcccc}, {0x40, 0x3333},
    };
    for (u32 i = 0; i < sizeof(patch) / sizeof(patch[0]); i++) {
        if (!cs_write(idx, patch[i].reg, patch[i].val)) return FALSE;
    }
    if (!cs_trims(idx)) return FALSE;
    return cs_update(idx, 0x3810, 0xffff, 0x2424) &&
           cs_update(idx, 0x3814, 0xff03, 0x7500) &&
           cs_update(idx, 0x3808, 0x7f, 0x40) &&
           cs_update(idx, 0x201c, 0x1000, 0x1000) &&
           cs_write(idx, 0x6404, 0x0200530e);
}

static BOOLEAN cs_mailbox(u32 idx, u32 cmd, u32 expected)
{
    u32 st = 0;
    if (!cs_write(idx, 0x00010814, 1u << 20) ||
        !cs_write(idx, 0x00010014, 1u << 21) ||
        !cs_update(idx, 0x00010914, 1u << 20, 0) ||
        !cs_write(idx, 0x00013020, cmd)) return FALSE;
    BOOLEAN ack = FALSE;
    for (u32 i = 0; i < 30; i++) {
        elish_sleep_ms(1);
        if (!cs_read(idx, 0x00010014, &st)) break;
        if (st & (1u << 21)) { ack = TRUE; break; }
    }
    cs_write(idx, 0x00010014, 1u << 21);
    cs_update(idx, 0x00010914, 1u << 20, 1u << 20);
    if (!cs_read(idx, 0x00013004, &st)) return FALSE;
    return ack && st == expected;
}

static BOOLEAN cs_preload(u32 idx)
{
    u32 fw_sz = 0, cf_sz = 0;
    u8 *fw = elish_load_fw("cs35l41-dsp1-spk-prot.wmfw", &fw_sz);
    char cf_name[64];
    const char *n = g_amps[idx].name;
    cf_name[0] = 'c'; cf_name[1] = 's'; cf_name[2] = '3'; cf_name[3] = '5';
    cf_name[4] = 'l'; cf_name[5] = '4'; cf_name[6] = '1'; cf_name[7] = '-';
    cf_name[8] = 'd'; cf_name[9] = 's'; cf_name[10] = 'p'; cf_name[11] = '1';
    cf_name[12] = '-'; cf_name[13] = 's'; cf_name[14] = 'p'; cf_name[15] = 'k';
    cf_name[16] = '-'; cf_name[17] = 'p'; cf_name[18] = 'r'; cf_name[19] = 'o';
    cf_name[20] = 't'; cf_name[21] = '-';
    cf_name[22] = n[0]; cf_name[23] = n[1]; cf_name[24] = n[2];
    cf_name[25] = '.'; cf_name[26] = 'b'; cf_name[27] = 'i'; cf_name[28] = 'n'; cf_name[29] = 0;

    u8 *cf = elish_load_fw(cf_name, &cf_sz);
    if (!cf) cf = elish_load_fw("cs35l41-dsp1-spk-prot-blh.bin", &cf_sz);

    BOOLEAN ok = FALSE;
    if (!fw || fw_sz < 40 || fw_sz > 128 * 1024 || RtlCompareMemory(fw, "WMFW", 4) != 4 ||
        le32(fw + 4) != 40 || fw[10] != 4 || fw[11] != 3 ||
        !cf || cf_sz < 16 || cf_sz > 64 * 1024 || RtlCompareMemory(cf, "WMDR", 4) != 4 ||
        le32(cf + 4) != 16 || cf[11] != 1) {
        elish_log("cs35l41: %s missing/invalid wmfw or %s\n", n, cf_name);
        goto out;
    }
    u32 val = 0;
    if (!cs_read(idx, 0x1001c, &val) || !(val & 2) ||
        !cs_read(idx, 0x10018, &val) || (val & 0x80000000u) ||
        !cs_read(idx, 0x2014, &val) || (val & 1) ||
        !cs_write(idx, 0x02bc1000, 0) || !cs_read(idx, 0x02bc1000, &val) || val != 0) {
        elish_log("cs35l41: %s prereqs failed\n", n);
        goto out;
    }
    for (u32 p = 40; p < fw_sz;) {
        if (fw_sz - p < 8) goto out;
        u32 hdr = le32(fw + p), len = le32(fw + p + 4), reg = 0;
        u32 type = hdr >> 24;
        if (len > fw_sz - p - 8) goto out;
        if (type != 0xf2 && type != 0xfe && type != 0xff) {
            if (!cs_region(type, hdr & 0xffffffu, len, FALSE, &reg)) {
                elish_log("cs35l41: %s wmfw bad region type=0x%x off=0x%x len=%u\n", n, type, hdr & 0xffffffu, len);
                goto out;
            }
            if (!cs_write_bytes(idx, reg, fw + p + 8, len)) {
                elish_log("cs35l41: %s wmfw write failed reg=0x%x len=%u\n", n, reg, len);
                goto out;
            }
        }
        p += 8 + ((len + 3) & ~3u);
    }
    /* elish .bin (WMDR v1) uses LE headers; load valid regions if present, otherwise use ASP direct path */
    for (u32 p = 16; p + 20 <= cf_sz;) {
        u32 w0 = le32(cf + p), alg = le32(cf + p + 4), len = le32(cf + p + 16);
        if (len > cf_sz - p - 20) break;
        u32 type = (w0 >> 16) & 0xffu, off = (w0 & 0xffffu) * 4u, reg = 0;
        if (alg == 0xcd && type < 0xf0 && cs_region(type, off, len, TRUE, &reg)) {
            cs_write_bytes(idx, reg, cf + p + 20, len);
        }
        p += 20 + ((len + 3) & ~3u);
    }
    ok = TRUE;
out:
    elish_free_fw(fw);
    elish_free_fw(cf);
    return ok;
}

static BOOLEAN cs_dsp_boot(u32 idx)
{
    if (!cs_write(idx, 0x00006000, 0x2004) ||
        !cs_update(idx, 0x00002c0c, 0x1f, 3) ||
        !cs_update(idx, 0x00004808, 0xff000755u, 0x10000200u) ||
        !cs_update(idx, 0x00004840, 0x3f, 16) ||
        !cs_update(idx, 0x00004820, 0x3f3f, g_amps[idx].is_right ? 1 : 0x100) ||
        !cs_write(idx, 0x00004c40, 8) || !cs_write(idx, 0x00004c44, 8) ||
        !cs_update(idx, 0x00004800, 0x30000, 0x10000) ||
        !cs_update(idx, 0x00002c04, 0x800, 0x800) ||
        !cs_update(idx, 0x00002c04, 0x7e0, 0x1b << 5) ||
        !cs_update(idx, 0x00002c04, 0x10, 0) ||
        !cs_update(idx, 0x00002c04, 7, 0) ||
        !cs_update(idx, 0x00002c04, 0x800, 0) ||
        !cs_update(idx, 0x00002c04, 0x10010, 0x10010)) return FALSE;
    u32 xmb = 0, ymb = 0, xms = 0, yms = 0;
    if (!cs_read(idx, 0x025e0038, &xmb) || !cs_read(idx, 0x025e003c, &ymb) ||
        !cs_read(idx, 0x025e0010, &xms) || !cs_read(idx, 0x025e0018, &yms) ||
        !xmb || !ymb || (xms % xmb) || (yms % ymb)) return FALSE;
    const u32 dsp = 0x02b80000;
    for (u32 i = 0; i < 8; i++) {
        if (!cs_update(idx, dsp + 0x80 + 8 * i, 0x1f, 1) ||
            !cs_update(idx, dsp + 0x280 + 8 * i, 0x1f, 1)) return FALSE;
    }
    for (u32 i = 0; i < 6; i++)
        for (u32 j = 0; j < 3; j++)
            if (!cs_write(idx, dsp + 0x45000 + 16 * i + 4 * j, 0)) return FALSE;
    for (u32 i = 0; i < 8; i++) {
        if (!cs_write(idx, dsp + 0x45200 + 8 * i, 0xfc) ||
            !cs_write(idx, dsp + 0x45400 + 8 * i, 0xfc) ||
            !cs_write(idx, dsp + 0x45600 + 16 * i, 0xfc) ||
            !cs_write(idx, dsp + 0x45604 + 16 * i, 0)) return FALSE;
    }
    if (!cs_write(idx, dsp + 0x46020, 0xffffff) ||
        !cs_write(idx, dsp + 0x46008, 0) ||
        !cs_write(idx, dsp + 0x43140, 0x5555) ||
        !cs_write(idx, dsp + 0x43140, 0xaaaa) ||
        !cs_write(idx, dsp + 0x43000, (1u << (xms / xmb)) - 1) ||
        !cs_write(idx, dsp + 0x43004, (1u << (yms / ymb)) - 1)) return FALSE;
    static const u32 restr[] = {
        0x43008, 0x4300c, 0x43014, 0x43018, 0x4301c, 0x43020, 0x43024, 0x4302c,
        0x43030, 0x43034, 0x43038, 0x4303c, 0x43044, 0x43048, 0x4304c, 0x43050, 0x43054, 0x4305c,
    };
    for (u32 i = 0; i < sizeof(restr) / sizeof(restr[0]); i++) {
        if (!cs_write(idx, dsp + restr[i], 0)) return FALSE;
    }
    u32 xm = g_cspl_xm[idx];
    u32 res = 8392;
    g_unit_cal[idx] = FALSE;
    if (xm) {
        if (!cs_update(idx, xm + 7 * 4, 0xffffff, res) ||
            !cs_update(idx, xm + 9 * 4, 0xffffff, 1) ||
            !cs_update(idx, xm + 10 * 4, 0xffffff, res + 1) ||
            !cs_write(idx, 0x4c50, 0x28) || !cs_write(idx, 0x4c54, 0x21) ||
            !cs_write(idx, 0x4c58, 0x3a) || !cs_write(idx, 0x4c5c, 0x3b)) return FALSE;
        if (!cs_write(idx, dsp + 0x43140, 0) || !cs_write(idx, 0x02bc1000, 1)) return FALSE;
        elish_sleep_ms(30);
        u32 pwr = 0, amp = 0;
        if (!cs_read(idx, 0x2014, &pwr) || !cs_read(idx, 0x2018, &amp) || (pwr & 1)) return FALSE;
        return cs_mailbox(idx, 1, 1) && cs_mailbox(idx, 2, 0);
    }
    /* Direct ASPRX1 -> DACPCM1 path (0x4c50 = 0x08) when Halo v3 algo XM base is not used */
    if (!cs_write(idx, 0x4c50, 0x08) || !cs_write(idx, 0x4c54, 0x00) ||
        !cs_write(idx, 0x4c58, 0x00) || !cs_write(idx, 0x4c5c, 0x00)) return FALSE;
    elish_log("cs35l41: %s configured ASPRX1 -> DAC direct path\n", g_amps[idx].name);
    return TRUE;
}

void elish_speaker_quiesce(void)
{
    if (!g_tlmm[0] || !g_tlmm[1] || !g_tlmm[2]) return;
    if (g_output_ready && !g_reset_asserted) {
        for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
            cs_write(i, 0x6000, 0x2004);
            cs_update(i, 0x2024, 0x10, 0x10);
            cs_update(i, 0x2014, 1, 0);
            pin_wr_io(g_amps[i].rst_pin, 0);
            pin_wr_cfg(g_amps[i].rst_pin, CFG_OUTPUT);
        }
        g_reset_asserted = TRUE;
    }
    g_output_on = FALSE;
    g_output_ready = FALSE;
}

BOOLEAN elish_speaker_healthy(void)
{
    if (!g_output_ready || g_reset_asserted) return FALSE;
    for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
        u32 st = 0;
        if (!cs_read(i, 0x10010, &st)) return FALSE;
        if (st & 0x800281c0u) {
            elish_log("cs35l41: %s FAULT IRQ1_STATUS1=0x%x\n", g_amps[i].name, st);
            elish_speaker_quiesce();
            return FALSE;
        }
        u32 dsp_err = 0;
        if (g_cspl_xm[i] && (!cs_read(i, g_cspl_xm[i] + 12, &dsp_err) || dsp_err != 0)) {
            elish_log("cs35l41: %s CSPL error=0x%x\n", g_amps[i].name, dsp_err);
            elish_speaker_quiesce();
            return FALSE;
        }
    }
    return TRUE;
}

BOOLEAN elish_speaker_prepare(void)
{
    if (!g_tlmm[0]) g_tlmm[0] = (volatile u8 *)elish_map_io(TLMM_WEST_PHYS, TLMM_TILE_SIZE, FALSE);
    if (!g_tlmm[1]) g_tlmm[1] = (volatile u8 *)elish_map_io(TLMM_SOUTH_PHYS, TLMM_TILE_SIZE, FALSE);
    if (!g_tlmm[2]) g_tlmm[2] = (volatile u8 *)elish_map_io(TLMM_NORTH_PHYS, TLMM_TILE_SIZE, FALSE);
    if (!g_tlmm[0] || !g_tlmm[1] || !g_tlmm[2]) return FALSE;

    for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
        u32 pin = g_amps[i].rst_pin;
        g_reset_cfg[i] = pin_rd_cfg(pin);
        g_reset_io[i]  = pin_rd_io(pin);
        pin_wr_io(pin, 0);
        pin_wr_cfg(pin, CFG_OUTPUT);
    }
    elish_spin_us(2000);
    for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
        pin_wr_io(g_amps[i].rst_pin, 2);
    }
    elish_sleep_ms(10);

    for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
        u32 id = 0, rev = 0;
        if (!cs_read(i, 0, &id) || id != ELISH_CS35L41_ID ||
            !cs_read(i, 4, &rev) || rev != 0xb2 ||
            !cs_board_setup(i) || !cs_preload(i) || !cs_dsp_boot(i)) {
            elish_log("cs35l41: %s (bus=%u addr=0x%x rst=%u) prepare failed (id=0x%x rev=0x%x)\n",
                      g_amps[i].name, g_amps[i].bus, g_amps[i].addr, g_amps[i].rst_pin, id, rev);
            elish_speaker_shutdown();
            return FALSE;
        }
    }
    g_output_on = FALSE;
    g_reset_asserted = FALSE;
    g_output_ready = TRUE;
    elish_log("cs35l41: all 8 amps prepared and protected\n");
    return TRUE;
}

BOOLEAN elish_speaker_start(void)
{
    if (!g_output_ready || g_reset_asserted) return FALSE;
    if (g_output_on) return elish_speaker_healthy();
    for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
        if (!cs_update(i, 0x2024, 0x10, 0x10) ||
            !cs_write(i, 0x6000, 0x2004) ||
            !cs_write(i, 0x4c00, 0x08) || /* DACPCM1_INPUT = ASPRX1 (0x08) */
            !cs_update(i, 0x6c04, 0x3e0, 18u << 5) ||
            !cs_update(i, 0x201c, 0x100010, 0x100010) ||
            !cs_write(i, 0x10010, 0xffffffffu) ||
            !cs_write(i, 0x40, 0x55) || !cs_write(i, 0x40, 0xaa) ||
            !cs_write(i, 0x2084, 0x002f1aa0u) ||
            !cs_write(i, 0x40, 0xcc) || !cs_write(i, 0x40, 0x33) ||
            !cs_update(i, 0x2014, 1, 1)) goto fail;
        elish_sleep_ms(2);
        if (g_cspl_xm[i] && !cs_mailbox(i, 2, 0)) goto fail;
    }
    if (!elish_speaker_healthy()) goto fail;
    g_volume_atten = 320;
    for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
        if (!cs_update(i, 0x6000, 0x3fff, elish_cs35l41_volume_register(320)) ||
            !cs_update(i, 0x2024, 0x10, 0)) goto fail;
    }
    g_output_on = TRUE;
    {
        u32 r2014=0, r2018=0, r2c04=0, r4800=0, r4c00=0, r6000=0, r10010=0;
        cs_read(0, 0x2014, &r2014); cs_read(0, 0x2018, &r2018); cs_read(0, 0x2c04, &r2c04);
        cs_read(0, 0x4800, &r4800); cs_read(0, 0x4c00, &r4c00); cs_read(0, 0x6000, &r6000);
        cs_read(0, 0x10010, &r10010);
        elish_log("cs35l41: all 8 amps started (brh 2014=%x 2018=%x 2c04=%x 4800=%x 4c00=%x 6000=%x irq=%x)\n",
                  r2014, r2018, r2c04, r4800, r4c00, r6000, r10010);
    }
    return TRUE;
fail:
    elish_speaker_quiesce();
    return FALSE;
}

BOOLEAN elish_speaker_volume(u32 below, u32 step_ms)
{
    u32 target = below > ELISH_CS35L41_MAX_ATTENUATION ? ELISH_CS35L41_MAX_ATTENUATION : below;
    if (target == 0) target = 1;
    if (!g_output_ready || !g_output_on || g_reset_asserted) return FALSE;
    for (;;) {
        u32 next = g_volume_atten;
        if (next > target) next = (next - target > 48) ? next - 48 : target;
        else if (next < target) next = (target - next > 48) ? next + 48 : target;
        else break;
        for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
            if (!cs_update(i, 0x6000, 0x3fff, elish_cs35l41_volume_register(next))) {
                elish_speaker_quiesce();
                return FALSE;
            }
        }
        g_volume_atten = next;
        if (step_ms) elish_sleep_ms(step_ms);
    }
    return elish_speaker_healthy();
}

void elish_speaker_stop(void)
{
    if (!g_tlmm[0] || !g_tlmm[1] || !g_tlmm[2]) return;
    if (g_output_ready && g_output_on && !g_reset_asserted) {
        elish_speaker_volume(ELISH_CS35L41_MAX_ATTENUATION, 1);
        for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
            cs_write(i, 0x6000, 0x2004);
            cs_update(i, 0x2024, 0x10, 0x10);
            cs_update(i, 0x2014, 1, 0);
        }
        elish_sleep_ms(3);
        g_output_on = FALSE;
    }
}

void elish_speaker_shutdown(void)
{
    elish_speaker_stop();
    if (g_tlmm[0] && g_tlmm[1] && g_tlmm[2]) {
        for (u32 i = 0; i < ELISH_NUM_AMPS; i++) {
            pin_wr_io(g_amps[i].rst_pin, g_reset_io[i] & 2u);
            pin_wr_cfg(g_amps[i].rst_pin, g_reset_cfg[i]);
        }
    }
    for (u32 t = 0; t < 3; t++) {
        if (g_tlmm[t]) { elish_unmap_io((void *)g_tlmm[t], TLMM_TILE_SIZE); g_tlmm[t] = NULL; }
    }
    g_output_ready = FALSE;
    g_output_on = FALSE;
    g_reset_asserted = FALSE;
}
