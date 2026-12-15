/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include "../qemu/nikon-zr-lens-af.h"

/* The checks C2.00 makes on two neighbouring records (0x41375bdc, 0x41274728). */
static bool follows(const uint8_t *a, const uint8_t *b)
{
    uint8_t sum = 0;
    for (unsigned i = 0; i < 42; i++) { sum += b[i]; }
    return b[0] == 0x55 && !sum && (uint8_t)(b[1] - a[1]) == 1;
}

static int32_t position(const uint8_t *r)
{
    return (int32_t)(r[2] | r[3] << 8 | r[4] << 16 | (uint32_t)r[5] << 24);
}

int main(void)
{
    ZRLensAFState af = { 0 };
    uint8_t last[42], r[42], drive[18] = { 0x55 };
    int64_t now = 5000000000;
    zr_lens_af_reset(&af);
    zr_lens_af_advance(&af, now);
    zr_lens_af_build_stream_rec(&af, last);
    assert(position(last) == 640 && !(last[6] & 8) && !(last[7] & 3));

    int32_t rel = -96;                  /* command 0x00c0, relative drive */
    memcpy(drive + 13, &rel, 4);
    zr_lens_af_on_tx(&af, 0x00c0, drive, sizeof(drive));
    int moving = 0;
    for (int ms = 1; ms <= 600; ms++) { /* across a wrap of the record number */
        now += 1000000;
        for (int poll = 0; poll < ms % 4; poll++) { zr_lens_af_advance(&af, now); }  /* polling does not speed it up */
        zr_lens_af_advance(&af, now);
        zr_lens_af_build_stream_rec(&af, r);
        assert(follows(last, r));
        assert(position(r) == MAX(640 - ZR_LENS_AF_UNITS_PER_MS * ms, 544));
        assert(!(r[7] & 3));                                /* not at an end stop */
        assert(!(r[6] & 4));                                /* on the way to the near end */
        moving += !!(r[6] & 8);
        assert(!!(r[6] & 8) == (position(r) != 544));
        memcpy(last, r, sizeof(r));
    }
    assert(moving == 96 / ZR_LENS_AF_UNITS_PER_MS - 1);

    rel = 5000;                         /* stops at the end of the range */
    memcpy(drive + 13, &rel, 4);
    zr_lens_af_on_tx(&af, 0x00c0, drive, sizeof(drive));
    zr_lens_af_build_stream_rec(&af, r);
    assert((r[6] & 12) == 12);
    zr_lens_af_advance(&af, now + 10000000000);
    assert(af.focus_pos == af.focus_max && !af.focus_moving);
    zr_lens_af_build_stream_rec(&af, r);
    assert((r[7] & 3) == 1);
    zr_lens_af_set_pos(&af, af.focus_min);
    zr_lens_af_build_stream_rec(&af, r);
    assert((r[7] & 3) == 2);

    /* Absolute drives as C2.00 sends them, then a stop on the way. */
    static const uint8_t follow[14] = { 0x55, 0xd3, 0x00, 0x77, 0x01, 0x00, 0x00, 0x60, 0x08, 0x0a, 0x60, 0x08, 0x00, 0x86 };
    static const uint8_t once[10] = { 0x55, 0x75, 0x02, 0x00, 0x00, 0xff, 0x3f, 0x08, 0x02, 0xec };
    static const uint8_t stop[4] = { 0x55, 0x01, 0x00, 0xaa };
    now = af.motor_ns;
    zr_lens_af_on_tx(&af, 0x00c2, follow, sizeof(follow));
    zr_lens_af_advance(&af, now += 10000000000);
    assert(af.focus_pos == 0x177);
    uint8_t hold[14];                                       /* speed 0: the lens stays */
    memcpy(hold, follow, sizeof(hold));
    hold[1] = 0;
    hold[4] = 2;
    zr_lens_af_on_tx(&af, 0x00c2, hold, sizeof(hold));
    zr_lens_af_advance(&af, now += 10000000000);
    assert(af.focus_pos == 0x177 && !af.focus_moving);
    zr_lens_af_on_tx(&af, 0x00e6, once, sizeof(once));
    zr_lens_af_advance(&af, now += 10000000000);
    assert(af.focus_pos == 0x275);
    zr_lens_af_on_tx(&af, 0x00c2, follow, sizeof(follow));
    zr_lens_af_advance(&af, now += 10000000);
    zr_lens_af_on_tx(&af, 0x00e0, stop, sizeof(stop));
    zr_lens_af_advance(&af, now += 10000000000);
    assert(af.focus_pos == 0x275 - 10 * ZR_LENS_AF_UNITS_PER_MS && !af.focus_moving);
    return 0;
}
