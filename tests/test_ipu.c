/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include "../qemu/nikon-zr-ipu.h"

static bool send(ZrIpuState *u, uint32_t type, uint32_t low, uint32_t high, uint32_t size)
{
    bool a = zr_ipu_tx(u, type), b = zr_ipu_tx(u, low), c = zr_ipu_tx(u, high);
    assert(!a && !b && !c);
    return zr_ipu_tx(u, size);
}

static void expect(ZrIpuState *u, uint32_t type, uint32_t low, uint32_t high, uint32_t size)
{
    assert(zr_ipu_status(u) & ZR_IPU_IRQ_RX);
    assert(zr_ipu_pop(u) == type && zr_ipu_pop(u) == low);
    assert(zr_ipu_pop(u) == high && zr_ipu_pop(u) == size);
}

static int field(const uint8_t *p, unsigned at) { return p[at] | p[at + 1] << 8; }

int main(void)
{
    ZrIpuState u = { 0 };
    ZrIpuMsg job;

    /* No answer before the loaded code has reported. */
    assert(!send(&u, ZR_IPU_NET_PEOPLE, 1, 2, 3) && zr_ipu_status(&u) == ZR_IPU_IRQ_TX);
    zr_ipu_boot(&u);
    expect(&u, ZR_IPU_MSG_BOOT, 0, 0, 0);
    assert(zr_ipu_status(&u) == ZR_IPU_IRQ_TX && !zr_ipu_pop(&u));

    /* A configuration is acknowledged and answered, a job only acknowledged. */
    assert(!send(&u, ZR_IPU_MSG_CONFIG, 1, 2, 3));
    expect(&u, ZR_IPU_MSG_CONFIG | ZR_IPU_ACK, 1, 2, 3);
    expect(&u, ZR_IPU_MSG_CONFIG, 1, 2, 3);
    assert(send(&u, ZR_IPU_NET_PEOPLE, 4, 5, 6));       /* the queue was empty */
    assert(!send(&u, ZR_IPU_NET_EYE, 7, 8, 9));
    expect(&u, ZR_IPU_NET_PEOPLE | ZR_IPU_ACK, 4, 5, 6);
    expect(&u, ZR_IPU_NET_EYE | ZR_IPU_ACK, 7, 8, 9);
    assert(zr_ipu_take_job(&u, &job) && job.w[0] == ZR_IPU_NET_PEOPLE && job.w[1] == 4 && job.w[3] == 6);
    assert(zr_ipu_take_job(&u, &job) && job.w[0] == ZR_IPU_NET_EYE && !zr_ipu_take_job(&u, &job));

    /* The camera's own acknowledgements need no answer. Too many jobs are dropped. */
    assert(!send(&u, ZR_IPU_MSG_BOOT | ZR_IPU_ACK, 0, 0, 0) && !u.rx_words);
    for (unsigned i = 0; i < ZR_IPU_JOBS + 1; i++) { send(&u, ZR_IPU_NET_SKY, i, 0, 0); }
    assert(u.job_count == ZR_IPU_JOBS && u.dropped == 1);
    zr_ipu_reset(&u);
    assert(!u.booted && !u.rx_words && !zr_ipu_take_job(&u, &job));

    /* 16:9 of a 3:2 scene: the middle stays, the rest moves out, heights grow. */
    ZrIpuBox part = zr_ipu_in_part((ZrIpuBox){ 250, 200, 160, 200 }, 6000, 4000, 0, 312, 6000, 3376);
    assert(part.x == 250 && part.w == 160 && part.y == 144 && part.h == 236);
    part = zr_ipu_in_part((ZrIpuBox){ 500, 500, 160, 200 }, 6000, 4000, 0, 312, 6000, 3376);
    assert(part.y == 500);

    /* Full picture 384x216 at 10:1, detector picture 384x256 of its middle at 5:1. */
    ZrIpuView v = { .full_scale = 1280 << 16 | 1280, .full_size = 216 << 16 | 384,
                    .crop_pos = 220 << 16 | 480, .crop_scale = 640 << 16 | 640 };
    ZrIpuBox face[2] = { { 500, 500, 100, 200 }, { 20, 500, 100, 200 } };
    uint8_t list[ZR_IPU_LIST_BYTES], eyes[ZR_IPU_EYES_BYTES];
    assert(zr_ipu_people(list, &v, face, 2, 384, 256) == 1);    /* the second is outside */
    assert(field(list, 0) == 192 && field(list, 2) == 128 && field(list, 4) == 76 && field(list, 6) == 86);
    assert(field(list, 8) == ZR_IPU_SCORE && field(list, 10) == ZR_IPU_CLASS_FACE && !field(list, 12));
    assert(field(list, ZR_IPU_LIST_SCORES + 2) == ZR_IPU_SCORE);
    assert(zr_ipu_people(list, &v, face, 0, 384, 256) == 0);
    for (unsigned i = 0; i < sizeof(list); i++) { assert(!list[i]); }

    /* Eyes left and right of the centre, above it; none without a face. */
    assert(zr_ipu_eyes(eyes, &v, face, 2, 384, 256, 190, 130));
    assert(field(eyes, 0) == 192 - 13 && field(eyes, 12) == 192 + 13 && field(eyes, 4) == 128 - 7);
    assert(field(eyes, 24) == ZR_IPU_SCORE);
    assert(!zr_ipu_eyes(eyes, &v, face, 0, 384, 256, 190, 130) && !field(eyes, 24));
    return 0;
}
