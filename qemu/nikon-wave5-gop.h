/* SPDX-License-Identifier: GPL-2.0-or-later
 * H.264 encoder for a requested reordered GOP "P(n) B(1) .. B(n-1)", as the
 * camera programs it through CUSTOM_GOP (n = 3 for its proxies up to 60p).
 *
 * Order in files of the real camera, e.g. n = 3, intra period 24, in sources:
 *     I2 B0 B1  P5 B3 B4 ... P23 B21 B22 | I26 B24 B25  P29 B27 B28 ...
 * Every period starts with an IDR picture (POC 0) at the ANCHOR position of its
 * first group. The B pictures of that group are displayed before it (POC < 0)
 * and can only refer to it. All B pictures are non-reference pictures.
 *
 * x264 has no mode for those leading B pictures and delays the IDR picture, so
 * a second encoder makes the start of a period: the IDR picture, a duplicate of
 * it that is not returned and between them the leading B pictures. The duplicate
 * has to look exactly like the decoded IDR picture. Its source is therefore the
 * reconstruction of that picture (from a third encoder without delay), not the
 * camera picture: against the lossy IDR picture a shifted block or an intra
 * block can be better than none, for example in a vertical ramp. The pixels are
 * compared; should they ever differ, the leading pictures become B pictures
 * that repeat the IDR picture. In the period both lists hold the IDR picture alone, so only
 * frame_num and pic_order_cnt_lsb, two fields of fixed width, change in their
 * slice headers. Without direct modes and deblocking the slice data does not
 * depend on anything else that differs. The period encoder makes the same IDR
 * picture again (same QP; equality is checked) and all later pictures.
 *
 * One call takes one source and returns one coded picture, after n - 1 calls
 * that only take a source.
 */
#ifndef NIKON_WAVE5_GOP_H
#define NIKON_WAVE5_GOP_H

#include "nikon-wave5-rate.h"

#define WL_GOP_MAX 4

typedef struct WlGopRequest {
    unsigned size;                 /* 0: low delay, coding order = display order */
    unsigned qp_i, qp_p, qp_b[WL_GOP_MAX];
} WlGopRequest;

typedef struct WlGopPicture {
    GByteArray *data;
    uint64_t pts;                  /* index of the source in submission order */
    unsigned nal_type, pic_type;   /* pic_type: 0 I, 1 P, 2 B */
} WlGopPicture;

typedef struct WlAvcGop {
    WlGopRequest gop;
    x264_param_t param;
    x264_t *encoder;               /* one per period */
    x264_t *first;                 /* IDR pictures without delay, for their reconstruction */
    uint8_t *recon;                /* I420, like a source */
    uint64_t first_pts;
    unsigned repeated;             /* leading B pictures that repeat the IDR picture */
    unsigned width, height, bpp, period, in_encoder;
    unsigned frame_num_bits, poc_bits;
    uint8_t *held[WL_GOP_MAX];     /* sources of a group that starts a period */
    uint64_t held_pts[WL_GOP_MAX];
    unsigned held_count, key_qp;
    uint64_t sources, returned;
    GByteArray *idr;               /* made for this period, not yet seen from its encoder */
    GQueue ready;                  /* WlGopPicture, coding order */
    WlRate *rate;                  /* NULL: the QPs of the request */
    struct { unsigned type, qp; WlRateActivity activity; } plan[16]; /* by source & 15 */
    const char *error;
} WlAvcGop;

/* Tests only: use the fallback of a period start always. */
static bool wl_gop_force_repeat;

/* Decode W5 CUSTOM_GOP registers. Returns false for a GOP this file cannot code. */
static bool wl_gop_parse(unsigned count, const uint32_t *pictures, unsigned intra_qp, WlGopRequest *gop)
{
    memset(gop, 0, sizeof(*gop));
    if (count < 1 || count > 8) { return false; }
    bool forward = true;
    for (unsigned n = 0; n < count; n++) {
        forward &= (pictures[n] & 3) != 2 && ((pictures[n] >> 2) & 15) == n + 1;
    }
    if (forward) { return true; }
    if (count > WL_GOP_MAX || (pictures[0] & 3) != 1 || ((pictures[0] >> 2) & 15) != count) { return false; }
    for (unsigned n = 1; n < count; n++) {
        if ((pictures[n] & 3) != 2 || ((pictures[n] >> 2) & 15) != n ||
            ((pictures[n] >> 14) & 31) != 0 || ((pictures[n] >> 19) & 31) != count) { return false; }
        gop->qp_b[n - 1] = (pictures[n] >> 6) & 63;
    }
    gop->qp_i = intra_qp & 63; gop->qp_p = (pictures[0] >> 6) & 63;
    gop->size = count;
    return true;
}

static void wl_gop_picture_free(WlGopPicture *p)
{
    if (p) { g_byte_array_free(p->data, TRUE); g_free(p); }
}

static void wl_gop_close(WlAvcGop *g)
{
    if (!g) { return; }
    if (g->encoder) { x264_encoder_close(g->encoder); }
    if (g->first) { x264_encoder_close(g->first); }
    g_free(g->recon); wl_rate_free(g->rate);
    if (g->idr) { g_byte_array_free(g->idr, TRUE); }
    for (unsigned n = 0; n < WL_GOP_MAX; n++) { g_free(g->held[n]); }
    WlGopPicture *p;
    while ((p = g_queue_pop_head(&g->ready))) { wl_gop_picture_free(p); }
    g_free(g);
}

typedef struct WlBits { const uint8_t *data; size_t bits, at; bool bad; } WlBits;

static unsigned wl_bits(WlBits *b, unsigned count)
{
    unsigned v = 0;
    while (count--) {
        if (b->at >= b->bits) { b->bad = true; return 0; }
        v = v << 1 | (b->data[b->at / 8] >> (7 - b->at % 8) & 1); b->at++;
    }
    return v;
}

static unsigned wl_bits_ue(WlBits *b)
{
    unsigned zeros = 0;
    while (!b->bad && !wl_bits(b, 1)) { if (++zeros > 31) { b->bad = true; } }
    return b->bad ? 0 : (1U << zeros) - 1 + wl_bits(b, zeros);
}

static void wl_bits_set(uint8_t *data, size_t at, unsigned count, unsigned value)
{
    while (count--) {
        uint8_t mask = 0x80 >> (at % 8);
        data[at / 8] = (value >> count & 1) ? data[at / 8] | mask : data[at / 8] & ~mask;
        at++;
    }
}

/* NAL payload without the start code -> RBSP. */
static GByteArray *wl_rbsp(const uint8_t *data, size_t size)
{
    GByteArray *out = g_byte_array_sized_new(size);
    for (size_t n = 0, zeros = 0; n < size; n++) {
        if (zeros >= 2 && data[n] == 3) { zeros = 0; continue; }
        zeros = data[n] ? 0 : zeros + 1;
        g_byte_array_append(out, data + n, 1);
    }
    return out;
}

static void wl_append_nal(GByteArray *out, const uint8_t *rbsp, size_t size)
{
    static const uint8_t start[] = {0, 0, 0, 1}, escape = 3;
    g_byte_array_append(out, start, sizeof(start));
    for (size_t n = 0, zeros = 0; n < size; n++) {
        if (zeros >= 2 && rbsp[n] <= 3) { g_byte_array_append(out, &escape, 1); zeros = 0; }
        zeros = rbsp[n] ? 0 : zeros + 1;
        g_byte_array_append(out, rbsp + n, 1);
    }
}

static size_t wl_start_code(const x264_nal_t *nal)
{
    const uint8_t *p = nal->p_payload;
    return nal->i_payload > 4 && !p[0] && !p[1] && !p[2] && p[3] == 1 ? 4 :
           nal->i_payload > 3 && !p[0] && !p[1] && p[2] == 1 ? 3 : 0;
}

static void wl_gop_append(GByteArray *out, const x264_nal_t *nal)
{
    static const uint8_t start[] = {0, 0, 0, 1};
    size_t skip = wl_start_code(nal);
    g_byte_array_append(out, start, sizeof(start));
    g_byte_array_append(out, nal->p_payload + skip, nal->i_payload - skip);
}

static bool wl_gop_read_sps(WlAvcGop *g, x264_t *encoder)
{
    x264_nal_t *nals; int count;
    if (x264_encoder_headers(encoder, &nals, &count) < 0) { return false; }
    for (int n = 0; n < count; n++) {
        if (nals[n].i_type != NAL_SPS) { continue; }
        size_t skip = wl_start_code(&nals[n]);
        GByteArray *sps = wl_rbsp(nals[n].p_payload + skip, nals[n].i_payload - skip);
        WlBits b = {sps->data, (size_t)sps->len * 8, 8, false};
        unsigned profile = wl_bits(&b, 8);
        wl_bits(&b, 16); wl_bits_ue(&b);
        bool ok = true;
        if (profile == 100 || profile == 110 || profile == 122 || profile == 244) {
            ok = wl_bits_ue(&b) == 1; wl_bits_ue(&b); wl_bits_ue(&b); wl_bits(&b, 1);
            ok &= !wl_bits(&b, 1); /* no scaling matrix */
        }
        g->frame_num_bits = wl_bits_ue(&b) + 4;
        ok &= wl_bits_ue(&b) == 0; /* POC type with explicit order */
        g->poc_bits = wl_bits_ue(&b) + 4;
        ok &= !b.bad;
        g_byte_array_free(sps, TRUE);
        return ok;
    }
    return false;
}

static WlAvcGop *wl_gop_open(const x264_param_t *base, unsigned period, const WlGopRequest *gop)
{
    /* x264 has no B pictures at QP 0 (lossless). */
    if (gop->size < 2 || gop->size > WL_GOP_MAX || period % gop->size || !gop->qp_i || !gop->qp_p ||
        (base->rc.i_rc_method == X264_RC_CQP && !base->rc.i_qp_constant)) { return NULL; }
    WlAvcGop *g = g_new0(WlAvcGop, 1);
    g->gop = *gop; g->period = period;
    g->param = *base; g->param.opaque = NULL;
    x264_param_t *p = &g->param;
    g->width = p->i_width; g->height = p->i_height; g->bpp = p->i_bitdepth > 8 ? 2 : 1;
    /* Every picture brings its QP. With CQP x264 would clip it to 3 steps around the constant. */
    p->rc.i_rc_method = X264_RC_CRF; p->rc.f_rf_constant = g->gop.qp_p; p->rc.i_qp_min = 0; p->rc.i_qp_max = 51;
    /* x264 then waits for the anchor before it decides a group. */
    p->i_bframe = gop->size - 1; p->i_bframe_adaptive = X264_B_ADAPT_NONE; p->i_bframe_pyramid = 0;
    p->i_keyint_max = X264_KEYINT_MAX_INFINITE; p->i_scenecut_threshold = 0; p->b_open_gop = 0;
    p->i_frame_reference = 1; p->b_deblocking_filter = 0; p->b_cpu_independent = 1;
    p->rc.i_aq_mode = 0; p->rc.b_mb_tree = 0; p->rc.i_lookahead = 0; p->i_sync_lookahead = 0;
    p->analyse.i_weighted_pred = 0; p->analyse.b_weighted_bipred = 0;
    p->b_sliced_threads = 1;
    x264_t *probe = x264_encoder_open(p);
    bool ok = probe && wl_gop_read_sps(g, probe);
    if (probe) { x264_encoder_close(probe); }
    if (ok) {
        x264_param_t first = g->param;
        first.i_bframe = 0; first.b_full_recon = 1;
        g->first = x264_encoder_open(&first);
        g->recon = g_malloc((size_t)g->width * g->height * g->bpp * 3 / 2);
    }
    if (!ok || !g->first) { wl_gop_close(g); return NULL; }
    return g;
}

/* One x264 call. planes == NULL: no new source. Returns the number of NAL units, 0 = nothing yet. */
static int wl_gop_x264(WlAvcGop *g, x264_t *encoder, uint8_t *const planes[3], uint64_t pts, int type,
                       unsigned qp, x264_nal_t **nals, x264_picture_t *result)
{
    x264_picture_t input; int count = 0;
    x264_picture_init(result);
    if (planes) {
        x264_picture_init(&input);
        input.img.i_csp = g->param.i_csp; input.img.i_plane = 3;
        for (unsigned n = 0; n < 3; n++) {
            input.img.plane[n] = planes[n];
            input.img.i_stride[n] = (n ? g->width / 2 : g->width) * g->bpp;
        }
        input.i_pts = (int64_t)pts; input.i_type = type; input.i_qpplus1 = (int)qp + 1;
    }
    int bytes = x264_encoder_encode(encoder, nals, &count, planes ? &input : NULL, result);
    return bytes < 0 ? -1 : bytes ? count : 0;
}

/* QP of a source, 0 I, 1 P, 2 B. position: of a B picture in its group. */
static unsigned wl_gop_qp(WlAvcGop *g, const uint8_t *luma, uint64_t pts, unsigned type, unsigned position, bool group)
{
    unsigned qp = type == 2 ? g->gop.qp_b[position] : type ? g->gop.qp_p : g->gop.qp_i;
    if (!g->rate) { return qp; }
    unsigned n = pts & 15;
    g->plan[n].type = type;
    g->plan[n].activity = wl_rate_activity(g->rate, luma, g->width * g->bpp, type != 2);
    return g->plan[n].qp = wl_rate_qp(g->rate, type, g->plan[n].activity, group);
}

static void wl_gop_sized(WlAvcGop *g, uint64_t pts, size_t bytes)
{
    unsigned n = pts & 15;
    if (g->rate) { wl_rate_done(g->rate, g->plan[n].type, g->plan[n].qp, g->plan[n].activity, bytes); }
}

static WlGopPicture *wl_gop_coded(const x264_nal_t *nals, int count, const x264_picture_t *result)
{
    WlGopPicture *out = g_new0(WlGopPicture, 1);
    out->data = g_byte_array_new(); out->pts = (uint64_t)result->i_pts;
    out->pic_type = IS_X264_TYPE_I(result->i_type) ? 0 : IS_X264_TYPE_B(result->i_type) ? 2 : 1;
    for (int n = 0; n < count; n++) {
        wl_gop_append(out->data, &nals[n]);
        if (nals[n].i_type == NAL_SLICE || nals[n].i_type == NAL_SLICE_IDR) { out->nal_type = nals[n].i_type; }
    }
    return out;
}

static bool wl_gop_feed(WlAvcGop *g, uint8_t *const planes[3], uint64_t pts, int type, unsigned qp)
{
    x264_nal_t *nals; x264_picture_t result;
    int count = wl_gop_x264(g, g->encoder, planes, pts, type, qp, &nals, &result);
    if (count < 0) { g->error = "x264 failed"; return false; }
    if (planes) { g->in_encoder++; }
    if (!count) { return true; }
    g->in_encoder--;
    WlGopPicture *out = wl_gop_coded(nals, count, &result);
    if (g->idr) { /* already returned */
        bool same = out->data->len == g->idr->len && !memcmp(out->data->data, g->idr->data, g->idr->len);
        g_byte_array_free(g->idr, TRUE); g->idr = NULL;
        wl_gop_picture_free(out);
        if (!same) { g->error = "IDR pictures differ"; }
        return same;
    }
    wl_gop_sized(g, out->pts, out->data->len);
    g_queue_push_tail(&g->ready, out);
    return true;
}

static void wl_gop_planes(const WlAvcGop *g, uint8_t *data, uint8_t *planes[3])
{
    size_t luma = (size_t)g->width * g->height * g->bpp;
    planes[0] = data; planes[1] = data + luma; planes[2] = data + luma * 5 / 4;
}

/* frame_num and POC of a non-reference picture right after the IDR, shown `before` pictures before it. */
static bool wl_gop_move_slice(const WlAvcGop *g, const x264_nal_t *nal, unsigned before, GByteArray *out)
{
    size_t skip = wl_start_code(nal);
    GByteArray *rbsp = wl_rbsp(nal->p_payload + skip, nal->i_payload - skip);
    WlBits b = {rbsp->data, (size_t)rbsp->len * 8, 8, false};
    wl_bits_ue(&b); wl_bits_ue(&b); wl_bits_ue(&b); /* first_mb, slice_type, pps */
    bool ok = !b.bad && !(rbsp->data[0] >> 5 & 3) && b.at + g->frame_num_bits + g->poc_bits < b.bits;
    if (ok) {
        wl_bits_set(rbsp->data, b.at, g->frame_num_bits, 1);
        wl_bits_set(rbsp->data, b.at + g->frame_num_bits, g->poc_bits, (1U << g->poc_bits) - 2 * before); /* fields */
        wl_append_nal(out, rbsp->data, rbsp->len);
    }
    g_byte_array_free(rbsp, TRUE);
    return ok;
}

/* The reconstruction in an x264 result as I420 (x264 keeps chroma interleaved).
 * compare: do not store, only tell whether it equals `data`. */
static bool wl_gop_reconstruction(const WlAvcGop *g, const x264_image_t *img, uint8_t *data, bool compare)
{
    unsigned size = g->bpp, half = g->width / 2;
    if ((img->i_csp & X264_CSP_MASK) != X264_CSP_NV12 || img->i_plane != 2) { return false; }
    uint8_t *to[3]; wl_gop_planes(g, data, to);
    for (unsigned y = 0; y < g->height; y++) {
        const uint8_t *from = img->plane[0] + (ptrdiff_t)y * img->i_stride[0];
        uint8_t *row = to[0] + (size_t)y * g->width * size;
        if (!compare) { memcpy(row, from, (size_t)g->width * size); }
        else if (memcmp(row, from, (size_t)g->width * size)) { return false; }
    }
    g_autofree uint8_t *line = g_malloc((size_t)g->width * size);
    for (unsigned y = 0; y < g->height / 2; y++) {
        const uint8_t *from = img->plane[1] + (ptrdiff_t)y * img->i_stride[1];
        for (unsigned x = 0; x < half; x++) {
            for (unsigned b = 0; b < size; b++) {
                line[x * size + b] = from[2 * x * size + b];
                line[(half + x) * size + b] = from[(2 * x + 1) * size + b];
            }
        }
        for (unsigned p = 0; p < 2; p++) {
            uint8_t *row = to[1 + p] + (size_t)y * half * size;
            if (!compare) { memcpy(row, line + p * half * size, (size_t)half * size); }
            else if (memcmp(row, line + p * half * size, (size_t)half * size)) { return false; }
        }
    }
    return true;
}

/* A B slice of skipped macroblocks only. With one reference picture and no
 * coded neighbour, spatial direct prediction is a copy of that picture. The
 * header is the one of a coded slice up to pic_order_cnt_lsb. */
static bool wl_gop_repeat_slice(const WlAvcGop *g, const x264_nal_t *nal, unsigned before, GByteArray *out)
{
    size_t skip = wl_start_code(nal);
    GByteArray *rbsp = wl_rbsp(nal->p_payload + skip, nal->i_payload - skip);
    WlBits b = {rbsp->data, (size_t)rbsp->len * 8, 8, false};
    wl_bits_ue(&b); wl_bits_ue(&b); wl_bits_ue(&b);
    unsigned at = b.at, blocks = nal->i_last_mb - nal->i_first_mb + 1, zeros = 0;
    bool ok = !b.bad && !(rbsp->data[0] >> 5 & 3) && !g->param.b_cabac && !g->param.b_interlaced && nal->i_first_mb >= 0;
    if (ok) {
        uint8_t bits[64] = {0};
        memcpy(bits, rbsp->data, (at + 7) / 8);
        wl_bits_set(bits, at, g->frame_num_bits, 1); at += g->frame_num_bits;
        wl_bits_set(bits, at, g->poc_bits, (1U << g->poc_bits) - 2 * before); at += g->poc_bits;
        /* direct_spatial_mv_pred 1, override 1 with one picture in each list (1, 1),
         * no reordering 0, 0, slice_qp_delta 0 (1), deblocking off (010) */
        wl_bits_set(bits, at, 10, 0x3ca); at += 10;
        for (zeros = 0; (blocks + 1) >> (zeros + 1); zeros++) { } /* mb_skip_run */
        wl_bits_set(bits, at, zeros, 0); at += zeros;
        wl_bits_set(bits, at, zeros + 1, blocks + 1); at += zeros + 1;
        wl_bits_set(bits, at, 1, 1); at++;
        while (at % 8) { wl_bits_set(bits, at, 1, 0); at++; }
        wl_append_nal(out, bits, at / 8);
    }
    g_byte_array_free(rbsp, TRUE);
    return ok;
}

/* The IDR picture held[leading] and the B pictures shown before it. */
static bool wl_gop_start_pictures(WlAvcGop *g, unsigned leading)
{
    x264_param_t p = g->param;
    p.analyse.i_direct_mv_pred = X264_DIRECT_PRED_NONE;
    p.b_full_recon = 1;
    x264_t *encoder = x264_encoder_open(&p);
    if (!encoder) { g->error = "period start encoder"; return false; }
    unsigned feeds = leading ? leading + 2 : 1, made = 0;
    bool same = false;
    g->key_qp = wl_gop_qp(g, g->held[leading], g->held_pts[leading], 0, 0, true);
    if (leading) {
        uint8_t *planes[3]; x264_nal_t *nals; x264_picture_t result;
        wl_gop_planes(g, g->held[leading], planes);
        int count = wl_gop_x264(g, g->first, planes, g->first_pts++, X264_TYPE_IDR, g->key_qp, &nals, &result);
        if (count <= 0) { g->error = "IDR picture"; }
        size_t bytes = 0;
        for (int n = 0; n < count; n++) { bytes += nals[n].i_payload; }
        /* Known before the leading pictures need a QP. */
        wl_gop_sized(g, g->held_pts[leading], bytes);
        same = count > 0 && wl_gop_reconstruction(g, &result.img, g->recon, false);
    }
    for (unsigned step = 0; !g->error && made < leading + 1 && step < 2 * feeds + 2; step++) {
        uint8_t *planes[3]; x264_nal_t *nals; x264_picture_t result;
        bool feed = step < feeds, anchor = step == 0 || step == leading + 1;
        int type = !step ? X264_TYPE_IDR : anchor ? X264_TYPE_P : X264_TYPE_B;
        unsigned qp = !step ? g->key_qp : anchor ? 51 :
            feed ? wl_gop_qp(g, g->held[step - 1], g->held_pts[step - 1], 2, step - 1, false) : 0;
        if (feed) { wl_gop_planes(g, step && anchor && same ? g->recon : g->held[anchor ? leading : step - 1], planes); }
        int count = wl_gop_x264(g, encoder, feed ? planes : NULL, step, type, qp, &nals, &result);
        if (count < 0) { g->error = "period start"; break; }
        if (!count) { continue; }
        if (leading && result.i_pts == leading + 1) {
            same = same && wl_gop_reconstruction(g, &result.img, g->recon, true) && !wl_gop_force_repeat;
            if (!same) { fprintf(stderr, "wave5: period start repeats the IDR picture, source=%" PRIu64 "\n", g->held_pts[0]); }
            continue;
        }
        WlGopPicture *out = wl_gop_coded(nals, count, &result);
        if (!result.i_pts) {
            if (out->nal_type != NAL_SLICE_IDR) { g->error = "no IDR picture"; }
            same = same && wl_gop_reconstruction(g, &result.img, g->recon, true);
            out->pts = g->held_pts[leading];
            g->idr = g_byte_array_new(); g_byte_array_append(g->idr, out->data->data, out->data->len);
        } else {
            unsigned index = (unsigned)result.i_pts - 1;
            if (out->pic_type != 2) { g->error = "leading picture type"; }
            g->repeated += !same;
            out->pts = g->held_pts[index];
            g_byte_array_set_size(out->data, 0);
            for (int n = 0; n < count; n++) {
                if (nals[n].i_type != NAL_SLICE) { wl_gop_append(out->data, &nals[n]); }
                else if (!(same ? wl_gop_move_slice : wl_gop_repeat_slice)(g, &nals[n], leading - index, out->data)) { g->error = "leading slice header"; }
            }
        }
        if (result.i_pts || !leading) { wl_gop_sized(g, out->pts, out->data->len); }
        g_queue_push_tail(&g->ready, out); made++;
    }
    x264_encoder_close(encoder);
    if (made != leading + 1 && !g->error) { g->error = "period start picture count"; }
    return !g->error;
}

/* Everything the period encoder still holds. A last group without its anchor
 * ends with a P picture instead. */
static bool wl_gop_drain(WlAvcGop *g)
{
    for (unsigned n = 0; g->in_encoder && n < 2 * WL_GOP_MAX; n++) {
        if (!wl_gop_feed(g, NULL, 0, 0, 0)) { return false; }
    }
    if (g->in_encoder) { g->error = "pictures left in x264"; return false; }
    return true;
}

static bool wl_gop_start_period(WlAvcGop *g)
{
    if (!g->held_count) { return true; }
    unsigned anchor = g->held_count - 1;
    if (g->encoder) {
        if (!wl_gop_drain(g)) { return false; }
        x264_encoder_close(g->encoder);
    }
    g->encoder = x264_encoder_open(&g->param);
    if (!g->encoder) { g->error = "period encoder"; return false; }
    uint8_t *planes[3]; wl_gop_planes(g, g->held[anchor], planes);
    if (!wl_gop_start_pictures(g, anchor) ||
        !wl_gop_feed(g, planes, g->held_pts[anchor], X264_TYPE_IDR, g->key_qp)) { return false; }
    for (unsigned n = 0; n < g->held_count; n++) { g_free(g->held[n]); g->held[n] = NULL; }
    g->held_count = 0;
    return true;
}

/* 1: *out is the next coded picture; 0: nothing yet, or the end after planes == NULL; -1: error. */
static int wl_gop_encode(WlAvcGop *g, uint8_t *const planes[3], const unsigned strides[3], uint64_t pts, WlGopPicture **out)
{
    *out = NULL;
    if (g->error) { return -1; }
    if (planes) {
        if (strides[0] != g->width * g->bpp || strides[1] != g->width / 2 * g->bpp || strides[2] != strides[1]) {
            g->error = "source layout"; return -1;
        }
        uint64_t place = g->period ? g->sources % g->period : g->sources;
        g->sources++;
        if (place < g->gop.size) {
            size_t luma = (size_t)g->width * g->height * g->bpp;
            uint8_t *copy = g_malloc(luma * 3 / 2), *to[3];
            wl_gop_planes(g, copy, to);
            for (unsigned n = 0; n < 3; n++) { memcpy(to[n], planes[n], n ? luma / 4 : luma); }
            g->held_pts[g->held_count] = pts; g->held[g->held_count++] = copy;
            if (g->held_count == g->gop.size && !wl_gop_start_period(g)) { return -1; }
            if (g_queue_is_empty(&g->ready) && g->in_encoder && !wl_gop_feed(g, NULL, 0, 0, 0)) { return -1; }
        } else {
            unsigned index = place % g->gop.size;
            bool anchor = index == g->gop.size - 1;
            if (!wl_gop_feed(g, planes, pts, anchor ? X264_TYPE_P : X264_TYPE_B,
                             wl_gop_qp(g, planes[0], pts, anchor ? 1 : 2, index, !index))) { return -1; }
        }
    } else if (g_queue_is_empty(&g->ready)) {
        if (g->encoder && !wl_gop_drain(g)) { return -1; }
        if (g_queue_is_empty(&g->ready) && !wl_gop_start_period(g)) { return -1; }
    }
    bool due = !planes || g->sources >= g->gop.size;
    if (!due) { return 0; }
    *out = g_queue_pop_head(&g->ready);
    if (*out) { g->returned++; return 1; }
    if (!planes && g->returned == g->sources) { return 0; }
    g->error = "coded picture missing";
    return -1;
}
#endif
