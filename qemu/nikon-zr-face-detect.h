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

typedef struct ZrFaceDetectState {
    char *spec;
    bool enabled;
    bool follow_scene;
    unsigned count;
    ZrSceneFace faces[ZR_SCENE_MAX_FACES];
    uint32_t frame_counter;
    uint64_t injections;
    uint64_t a58_injections;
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

static void zr_face_detect_tick(NikonZ9State *s)
{
    if (!s->zr_face_det.enabled) {
        return;
    }
    const ZrSceneFace *src = s->zr_face_det.follow_scene
        ? s->zr_scene.faces : s->zr_face_det.faces;
    unsigned count = s->zr_face_det.follow_scene
        ? s->zr_scene.face_count : s->zr_face_det.count;
    if (count > 5) { count = 5; }

    uint8_t out[ZR_FACE_OUT_SIZE];
    memset(out, 0, sizeof(out));
    stl_le_p(out + 0x000, (ZR_FACE_DET_H << 16) | ZR_FACE_DET_W); /* 0x00D80180 */
    stl_le_p(out + 0x004, ++s->zr_face_det.frame_counter);
    stl_le_p(out + 0x008, count ? 1 : 0);
    stl_le_p(out + 0x030, count);

    for (unsigned i = 0; i < count; i++) {
        int16_t cx = (int16_t)CLAMP(src[i].x * (int)ZR_FACE_DET_W / 1000, 4, (int)ZR_FACE_DET_W - 4);
        int16_t cy = (int16_t)CLAMP(src[i].y * (int)ZR_FACE_DET_H / 1000, 4, (int)ZR_FACE_DET_H - 4);
        int16_t fw = (int16_t)CLAMP(src[i].w * (int)ZR_FACE_DET_W / 1000, 12, (int)ZR_FACE_DET_W);
        int16_t fh = (int16_t)CLAMP(src[i].h * (int)ZR_FACE_DET_H / 1000, 12, (int)ZR_FACE_DET_H);
        uint32_t score = 900 - i * 50;
        if (i == 0) {
            zr_face_write_part(out, 0x00c, cx, cy, fw, fh, score);
        }
        zr_face_write_part(out, 0x034 + i * 0x24, cx, cy, fw, fh, score);
    }

    /* Write into FECALC OUT (0xA042C8048) and double buffers (0xA04205448 / 0xA04206264) */
    static const uint64_t targets[3] = {
        UINT64_C(0xa042c8048),
        UINT64_C(0xa04205448),
        UINT64_C(0xa04206264),
    };
    for (unsigned t = 0; t < 3; t++) {
        if (dma_ram_range(s, targets[t], sizeof(out))) {
            cpu_physical_memory_write(targets[t], out, sizeof(out));
        }
    }
    s->zr_face_det.injections++;

    /* Also update active slot 0x8000 instance's [inst+0xA58]+0x1F20 if valid */
    uint64_t inst_va = 0, inst_pa = 0, a58_va = 0, a58_pa = 0;
    if (dma_ram_range(s, UINT64_C(0xa04203430) + 15 * 8, 8)) {
        cpu_physical_memory_read(UINT64_C(0xa04203430) + 15 * 8, &inst_va, 8);
        inst_va = le64_to_cpu(inst_va);
        if (zr_face_va_to_pa(s, inst_va, 0xa60, &inst_pa)) {
            cpu_physical_memory_read(inst_pa + 0xa58, &a58_va, 8);
            a58_va = le64_to_cpu(a58_va);
            if (zr_face_va_to_pa(s, a58_va + 0x1f20, sizeof(out), &a58_pa)) {
                cpu_physical_memory_write(a58_pa, out, sizeof(out));
                s->zr_face_det.a58_injections++;
            }
        }
    }
}

static char *get_zr_faces(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    return g_strdup(s->zr_face_det.spec ?: "off");
}

static void set_zr_faces(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    g_free(s->zr_face_det.spec);
    if (!value || !*value || strcmp(value, "off") == 0 || strcmp(value, "none") == 0) {
        s->zr_face_det.spec = g_strdup("off");
        s->zr_face_det.enabled = false;
        s->zr_face_det.follow_scene = false;
        s->zr_face_det.count = 0;
        return;
    }
    s->zr_face_det.spec = g_strdup(value);
    s->zr_face_det.enabled = true;
    if (strcmp(value, "scene") == 0) {
        s->zr_face_det.follow_scene = true;
        return;
    }
    s->zr_face_det.follow_scene = false;
    s->zr_face_det.count = 0;
    if (strcmp(value, "top") == 0) {
        s->zr_face_det.faces[0] = (ZrSceneFace){500, 93, 104, 185}; /* det (192, 20, 40x40) */
        s->zr_face_det.count = 1;
    } else if (strcmp(value, "mid") == 0 || strcmp(value, "center") == 0) {
        s->zr_face_det.faces[0] = (ZrSceneFace){500, 500, 104, 185}; /* det (192, 108, 40x40) */
        s->zr_face_det.count = 1;
    } else if (strcmp(value, "bottom") == 0) {
        s->zr_face_det.faces[0] = (ZrSceneFace){500, 907, 104, 185}; /* det (192, 196, 40x40) */
        s->zr_face_det.count = 1;
    } else {
        g_auto(GStrv) parts = g_strsplit(value, ";", ZR_SCENE_MAX_FACES);
        for (unsigned i = 0; parts[i] && s->zr_face_det.count < ZR_SCENE_MAX_FACES; i++) {
            int x = 500, y = 500, w = 104, h = 185;
            if (sscanf(parts[i], "%d,%d,%d,%d", &x, &y, &w, &h) >= 2) {
                s->zr_face_det.faces[s->zr_face_det.count++] = (ZrSceneFace){
                    CLAMP(x, 10, 990), CLAMP(y, 10, 990),
                    CLAMP(w, 30, 600), CLAMP(h, 30, 600)
                };
            }
        }
    }
}

static char *get_zr_faces_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    const ZrSceneFace *src = s->zr_face_det.follow_scene
        ? s->zr_scene.faces : s->zr_face_det.faces;
    unsigned count = s->zr_face_det.follow_scene
        ? s->zr_scene.face_count : s->zr_face_det.count;
    GString *out = g_string_new(NULL);
    g_string_append_printf(out,
        "{\"enabled\":%s,\"spec\":\"%s\",\"follow_scene\":%s,\"count\":%u"
        ",\"injections\":%" PRIu64 ",\"a58_injections\":%" PRIu64 ",\"faces\":[",
        s->zr_face_det.enabled ? "true" : "false",
        s->zr_face_det.spec ? s->zr_face_det.spec : "off",
        s->zr_face_det.follow_scene ? "true" : "false",
        count, s->zr_face_det.injections, s->zr_face_det.a58_injections);
    for (unsigned i = 0; i < count && i < ZR_SCENE_MAX_FACES; i++) {
        g_string_append_printf(out, "%s{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"det_cx\":%d,\"det_cy\":%d}",
            i ? "," : "", src[i].x, src[i].y, src[i].w, src[i].h,
            src[i].x * (int)ZR_FACE_DET_W / 1000, src[i].y * (int)ZR_FACE_DET_H / 1000);
    }
    g_string_append(out, "]}");
    return g_string_free(out, false);
}

#endif /* ZR_FACE_DETECT_IMPL_DONE */
#endif /* ZR_FACE_DETECT_IMPL */
