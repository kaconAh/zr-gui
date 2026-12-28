/* SPDX-License-Identifier: GPL-2.0-or-later
 * Authored functional HEVC/AVC decoder backend for Wave5 DEC model.
 * Uses installed public FFmpeg libavcodec/libavutil APIs; no Nikon firmware,
 * microcode or vendor decoder implementation is included.
 */
#ifndef NIKON_WAVE5_DECODE_H
#define NIKON_WAVE5_DECODE_H

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>

typedef struct WlDecSeqInfo {
    unsigned width, height;
    unsigned crop[4]; /* left, top, right, bottom */
    unsigned depth;   /* 8 or 10 */
    unsigned chroma_format; /* 1 = 4:2:0 */
    unsigned fps_n, fps_d;
    unsigned profile, level;
    unsigned min_fb_count;
    unsigned frame_buf_delay;
} WlDecSeqInfo;

#define WL_DEC_SLOTS 32 /* frame buffers of one instance */

/* A picture has two moments, and the driver gets a frame buffer index for
 * each: "decoded" right after its access unit, in stream order, and "display"
 * when no earlier picture can follow any more. With B pictures they differ.
 * The driver starts one DEC_PIC per picture, takes the pixels of the decoded
 * index, orders them by the container's times, and uses the display index only
 * to give buffers back. */
typedef struct WlDecResult {
    bool decoded;      /* dec->frame is the picture of this call's unit */
    bool damaged;      /* it was decoded from damaged data */
    int display;       /* buffer to show next, -1: none now */
    unsigned pic_type;
    int poc;
} WlDecResult;

typedef struct WlVideoDecoder {
    const AVCodec *codec;
    AVCodecContext *ctx;
    AVCodecParserContext *parser;
    AVPacket *pkt;
    AVPacket *held; /* copy of a unit the codec refused with EAGAIN; size 0: none */
    AVFrame *frame; /* the picture decoded last */
    AVFrame *out;
    AVFrame *shown_later[WL_DEC_SLOTS]; /* decoded, not yet given out by the codec */
    int queue[WL_DEC_SLOTS]; /* given out in display order, not yet reported */
    unsigned queued;
    uint32_t waiting; /* buffers in shown_later or queue: not to be written */
    unsigned codec_mode; /* 0 = HEVC DEC, 2 = AVC DEC */
    unsigned pic_type;
    int poc;
    bool end_sent; /* the end mark went out; the codec takes no data until a flush */
    bool draining; /* the codec accepted the end mark */
    bool drained;  /* and has given its last frame */
    bool ended;    /* the last call had nothing left to report */
    bool error;    /* the codec reported damage in this call */
    uint64_t frames_decoded;
} WlVideoDecoder;

/* The codec asks for a buffer once per new picture, in stream order. The
 * picture is complete when avcodec_send_packet and the calls that empty the
 * codec have returned. For a missing reference the codec makes a substitute:
 * the AVC decoder before the picture itself, the HEVC decoder after it. */
static int wl_dec_get_buffer(AVCodecContext *ctx, AVFrame *f, int flags)
{
    WlVideoDecoder *dec = ctx->opaque;
    int ret = avcodec_default_get_buffer2(ctx, f, flags);
    if (ret < 0 || (dec->codec_mode == 0 && dec->frame->buf[0])) { return ret; }
    av_frame_unref(dec->frame);
    return av_frame_ref(dec->frame, f);
}

static void wl_dec_close(WlVideoDecoder *dec)
{
    if (!dec) { return; }
    if (dec->frame) { av_frame_free(&dec->frame); }
    if (dec->out) { av_frame_free(&dec->out); }
    for (unsigned n = 0; n < WL_DEC_SLOTS; n++) { av_frame_free(&dec->shown_later[n]); }
    if (dec->pkt) { av_packet_free(&dec->pkt); }
    if (dec->held) { av_packet_free(&dec->held); }
    if (dec->parser) { av_parser_close(dec->parser); }
    if (dec->ctx) { avcodec_free_context(&dec->ctx); }
    g_free(dec);
}

static WlVideoDecoder *wl_dec_open(unsigned codec_mode)
{
    enum AVCodecID cid = codec_mode == 0 ? AV_CODEC_ID_HEVC :
                         codec_mode == 2 ? AV_CODEC_ID_H264 : AV_CODEC_ID_NONE;
    if (cid == AV_CODEC_ID_NONE) { return NULL; }
    const AVCodec *codec = avcodec_find_decoder(cid);
    if (!codec) { return NULL; }
    WlVideoDecoder *dec = g_new0(WlVideoDecoder, 1);
    dec->codec = codec;
    dec->codec_mode = codec_mode;
    dec->ctx = avcodec_alloc_context3(codec);
    dec->parser = av_parser_init(cid);
    dec->pkt = av_packet_alloc();
    dec->held = av_packet_alloc();
    dec->frame = av_frame_alloc();
    dec->out = av_frame_alloc();
    bool ok = dec->ctx && dec->parser && dec->pkt && dec->held && dec->frame && dec->out;
    for (unsigned n = 0; n < WL_DEC_SLOTS; n++) { ok &= (dec->shown_later[n] = av_frame_alloc()) != NULL; }
    if (!ok) {
        wl_dec_close(dec);
        return NULL;
    }
    dec->ctx->thread_count = 1;
    dec->ctx->opaque = dec;
    dec->ctx->get_buffer2 = wl_dec_get_buffer;
    /* An AVC stream may leave out how far its pictures are reordered (the
     * camera's proxies do). Strict: assume what its level allows, instead of
     * guessing too little and dropping the pictures that prove it wrong. */
    dec->ctx->strict_std_compliance = FF_COMPLIANCE_STRICT;
    dec->ctx->flags |= AV_CODEC_FLAG_OUTPUT_CORRUPT;
    if (avcodec_open2(dec->ctx, codec, NULL) < 0) {
        wl_dec_close(dec);
        return NULL;
    }
    return dec;
}

/* A parser keeps start-code state after its last unit was taken out; the next
 * unit needs a fresh one. Without memory the parser stays NULL and
 * wl_dec_step tries again. */
static bool wl_dec_reset_parser(WlVideoDecoder *dec)
{
    if (dec->parser) { av_parser_close(dec->parser); }
    dec->parser = av_parser_init(dec->codec->id);
    return dec->parser != NULL;
}

/* Start again behind the end or at another place. Pictures the codec has not
 * given out are gone, the ones waiting in the queue stay. */
static bool wl_dec_restart(WlVideoDecoder *dec)
{
    avcodec_flush_buffers(dec->ctx);
    av_frame_unref(dec->frame);
    av_frame_unref(dec->out);
    av_packet_unref(dec->held);
    for (unsigned n = 0; n < WL_DEC_SLOTS; n++) {
        if (dec->shown_later[n]->buf[0]) { av_frame_unref(dec->shown_later[n]); dec->waiting &= ~(1U << n); }
    }
    dec->end_sent = dec->draining = dec->drained = dec->ended = dec->error = false;
    return wl_dec_reset_parser(dec);
}

/* False: no parser. The decoder is empty and still safe to use or close. */
static bool wl_dec_flush(WlVideoDecoder *dec)
{
    if (!dec) { return false; }
    dec->queued = 0;
    dec->waiting = 0;
    return wl_dec_restart(dec);
}

/* av_parser_parse2 with bounded progress. A unit may come out without a byte
 * being used (its end was found in bytes given earlier), but then the next
 * call has to use some. Returns the used bytes, negative when the parser is stuck. */
static int wl_dec_parse(WlVideoDecoder *dec, const uint8_t *data, size_t len,
                        uint8_t **unit, int *size, unsigned *idle)
{
    *unit = NULL;
    *size = 0;
    int used = av_parser_parse2(dec->parser, dec->ctx, unit, size, data, (int)MIN(len, (size_t)INT_MAX),
                                AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
    if (used > 0 || !len) { *idle = 0; return used; }
    return used < 0 || *size <= 0 || ++*idle > 4 ? -1 : 0;
}

static void wl_dec_fill_seq_from_ctx(const AVCodecContext *ctx, const AVFrame *frame,
                                     WlDecSeqInfo *info)
{
    unsigned w = ctx->coded_width > 0 ? (unsigned)ctx->coded_width : (unsigned)ctx->width;
    unsigned h = ctx->coded_height > 0 ? (unsigned)ctx->coded_height : (unsigned)ctx->height;
    unsigned disp_w = ctx->width > 0 ? (unsigned)ctx->width : w;
    unsigned disp_h = ctx->height > 0 ? (unsigned)ctx->height : h;
    if (frame && frame->width > 0 && frame->height > 0) {
        if (!disp_w) { disp_w = (unsigned)frame->width; }
        if (!disp_h) { disp_h = (unsigned)frame->height; }
        if (w < disp_w) { w = disp_w; }
        if (h < disp_h) { h = disp_h; }
    }
    info->width = w;
    info->height = h;
    info->crop[0] = 0;
    info->crop[1] = 0;
    info->crop[2] = w > disp_w ? w - disp_w : 0;
    info->crop[3] = h > disp_h ? h - disp_h : 0;
    enum AVPixelFormat pf = (frame && frame->format != AV_PIX_FMT_NONE)
                            ? (enum AVPixelFormat)frame->format : ctx->pix_fmt;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(pf);
    info->depth = (desc && desc->comp[0].depth > 8) ? 10 : 8;
    info->chroma_format = 1; /* 4:2:0 */
    if (ctx->framerate.num > 0 && ctx->framerate.den > 0) {
        info->fps_n = (unsigned)ctx->framerate.num;
        info->fps_d = (unsigned)ctx->framerate.den;
    } else {
        info->fps_n = 30000;
        info->fps_d = 1001;
    }
    info->profile = ctx->profile >= 0 ? (unsigned)ctx->profile : (info->depth > 8 ? 2 : 1);
    info->level = ctx->level >= 0 ? (unsigned)ctx->level : 153;
    info->frame_buf_delay = ctx->has_b_frames > 0 ? (unsigned)ctx->has_b_frames : 0;
    info->min_fb_count = MAX(6, info->frame_buf_delay + 2);
}

/* Sequence data from the first access unit that carries it. The chunk usually
 * holds many units; the codec takes one per packet, so the parser splits them
 * and the units after the first are left to the real decoder. Messages about
 * damaged data in the units used here are not suppressed. */
static bool wl_dec_probe_seq(unsigned codec_mode, const uint8_t *data, size_t len,
                             WlDecSeqInfo *info)
{
    if (!data || !len || !info) { return false; }
    memset(info, 0, sizeof(*info));
    WlVideoDecoder *probe = wl_dec_open(codec_mode);
    if (!probe) { return false; }

    AVCodecContext *ctx = probe->ctx;
    bool got_frame = false, last = false;
    unsigned idle = 0;
    size_t pos = 0;
    /* The parser alone fills in the size; the pixel format comes with a decoded unit. */
    while (!last && !got_frame && (ctx->width <= 0 || ctx->pix_fmt == AV_PIX_FMT_NONE)) {
        uint8_t *unit;
        int size;
        last = pos >= len; /* a chunk with a single unit: take what the parser holds */
        int used = wl_dec_parse(probe, last ? NULL : data + pos, len - pos, &unit, &size, &idle);
        if (used < 0) { break; }
        pos += (size_t)used;
        if (size > 0) {
            probe->pkt->data = unit;
            probe->pkt->size = size;
            avcodec_send_packet(ctx, probe->pkt);
            got_frame = avcodec_receive_frame(ctx, probe->frame) == 0;
        }
    }
    bool ok = false;
    if (got_frame || (ctx->width > 0 && ctx->height > 0)) {
        wl_dec_fill_seq_from_ctx(ctx, got_frame ? probe->frame : NULL, info);
        ok = info->width > 0 && info->height > 0;
    }
    wl_dec_close(probe);
    return ok;
}

static unsigned wl_dec_pic_type(int type)
{
    return type == AV_PICTURE_TYPE_P ? 2 : type == AV_PICTURE_TYPE_B ? 4 : 1;
}

/* Take everything the codec has ready: it gives pictures in display order. */
static void wl_dec_empty(WlVideoDecoder *dec)
{
    for (unsigned n = 0; n < 64; n++) {
        int ret = avcodec_receive_frame(dec->ctx, dec->out);
        if (ret == AVERROR_EOF) { dec->drained = true; }
        if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN)) { break; }
        if (ret < 0) { dec->error = true; continue; }
        if (!dec->out->buf[0] || dec->queued >= WL_DEC_SLOTS) {
            av_frame_unref(dec->out);
            dec->error = true;
            break;
        }
        for (unsigned slot = 0; slot < WL_DEC_SLOTS; slot++) {
            AVFrame *f = dec->shown_later[slot];
            if (f->buf[0] && f->buf[0]->data == dec->out->buf[0]->data) {
                av_frame_unref(f);
                dec->queue[dec->queued++] = (int)slot;
                break;
            }
        }
        av_frame_unref(dec->out);
    }
    /* A picture that only we still hold will never be given out (not meant
     * for display, or skipped by the codec). Its buffer is free again. */
    for (unsigned slot = 0; slot < WL_DEC_SLOTS; slot++) {
        AVFrame *f = dec->shown_later[slot];
        if (f->buf[0] && av_buffer_get_ref_count(f->buf[0]) == 1) {
            av_frame_unref(f);
            dec->waiting &= ~(1U << slot);
        }
    }
}

/* Decode one access unit into dec->frame. The caller has already reported its
 * bytes as consumed, so a refused unit is kept and sent first next time.
 * libavcodec does not refuse a packet after receive_frame said EAGAIN; this
 * only matters if a codec does. The result is valid when no unit is held. */
static void wl_dec_send(WlVideoDecoder *dec, const AVPacket *unit, unsigned slot, WlDecResult *res)
{
    av_frame_unref(dec->frame);
    int ret = avcodec_send_packet(dec->ctx, unit);
    if (ret == AVERROR(EAGAIN)) {
        if (unit == dec->held) { return; }
        if (av_new_packet(dec->held, unit->size) < 0) { dec->error = true; return; }
        memcpy(dec->held->data, unit->data, (size_t)unit->size);
        return;
    }
    if (unit == dec->held) { av_packet_unref(dec->held); }
    dec->error |= ret < 0;
    /* The reference for the display order has to exist before the codec is emptied. */
    AVFrame *f = dec->frame;
    if (f->buf[0] && av_frame_ref(dec->shown_later[slot], f) >= 0) { dec->waiting |= 1U << slot; }
    wl_dec_empty(dec);
    if (!f->buf[0]) { return; }
    f->width = dec->ctx->width;
    f->height = dec->ctx->height;
    res->decoded = true;
    res->pic_type = dec->pic_type;
    res->poc = dec->poc;
    dec->frames_decoded++;
}

/* A clip may carry its parameter sets only once. The codec keeps them over a
 * flush, a new parser takes them from here; it needs them for the picture
 * order count. The bytes in front of the first slice are enough. */
static void wl_dec_keep_headers(WlVideoDecoder *dec, const uint8_t *unit, int size)
{
    bool hevc = dec->codec_mode == 0, found = false;
    int end = 0;
    for (int n = 0; n + 3 < size; n++) {
        if (unit[n] || unit[n + 1] || unit[n + 2] != 1) { continue; }
        unsigned type = hevc ? unit[n + 3] >> 1 & 63 : unit[n + 3] & 31;
        if (hevc ? type < 32 : type >= 1 && type <= 5) { end = n; break; }
        found |= hevc ? type == 33 : type == 7;
        n += 3;
    }
    AVCodecContext *ctx = dec->ctx;
    if (!found || !end || (ctx->extradata_size == end && !memcmp(ctx->extradata, unit, (size_t)end))) { return; }
    uint8_t *copy = av_mallocz((size_t)end + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!copy) { return; }
    memcpy(copy, unit, (size_t)end);
    av_freep(&ctx->extradata);
    ctx->extradata = copy;
    ctx->extradata_size = end;
}

static void wl_dec_unit(WlVideoDecoder *dec, uint8_t *unit, int size, unsigned slot, WlDecResult *res)
{
    dec->pic_type = wl_dec_pic_type(dec->parser->pict_type);
    dec->poc = dec->parser->output_picture_number;
    wl_dec_keep_headers(dec, unit, size);
    dec->pkt->data = unit;
    dec->pkt->size = size;
    wl_dec_send(dec, dec->pkt, slot, res);
}

/* One DEC_PIC: decode the next picture of [data, data+len) for the frame
 * buffer "slot", which must not be in dec->waiting, and report the next buffer
 * to show. Without a free buffer (slot < 0) nothing is decoded.
 * *consumed bytes are owned by the decoder afterwards (parser or held unit)
 * and must not be given again. In pic-end mode the range ends with a complete
 * access unit. "ended" is set when the stream has ended and this call had
 * nothing left to report. False means damaged data without a picture, or no
 * memory; the next call goes on behind it. */
static bool wl_dec_step(WlVideoDecoder *dec, const uint8_t *data, size_t len,
                        bool stream_end, bool pic_end_mode, int slot,
                        size_t *consumed, WlDecResult *res)
{
    if (!dec || !consumed || !res || slot >= WL_DEC_SLOTS) { return false; }
    *consumed = 0;
    *res = (WlDecResult){ .display = -1, .pic_type = 1 };
    dec->error = dec->ended = false;
    bool ok = true;

    if (slot >= 0) {
        unsigned to = (unsigned)slot, idle = 0;
        size_t pos = 0;
        if (dec->held->size) { wl_dec_send(dec, dec->held, to, res); }
        /* Everything was delivered; more data after the end is a new start. */
        if (len && dec->end_sent) { wl_dec_restart(dec); }
        if (!dec->parser && !wl_dec_reset_parser(dec)) { ok = false; }

        while (ok && pos < len && !res->decoded && !dec->held->size && !dec->error) {
            uint8_t *unit;
            int size, used = wl_dec_parse(dec, data + pos, len - pos, &unit, &size, &idle);
            if (used < 0) { ok = false; break; }
            pos += (size_t)used;
            *consumed = pos;
            if (size > 0) { wl_dec_unit(dec, unit, size, to, res); }
        }
        bool more = pos < len || res->decoded || dec->held->size || dec->error;

        /* The range ends with a complete unit: take it out of the parser. */
        if (ok && !more && ((stream_end && !dec->draining) || (pic_end_mode && len))) {
            uint8_t *unit;
            int size;
            wl_dec_parse(dec, NULL, 0, &unit, &size, &idle);
            if (size > 0) { wl_dec_unit(dec, unit, size, to, res); }
            wl_dec_reset_parser(dec); /* a failure is repeated and reported by the next call */
            more = res->decoded || dec->held->size || dec->error;
        }
        /* End mark. EAGAIN: again next time. EOF: the codec already has it.
         * After any other error it is not known to have it, so it is sent once more. */
        if (ok && !more && stream_end && !dec->draining) {
            int ret = avcodec_send_packet(dec->ctx, NULL);
            dec->end_sent |= ret != AVERROR(EAGAIN);
            dec->draining = ret == 0 || ret == AVERROR_EOF;
            dec->error |= !dec->draining && ret != AVERROR(EAGAIN);
            wl_dec_empty(dec);
        }
        res->damaged = dec->error;
        ok &= res->decoded || !dec->error;
    }
    if (dec->queued) {
        res->display = dec->queue[0];
        memmove(dec->queue, dec->queue + 1, --dec->queued * sizeof(dec->queue[0]));
        dec->waiting &= ~(1U << res->display);
    } else {
        dec->ended = ok && slot >= 0 && stream_end && dec->drained && !res->decoded;
    }
    return ok;
}

#endif
