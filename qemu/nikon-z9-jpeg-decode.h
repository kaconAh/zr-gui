/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Functional JPEG DECODE mode of the 15e2 codec banks (ZR C2.00 playback).
 *
 * Playback (driver 0x40e0d848 setup, 0x40e0d9ac start, ISR 0x40e0caf8)
 * programs a bank with +0=0x39 (bit3 = decode; low bits = expected output
 * format 1 NV16 / 2 NV12), input JPEG at +440<<4 (limit +458*512, 0 = none),
 * output Y/C at +430<<4 / +434<<4, then +4|=1 and +404|=0x4000.
 * Functional handshake (derived from the ISR, not from hardware traces):
 *   header  : pending bit27|bit25, core bit3; +1c width, +18/+3c height,
 *             +0 low bits = JPEG sampling format. The ISR programs strides
 *             +410/+414, x/y +418/+41c, width +420 and sets +400|=0x4000.
 *   decode  : libjpeg-turbo decodes the stream, writes full-range NV16/NV12
 *             to Y/C; pending bit27|bit15|bit14, core bit31 (ISR flags
 *             1|0x20000|0x40000 = 0x60001 = done).
 *   failure : pending bit27, core bit30 (ISR error path, "Cannot display").
 * IRQ for a decode bank: (pending & +484) or (pending bit27 and core & +28).
 * The firmware never wrote decode values before this model existed (every
 * such write was an unknown access), so encoding behaviour is unchanged.
 * Property engine15e2-decode-model (default on, settable at run time). */
#ifndef NIKON_Z9_JPEG_DECODE_H
#define NIKON_Z9_JPEG_DECODE_H

#define JDEC_MAX_INPUT (8u * 1024u * 1024u)

static void jdec_error_exit(j_common_ptr codec)
{
    WonderLanternJPEGError *error = (WonderLanternJPEGError *)codec->err;
    longjmp(error->jump, 1);
}

static void jdec_irq_update(NikonZ9State *s, unsigned b)
{
    Ex7JPEGPort *port = &s->jpeg_ports[b];
    const uint32_t *c = s->engine15e2_config[b];
    if (port->irq) {
        qemu_set_irq(port->irq, (port->pending & c[0x484 / 4]) ||
                     ((port->pending & 0x08000000) && (port->core & c[0x28 / 4])));
    }
}

/* Read the bounded input stream; returns a g_malloc buffer or NULL. */
static uint8_t *jdec_input(NikonZ9State *s, unsigned b, size_t *bytes)
{
    const uint32_t *c = s->engine15e2_config[b];
    uint64_t in = (uint64_t)c[0x440 / 4] << 4;
    size_t limit = c[0x458 / 4] ? (size_t)c[0x458 / 4] * 512 : JDEC_MAX_INPUT;
    if (limit > JDEC_MAX_INPUT) {
        limit = JDEC_MAX_INPUT;
    }
    while (limit >= 1024 && !dma_ram_range(s, in, limit)) {
        limit /= 2;
    }
    if (limit < 1024) {
        return NULL;
    }
    uint8_t *buf = g_malloc(limit);
    if (address_space_read(&address_space_memory, in, MEMTXATTRS_UNSPECIFIED, buf, limit) != MEMTX_OK) {
        g_free(buf);
        return NULL;
    }
    *bytes = limit;
    return buf;
}

static void jdec_fail(NikonZ9State *s, unsigned b, const char *why)
{
    Ex7JPEGPort *port = &s->jpeg_ports[b];
    s->jdec[b].stage = 0;
    s->jdec[b].errors++;
    port->pending |= 0x08000000;
    port->core |= 0x40000000;
    fprintf(stderr, "Z9_15E2_DECODE_FAIL bank=%u reason=%s in=%" PRIx64 "\n", b, why,
            (uint64_t)s->engine15e2_config[b][0x440 / 4] << 4);
    jdec_irq_update(s, b);
}

/* Header stage: geometry and sampling only. */
static void jdec_header(NikonZ9State *s, unsigned b)
{
    size_t bytes = 0;
    g_autofree uint8_t *buf = jdec_input(s, b, &bytes);
    if (!buf) {
        jdec_fail(s, b, "input");
        return;
    }
    struct jpeg_decompress_struct d;
    WonderLanternJPEGError err;
    memset(&d, 0, sizeof(d));
    d.err = jpeg_std_error(&err.api);
    err.api.error_exit = jdec_error_exit;
    if (setjmp(err.jump)) {
        jpeg_destroy_decompress(&d);
        jdec_fail(s, b, "header");
        return;
    }
    jpeg_create_decompress(&d);
    jpeg_mem_src(&d, buf, bytes);
    jpeg_read_header(&d, TRUE);
    unsigned w = d.image_width, h = d.image_height;
    unsigned fmt = 1;
    if (d.num_components == 3 && d.comp_info[0].v_samp_factor == 2) {
        fmt = 2;
    }
    jpeg_destroy_decompress(&d);
    if (!w || !h || w > 16384 || h > 16384) {
        jdec_fail(s, b, "geometry");
        return;
    }
    uint32_t *c = s->engine15e2_config[b];
    c[0] = (c[0] & ~7u) | fmt;
    c[0x1c / 4] = w;
    c[0x18 / 4] = h;
    c[0x3c / 4] = h;
    s->jdec[b].width = w;
    s->jdec[b].height = h;
    s->jdec[b].stage = 1;
    Ex7JPEGPort *port = &s->jpeg_ports[b];
    port->pending |= 0x0a000000;
    port->core |= 0x8;
    fprintf(stderr, "Z9_15E2_DECODE_HEADER bank=%u %ux%u format=%u\n", b, w, h, fmt);
    jdec_irq_update(s, b);
}

static void jdec_decode(NikonZ9State *s, unsigned b)
{
    const uint32_t *c = s->engine15e2_config[b];
    size_t bytes = 0;
    g_autofree uint8_t *buf = jdec_input(s, b, &bytes);
    if (!buf) {
        jdec_fail(s, b, "input");
        return;
    }
    unsigned fmt = c[0] & 7;
    uint64_t y = (uint64_t)c[0x430 / 4] << 4, uv = (uint64_t)c[0x434 / 4] << 4;
    unsigned ys = c[0x410 / 4], cs = c[0x414 / 4];
    /* ISR 0x40e0cd48: +418/+41c output width/height (descriptor +10/+12),
     * +420 JPEG width, +424/+428 descriptor +14/+16 (taken as x/y offset). */
    unsigned limw = c[0x418 / 4], limh = c[0x41c / 4];
    unsigned x0 = c[0x424 / 4], y0 = c[0x428 / 4];
    struct jpeg_decompress_struct d;
    WonderLanternJPEGError err;
    uint8_t *volatile row = NULL, *volatile yrow = NULL, *volatile crow = NULL;
    memset(&d, 0, sizeof(d));
    d.err = jpeg_std_error(&err.api);
    err.api.error_exit = jdec_error_exit;
    if (setjmp(err.jump)) {
        jpeg_destroy_decompress(&d);
        g_free(row); g_free(yrow); g_free(crow);
        jdec_fail(s, b, "decode");
        return;
    }
    jpeg_create_decompress(&d);
    jpeg_mem_src(&d, buf, bytes);
    jpeg_read_header(&d, TRUE);
    d.out_color_space = JCS_YCbCr;
    jpeg_start_decompress(&d);
    unsigned w = d.output_width, h = d.output_height;
    if (!ys) {
        ys = (w + 15) & ~15u;
    }
    if (!cs) {
        cs = ys;
    }
    unsigned ow = MIN(w, ys > x0 ? ys - x0 : 0);
    if (limw) {
        ow = MIN(ow, limw);
    }
    ow &= ~1u;
    unsigned oh = limh ? MIN(h, limh) : h;
    unsigned ch = fmt == 2 ? (oh + 1) / 2 : oh;
    if (!ow || (fmt != 1 && fmt != 2) || d.output_components != 3 ||
        !dma_ram_range(s, y, (uint64_t)ys * (y0 + oh)) ||
        !dma_ram_range(s, uv, (uint64_t)cs * ((fmt == 2 ? y0 / 2 : y0) + ch))) {
        jpeg_destroy_decompress(&d);
        fprintf(stderr, "Z9_15E2_DECODE_OUTPUT bank=%u fmt=%u y=%" PRIx64 " uv=%" PRIx64
                " stride=%u/%u at=%u,%u size=%ux%u limit=%ux%u comps=%d\n", b, fmt, y, uv, ys, cs, x0, y0,
                w, h, limw, limh, d.output_components);
        jdec_fail(s, b, "output");
        return;
    }
    row = g_malloc((size_t)w * 3);
    yrow = g_malloc(ow);
    crow = g_malloc(ow);
    while (d.output_scanline < h) {
        unsigned line = d.output_scanline;
        JSAMPROW rp = row;
        jpeg_read_scanlines(&d, &rp, 1);
        if (line >= oh) {
            continue;
        }
        for (unsigned x = 0; x < ow; x += 2) {
            yrow[x] = row[x * 3];
            yrow[x + 1] = row[x * 3 + 3];
            crow[x] = (row[x * 3 + 1] + row[x * 3 + 4] + 1) / 2;
            crow[x + 1] = (row[x * 3 + 2] + row[x * 3 + 5] + 1) / 2;
        }
        address_space_write(&address_space_memory, y + (uint64_t)(y0 + line) * ys + x0,
                            MEMTXATTRS_UNSPECIFIED, yrow, ow);
        if (fmt == 1 || !(line & 1)) {
            unsigned cline = fmt == 2 ? (y0 + line) / 2 : y0 + line;
            address_space_write(&address_space_memory, uv + (uint64_t)cline * cs + x0,
                                MEMTXATTRS_UNSPECIFIED, crow, ow);
        }
    }
    jpeg_finish_decompress(&d);
    jpeg_destroy_decompress(&d);
    g_free(row); g_free(yrow); g_free(crow);
    s->jdec[b].stage = 2;
    s->jdec[b].jobs++;
    Ex7JPEGPort *port = &s->jpeg_ports[b];
    port->height = h;
    port->bytes = bytes;
    port->pending |= 0x0800c000;
    port->core |= 0x80000000;
    fprintf(stderr, "Z9_15E2_DECODE bank=%u %ux%u format=%u y=%" PRIx64 " uv=%" PRIx64
            " stride=%u/%u at=%u,%u; functional libjpeg decode\n", b, ow, oh, fmt, y, uv, ys, cs, x0, y0);
    jdec_irq_update(s, b);
}

static bool jdec_owns(NikonZ9State *s, unsigned b)
{
    return !s->engine15e2_decode_disabled && s->engine15e2_jpeg_model &&
           (!b || s->engine15e2_alternate_bank_model) && s->jdec[b].active;
}

static bool engine15e2_decode_write(NikonZ9State *s, unsigned b, unsigned off,
                                    uint64_t value, unsigned size)
{
    if (s->engine15e2_decode_disabled || !s->engine15e2_jpeg_model ||
        (b && !s->engine15e2_alternate_bank_model) || size != 4 || (off & 3)) {
        return false;
    }
    uint32_t *c = s->engine15e2_config[b];
    Ex7JPEGPort *port = &s->jpeg_ports[b];
    if (off == 0) {
        if (!(value & 8)) {
            if (s->jdec[b].active) {
                s->jdec[b].active = false;
                port->pending = port->core = 0;
                jdec_irq_update(s, b);
            }
            return false;   /* encoder program: existing model */
        }
        if (s->engine15e2_jpeg_requested && s->engine15e2_active_bank == b) {
            return false;   /* encoder job still owns the bank */
        }
        s->jdec[b].active = true;
        s->jdec[b].stage = 0;
        s->jdec[b].started = false;
        c[0] = value & 0xff;
        return true;
    }
    if (!s->jdec[b].active) {
        return false;
    }
    uint32_t old = c[off / 4];
    switch (off) {
    case 4:
        if (value & 0x80000000) {
            s->jdec[b].started = false;
            s->jdec[b].stage = 0;
            c[1] = 0;
            jdec_irq_update(s, b);
        } else if (value & 1) {
            s->jdec[b].started = true;
            c[1] = 1;
        }
        return true;
    case 0x480:
        port->pending &= ~(uint32_t)value;
        jdec_irq_update(s, b);
        return true;
    case 0x2c:
        port->core &= (uint32_t)value;
        jdec_irq_update(s, b);
        return true;
    case 0x404:
        c[off / 4] = value;
        if ((value & 0x4000) && !(old & 0x4000) && s->jdec[b].started && s->jdec[b].stage == 0) {
            jdec_header(s, b);
        }
        return true;
    case 0x400:
        c[off / 4] = value;
        if ((value & 0x4000) && !(old & 0x4000) && s->jdec[b].started) {
            if (s->jdec[b].stage == 0) {
                jdec_header(s, b);
            } else if (s->jdec[b].stage == 1) {
                jdec_decode(s, b);
            }
        }
        return true;
    case 0x484:
        c[off / 4] = value;
        jdec_irq_update(s, b);
        return true;
    default:
        if (off < 0x500) {
            c[off / 4] = value;
            return true;
        }
        return false;
    }
}

static bool engine15e2_decode_read(NikonZ9State *s, unsigned b, unsigned off,
                                   unsigned size, uint64_t *value)
{
    if (!jdec_owns(s, b) || size != 4 || (off & 3) || off >= 0x500) {
        return false;
    }
    Ex7JPEGPort *port = &s->jpeg_ports[b];
    switch (off) {
    case 0x480: *value = port->pending; break;
    case 0x2c: *value = port->core; break;
    case 0x470: *value = port->height; break;
    case 0x20: *value = port->bytes; break;
    case 0x488: case 0x474: case 0x30: case 0x34: case 0x38: *value = 0; break;
    default: *value = s->engine15e2_config[b][off / 4]; break;
    }
    return true;
}

#endif
