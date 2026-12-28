/* SPDX-License-Identifier: GPL-2.0-or-later
 * ZR audio DSP "core1b" — functional mailbox peer for free-running zrui.
 *
 * Vendor DSP code is NOT executed.  ARM side (ZR C2.00):
 *   boot      40ecabd4 -> 40e2e2b8 (CSR 0x1b800000: +0x28 reset, code copy to
 *             0x1b200000/0x1b000000), ready word "SSSS" polled at 0xa00080000
 *   mailbox   unit 4 of table a02f34990 = 0x1b802000, same register block as
 *             the other DSP mailboxes (nikon-expeed-dsp-boot.h); IRQ 86 (port0,
 *             TX done) and 87 (port1, RX)
 *   transport 40eca9b0: message {count, ch(0..3), cmd, args..}; waits up to
 *             1 s for a 9-word reply whose word0 == ch (callback 40ecac70
 *             copies it to a031c9598[ch]); word0 > 3 = boot/ready event 0x100
 *
 * The functional peer acknowledges every command with {ch, cmd, 0...}
 * (status word2 = 0 = success).  Commands are logged in zr-audio-dsp-state.
 */
#include "nikon-zr-pcm-float.h"
#include "nikon-zr-aac-decode.h"
#include "nikon-zr-aac-encode.h"

#define ZR_ADSP_CSR      0x1b800000ULL
#define ZR_ADSP_MAILBOX  0x1b802000ULL
#define ZR_ADSP_IRQ_TX   86
#define ZR_ADSP_IRQ_RX   87
#define ZR_ADSP_DELAY_NS 200000
#define ZR_ADSP_QUEUE    64
#define ZR_ADSP_LOG      48

typedef struct ZrAudioDsp {
    NikonZ9State *s;
    qemu_irq irq_rx, irq_tx;
    QEMUTimer *rx_timer, *tx_timer, *ready_timer;
    uint32_t claims[8], lengths[8], dests[8], tx[8][16], tx_written[8];
    unsigned tx_slot;
    bool tx_scheduled, tx_pending;
    uint32_t rx[16];
    bool rx_pending;
    uint32_t queue[ZR_ADSP_QUEUE][9];
    unsigned q_head, q_count;
    uint32_t reset, control, booted;
    uint64_t boots, commands, replies, acks, tx_acks, ready_writes, invalid;
    char log[ZR_ADSP_LOG][96];
    unsigned log_head;
    char first[ZR_ADSP_LOG][96];
    unsigned first_n;
    uint32_t last_invalid_off, last_invalid_val;
    uint64_t pcm_jobs, aac_jobs, aac_silent_jobs, job_rejects;
    uint64_t float_jobs, unmodelled;
    char last_unmodelled[96];
    uint64_t aac_decode_jobs, aac_decode_errors, pcm_expand_jobs;
    ZrAacDecoder aac;
    ZrAacEncoder aac_encoder;
    bool aac_adts;
    float float_peak[2];                       /* of the last float job */
    float float_gain;                          /* ch3 cmd4 before playback */
    uint64_t float_play_jobs;
} ZrAudioDsp;

static void zr_adsp_irq_update(ZrAudioDsp *a)
{
    qemu_set_irq(a->irq_rx, a->rx_pending);
    qemu_set_irq(a->irq_tx, a->tx_pending);
}

static void zr_adsp_present(ZrAudioDsp *a)
{
    if (a->rx_pending || !a->q_count || a->reset) {
        return;
    }
    memset(a->rx, 0, sizeof(a->rx));
    memcpy(a->rx, a->queue[a->q_head], 9 * 4);
    a->q_head = (a->q_head + 1) % ZR_ADSP_QUEUE;
    a->q_count--;
    a->rx_pending = true;
    a->replies++;
    zr_adsp_irq_update(a);
}

static void zr_adsp_rx_tick(void *opaque)
{
    zr_adsp_present(opaque);
}

static void zr_adsp_queue(ZrAudioDsp *a, const uint32_t w[9])
{
    if (a->q_count >= ZR_ADSP_QUEUE) {
        return;
    }
    memcpy(a->queue[(a->q_head + a->q_count) % ZR_ADSP_QUEUE], w, 9 * 4);
    a->q_count++;
    if (!a->rx_pending) {
        timer_mod(a->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ZR_ADSP_DELAY_NS);
    }
}

static void zr_adsp_tx_tick(void *opaque)
{
    ZrAudioDsp *a = opaque;
    if (!a->tx_scheduled) {
        return;
    }
    a->tx_scheduled = false;
    a->tx_pending = true;
    zr_adsp_irq_update(a);
}

/* "SSSS" ready word: the ARM side clears it and polls (40eca75c) */
static void zr_adsp_ready_tick(void *opaque)
{
    ZrAudioDsp *a = opaque;
    uint32_t v = 1;
    if (a->booted && !a->reset &&
        address_space_read(&address_space_memory, ZR_AUDIO_DSP_READY_ADDR,
                           MEMTXATTRS_UNSPECIFIED, &v, 4) == MEMTX_OK && v == 0) {
        uint32_t ready = cpu_to_le32(0x53535353);
        address_space_write(&address_space_memory, ZR_AUDIO_DSP_READY_ADDR,
                            MEMTXATTRS_UNSPECIFIED, &ready, 4);
        a->ready_writes++;
    }
    timer_mod(a->ready_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500000);
}

static void zr_adsp_boot(ZrAudioDsp *a)
{
    uint32_t hello[9] = { UINT32_MAX };
    a->booted = 1;
    a->boots++;
    a->q_count = 0;
    zr_adsp_queue(a, hello);
}

static void zr_adsp_log(ZrAudioDsp *a, const uint32_t *w, unsigned n)
{
    char *p = a->first_n < ZR_ADSP_LOG ? a->first[a->first_n++] : a->log[a->log_head % ZR_ADSP_LOG];
    if (p == a->log[a->log_head % ZR_ADSP_LOG]) {
        a->log_head++;
    }
    int len = snprintf(p, 96, "%" PRIu64 ":", a->commands);
    for (unsigned i = 0; i < n && i < 10 && len < 90; i++) {
        len += snprintf(p + len, 96 - len, "%s%x", i ? "," : "", w[i]);
    }
}


/* ---- functional audio jobs (ZR C2.00 buffer owners, see header) ----------
 * ch2 cmd3 {in_bytes, out_bytes}: 32-bit PCM -> packed 24-bit LE (the LPCM of
 *   the R3D/MOV audio track); input/output buffers are +0/+0x10 of the ARM
 *   client struct a031390e8 (DSP shared work RAM). Playback of LPCM uses the
 *   same command in the other direction: packed 24-bit -> 32-bit, 4/3 the size.
 * ch3: 32-bit float recording (ARM 40ea7328, 40ea9388).
 *   cmd4 open {0x8000 history bytes, 20.0, -4.0, 0, 1}: two numbers and two switches
 *     of the calibration table, only passed on by the ARM.
 *   cmd3 {in_bytes, out_bytes, 5, 43.0, state, ..}: 43.0 is an entry of the same table,
 *     chosen by the input mode; probably the dB between the two gain paths. Input is
 *     a03139188 +0: 4 x int32 a frame, taken as two stereo pairs. The history of
 *     2048 frames is in front of the new samples: the DSP can look ahead (first
 *     block: zeroed and left out of out_bytes). Output +8: float32 L, R. Reply word5
 *     is a state byte for each channel; the ARM gives it back in the next job.
 *   cmd5: words 3..8 of the reply are floats. The ARM keeps the largest magnitude
 *     and maps it to a gain in 1 dB steps: linear peaks, over 1.0 is possible.
 *   HW ONLY: how the DSP joins the paths. Not in the ARM code: which pair has the
 *     high gain, the level of the switch, its ramp, and what the state means. Quiet
 *     sound (up to -45 dBFS) of eight takes from cameras lies on one grid of 2^-22 x
 *     27.000 dB, so a single path with a fixed factor makes it; no loud take is known.
 *     Here the first pair is converted at unity (full scale 1.0, the level of the
 *     AAC input), the other is not used, and the state never changes.
 *   Playback of a float track is cmd3 with equal sizes, see nikon-zr-pcm-float.h.
 * ch1 cmd1/2/3: AAC encoder, see nikon-zr-aac-encode.h. The ARM copies reply
 *   word2 bytes from the output buffer *a02fea178, and before them the seven
 *   bytes of *a02fea1a0 when it opened the encoder with ADTS.
 * ch1 cmd4/5/6: AAC decoder for proxy playback, see nikon-zr-aac-decode.h. */
#define ZR_ADSP_CH2_CLIENT 0xa031390e8ULL
#define ZR_ADSP_CH1_OUTPUT 0xa02fea178ULL
#define ZR_ADSP_CH3_CLIENT 0xa03139188ULL

static bool zr_adsp_ptr(uint64_t at, uint64_t *out)
{
    uint64_t v = 0;
    if (address_space_read(&address_space_memory, at, MEMTXATTRS_UNSPECIFIED, &v, 8) != MEMTX_OK) {
        return false;
    }
    v = le64_to_cpu(v);
    if (v < 0xa00000000ULL || v >= 0xa40000000ULL) {
        return false;
    }
    *out = v;
    return true;
}

static void zr_adsp_pack24(ZrAudioDsp *a, uint32_t in_bytes, uint32_t out_bytes)
{
    uint64_t in, out;
    if (!zr_adsp_ptr(ZR_ADSP_CH2_CLIENT, &in) || !zr_adsp_ptr(ZR_ADSP_CH2_CLIENT + 0x10, &out) ||
        !in_bytes || in_bytes > 0x40000 ||
        (out_bytes != in_bytes / 4 * 3 && (in_bytes % 3 || out_bytes != in_bytes / 3 * 4))) {
        a->job_rejects++;
        return;
    }
    g_autofree uint8_t *src = g_malloc(in_bytes);
    g_autofree uint8_t *dst = g_malloc(out_bytes);
    address_space_read(&address_space_memory, in, MEMTXATTRS_UNSPECIFIED, src, in_bytes);
    if (out_bytes > in_bytes) {
        zr_pcm_expand24(src, in_bytes, dst);
        address_space_write(&address_space_memory, out, MEMTXATTRS_UNSPECIFIED, dst, out_bytes);
        a->pcm_expand_jobs++;
        return;
    }
    for (uint32_t i = 0, o = 0; i + 3 < in_bytes; i += 4, o += 3) {
        dst[o] = src[i + 1];
        dst[o + 1] = src[i + 2];
        dst[o + 2] = src[i + 3];
    }
    address_space_write(&address_space_memory, out, MEMTXATTRS_UNSPECIFIED, dst, out_bytes);
    a->pcm_jobs++;
}

static void zr_adsp_float_play(ZrAudioDsp *a, uint32_t bytes)
{
    uint64_t in, out;
    g_autofree uint8_t *src = g_malloc(0x40000), *dst = g_malloc(0x40000);
    if (bytes > 0x40000 || !zr_adsp_ptr(ZR_ADSP_CH3_CLIENT, &in) ||
        !zr_adsp_ptr(ZR_ADSP_CH3_CLIENT + 8, &out) ||
        address_space_read(&address_space_memory, in, MEMTXATTRS_UNSPECIFIED, src, bytes) != MEMTX_OK ||
        !zr_pcm_from_float(src, bytes, a->float_gain, dst) ||
        address_space_write(&address_space_memory, out, MEMTXATTRS_UNSPECIFIED, dst, bytes) != MEMTX_OK) {
        a->job_rejects++;
        return;
    }
    a->float_play_jobs++;
}

static void zr_adsp_float32(ZrAudioDsp *a, uint32_t in_bytes, uint32_t out_bytes)
{
    uint64_t in, out;
    uint32_t skip = in_bytes / 2 - out_bytes;      /* history of the first block */
    if (in_bytes == out_bytes) {                   /* the other direction */
        zr_adsp_float_play(a, in_bytes);
        return;
    }
    if (!zr_adsp_ptr(ZR_ADSP_CH3_CLIENT, &in) || !zr_adsp_ptr(ZR_ADSP_CH3_CLIENT + 8, &out) ||
        !out_bytes || in_bytes > 0x40000 || (in_bytes & 15) || (out_bytes & 7) ||
        out_bytes > in_bytes / 2) {
        a->job_rejects++;
        return;
    }
    g_autofree uint8_t *src = g_malloc(in_bytes);
    g_autofree uint8_t *dst = g_malloc(out_bytes);
    address_space_read(&address_space_memory, in, MEMTXATTRS_UNSPECIFIED, src, in_bytes);
    a->float_peak[0] = a->float_peak[1] = 0;
    for (uint32_t o = 0; o < out_bytes; o += 8) {
        const uint8_t *frame = src + (skip + o) * 2;
        for (unsigned side = 0; side < 2; side++) {
            union { float f; uint32_t u; } v = { .f = (int32_t)ldl_le_p(frame + side * 4) / 2147483648.0f };
            stl_le_p(dst + o + side * 4, v.u);
            a->float_peak[side] = MAX(a->float_peak[side], fabsf(v.f));
        }
    }
    address_space_write(&address_space_memory, out, MEMTXATTRS_UNSPECIFIED, dst, out_bytes);
    a->float_jobs++;
}

/* ARM AAC loop 402be6c0 copies one block of 1024 stereo samples to
 * *a02fea170 + 0x804 before ch1 cmd3. */
#define ZR_ADSP_CH1_INPUT  0xa02fea170ULL
#define ZR_ADSP_CH1_HEADER 0xa02fea1a0ULL
static uint32_t zr_adsp_aac_frame(ZrAudioDsp *a, uint32_t *error)
{
    uint8_t pcm[ZR_AAC_BLOCK * 2 * 4], data[ZR_AAC_MAX_OUTPUT], header[7];
    uint64_t in, out, adts;
    uint32_t size = ZR_AAC_BLOCK * 2 * a->aac_encoder.width, bytes;
    *error = 1;
    if (!a->aac_encoder.open || !zr_adsp_ptr(ZR_ADSP_CH1_INPUT, &in) || !zr_adsp_ptr(ZR_ADSP_CH1_OUTPUT, &out) ||
        (a->aac_adts && !zr_adsp_ptr(ZR_ADSP_CH1_HEADER, &adts)) ||
        address_space_read(&address_space_memory, in + 0x804, MEMTXATTRS_UNSPECIFIED, pcm, size) != MEMTX_OK ||
        !(bytes = zr_aac_encode(&a->aac_encoder, pcm, data)) ||
        address_space_write(&address_space_memory, out, MEMTXATTRS_UNSPECIFIED, data, bytes) != MEMTX_OK) {
        a->job_rejects++;
        return 0;
    }
    if (a->aac_adts) {
        zr_aac_adts(bytes, header);
        address_space_write(&address_space_memory, adts, MEMTXATTRS_UNSPECIFIED, header, sizeof(header));
    }
    a->aac_jobs++;
    a->aac_silent_jobs += buffer_is_zero(pcm, size);
    *error = 0;
    return bytes;
}

#define ZR_ADSP_CH1_DEC_INPUT  0xa02fea188ULL
#define ZR_ADSP_CH1_DEC_OUTPUT 0xa02fea190ULL
static void zr_adsp_aac_decode(ZrAudioDsp *a, uint32_t bytes, uint32_t reply[9])
{
    uint8_t data[ZR_AAC_MAX_INPUT], pcm[ZR_AAC_PCM_BYTES];
    uint64_t in, out;
    if (!bytes || bytes > sizeof(data) || !zr_adsp_ptr(ZR_ADSP_CH1_DEC_INPUT, &in) ||
        !zr_adsp_ptr(ZR_ADSP_CH1_DEC_OUTPUT, &out) ||
        address_space_read(&address_space_memory, in, MEMTXATTRS_UNSPECIFIED, data, bytes) != MEMTX_OK ||
        !zr_aac_decode(&a->aac, data, bytes, pcm) ||
        address_space_write(&address_space_memory, out, MEMTXATTRS_UNSPECIFIED, pcm, sizeof(pcm)) != MEMTX_OK) {
        a->aac_decode_errors++;
        reply[4] = 1;
        return;
    }
    a->aac_decode_jobs++;
    reply[2] = bytes;
    reply[3] = sizeof(pcm);
}

static void zr_adsp_command(ZrAudioDsp *a, unsigned slot)
{
    uint32_t *w = a->tx[slot];
    unsigned n = 0;
    while (n < 16 && (a->tx_written[slot] & (1u << n))) {
        n++;
    }
    a->commands++;
    zr_adsp_log(a, w, n);
    uint32_t reply[9] = { w[0], n > 1 ? w[1] : 0 };
    if (w[0] == 2 && n > 3 && w[1] == 3) {
        zr_adsp_pack24(a, w[2], w[3]);         /* reply status 0 */
    } else if (w[0] == 3 && n > 3 && w[1] == 3) {
        zr_adsp_float32(a, w[2], w[3]);
        reply[5] = n > 6 ? w[6] : 0;           /* state of the two channels: no switch */
    } else if (w[0] == 3 && n > 2 && w[1] == 4) {
        memcpy(&a->float_gain, &w[2], sizeof(a->float_gain));
    } else if (w[0] == 3 && n > 1 && w[1] == 5) {
        memcpy(&reply[3], a->float_peak, sizeof(a->float_peak));
    } else if (w[0] == 1 && n > 8 && w[1] == 1) {
        a->aac_adts = w[6] == 2;
        reply[2] = !zr_aac_encoder_open(&a->aac_encoder, w[7], w[8]);     /* 0 = opened */
    } else if (w[0] == 1 && n > 1 && w[1] == 2) {
        a->aac_encoder.open = false;
    } else if (w[0] == 1 && n > 1 && w[1] == 3) {
        reply[2] = zr_adsp_aac_frame(a, &reply[3]);
    } else if (w[0] == 1 && n > 1 && w[1] == 4) {
        zr_aac_open(&a->aac);                  /* a failed open fails the first frame */
    } else if (w[0] == 1 && n > 1 && w[1] == 5) {
        zr_aac_close(&a->aac);
    } else if (w[0] == 1 && n > 2 && w[1] == 6) {
        zr_adsp_aac_decode(a, w[2], reply);
    } else if (n > 1 && (w[1] == 3 || w[1] == 6)) {
        /* A data job that is only acknowledged leaves its output untouched. */
        a->unmodelled++;
        snprintf(a->last_unmodelled, sizeof(a->last_unmodelled), "%x,%x,%x,%x", w[0], w[1], w[2], w[3]);
    }
    zr_adsp_queue(a, reply);
}

/* returns true when the access belongs to the audio DSP model */
static bool zr_adsp_access(NikonZ9State *s, hwaddr addr, uint64_t *value,
                           unsigned size, bool write)
{
    ZrAudioDsp *a = s->zr_adsp;
    if (!a) {
        return false;
    }
    if (addr >= ZR_ADSP_CSR && addr < ZR_ADSP_CSR + 0x100) {
        unsigned off = addr - ZR_ADSP_CSR;
        if (off == 0x28 && write) {
            uint32_t v = *value & 1;
            if (v && !a->reset) {
                a->reset = 1;
                a->booted = 0;
                a->rx_pending = a->tx_pending = a->tx_scheduled = false;
                a->q_count = 0;
                zr_aac_close(&a->aac);
                a->aac_encoder.open = false;
                timer_del(a->rx_timer);
                timer_del(a->tx_timer);
                zr_adsp_irq_update(a);
            } else if (!v && a->reset) {
                a->reset = 0;
                zr_adsp_boot(a);
            }
            return false;   /* core1b_word keeps the register value */
        }
        if (off == 0x54 && !write) {
            *value = !a->booted || a->reset || (a->control & 0x100) ? 0 :
                     (a->control & 1) ? 8 : 12;
            return true;
        }
        if (off == 0x50) {
            if (write) {
                a->control = *value;
            } else {
                *value = a->control;
            }
            return true;
        }
        if (off == 0x60 && !write) {
            *value = 0;
            return true;
        }
        return false;
    }
    if (addr < ZR_ADSP_MAILBOX || addr >= ZR_ADSP_MAILBOX + 0x904) {
        return false;
    }
    unsigned off = addr - ZR_ADSP_MAILBOX;
    if (size != 4 || (addr & 3)) {
        goto invalid;
    }
    if (!write) {
        if (off == 0x84) { *value = a->rx_pending ? 0x100 : 0; return true; }
        if (off == 0x80) { *value = a->tx_pending ? 0x100 + a->tx_slot * 0x80 : 0; return true; }
        if (off >= 0x80 && off < 0xa0) { *value = 0; return true; }
        if (off == 0x900) {
            uint32_t busy = a->rx_pending ? 1 : 0;
            for (unsigned i = 0; i < 8; i++) {
                if (a->claims[i]) { busy |= 1u << i; }
            }
            *value = busy;
            return true;
        }
    }
    if (off < 0x100 || off >= 0x500) {
        if (write && off >= 0x80 && off < 0xa0) {
            return true;   /* interrupt mask/config: retained as no-op */
        }
        goto invalid;
    }
    unsigned slot = (off - 0x100) / 0x80, reg = (off - 0x100) % 0x80;
    if (reg >= 0x40) {
        unsigned word = (reg - 0x40) / 4;
        if (write) {
            a->tx[slot][word] = *value;
            a->tx_written[slot] |= 1u << word;
        } else {
            *value = slot == 0 && a->rx_pending ? a->rx[word] : a->tx[slot][word];
        }
        return true;
    }
    if (!write) {
        switch (reg) {
        case 0x00: *value = a->claims[slot]; return true;
        case 0x04: *value = a->lengths[slot]; return true;
        case 0x10: *value = a->dests[slot]; return true;
        case 0x38: *value = a->tx_pending && slot == a->tx_slot ? a->dests[slot] : 0; return true;
        default: *value = 0; return true;
        }
    }
    switch (reg) {
    case 0x00:
        if (*value && !a->claims[slot]) {
            memset(a->tx[slot], 0, sizeof(a->tx[slot]));
            a->tx_written[slot] = 0;
        }
        a->claims[slot] = *value;
        break;
    case 0x04: a->lengths[slot] = *value; break;
    case 0x10: a->dests[slot] = *value; break;
    case 0x14:
        if (slot == 0 && (*value & 2) && a->rx_pending) {
            a->rx_pending = false;
            a->acks++;
            if (a->q_count) {
                timer_mod(a->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20000);
            }
        }
        break;
    case 0x34:
        if (a->tx_pending && slot == a->tx_slot && (*value & a->dests[slot])) {
            a->tx_pending = false;
            a->tx_acks++;
        }
        break;
    case 0x08:
        if (*value != 1) {
            goto invalid;
        }
        a->tx_slot = slot;
        zr_adsp_command(a, slot);
        memset(a->tx[slot], 0, sizeof(a->tx[slot]));
        a->tx_written[slot] = 0;
        a->tx_scheduled = true;
        timer_mod(a->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50000);
        break;
    default:
        break;   /* other per-slot config: retained as no-op */
    }
    zr_adsp_irq_update(a);
    return true;
invalid:
    a->invalid++;
    a->last_invalid_off = off;
    a->last_invalid_val = *value;
    if (!write) {
        *value = 0;
    }
    return true;
}

static void zr_adsp_init(NikonZ9State *s, DeviceState *gic)
{
    if (!s->zr_audio_dsp_model) {
        return;
    }
    ZrAudioDsp *a = g_new0(ZrAudioDsp, 1);
    a->s = s;
    a->reset = 1;
    a->irq_rx = qdev_get_gpio_in(gic, ZR_ADSP_IRQ_RX - 32);
    a->irq_tx = qdev_get_gpio_in(gic, ZR_ADSP_IRQ_TX - 32);
    a->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, zr_adsp_rx_tick, a);
    a->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, zr_adsp_tx_tick, a);
    a->ready_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, zr_adsp_ready_tick, a);
    timer_mod(a->ready_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500000);
    s->zr_adsp = a;
}

static char *get_zr_audio_dsp_state(Object *obj, Error **errp)
{
    ZrAudioDsp *a = NIKON_Z9_LAB(obj)->zr_adsp;
    if (!a) {
        return g_strdup("{\"enabled\":false}");
    }
    GString *o = g_string_new(NULL);
    g_string_append_printf(o, "{\"enabled\":true,\"booted\":%u,\"reset\":%u,\"boots\":%" PRIu64
        ",\"commands\":%" PRIu64 ",\"replies\":%" PRIu64 ",\"acks\":%" PRIu64 ",\"tx_acks\":%" PRIu64
        ",\"pcm_jobs\":%" PRIu64 ",\"aac_jobs\":%" PRIu64 ",\"aac_silent_jobs\":%" PRIu64 ",\"aac_decode_jobs\":%" PRIu64 ",\"aac_decode_errors\":%" PRIu64 ",\"pcm_expand_jobs\":%" PRIu64 ",\"float_jobs\":%" PRIu64 ",\"float_play_jobs\":%" PRIu64 ",\"unmodelled\":%" PRIu64 ",\"last_unmodelled\":\"%s\",\"job_rejects\":%" PRIu64 ",\"queued\":%u,\"rx_pending\":%s,\"ready_writes\":%" PRIu64 ",\"invalid\":%" PRIu64
        ",\"last_invalid\":\"%x=%x\",\"log\":[",
        a->booted, a->reset, a->boots, a->commands, a->replies, a->acks, a->tx_acks,
        a->pcm_jobs, a->aac_jobs, a->aac_silent_jobs, a->aac_decode_jobs, a->aac_decode_errors, a->pcm_expand_jobs, a->float_jobs, a->float_play_jobs, a->unmodelled, a->last_unmodelled, a->job_rejects, a->q_count,
        a->rx_pending ? "true" : "false", a->ready_writes, a->invalid,
        a->last_invalid_off, a->last_invalid_val);
    unsigned n = MIN(a->log_head, ZR_ADSP_LOG);
    for (unsigned i = 0; i < n; i++) {
        unsigned idx = (a->log_head - n + i) % ZR_ADSP_LOG;
        g_string_append_printf(o, "%s\"%s\"", i ? "," : "", a->log[idx]);
    }
    g_string_append(o, "],\"first\":[");
    for (unsigned i = 0; i < a->first_n; i++) {
        g_string_append_printf(o, "%s\"%s\"", i ? "," : "", a->first[i]);
    }
    g_string_append(o, "]}");
    return g_string_free(o, false);
}

static bool get_zr_audio_dsp_model(Object *obj, Error **errp)
{
    return NIKON_Z9_LAB(obj)->zr_audio_dsp_model;
}

static void set_zr_audio_dsp_model(Object *obj, bool value, Error **errp)
{
    NIKON_Z9_LAB(obj)->zr_audio_dsp_model = value;
}
