/* SPDX-License-Identifier: GPL-2.0-or-later
 * Authored functional HEVC/AVC backend. Uses installed public x265/x264 APIs
 * (and optional Apple VideoToolbox via libavcodec when ZR_WAVE5_HW=1);
 * no Nikon firmware, microcode or compression implementation is included.
 * Input planes are immutable actual DMA snapshots, never preview upshifts.
 */
#include <x265.h>
#include <x264.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include "nikon-wave5-gop.h"

static uint64_t wl_perf_wave5_encode_us;
static uint64_t wl_perf_wave5_frames;
static uint64_t wl_perf_wave5_hw_frames;

typedef struct WlHevcCodec {
    const x265_api *api;
    x265_param *param;
    x265_encoder *encoder;
    x264_param_t *avc_param;
    x264_t *avc_encoder;
    bool avc_header_aud;   /* the header answer already opened the first access unit */
    WlRate *rate;          /* low delay; a reordered GOP has its own */
    WlAvcGop *gop;         /* AVC with a reordered GOP; avc_encoder then makes the headers only */
    /* Optional VideoToolbox HW encoder (ZR_WAVE5_HW=1) */
    AVCodecContext *vt_ctx;
    AVFrame *vt_frame;
    AVPacket *vt_pkt;
    GByteArray *vt_hdr[4]; /* 1=VPS, 2=SPS, 3=PPS (with 4-byte Annex-B start code) */
    unsigned codec_mode; /* Explicit Wave5 convention: 1 HEVC, 3 AVC. */
    unsigned width, height, depth;
    uint64_t frames;
} WlHevcCodec;

static void wl_hevc_close(WlHevcCodec *codec)
{
    if (!codec) { return; }
    if (codec->vt_pkt) { av_packet_free(&codec->vt_pkt); }
    if (codec->vt_frame) { av_frame_free(&codec->vt_frame); }
    if (codec->vt_ctx) { avcodec_free_context(&codec->vt_ctx); }
    for (unsigned k = 0; k < 4; k++) {
        if (codec->vt_hdr[k]) { g_byte_array_free(codec->vt_hdr[k], TRUE); }
    }
    wl_gop_close(codec->gop); wl_rate_free(codec->rate);
    if (codec->avc_encoder) { x264_encoder_close(codec->avc_encoder); }
    if (codec->avc_param) {
        x264_param_cleanup(codec->avc_param);
        g_free(codec->avc_param);
    }
    if (codec->encoder) { codec->api->encoder_close(codec->encoder); }
    if (codec->param) { codec->api->param_free(codec->param); }
    g_free(codec);
}

static bool wl_header_nal(GByteArray *output, const uint8_t *data,
                          unsigned bytes, uint32_t *length)
{
    unsigned prefix = bytes >= 4 && !memcmp(data, "\0\0\0\1", 4) ? 4 :
                      bytes >= 3 && !memcmp(data, "\0\0\1", 3) ? 3 : 0;
    if (!prefix || bytes <= prefix) { return false; }
    /* The native header report counts NAL bytes without the start code.
     * Native consumers add exactly four bytes when walking the stream. */
    *length = bytes - prefix;
    g_byte_array_append(output, (const uint8_t *)"\0\0\0\1", 4);
    g_byte_array_append(output, data + prefix, *length);
    return true;
}

/* Split an Annex-B buffer into NAL units and store VPS/SPS/PPS into vt_hdr. */
static void wl_vt_parse_headers(WlHevcCodec *codec, const uint8_t *buf, size_t len)
{
    size_t i = 0;
    while (i + 3 < len) {
        size_t sc = 0;
        if (i + 4 <= len && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
            sc = 4;
        } else if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            sc = 3;
        } else {
            i++; continue;
        }
        size_t start = i + sc;
        size_t end = start;
        while (end + 3 <= len) {
            if ((end + 4 <= len && buf[end] == 0 && buf[end + 1] == 0 && buf[end + 2] == 0 && buf[end + 3] == 1) ||
                (buf[end] == 0 && buf[end + 1] == 0 && buf[end + 2] == 1)) {
                break;
            }
            end++;
        }
        if (end + 3 > len) { end = len; }
        if (start < end) {
            unsigned slot = 0;
            if (codec->codec_mode == 3) {
                unsigned t = buf[start] & 0x1f;
                slot = (t == 7) ? 2 : (t == 8) ? 3 : 0;
            } else {
                unsigned t = (buf[start] >> 1) & 0x3f;
                slot = (t >= 32 && t <= 34) ? (t - 31) : 0;
            }
            if (slot && !codec->vt_hdr[slot]) {
                codec->vt_hdr[slot] = g_byte_array_new();
                g_byte_array_append(codec->vt_hdr[slot], (const uint8_t *)"\0\0\0\1", 4);
                g_byte_array_append(codec->vt_hdr[slot], buf + start, end - start);
            }
        }
        i = end;
    }
}

static AVCodecContext *wl_vt_create_ctx(unsigned mode, unsigned width, unsigned height,
                                        unsigned depth, unsigned fps_n, unsigned fps_d,
                                        unsigned keyframe_period)
{
    const char *name = (mode == 3) ? "h264_videotoolbox" : "hevc_videotoolbox";
    const AVCodec *enc = avcodec_find_encoder_by_name(name);
    if (!enc) { return NULL; }
    AVCodecContext *ctx = avcodec_alloc_context3(enc);
    if (!ctx) { return NULL; }
    ctx->width = width;
    ctx->height = height;
    ctx->pix_fmt = (depth == 10) ? AV_PIX_FMT_P010LE : AV_PIX_FMT_YUV420P;
    ctx->time_base = (AVRational){(int)fps_d, (int)fps_n};
    ctx->framerate = (AVRational){(int)fps_n, (int)fps_d};
    ctx->gop_size = keyframe_period ? (int)keyframe_period : 30;
    ctx->max_b_frames = 0;
    ctx->bit_rate = (int64_t)width * height * (depth == 10 ? 3 : 2);
    if (ctx->bit_rate < 4000000) { ctx->bit_rate = 4000000; }
    if (ctx->bit_rate > 120000000) { ctx->bit_rate = 120000000; }
    av_opt_set(ctx->priv_data, "realtime", "1", 0);
    av_opt_set(ctx->priv_data, "allow_sw", "1", 0);
    av_opt_set(ctx->priv_data, "prio_speed", "1", 0);
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (mode == 1) {
        av_opt_set(ctx->priv_data, "profile", depth == 10 ? "main10" : "main", 0);
    } else {
        av_opt_set(ctx->priv_data, "profile", "high", 0);
    }
    if (avcodec_open2(ctx, enc, NULL) < 0) {
        avcodec_free_context(&ctx);
        return NULL;
    }
    return ctx;
}

static WlHevcCodec *wl_vt_open(unsigned mode, unsigned width, unsigned height, unsigned depth,
                               unsigned fps_n, unsigned fps_d, unsigned keyframe_period)
{
    /* VideoToolbox H.264 supports 8-bit; HEVC supports 8-bit and 10-bit. */
    if (mode == 3 && depth != 8) { return NULL; }
    if (width > 4096 || height > 4096) { return NULL; }
    AVCodecContext *probe = wl_vt_create_ctx(mode, width, height, depth, fps_n, fps_d, keyframe_period);
    if (!probe) { return NULL; }

    WlHevcCodec *codec = g_new0(WlHevcCodec, 1);
    codec->codec_mode = mode;
    codec->width = width; codec->height = height; codec->depth = depth;
    codec->vt_frame = av_frame_alloc();
    codec->vt_pkt = av_packet_alloc();
    if (!codec->vt_frame || !codec->vt_pkt) {
        avcodec_free_context(&probe);
        wl_hevc_close(codec);
        return NULL;
    }
    codec->vt_frame->format = probe->pix_fmt;
    codec->vt_frame->width = width;
    codec->vt_frame->height = height;
    if (av_frame_get_buffer(codec->vt_frame, 32) < 0) {
        avcodec_free_context(&probe);
        wl_hevc_close(codec);
        return NULL;
    }
    /* Encode one blank keyframe on probe context to extract exact Annex-B VPS/SPS/PPS */
    for (int p = 0; p < 3 && codec->vt_frame->data[p]; p++) {
        int rows = (p == 0) ? (int)height : (int)(height / 2);
        memset(codec->vt_frame->data[p], 0, (size_t)codec->vt_frame->linesize[p] * rows);
    }
    codec->vt_frame->pts = 0;
    codec->vt_frame->pict_type = AV_PICTURE_TYPE_I;
    /* Wave5 requires strict 1-in-1-out zero-latency encoding (no internal frame
     * queue). Probe whether VideoToolbox delivers a packet before flush; if
     * FFmpeg's videotoolboxenc buffers asynchronously (EAGAIN), fall back to
     * multi-threaded x265/x264. */
    bool sync_1to1 = false;
    if (avcodec_send_frame(probe, codec->vt_frame) == 0) {
        if (avcodec_receive_packet(probe, codec->vt_pkt) == 0) {
            sync_1to1 = true;
            wl_vt_parse_headers(codec, codec->vt_pkt->data, codec->vt_pkt->size);
            av_packet_unref(codec->vt_pkt);
        }
    }
    avcodec_free_context(&probe);

    bool have_hdr = sync_1to1 && ((mode == 3)
        ? (codec->vt_hdr[2] && codec->vt_hdr[3])
        : (codec->vt_hdr[1] && codec->vt_hdr[2] && codec->vt_hdr[3]));
    if (!have_hdr) {
        wl_hevc_close(codec);
        return NULL;
    }
    codec->vt_ctx = wl_vt_create_ctx(mode, width, height, depth, fps_n, fps_d, keyframe_period);
    if (!codec->vt_ctx) {
        wl_hevc_close(codec);
        return NULL;
    }
    fprintf(stderr, "Z9_WAVE5_HW opened %s %ux%u %ubit\n",
            mode == 3 ? "h264_videotoolbox" : "hevc_videotoolbox", width, height, depth);
    return codec;
}

/* ZR_WAVE5_THREADS, unset: preset. H.265 wavefront rows on 8 threads: 5.4K 630 -> 121 ms a picture.
 * One picture in is still one picture out, in the same order and of the same type. */
static unsigned wl_wave5_threads(unsigned preset)
{
    const char *e = getenv("ZR_WAVE5_THREADS");
    if (!e || !*e) { return MIN(preset, g_get_num_processors() / 2); }
    int n = atoi(e);
    return n > 1 ? (unsigned)MIN(n, 16) : 0;
}

static WlHevcCodec *wl_hevc_open(unsigned width, unsigned height, unsigned depth,
                               unsigned fps_n, unsigned fps_d, bool lossless,
                               const unsigned crop[4], unsigned keyframe_period, bool high_tier)
{
    if (!width || !height || (width | height) & 1 || width > 8192 || height > 8192 ||
        (depth != 8 && depth != 10) || !fps_n || !fps_d) { return NULL; }
    /* The x265 API only has a right and a bottom conformance offset. */
    if (crop[0] || crop[1] || crop[2] >= width || crop[3] >= height) { return NULL; }
    const char *hw = getenv("ZR_WAVE5_HW");
    if (hw && hw[0] == '1' && !lossless && !crop[2] && !crop[3]) {
        WlHevcCodec *vt = wl_vt_open(1, width, height, depth, fps_n, fps_d, keyframe_period);
        if (vt) { return vt; }
    }
    const x265_api *api = x265_api_get(depth);
    if (!api || api->bit_depth != depth || api->sizeof_param != sizeof(x265_param) ||
        api->sizeof_picture != sizeof(x265_picture)) { return NULL; }
    WlHevcCodec *codec = g_new0(WlHevcCodec, 1);
    codec->api = api;
    codec->param = api->param_alloc();
    if (!codec->param || api->param_default_preset(codec->param, "ultrafast", "zerolatency") < 0) {
        wl_hevc_close(codec); return NULL;
    }
    x265_param *p = codec->param;
    /* The coded size stays width x height (1088 lines for a 1080 picture); x265 takes the
     * shown size and the offsets, and pads the hidden edge by itself. */
    p->sourceWidth = width - crop[2]; p->sourceHeight = height - crop[3];
    p->confWinRightOffset = crop[2]; p->confWinBottomOffset = crop[3];
    p->internalCsp = X265_CSP_I420; p->internalBitDepth = depth;
    p->fpsNum = fps_n; p->fpsDenom = fps_d;
    p->frameNumThreads = 1;
    p->psyRd = 0;                /* about a tenth of the time, for no gain in PSNR */
    p->bframes = 0; p->lookaheadDepth = 0;
    p->bRepeatHeaders = 0; p->bAnnexB = 1;
    /* Native movie packets retain the advertised AUD length on every
     * access unit. Omitting it lets the mux overwrite VCL bytes at +7. */
    p->bEnableAccessUnitDelimiters = 1;
    if (keyframe_period) {
        p->keyframeMax = keyframe_period; p->keyframeMin = 1;
        p->scenecutThreshold = 0; p->bOpenGOP = 0;
    }
    unsigned threads = wl_wave5_threads(8);
    p->bEnableWavefront = threads > 1 ? 1 : 0;
    p->bEnablePsnr = 0; p->bEnableSsim = 0;
    p->logLevel = X265_LOG_ERROR;
    p->bLossless = lossless;
    p->bHighTier = high_tier ? 1 : 0;
    if (high_tier && !lossless) {
        bool high_fps = fps_d > 0 && fps_n > 35U * fps_d;
        if (width > 4096 || height > 2160) {
            p->levelIdc = high_fps ? 61 : 60;
        } else if (width > 1920 || height > 1088) {
            p->levelIdc = high_fps ? 52 : 51;
        } else {
            /* HEVC has no level 4.2: 4.1 ends at 133,693,440 luma samples per second. */
            p->levelIdc = (uint64_t)width * height * fps_n > 133693440ULL * fps_d ? 50 : 41;
        }
    }
    p->rc.rfConstant = 18;
    char pool_str[16];
    if (threads > 1) {
        snprintf(pool_str, sizeof(pool_str), "%u", threads);
    } else {
        strcpy(pool_str, "none");
    }
    if (api->param_parse(p, "pools", pool_str) < 0 ||
        api->param_apply_profile(p, depth == 10 ? "main10" : "main") < 0) {
        wl_hevc_close(codec); return NULL;
    }
    codec->encoder = api->encoder_open(p);
    if (!codec->encoder) { wl_hevc_close(codec); return NULL; }
    codec->width = width; codec->height = height; codec->depth = depth; codec->codec_mode = 1;
    return codec;
}

/* rate: NULL or !on = the encoders keep their fixed quality. */
static WlHevcCodec *wl_video_open_rate(unsigned mode, unsigned width, unsigned height, unsigned depth,
                                unsigned fps_n, unsigned fps_d, bool lossless,
                                const unsigned crop[4], unsigned keyframe_period, bool high_tier,
                                const WlGopRequest *gop, const WlRateRequest *rate)
{
    if (gop && gop->size && mode != 3) { return NULL; }
    if (lossless) { rate = NULL; }
    if (mode == 1) {
        WlHevcCodec *codec = wl_hevc_open(width, height, depth, fps_n, fps_d, lossless, crop, keyframe_period, high_tier);
        if (codec && !codec->vt_ctx) { codec->rate = wl_rate_new(rate, width, height, depth, fps_n, fps_d, keyframe_period, 1, .8); }
        return codec;
    }
    if (mode != 3 || !width || !height || (width | height) & 1 ||
        width > 8192 || height > 8192 || (depth != 8 && depth != 10) || !fps_n || !fps_d) {
        return NULL;
    }
    const char *hw = getenv("ZR_WAVE5_HW");
    if (hw && hw[0] == '1' && !(gop && gop->size) && !lossless && !crop[0] && !crop[1] && !crop[2] && !crop[3]) {
        WlHevcCodec *vt = wl_vt_open(3, width, height, depth, fps_n, fps_d, keyframe_period);
        if (vt) { return vt; }
    }
    WlHevcCodec *codec = g_new0(WlHevcCodec, 1);
    codec->avc_param = g_new0(x264_param_t, 1);
    x264_param_t *p = codec->avc_param;
    if (x264_param_default_preset(p, "ultrafast", "zerolatency") < 0) {
        wl_hevc_close(codec); return NULL;
    }
    p->i_width = width; p->i_height = height; p->i_bitdepth = depth;
    p->i_csp = X264_CSP_I420 | (depth > 8 ? X264_CSP_HIGH_DEPTH : 0);
    /* Keep the complete coded DMA surface. SPS cropping controls the
     * displayed rectangle, including each 4:2:0 chroma edge. */
    p->crop_rect.i_left = crop[0]; p->crop_rect.i_top = crop[1];
    p->crop_rect.i_right = crop[2]; p->crop_rect.i_bottom = crop[3];
    p->i_fps_num = fps_n; p->i_fps_den = fps_d;
    p->i_timebase_num = fps_d; p->i_timebase_den = fps_n;
    /* One slice for each thread, so none for small pictures. */
    unsigned threads = wl_wave5_threads(MIN(4, height / 270));
    p->i_threads = threads > 1 ? (int)threads : 1;
    p->i_lookahead_threads = 1;
    p->i_bframe = 0; p->rc.i_lookahead = 0; p->b_vfr_input = 0;
    p->b_repeat_headers = 0; p->b_annexb = 1; p->b_aud = 1;
    p->i_log_level = X264_LOG_ERROR;
    if (keyframe_period) {
        p->i_keyint_max = keyframe_period; p->i_keyint_min = 1;
        p->i_scenecut_threshold = 0; p->b_open_gop = 0;
    }
    if (lossless) { p->rc.i_rc_method = X264_RC_CQP; p->rc.i_qp_constant = 0; }
    else { p->rc.i_rc_method = X264_RC_CRF; p->rc.f_rf_constant = 18; }
    if (x264_param_apply_profile(p, lossless ? "high444" : depth == 10 ? "high10" : "high") < 0) {
        wl_hevc_close(codec); return NULL;
    }
    if (gop && gop->size) {
        codec->gop = wl_gop_open(p, keyframe_period, gop);
        if (!codec->gop) { wl_hevc_close(codec); return NULL; }
        codec->gop->rate = wl_rate_new(rate, width, height, depth, fps_n, fps_d, keyframe_period, gop->size, 1);
        *p = codec->gop->param; p->opaque = NULL;
    }
    codec->avc_encoder = x264_encoder_open(p);
    if (!codec->avc_encoder) { wl_hevc_close(codec); return NULL; }
    codec->width = width; codec->height = height; codec->depth = depth; codec->codec_mode = mode;
    if (!codec->gop) { codec->rate = wl_rate_new(rate, width, height, depth, fps_n, fps_d, keyframe_period, 1, 1); }
    return codec;
}

static G_GNUC_UNUSED WlHevcCodec *wl_video_open_gop(unsigned mode, unsigned width, unsigned height, unsigned depth,
                                unsigned fps_n, unsigned fps_d, bool lossless,
                                const unsigned crop[4], unsigned keyframe_period, bool high_tier,
                                const WlGopRequest *gop)
{
    return wl_video_open_rate(mode, width, height, depth, fps_n, fps_d, lossless, crop, keyframe_period, high_tier, gop, NULL);
}

static G_GNUC_UNUSED WlHevcCodec *wl_video_open(unsigned mode, unsigned width, unsigned height, unsigned depth,
                                unsigned fps_n, unsigned fps_d, bool lossless,
                                const unsigned crop[4], unsigned keyframe_period, bool high_tier)
{
    return wl_video_open_gop(mode, width, height, depth, fps_n, fps_d, lossless, crop, keyframe_period, high_tier, NULL);
}

static bool wl_hevc_headers(WlHevcCodec *codec, GByteArray *output,
                            unsigned options, uint32_t lengths[4])
{
    if (!codec || !(options & 0x3c)) { return false; }
    const uint8_t *data[4] = {0};
    unsigned bytes[4] = {0};
    /* Requested AUD is first, followed by VPS/SPS/PPS. The AUD describes
     * the first intra picture. These are public Annex B syntax bytes;
     * parameter sets themselves come from the selected host codec. */
    static const uint8_t hevc_aud[] = {0, 0, 0, 1, 0x46, 1, 0x10};
    static const uint8_t avc_aud[] = {0, 0, 0, 1, 9, 0x10};
    data[0] = codec->codec_mode == 3 ? avc_aud : hevc_aud;
    bytes[0] = codec->codec_mode == 3 ? sizeof(avc_aud) : sizeof(hevc_aud);
    memset(lengths, 0, 4 * sizeof(*lengths));
    if (codec->vt_ctx) {
        for (unsigned slot = 1; slot < 4; slot++) {
            if (codec->vt_hdr[slot]) {
                data[slot] = codec->vt_hdr[slot]->data;
                bytes[slot] = codec->vt_hdr[slot]->len;
            }
        }
    } else if (codec->codec_mode == 3) {
        x264_nal_t *nals = NULL; int count = 0;
        if (x264_encoder_headers(codec->avc_encoder, &nals, &count) < 0 || count <= 0) { return false; }
        for (int i = 0; i < count; i++) {
            unsigned slot = nals[i].i_type == 7 ? 2 : nals[i].i_type == 8 ? 3 : 4;
            if (slot < 4) { data[slot] = nals[i].p_payload; bytes[slot] = nals[i].i_payload; }
        }
    } else {
        x265_nal *nals = NULL; uint32_t count = 0;
        if (codec->api->encoder_headers(codec->encoder, &nals, &count) < 0 || !count) { return false; }
        for (unsigned i = 0; i < count; i++) {
            unsigned type = nals[i].type;
            if (type >= 32 && type <= 34) {
                data[type - 31] = nals[i].payload; bytes[type - 31] = nals[i].sizeBytes;
            }
        }
    }
    const unsigned masks[] = {0x20, 4, 8, 0x10};
    for (unsigned slot = 0; slot < 4; slot++) {
        if (!(options & masks[slot]) || (slot == 1 && codec->codec_mode == 3)) { continue; }
        if (!data[slot] || !wl_header_nal(output, data[slot], bytes[slot], &lengths[slot])) { return false; }
    }
    codec->avc_header_aud = codec->codec_mode == 3 && (options & 0x20);
    return output->len != 0;
}

static bool wl_vt_picture(WlHevcCodec *codec, uint8_t *planes[3], const unsigned strides[3],
                          uint64_t pts, GByteArray *output, unsigned *nal_type)
{
    AVFrame *f = codec->vt_frame;
    if (av_frame_make_writable(f) < 0) { return false; }
    unsigned w = codec->width, h = codec->height;
    if (codec->depth == 8) {
        for (unsigned y = 0; y < h; y++) {
            memcpy(f->data[0] + (size_t)y * f->linesize[0], planes[0] + (size_t)y * strides[0], w);
        }
        for (unsigned y = 0; y < h / 2; y++) {
            memcpy(f->data[1] + (size_t)y * f->linesize[1], planes[1] + (size_t)y * strides[1], w / 2);
            memcpy(f->data[2] + (size_t)y * f->linesize[2], planes[2] + (size_t)y * strides[2], w / 2);
        }
    } else {
        /* Pack 10-bit I420 (uint16_t low 10 bits) -> P010LE (uint16_t high 10 bits, interleaved UV) */
        for (unsigned y = 0; y < h; y++) {
            const uint16_t *sy = (const uint16_t *)(planes[0] + (size_t)y * strides[0]);
            uint16_t *dy = (uint16_t *)(f->data[0] + (size_t)y * f->linesize[0]);
            for (unsigned x = 0; x < w; x++) { dy[x] = (uint16_t)(sy[x] << 6); }
        }
        for (unsigned y = 0; y < h / 2; y++) {
            const uint16_t *su = (const uint16_t *)(planes[1] + (size_t)y * strides[1]);
            const uint16_t *sv = (const uint16_t *)(planes[2] + (size_t)y * strides[2]);
            uint16_t *duv = (uint16_t *)(f->data[1] + (size_t)y * f->linesize[1]);
            for (unsigned x = 0; x < w / 2; x++) {
                duv[x * 2] = (uint16_t)(su[x] << 6);
                duv[x * 2 + 1] = (uint16_t)(sv[x] << 6);
            }
        }
    }
    f->pts = (int64_t)pts;
    f->pict_type = AV_PICTURE_TYPE_NONE;
    if (avcodec_send_frame(codec->vt_ctx, f) < 0) { return false; }
    if (avcodec_receive_packet(codec->vt_ctx, codec->vt_pkt) < 0) { return false; }

    static const uint8_t hevc_aud_i[] = {0, 0, 0, 1, 0x46, 1, 0x10};
    static const uint8_t hevc_aud_p[] = {0, 0, 0, 1, 0x46, 1, 0x30};
    static const uint8_t avc_aud_i[] = {0, 0, 0, 1, 9, 0x10};
    static const uint8_t avc_aud_p[] = {0, 0, 0, 1, 9, 0x30};
    bool is_key = (codec->vt_pkt->flags & AV_PKT_FLAG_KEY) != 0;
    if (codec->codec_mode == 3) {
        g_byte_array_append(output, is_key ? avc_aud_i : avc_aud_p, sizeof(avc_aud_i));
    } else {
        g_byte_array_append(output, is_key ? hevc_aud_i : hevc_aud_p, sizeof(hevc_aud_i));
    }

    const uint8_t *buf = codec->vt_pkt->data;
    size_t len = (size_t)codec->vt_pkt->size;
    size_t i = 0;
    *nal_type = codec->codec_mode == 3 ? (is_key ? 5 : 1) : (is_key ? 19 : 1);
    while (i + 3 < len) {
        size_t sc = 0;
        if (i + 4 <= len && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
            sc = 4;
        } else if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            sc = 3;
        } else {
            i++; continue;
        }
        size_t start = i + sc;
        size_t end = start;
        while (end + 3 <= len) {
            if ((end + 4 <= len && buf[end] == 0 && buf[end + 1] == 0 && buf[end + 2] == 0 && buf[end + 3] == 1) ||
                (buf[end] == 0 && buf[end + 1] == 0 && buf[end + 2] == 1)) {
                break;
            }
            end++;
        }
        if (end + 3 > len) { end = len; }
        if (start < end) {
            unsigned t = codec->codec_mode == 3 ? (buf[start] & 0x1f) : ((buf[start] >> 1) & 0x3f);
            bool skip = codec->codec_mode == 3 ? (t == 9 || t == 7 || t == 8) : (t == 35 || (t >= 32 && t <= 34));
            if (!skip) {
                g_byte_array_append(output, (const uint8_t *)"\0\0\0\1", 4);
                g_byte_array_append(output, buf + start, end - start);
                if (codec->codec_mode == 3 ? (t == 1 || t == 5) : (t < 32)) { *nal_type = t; }
            }
        }
        i = end;
    }
    av_packet_unref(codec->vt_pkt);
    codec->frames++;
    wl_perf_wave5_hw_frames++;
    return output->len > 0;
}

static bool wl_hevc_picture(WlHevcCodec *codec, uint8_t *planes[3], const unsigned strides[3],
                            uint64_t pts, GByteArray *output, unsigned *nal_type)
{
    if (!codec || !planes[0] || !planes[1] || !planes[2]) { return false; }
    int64_t t0 = g_get_monotonic_time();
    bool ok = false;
    if (codec->vt_ctx) {
        ok = wl_vt_picture(codec, planes, strides, pts, output, nal_type);
        wl_perf_wave5_encode_us += (uint64_t)(g_get_monotonic_time() - t0);
        if (ok) { wl_perf_wave5_frames++; }
        return ok;
    }
    /* Both encoders start a period by count alone. */
    unsigned period = codec->codec_mode == 3 ? codec->avc_param->i_keyint_max : codec->param->keyframeMax;
    unsigned type = codec->frames % MAX(1, period) != 0, qp = 0, start = output->len;
    WlRateActivity activity = {0};
    if (codec->rate) {
        activity = wl_rate_activity(codec->rate, planes[0], strides[0], true);
        qp = wl_rate_qp(codec->rate, type, activity, true);
    }
    if (codec->codec_mode == 3) {
        x264_picture_t input, result;
        x264_picture_init(&input); x264_picture_init(&result);
        input.img.i_csp = X264_CSP_I420 | (codec->depth > 8 ? X264_CSP_HIGH_DEPTH : 0);
        input.img.i_plane = 3; input.i_pts = pts;
        if (codec->rate) { input.i_qpplus1 = (int)qp + 1; }
        for (unsigned i = 0; i < 3; i++) {
            input.img.plane[i] = planes[i]; input.img.i_stride[i] = strides[i];
        }
        x264_nal_t *nals = NULL; int count = 0;
        if (x264_encoder_encode(codec->avc_encoder, &nals, &count, &input, &result) <= 0 || count <= 0) {
            wl_perf_wave5_encode_us += (uint64_t)(g_get_monotonic_time() - t0);
            return false;
        }
        *nal_type = nals[0].i_type;
        for (int i = 0; i < count; i++) {
            uint32_t length;
            if (!wl_header_nal(output, nals[i].p_payload, nals[i].i_payload, &length)) {
                wl_perf_wave5_encode_us += (uint64_t)(g_get_monotonic_time() - t0);
                return false;
            }
            if (nals[i].i_type == NAL_SLICE || nals[i].i_type == NAL_SLICE_IDR) { *nal_type = nals[i].i_type; }
        }
        if (codec->rate) { wl_rate_done(codec->rate, type, qp, activity, output->len - start); }
        codec->frames++;
        wl_perf_wave5_encode_us += (uint64_t)(g_get_monotonic_time() - t0);
        wl_perf_wave5_frames++;
        return true;
    }
    x265_picture *input = codec->api->picture_alloc();
    x265_picture *result = codec->api->picture_alloc();
    if (!input || !result) {
        if (input) { codec->api->picture_free(input); }
        if (result) { codec->api->picture_free(result); }
        return false;
    }
    codec->api->picture_init(codec->param, input);
    codec->api->picture_init(codec->param, result);
    input->bitDepth = codec->depth; input->pts = pts;
    if (codec->rate) { input->forceqp = (int)qp + 1; }
    for (unsigned i = 0; i < 3; i++) {
        input->planes[i] = planes[i]; input->stride[i] = strides[i];
    }
    x265_nal *nals = NULL; uint32_t count = 0;
    int produced = codec->api->encoder_encode(codec->encoder, &nals, &count, input, result);
    bool valid = produced == 1 && count != 0;
    if (valid) {
        *nal_type = nals[0].type;
        for (unsigned i = 0; i < count; i++) {
            uint32_t length;
            if (!wl_header_nal(output, nals[i].payload, nals[i].sizeBytes, &length)) {
                valid = false; break;
            }
            if (nals[i].type < 32) { *nal_type = nals[i].type; }
        }
        if (valid) {
            if (codec->rate) { wl_rate_done(codec->rate, type, qp, activity, output->len - start); }
            codec->frames++; wl_perf_wave5_frames++;
        }
    }
    codec->api->picture_free(input); codec->api->picture_free(result);
    wl_perf_wave5_encode_us += (uint64_t)(g_get_monotonic_time() - t0);
    return valid;
}

typedef struct WlVideoResult {
    bool delayed;                /* the source was taken, no coded picture yet */
    bool end;                    /* planes == NULL and nothing left */
    unsigned nal_type, pic_type; /* pic_type: 0 I, 1 P, 2 B */
    uint64_t pts;                /* the source this coded picture shows */
} WlVideoResult;

/* ZR puts the delimiter from the header answer in front of the first picture. H.264
 * files of the camera have one delimiter there, so that picture brings none. A
 * second one is an empty access unit and hides the IDR from parameter set insertion. */
static void wl_avc_first_delimiter(WlHevcCodec *codec, GByteArray *output, unsigned start)
{
    static const uint8_t aud[] = {0, 0, 0, 1, 9};
    if (!codec->avc_header_aud) { return; }
    codec->avc_header_aud = false;
    if (output->len > start + 6 && !memcmp(output->data + start, aud, sizeof(aud))) {
        g_byte_array_remove_range(output, start, 6);
    }
}

/* One ENC_PIC. planes == NULL: no more sources, return what is left. */
static bool wl_video_picture(WlHevcCodec *codec, uint8_t *planes[3], const unsigned strides[3],
                             uint64_t pts, GByteArray *output, WlVideoResult *result)
{
    memset(result, 0, sizeof(*result));
    if (!codec) { return false; }
    unsigned start = output->len;
    if (!codec->gop) {
        if (!planes) { result->end = true; return true; }
        if (!wl_hevc_picture(codec, planes, strides, pts, output, &result->nal_type)) { return false; }
        wl_avc_first_delimiter(codec, output, start);
        unsigned type = result->nal_type;
        result->pts = pts;
        result->pic_type = codec->codec_mode == 3 ? type != 5 : !(type >= 16 && type <= 23);
        return true;
    }
    int64_t t0 = g_get_monotonic_time();
    WlGopPicture *picture;
    int made = wl_gop_encode(codec->gop, planes, strides, pts, &picture);
    wl_perf_wave5_encode_us += (uint64_t)(g_get_monotonic_time() - t0);
    if (made < 0) {
        fprintf(stderr, "wave5: reordered GOP failed: %s\n", codec->gop->error);
        return false;
    }
    if (!made) { result->delayed = planes != NULL; result->end = !planes; return true; }
    g_byte_array_append(output, picture->data->data, picture->data->len);
    wl_avc_first_delimiter(codec, output, start);
    result->pts = picture->pts; result->nal_type = picture->nal_type; result->pic_type = picture->pic_type;
    wl_gop_picture_free(picture);
    codec->frames++; wl_perf_wave5_frames++;
    return true;
}
