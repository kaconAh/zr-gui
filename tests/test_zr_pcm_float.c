/* SPDX-License-Identifier: GPL-2.0-or-later */
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static uint32_t ldl_le_p(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void stl_le_p(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) { p[i] = v >> (8 * i); } }
#include "nikon-zr-pcm-float.h"

static int32_t one(float f, float gain)
{
    uint8_t in[4], out[4];
    union { float f; uint32_t u; } v = { .f = f };
    stl_le_p(in, v.u);
    assert(zr_pcm_from_float(in, 4, gain, out));
    return (int32_t)ldl_le_p(out);
}
int main(void)
{
    union { uint32_t u; float f; } gain = { .u = 0x3ed1289c };          /* seen in cmd4 */
    uint8_t clip[64], out[64];
    static const uint8_t head[8] = { 0x00, 0x7d, 0xa8, 0xbc, 0x40, 0xf9, 0x8e, 0x3c };  /* and its data */
    assert(one(0, 1) == 0 && one(0.5f, 1) == 0x40000000 && one(-0.5f, 1) == -0x40000000);
    assert(one(1, 1) == INT32_MAX && one(-1, 1) == INT32_MIN);
    assert(one(8, 1) == INT32_MAX && one(-8, 1) == INT32_MIN);          /* over full scale */
    assert(one(2, gain.f) < INT32_MAX && one(2, gain.f) > 0x68000000);  /* kept by the gain */
    assert(one(NAN, 1) == 0 && one(INFINITY, 1) == INT32_MAX);
    for (unsigned i = 0; i < sizeof(clip); i++) { clip[i] = head[i % 8]; }
    assert(zr_pcm_from_float(clip, sizeof(clip), gain.f, out));
    for (unsigned i = 0; i < sizeof(clip); i += 4) {
        union { uint32_t u; float f; } v = { .u = ldl_le_p(clip + i) };
        double want = (double)v.f * gain.f, got = (int32_t)ldl_le_p(out + i) / 2147483648.0;
        assert(fabs(want - got) < 1e-9 && got != 0);
    }
    assert(!zr_pcm_from_float(clip, 0, 1, out) && !zr_pcm_from_float(clip, 6, 1, out));
    assert(!zr_pcm_from_float(clip, 8, 0, out) && !zr_pcm_from_float(clip, 8, NAN, out));
    puts("pcm float: ok");
    return 0;
}
