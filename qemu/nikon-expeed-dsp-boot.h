/* SPDX-License-Identifier: GPL-2.0-or-later
 * Functional DSP boot interface; no CEVA instructions are executed.
 * Original ZR ARM path:40e2ee50 ->40e0a71c ->40e0aca0 ->40e98130.
 * Port1 receives messages; port0 acknowledges outgoing messages. The
 * descriptor encodes a mailbox slot, not the nine-word payload length.
 */
#define WL_DSP_BOOT_CHANNELS 3
#define WL_DSP_BOOT_SLOTS 8
#define WL_DSP_BOOT_DELAY_NS 1000000
#define WL_DSP_SESSION_ALLOCATION_BYTES 0x56e40
#define WL_DSP_SESSION_WORKSPACE_BYTES 0x44e00
#define WL_DSP_MODULE_WORKSPACE_BYTES 0x384d00
#define WL_TRACKER_OPCODE 0x16
#define WL_TRACKER_REQUEST_BYTES 0x58
#define WL_TRACKER_RESULT_BYTES 0x158
#define WL_TRACKER_VALID_OFFSET 0x150
#include <zlib.h>
#include "nikon-expeed-motion.h"
#include "nikon-expeed-correction.h"
typedef struct WlDspBootChannel {
    QEMUTimer *timer, *tx_timer;
    QEMUTimer *init_timer;
    NikonZ9State *owner;
    unsigned channel;
    qemu_irq irq, tx_irq;
    uint32_t claims[8], lengths[8], destinations[8], tx[8][16], rx[16], core_control;
    uint32_t tx_written[8], last_tx[16], last_tx_written, last_tx_control;
    uint32_t last_tx_claim, last_tx_route, last_tx_destination;
    unsigned tx_slot;
    uint64_t refused_opcodes;
    bool reset_held, scheduled, booted, rx_pending, tx_scheduled, tx_pending;
    uint64_t requests, replies, acknowledgements, cancelled;
    uint64_t tx_requests, tx_confirmations, tx_acks, tx_cancelled;
    bool init_scheduled, init_ready, init_configured, rx_is_init;
    uint32_t init_opcode, init_group, init_program_bytes[2], init_crc[2];
    unsigned preview_slot;
    uint64_t preview_request;
    /* timing model: a pass whose table is not read yet, and waiting messages */
    bool lut_unread, lut_fw_valid;
    uint32_t lut_fw_route, lut_fw_select;
    uint64_t lut_grid;
    uint32_t waiting[2][16], waiting_written[2];
    unsigned waiting_count;
    uint8_t *init_program[2];
    uint64_t init_parameter, init_workspace;
    uint32_t init_workspace_bytes;
    uint64_t init_requests, init_completed, init_replies, init_acks, init_cancelled;
    uint32_t init_reject_code;
    uint64_t init_debug_parameter, init_debug_window[3], init_debug_header[9];
    WlMotionJob motion;
    WlCorrectionWork correction;
    bool init_is_correction;
} WlDspBootChannel;
typedef struct WlDspBootState {
    WlDspBootChannel channels[3];
} WlDspBootState;
static const hwaddr wl_dsp_csrs[] = {0x1c800000, 0x1d800000, 0x1fc00000};
static const hwaddr wl_dsp_mailboxes[] = {0x1c802000, 0x1d802000, 0x1fc02000};
static const unsigned wl_dsp_rx_irqs[] = {78, 82, 74};

static void dsp_boot_irq_update(WlDspBootChannel *d)
{
    if (d->irq) { qemu_set_irq(d->irq, d->rx_pending); }
    if (d->tx_irq) { qemu_set_irq(d->tx_irq, d->tx_pending); }
}
/* Explicit functional session initialization. Program data remains opaque;
 * no CEVA/NeuPro instruction or inference is executed. Unknown processing
 * commands do not acquire a successful result from this backend. */
static bool dsp_session_ram_address(NikonZ9State *s, unsigned channel,
                                    uint32_t local, uint32_t bytes, uint64_t *physical)
{
    /* The native mapper 40ec1894/413846d4 programs these windows. A window has to be
     * programmed, or be the first one, and the whole block has to be mapped RAM. */
    return s->dsp_ram_aperture_fixture && channel < 3 &&
        dsp_window_translate(s->bus_windows[3 + channel][1], channel, local, bytes, physical) &&
        dma_ram_range(s, *physical, bytes);
}
static bool dsp_session_overlap(uint64_t a, uint32_t na, uint64_t b, uint32_t nb)
{ return a < b + nb && b < a + na; }
static bool dsp_init_busy(const WlDspBootChannel *d)
{ return d->init_scheduled || d->init_ready || d->rx_is_init; }

/* When the LCD next reads the picture, -1 while it is off. */
static int64_t dsp_next_scan(NikonZ9State *s)
{
    if (!s->engine1548_scanout_timer || !timer_pending(s->engine1548_scanout_timer)) { return -1; }
    bool late = s->timing_model.enabled && !s->scan_fetch_due;
    return timer_expire_time_ns(s->engine1548_scanout_timer) +
        (late ? s->timing_model.lcd_fetch_ns : 0);
}
static uint64_t dsp_scan_period(NikonZ9State *s)
{
    return s->timing_model.enabled && s->timing_model.lcd.num ?
        nikon_tm_period(&s->timing_model.lcd) : playback_scan_period(s);
}

/* Bring the running pass up to now in guest RAM. Everything that writes or shows
 * the picture calls this first, so rows change at their own virtual time without
 * a timer for each of them. A picture that the scaler replaces during the pass
 * gets the table in its lower rows only, as in RAM of a real pass. */
static void dsp_pass_advance(NikonZ9State *s)
{
    WlLutPass *p = &s->lut_pass;
    if (!p->active) { return; }
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    unsigned rows = nikon_tm_rows(&(NikonTmPass) { p->request, p->begin_ns, p->end_ns },
                                  now, p->height) & ~1U;
    unsigned count = rows > p->rows ? rows - p->rows : 0;
    if (count) {
        size_t bytes = (size_t)p->pitch * count;
        uint64_t y = p->y + (uint64_t)p->pitch * p->rows;
        uint64_t uv = p->uv + (uint64_t)p->pitch * (p->rows / 2);
        g_autofree uint8_t *picture = g_malloc(bytes + bytes / 2);
        bool ok = address_space_read(&address_space_memory, y, MEMTXATTRS_UNSPECIFIED,
                                     picture, bytes) == MEMTX_OK &&
            address_space_read(&address_space_memory, uv, MEMTXATTRS_UNSPECIFIED,
                               picture + bytes, bytes / 2) == MEMTX_OK;
        for (unsigned row = 0; ok && row < count; row += 2) {
            preview_convert_pair(p->grid, picture + (size_t)row * p->pitch,
                                 picture + (size_t)(row + 1) * p->pitch,
                                 picture + bytes + (size_t)(row / 2) * p->pitch, p->width);
        }
        ok = ok && address_space_write(&address_space_memory, y, MEMTXATTRS_UNSPECIFIED,
                                       picture, bytes) == MEMTX_OK &&
            address_space_write(&address_space_memory, uv, MEMTXATTRS_UNSPECIFIED,
                                picture + bytes, bytes / 2) == MEMTX_OK;
        if (!ok) {
            p->active = false;
            unknown_access(s, y, 0, 4, true);
            return;
        }
        nikon_tm_buffer_converted(&s->timing_model, p->y, p->uv, p->request, p->hash,
                                  p->rows, rows);
        p->rows = rows;
    }
    if (now >= p->end_ns) { p->active = false; }
}

static void dsp_preview_check_bank(NikonZ9State *s, uint64_t grid, WlPreviewLut *lut)
{
    /* C2.00 LUT banks live at 0xa04199a10 + slot * 0x7400 (grid at +0xc0).
     * If this grid is inside a known LUT bank, check header magic == 0x7340. */
    bool header_ok = true;
    uint64_t lut_base = UINT64_C(0xa04199a10);
    if (grid >= lut_base + 0xc0u && grid < lut_base + 10u * 0x7400u &&
        ((grid - lut_base - 0xc0u) % 0x7400u) == 0) {
        uint8_t hdr[4] = {0};
        if (address_space_read(&address_space_memory, grid - 0xc0u,
                               MEMTXATTRS_UNSPECIFIED, hdr, sizeof(hdr)) == MEMTX_OK) {
            header_ok = (ldl_le_p(hdr) == 0x7340u);
        }
    }
    nikon_cache_on_dma_read(&s->cache_coherency, CACHE_REGION_LUT_GRID,
                            grid, lut->data, WL_LUT_BYTES, false, header_ok);
}

/* Table contents of a job: lut_grid at submission, lut_grid_read when the timing
 * model's DSP reads it, lut_grid_done in RAM at completion. */
static bool dsp_lut_grid_wanted(NikonZ9State *s)
{
    return !s->lut_detector_off || (s->frame_trace && (s->timing_model.enabled || s->frame_trace_lut));
}
static void dsp_lut_grid_event(NikonZ9State *s, const char *event, WlDspBootChannel *d,
                               uint64_t hash)
{
    if (dsp_lut_grid_wanted(s)) {
        zr_frame_event(s, event, 0, 0, 0, 0, 0, 0, d->preview_slot, d->preview_request, hash);
    }
}
static void dsp_lut_grid_done(NikonZ9State *s, WlDspBootChannel *d)
{
    if (!s->frame_trace || (!s->timing_model.enabled && !s->frame_trace_lut)) { return; }
    uint8_t now[WL_LUT_BYTES];
    if (address_space_read(&address_space_memory, d->lut_grid, MEMTXATTRS_UNSPECIFIED,
                           now, sizeof(now)) == MEMTX_OK) {
        dsp_lut_grid_event(s, "lut_grid_done", d, nikon_lut_hash_grid(now, sizeof(now)));
    }
}

/* Timing model: the DSP begins the pass. Table and picture are what RAM holds
 * now, not what it held at submission. */
static void dsp_preview_begin(WlDspBootChannel *d)
{
    NikonZ9State *s = d->owner;
    WlPreviewLut *lut = &s->preview_luts[d->preview_slot];
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    dsp_pass_advance(s);
    if (s->lut_pass.active) {       /* an early reply: the core is still writing */
        timer_mod(d->init_timer, s->lut_pass.end_ns);
        return;
    }
    d->lut_unread = false;
    if (address_space_read(&address_space_memory, d->lut_grid, MEMTXATTRS_UNSPECIFIED,
                           lut->data, WL_LUT_BYTES) != MEMTX_OK) {
        d->init_scheduled = false;
        nikon_lut_lc_on_dsp_fail(&s->lut_lifecycle, d->preview_request);
        unknown_access(s, wl_dsp_mailboxes[d->channel] + 0x108, 1, 4, true);
        return;
    }
    if (s->cache_coherency.enabled) { dsp_preview_check_bank(s, d->lut_grid, lut); }
    lut->generation = s->preview_history.enabled ?
        preview_generation(&s->preview_history, lut) : 0;
    nikon_observe_lut_banks(s, d->lut_fw_valid, d->lut_fw_select);
    nikon_lut_lc_on_dsp_submit(&s->lut_lifecycle, d->preview_slot, s->raw_pipeline_frames,
                               lut->generation, d->preview_request, d->lut_grid,
                               lut->data, WL_LUT_BYTES, d->lut_fw_valid,
                               d->lut_fw_route, d->lut_fw_select);
    uint64_t end = now + nikon_tf_dsp_lut_delay(&s->timing_fault,
                                                nikon_tm_dsp_run(&s->timing_model));
    end = nikon_tf_aim(&s->timing_fault, d->preview_request, now, end,
                       dsp_next_scan(s), dsp_scan_period(s));
    s->timing_model.pass[d->preview_slot] = (NikonTmPass) { d->preview_request, now, end };
    if (s->timing_model.in_place) {
        WlLutPass *p = &s->lut_pass;
        *p = (WlLutPass) {
            .active = true, .y = lut->y, .uv = lut->uv, .width = lut->width,
            .height = lut->height, .pitch = lut->pitch, .begin_ns = now, .end_ns = end,
            .request = d->preview_request,
            .hash = s->lut_lifecycle.slots[d->preview_slot].grid_hash,
        };
        memcpy(p->grid, lut->data, sizeof(p->grid));
    }
    shown_picture_write(s, SHOWN_BY_DSP, lut->y, lut->uv, lut->height, lut->pitch, 2);
    zr_frame_event(s, "lut_fetch", lut->y, lut->uv, lut->width, lut->height, lut->pitch, 2,
                   d->preview_slot, d->preview_request, d->lut_grid);
    dsp_lut_grid_event(s, "lut_grid_read", d, s->lut_lifecycle.slots[d->preview_slot].grid_hash);
    timer_mod(d->init_timer, now + nikon_tm_reply_delay(&s->timing_model, end - now));
}

/* The DSP core lost its state: nothing it was doing can be used any more. What is
 * in RAM stays, so the record of the scaler's writes stays too. */
static void dsp_preview_forget(NikonZ9State *s, WlDspBootChannel *d)
{
    dsp_pass_advance(s);
    s->lut_pass.active = false;
    zr_frame_event(s, "reset", 0, 0, 0, 0, 0, 0, -1, 0, 0);
    memset(s->preview_luts, 0, sizeof(s->preview_luts));
    memset(s->timing_model.pass, 0, sizeof(s->timing_model.pass));
    nikon_lut_lc_on_dsp_fail(&s->lut_lifecycle, d->preview_request);
    d->preview_request = 0;
    d->lut_unread = false;
    nikon_lut_lc_reset_bindings(&s->lut_lifecycle);
}
/* C2.00 DSPS0 0x26, two in-place preview descriptors and an RGB grid.
 * Only model LCD transfer. Never modify guest video, encoder or raw data. */
static bool dsp_preview_submit(NikonZ9State *s, WlDspBootChannel *d,
                               const uint32_t *words, uint32_t written)
{
    uint8_t src[136], dst[68];
    uint64_t a, b, y, uv, grid;
    uint32_t bytes;
    const unsigned lut_bytes = WL_LUT_BYTES;
    if (written != 15 || words[3] || d->channel || d->init_scheduled ||
        d->init_ready || d->rx_is_init || d->correction.queued || d->correction.rx ||
        !dsp_session_ram_address(s, 0, words[1], sizeof(src), &a) ||
        !dsp_session_ram_address(s, 0, words[2], sizeof(dst), &b) ||
        dsp_session_overlap(a, sizeof(src), b, sizeof(dst)) ||
        address_space_read(&address_space_memory, a, MEMTXATTRS_UNSPECIFIED,
                           src, sizeof(src)) != MEMTX_OK ||
        address_space_read(&address_space_memory, b, MEMTXATTRS_UNSPECIFIED,
                           dst, sizeof(dst)) != MEMTX_OK) {
        return false;
    }
    unsigned w = ldl_le_p(src + 32), h = ldl_le_p(src + 36);
    unsigned pitch = ldl_le_p(src + 40);
    if (!w || !h || ((w | h) & 1) || w > 1280 || h > 800 ||
        pitch < w || pitch > 2048 || ldl_le_p(src + 44) != pitch ||
        memcmp(src, dst, 48) || ldl_le_p(src + 4) || ldl_le_p(src + 12) ||
        ldl_le_p(src + 132)) {
        return false;
    }
    bytes = pitch * h;
    if (!dsp_session_ram_address(s, 0, ldl_le_p(src), bytes, &y) ||
        !dsp_session_ram_address(s, 0, ldl_le_p(src + 8), bytes / 2, &uv) ||
        !dsp_session_ram_address(s, 0, ldl_le_p(src + 128), lut_bytes, &grid) ||
        dsp_session_overlap(y, bytes, uv, bytes / 2) ||
        dsp_session_overlap(y, bytes, grid, lut_bytes) ||
        dsp_session_overlap(uv, bytes / 2, grid, lut_bytes)) {
        return false;
    }
    WlPreviewLut *lut = &s->preview_luts[preview_lut_slot(s->preview_luts,
                                                          ARRAY_SIZE(s->preview_luts), y)];
    zr_frame_event(s, "replace", y, uv, w, h, pitch, 2,
                   lut - s->preview_luts, 0, 0);
    uint64_t passed = lut->y == y && lut->uv == uv ? lut->generation : 0;
    lut->y = 0;
    lut->request = 0;
    d->preview_slot = (unsigned)(lut - s->preview_luts);
    memset(&s->lut_lifecycle.slots[d->preview_slot], 0, sizeof(NikonLutSlotMeta));
    if (address_space_read(&address_space_memory, grid, MEMTXATTRS_UNSPECIFIED,
                           lut->data, lut_bytes) != MEMTX_OK) {
        return false;
    }
    if (s->cache_coherency.enabled && !s->timing_model.enabled) {
        dsp_preview_check_bank(s, grid, lut);
    }
    lut->y = y;
    lut->uv = uv;
    lut->frame = s->raw_pipeline_frames;
    lut->pitch = pitch;
    lut->width = w;
    lut->height = h;
    lut->generation = s->preview_history.enabled ?
        preview_generation(&s->preview_history, lut) : 0;
    d->preview_request = lut->request = ++s->preview_requests;
    {
        uint32_t fw_route = 0, fw_select = 0;
        bool fw_valid = nikon_read_fw_lut_ctrl(s, &fw_route, &fw_select);
        nikon_observe_lut_banks(s, fw_valid, fw_select);
        nikon_lut_lc_on_dsp_submit(&s->lut_lifecycle,
                                   (unsigned)(lut - s->preview_luts),
                                   s->raw_pipeline_frames, lut->generation,
                                   s->preview_requests, grid,
                                   lut->data, lut_bytes,
                                   fw_valid, fw_route, fw_select);
        d->lut_fw_valid = fw_valid;
        d->lut_fw_route = fw_route;
        d->lut_fw_select = fw_select;
    }
    zr_frame_event(s, "lut", y, uv, w, h, pitch, 2,
                   lut - s->preview_luts, s->preview_requests, grid);
    d->init_is_correction = false;
    d->init_opcode = words[0];
    d->init_group = 0;
    d->init_parameter = a;
    d->init_workspace = 0;
    d->init_workspace_bytes = 0;
    d->init_reject_code = 0;
    d->init_requests++;
    d->init_scheduled = true;
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t start = now + nikon_tf_dsp_stall(&s->timing_fault, d->preview_request);
    d->lut_grid = grid;
    if (!s->timing_model.enabled && !s->lut_detector_off) {     /* read right at submission */
        zr_frame_event(s, "lut_fetch", y, uv, w, h, pitch, 2, d->preview_slot, d->preview_request, grid);
    }
    lv_flag_event(s, 1);
    /* the hash of the submission above */
    dsp_lut_grid_event(s, "lut_grid", d, s->lut_lifecycle.slots[d->preview_slot].grid_hash);
    if (s->timing_model.enabled) {
        /* A second pass over the same picture applies the table twice in RAM. */
        s->timing_model.repeated_passes += passed && passed == lut->generation;
        d->lut_unread = true;
        s->timing_model.pass[d->preview_slot] =
            (NikonTmPass) { d->preview_request, UINT64_MAX - 1, UINT64_MAX };
        timer_mod(d->init_timer, start + nikon_tm_dsp_start(&s->timing_model));
        return true;
    }
    shown_picture_write(s, SHOWN_BY_DSP, y, uv, h, pitch, 2);
    timer_mod(d->init_timer, nikon_tf_aim(&s->timing_fault, d->preview_request, start,
        start + nikon_tf_dsp_lut_delay(&s->timing_fault, WL_DSP_BOOT_DELAY_NS),
        dsp_next_scan(s), dsp_scan_period(s)));
    return true;
}
static bool dsp_correction_submit(NikonZ9State *s, WlDspBootChannel *d,
                                  const uint32_t *words, uint32_t written)
{
    WlCorrectionWork *c = &d->correction; c->reject = 1;
    memcpy(d->init_debug_window, s->bus_windows[3 + d->channel][1][0], sizeof(d->init_debug_window));
    if (!s->dsp_correction_init_model || d->channel || written != 15 ||
            (words[2] && !(s->zr_photo_capture_model && words[0] == 6)) || words[3] ||
            d->init_scheduled || d->init_ready || d->rx_is_init || c->queued || c->rx) { return false; }
    if (words[0] == 1) {
        c->reject = 2;
        if (!c->configured) { return false; }
    } else if (words[0] == 6) {
        /* P11 ZR PHOTO still capture: after the single RAW frame reaches RAM
         * (d980 401e) the original pipeline sends opcode4 (RAM-source init,
         * accepted above) and then opcode6 to DSPS0 with two descriptor
         * blocks (words1/2). Functional contract only (zr-photo-capture-model):
         * require a configured session, log both blocks and reply success.
         * No vendor pixel correction runs; the RAW frame is left unchanged. */
        uint8_t blocks[2][0x80];
        uint64_t addr[2];
        c->reject = 20;
        if (!c->configured) { return false; }
        for (unsigned i = 0; i < 2; i++) {
            if (!dsp_session_ram_address(s, 0, words[1 + i], sizeof(blocks[i]), &addr[i]) ||
                    address_space_read(&address_space_memory, addr[i], MEMTXATTRS_UNSPECIFIED,
                        blocks[i], sizeof(blocks[i])) != MEMTX_OK) { return false; }
            fprintf(stderr, "ZR_PHOTO_CPC6 block%u local=%x phys=%" PRIx64 ":", i, words[1 + i], addr[i]);
            for (unsigned k = 0; k < sizeof(blocks[i]); k += 4) {
                fprintf(stderr, " %08x", ldl_le_p(blocks[i] + k));
            }
            fputc('\n', stderr);
        }
        c->photo_runs++;
    } else if (words[0] == 0) {
        uint8_t header[WL_CPC_PARAMETER_BYTES], payload[WL_CPC_CALIBRATION_BYTES];
        uint64_t parameter, calibration;
        c->reject = 3;
        if (!dsp_session_ram_address(s, 0, words[1], sizeof(header), &parameter) ||
                address_space_read(&address_space_memory, parameter, MEMTXATTRS_UNSPECIFIED,
                    header, sizeof(header)) != MEMTX_OK) { return false; }
        c->reject = 4;
        uint64_t local = ldq_le_p(header);
        if (local > UINT32_MAX || ldl_le_p(header + 32) != sizeof(payload) ||
                ldl_le_p(header + 36) != 1 || ldl_le_p(header + 40) != sizeof(payload) ||
                ldl_le_p(header + 52) != 16 || ldq_le_p(header + 56) != UINT64_C(0xe0000000) ||
                ldl_le_p(header + 108) != 1 || ldl_le_p(header + 128)) { return false; }
        for (unsigned i = 8; i < 32; i++) { if (header[i]) { return false; } }
        for (unsigned i = 44; i < 52; i++) { if (header[i]) { return false; } }
        for (unsigned i = 64; i < 88; i++) { if (header[i]) { return false; } }
        for (unsigned i = 100; i < 108; i++) { if (header[i]) { return false; } }
        for (unsigned i = 112; i < 124; i++) { if (header[i]) { return false; } }
        uint32_t w = ldl_le_p(header + 88), h = ldl_le_p(header + 92), pitch = ldl_le_p(header + 96);
        uint64_t bytes = (uint64_t)pitch * h;
        c->reject = 5;
        if (w < 4 || h < 4 || w > 16384 || h > 16384 || pitch < w || pitch > 4 * w + 512 ||
                bytes > 512 * MiB || bytes != ldl_le_p(header + 124)) { return false; }
        c->reject = 6;
        if (!dsp_session_ram_address(s, 0, local, sizeof(payload), &calibration) ||
                dsp_session_overlap(parameter, sizeof(header), calibration, sizeof(payload)) ||
                address_space_read(&address_space_memory, calibration, MEMTXATTRS_UNSPECIFIED,
                    payload, sizeof(payload)) != MEMTX_OK) { return false; }
        /* Clamp the count to the actual50-record packet bound. Each accepted
         * coordinate produces an owned numerical neighbor plan at completion. */
        c->reject = 7;
        unsigned count = MIN(lduw_le_p(payload), 50);
        for (unsigned i = 0; i < count; i++) {
            if (lduw_le_p(payload + 2 + i * 30) >= w ||
                    lduw_le_p(payload + 4 + i * 30) >= h) { return false; }
        }
        memcpy(c->parameters, header, sizeof(header)); memcpy(c->payload, payload, sizeof(payload));
        c->parameter = parameter; c->calibration = calibration;
        c->width = w; c->height = h; c->stride = pitch; c->frame_bytes = bytes;
        c->raw_count = lduw_le_p(payload);
        c->parameter_crc = crc32(0, header, sizeof(header));
        c->calibration_crc = crc32(0, payload, sizeof(payload));
    } else if (words[0] == 4) {
        /* ZR R3D zoom view (lever -> LV mode 3, 12-bit RAW frame in RAM):
         * original 0x4106adfc -> q_req 0x40e97f64 sends opcode4 to DSPS0.
         * Same two-descriptor parameter block as opcode0 (0x40e98d2c
         * translates both), but the frame source at +56 is a RAM-local
         * address instead of the streaming token, the calibration table
         * is larger (+32, 4512 B) and +108/+124 are zero. Functional
         * contract only: validate, take the same neighbor plan and reply
         * success; no vendor pixel arithmetic runs. */
        uint8_t header[WL_CPC_PARAMETER_BYTES], payload[WL_CPC_CALIBRATION_BYTES];
        uint64_t parameter, calibration, frame;
        c->reject = 13;
        if (!dsp_session_ram_address(s, 0, words[1], sizeof(header), &parameter) ||
                address_space_read(&address_space_memory, parameter, MEMTXATTRS_UNSPECIFIED,
                    header, sizeof(header)) != MEMTX_OK) { return false; }
        c->reject = 14;
        uint64_t local = ldq_le_p(header), source = ldq_le_p(header + 56);
        uint32_t table = ldl_le_p(header + 32);
        if (local > UINT32_MAX || source > UINT32_MAX || table < 2 || table > 0x4000 ||
                ldl_le_p(header + 36) != 1 || ldl_le_p(header + 40) != table ||
                ldl_le_p(header + 52) != 16) { return false; }
        uint32_t w = ldl_le_p(header + 88), h = ldl_le_p(header + 92), pitch = ldl_le_p(header + 96);
        uint64_t bytes = (uint64_t)pitch * h;
        c->reject = 15;
        if (w < 4 || h < 4 || w > 16384 || h > 16384 || pitch < w || pitch > 4 * w + 512 ||
                bytes > 512 * MiB) { return false; }
        c->reject = 16;
        uint32_t take = MIN(table, (uint32_t)sizeof(payload));
        memset(payload, 0, sizeof(payload));
        if (!dsp_session_ram_address(s, 0, local, table, &calibration) ||
                dsp_session_overlap(parameter, sizeof(header), calibration, table) ||
                address_space_read(&address_space_memory, calibration, MEMTXATTRS_UNSPECIFIED,
                    payload, take) != MEMTX_OK) { return false; }
        c->reject = 17;
        if (source != 0xe0000000 && source != local &&
                !dsp_session_ram_address(s, 0, source, 4, &frame)) { return false; }
        /* Records beyond the owned frame are not planned (they keep the
         * table untouched); clamp count to the 50 planned records. */
        unsigned count = MIN(lduw_le_p(payload), 50);
        for (unsigned i = 0; i < count; i++) {
            if (lduw_le_p(payload + 2 + i * 30) >= w || lduw_le_p(payload + 4 + i * 30) >= h) {
                count = i; break;
            }
        }
        memcpy(c->parameters, header, sizeof(header)); memcpy(c->payload, payload, sizeof(payload));
        c->parameter = parameter; c->calibration = calibration;
        c->width = w; c->height = h; c->stride = pitch; c->frame_bytes = bytes;
        c->raw_count = count;
        c->parameter_crc = crc32(0, header, sizeof(header));
        c->calibration_crc = crc32(0, payload, sizeof(payload));
        c->zoom_requests++;
        fprintf(stderr, "Z9_DSP_CPC_OPCODE4 requests=%" PRIu64 " %ux%u pitch=%x table=%u; R3D zoom correction init\n",
                c->zoom_requests, w, h, pitch, table);
    } else { c->reject = 8; return false; }
    c->reject = 0; c->opcode = words[0]; c->queued = true; c->requests++;
    d->init_is_correction = true;
    d->init_opcode = words[0]; d->init_group = 0;
    d->init_parameter = c->parameter; d->init_workspace = 0; d->init_workspace_bytes = 0;
    d->init_configured = false; d->init_requests++; d->init_scheduled = true;
    timer_mod(d->init_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + WL_DSP_BOOT_DELAY_NS);
    return true;
}
static void dsp_motion_try_reply(WlDspBootChannel *d)
{
    WlMotionJob *m = &d->motion;
    if (!m->ready || d->reset_held || d->rx_pending || d->tx_scheduled ||
            d->tx_pending || d->claims[d->tx_slot] || d->claims[0]) { return; }
    memset(d->rx, 0, sizeof(d->rx));
    d->rx[0] = m->opcode; d->rx[2] = m->group;
    d->rx_pending = m->rx = true; m->ready = false; m->replies++;
    dsp_boot_irq_update(d);
}
/* The windows of one tracker job. Windows 0..4 belong to the first target and use mode
 * +6 and the image at +8; window 5 belongs to the second one (mode +7, image at +0x10).
 * What a target looks like is kept in the first buffer of its result entry, in our own
 * format: only this device reads it. */
static bool dsp_tracker_run(NikonZ9State *s, WlMotionJob *m)
{
    uint8_t request[WL_TRACKER_REQUEST_BYTES], result[WL_TRACKER_RESULT_BYTES];
    g_autofree int16_t *model = g_new(int16_t, DSP_TRACK_CELLS), *map = g_new(int16_t, DSP_TRACK_CELLS);
    if (address_space_read(&address_space_memory, m->config, MEMTXATTRS_UNSPECIFIED,
                           request, sizeof(request)) != MEMTX_OK ||
        address_space_read(&address_space_memory, m->result, MEMTXATTRS_UNSPECIFIED,
                           result, sizeof(result)) != MEMTX_OK) { return false; }
    unsigned count = ldl_le_p(request), second = request[7] != DSP_TRACK_NONE;
    if (count > 6 || count < second) { return false; }
    m->features = m->tracks = m->inliers = 0;
    for (unsigned part = 0; part < 2; part++) {
        unsigned mode = request[6 + part], windows = part ? second : count - second;
        uint64_t image;
        if (mode == DSP_TRACK_NONE || !windows) { continue; }
        if (mode < DSP_TRACK_LEARN || mode > DSP_TRACK_NONE) { return false; }
        DspTrackImage im = { NULL, m->width, m->height, m->stride };
        g_autofree uint8_t *pixels = g_malloc(im.stride * im.height);
        if (ldq_le_p(request + 8 + 8 * part) > UINT32_MAX ||
            !dsp_session_ram_address(s, 1, ldq_le_p(request + 8 + 8 * part), im.stride * im.height, &image) ||
            address_space_read(&address_space_memory, image, MEMTXATTRS_UNSPECIFIED,
                               pixels, im.stride * im.height) != MEMTX_OK) { return false; }
        im.pixels = pixels;
        for (unsigned i = part ? 5 : 0; windows--; i++) {
            const uint8_t *r = request + 0x28 + 8 * i;
            uint8_t *entry = result + 0x38 * i;
            uint64_t kept, response;
            uint32_t bytes = DSP_TRACK_CELLS * sizeof(*model);
            DspTrackWindow w = { lduw_le_p(r), lduw_le_p(r + 2), (int16_t)lduw_le_p(r + 4), (int16_t)lduw_le_p(r + 6) };
            if (ldq_le_p(entry) > UINT32_MAX || ldq_le_p(entry + 0x20) > UINT32_MAX ||
                !dsp_session_ram_address(s, 1, ldq_le_p(entry), bytes, &kept) ||
                !dsp_session_ram_address(s, 1, ldq_le_p(entry + 0x20), bytes, &response) ||
                address_space_read(&address_space_memory, kept, MEMTXATTRS_UNSPECIFIED,
                                   model, bytes) != MEMTX_OK) { return false; }
            if (mode == DSP_TRACK_SEARCH) {
                DspTrackMatch at = dsp_track_search(&im, &w, model, map);
                stw_le_p(entry + 0x28, at.x); stw_le_p(entry + 0x2a, at.y);
                stl_le_p(entry + 0x2c, at.score);
                m->tracks++; m->inliers += at.score > 0;
                if (address_space_write(&address_space_memory, response, MEMTXATTRS_UNSPECIFIED,
                                        map, bytes) != MEMTX_OK) { return false; }
            } else {
                bool known = dsp_track_learn(&im, &w, model,
                                             mode == DSP_TRACK_LEARN ? 4096 : lduw_le_p(request + 4));
                stw_le_p(entry + 0x28, w.x); stw_le_p(entry + 0x2a, w.y);
                stw_le_p(entry + 0x34, known);
                m->features += known;
                if (address_space_write(&address_space_memory, kept, MEMTXATTRS_UNSPECIFIED,
                                        model, bytes) != MEMTX_OK) { return false; }
            }
        }
    }
    stw_le_p(result + WL_TRACKER_VALID_OFFSET, 1);
    return address_space_write(&address_space_memory, m->result, MEMTXATTRS_UNSPECIFIED,
                               result, sizeof(result)) == MEMTX_OK;
}
static void dsp_motion_complete(void *opaque)
{
    WlDspBootChannel *d = opaque; WlMotionJob *m = &d->motion;
    if (!m->scheduled || d->reset_held) { return; }
    if (m->opcode == WL_TRACKER_OPCODE) {
        m->scheduled = false;
        if (!dsp_tracker_run(d->owner, m)) {
            unknown_access(d->owner, wl_dsp_mailboxes[d->channel] + 0x108, 1, 4, true);
            return;
        }
        m->completed++; m->bytes_written += WL_TRACKER_RESULT_BYTES;
        m->dx = m->dy = 0; m->result_crc = 0;
        m->ready = true;
        dsp_motion_try_reply(d);
        return;
    }
    if (m->opcode == 0x18) {
        WlMovingWork *w = &m->moving;
        static const unsigned bpp[8] = {1, 1, 4, 2, 2, 2, 2, 2};
        uint8_t planes[8][4096], tail[16], scratch[2048];
        moving_compute(w, planes, tail, scratch);
        uint64_t written = 0;
        for (unsigned plane = 0; plane < 8; plane++) {
            for (unsigned row = 0; row < 32; row++) {
                unsigned bytes = 32 * bpp[plane];
                if (address_space_write(&address_space_memory,
                        w->destinations[plane] + row * w->pitches[plane], MEMTXATTRS_UNSPECIFIED,
                        planes[plane] + row * bytes, bytes) != MEMTX_OK) { goto moving_failed; }
                written += bytes;
            }
        }
        if (address_space_write(&address_space_memory, w->workspace, MEMTXATTRS_UNSPECIFIED,
                scratch, sizeof(scratch)) != MEMTX_OK ||
            address_space_write(&address_space_memory, m->result + 0xc0, MEMTXATTRS_UNSPECIFIED,
                tail, sizeof(tail)) != MEMTX_OK) { goto moving_failed; }
        m->result_crc = crc32(0, tail, sizeof(tail));
        for (unsigned i = 0; i < 2; i++) { g_free(w->input[i]); w->input[i] = NULL; }
        m->completed++; m->bytes_read += m->input_bytes;
        m->bytes_written += written + sizeof(scratch) + sizeof(tail);
        m->features = w->valid_cells; m->tracks = w->foreground_cells;
        m->inliers = 0; m->dx = m->dy = 0;
        m->scheduled = false; m->ready = true;
        dsp_motion_try_reply(d);
        return;
moving_failed:
        m->scheduled = false;
        for (unsigned i = 0; i < 2; i++) { g_free(w->input[i]); w->input[i] = NULL; }
        unknown_access(d->owner, wl_dsp_mailboxes[d->channel] + 0x108, 1, 4, true);
        return;
    }
    uint8_t result[WL_MOTION_RESULT_BYTES] = {0};
    motion_compute(m, result);
    if (address_space_write(&address_space_memory, m->result, MEMTXATTRS_UNSPECIFIED,
            result, m->result_bytes) != MEMTX_OK) {
        m->scheduled = false;
        unknown_access(d->owner, wl_dsp_mailboxes[d->channel] + 0x108, 1, 4, true);
        return;
    }
    m->result_crc = crc32(0, result, m->result_bytes);
    m->completed++; m->bytes_read += m->input_bytes; m->bytes_written += m->result_bytes;
    m->scheduled = false; m->ready = true;
    dsp_motion_try_reply(d);
}
static bool dsp_motion_submit(NikonZ9State *s, WlDspBootChannel *d,
                               const uint32_t *words, uint32_t written)
{
    WlMotionJob *m = &d->motion; m->reject = 1;
    if (!s->dsp_motion_functional_model || d->channel != 1 || written != 0xf ||
            words[3] > 1 || m->scheduled || m->ready || m->rx ||
            d->init_scheduled || d->init_ready || d->rx_is_init || !d->init_configured) { return false; }
    unsigned config_bytes = words[0] == 0x1a ? 0xd0 : 0x80;
    unsigned result_bytes = words[0] == 0x1a ? WL_MOTION_RESULT_BYTES : 4;
    uint64_t config, result, source, workspace;
    uint8_t data[0xd0];
    m->reject = 2;
    if ((words[0] != 0x1a && words[0] != 0x1b) ||
            !dsp_session_ram_address(s, 1, words[1], config_bytes, &config) ||
            !dsp_session_ram_address(s, 1, words[2], result_bytes, &result) ||
            address_space_read(&address_space_memory, config, MEMTXATTRS_UNSPECIFIED,
                data, config_bytes) != MEMTX_OK) { return false; }
    unsigned width = ldl_le_p(data + 8), height = ldl_le_p(data + 12), stride = ldl_le_p(data + 16);
    uint64_t image_bytes = (uint64_t)stride * height;
    m->reject = 3;
    if (width < 16 || height < 16 || width > 4096 || height > 4096 ||
            stride < width || stride > 8192 || image_bytes > 8 * MiB ||
            ldl_le_p(data + 0x14) || ldq_le_p(data) > UINT32_MAX ||
            ldq_le_p(data + 0x18) > UINT32_MAX || ldq_le_p(data + 0x20) != WL_DSP_SESSION_WORKSPACE_BYTES) {
        return false;
    }
    m->reject = 4;
    if (!dsp_session_ram_address(s, 1, ldq_le_p(data), image_bytes, &source) ||
            !dsp_session_ram_address(s, 1, ldq_le_p(data + 0x18), WL_DSP_SESSION_WORKSPACE_BYTES, &workspace) ||
            workspace != d->init_workspace) { return false; }
    uint64_t addresses[] = {config, source, workspace, result};
    uint32_t sizes[] = {config_bytes, image_bytes, WL_DSP_SESSION_WORKSPACE_BYTES, result_bytes};
    m->reject = 5;
    for (unsigned i = 0; i < 4; i++) {
        for (unsigned j = i + 1; j < 4; j++) {
            if (dsp_session_overlap(addresses[i], sizes[i], addresses[j], sizes[j])) {
                /* P11: the PHOTO capture 0x1a job names its source image inside
                 * the session workspace (source == workspace). The functional
                 * 0x1a backend copies the source at submit and writes only the
                 * result, so this aliasing is harmless; accept it opt-in. */
                if (s->zr_photo_capture_model && i == 1 && j == 2 && source == workspace) {
                    continue;
                }
                if (s->zr_photo_capture_model) {
                    fprintf(stderr, "ZR_PHOTO_MOTION_OVERLAP %u/%u config=%" PRIx64 " source=%" PRIx64
                            " workspace=%" PRIx64 " result=%" PRIx64 " %ux%u stride=%u\n", i, j,
                            config, source, workspace, result, width, height, stride);
                }
                return false;
            }
        }
    }
    m->reject = 6;
    uint8_t *input = g_malloc(image_bytes);
    if (address_space_read(&address_space_memory, source, MEMTXATTRS_UNSPECIFIED,
            input, image_bytes) != MEMTX_OK) { g_free(input); return false; }
    m->input = input; m->input_crc = crc32(0, input, image_bytes);
    m->config = config; m->source = source; m->result = result; m->workspace = workspace;
    m->width = width; m->height = height; m->stride = stride;
    m->input_bytes = image_bytes; m->result_bytes = result_bytes;
    m->opcode = words[0]; m->group = words[3]; m->reject = 0;
    m->requests++; m->scheduled = true;
    /* Functional host job deadline, independent of CEVA instruction/pause
     * timing. TX confirmation remains transport, never numerical completion. */
    timer_mod(m->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + WL_DSP_BOOT_DELAY_NS);
    return true;
}
/* DSPS1 opcode 0x16: subject tracker. The C2.00 caller (ZR 41202c74 and
 * 41202e00) queues it behind the motion jobs of the same channel and waits up
 * to 30 s for the reply, so a dropped message holds live view, REC start and
 * REC stop, and a timed-out job is later completed on a reused stack frame.
 *
 * words[1] -> {u64 request, u64 0x58, u8 step}, words[2] -> {u64 result,
 * u64 0x158}. The request names 1..6 windows (u16 w, h, centre x, centre y from +0x28)
 * in 8-bit images (+8 and +0x10 address, +0x18 w/h, +0x1c stride). The caller clears the u16
 * at result+0x150 before submitting and treats only 1 as a usable response.
 *
 * The job is worked out by nikon-dsp-tracker.h when its time is up. */
static bool dsp_tracker_submit(NikonZ9State *s, WlDspBootChannel *d,
                               const uint32_t *words, uint32_t written)
{
    WlMotionJob *m = &d->motion;
    uint8_t in[0x18], out[0x10], request[WL_TRACKER_REQUEST_BYTES];
    uint64_t config, reply, source, result;
    m->reject = 32;
    if (!s->dsp_motion_functional_model || d->channel != 1 || written != 15 ||
            words[3] > 1 || m->scheduled || m->ready || m->rx ||
            d->init_scheduled || d->init_ready || d->rx_is_init || !d->init_configured) { return false; }
    m->reject = 33;
    if (!dsp_session_ram_address(s, 1, words[1], sizeof(in), &config) ||
            !dsp_session_ram_address(s, 1, words[2], sizeof(out), &reply) ||
            address_space_read(&address_space_memory, config, MEMTXATTRS_UNSPECIFIED,
                in, sizeof(in)) != MEMTX_OK ||
            address_space_read(&address_space_memory, reply, MEMTXATTRS_UNSPECIFIED,
                out, sizeof(out)) != MEMTX_OK) { return false; }
    m->reject = 34;
    if (ldq_le_p(in) > UINT32_MAX || ldq_le_p(in + 8) != WL_TRACKER_REQUEST_BYTES ||
            ldq_le_p(out) > UINT32_MAX || ldq_le_p(out + 8) != WL_TRACKER_RESULT_BYTES ||
            !dsp_session_ram_address(s, 1, ldq_le_p(in), WL_TRACKER_REQUEST_BYTES, &config) ||
            !dsp_session_ram_address(s, 1, ldq_le_p(out), WL_TRACKER_RESULT_BYTES, &result) ||
            address_space_read(&address_space_memory, config, MEMTXATTRS_UNSPECIFIED,
                request, sizeof(request)) != MEMTX_OK) { return false; }
    unsigned count = ldl_le_p(request);
    unsigned width = lduw_le_p(request + 0x18), height = lduw_le_p(request + 0x1a);
    unsigned stride = lduw_le_p(request + 0x1c), first = request[6] == DSP_TRACK_NONE ? 0x10 : 8;
    /* A job may do nothing for both targets; its image addresses are then left over. */
    bool work = count && (request[6] != DSP_TRACK_NONE || request[7] != DSP_TRACK_NONE);
    m->reject = 35;
    if (count > 6 || (work && (!width || !height || stride < width ||
            ldq_le_p(request + first) > UINT32_MAX ||
            !dsp_session_ram_address(s, 1, ldq_le_p(request + first), stride * height, &source)))) {
        return false;
    }
    m->config = config; m->source = work ? source : 0; m->result = result; m->workspace = 0;
    m->width = width; m->height = height; m->stride = stride;
    m->input_bytes = 0; m->result_bytes = WL_TRACKER_RESULT_BYTES; m->input_crc = 0;
    m->opcode = words[0]; m->group = words[3]; m->reject = 0;
    m->requests++; m->tracker_requests++; m->scheduled = true;
    timer_mod(m->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + WL_DSP_BOOT_DELAY_NS);
    return true;
}
static bool dsp_moving_submit(NikonZ9State *s, WlDspBootChannel *d,
                              const uint32_t *words, uint32_t written)
{
    WlMotionJob *m = &d->motion;
    WlMovingWork work = {0};
    uint8_t input[0x50], output[0xd0];
    uint64_t config, result;
    static const unsigned bpp[8] = {1, 1, 4, 2, 2, 2, 2, 2};
    m->reject = 18;
    if (!s->dsp_motion_functional_model || d->channel != 1 || written != 15 ||
            words[0] != 0x18 || words[3] > 1 || m->scheduled || m->ready || m->rx ||
            d->init_scheduled || d->init_ready || d->rx_is_init ||
            !dsp_session_ram_address(s, 1, words[1], sizeof(input), &config) ||
            !dsp_session_ram_address(s, 1, words[2], sizeof(output), &result) ||
            address_space_read(&address_space_memory, config, MEMTXATTRS_UNSPECIFIED,
                input, sizeof(input)) != MEMTX_OK ||
            address_space_read(&address_space_memory, result, MEMTXATTRS_UNSPECIFIED,
                output, sizeof(output)) != MEMTX_OK) { return false; }
    m->reject = 19;
    work.center_x = ldl_le_p(input + 0x30); work.center_y = ldl_le_p(input + 0x34);
    work.workspace_bytes = ldl_le_p(input + 0x40);
    work.hint_x = (int16_t)lduw_le_p(input + 0x44);
    work.hint_y = (int16_t)lduw_le_p(input + 0x46);
    work.threshold = lduw_le_p(input + 0x48);
    if (work.center_x < 64 || work.center_y < 64 ||
            abs(work.hint_x) > 32 || abs(work.hint_y) > 32 ||
            !work.threshold || work.threshold > 255 ||
            lduw_le_p(input + 0x4a) || lduw_le_p(input + 0x4c) ||
            lduw_le_p(input + 0x4e) > 2 || work.workspace_bytes != 0x100000 ||
            ldq_le_p(input + 0x38) > UINT32_MAX ||
            !dsp_session_ram_address(s, 1, ldq_le_p(input + 0x38),
                work.workspace_bytes, &work.workspace)) { return false; }
    uint64_t addresses[13] = {config, result, work.workspace};
    uint32_t lengths[13] = {sizeof(input), sizeof(output), work.workspace_bytes};
    for (unsigned image = 0; image < 2; image++) {
        const uint8_t *p = input + image * 0x18;
        unsigned width = ldl_le_p(p + 8), height = ldl_le_p(p + 12), stride = ldl_le_p(p + 16);
        m->reject = 20;
        if (ldq_le_p(p) > UINT32_MAX || ldl_le_p(p + 20) ||
                width > 4096 || height > 4096 || width < 128 || height < 128 ||
                stride < width || stride > 8192 ||
                work.center_x > width - 64 || work.center_y > height - 64 ||
                (uint64_t)stride * height > 8 * MiB ||
                !dsp_session_ram_address(s, 1, ldq_le_p(p), stride * height,
                    &work.sources[image])) { return false; }
        work.widths[image] = width; work.heights[image] = height; work.strides[image] = stride;
        addresses[3 + image] = work.sources[image]; lengths[3 + image] = stride * height;
    }
    for (unsigned plane = 0; plane < 8; plane++) {
        const uint8_t *p = output + plane * 0x18;
        unsigned pitch = ldl_le_p(p + 16);
        m->reject = 21;
        if (ldq_le_p(p) > UINT32_MAX || ldl_le_p(p + 8) != 32 || ldl_le_p(p + 12) != 32 ||
                ldl_le_p(p + 20) || pitch < 32 * bpp[plane] || pitch > 512 ||
                !dsp_session_ram_address(s, 1, ldq_le_p(p), pitch * 32,
                    &work.destinations[plane])) { return false; }
        work.pitches[plane] = pitch;
        addresses[5 + plane] = work.destinations[plane]; lengths[5 + plane] = pitch * 32;
    }
    m->reject = 22;
    for (unsigned i = 0; i < 13; i++) {
        for (unsigned j = i + 1; j < 13; j++) {
            /* Two read-only input images may intentionally share storage. */
            if (i == 3 && j == 4) { continue; }
            if (dsp_session_overlap(addresses[i], lengths[i], addresses[j], lengths[j])) { return false; }
        }
    }
    m->reject = 23;
    uint32_t checksum = 0;
    for (unsigned image = 0; image < 2; image++) {
        work.input[image] = g_malloc(lengths[3 + image]);
        if (address_space_read(&address_space_memory, work.sources[image], MEMTXATTRS_UNSPECIFIED,
                work.input[image], lengths[3 + image]) != MEMTX_OK) {
            g_free(work.input[0]); g_free(work.input[1]); return false;
        }
        checksum = crc32(checksum, work.input[image], lengths[3 + image]);
    }
    m->moving = work; m->config = config; m->result = result; m->workspace = work.workspace;
    m->source = work.sources[0]; m->width = work.widths[0]; m->height = work.heights[0];
    m->stride = work.strides[0]; m->input_bytes = lengths[3] + lengths[4]; m->result_bytes = 0xd0;
    m->input_crc = checksum; m->opcode = words[0]; m->group = words[3]; m->reject = 0;
    m->requests++; m->scheduled = true;
    timer_mod(m->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + WL_DSP_BOOT_DELAY_NS);
    return true;
}
static bool dsp_session_program_address(NikonZ9State *s, unsigned channel,
                                        uint32_t local, uint32_t bytes, uint64_t *physical)
{
    /* Even low local addresses refer to the configured DSP RAM aperture.
     * Consume the actual caller-provided RAM bytes, not a similarly numbered
     * span in the low firmware ROM image. Native program RAM may differ. */
    return dsp_session_ram_address(s, channel, local, bytes, physical);
}
static void dsp_session_program_free(WlDspBootChannel *d)
{
    for (unsigned i = 0; i < 2; i++) {
        g_free(d->init_program[i]); d->init_program[i] = NULL;
        d->init_program_bytes[i] = d->init_crc[i] = 0;
    }
}
static void dsp_session_try_reply(WlDspBootChannel *d)
{
    if (!d->init_ready || d->reset_held || d->rx_pending || d->tx_scheduled ||
            d->tx_pending || d->claims[d->tx_slot] || d->claims[0]) { return; }
    memset(d->rx, 0, sizeof(d->rx));
    d->rx[0] = d->init_opcode;
    d->rx[1] = 0; /* This backend's actual initialized-session result. */
    d->rx[2] = d->init_group;
    d->rx_pending = d->rx_is_init = true;
    d->init_ready = false;
    d->init_replies++;
    if (d->init_is_correction) { d->correction.rx = true; d->correction.replies++; }
    dsp_boot_irq_update(d);
}
static void dsp_session_initialize(void *opaque)
{
    WlDspBootChannel *d = opaque;
    if (!d->init_scheduled || d->reset_held) { return; }
    bool lut_job = !d->channel && d->init_opcode == 0x26 && d->preview_request;
    if (lut_job && d->lut_unread) { dsp_preview_begin(d); return; }
    if (lut_job && d->owner->timing_fault.dsp_reset &&
        nikon_tf_hits(&d->owner->timing_fault, d->preview_request)) {
        d->owner->timing_fault.resets_injected++;
        dsp_preview_forget(d->owner, d);
        if (d->owner->timing_fault.dsp_reset == 2) {
            d->init_scheduled = false;
            d->init_cancelled++;
            return;
        }
    }
    if (lut_job) { dsp_pass_advance(d->owner); }
    if (d->init_is_correction) { correction_initialize(&d->correction); }
    /* Only the validated, owned initialization workspace is cleared. This
     * is a declared functional assumption, not reconstructed vendor code. */
    const uint8_t zeros[4096] = {0};
    uint32_t written = 0;
    while (written < d->init_workspace_bytes) {
        uint32_t amount = MIN((uint32_t)sizeof(zeros), d->init_workspace_bytes - written);
        if (address_space_write(&address_space_memory, d->init_workspace + written,
                MEMTXATTRS_UNSPECIFIED, zeros, amount) != MEMTX_OK) {
            d->init_scheduled = false;
            unknown_access(d->owner, wl_dsp_mailboxes[d->channel] + 0x108, 1, 4, true);
            return;
        }
        written += amount;
    }
    d->init_scheduled = false;
    d->init_configured = d->init_ready = true;
    d->init_completed++;
    if (!d->channel && d->init_opcode == 0x26 && d->preview_request) {
        NikonZ9State *s = d->owner;
        if (nikon_lut_lc_on_dsp_complete(&s->lut_lifecycle,
                                         d->preview_slot, d->preview_request)) {
            WlPreviewLut *lut = &s->preview_luts[d->preview_slot];
            zr_frame_event(s, "lut_done", lut->y, lut->uv, lut->width, lut->height,
                           lut->pitch, 2, d->preview_slot, d->preview_request,
                           s->lut_lifecycle.slots[d->preview_slot].grid_addr);
            dsp_lut_grid_done(s, d);
            NikonTimingFaultState *tf = &s->timing_fault;
            if (tf->handover_stall_ns && nikon_tf_hits(tf, d->preview_request) &&
                s->engine1548_last_frame_has_video) {
                uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                s->handover_until_ns = now + tf->handover_stall_ns;
                s->handover_y = s->engine1548_video_y;
                s->handover_uv = s->engine1548_video_uv;
                tf->handover_stalls_injected++;
                zr_frame_event(s, "handover_stall", s->handover_y, s->handover_uv, 0, 0, 0, 0,
                               d->preview_slot, d->preview_request, tf->handover_stall_ns);
            }
            if (tf->recycle_plane && nikon_tf_hits(tf, d->preview_request)) {
                /* Bookkeeping only: the bytes of the plane stay. */
                uint64_t plane = tf->recycle_plane == 1 ? lut->y : lut->uv;
                preview_invalidate(&s->preview_history, plane, plane,
                                   lut->height / 2, lut->pitch, 1);
                tf->recycles_injected++;
                zr_frame_event(s, "recycle", lut->y, lut->uv, lut->width, lut->height,
                               lut->pitch, 2, d->preview_slot, d->preview_request,
                               tf->recycle_plane);
            }
        }
        d->preview_request = 0;
    }
    dsp_session_try_reply(d);
}
static bool dsp_session_submit(NikonZ9State *s, WlDspBootChannel *d,
                               const uint32_t *words, uint32_t written_mask)
{
    if (!s->dsp_session_init_model) { return true; }
    d->init_reject_code = 1;
    memcpy(d->init_debug_window, s->bus_windows[3 + d->channel][1][0], sizeof(d->init_debug_window));
    if (written_mask != 0xf || words[2] || words[3] > 1 || d->init_scheduled ||
            d->init_ready || d->rx_is_init || d->motion.scheduled || d->motion.ready || d->motion.rx) { return false; }
    uint64_t parameter = 0, workspace = 0, programs[2] = {0};
    uint32_t capacity = 0, lengths[2] = {0}, checksums[2] = {0};
    uint8_t *copies[2] = {NULL};
    if (d->channel == 1 && words[0] == 0x19) {
        d->init_reject_code = 2;
        capacity = WL_DSP_SESSION_WORKSPACE_BYTES;
        /* Z9 40fe6b2c / ZR411d6274 separate a44e00 DSP prefix from
         * the CPU-owned12040-byte tail in the56e40 allocation. */
        if (!dsp_session_ram_address(s, 1, words[1], WL_DSP_SESSION_ALLOCATION_BYTES, &workspace)) { return false; }
        parameter = workspace;
    } else if (d->channel == 2 && words[0] == 0x1d) {
        d->init_reject_code = 3;
        uint8_t header[0x48];
        if (!dsp_session_ram_address(s, 2, words[1], sizeof(header), &parameter) ||
                address_space_read(&address_space_memory, parameter, MEMTXATTRS_UNSPECIFIED,
                    header, sizeof(header)) != MEMTX_OK) { return false; }
        d->init_debug_parameter = parameter;
        for (unsigned i = 0; i < 9; i++) { d->init_debug_header[i] = ldq_le_p(header + i * 8); }
        d->init_reject_code = 4;
        if (ldl_le_p(header) != 0x10800 ||
                ldl_le_p(header + 4) || ldq_le_p(header + 0x28) || ldq_le_p(header + 0x30) ||
                ldl_le_p(header + 0x44) || ldl_le_p(header + 0x10 + 4) ||
                ldl_le_p(header + 0x20 + 4) || ldl_le_p(header + 0x40) != WL_DSP_MODULE_WORKSPACE_BYTES) {
            return false;
        }
        capacity = WL_DSP_MODULE_WORKSPACE_BYTES;
        d->init_reject_code = 5;
        uint64_t local_workspace = ldq_le_p(header + 0x38);
        if (local_workspace > UINT32_MAX ||
                !dsp_session_ram_address(s, 2, local_workspace, capacity, &workspace) ||
                dsp_session_overlap(parameter, sizeof(header), workspace, capacity)) { return false; }
        for (unsigned i = 0; i < 2; i++) {
            d->init_reject_code = 6;
            uint64_t local = ldq_le_p(header + 8 + i * 0x10);
            lengths[i] = ldl_le_p(header + 0x10 + i * 0x10);
            if (local > UINT32_MAX || !lengths[i] || lengths[i] > 16 * MiB ||
                    !dsp_session_program_address(s, 2, local, lengths[i], &programs[i]) ||
                    dsp_session_overlap(programs[i], lengths[i], workspace, capacity) ||
                    dsp_session_overlap(programs[i], lengths[i], parameter, sizeof(header))) {
                goto invalid;
            }
        }
        d->init_reject_code = 7;
        if (dsp_session_overlap(programs[0], lengths[0], programs[1], lengths[1])) { goto invalid; }
        for (unsigned i = 0; i < 2; i++) {
            d->init_reject_code = 8 + i;
            copies[i] = g_malloc(lengths[i]);
            if (address_space_read(&address_space_memory, programs[i], MEMTXATTRS_UNSPECIFIED,
                    copies[i], lengths[i]) != MEMTX_OK) { goto invalid; }
            bool nonzero = false;
            for (uint32_t k = 0; k < lengths[i]; k++) { nonzero |= copies[i][k] != 0; }
            d->init_reject_code = 10 + i;
            if (!nonzero) { goto invalid; }
            checksums[i] = crc32(0, copies[i], lengths[i]);
        }
    } else { d->init_reject_code = 12; return false; }
    d->init_reject_code = 0;
    d->init_is_correction = false;
    if (d->channel == 1 && words[0] == 0x19) { motion_job_reset(&d->motion); }
    dsp_session_program_free(d);
    for (unsigned i = 0; i < 2; i++) {
        d->init_program[i] = copies[i]; d->init_program_bytes[i] = lengths[i]; d->init_crc[i] = checksums[i];
    }
    d->init_parameter = parameter;
    d->init_workspace = workspace;
    d->init_workspace_bytes = capacity;
    d->init_opcode = words[0]; d->init_group = words[3];
    d->init_configured = false;
    d->init_requests++;
    d->init_scheduled = true;
    timer_mod(d->init_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + WL_DSP_BOOT_DELAY_NS);
    return true;
invalid:
    g_free(copies[0]); g_free(copies[1]);
    return false;
}
static bool dsp_channel0_submit(NikonZ9State *s, WlDspBootChannel *d,
                                const uint32_t *words, uint32_t written)
{
    if (words[0] == 0x26) { return dsp_preview_submit(s, d, words, written); }
    if (s->dsp_correction_init_model && (words[0] == 0 || words[0] == 1 || words[0] == 4 ||
                                         (s->zr_photo_capture_model && words[0] == 6))) {
        return dsp_correction_submit(s, d, words, written);
    }
    return dsp_session_submit(s, d, words, written);
}
/* Timing model: the job channel is free again, take the oldest waiting message. */
static void dsp_channel0_next(NikonZ9State *s, WlDspBootChannel *d)
{
    if (!d->waiting_count || dsp_init_busy(d)) { return; }
    uint32_t words[16], written = d->waiting_written[0];
    memcpy(words, d->waiting[0], sizeof(words));
    memcpy(d->waiting[0], d->waiting[1], sizeof(words));
    d->waiting_written[0] = d->waiting_written[1];
    d->waiting_count--;
    if (!dsp_channel0_submit(s, d, words, written)) {
        unknown_access(s, wl_dsp_mailboxes[d->channel] + 0x108, 1, 4, true);
    }
}
static void dsp_boot_tx_complete(void *opaque)
{
    WlDspBootChannel *d = opaque;
    if (!d->tx_scheduled || d->reset_held) { return; }
    d->tx_scheduled = false;
    d->tx_pending = true;
    d->tx_confirmations++;
    /* Message transport only. No job result, RX packet, pixel write or
     * original DSP execution is generated from an outgoing command. */
    dsp_boot_irq_update(d);
}
static void dsp_boot_complete(void *opaque)
{
    WlDspBootChannel *d = opaque;
    if (!d->scheduled || d->reset_held) { return; }
    d->scheduled = false;
    d->booted = true;
    /* Functional allocation: receive slot0, descriptor100 at port1 +84.
     * Allocation and the1ms delay are assumptions, not silicon measurements. */
    memset(d->rx, 0, sizeof(d->rx));
    d->rx[0] = UINT32_MAX;
    d->rx_is_init = false;
    d->rx_pending = true;
    d->replies++;
    dsp_boot_irq_update(d);
}
static bool dsp_boot_program_present(NikonZ9State *s, unsigned channel)
{
    unsigned index = channel * 2 + 1;
    const uint8_t *program = memory_region_get_ram_ptr(&s->dsp_load_ram[index]);
    /* Empty-upload guard only. Vendor instructions are not executed. */
    for (unsigned i = 0; i < dsp_load_ram[index].bytes; i++) {
        if (program[i]) { return true; }
    }
    return false;
}
static bool dsp_boot_csr_write(NikonZ9State *s, hwaddr addr,
                               uint64_t value, unsigned size)
{
    if (!s->dsp_boot_mailbox_model) { return false; }
    for (unsigned channel = 0; channel < 3; channel++) {
        if (addr != wl_dsp_csrs[channel] + 0x28) { continue; }
        if (size != 4 || value > 1) { goto invalid; }
        WlDspBootChannel *d = &s->dsp_boot->channels[channel];
        if (value) {
            motion_job_reset(&d->motion);
            correction_reset(&d->correction);
            if (!channel) {
                dsp_preview_forget(s, d);
            }
            d->waiting_count = 0;
            d->init_is_correction = false;
            if (d->init_scheduled || d->init_ready || d->rx_is_init) { d->init_cancelled++; }
            timer_del(d->init_timer);
            d->init_scheduled = d->init_ready = d->init_configured = d->rx_is_init = false;
            dsp_session_program_free(d);
            if (d->scheduled) { d->cancelled++; }
            timer_del(d->timer);
            if (d->tx_scheduled) { d->tx_cancelled++; }
            timer_del(d->tx_timer);
            d->tx_scheduled = d->tx_pending = false;
            d->scheduled = false;
            d->reset_held = true;
            d->booted = d->rx_pending = false;
            d->core_control = 0;
            memset(d->rx, 0, sizeof(d->rx));
            dsp_boot_irq_update(d);
        } else if (d->reset_held) {
            uint32_t *csr = s->dsp_init[channel];
            if (csr[0x24 / 4] != 1 || csr[0] || csr[0x20 / 4] || csr[0x40 / 4] ||
                    !dsp_boot_program_present(s, channel)) { goto invalid; }
            d->reset_held = false;
            d->scheduled = true;
            d->requests++;
            timer_mod(d->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + WL_DSP_BOOT_DELAY_NS);
        }
        s->dsp_init[channel][0x28 / 4] = value;
        return true;
    }
    return false;
invalid:
    unknown_access(s, addr, value, size, true);
    return true;
}
static bool dsp_boot_status_access(NikonZ9State *s, hwaddr addr,
                                  uint64_t *value, unsigned size, bool write)
{
    if (!s->dsp_boot_mailbox_model) { return false; }
    for (unsigned channel = 0; channel < 3; channel++) {
        hwaddr base = wl_dsp_csrs[channel];
        WlDspBootChannel *d = &s->dsp_boot->channels[channel];
        if (addr == base + 0x54) {
            if (write || size != 4) { goto invalid; }
            /* Original40e0aac4/40c0a664: powered/resumed status3,
             * pause request bit0 waits for status2; bit8 requests status0.
             * These are functional control states, not DSP instruction proof. */
            *value = !d->booted || d->reset_held || (d->core_control & 0x100) ? 0 :
                     d->core_control & 1 ? 8 : 12;
            return true;
        }
        if (addr == base + 0x52 && !write && size == 2) {
            *value = d->core_control >> 16; return true;
        }
        if (addr == base + 0x50) {
            if (write) {
                if (size != 4 || *value & ~UINT64_C(0x101)) { goto invalid; }
                d->core_control = *value;
            } else {
                if (size != 2 && size != 4) { goto invalid; }
                *value = d->core_control;
            }
            return true;
        }
    }
    return false;
invalid:
    unknown_access(s, addr, *value, size, write);
    if (!write) { *value = 0; }
    return true;
}
/* The firmware waits for a reply to every queued command, so name each
 * refused opcode once. The shared unknown-access log stops after 32 lines and
 * one unmodelled peripheral can use them all before the first DSP job. */
static void dsp_log_refused(WlDspBootChannel *d, unsigned slot)
{
    uint32_t opcode = d->tx[slot][0];
    if (opcode < 64) {
        if (d->refused_opcodes & (UINT64_C(1) << opcode)) { return; }
        d->refused_opcodes |= UINT64_C(1) << opcode;
    }
    fprintf(stderr, "ZR_DSP_REFUSED DSPS%u opcode=0x%x words=%x/%x/%x reject=%u\n",
            d->channel, opcode, d->tx[slot][1], d->tx[slot][2], d->tx[slot][3],
            d->channel == 1 ? d->motion.reject : 0);
}
static bool dsp_boot_mailbox_access(NikonZ9State *s, hwaddr addr,
                                    uint64_t *value, unsigned size, bool write)
{
    if (!s->dsp_boot_mailbox_model) { return false; }
    for (unsigned channel = 0; channel < 3; channel++) {
        hwaddr base = wl_dsp_mailboxes[channel];
        if (addr < base || addr >= base + 0x904) { continue; }
        WlDspBootChannel *d = &s->dsp_boot->channels[channel];
        unsigned off = addr - base;
        if (size != 4 || (addr & 3) || (write && *value > UINT32_MAX)) { goto invalid; }
        if (off == 0x84 && !write) { *value = d->rx_pending ? 0x100 : 0; return true; }
        if (off == 0x80 && !write) {
            *value = d->tx_pending ? 0x100 + d->tx_slot * 0x80 : 0; return true;
        }
        if (off >= 0x80 && off < 0xa0 && !write) { *value = 0; return true; }
        if (off == 0x900 && !write) {
            uint32_t busy = d->rx_pending ? 1 : 0;
            for (unsigned i = 0; i < 8; i++) {
                if (d->claims[i]) { busy |= 1U << i; }
            }
            *value = busy; return true;
        }
        if (off < 0x100 || off >= 0x500) { goto invalid; }
        unsigned slot = (off - 0x100) / 0x80;
        unsigned reg = (off - 0x100) % 0x80;
        if (reg >= 0x40) {
            unsigned word = (reg - 0x40) / 4;
            if (write) {
                if (slot == 0 && d->rx_pending) { goto invalid; }
                d->tx[slot][word] = *value;
                d->tx_written[slot] |= 1U << word;
            } else { *value = slot == 0 && d->rx_pending ? d->rx[word] : d->tx[slot][word]; }
            return true;
        }
        if (!write) {
            switch (reg) {
            case 0x00: *value = d->claims[slot]; break;
            case 0x04: *value = d->lengths[slot]; break;
            case 0x10: *value = d->destinations[slot]; break;
            case 0x38:
                *value = d->tx_pending && slot == d->tx_slot ? d->destinations[slot] : 0;
                break;
            default: goto invalid;
            }
            return true;
        }
        switch (reg) {
        case 0x00:
            if (*value > UINT16_MAX || (slot == 0 && d->rx_pending) ||
                (slot == d->tx_slot && (d->tx_scheduled || d->tx_pending))) { goto invalid; }
            if (*value && !d->claims[slot]) {
                memset(d->tx[slot], 0, sizeof(d->tx[slot])); d->tx_written[slot] = 0;
            }
            d->claims[slot] = *value; break;
        case 0x04:
            if (*value > 7) { goto invalid; }
            d->lengths[slot] = *value; break;
        case 0x10:
            if (*value > UINT16_MAX) { goto invalid; }
            d->destinations[slot] = *value; break;
        case 0x14:
            if (*value != 0 && *value != 2) { goto invalid; }
            if (slot == 0 && *value == 2 && d->rx_pending) {
                d->rx_pending = false;
                if (d->motion.rx) { d->motion.acks++; d->motion.rx = false; }
                else if (d->rx_is_init) {
                    d->init_acks++;
                    if (d->init_is_correction && d->correction.rx) {
                        d->correction.rx = false; d->correction.acks++;
                    }
                } else { d->acknowledgements++; }
                d->rx_is_init = false;
                dsp_channel0_next(s, d);
            }
            break;
        case 0x34:
            if (*value & ~UINT64_C(0xffff)) { goto invalid; }
            if (d->tx_pending && slot == d->tx_slot && (*value & d->destinations[slot])) {
                d->tx_pending = false; d->tx_acks++;
            }
            break;
        case 0x08:
            if (*value != 1 || !d->booted || d->reset_held ||
                d->tx_scheduled || d->tx_pending || !d->claims[slot] ||
                d->lengths[slot] != 3 || d->destinations[slot] != 0x10 ||
                !d->tx_written[slot] || (d->tx_written[slot] & (d->tx_written[slot] + 1))) {
                goto invalid;
            }
            if (s->timing_model.enabled && s->timing_model.queue && s->dsp_session_init_model &&
                    !d->channel && dsp_init_busy(d)) {
                if (d->waiting_count == ARRAY_SIZE(d->waiting)) {
                    s->timing_model.dsp_queue_full++;
                    goto invalid;
                }
                memcpy(d->waiting[d->waiting_count], d->tx[slot], sizeof(d->waiting[0]));
                d->waiting_written[d->waiting_count++] = d->tx_written[slot];
                s->timing_model.dsp_queued++;
            } else if (s->dsp_motion_functional_model && d->channel == 1 && d->tx[slot][0] == 0x18) {
                if (!dsp_moving_submit(s, d, d->tx[slot], d->tx_written[slot])) { goto invalid; }
            } else if (s->dsp_motion_functional_model && d->channel == 1 &&
                    (d->tx[slot][0] == 0x1a || d->tx[slot][0] == 0x1b)) {
                if (!dsp_motion_submit(s, d, d->tx[slot], d->tx_written[slot])) {
                    if (s->zr_photo_capture_model) {
                        fprintf(stderr, "ZR_PHOTO_MOTION_REJECT op=%x reject=%u words=%x/%x/%x\n",
                                d->tx[slot][0], d->motion.reject, d->tx[slot][1], d->tx[slot][2],
                                d->tx[slot][3]);
                    }
                    goto invalid;
                }
            } else if (s->dsp_session_init_model && !d->channel && d->tx[slot][0] == 0x26) {
                if (!dsp_preview_submit(s, d, d->tx[slot], d->tx_written[slot])) { goto invalid; }
            } else if (s->dsp_motion_functional_model && d->channel == 1 &&
                    d->tx[slot][0] == WL_TRACKER_OPCODE) {
                if (!dsp_tracker_submit(s, d, d->tx[slot], d->tx_written[slot])) { goto invalid; }
            } else if (s->dsp_correction_init_model && !d->channel &&
                    (d->tx[slot][0] == 0 || d->tx[slot][0] == 1 ||
                     d->tx[slot][0] == 4 ||
                     (s->zr_photo_capture_model && d->tx[slot][0] == 6))) {
                if (!dsp_correction_submit(s, d, d->tx[slot], d->tx_written[slot])) { goto invalid; }
            } else if (!dsp_session_submit(s, d, d->tx[slot], d->tx_written[slot])) { goto invalid; }
            d->tx_slot = slot;
            memcpy(d->last_tx, d->tx[slot], sizeof(d->last_tx));
            d->last_tx_written = d->tx_written[slot];
            d->last_tx_control = d->core_control;
            d->last_tx_claim = d->claims[slot];
            d->last_tx_route = d->lengths[slot];
            d->last_tx_destination = d->destinations[slot];
            d->tx_requests++;
            d->tx_scheduled = true;
            timer_mod(d->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + WL_DSP_BOOT_DELAY_NS);
            break;
        default:
            /* Outgoing processing and unproved notifications/mask registers
             * need their own contract. Never turn them into successful jobs. */
            goto invalid;
        }
        dsp_session_try_reply(d);
        dsp_motion_try_reply(d);
        dsp_boot_irq_update(d);
        return true;
    }
    return false;
invalid:
    for (unsigned channel = 0; write && channel < 3; channel++) {
        hwaddr off = addr - wl_dsp_mailboxes[channel];
        if (off >= 0x100 && off < 0x500 && (off - 0x100) % 0x80 == 0x08) {
            WlDspBootChannel *d = &s->dsp_boot->channels[channel];
            unsigned slot = (off - 0x100) / 0x80;
            if (d->booted && d->tx_written[slot]) { dsp_log_refused(d, slot); }
        }
    }
    unknown_access(s, addr, *value, size, write);
    if (!write) { *value = 0; }
    return true;
}
static void dsp_boot_init(NikonZ9State *s, DeviceState *gic)
{
    if (!s->dsp_boot_mailbox_model) { return; }
    if (!s->bootstrap_fixtures) {
        error_report("DSP boot mailbox requires bootstrap-fixtures=on"); exit(1);
    }
    if (s->dsp_session_init_model && !s->dsp_ram_aperture_fixture) {
        error_report("dsp-session-init-model requires explicit DSP RAM aperture input"); exit(1);
    }
    s->dsp_boot = g_new0(WlDspBootState, 1);
    for (unsigned i = 0; i < 3; i++) {
        WlDspBootChannel *d = &s->dsp_boot->channels[i];
        d->owner = s; d->channel = i;
        d->irq = qdev_get_gpio_in(gic, wl_dsp_rx_irqs[i] - 32);
        d->tx_irq = qdev_get_gpio_in(gic, wl_dsp_rx_irqs[i] - 1 - 32);
        d->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_boot_complete, d);
        d->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_boot_tx_complete, d);
        d->init_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_session_initialize, d);
        d->motion.timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dsp_motion_complete, d);
    }
}
static bool get_dsp_boot_mailbox_model(Object *obj, Error **errp)
{ return NIKON_Z9_LAB(obj)->dsp_boot_mailbox_model; }
static void set_dsp_boot_mailbox_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->image_ram.ram || s->image_ram.rom_device) {
        error_setg(errp, "DSP mailbox mode is immutable after realization"); return;
    }
    s->dsp_boot_mailbox_model = value;
}
static bool get_dsp_session_init_model(Object *obj, Error **errp)
{ return NIKON_Z9_LAB(obj)->dsp_session_init_model; }
static void set_dsp_session_init_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->image_ram.ram || s->image_ram.rom_device) {
        error_setg(errp, "DSP session model is immutable after realization"); return;
    }
    s->dsp_session_init_model = value;
}
static bool get_dsp_motion_functional_model(Object *obj, Error **errp)
{ return NIKON_Z9_LAB(obj)->dsp_motion_functional_model; }
static void set_dsp_motion_functional_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->image_ram.ram || s->image_ram.rom_device) {
        error_setg(errp, "DSP functional motion mode is immutable after realization"); return;
    }
    s->dsp_motion_functional_model = value;
}
static char *get_dsp_motion_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    WlMotionJob zero = {0}, *m = s->dsp_boot ? &s->dsp_boot->channels[1].motion : &zero;
    return g_strdup_printf("{\"enabled\":%s,\"scheduled\":%s,\"ready\":%s,\"rx_pending\":%s,"
        "\"requests\":%" PRIu64 ",\"completed\":%" PRIu64 ",\"replies\":%" PRIu64
        ",\"acks\":%" PRIu64 ",\"cancelled\":%" PRIu64 ",\"bytes_read\":%" PRIu64
        ",\"bytes_written\":%" PRIu64 ",\"opcode\":%u,\"group\":%u,\"width\":%u,\"height\":%u,\"stride\":%u,"
        "\"source\":%" PRIu64 ",\"result\":%" PRIu64 ",\"input_bytes\":%u,\"result_bytes\":%u,"
        "\"input_crc32\":%u,\"result_crc32\":%u,\"new_features\":%u,\"tracks\":%u,\"inliers\":%u,"
        "\"dx\":%d,\"dy\":%d,\"reject\":%u,\"tracker_requests\":%" PRIu64 ",\"group_point_counts\":[%u,%u],"
        "\"original_dsp_execution\":false,\"scope\":\"explicit functional FAST9/SAD translation and message results; original CEVA, KRAN scores/classification/age and physical timing unproved\"}",
        s->dsp_motion_functional_model ? "true" : "false", m->scheduled ? "true" : "false",
        m->ready ? "true" : "false", m->rx ? "true" : "false",
        m->requests, m->completed, m->replies, m->acks, m->cancelled, m->bytes_read, m->bytes_written,
        m->opcode, m->group, m->width, m->height, m->stride, m->source, m->result,
        m->input_bytes, m->result_bytes, m->input_crc, m->result_crc, m->features, m->tracks,
        m->inliers, m->dx, m->dy, m->reject, m->tracker_requests, m->history[0].count, m->history[1].count);
}
static bool get_dsp_correction_init_model(Object *obj, Error **errp)
{ return NIKON_Z9_LAB(obj)->dsp_correction_init_model; }
static void set_dsp_correction_init_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->image_ram.ram || s->image_ram.rom_device) {
        error_setg(errp, "DSP correction initialization is immutable after realization"); return;
    }
    s->dsp_correction_init_model = value;
}
static char *get_dsp_correction_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    WlCorrectionWork zero = {0}, *c = s->dsp_boot ? &s->dsp_boot->channels[0].correction : &zero;
    GString *out = g_string_new(NULL);
    g_string_append_printf(out, "{\"enabled\":%s,\"queued\":%s,\"configured\":%s,\"rx_pending\":%s,"
        "\"requests\":%" PRIu64 ",\"completed\":%" PRIu64 ",\"replies\":%" PRIu64
        ",\"acks\":%" PRIu64 ",\"cancelled\":%" PRIu64 ",\"address_resets\":%" PRIu64
        ",\"opcode\":%u,\"reject\":%u,\"calibration_count\":%u,\"parameter\":%" PRIu64
        ",\"calibration\":%" PRIu64 ",\"width\":%u,\"height\":%u,\"stride\":%u,\"frame_bytes\":%u,"
        "\"parameter_crc32\":%u,\"calibration_crc32\":%u,\"context_crc32\":%u,"
        "\"parameter_bytes_read\":%" PRIu64 ",\"calibration_bytes_read\":%" PRIu64
        ",\"internal_bytes_written\":%" PRIu64 ",\"zoom_requests\":%" PRIu64 ",\"photo_runs\":%" PRIu64 ",\"plan_count\":%u,\"plan_crc32\":%u,\"parameter_hex\":\"",
        s->dsp_correction_init_model ? "true" : "false", c->queued ? "true" : "false",
        c->configured ? "true" : "false", c->rx ? "true" : "false",
        c->requests, c->completed, c->replies, c->acks, c->cancelled, c->resets,
        c->opcode, c->reject, c->raw_count, c->parameter, c->calibration,
        c->width, c->height, c->stride, c->frame_bytes, c->parameter_crc, c->calibration_crc,
        c->context_crc, c->parameter_bytes_read, c->calibration_bytes_read, c->internal_bytes_written,
        c->zoom_requests, c->photo_runs, c->plan_count, c->plan_crc);
    for (unsigned i = 0; i < sizeof(c->parameters); i++) { g_string_append_printf(out, "%02x", c->parameters[i]); }
    g_string_append(out, "\",\"calibration_hex\":\"");
    for (unsigned i = 0; i < sizeof(c->payload); i++) { g_string_append_printf(out, "%02x", c->payload[i]); }
    g_string_append(out, "\",\"context_hex\":\"");
    for (unsigned i = 0; i < sizeof(c->context); i++) { g_string_append_printf(out, "%02x", c->context[i]); }
    g_string_append(out, "\",\"plan_hex\":\"");
    for (unsigned i = 0; i < sizeof(c->plan); i++) {
        g_string_append_printf(out, "%02x", ((const uint8_t *)c->plan)[i]);
    }
    g_string_append(out, "\",\"original_dsp_execution\":false,\"pixels_produced\":false,"
        "\"nonempty_calibration_supported\":true,\"original_correction_transform\":false,"
        "\"scope\":\"actual calibration/context and generic same-CFA neighbor plan; no original ISA, vendor transform or pixel processing\"}");
    return g_string_free(out, false);
}
static char *get_dsp_boot_mailbox_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    GString *out = g_string_new(NULL);
    g_string_append_printf(out, "{\"preview_requests\":%" PRIu64 ",\"preview_scans\":%" PRIu64 ",",
                           s->preview_requests, s->preview_scans);
    g_string_append_printf(out, "\"enabled\":%s,\"channels\":[", s->dsp_boot_mailbox_model ? "true" : "false");
    if (s->dsp_boot) {
        for (unsigned i = 0; i < 3; i++) {
            WlDspBootChannel *d = &s->dsp_boot->channels[i];
            g_string_append_printf(out, "%s{\"reset_held\":%s,\"scheduled\":%s,\"booted\":%s,"
                "\"requests\":%" PRIu64 ",\"replies\":%" PRIu64 ",\"acks\":%" PRIu64 ",\"cancelled\":%" PRIu64
                ",\"rx_pending\":%s,\"rx_irq\":%u,\"rx_slot\":0}", i ? "," : "", d->reset_held ? "true" : "false",
                d->scheduled ? "true" : "false", d->booted ? "true" : "false", d->requests, d->replies,
                d->acknowledgements, d->cancelled, d->rx_pending ? "true" : "false", wl_dsp_rx_irqs[i]);
            /* Append a bounded outgoing snapshot to this channel object. */
            g_string_truncate(out, out->len - 1);
            g_string_append_printf(out, ",\"tx_pending\":%s,\"tx_requests\":%" PRIu64
                ",\"tx_confirmations\":%" PRIu64 ",\"tx_acks\":%" PRIu64 ",\"tx_cancelled\":%" PRIu64
                ",\"last_tx_slot\":%u,\"last_tx_written\":%u,\"core_control\":%u,"
                "\"last_tx_control\":%u,\"last_tx_claim\":%u,\"last_tx_route\":%u,"
                "\"last_tx_destination\":%u,\"last_tx_words\":[",
                d->tx_pending ? "true" : "false", d->tx_requests, d->tx_confirmations, d->tx_acks,
                d->tx_cancelled, d->tx_slot, d->last_tx_written, d->core_control,
                d->last_tx_control, d->last_tx_claim, d->last_tx_route, d->last_tx_destination);
            for (unsigned word = 0; word < 16; word++) {
                g_string_append_printf(out, "%s%u", word ? "," : "", d->last_tx[word]);
            }
            g_string_append(out, "],\"tx_slots\":[");
            unsigned recorded_slots = 0;
            for (unsigned slot = 0; slot < 8; slot++) {
                if (!d->claims[slot] && !d->tx_written[slot]) { continue; }
                g_string_append_printf(out, "%s{\"slot\":%u,\"claim\":%u,\"route\":%u,"
                    "\"destination\":%u,\"written_mask\":%u,\"words\":[",
                    recorded_slots++ ? "," : "", slot, d->claims[slot], d->lengths[slot],
                    d->destinations[slot], d->tx_written[slot]);
                for (unsigned word = 0; word < 16; word++) {
                    g_string_append_printf(out, "%s%u", word ? "," : "", d->tx[slot][word]);
                }
                g_string_append(out, "]}");
            }
            g_string_append_printf(out, "],\"init_scheduled\":%s,\"init_ready\":%s,\"init_configured\":%s,"
                "\"rx_is_init\":%s,\"init_requests\":%" PRIu64 ",\"init_completed\":%" PRIu64
                ",\"init_replies\":%" PRIu64 ",\"init_acks\":%" PRIu64 ",\"init_cancelled\":%" PRIu64
                ",\"init_opcode\":%u,\"init_group\":%u,\"init_parameter\":%" PRIu64
                ",\"init_workspace\":%" PRIu64 ",\"init_workspace_bytes\":%u,"
                "\"program_bytes\":[%u,%u],\"program_crc32\":[%u,%u],\"init_reject_code\":%u,"
                "\"init_debug_parameter\":%" PRIu64 ",\"init_debug_window\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 "],"
                "\"init_debug_header\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "]}",
                d->init_scheduled ? "true" : "false", d->init_ready ? "true" : "false",
                d->init_configured ? "true" : "false", d->rx_is_init ? "true" : "false",
                d->init_requests, d->init_completed, d->init_replies, d->init_acks, d->init_cancelled,
                d->init_opcode, d->init_group, d->init_parameter, d->init_workspace, d->init_workspace_bytes,
                d->init_program_bytes[0], d->init_program_bytes[1], d->init_crc[0], d->init_crc[1],
                d->init_reject_code, d->init_debug_parameter,
                d->init_debug_window[0], d->init_debug_window[1], d->init_debug_window[2],
                d->init_debug_header[0], d->init_debug_header[1], d->init_debug_header[2],
                d->init_debug_header[3], d->init_debug_header[4], d->init_debug_header[5],
                d->init_debug_header[6], d->init_debug_header[7], d->init_debug_header[8]);
        }
    }
    g_string_append_printf(out, "],\"dsp_arithmetic_executed\":false,\"boot_delay_ns\":1000000,"
        "\"session_initialization_enabled\":%s,\"processing_results_generated\":%s,"
        "\"motion_functional_enabled\":%s,"
        "\"scope\":\"functional boot/power/transport, optional initialization and FAST/SAD jobs; original DSP and inference unimplemented\"}",
        s->dsp_session_init_model ? "true" : "false",
        s->dsp_boot && s->dsp_boot->channels[1].motion.completed ? "true" : "false",
        s->dsp_motion_functional_model ? "true" : "false");
    return g_string_free(out, false);
}
