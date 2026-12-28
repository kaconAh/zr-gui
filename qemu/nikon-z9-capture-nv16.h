/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Functional capture stream: actual owned NV16 RAM -> configured outputs.
 * Internal 16-bit packing and Nikon filter/ISP algorithms are not emulated.
 * The semantic stream retains NV16; fixed-point phases/scales use a declared
 * nearest-sample convention. No CPU state, OS flags or camera files supplied.
 */
static uint64_t capture_nv16_address(const uint32_t *c, unsigned off)
{
    return c[off / 4] | ((uint64_t)(c[(off + 4) / 4] & 15) << 32);
}

static bool capture_nv16_span(NikonZ9State *s, uint64_t p, uint64_t n)
{
    return n && n <= 64 * MiB && !(p & 31) &&
        p >= UINT64_C(0x800000000) && p <= UINT64_C(0x900000000) - n &&
        dma_ram_range(s, p, n);
}

static unsigned capture_nv16_coordinate(const uint32_t *f, unsigned at, bool y)
{
    uint64_t phase = f[(y ? 0xc : 8) / 4];
    uint64_t scale = f[(y ? 0x14 : 0x10) / 4];
    return ((phase + at * scale) << f[0x20 / 4]) >> 14;
}

/* R3D zoom live view: after each 151 develop (NV16 6048x4032 in RAM) the
 * firmware runs 1518 -> 1542/1543 on it in vertical stripes (observed: one
 * output, 1024x4032, scale 1:1, format word 0x41030010, Y and UV base equal,
 * pitch = full width). Functional: nearest sampling; equal Y/UV bases are
 * written as interleaved 4:2:2 (Y0 U Y1 V). Format meaning is unproved. */
static bool raw_pipeline_address(NikonZ9State *s, uint64_t encoded, uint64_t bytes, uint64_t *physical);
/* Zoom crops carry a source origin in the phase (e.g. 0x1c7c000 = x 1823)
 * and a step scale<<shift; the photo formula also shifts the phase. */
static unsigned capture_nv16_zoom_coordinate(const uint32_t *f, unsigned at, bool y)
{
    uint64_t phase = f[(y ? 0xc : 8) / 4];
    uint64_t scale = f[(y ? 0x14 : 0x10) / 4];
    return (phase + ((uint64_t)at * scale << f[0x20 / 4])) >> 14;
}

/* Write one zoom output plane set (nearest sampling) from NV16 input. */
static bool capture_nv16_zoom_output(const uint8_t *input, size_t plane, unsigned w, unsigned h,
                                     unsigned stride, const uint32_t *f, uint64_t py, uint64_t puv,
                                     unsigned pitch, bool packed, bool half)
{
    unsigned ow = f[0x2c / 4], oh = f[0x30 / 4];
    if (capture_nv16_zoom_coordinate(f, ow - 1, false) >= w ||
        capture_nv16_zoom_coordinate(f, oh - 1, true) >= h) { return false; }
    size_t amount = (size_t)pitch * oh, uvamount = half ? amount / 2 : amount;
    uint8_t *out = g_malloc0(packed ? amount : amount + uvamount);
    if (!packed) { memset(out + amount, 128, uvamount); }
    for (unsigned r = 0; r < oh; r++) {
        unsigned sy = capture_nv16_zoom_coordinate(f, r, true);
        for (unsigned x = 0; x < ow; x += 2) {
            unsigned sx = capture_nv16_zoom_coordinate(f, x, false);
            unsigned sx1 = capture_nv16_zoom_coordinate(f, x + 1 < ow ? x + 1 : x, false);
            unsigned cx = sx & ~1u;
            uint8_t y0 = input[(size_t)sy * stride + sx], y1 = input[(size_t)sy * stride + sx1];
            uint8_t u = input[plane + (size_t)sy * stride + cx], v = input[plane + (size_t)sy * stride + cx + 1];
            if (packed) {
                uint8_t *o = out + (size_t)r * pitch + x * 2;
                o[0] = y0; o[1] = u; o[2] = y1; o[3] = v;
                continue;
            }
            out[(size_t)r * pitch + x] = y0; out[(size_t)r * pitch + x + 1] = y1;
            if (!half || !(r & 1)) {
                size_t at = amount + (size_t)(half ? r / 2 : r) * pitch + x;
                out[at] = u; out[at + 1] = v;
            }
        }
    }
    bool ok = address_space_write(&address_space_memory, py, MEMTXATTRS_UNSPECIFIED, out, amount) == MEMTX_OK &&
        (packed || address_space_write(&address_space_memory, puv, MEMTXATTRS_UNSPECIFIED, out + amount, uvamount) == MEMTX_OK);
    g_free(out);
    return ok;
}

static bool capture_nv16_zoom_prepare(NikonZ9State *s)
{
    const uint32_t *src = s->engine1518[0].config;
    unsigned w = src[0x80 / 4] & 0x7fff, h = src[0x80 / 4] >> 16, stride = src[0x88 / 4];
    if (s->capture_nv16_requested || !w || !h || w > 16384 || h > 8192 || stride < w || stride > 32768 ||
        !capture_nv16_span(s, capture_nv16_address(src, 0x100), (uint64_t)stride * h) ||
        !capture_nv16_span(s, capture_nv16_address(src, 0x108), (uint64_t)stride * h)) { return false; }
    unsigned outputs = 0;
    for (unsigned j = 0; j < 3; j++) {
        const uint32_t *b = s->engine1542_config[6 + j];
        const uint32_t *f = s->engine1542_config[18 + j];
        unsigned ow = f[0x2c / 4], oh = f[0x30 / 4], pitch = b[0x38 / 4];
        if (!f[0]) { continue; }
        uint64_t y = capture_nv16_address(b, 0x20), uv = capture_nv16_address(b, 0x28);
        bool packed = y == uv;
        if (!ow || !oh || ow > 16384 || oh > 8192 || pitch < (packed ? ow * 2 : ow) || pitch > 32768 ||
            !f[0x10 / 4] || !f[0x14 / 4] || f[0x20 / 4] > 7 ||
            capture_nv16_coordinate(f, ow - 1, false) >= w ||
            capture_nv16_coordinate(f, oh - 1, true) >= h ||
            !capture_nv16_span(s, y, (uint64_t)pitch * oh) ||
            (!packed && !capture_nv16_span(s, uv, (uint64_t)pitch * oh))) { return false; }
        outputs++;
    }
    if (!outputs) { return false; }
    memcpy(s->capture_nv16_source, src, sizeof(s->capture_nv16_source));
    for (unsigned j = 0; j < 3; j++) {
        memcpy(s->capture_nv16_output[j], s->engine1542_config[6 + j], sizeof(s->capture_nv16_output[j]));
        memcpy(s->capture_nv16_geometry[j], s->engine1542_config[18 + j], sizeof(s->capture_nv16_geometry[j]));
    }
    s->capture_nv16_requested = true; s->capture_nv16_failed = false; s->capture_nv16_zoom = true;
    s->capture_nv16_requests++;
    return true;
}

static void capture_nv16_zoom_try(NikonZ9State *s)
{
    const uint32_t *src = s->capture_nv16_source;
    unsigned w = src[0x80 / 4] & 0x7fff, h = src[0x80 / 4] >> 16, stride = src[0x88 / 4];
    uint64_t y = capture_nv16_address(src, 0x100), uv = capture_nv16_address(src, 0x108);
    size_t plane = (size_t)stride * h;
    uint8_t *input = g_malloc(plane * 2);
    bool ok = address_space_read(&address_space_memory, y, MEMTXATTRS_UNSPECIFIED, input, plane) == MEMTX_OK &&
        address_space_read(&address_space_memory, uv, MEMTXATTRS_UNSPECIFIED, input + plane, plane) == MEMTX_OK;
    for (unsigned j = 0; ok && j < 3; j++) {
        const uint32_t *b = s->capture_nv16_output[j], *f = s->capture_nv16_geometry[j];
        if (!f[0]) { continue; }
        uint64_t py = capture_nv16_address(b, 0x20), puv = capture_nv16_address(b, 0x28);
        ok = capture_nv16_zoom_output(input, plane, w, h, stride, f, py, puv, b[0x38 / 4], py == puv, false);
    }
    /* The same job also feeds the live preview outputs B0..B2 (observed:
     * 640x480, LCD 1200x800 and 1920x1080 from a centred 2400x1600 crop) into
     * the selected C0 ring bank; the display then scans B1. Only the selected
     * bank (C0+0x8 bit 0) is active—writing the unselected bank would clobber
     * stale pre-zoom ring buffers still owned by DSP LUT or LCD scanout.
     * Track preview_history, timing_model, and frame trace events identically
     * to raw_pipeline_frame_tick() so DSP 0x26 LUT generation matching works
     * during standby zoom without muting any genuine LUT-skip detection. */
    unsigned previews = 0;
    const uint32_t *ring = s->engine1542_config[10];
    unsigned bank = ring[2] & 1;
    for (unsigned ch = 0; ok && ch < 3; ch++) {
        const uint32_t *b = s->engine1542_config[3 + ch], *f = s->engine1542_config[15 + ch];
        unsigned ow = f[0x2c / 4], oh = f[0x30 / 4], pitch = b[0x38 / 4];
        bool half = !(b[0xc / 4] & 0x10);
        if (!f[0] || b[0x10 / 4] != 1 || !ow || !oh || (ow & 1) || pitch < ow || pitch > 8192) { continue; }
        uint64_t ybytes = (uint64_t)pitch * oh, uvbytes = half ? ybytes / 2 : ybytes;
        for (unsigned row = 0; row < 4; row++) {
            unsigned off = (0x210 + bank * 0x200 + row * 0x80 + ch * 0x10) / 4;
            uint64_t ey = ring[off] | (uint64_t)ring[off + 1] << 32;
            uint64_t euv = ring[off + 2] | (uint64_t)ring[off + 3] << 32;
            uint64_t py, puv;
            if (!ey || !euv || !raw_pipeline_address(s, ey, ybytes, &py) ||
                !raw_pipeline_address(s, euv, uvbytes, &puv) ||
                !(py + ybytes <= puv || puv + uvbytes <= py)) { continue; }
            dsp_pass_advance(s);
            shown_picture_write(s, SHOWN_BY_LV1, py, puv, oh, pitch, half ? 2 : 1);
            if (s->preview_history.enabled) {
                preview_invalidate(&s->preview_history, py, puv, oh, pitch, half ? 2 : 1);
            }
            nikon_tm_buffer_lost(&s->timing_model, py, ybytes);
            nikon_tm_buffer_lost(&s->timing_model, puv, uvbytes);
            zr_frame_event(s, "writing", py, puv, ow, oh, pitch, half ? 2 : 1, ch, 0, 0);
            if (capture_nv16_zoom_output(input, plane, w, h, stride, f, py, puv, pitch, false, half)) {
                if (s->preview_history.enabled && half) {
                    preview_publish(&s->preview_history, py, puv, ow, oh, pitch);
                    nikon_tm_buffer_written(&s->timing_model, py, puv, oh, pitch);
                }
                zr_frame_event(s, "raw", py, puv, ow, oh, pitch, half ? 2 : 1, ch, 0, 0);
                previews++;
            }
        }
    }
    s->capture_nv16_zoom_previews += previews;
    g_free(input);
    s->capture_nv16_requested = false; s->capture_nv16_zoom = false;
    if (!ok) { s->capture_nv16_failed = true; return; }
    s->capture_nv16_zoom_jobs++;
    if (s->engine1542_config[1][0x10 / 4] == 1) { s->engine1542_pending[1] |= 0x11; }
    s->engine1542_pending[11] |= 0x20;
    s->engine1518[0].pending |= 1u << 20;
    raw_pipeline_irq_update(s); engine1518_update_irq(&s->engine1518[0]);
    if (s->capture_nv16_zoom_jobs <= 2) {
        for (unsigned ch = 0; ch < 3; ch++) {
            const uint32_t *b = s->engine1542_config[3 + ch], *f = s->engine1542_config[15 + ch];
            const uint32_t *ring = s->engine1542_config[10];
            unsigned off = (0x210 + ch * 0x10) / 4;
            fprintf(stderr, "Z9_CAPTURE_NV16_ZOOM_B%u f0=%x f1=%x f8=%x fc=%x f10=%x f14=%x f18=%u f1c=%u f20=%x ow=%u oh=%u"
                " pitch=%x b3c=%x bc=%x b10=%x ring0=%x:%x/%x:%x a1543=%d/%d c10_1=%x c10_2=%x\n", ch,
                f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[11], f[12], b[0x38/4], b[0x3c/4], b[0xc/4],
                b[0x10/4], ring[off+1], ring[off], ring[off+3], ring[off+2],
                s->engine1543_active[0], s->engine1543_held[0], ring[1], ring[2]);
        }
    }
    const uint32_t *f0 = s->capture_nv16_geometry[0], *b0 = s->capture_nv16_output[0];
    fprintf(stderr, "Z9_CAPTURE_NV16_ZOOM jobs=%" PRIu64 " source=%" PRIx64 " %ux%u out0=%" PRIx64 " %ux%u pitch=%x fmt=%x;"
        " previews=%" PRIu64 "; functional stripe copy\n", s->capture_nv16_zoom_jobs, y, w, h, capture_nv16_address(b0, 0x20),
        f0[0x2c / 4], f0[0x30 / 4], b0[0x38 / 4], b0[0xc / 4], s->capture_nv16_zoom_previews);
}

static bool capture_nv16_prepare(NikonZ9State *s)
{
    if (primary_d980_zoom_live(s)) { return capture_nv16_zoom_prepare(s); }
    const uint32_t *src = s->engine1518[0].config;
    const uint32_t *a = s->engine1542_config[1];
    const uint32_t *c = s->engine1542_config[11];
    unsigned w = src[0x80 / 4] & 0x7fff, h = src[0x80 / 4] >> 16;
    unsigned stride = src[0x88 / 4];
    uint64_t p[8], n[8], total = 0;
    uint64_t fifo0 = capture_nv16_address(src, 0x110);
    uint64_t fifo1 = capture_nv16_address(src, 0x118);
    if (s->capture_nv16_requested || (s->engine1542_pending[11] & 0x20) ||
        (s->engine1542_pending[1] & 0x11) ||
        (s->engine1518[0].pending & (1u << 20)) ||
        !w || w > 16384 || (w & 1) || !h || h > 8192 ||
        stride < w || stride > 32768 || src[0x8c / 4] != stride ||
        src[0xbc / 4] != 2 || src[0xc0 / 4] != 1 ||
        src[0xc4 / 4] != 0x20 || src[0xd4 / 4] != 0x20 ||
        src[0xb0 / 4] != ((w * 2 + 255) & ~255) ||
        src[0xb4 / 4] != src[0xb0 / 4] ||
        fifo0 != UINT64_C(0xe0000000) || fifo1 != fifo0 + src[0xb0 / 4] / 2 ||
        (c[4 / 4] != 0x103 && c[4 / 4] != 0x100) || c[8 / 4] != 2 || c[0xc / 4] ||
        capture_nv16_address(c, 0x200) != fifo0 || capture_nv16_address(c, 0x208) != fifo1 ||
        a[0x4c / 4] != w || a[0x50 / 4] != h ||
        a[0x38 / 4] != src[0xb0 / 4] || a[0x3c / 4] != src[0xb4 / 4] ||
        capture_nv16_address(a, 0x20) != fifo0 || capture_nv16_address(a, 0x28) != fifo1) {
        return false;
    }
    p[0] = capture_nv16_address(src, 0x100);
    p[1] = capture_nv16_address(src, 0x108);
    n[0] = n[1] = (uint64_t)stride * h;
    for (unsigned j = 0; j < 3; j++) {
        const uint32_t *b = s->engine1542_config[6 + j];
        const uint32_t *f = s->engine1542_config[18 + j];
        unsigned ow = f[0x2c / 4], oh = f[0x30 / 4], pitch = b[0x38 / 4];
        if ((f[0] != 2 && f[0] != 4) || (f[1] != 1 && f[1] != 4) ||
            f[0x18 / 4] != w || f[0x1c / 4] != h || f[0x24 / 4] || f[0x28 / 4] ||
            !ow || (ow & 1) || ow > 16384 || !oh || oh > 8192 ||
            pitch < ow || pitch > 32768 || b[0x3c / 4] != pitch || b[0x40 / 4] != 0x22 ||
            b[0xc / 4] != 0x41000010 ||
            !f[0x10 / 4] || !f[0x14 / 4] || f[0x20 / 4] > 7 ||
            capture_nv16_coordinate(f, ow - 1, false) >= w ||
            capture_nv16_coordinate(f, oh - 1, true) >= h) { return false; }
        p[2 + j * 2] = capture_nv16_address(b, 0x20);
        p[3 + j * 2] = capture_nv16_address(b, 0x28);
        n[2 + j * 2] = n[3 + j * 2] = (uint64_t)pitch * oh;
        total += n[2 + j * 2] * 2;
    }
    if (total > 192 * MiB) { return false; }
    for (unsigned j = 0; j < 8; j++) {
        if (!capture_nv16_span(s, p[j], n[j])) { return false; }
        for (unsigned k = 0; k < j; k++) {
            if (p[j] < p[k] + n[k] && p[k] < p[j] + n[j]) { return false; }
        }
    }
    if (!capture_pool_writable(s,p+2,n+2,6,3)) { return false; }
    memcpy(s->capture_nv16_source, src, sizeof(s->capture_nv16_source));
    for (unsigned j = 0; j < 3; j++) {
        memcpy(s->capture_nv16_output[j], s->engine1542_config[6 + j], sizeof(s->capture_nv16_output[j]));
        memcpy(s->capture_nv16_geometry[j], s->engine1542_config[18 + j], sizeof(s->capture_nv16_geometry[j]));
    }
    s->capture_nv16_requested = true; s->capture_nv16_failed = false;
    s->capture_nv16_requests++;
    return true;
}

static void capture_nv16_reject_dump(NikonZ9State *s)
{
    const uint32_t *src = s->engine1518[0].config;
    const uint32_t *a = s->engine1542_config[1];
    const uint32_t *c = s->engine1542_config[11];
    fprintf(stderr, "Z9_CAPTURE_NV16_REJECT req=%d p11=%x p1=%x p1518=%x src80=%x 88=%x 8c=%x bc=%x c0=%x c4=%x d4=%x"
        " b0=%x b4=%x y=%" PRIx64 " uv=%" PRIx64 " f0=%" PRIx64 " f1=%" PRIx64 " c1=%x c2=%x c3=%x c200=%" PRIx64 " c208=%" PRIx64
        " a4c=%u a50=%u a38=%x a3c=%x a20=%" PRIx64 " a28=%" PRIx64 "\n",
        s->capture_nv16_requested, s->engine1542_pending[11], s->engine1542_pending[1], s->engine1518[0].pending,
        src[0x80/4], src[0x88/4], src[0x8c/4], src[0xbc/4], src[0xc0/4], src[0xc4/4], src[0xd4/4],
        src[0xb0/4], src[0xb4/4], capture_nv16_address(src,0x100), capture_nv16_address(src,0x108),
        capture_nv16_address(src,0x110), capture_nv16_address(src,0x118), c[1], c[2], c[3],
        capture_nv16_address(c,0x200), capture_nv16_address(c,0x208),
        a[0x4c/4], a[0x50/4], a[0x38/4], a[0x3c/4], capture_nv16_address(a,0x20), capture_nv16_address(a,0x28));
    for (unsigned j = 0; j < 3; j++) {
        const uint32_t *b = s->engine1542_config[6 + j];
        const uint32_t *f = s->engine1542_config[18 + j];
        fprintf(stderr, "Z9_CAPTURE_NV16_REJECT out%u f0=%x f1=%x f8=%x fc=%x f10=%x f14=%x f18=%u f1c=%u f20=%x f24=%x f28=%x"
            " ow=%u oh=%u pitch=%x b3c=%x b40=%x bc=%x y=%" PRIx64 " uv=%" PRIx64 "\n", j,
            f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12],
            b[0x38/4], b[0x3c/4], b[0x40/4], b[0xc/4], capture_nv16_address(b,0x20), capture_nv16_address(b,0x28));
    }
}

static void capture_nv16_cancel(NikonZ9State *s)
{
    s->capture_nv16_zoom = false;
    if (s->capture_nv16_requested) {
        s->capture_nv16_requested = false; s->capture_nv16_cancels++;
    }
}

static void capture_nv16_try(NikonZ9State *s)
{
    if (!s->capture_nv16_model || !s->capture_nv16_requested || s->capture_nv16_failed ||
        !s->engine1543_active[1] || s->engine1543_held[1] ||
        !s->engine1518[0].config[0x30 / 4]) { return; }
    if (s->capture_nv16_zoom) { capture_nv16_zoom_try(s); return; }
    const uint32_t *src = s->capture_nv16_source;
    unsigned w = src[0x80 / 4] & 0x7fff, h = src[0x80 / 4] >> 16;
    unsigned stride = src[0x88 / 4];
    uint64_t y = capture_nv16_address(src, 0x100), uv = capture_nv16_address(src, 0x108);
    Ex7IspSurface *owner=sensor_isp_find(s,y,uv,w,h,stride);
    if (s->sensor_pool_model) {
        if (!owner) { return; }
    } else if (!s->engine151_capture_jobs || s->capture_nv16_consumed151 == s->engine151_capture_jobs ||
        y != s->engine151_capture_y || uv != s->engine151_capture_uv ||
        w != s->engine151_capture_width || h != s->engine151_capture_height ||
        stride != s->engine151_capture_stride) { return; }
    uint64_t dp[6],dn[6];
    for (unsigned j=0;j<3;j++) {
        const uint32_t *b=s->capture_nv16_output[j],*f=s->capture_nv16_geometry[j];
        dp[j*2]=capture_nv16_address(b,0x20);dp[j*2+1]=capture_nv16_address(b,0x28);
        dn[j*2]=dn[j*2+1]=(uint64_t)b[0x38/4]*f[0x30/4];
    }
    if (!capture_pool_writable(s,dp,dn,6,3)) { s->capture_nv16_failed=true;return; }
    size_t plane = (size_t)stride * h;
    uint8_t *input = g_malloc(plane * 2), *outputs[3] = {0};
    bool ok = address_space_read(&address_space_memory, y, MEMTXATTRS_UNSPECIFIED, input, plane) == MEMTX_OK &&
        address_space_read(&address_space_memory, uv, MEMTXATTRS_UNSPECIFIED, input + plane, plane) == MEMTX_OK;
    /* Build every output before any write. Pointers/complete spans were
     * validated and latched together. No internal port is aliased to RAM. */
    for (unsigned j = 0; ok && j < 3; j++) {
        const uint32_t *b = s->capture_nv16_output[j], *f = s->capture_nv16_geometry[j];
        unsigned ow = f[0x2c / 4], oh = f[0x30 / 4], pitch = b[0x38 / 4];
        size_t amount = (size_t)pitch * oh;
        outputs[j] = g_malloc(amount * 2);
        memset(outputs[j], 0, amount); memset(outputs[j] + amount, 128, amount);
        for (unsigned r = 0; r < oh; r++) {
            unsigned sy = capture_nv16_coordinate(f, r, true);
            for (unsigned x = 0; x < ow; x++) {
                unsigned sx = capture_nv16_coordinate(f, x, false);
                outputs[j][(size_t)r * pitch + x] = input[(size_t)sy * stride + sx];
            }
            for (unsigned x = 0; x < ow; x += 2) {
                unsigned sx = capture_nv16_coordinate(f, x, false) & ~1u;
                outputs[j][amount + (size_t)r * pitch + x] = input[plane + (size_t)sy * stride + sx];
                outputs[j][amount + (size_t)r * pitch + x + 1] = input[plane + (size_t)sy * stride + sx + 1];
            }
        }
    }
    for (unsigned j = 0; ok && j < 3; j++) {
        const uint32_t *b = s->capture_nv16_output[j], *f = s->capture_nv16_geometry[j];
        size_t amount = (size_t)b[0x38 / 4] * f[0x30 / 4];
        uint64_t py = capture_nv16_address(b, 0x20), puv = capture_nv16_address(b, 0x28);
        ok = address_space_write(&address_space_memory, py, MEMTXATTRS_UNSPECIFIED, outputs[j], amount) == MEMTX_OK &&
            address_space_write(&address_space_memory, puv, MEMTXATTRS_UNSPECIFIED, outputs[j] + amount, amount) == MEMTX_OK;
    }
    g_free(input);
    for (unsigned j = 0; j < 3; j++) { g_free(outputs[j]); }
    if (!ok) { s->capture_nv16_failed = true; return; }
    s->capture_nv16_jobs++; s->capture_nv16_input_bytes += plane * 2;
    s->capture_nv16_consumed151 = owner ? owner->job : s->engine151_capture_jobs;
    if (owner) {
        owner->consumed=true;
        timer_mod(s->sensor_isp_timer,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+1);
    }
    for (unsigned j = 0; j < 3; j++) {
        const uint32_t *b = s->capture_nv16_output[j], *f = s->capture_nv16_geometry[j];
        s->capture_nv16_y[j] = capture_nv16_address(b, 0x20);
        s->capture_nv16_uv[j] = capture_nv16_address(b, 0x28);
        s->capture_nv16_w[j] = f[0x2c / 4]; s->capture_nv16_h[j] = f[0x30 / 4];
        s->capture_nv16_stride[j] = b[0x38 / 4];
        capture_pool_record(s,0,j,s->capture_nv16_jobs,s->capture_nv16_y[j],s->capture_nv16_uv[j],
            s->capture_nv16_w[j],s->capture_nv16_h[j],s->capture_nv16_stride[j]);
        s->capture_nv16_bytes += (uint64_t)b[0x38 / 4] * f[0x30 / 4] * 2;
    }
    s->capture_nv16_requested = false;
    /* The original application waits for A1 input boundary bit4 separately
     * from C1 output completion bit5. Emit both input boundaries only after
     * the actual complete stream/output writes, with the original A1 input
     * gate enabled. Native509 otherwise reaches the thumbnail stage with
     * both source-frame ready bytes still zero. No task flags are supplied. */
    if (s->engine1542_config[1][0x10 / 4] == 1) {
        s->engine1542_pending[1] |= 0x11;
    }
    /* Original ISR dispatches C1 as41160031, raw bit5 subscribed by20.
     * Source ISR dispatches bit20 as the asynchronous source-done event.
     * Functional completion is issued only after all six actual RAM writes. */
    s->engine1542_pending[11] |= 0x20;
    s->engine1518[0].pending |= 1u << 20;
    raw_pipeline_irq_update(s); engine1518_update_irq(&s->engine1518[0]);
    engine15e2_deferred_input_notify(s);
    fprintf(stderr, "Z9_CAPTURE_NV16 jobs=%" PRIu64 " source=%" PRIx64 "/%" PRIx64
        " main=%" PRIx64 "/%" PRIx64 " geometry=%ux%u; actual RAM, functional nearest sampling\n",
        s->capture_nv16_jobs, y, uv, s->capture_nv16_y[0], s->capture_nv16_uv[0], w, h);
}

static int capture_nv16_jpeg_owner(NikonZ9State *s, unsigned bank)
{
    if (!s->capture_nv16_model || !s->capture_nv16_jobs) { return -1; }
    const uint32_t *c = s->engine15e2_config[bank];
    for (unsigned j = 0; j < 3; j++) {
        if (s->capture_nv16_jpeg_consumed[j] != s->capture_nv16_jobs &&
            c[0x418 / 4] == s->capture_nv16_w[j] && c[0x41c / 4] == s->capture_nv16_h[j] &&
            c[0x410 / 4] == s->capture_nv16_stride[j] &&
            ((uint64_t)c[0x430 / 4] << 4) == s->capture_nv16_y[j] &&
            ((uint64_t)c[0x434 / 4] << 4) == s->capture_nv16_uv[j]) { return j; }
    }
    return -1;
}

static bool get_capture_nv16_model(Object *obj, Error **errp)
{ return NIKON_Z9_LAB(obj)->capture_nv16_model; }

static void set_capture_nv16_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->image_ram.ram || s->image_ram.rom_device) {
        error_setg(errp, "capture-nv16-pipeline-model is immutable after realization"); return;
    }
    s->capture_nv16_model = value;
}

static char *get_capture_nv16_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    GString *out = g_string_new(NULL);
    g_string_append_printf(out, "{\"enabled\":%s,\"requested\":%s,\"failed\":%s,"
        "\"requests\":%" PRIu64 ",\"jobs\":%" PRIu64 ",\"bytes\":%" PRIu64 ","
        "\"input_bytes\":%" PRIu64 ",\"cancels\":%" PRIu64 ",\"consumed151job\":%" PRIu64 ","
        "\"source_pending\":%u,\"receiver_pending\":%u,\"input_pending\":%u,\"outputs\":[",
        s->capture_nv16_model ? "true" : "false", s->capture_nv16_requested ? "true" : "false",
        s->capture_nv16_failed ? "true" : "false", s->capture_nv16_requests, s->capture_nv16_jobs,
        s->capture_nv16_bytes, s->capture_nv16_input_bytes, s->capture_nv16_cancels,
        s->capture_nv16_consumed151, s->engine1518[0].pending, s->engine1542_pending[11],
        s->engine1542_pending[1]);
    for (unsigned j = 0; j < 3; j++) {
        g_string_append_printf(out, "%s{\"y\":%" PRIu64 ",\"uv\":%" PRIu64 ","
            "\"width\":%u,\"height\":%u,\"stride\":%u,\"jpeg_consumed_job\":%" PRIu64 "}",
            j ? "," : "", s->capture_nv16_y[j], s->capture_nv16_uv[j],
            s->capture_nv16_w[j], s->capture_nv16_h[j], s->capture_nv16_stride[j], s->capture_nv16_jpeg_consumed[j]);
    }
    g_string_append(out, "],\"physical_algorithm_verified\":false,\"physical_stream_packing_verified\":false,"
        "\"native_file_saved\":false,\"scope\":\"owned151 NV16 RAM through semantic internal stream to three latched real outputs; functional fixed-point nearest sampling, no physical ISP/packing/file proof\"}");
    return g_string_free(out, false);
}
