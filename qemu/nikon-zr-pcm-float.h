/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Audio DSP channel 3, playback of a 32-bit float track (ZR C2.00).
 *
 * The ARM client a03139188 has mode 3 for it. 40ea7a6c sends cmd3 with out_bytes ==
 * in_bytes, and the only number of the open command (cmd4 word 2) is a float gain,
 * 0.4085 = -7.8 dB for a clip of the camera. Input is float32 LE as in the file, full
 * scale 1.0. Output is int32 LE, the format of the other playback conversions.
 * A 32-bit float take can be over full scale after the gain: it is clipped here.
 * HW ONLY: whether the DSP limits such a peak instead, and its rounding. */
#ifndef NIKON_ZR_PCM_FLOAT_H
#define NIKON_ZR_PCM_FLOAT_H

static bool zr_pcm_from_float(const uint8_t *in, uint32_t bytes, float gain, uint8_t *out)
{
    if (!bytes || (bytes & 3) || !(gain > 0.0f && gain <= 16.0f)) { return false; }
    for (uint32_t i = 0; i < bytes; i += 4) {
        union { uint32_t u; float f; } v = { .u = ldl_le_p(in + i) };
        double x = (double)v.f * gain * 2147483648.0;
        int32_t y = x >= 2147483647.0 ? INT32_MAX : x <= -2147483648.0 ? INT32_MIN :
            x == x ? (int32_t)x : 0;                    /* not a number: silence */
        stl_le_p(out + i, (uint32_t)y);
    }
    return true;
}
#endif
