/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Functional NN face/eye detector output injector for Nikon ZR C2.00 lab.
 *
 * Opt-in via QOM property "zr-faces" (default "off", zero impact on default
 * regression). Reads face coordinates either from explicit "zr-faces" spec
 * ("top" | "mid" | "bottom" | "scene" | "x,y,w,h;..." in 0..1000 normalized
 * coords) or directly from s->zr_scene.faces[] when "zr-faces=scene".
 *
 * Writes the C2.00 FECALC OUT structure (0xE1C bytes, 384x216 detection space,
 * face record layout) into FECALC output (0xA042C8048), double
 * buffers (0xA04205448 / 0xA04206264), and active [inst+0xA58]+0x1F20.
 */
#ifndef ZR_FACE_DETECT_TYPES
#define ZR_FACE_DETECT_TYPES

#define ZR_FACE_DET_W 384U
#define ZR_FACE_DET_H 216U
#define ZR_FACE_OUT_SIZE 0xE1CU
#define ZR_FACE_OUT_MAX 5U

typedef struct ZrFaceDetectState {
    char *spec;
    bool enabled;
    bool follow_scene;
    unsigned count;
    ZrSceneFace faces[ZR_SCENE_MAX_FACES];
    uint32_t frame_counter;
    uint64_t injections;
    uint64_t a58_injections;
    uint64_t active_pa;
    uint64_t scene_epoch;
    unsigned outputs;
    bool pending;
    uint8_t output[ZR_FACE_OUT_SIZE];
} ZrFaceDetectState;

#endif /* ZR_FACE_DETECT_TYPES */

#ifdef ZR_FACE_DETECT_IMPL
#ifndef ZR_FACE_DETECT_IMPL_DONE
#define ZR_FACE_DETECT_IMPL_DONE

static void zr_face_write_part(uint8_t *buf, unsigned off,
                               int16_t cx, int16_t cy, int16_t w, int16_t h,
                               uint32_t score)
{
    stl_le_p(buf + off + 0x00, 1); /* state = valid */
    stw_le_p(buf + off + 0x04, (uint16_t)cx);
    stw_le_p(buf + off + 0x06, (uint16_t)cy);
    stw_le_p(buf + off + 0x08, (uint16_t)w);
    stw_le_p(buf + off + 0x0a, (uint16_t)h);
    stl_le_p(buf + off + 0x0c, score);
}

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

static const uint64_t zr_face_targets[] = {
    UINT64_C(0xa042c8048),
    UINT64_C(0xa04205448),
    UINT64_C(0xa04206264),
};

/* A valid slot is optional. Do not retain ownership across slot changes. */
static uint64_t zr_face_active_pa(NikonZ9State *s)
{
    uint64_t slot = UINT64_C(0xa04203430) + 15 * 8;
    uint64_t inst_va, inst_pa, header_va, header_pa;
    if (!dma_ram_range(s, slot, 8)) {
        return 0;
    }
    cpu_physical_memory_read(slot, &inst_va, 8);
    if (!zr_face_va_to_pa(s, le64_to_cpu(inst_va), 0xa60, &inst_pa)) {
        return 0;
    }
    cpu_physical_memory_read(inst_pa + 0xa58, &header_va, 8);
    if (!zr_face_va_to_pa(s, le64_to_cpu(header_va), 0x1f20 + ZR_FACE_OUT_SIZE, &header_pa)) {
        return 0;
    }
    return header_pa + 0x1f20;
}

/* Switching off must not leave the last synthetic detection marked valid.
 * The firmware also writes these records, so withdraw only our own bytes. */
static void zr_face_withdraw(NikonZ9State *s)
{
    ZrFaceDetectState *d = &s->zr_face_det;
    uint8_t current[ZR_FACE_OUT_SIZE];
    for (unsigned i = 0; i <= G_N_ELEMENTS(zr_face_targets); i++) {
        uint64_t pa;
        if (i < G_N_ELEMENTS(zr_face_targets)) {
            if (!(d->outputs & (1u << i))) {
                continue;
            }
            pa = zr_face_targets[i];
        } else {
            if (!d->active_pa || d->active_pa != zr_face_active_pa(s)) {
                continue;
            }
            pa = d->active_pa;
        }
        cpu_physical_memory_read(pa, current, sizeof(current));
        if (!memcmp(current, d->output, sizeof(current))) {
            /* Leave dimensions and the producer sequence intact. */
            memset(current + 8, 0, sizeof(current) - 8);
            cpu_physical_memory_write(pa, current, sizeof(current));
        }
    }
    d->outputs = 0;
    d->active_pa = 0;
}

static int zr_face_center(int value, int extent)
{
    return CLAMP(value * extent / 1000, 4, extent - 4);
}

static void zr_face_detect_tick(NikonZ9State *s)
{
    if (!s->zr_face_det.enabled) {
        return;
    }
    const ZrSceneFace *src = s->zr_face_det.follow_scene
        ? s->zr_scene.faces : s->zr_face_det.faces;
    unsigned count = s->zr_face_det.follow_scene
        ? s->zr_scene.face_count : s->zr_face_det.count;
    count = MIN(count, ZR_FACE_OUT_MAX);

    ZrFaceDetectState *d = &s->zr_face_det;
    uint8_t *out = d->output;
    memset(out, 0, ZR_FACE_OUT_SIZE);
    stl_le_p(out + 0x000, (ZR_FACE_DET_H << 16) | ZR_FACE_DET_W); /* 0x00D80180 */
    stl_le_p(out + 0x004, ++s->zr_face_det.frame_counter);
    stl_le_p(out + 0x008, count ? 1 : 0);
    stl_le_p(out + 0x030, count);

    for (unsigned i = 0; i < count; i++) {
        int16_t cx = zr_face_center(src[i].x, ZR_FACE_DET_W);
        int16_t cy = zr_face_center(src[i].y, ZR_FACE_DET_H);
        int16_t fw = (int16_t)CLAMP(src[i].w * (int)ZR_FACE_DET_W / 1000, 12, (int)ZR_FACE_DET_W);
        int16_t fh = (int16_t)CLAMP(src[i].h * (int)ZR_FACE_DET_H / 1000, 12, (int)ZR_FACE_DET_H);
        uint32_t score = 900 - i * 50;
        if (i == 0) {
            zr_face_write_part(out, 0x00c, cx, cy, fw, fh, score);
        }
        zr_face_write_part(out, 0x034 + i * 0x24, cx, cy, fw, fh, score);
    }

    /* Write into FECALC OUT (0xA042C8048) and double buffers (0xA04205448 / 0xA04206264) */
    d->outputs = 0;
    for (unsigned t = 0; t < G_N_ELEMENTS(zr_face_targets); t++) {
        if (dma_ram_range(s, zr_face_targets[t], ZR_FACE_OUT_SIZE)) {
            cpu_physical_memory_write(zr_face_targets[t], out, ZR_FACE_OUT_SIZE);
            d->outputs |= 1u << t;
        }
    }
    d->active_pa = zr_face_active_pa(s);
    if (d->active_pa) {
        cpu_physical_memory_write(d->active_pa, out, ZR_FACE_OUT_SIZE);
        d->a58_injections++;
    }
    if (d->outputs || d->active_pa) {
        d->injections++;
    }
    d->pending = !d->outputs && !d->active_pa;
    d->scene_epoch = s->zr_scene.epoch;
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
        zr_face_withdraw(s);
        s->zr_face_det.pending = false;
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
    const ZrSceneFace *src = s->zr_face_det.follow_scene
        ? s->zr_scene.faces : s->zr_face_det.faces;
    unsigned requested = s->zr_face_det.follow_scene
        ? s->zr_scene.face_count : s->zr_face_det.count;
    unsigned count = MIN(requested, ZR_FACE_OUT_MAX);
    bool pending = s->zr_face_det.pending || (s->zr_face_det.follow_scene &&
                   s->zr_face_det.scene_epoch != s->zr_scene.epoch);
    GString *out = g_string_new(NULL);
    g_string_append_printf(out,
        "{\"enabled\":%s,\"spec\":\"%s\",\"follow_scene\":%s,\"count\":%u"
        ",\"source_count\":%u,\"pending\":%s,\"last_output_mask\":%u,\"last_a58\":%s"
        ",\"injections\":%" PRIu64 ",\"a58_injections\":%" PRIu64 ",\"faces\":[",
        s->zr_face_det.enabled ? "true" : "false",
        s->zr_face_det.spec ? s->zr_face_det.spec : "off",
        s->zr_face_det.follow_scene ? "true" : "false",
        count, requested, pending ? "true" : "false", s->zr_face_det.outputs,
        s->zr_face_det.active_pa ? "true" : "false",
        s->zr_face_det.injections, s->zr_face_det.a58_injections);
    for (unsigned i = 0; i < count && i < ZR_SCENE_MAX_FACES; i++) {
        g_string_append_printf(out, "%s{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"det_cx\":%d,\"det_cy\":%d}",
            i ? "," : "", src[i].x, src[i].y, src[i].w, src[i].h,
            zr_face_center(src[i].x, ZR_FACE_DET_W), zr_face_center(src[i].y, ZR_FACE_DET_H));
    }
    g_string_append(out, "]}");
    return g_string_free(out, false);
}

#endif /* ZR_FACE_DETECT_IMPL_DONE */
#endif /* ZR_FACE_DETECT_IMPL */
