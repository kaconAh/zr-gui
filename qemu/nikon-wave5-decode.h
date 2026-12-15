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

typedef struct WlVideoDecoder {
    const AVCodec *codec;
    AVCodecContext *ctx;
    AVCodecParserContext *parser;
    AVPacket *pkt;
    AVFrame *frame;
    unsigned codec_mode; /* 0 = HEVC DEC, 2 = AVC DEC */
    bool draining;
    uint64_t frames_decoded;
} WlVideoDecoder;

static void wl_dec_close(WlVideoDecoder *dec)
{
    if (!dec) { return; }
    if (dec->frame) { av_frame_free(&dec->frame); }
    if (dec->pkt) { av_packet_free(&dec->pkt); }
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
    dec->frame = av_frame_alloc();
    if (!dec->ctx || !dec->parser || !dec->pkt || !dec->frame) {
        wl_dec_close(dec);
        return NULL;
    }
    dec->ctx->thread_count = 1;
    dec->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (avcodec_open2(dec->ctx, codec, NULL) < 0) {
        wl_dec_close(dec);
        return NULL;
    }
    return dec;
}

static void wl_dec_flush(WlVideoDecoder *dec)
{
    if (!dec) { return; }
    if (dec->ctx) { avcodec_flush_buffers(dec->ctx); }
    if (dec->parser) {
        av_parser_close(dec->parser);
        dec->parser = av_parser_init(dec->codec_mode == 0 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
    }
    dec->draining = false;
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
    info->min_fb_count = 6;
    info->frame_buf_delay = ctx->has_b_frames > 0 ? (unsigned)ctx->has_b_frames : 0;
}

static bool wl_dec_probe_seq(unsigned codec_mode, const uint8_t *data, size_t len,
                             WlDecSeqInfo *info)
{
    if (!data || !len || !info) { return false; }
    memset(info, 0, sizeof(*info));
    WlVideoDecoder *probe = wl_dec_open(codec_mode);
    if (!probe) { return false; }

    bool got_frame = false;
    bool ok = false;

    /* Try direct packet send first (works for single AU or SPS+PPS+IDR chunk). */
    probe->pkt->data = (uint8_t *)data;
    probe->pkt->size = (int)MIN(len, (size_t)INT_MAX);
    int ret = avcodec_send_packet(probe->ctx, probe->pkt);
    if (ret >= 0 || ret == AVERROR(EAGAIN)) {
        if (avcodec_receive_frame(probe->ctx, probe->frame) == 0) {
            got_frame = true;
        }
    }
    if (!got_frame && probe->ctx->width <= 0) {
        /* Try flushing in case the decoder buffered the first frame. */
        avcodec_send_packet(probe->ctx, NULL);
        if (avcodec_receive_frame(probe->ctx, probe->frame) == 0) {
            got_frame = true;
        }
    }
    if (got_frame || (probe->ctx->width > 0 && probe->ctx->height > 0)) {
        wl_dec_fill_seq_from_ctx(probe->ctx, got_frame ? probe->frame : NULL, info);
        ok = info->width > 0 && info->height > 0;
    }

    /* Fallback: run parser over the chunk if direct send didn't yield dimensions. */
    if (!ok) {
        wl_dec_flush(probe);
        size_t pos = 0;
        while (pos < len) {
            uint8_t *out_data = NULL;
            int out_size = 0;
            int used = av_parser_parse2(probe->parser, probe->ctx, &out_data, &out_size,
                                        data + pos, (int)MIN(len - pos, (size_t)INT_MAX),
                                        AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
            if (used < 0) { break; }
            pos += (size_t)used;
            if (out_size > 0) {
                probe->pkt->data = out_data;
                probe->pkt->size = out_size;
                if (avcodec_send_packet(probe->ctx, probe->pkt) >= 0) {
                    if (avcodec_receive_frame(probe->ctx, probe->frame) == 0) {
                        got_frame = true;
                        break;
                    }
                }
            }
            if (probe->ctx->width > 0 && probe->ctx->height > 0) { break; }
        }
        if (!got_frame && probe->ctx->width <= 0) {
            uint8_t *out_data = NULL;
            int out_size = 0;
            av_parser_parse2(probe->parser, probe->ctx, &out_data, &out_size,
                             NULL, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
            if (out_size > 0) {
                probe->pkt->data = out_data;
                probe->pkt->size = out_size;
                avcodec_send_packet(probe->ctx, probe->pkt);
            }
            avcodec_send_packet(probe->ctx, NULL);
            if (avcodec_receive_frame(probe->ctx, probe->frame) == 0) {
                got_frame = true;
            }
        }
        if (got_frame || (probe->ctx->width > 0 && probe->ctx->height > 0)) {
            wl_dec_fill_seq_from_ctx(probe->ctx, got_frame ? probe->frame : NULL, info);
            ok = info->width > 0 && info->height > 0;
        }
    }

    wl_dec_close(probe);
    return ok;
}

static unsigned wl_dec_frame_pic_type(const AVFrame *f)
{
    if (!f) { return 1; }
    switch (f->pict_type) {
    case AV_PICTURE_TYPE_I: return 1;
    case AV_PICTURE_TYPE_P: return 2;
    case AV_PICTURE_TYPE_B: return 4;
    default: return 1;
    }
}

/* Decode at most one frame from [data, data+len).
 * Returns true on valid call (even if no frame is ready yet, e.g. buffering);
 * *got_frame indicates whether dec->frame holds a newly decoded picture. */
static bool wl_dec_step(WlVideoDecoder *dec, const uint8_t *data, size_t len,
                        bool stream_end, bool pic_end_mode,
                        size_t *consumed, bool *got_frame, unsigned *pic_type)
{
    if (!dec || !consumed || !got_frame || !pic_type) { return false; }
    *consumed = 0;
    *got_frame = false;
    *pic_type = 1;

    /* First check if a frame is already buffered in the decoder. */
    if (avcodec_receive_frame(dec->ctx, dec->frame) == 0) {
        *got_frame = true;
        *pic_type = wl_dec_frame_pic_type(dec->frame);
        dec->frames_decoded++;
        return true;
    }

    if (len == 0) {
        if (stream_end && !dec->draining) {
            /* Flush parser first if it has buffered bytes. */
            if (!pic_end_mode && dec->parser) {
                uint8_t *out_data = NULL;
                int out_size = 0;
                av_parser_parse2(dec->parser, dec->ctx, &out_data, &out_size,
                                 NULL, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
                if (out_size > 0) {
                    dec->pkt->data = out_data;
                    dec->pkt->size = out_size;
                    avcodec_send_packet(dec->ctx, dec->pkt);
                    if (avcodec_receive_frame(dec->ctx, dec->frame) == 0) {
                        *got_frame = true;
                        *pic_type = wl_dec_frame_pic_type(dec->frame);
                        dec->frames_decoded++;
                        return true;
                    }
                }
            }
            dec->draining = true;
            avcodec_send_packet(dec->ctx, NULL);
            if (avcodec_receive_frame(dec->ctx, dec->frame) == 0) {
                *got_frame = true;
                *pic_type = wl_dec_frame_pic_type(dec->frame);
                dec->frames_decoded++;
            }
        }
        return true;
    }

    if (pic_end_mode) {
        dec->pkt->data = (uint8_t *)data;
        dec->pkt->size = (int)MIN(len, (size_t)INT_MAX);
        *consumed = (size_t)dec->pkt->size;
        int ret = avcodec_send_packet(dec->ctx, dec->pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            return false;
        }
        if (avcodec_receive_frame(dec->ctx, dec->frame) == 0) {
            *got_frame = true;
            *pic_type = wl_dec_frame_pic_type(dec->frame);
            dec->frames_decoded++;
        }
        return true;
    }

    /* Ring/streaming mode: parse one access unit at a time. */
    size_t pos = 0;
    while (pos < len) {
        uint8_t *out_data = NULL;
        int out_size = 0;
        int used = av_parser_parse2(dec->parser, dec->ctx, &out_data, &out_size,
                                    data + pos, (int)MIN(len - pos, (size_t)INT_MAX),
                                    AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        if (used < 0) { return false; }
        if (used == 0 && out_size == 0) { break; }
        pos += (size_t)used;
        if (out_size > 0) {
            dec->pkt->data = out_data;
            dec->pkt->size = out_size;
            int ret = avcodec_send_packet(dec->ctx, dec->pkt);
            if (ret < 0 && ret != AVERROR(EAGAIN)) {
                *consumed = pos;
                return false;
            }
            if (avcodec_receive_frame(dec->ctx, dec->frame) == 0) {
                *got_frame = true;
                *pic_type = wl_dec_frame_pic_type(dec->frame);
                dec->frames_decoded++;
                *consumed = pos;
                return true;
            }
        }
    }
    *consumed = pos;
    /* If stream_end was also signaled with this chunk, flush parser & drain decoder. */
    if (stream_end) {
        uint8_t *out_data = NULL;
        int out_size = 0;
        av_parser_parse2(dec->parser, dec->ctx, &out_data, &out_size,
                         NULL, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        if (out_size > 0) {
            dec->pkt->data = out_data;
            dec->pkt->size = out_size;
            avcodec_send_packet(dec->ctx, dec->pkt);
            if (avcodec_receive_frame(dec->ctx, dec->frame) == 0) {
                *got_frame = true;
                *pic_type = wl_dec_frame_pic_type(dec->frame);
                dec->frames_decoded++;
                return true;
            }
        }
        if (!dec->draining) {
            dec->draining = true;
            avcodec_send_packet(dec->ctx, NULL);
        }
        if (avcodec_receive_frame(dec->ctx, dec->frame) == 0) {
            *got_frame = true;
            *pic_type = wl_dec_frame_pic_type(dec->frame);
            dec->frames_decoded++;
            return true;
        }
    }
    return true;
}

#endif
