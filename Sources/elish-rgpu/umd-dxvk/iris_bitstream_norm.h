#pragma once
/*
 * iris_bitstream_norm.h - Pure, ASan/UBSan-verifiable Annex-B / AVCC / HVCC
 * bitstream normalizer for an optional external QcomIris client and host tests.
 *
 * Converts MP4/MediaFoundation length-prefixed AVCC/HVCC NAL units into
 * start-code-prefixed Annex-B (00 00 00 01) for a QcomIris-compatible HFI Gen2 endpoint.
 * Passes existing Annex-B (00 00 01 / 00 00 00 01) and VP9/AV1 OBU streams untouched.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

static inline bool iris_is_annexb(const uint8_t *buf, size_t len) {
    if (!buf || len < 4U) return false;
    if (buf[0] == 0U && buf[1] == 0U && buf[2] == 1U) return true;
    if (buf[0] == 0U && buf[1] == 0U && buf[2] == 0U && buf[3] == 1U) return true;
    return false;
}

/*
 * Normalize H.264/HEVC input buffer into `out` (capacity `out_cap`).
 * - If already Annex-B or codec is VP9/AV1 (codec >= 2): copies verbatim.
 * - If length-prefixed (4-byte big-endian NAL sizes): emits 00 00 00 01 + NAL payload.
 * Returns number of bytes written, or 0 on invalid/truncated/overflow input.
 */
static inline size_t iris_normalize_bitstream(uint32_t codec, const uint8_t *in, size_t in_len,
                                              uint8_t *out, size_t out_cap) {
    if (!in || !out || in_len == 0U) return 0U;
    if (codec >= 2U || iris_is_annexb(in, in_len)) {
        if (in_len > out_cap) return 0U;
        for (size_t i = 0; i < in_len; i++) out[i] = in[i];
        return in_len;
    }
    /* Validate & convert 4-byte length-prefixed AVCC/HVCC NALUs */
    size_t pos = 0U, dst = 0U;
    while (pos < in_len) {
        if (in_len - pos < 4U) return 0U;
        uint32_t nlen = ((uint32_t)in[pos] << 24) | ((uint32_t)in[pos + 1] << 16) |
                        ((uint32_t)in[pos + 2] << 8) | (uint32_t)in[pos + 3];
        pos += 4U;
        if (nlen == 0U || nlen > in_len - pos) return 0U;
        if (dst + 4U + nlen > out_cap) return 0U;
        out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 0U; out[dst++] = 1U;
        for (uint32_t i = 0; i < nlen; i++) out[dst++] = in[pos + i];
        pos += nlen;
    }
    return dst;
}
