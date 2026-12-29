/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Image processing unit (IPU, 15d80000, INTID 306): mailbox and detector jobs.
 *
 * The camera loads network code into the IPU, waits for its boot message and
 * then sends one job per picture and network. A message is four words: type,
 * address (low, high) and size. Bit 13 of the type marks an acknowledgement.
 * This model answers the protocol. It runs no network code: the people and eye
 * detectors get the faces of the "zr-faces" property, all others find nothing.
 *
 * Plain C, no QEMU types: tests/test_ipu.c runs it on the host. */
#ifndef NIKON_ZR_IPU_H
#define NIKON_ZR_IPU_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define ZR_IPU_ACK 0x2000u
#define ZR_IPU_JOB_MIN 0x81u        /* lower types are control messages */
#define ZR_IPU_MSG_BOOT 1u
#define ZR_IPU_MSG_CONFIG 5u
#define ZR_IPU_MSGS 32u
#define ZR_IPU_JOBS 8u
#define ZR_IPU_IRQ_RX 0x01u
#define ZR_IPU_IRQ_TX 0x04u         /* room for a command: always */

typedef struct ZrIpuMsg {
    uint32_t w[4];
} ZrIpuMsg;

typedef struct ZrIpuState {
    ZrIpuMsg rx[ZR_IPU_MSGS];       /* IPU to camera */
    uint32_t rx_head, rx_words;
    uint32_t tx[4], tx_words;       /* camera to IPU */
    ZrIpuMsg job[ZR_IPU_JOBS];
    uint32_t job_head, job_count;
    uint32_t starting, booted;
    uint64_t boots, jobs, dropped;
} ZrIpuState;

static inline uint32_t zr_ipu_status(const ZrIpuState *u)
{
    return ZR_IPU_IRQ_TX | (u->rx_words ? ZR_IPU_IRQ_RX : 0);
}

static inline void zr_ipu_post(ZrIpuState *u, uint32_t type, const uint32_t *arg)
{
    unsigned used = (u->rx_words + 3) / 4;
    if (used >= ZR_IPU_MSGS) {
        u->dropped++;
        return;
    }
    ZrIpuMsg *m = &u->rx[(u->rx_head + used) % ZR_IPU_MSGS];
    m->w[0] = type;
    for (unsigned i = 1; i < 4; i++) { m->w[i] = arg ? arg[i] : 0; }
    u->rx_words += 4;
}

static inline uint32_t zr_ipu_pop(ZrIpuState *u)
{
    if (!u->rx_words) { return 0; }
    uint32_t value = u->rx[u->rx_head].w[(4 - u->rx_words % 4) % 4];
    if (!(--u->rx_words % 4)) { u->rx_head = (u->rx_head + 1) % ZR_IPU_MSGS; }
    return value;
}

static inline void zr_ipu_reset(ZrIpuState *u)
{
    u->rx_head = u->rx_words = u->tx_words = u->job_head = u->job_count = 0;
    u->booted = u->starting = 0;
}

/* One command word. True when a job was added to an empty queue. */
static inline bool zr_ipu_tx(ZrIpuState *u, uint32_t value)
{
    const uint32_t *w = u->tx;
    u->tx[u->tx_words++] = value;
    if (u->tx_words < 4) { return false; }
    u->tx_words = 0;
    if (!u->booted || (w[0] & ZR_IPU_ACK)) { return false; }
    if (w[0] >= ZR_IPU_JOB_MIN && u->job_count == ZR_IPU_JOBS) {
        u->dropped++;
        return false;
    }
    zr_ipu_post(u, w[0] | ZR_IPU_ACK, w);
    if (w[0] == ZR_IPU_MSG_CONFIG) {
        zr_ipu_post(u, ZR_IPU_MSG_CONFIG, w);
    } else if (w[0] >= ZR_IPU_JOB_MIN) {
        memcpy(u->job[(u->job_head + u->job_count++) % ZR_IPU_JOBS].w, w, sizeof(u->tx));
        return u->job_count == 1;
    }
    return false;
}

/* The loaded code started: it reports before it takes commands. */
static inline void zr_ipu_boot(ZrIpuState *u)
{
    u->starting = 0;
    u->booted = 1;
    u->boots++;
    zr_ipu_post(u, ZR_IPU_MSG_BOOT, NULL);
}

static inline bool zr_ipu_take_job(ZrIpuState *u, ZrIpuMsg *job)
{
    if (!u->job_count) { return false; }
    *job = u->job[u->job_head];
    u->job_head = (u->job_head + 1) % ZR_IPU_JOBS;
    u->job_count--;
    u->jobs++;
    return true;
}

/* ---- detector jobs ---- */

#define ZR_IPU_NET_PEOPLE 0x2bcu
#define ZR_IPU_NET_ANIMAL 0x2e4u
#define ZR_IPU_NET_VEHICLE 0x2eeu
#define ZR_IPU_NET_SKY 0x2f8u
#define ZR_IPU_NET_EYE 0x3f2u
#define ZR_IPU_NET_DEPTH 0x44cu
#define ZR_IPU_NET_DEPTH2 0x450u

#define ZR_IPU_SCORE 900u               /* of 1000 */
#define ZR_IPU_LIST_MAX 10u
#define ZR_IPU_LIST_BYTES 0x100u
#define ZR_IPU_LIST_SCORES 0xc6u        /* best score of each class */
#define ZR_IPU_CLASS_FACE 1u            /* 0 and 2 are other parts of a person */
#define ZR_IPU_EYES_BYTES 0x1cu

/* The detector picture (384x256) is lane 10 of the 150d reduction stage, cropped
 * from the same input as the full picture (384x216) of lane 9. Scales are 1/128
 * input pixel per picture pixel, the crop position is in units of two input
 * pixels. x and w sit in the low half of a register, y and h in the high half. */
typedef struct ZrIpuView {
    uint32_t full_scale, full_size, crop_pos, crop_scale;
} ZrIpuView;

typedef struct ZrIpuBox {
    int32_t x, y, w, h;                 /* centre and size */
} ZrIpuBox;

/* Box in 1/1000 of the full picture to pixels of the detector picture.
 * False when its centre is outside. */
static inline bool zr_ipu_to_picture(const ZrIpuView *v, ZrIpuBox in, int32_t w, int32_t h, ZrIpuBox *out)
{
    int64_t sx = v->crop_scale & 0xffff, sy = v->crop_scale >> 16;
    int64_t in_w = (int64_t)(v->full_size & 0xffff) * (v->full_scale & 0xffff);
    int64_t in_h = (int64_t)(v->full_size >> 16) * (v->full_scale >> 16);
    if (!sx || !sy || !in_w || !in_h) { return false; }
    int64_t x = in.x * in_w / 1000 - (int64_t)(v->crop_pos & 0xffff) * 256;
    int64_t y = in.y * in_h / 1000 - (int64_t)(v->crop_pos >> 16) * 256;
    if (x < 0 || y < 0 || x >= w * sx || y >= h * sy) { return false; }
    int64_t bw = in.w * in_w / 1000 / sx, bh = in.h * in_h / 1000 / sy;
    if (bw < 4 || bh < 4) { return false; }
    *out = (ZrIpuBox){ (int32_t)(x / sx), (int32_t)(y / sy),
                       (int32_t)(bw < w ? bw : w), (int32_t)(bh < h ? bh : h) };
    return true;
}

/* Box in 1/1000 of the scene to 1/1000 of a part of it. */
static inline ZrIpuBox zr_ipu_in_part(ZrIpuBox b, int64_t scene_w, int64_t scene_h,
                                      int64_t x, int64_t y, int64_t w, int64_t h)
{
    return (ZrIpuBox){ (int32_t)((b.x * scene_w - x * 1000) / w), (int32_t)((b.y * scene_h - y * 1000) / h),
                       (int32_t)(b.w * scene_w / w), (int32_t)(b.h * scene_h / h) };
}

static inline void zr_ipu_put(uint8_t *p, uint32_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i++) { p[i] = value >> (8 * i); }
}

/* Object list of the people detector: centre x, y, width, height, score and class,
 * 16 bits each. Returns the number of objects. */
static inline unsigned zr_ipu_people(uint8_t list[ZR_IPU_LIST_BYTES], const ZrIpuView *v,
                                     const ZrIpuBox *face, unsigned count, int32_t w, int32_t h)
{
    unsigned n = 0;
    memset(list, 0, ZR_IPU_LIST_BYTES);
    for (unsigned i = 0; i < count && n < ZR_IPU_LIST_MAX; i++) {
        ZrIpuBox b;
        if (!zr_ipu_to_picture(v, face[i], w, h, &b)) { continue; }
        uint32_t field[6] = { b.x, b.y, b.w, b.h, ZR_IPU_SCORE - 10 * n, ZR_IPU_CLASS_FACE };
        for (unsigned k = 0; k < 6; k++) { zr_ipu_put(list + n * 12 + k * 2, field[k], 2); }
        n++;
    }
    if (n) { zr_ipu_put(list + ZR_IPU_LIST_SCORES + ZR_IPU_CLASS_FACE * 2, ZR_IPU_SCORE, 2); }
    return n;
}

/* The eye detector looks at one face of the picture, given by its centre. Seven
 * words: x, y and score of two eyes, then the score of the pair. */
static inline bool zr_ipu_eyes(uint8_t out[ZR_IPU_EYES_BYTES], const ZrIpuView *v, const ZrIpuBox *face,
                               unsigned count, int32_t w, int32_t h, int32_t x, int32_t y)
{
    ZrIpuBox best = { 0 };
    int64_t distance = -1;
    memset(out, 0, ZR_IPU_EYES_BYTES);
    for (unsigned i = 0; i < count; i++) {
        ZrIpuBox b;
        if (!zr_ipu_to_picture(v, face[i], w, h, &b)) { continue; }
        int64_t d = (int64_t)(b.x - x) * (b.x - x) + (int64_t)(b.y - y) * (b.y - y);
        if (distance < 0 || d < distance) { distance = d; best = b; }
    }
    if (distance < 0) { return false; }
    /* where the test scene "faces" draws them */
    int32_t dx = best.w * 175 / 1000, ey = best.y - best.h * 90 / 1000;
    uint32_t word[7] = { best.x - dx, ey, ZR_IPU_SCORE, best.x + dx, ey, ZR_IPU_SCORE, ZR_IPU_SCORE };
    for (unsigned k = 0; k < 7; k++) { zr_ipu_put(out + k * 4, word[k], 4); }
    return true;
}

#endif /* NIKON_ZR_IPU_H */
