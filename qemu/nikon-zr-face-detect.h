/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Faces for the subject detector of the Nikon ZR (C2.00).
 *
 * Property "zr-faces" (default "off"): "scene" follows the faces the test scene
 * draws, "top" | "mid" | "bottom" | "x,y,w,h;..." place them by hand (centre and
 * size, 0..1000 of the scene). The IPU model below hands them to the camera as
 * the answer of its people and eye detectors; tracking, AF and the frames on the
 * LCD are the work of the camera. */
#ifndef ZR_FACE_DETECT_TYPES
#define ZR_FACE_DETECT_TYPES

#include "nikon-zr-ipu.h"

#define ZR_IPU_INTID 306
#define ZR_IPU_BOOT_NS 2000000
#define ZR_IPU_JOB_NS 2000000       /* the time of the real unit is not known */

#define ZR_FACE_LANE 10             /* detector pictures, see zr_lane_pictures() */
#define ZR_FACE_SLOTS 64

typedef struct ZrFaceDetectState {
    char *spec;
    bool enabled;
    bool follow_scene;
    unsigned count;
    ZrSceneFace faces[ZR_SCENE_MAX_FACES];
    uint32_t crop[ZR_FACE_SLOTS][2]; /* position and scale of the picture in each slot of lane 10 */
    uint32_t crop_next[2], slot;
    uint64_t jobs, detections, eyes;
    unsigned seen;                  /* faces inside the last detector picture */
    bool pending;                   /* no detector run since the last change */
} ZrFaceDetectState;

#endif /* ZR_FACE_DETECT_TYPES */

#ifdef ZR_FACE_DETECT_IMPL
#ifndef ZR_FACE_DETECT_IMPL_DONE
#define ZR_FACE_DETECT_IMPL_DONE

static bool zr_lane_slot(NikonZ9State *s, unsigned lane, uint64_t *base, uint32_t *step, unsigned *slots);

static bool zr_face_va_to_pa(NikonZ9State *s, uint64_t va, uint64_t len, uint64_t *pa)
{
    if (va >= UINT64_C(0xe00000000) && va < UINT64_C(0xe40000000)) {
        va -= UINT64_C(0x400000000);
    }
    if (va < UINT64_C(0xa00000000) || !dma_ram_range(s, va, len)) {
        return false;
    }
    *pa = va;
    return true;
}

/* The camera moves the crop of the detector picture from frame to frame. What it writes
 * during one picture counts for the next, so every slot gets the crop that was set when
 * the slot before it was filled. A slot can be filled twice. */
static void zr_face_crop_latch(NikonZ9State *s, unsigned slot)
{
    ZrFaceDetectState *d = &s->zr_face_det;
    if (slot >= ZR_FACE_SLOTS) { return; }
    if (slot != d->slot) {
        memcpy(d->crop[slot], d->crop_next, sizeof(d->crop_next));
        d->slot = slot;
    }
    d->crop_next[0] = s->config150d_words[0][0x170 / 4];
    d->crop_next[1] = s->config150d_words[0][0x178 / 4];
}

static ZrIpuView zr_face_view(NikonZ9State *s, uint64_t picture)
{
    ZrIpuView view = { .full_scale = s->config150d_words[0][0x164 / 4],
                       .full_size = s->config150d_words[0][0x168 / 4] };
    uint64_t base;
    uint32_t step;
    unsigned slots;
    if (zr_face_va_to_pa(s, picture, 1, &picture) &&
        zr_lane_slot(s, ZR_FACE_LANE, &base, &step, &slots) && picture >= base &&
        (picture - base) / step < slots) {
        view.crop_pos = s->zr_face_det.crop[(picture - base) / step][0];
        view.crop_scale = s->zr_face_det.crop[(picture - base) / step][1];
    }
    return view;                    /* no such picture: scale 0, nothing is found in it */
}

/* Faces are given in 1/1000 of the scene, the camera sees the part with the shape of its
 * full picture (16:9 of a 3:2 scene in VIDEO). */
static unsigned zr_face_boxes(NikonZ9State *s, ZrIpuBox *box)
{
    ZrFaceDetectState *d = &s->zr_face_det;
    const ZrSceneFace *src = d->follow_scene ? s->zr_scene.faces : d->faces;
    const NikonRawPixels *scene = s->raw_pixels;
    uint32_t full = s->config150d_words[0][0x168 / 4];
    unsigned x, y, w, h;
    nikon_raw_aspect_roi(scene, full & 0xffff, full >> 16, &x, &y, &w, &h);
    unsigned count = !d->enabled || !w || !h ? 0 : d->follow_scene ? s->zr_scene.face_count : d->count;
    for (unsigned i = 0; i < count; i++) {
        box[i] = zr_ipu_in_part((ZrIpuBox){ src[i].x, src[i].y, src[i].w, src[i].h },
                                scene->width, scene->height, x, y, w, h);
    }
    return count;
}

/* Clear an output buffer of a network that is not modelled: it found nothing. */
static void zr_ipu_clear_output(NikonZ9State *s, const uint8_t *param, unsigned at)
{
    uint8_t zero[256] = { 0 };
    uint64_t pa, bytes = ldl_le_p(param + at + 8);
    if (bytes > 0x4000 || !zr_face_va_to_pa(s, ldq_le_p(param + at), bytes, &pa)) { return; }
    for (uint64_t i = 0; i < bytes; i += sizeof(zero)) {
        cpu_physical_memory_write(pa + i, zero, MIN(sizeof(zero), bytes - i));
    }
}

static void zr_ipu_run(NikonZ9State *s, uint32_t net, uint64_t param, uint32_t size)
{
    ZrFaceDetectState *d = &s->zr_face_det;
    ZrIpuView view;
    ZrIpuBox box[ZR_SCENE_MAX_FACES];
    unsigned count = zr_face_boxes(s, box);
    uint8_t p[0xc0] = { 0 }, q[0xc0];
    uint64_t pa, out;
    if (size > sizeof(p) || !zr_face_va_to_pa(s, param, size, &pa)) { return; }
    cpu_physical_memory_read(pa, p, size);

    if ((net == ZR_IPU_NET_PEOPLE || net == ZR_IPU_NET_ANIMAL || net == ZR_IPU_NET_VEHICLE) && size == 0xa8) {
        uint8_t list[ZR_IPU_LIST_BYTES], number[4];
        view = zr_face_view(s, ldq_le_p(p + 8));
        unsigned n = zr_ipu_people(list, &view, box, net == ZR_IPU_NET_PEOPLE ? count : 0,
                                   ldl_le_p(p + 0x10), ldl_le_p(p + 0x14));
        if (ldl_le_p(p + 0x80) != sizeof(list) ||
            !zr_face_va_to_pa(s, ldq_le_p(p + 0x78), sizeof(list), &out)) { return; }
        stl_le_p(number, n);
        cpu_physical_memory_write(out, list, sizeof(list));
        cpu_physical_memory_write(pa + 0x40, number, sizeof(number));
        if (net == ZR_IPU_NET_PEOPLE) {
            d->jobs++;
            d->detections += n;
            d->seen = n;
            d->pending = false;
        }
    } else if (net == ZR_IPU_NET_EYE && size == 0xc0) {
        /* +0 the face: picture +8, its size +20, centre +28; +8 and +10 a network each */
        uint8_t eyes[ZR_IPU_EYES_BYTES];
        uint64_t block;
        if (!zr_face_va_to_pa(s, ldq_le_p(p), 0x30, &block)) { return; }
        cpu_physical_memory_read(block, q, 0x30);
        view = zr_face_view(s, ldq_le_p(q + 8));
        d->eyes += zr_ipu_eyes(eyes, &view, box, count, ldl_le_p(q + 0x20), ldl_le_p(q + 0x24),
                               ldl_le_p(q + 0x28), ldl_le_p(q + 0x2c));
        if (zr_face_va_to_pa(s, ldq_le_p(p + 8), sizeof(q), &block)) {
            cpu_physical_memory_read(block, q, sizeof(q));
            zr_ipu_clear_output(s, q, 0x68);
            zr_ipu_clear_output(s, q, 0x78);
        }
        if (!zr_face_va_to_pa(s, ldq_le_p(p + 0x10), sizeof(q), &block)) { return; }
        cpu_physical_memory_read(block, q, sizeof(q));
        zr_ipu_clear_output(s, q, 0x98);
        if (ldl_le_p(q + 0x90) == sizeof(eyes) &&
            zr_face_va_to_pa(s, ldq_le_p(q + 0x88), sizeof(eyes), &out)) {
            cpu_physical_memory_write(out, eyes, sizeof(eyes));
        }
    } else if (net == ZR_IPU_NET_SKY && size == 0xa0) {
        zr_ipu_clear_output(s, p, 0x40);
        zr_ipu_clear_output(s, p, 0x60);
        zr_ipu_clear_output(s, p, 0x70);
    } else if ((net == ZR_IPU_NET_DEPTH || net == ZR_IPU_NET_DEPTH2) && size == 0xb8) {
        zr_ipu_clear_output(s, p, 0x50);
    } else {
        fprintf(stderr, "Z9_IPU_UNKNOWN net=%x size=%x\n", net, size);
    }
}

static void zr_ipu_irq_update(NikonZ9State *s)
{
    qemu_set_irq(s->zr_ipu_irq, !!(zr_ipu_status(&s->zr_ipu) & s->ipu_config[0x1c / 4]));
}

static void zr_ipu_schedule(NikonZ9State *s, int64_t ns)
{
    timer_mod(s->zr_ipu_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

static void zr_ipu_tick(void *opaque)
{
    NikonZ9State *s = opaque;
    ZrIpuMsg job;
    if (s->zr_ipu.starting) {
        zr_ipu_boot(&s->zr_ipu);
    } else if (zr_ipu_take_job(&s->zr_ipu, &job)) {
        zr_ipu_run(s, job.w[0], job.w[1] | (uint64_t)job.w[2] << 32, job.w[3]);
        zr_ipu_post(&s->zr_ipu, job.w[0], job.w);
    }
    if (s->zr_ipu.job_count) { zr_ipu_schedule(s, ZR_IPU_JOB_NS); }
    zr_ipu_irq_update(s);
}

/* 15d80084: 1 holds the IPU in reset, 0 starts the loaded code. */
static void zr_ipu_hold(NikonZ9State *s, bool hold)
{
    zr_ipu_reset(&s->zr_ipu);
    timer_del(s->zr_ipu_timer);
    if (!hold) {
        s->zr_ipu.starting = 1;
        zr_ipu_schedule(s, ZR_IPU_BOOT_NS);
    }
    zr_ipu_irq_update(s);
}

static char *get_zr_faces(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    return g_strdup(s->zr_face_det.spec ?: "off");
}

static void set_zr_faces(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    ZrSceneFace parsed[ZR_SCENE_MAX_FACES];
    unsigned n = 0;
    if (value && *value && strcmp(value, "off") && strcmp(value, "none") &&
        strcmp(value, "scene") && strcmp(value, "top") && strcmp(value, "mid") &&
        strcmp(value, "center") && strcmp(value, "bottom")) {
        /* Validate the entire list before replacing a running configuration. */
        g_auto(GStrv) parts = g_strsplit(value, ";", ZR_SCENE_MAX_FACES + 1);
        for (; parts[n]; n++) {
            g_auto(GStrv) args = g_strsplit(parts[n], ",", 5);
            gint64 v[4] = { 0, 0, 104, 185 };
            if (n >= ZR_SCENE_MAX_FACES || g_strv_length(args) < 2 || g_strv_length(args) > 4) {
                error_setg(errp, "zr-faces: expected up to %u x,y[,w,h] groups", ZR_SCENE_MAX_FACES);
                return;
            }
            for (unsigned j = 0; args[j]; j++) {
                if (!g_ascii_string_to_signed(args[j], 10, INT_MIN, INT_MAX, &v[j], NULL)) {
                    error_setg(errp, "zr-faces: invalid coordinate");
                    return;
                }
            }
            parsed[n] = (ZrSceneFace){ CLAMP(v[0], 10, 990), CLAMP(v[1], 10, 990),
                                       CLAMP(v[2], 30, 600), CLAMP(v[3], 30, 600) };
        }
    }
    g_free(s->zr_face_det.spec);
    if (!value || !*value || strcmp(value, "off") == 0 || strcmp(value, "none") == 0) {
        s->zr_face_det.pending = true;
        s->zr_face_det.spec = g_strdup("off");
        s->zr_face_det.enabled = false;
        s->zr_face_det.follow_scene = false;
        s->zr_face_det.count = 0;
        return;
    }
    s->zr_face_det.spec = g_strdup(value);
    s->zr_face_det.enabled = true;
    s->zr_face_det.pending = true;
    if (strcmp(value, "scene") == 0) {
        s->zr_face_det.follow_scene = true;
        return;
    }
    s->zr_face_det.follow_scene = false;
    s->zr_face_det.count = 0;
    if (strcmp(value, "top") == 0) {
        s->zr_face_det.faces[0] = (ZrSceneFace){500, 93, 104, 185};
        s->zr_face_det.count = 1;
    } else if (strcmp(value, "mid") == 0 || strcmp(value, "center") == 0) {
        s->zr_face_det.faces[0] = (ZrSceneFace){500, 500, 104, 185};
        s->zr_face_det.count = 1;
    } else if (strcmp(value, "bottom") == 0) {
        s->zr_face_det.faces[0] = (ZrSceneFace){500, 907, 104, 185};
        s->zr_face_det.count = 1;
    } else {
        memcpy(s->zr_face_det.faces, parsed, n * sizeof(*parsed));
        s->zr_face_det.count = n;
    }
}

static char *get_zr_faces_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    ZrFaceDetectState *d = &s->zr_face_det;
    ZrIpuBox box[ZR_SCENE_MAX_FACES];
    unsigned count = zr_face_boxes(s, box);
    GString *out = g_string_new(NULL);
    g_string_append_printf(out,
        "{\"enabled\":%s,\"spec\":\"%s\",\"follow_scene\":%s,\"count\":%u,\"pending\":%s"
        ",\"ipu_boots\":%" PRIu64 ",\"ipu_jobs\":%" PRIu64 ",\"ipu_dropped\":%" PRIu64
        ",\"people_jobs\":%" PRIu64 ",\"in_picture\":%u,\"detections\":%" PRIu64
        ",\"eyes\":%" PRIu64 ",\"faces\":[",
        d->enabled ? "true" : "false", d->spec ? d->spec : "off", d->follow_scene ? "true" : "false",
        count, d->pending ? "true" : "false", s->zr_ipu.boots, s->zr_ipu.jobs, s->zr_ipu.dropped,
        d->jobs, d->seen, d->detections, d->eyes);
    for (unsigned i = 0; i < count; i++) {
        g_string_append_printf(out, "%s{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}",
                               i ? "," : "", box[i].x, box[i].y, box[i].w, box[i].h);
    }
    g_string_append(out, "]}");
    return g_string_free(out, false);
}

#endif /* ZR_FACE_DETECT_IMPL_DONE */
#endif /* ZR_FACE_DETECT_IMPL */
