/* SPDX-License-Identifier: GPL-2.0-or-later
 * AAC-LC decoder step of the ZR audio DSP (channel 1, commands 4, 5 and 6),
 * done by the installed public FFmpeg libavcodec. No vendor DSP code.
 *
 * Contract of the ARM client (C2.00, 402be98c..402befe4):
 *   cmd4 open, cmd5 close, cmd6 {input bytes} decodes one raw access unit from
 *   *a02fea188 to *a02fea190. A frame is accepted only when reply word4 is 0
 *   (no error) and word3 is 0x1000: 1024 stereo 16-bit samples. Word2 is the
 *   number of input bytes used; the client keeps a single unused byte.
 * No QEMU dependency, so that the host test can use it. */
#ifndef NIKON_ZR_AAC_DECODE_H
#define NIKON_ZR_AAC_DECODE_H

#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define ZR_AAC_PCM_BYTES 0x1000U
#define ZR_AAC_MAX_INPUT 0x1000U

typedef struct ZrAacDecoder {
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame;
} ZrAacDecoder;

static void zr_aac_close(ZrAacDecoder *d)
{
    av_frame_free(&d->frame);
    av_packet_free(&d->pkt);
    avcodec_free_context(&d->ctx);
}

static bool zr_aac_open(ZrAacDecoder *d)
{
    /* AudioSpecificConfig of the camera's proxy: AAC-LC, 48 kHz, stereo. */
    static const uint8_t config[2] = { 0x11, 0x90 };
    zr_aac_close(d);
    const AVCodec *codec = avcodec_find_decoder_by_name("aac");
    d->ctx = codec ? avcodec_alloc_context3(codec) : NULL;
    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    if (d->ctx) {
        d->ctx->extradata = av_mallocz(sizeof(config) + AV_INPUT_BUFFER_PADDING_SIZE);
    }
    if (!d->ctx || !d->pkt || !d->frame || !d->ctx->extradata) {
        zr_aac_close(d);
        return false;
    }
    memcpy(d->ctx->extradata, config, sizeof(config));
    d->ctx->extradata_size = sizeof(config);
    d->ctx->thread_count = 1;
    if (avcodec_open2(d->ctx, codec, NULL) < 0) {
        zr_aac_close(d);
        return false;
    }
    return true;
}

/* One access unit to interleaved little-endian PCM. False: damaged input. */
static bool zr_aac_decode(ZrAacDecoder *d, const uint8_t *data, uint32_t bytes,
                          uint8_t pcm[ZR_AAC_PCM_BYTES])
{
    if (!d->ctx || !bytes || bytes > ZR_AAC_MAX_INPUT || av_new_packet(d->pkt, bytes) < 0) {
        return false;
    }
    memcpy(d->pkt->data, data, bytes);
    int ret = avcodec_send_packet(d->ctx, d->pkt);
    av_packet_unref(d->pkt);
    if (ret < 0 || avcodec_receive_frame(d->ctx, d->frame) < 0) {
        return false;
    }
    const AVFrame *f = d->frame;
    bool ok = f->nb_samples == 1024 && f->format == AV_SAMPLE_FMT_FLTP &&
              (f->ch_layout.nb_channels == 1 || f->ch_layout.nb_channels == 2);
    for (unsigned i = 0; ok && i < 2048; i++) {
        unsigned plane = f->ch_layout.nb_channels == 2 ? i & 1 : 0;
        float v = ((const float *)f->extended_data[plane])[i / 2] * 32768.0f;
        int s = v >= 32767.0f ? 32767 : v <= -32768.0f ? -32768 : (int)lrintf(v);
        pcm[2 * i] = (uint8_t)s;
        pcm[2 * i + 1] = (uint8_t)(s >> 8);
    }
    av_frame_unref(d->frame);
    return ok;
}

/* Packed 24-bit to left-justified 32-bit PCM, little-endian. */
static void zr_pcm_expand24(const uint8_t *in, uint32_t in_bytes, uint8_t *out)
{
    for (uint32_t i = 0, o = 0; i + 2 < in_bytes; i += 3, o += 4) {
        out[o] = 0;
        memcpy(out + o + 1, in + i, 3);
    }
}
#endif
