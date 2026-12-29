/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Board state in a QEMU migration stream, for the ready-state snapshot (docs/snapshot.md).
 *
 * Every byte of the board structs is saved as it is. Only pointers and host objects have a rule
 * below, so a new plain field needs no edit here. A new pointer without a rule is found twice:
 * tests/test_zr_snapshot.py compares the rules with the compiler's record layout, and the save
 * refuses when a value outside the rules is the start of a live heap block.
 *
 * The raw bytes are only valid for the same build. zrui keys a snapshot by the hash of the
 * binary; the struct sizes are checked here again. This is not a format for other hosts. */
#include "migration/vmstate.h"
#include "system/ramblock.h"
#include "system/system.h"
#include "qemu/cutils.h"
#include <sys/mman.h>
#include <zlib.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <malloc/malloc.h>
#define zr_snap_heap_size(p) malloc_size(p)
#else
#include <malloc.h>
#define zr_snap_heap_size(p) malloc_usable_size((void *)(p))
#endif

typedef enum {
    ZS_KEEP,    /* host object or option made at start: the value of the restoring process stays */
    ZS_IDLE,    /* must be NULL at the save, otherwise the save is refused */
    ZS_TIMER,   /* QEMUTimer *: expiry */
    ZS_BUF,     /* one g_malloc block of plain bytes, strings included */
    ZS_CSTR,    /* pointer to a string literal */
    ZS_PIXELS,  /* NikonRawPixels * */
    ZS_ALIAS,   /* one of the NikonRawPixels objects of the board, not owned */
    ZS_WORDS,   /* GHashTable * of direct key and value */
    ZS_PAGES,   /* GHashTable * of direct key and Z9_NAND_PAGE bytes */
    ZS_SUB,     /* array of structs with rules of their own */
    ZS_OWN,     /* pointer to one such struct, made at start or at the first use */
} ZrSnapKind;

typedef struct ZrSnapType ZrSnapType;
typedef struct ZrSnapRule {
    const char *name;
    uint32_t offset, size;
    ZrSnapKind kind;
    const ZrSnapType *sub;
} ZrSnapRule;
struct ZrSnapType {
    const char *name;
    uint32_t size, rules;
    const ZrSnapRule *rule;
};

#define ZS(T, field, kind) { #field, offsetof(T, field), sizeof(((T *)0)->field), kind, NULL },
#define ZS_IN(T, field, kind, sub) { #field, offsetof(T, field), sizeof(((T *)0)->field), kind, &zr_snap_##sub },
#define ZS_TYPE(id, T, ...) \
    static const ZrSnapRule zr_snap_rules_##id[] = { __VA_ARGS__ }; \
    static const ZrSnapType zr_snap_##id = { #T, sizeof(T), ARRAY_SIZE(zr_snap_rules_##id), zr_snap_rules_##id };

ZS_TYPE(engine1518, Z9Engine1518, ZS(Z9Engine1518, irq, ZS_KEEP))
ZS_TYPE(counter, Z9MultiCounter, ZS(Z9MultiCounter, owner, ZS_KEEP) ZS(Z9MultiCounter, timer, ZS_TIMER))
ZS_TYPE(cache_region, NikonCacheRegion,
    ZS(NikonCacheRegion, published, ZS_BUF) ZS(NikonCacheRegion, dirty_bits, ZS_BUF))
ZS_TYPE(jpeg_port, Ex7JPEGPort, ZS(Ex7JPEGPort, irq, ZS_KEEP))
ZS_TYPE(raw_transport, Ex7RawTransport, ZS(Ex7RawTransport, frame_irq, ZS_KEEP))
ZS_TYPE(wave5_instance, WlWave5Instance,
    ZS(WlWave5Instance, codec, ZS_IDLE) ZS(WlWave5Instance, dec, ZS_IDLE))
ZS_TYPE(wave5, WlWave5State,
    ZS(WlWave5State, board, ZS_KEEP)
    ZS(WlWave5State, boot_rejection, ZS_CSTR)
    ZS(WlWave5State, source_rejection, ZS_CSTR)
    ZS_IN(WlWave5State, instance, ZS_SUB, wave5_instance)
    ZS(WlWave5State, job, ZS_IDLE)
    ZS(WlWave5State, lock, ZS_KEEP)
    ZS(WlWave5State, timer, ZS_TIMER)
    ZS(WlWave5State, irq, ZS_KEEP))
ZS_TYPE(main_surface, WlMainSurface, ZS(WlMainSurface, spill, ZS_BUF))
ZS_TYPE(main_output, WlMainOutputState,
    ZS_IN(WlMainOutputState, surface, ZS_SUB, main_surface)
    ZS(WlMainOutputState, cache, ZS_BUF)
    ZS(WlMainOutputState, cache_source, ZS_ALIAS)
    ZS(WlMainOutputState, packed_packet, ZS_BUF)
    ZS(WlMainOutputState, rejection, ZS_CSTR))
ZS_TYPE(motion_history, WlMotionHistory, ZS(WlMotionHistory, previous, ZS_BUF))
ZS_TYPE(dsp_channel, WlDspBootChannel,
    ZS(WlDspBootChannel, timer, ZS_TIMER)
    ZS(WlDspBootChannel, tx_timer, ZS_TIMER)
    ZS(WlDspBootChannel, init_timer, ZS_TIMER)
    ZS(WlDspBootChannel, owner, ZS_KEEP)
    ZS(WlDspBootChannel, irq, ZS_KEEP)
    ZS(WlDspBootChannel, tx_irq, ZS_KEEP)
    ZS(WlDspBootChannel, init_program, ZS_BUF)
    ZS(WlDspBootChannel, motion.timer, ZS_TIMER)
    ZS(WlDspBootChannel, motion.input, ZS_BUF)
    ZS_IN(WlDspBootChannel, motion.history, ZS_SUB, motion_history)
    ZS(WlDspBootChannel, motion.moving.input, ZS_BUF))
ZS_TYPE(dsp_boot, WlDspBootState, ZS_IN(WlDspBootState, channels, ZS_SUB, dsp_channel))
ZS_TYPE(audio_dsp, ZrAudioDsp,
    ZS(ZrAudioDsp, s, ZS_KEEP)
    ZS(ZrAudioDsp, irq_rx, ZS_KEEP)
    ZS(ZrAudioDsp, irq_tx, ZS_KEEP)
    ZS(ZrAudioDsp, rx_timer, ZS_TIMER)
    ZS(ZrAudioDsp, tx_timer, ZS_TIMER)
    ZS(ZrAudioDsp, ready_timer, ZS_TIMER)
    ZS(ZrAudioDsp, aac.ctx, ZS_IDLE)
    ZS(ZrAudioDsp, aac.pkt, ZS_IDLE)
    ZS(ZrAudioDsp, aac.frame, ZS_IDLE))

#define ZB(field, kind) ZS(NikonZ9State, field, kind)
#define ZB_IN(field, kind, sub) ZS_IN(NikonZ9State, field, kind, sub)
ZS_TYPE(board, NikonZ9State,
    /* QOM parent, memory regions, devices and interrupt lines. Line levels are GIC state. */
    ZB(parent, ZS_KEEP) ZB(image_ram, ZS_KEEP) ZB(image_bank_ram, ZS_KEEP) ZB(boot_mailbox, ZS_KEEP)
    ZB(service_sram, ZS_KEEP) ZB(low_service_ram, ZS_KEEP) ZB(helper_sram, ZS_KEEP)
    ZB(dsp_load_ram, ZS_KEEP) ZB(unknown, ZS_KEEP) ZB(boot_dma, ZS_KEEP) ZB(zr_sd_window, ZS_KEEP)
    ZB(zr_sd_dma, ZS_KEEP) ZB(zr_sd_dma_alias, ZS_KEEP) ZB(pcie_image_ram_dma, ZS_KEEP)
    ZB(pcie_ram_dma, ZS_KEEP) ZB(pcie_dbi_host, ZS_KEEP) ZB(pcie_dbi, ZS_KEEP) ZB(pcie_atu, ZS_KEEP)
    ZB(pcie_cpu_window, ZS_KEEP)
    ZB(dma_irq, ZS_KEEP) ZB(ccomp_gpio_irq, ZS_KEEP) ZB(capture_gpio_irq, ZS_KEEP)
    ZB(nand_irq, ZS_KEEP) ZB(peripheral24_irq, ZS_KEEP) ZB(serial_irq, ZS_KEEP)
    ZB(zr_mcu_tx_irq, ZS_KEEP) ZB(zr_mcu_rx_irq, ZS_KEEP) ZB(zr_lens_rdy_irq, ZS_KEEP)
    ZB(zr_touch_irq, ZS_KEEP) ZB(zr_uart_irq, ZS_KEEP) ZB(general_dma_irq, ZS_KEEP)
    ZB(multi_counter_irq, ZS_KEEP) ZB(adc_irq, ZS_KEEP) ZB(clock_irq, ZS_KEEP)
    ZB(engine1548_irq, ZS_KEEP) ZB(engine151_irq, ZS_KEEP) ZB(engine1542_irq, ZS_KEEP)
    ZB(video_raw_decoder_irq, ZS_KEEP) ZB(engine153_irq, ZS_KEEP) ZB(engine1544_copy_irq, ZS_KEEP)
    ZB(engine152c_stream_irq, ZS_KEEP) ZB(engine150c_irq, ZS_KEEP) ZB(zr_primary_bank1_irq, ZS_KEEP)
    ZB(zr_pdaf.irq, ZS_KEEP) ZB(zr_ipu_irq, ZS_KEEP) ZB(tm_irq, ZS_KEEP) ZB(event_aux0_irq, ZS_KEEP) ZB(event_aux1_irq, ZS_KEEP)
    ZB(event_global0_irq, ZS_KEEP) ZB(event_channel_irq, ZS_KEEP) ZB(event_global1_irq, ZS_KEEP)
    ZB(engine1524_irq, ZS_KEEP) ZB(pcie_legacy_irq, ZS_KEEP) ZB(i2c_irq, ZS_KEEP)
    ZB(engine1548_console, ZS_KEEP) ZB(scanout_shm, ZS_KEEP) ZB(scanout_writer, ZS_KEEP)
    /* Options of the command line. */
    ZB(zr_sd_drive, ZS_KEEP) ZB(nor_persist_path, ZS_KEEP)
    ZB(statistics_raw_path, ZS_KEEP) ZB(statistics_raw_sha256, ZS_KEEP)
    /* Report only: SHA-256 of the serial peers' traffic. It covers the time since the restore. */
    ZB(serial8_write_peer_source_hash, ZS_KEEP) ZB(serial8_write_peer_wire_hash, ZS_KEEP)
    ZB(serial_write_peer_source_hash, ZS_KEEP) ZB(serial_write_peer_wire_hash, ZS_KEEP)
    /* Caches that compare the bytes of their last input: empty after a load, the first use fills them. */
    ZB(pixel_cache, ZS_KEEP) ZB(graphics.draws, ZS_KEEP)
    /* UNMODELLED in a snapshot: microSD fault layer, open traces, image sequences. */
    ZB(zr_sdhci, ZS_IDLE) ZB(frame_trace, ZS_IDLE) ZB(zr_scene.seq_paths, ZS_IDLE)

    ZB(ccomp_gpio_timer, ZS_TIMER) ZB(nor_command_timer, ZS_TIMER) ZB(nor_media_timer, ZS_TIMER)
    ZB(nor_persist_timer, ZS_TIMER) ZB(serial8_write_peer_timer, ZS_TIMER)
    ZB(serial_write_peer_timer, ZS_TIMER) ZB(zr_serial_autoclock_timer, ZS_TIMER)
    ZB(zr_battery_timer, ZS_TIMER) ZB(zr_code_patch_timer, ZS_TIMER) ZB(zr_audio_dsp_timer, ZS_TIMER)
    ZB(zr_mcu_timer, ZS_TIMER) ZB(zr_sensor_selfdrive_timer, ZS_TIMER) ZB(zr_ui_english_timer, ZS_TIMER)
    ZB(zr_no_standby_timer, ZS_TIMER) ZB(zr_lens_rdy_timer, ZS_TIMER) ZB(zr_lens_poll_timer, ZS_TIMER)
    ZB(zr_touch_timer, ZS_TIMER) ZB(serial5_pcm_timer, ZS_TIMER) ZB(asim.meter_timer, ZS_TIMER)
    ZB(engine1548_scanout_timer, ZS_TIMER) ZB(engine1548_ack_delay_timer, ZS_TIMER)
    ZB(raw_pipeline_timer, ZS_TIMER) ZB(diagnostic_status_timer, ZS_TIMER) ZB(video_raw_timer, ZS_TIMER)
    ZB(primary_d980_single_timer, ZS_TIMER) ZB(engine152c_stream_timer, ZS_TIMER)
    ZB(sensor_isp_timer, ZS_TIMER) ZB(primary_empty_end_timer, ZS_TIMER) ZB(statistics_timer, ZS_TIMER)
    ZB(event_extended_timer, ZS_TIMER) ZB(zr_ipu_timer, ZS_TIMER) ZB(tm_timer, ZS_TIMER) ZB(zr_pdaf.boot_timer, ZS_TIMER) ZB(zr_pdaf.stripe_timer, ZS_TIMER)
    ZB(zr_nor_lv_section_timer, ZS_TIMER) ZB(event_timing_timer, ZS_TIMER)
    ZB(event_stop_timer, ZS_TIMER)
    ZB(event_global0_start_timer, ZS_TIMER) ZB(event_global1_line_timer, ZS_TIMER)
    ZB(event_front_boundary_timer, ZS_TIMER) ZB(event_secondary_timing_timer, ZS_TIMER)
    ZB(external_input_deadline_timer, ZS_TIMER)

    ZB(nand_pages, ZS_PAGES) ZB(audio_register_map, ZS_WORDS)
    ZB(serial8_write_peer_fault, ZS_CSTR) ZB(serial_write_peer_fault, ZS_CSTR)
    ZB(serial_last_tx, ZS_BUF) ZB(zr_touch_points, ZS_BUF)
    ZB(scanout_yyuv_buf, ZS_BUF) ZB(scanout_aa_buf, ZS_BUF) ZB(scanout_video_buf, ZS_BUF)
    ZB(video_secondary_sensor_sha256, ZS_BUF) ZB(video_raw_packet_extra, ZS_BUF)
    ZB(video_raw_compressed, ZS_BUF) ZB(video_raw_decoded_packet, ZS_BUF)
    ZB(raw_pipeline_cache, ZS_BUF) ZB(primary_d980_cache, ZS_BUF)
    ZB(zr_scene.spec, ZS_BUF) ZB(zr_scene.pending_spec, ZS_BUF) ZB(zr_face_det.spec, ZS_BUF)
    ZB(zr_pdaf.render, ZS_BUF) ZB(zr_pdaf.zone, ZS_BUF)
    ZB(engine1524_previous_luma, ZS_BUF) ZB(engine1524_luma_key.pixels, ZS_KEEP)
    /* Pixel objects first, then the pointers to them. */
    ZB(raw_pixels, ZS_PIXELS) ZB(video_secondary_sensor_pixels, ZS_PIXELS)
    ZB(video_raw_pixels, ZS_PIXELS) ZB(zr_scene.fixture_backup, ZS_PIXELS)
    ZB(zr_pdaf.scanned, ZS_ALIAS) ZB(zr_pdaf.cdaf_scanned, ZS_ALIAS)

    ZB_IN(engine1518, ZS_SUB, engine1518) ZB_IN(multi_counter, ZS_SUB, counter)
    ZB_IN(cache_coherency.regions, ZS_SUB, cache_region) ZB_IN(jpeg_ports, ZS_SUB, jpeg_port)
    ZB_IN(raw_transport, ZS_SUB, raw_transport)
    ZB_IN(wave5, ZS_OWN, wave5) ZB_IN(video_main, ZS_OWN, main_output)
    ZB_IN(dsp_boot, ZS_OWN, dsp_boot) ZB_IN(zr_adsp, ZS_OWN, audio_dsp))

typedef struct ZrSnap {
    NikonZ9State *s;
    GByteArray *out;                /* save */
    const uint8_t *in, *end;        /* load */
    char error[256];
    uint32_t length;
    char *ram_path;
    Notifier machine_done;
} ZrSnap;
static ZrSnap zr_snap_state;

static bool G_GNUC_PRINTF(2, 3) zr_snap_fail(ZrSnap *z, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    if (!z->error[0]) { vsnprintf(z->error, sizeof(z->error), format, ap); }
    va_end(ap);
    return false;
}

static NikonRawPixels *zr_snap_pixels(NikonZ9State *s, uint32_t index)
{
    NikonRawPixels *all[] = { s->raw_pixels, s->video_secondary_sensor_pixels,
                              s->video_raw_pixels, s->zr_scene.fixture_backup };
    return index < ARRAY_SIZE(all) ? all[index] : NULL;
}

static void zr_snap_put(ZrSnap *z, const void *data, uint64_t size)
{
    g_byte_array_append(z->out, (const guint8 *)&size, sizeof(size));
    if (size) { g_byte_array_append(z->out, data, size); }
}

static const void *zr_snap_get(ZrSnap *z, uint64_t *size)
{
    if (z->end - z->in < sizeof(*size)) { zr_snap_fail(z, "stream ends early"); return NULL; }
    memcpy(size, z->in, sizeof(*size));
    z->in += sizeof(*size);
    if (*size > z->end - z->in) { zr_snap_fail(z, "stream ends early"); return NULL; }
    const void *data = z->in;
    z->in += *size;
    return data;
}

/* A block is saved with a flag byte in front, so an empty block differs from no block. */
static void zr_snap_put_block(ZrSnap *z, const void *p, uint64_t size)
{
    uint64_t total = p ? size + 1 : 0;
    uint8_t flag = 1;
    g_byte_array_append(z->out, (const guint8 *)&total, sizeof(total));
    if (p) {
        g_byte_array_append(z->out, &flag, 1);
        g_byte_array_append(z->out, p, size);
    }
}

static void *zr_snap_get_block(ZrSnap *z, uint64_t *size)
{
    const uint8_t *data = zr_snap_get(z, size);
    if (!data || !*size) { return NULL; }
    *size -= 1;
    void *p = g_malloc(MAX(*size, 1));
    memcpy(p, data + 1, *size);
    return p;
}

/* Values outside the rules must not be heap addresses. malloc_size() accepts any address, the
 * glibc function does not: this check runs on macOS only. */
static bool zr_snap_no_stray_pointer(ZrSnap *z, const ZrSnapType *t, const uint8_t *base)
{
#ifdef __APPLE__
    g_autofree uint8_t *ruled = g_malloc0(t->size / 8 + 1);
    for (uint32_t i = 0; i < t->rules; i++) {
        memset(ruled + t->rule[i].offset / 8, 1, DIV_ROUND_UP(t->rule[i].size, 8));
    }
    for (uint32_t w = 0; w < t->size / 8; w++) {
        uint64_t value;
        memcpy(&value, base + w * 8, 8);
        if (!ruled[w] && value && !(value & 15) && malloc_size((void *)(uintptr_t)value)) {
            return zr_snap_fail(z, "%s has a pointer without a rule at offset %u", t->name, w * 8);
        }
    }
#endif
    return true;
}

static bool zr_snap_save(ZrSnap *z, const ZrSnapType *t, uint8_t *base)
{
    zr_snap_put(z, base, t->size);
    if (!zr_snap_no_stray_pointer(z, t, base)) { return false; }
    for (uint32_t i = 0; i < t->rules; i++) {
        const ZrSnapRule *r = &t->rule[i];
        if (r->kind == ZS_KEEP) { continue; }
        if (r->kind == ZS_SUB) {
            for (uint32_t o = 0; o < r->size; o += r->sub->size) {
                if (!zr_snap_save(z, r->sub, base + r->offset + o)) { return false; }
            }
            continue;
        }
        for (uint32_t o = 0; o < r->size; o += sizeof(void *)) {
            void *p = *(void **)(base + r->offset + o);
            uint64_t n = 0;
            switch (r->kind) {
            case ZS_IDLE:
                if (p) { return zr_snap_fail(z, "%s.%s is in use", t->name, r->name); }
                break;
            case ZS_TIMER: {
                int64_t expiry = p && timer_pending(p) ? (int64_t)timer_expire_time_ns(p) : -1;
                zr_snap_put(z, &expiry, sizeof(expiry));
                break;
            }
            case ZS_BUF:
                zr_snap_put_block(z, p, p ? zr_snap_heap_size(p) : 0);
                break;
            case ZS_CSTR:
                zr_snap_put_block(z, p, p ? strlen(p) + 1 : 0);
                break;
            case ZS_PIXELS: {
                NikonRawPixels *px = p;
                zr_snap_put(z, px, px ? sizeof(*px) : 0);
                if (px) {
                    zr_snap_put_block(z, px->samples, px->samples ? zr_snap_heap_size(px->samples) : 0);
                    zr_snap_put_block(z, px->tone, px->tone ? zr_snap_heap_size(px->tone) : 0);
                    zr_snap_put_block(z, px->tone10, px->tone10 ? zr_snap_heap_size(px->tone10) : 0);
                }
                break;
            }
            case ZS_ALIAS: {
                /* An address of a freed object is only compared, never read: no match, no alias. */
                uint32_t index = 0;
                while (index < 4 && (!p || zr_snap_pixels(z->s, index) != p)) { index++; }
                zr_snap_put(z, &index, sizeof(index));
                break;
            }
            case ZS_WORDS:
            case ZS_PAGES: {
                GHashTableIter it;
                gpointer key, value;
                n = p ? g_hash_table_size(p) + 1 : 0;
                zr_snap_put(z, &n, sizeof(n));
                if (!p) { break; }
                g_hash_table_iter_init(&it, p);
                while (g_hash_table_iter_next(&it, &key, &value)) {
                    uint64_t k = (uintptr_t)key, v = (uintptr_t)value;
                    zr_snap_put(z, &k, sizeof(k));
                    if (r->kind == ZS_WORDS) { zr_snap_put(z, &v, sizeof(v)); }
                    else { zr_snap_put(z, value, Z9_NAND_PAGE); }
                }
                break;
            }
            case ZS_OWN:
                n = p != NULL;
                zr_snap_put(z, &n, sizeof(n));
                if (p && !zr_snap_save(z, r->sub, p)) { return false; }
                break;
            default:
                g_assert_not_reached();
            }
        }
    }
    return true;
}

/* No timer or host object inside: the board makes such a struct at its first use. */
static bool zr_snap_plain(const ZrSnapType *t)
{
    for (uint32_t i = 0; i < t->rules; i++) {
        if (t->rule[i].kind == ZS_KEEP || t->rule[i].kind == ZS_TIMER ||
            (t->rule[i].sub && !zr_snap_plain(t->rule[i].sub))) { return false; }
    }
    return true;
}

static bool zr_snap_word(ZrSnap *z, void *value, uint64_t size)
{
    uint64_t n;
    const void *data = zr_snap_get(z, &n);
    if (!data || n != size) { return zr_snap_fail(z, "unexpected item size"); }
    memcpy(value, data, size);
    return true;
}

static bool zr_snap_load(ZrSnap *z, const ZrSnapType *t, uint8_t *base)
{
    uint64_t n;
    const uint8_t *data = zr_snap_get(z, &n);
    if (!data || n != t->size) { return zr_snap_fail(z, "%s has another size: other build", t->name); }
    /* Plain bytes between the rules. The rules are not sorted: mark, then copy the rest. */
    g_autofree uint8_t *ruled = g_malloc0(t->size);
    for (uint32_t i = 0; i < t->rules; i++) { memset(ruled + t->rule[i].offset, 1, t->rule[i].size); }
    for (uint32_t a = 0; a < t->size;) {
        uint32_t b = a;
        while (b < t->size && ruled[b] == ruled[a]) { b++; }
        if (!ruled[a]) { memcpy(base + a, data + a, b - a); }
        a = b;
    }
    for (uint32_t i = 0; i < t->rules; i++) {
        const ZrSnapRule *r = &t->rule[i];
        if (r->kind == ZS_KEEP) { continue; }
        if (r->kind == ZS_SUB) {
            for (uint32_t o = 0; o < r->size; o += r->sub->size) {
                if (!zr_snap_load(z, r->sub, base + r->offset + o)) { return false; }
            }
            continue;
        }
        for (uint32_t o = 0; o < r->size; o += sizeof(void *)) {
            void **p = (void **)(base + r->offset + o);
            switch (r->kind) {
            case ZS_IDLE:
                if (*p) { return zr_snap_fail(z, "%s.%s is in use", t->name, r->name); }
                break;
            case ZS_TIMER: {
                int64_t expiry;
                if (!zr_snap_word(z, &expiry, sizeof(expiry))) { return false; }
                if (expiry >= 0 && !*p) { return zr_snap_fail(z, "%s.%s: no timer here", t->name, r->name); }
                if (expiry >= 0) { timer_mod_ns(*p, expiry); }
                else if (*p) { timer_del(*p); }
                break;
            }
            case ZS_BUF:
                g_free(*p);
                *p = zr_snap_get_block(z, &n);
                break;
            case ZS_CSTR: {
                g_autofree char *text = zr_snap_get_block(z, &n);
                *p = (void *)g_intern_string(text);
                break;
            }
            case ZS_PIXELS: {
                data = zr_snap_get(z, &n);
                nikon_raw_pixels_free(*p);
                *p = NULL;
                if (data && n == sizeof(NikonRawPixels)) {
                    NikonRawPixels *px = g_memdup2(data, n);
                    px->samples = zr_snap_get_block(z, &n);
                    px->tone = zr_snap_get_block(z, &n);
                    px->tone10 = zr_snap_get_block(z, &n);
                    *p = px;
                }
                break;
            }
            case ZS_ALIAS: {
                uint32_t index;
                if (!zr_snap_word(z, &index, sizeof(index))) { return false; }
                *p = zr_snap_pixels(z->s, index);
                break;
            }
            case ZS_WORDS:
            case ZS_PAGES: {
                uint64_t count, k, v;
                if (!zr_snap_word(z, &count, sizeof(count))) { return false; }
                if (!count) { break; }
                if (!*p && r->kind == ZS_PAGES) { return zr_snap_fail(z, "%s: no table here", r->name); }
                if (!*p) { *p = g_hash_table_new(g_direct_hash, g_direct_equal); }
                g_hash_table_remove_all(*p);
                while (--count) {
                    if (!zr_snap_word(z, &k, sizeof(k))) { return false; }
                    if (r->kind == ZS_WORDS) {
                        if (!zr_snap_word(z, &v, sizeof(v))) { return false; }
                        g_hash_table_insert(*p, (gpointer)(uintptr_t)k, (gpointer)(uintptr_t)v);
                    } else {
                        data = zr_snap_get(z, &n);
                        if (!data || n != Z9_NAND_PAGE) { return zr_snap_fail(z, "unexpected NAND page"); }
                        g_hash_table_insert(*p, (gpointer)(uintptr_t)k, g_memdup2(data, n));
                    }
                }
                break;
            }
            case ZS_OWN:
                if (!zr_snap_word(z, &n, sizeof(n))) { return false; }
                if (n && !*p && zr_snap_plain(r->sub)) { *p = g_malloc0(r->sub->size); }
                if (!!n != !!*p) { return zr_snap_fail(z, "%s.%s: other options", t->name, r->name); }
                if (*p && !zr_snap_load(z, r->sub, *p)) { return false; }
                break;
            default:
                g_assert_not_reached();
            }
            if (z->error[0]) { return false; }
        }
    }
    return true;
}

/* RAM file: header, chunk table, then the deflated chunks that are not zero. The first region is the
 * board state, the others are the RAM blocks. The stream keeps only the length of the board state.
 * Raw, the gigabyte in use has to go through the disk; deflated it is some tens of megabytes. */
#define ZR_SNAP_RAM_MAGIC UINT64_C(0x32304d4152505a52)
#define ZR_SNAP_CHUNK (1 * MiB)
#define ZR_SNAP_REGIONS 64
#define ZR_SNAP_THREADS 6
typedef struct ZrSnapHeader {
    uint64_t magic, regions, chunks;
    struct { char name[256]; uint64_t length; } region[ZR_SNAP_REGIONS];
} ZrSnapHeader;
typedef struct ZrSnapChunk {
    uint64_t offset;                /* 0: all bytes are zero */
    uint32_t size, crc;
} ZrSnapChunk;
typedef struct ZrSnapFile {
    int fd;
    ZrSnapHeader h;
    uint8_t *host[ZR_SNAP_REGIONS];
    ZrSnapChunk *chunk;
    z_stream deflate;
    uint8_t *buffer;
    uint32_t buffer_size;
    int next, failed;               /* load: shared by the threads */
    int64_t read_us;
} ZrSnapFile;

static bool zr_snap_regions(ZrSnap *z, ZrSnapFile *f, uint8_t *board)
{
    RAMBlock *block;
    ZrSnapHeader *h = &f->h;

    h->magic = ZR_SNAP_RAM_MAGIC;
    pstrcpy(h->region[0].name, sizeof(h->region[0].name), "board state");
    h->region[0].length = z->length;
    f->host[0] = board;
    h->regions = 1;
    RCU_READ_LOCK_GUARD();
    RAMBLOCK_FOREACH(block) {
        if (h->regions == ZR_SNAP_REGIONS || !block->idstr[0]) {
            return zr_snap_fail(z, "too many RAM blocks or one without a name");
        }
        pstrcpy(h->region[h->regions].name, sizeof(h->region[0].name), block->idstr);
        h->region[h->regions].length = block->used_length;
        f->host[h->regions++] = block->host;
    }
    for (unsigned i = 0; i < h->regions; i++) { h->chunks += DIV_ROUND_UP(h->region[i].length, ZR_SNAP_CHUNK); }
    f->chunk = g_new0(ZrSnapChunk, h->chunks);
    return true;
}

static uint8_t *zr_snap_chunk(const ZrSnapFile *f, uint64_t index, size_t *size)
{
    unsigned i = 0;
    while (index >= DIV_ROUND_UP(f->h.region[i].length, ZR_SNAP_CHUNK)) {
        index -= DIV_ROUND_UP(f->h.region[i++].length, ZR_SNAP_CHUNK);
    }
    *size = MIN(ZR_SNAP_CHUNK, f->h.region[i].length - index * ZR_SNAP_CHUNK);
    return f->host[i] + index * ZR_SNAP_CHUNK;
}

/* False when no page of the range was ever touched. Reading such a page would allocate it: most
 * of the image bank is empty and would cost gigabytes. */
static bool zr_snap_used(uint8_t *p, size_t size)
{
#ifdef __APPLE__
    int state[ZR_SNAP_CHUNK / 4096];
    mach_vm_size_t pages = ARRAY_SIZE(state);

    if (mach_vm_page_range_query(mach_task_self(), (mach_vm_address_t)(uintptr_t)p, size,
                                 (mach_vm_address_t)(uintptr_t)state, &pages)) {
        return true;
    }
    for (mach_vm_size_t i = 0; i < pages; i++) {
        if (state[i] & (VM_PAGE_QUERY_PAGE_PRESENT | VM_PAGE_QUERY_PAGE_PAGED_OUT)) { return true; }
    }
    return false;
#else
    return true;
#endif
}

/* Runs in the child of a multi-threaded process: no allocation, no lock. */
static bool zr_snap_write(ZrSnapFile *f)
{
    const off_t table = sizeof(f->h), table_size = f->h.chunks * sizeof(*f->chunk);
    off_t at = table + table_size;

    for (uint64_t i = 0; i < f->h.chunks; i++) {
        size_t size;
        uint8_t *p = zr_snap_chunk(f, i, &size);
        bool used = f->chunk[i].size;
        f->chunk[i].size = 0;
        if (!used || buffer_is_zero(p, size)) { continue; }
        deflateReset(&f->deflate);
        f->deflate.next_in = p;
        f->deflate.avail_in = size;
        f->deflate.next_out = f->buffer;
        f->deflate.avail_out = f->buffer_size;
        if (deflate(&f->deflate, Z_FINISH) != Z_STREAM_END) { return false; }
        f->chunk[i].offset = at;
        f->chunk[i].size = f->buffer_size - f->deflate.avail_out;
        f->chunk[i].crc = crc32(0, f->buffer, f->chunk[i].size);
        if (pwrite(f->fd, f->buffer, f->chunk[i].size, at) != f->chunk[i].size) { return false; }
        at += f->chunk[i].size;
    }
    /* On the disk before the snapshot counts: a read of pages that still wait for their write
     * blocks a restore, on a busy disk for minutes. */
    return pwrite(f->fd, &f->h, sizeof(f->h), 0) == sizeof(f->h) &&
           pwrite(f->fd, f->chunk, table_size, table) == table_size && !fsync(f->fd);
}

#ifdef __APPLE__
static void zr_snap_reap(GPid child, gint status, gpointer opaque)
{
    fprintf(stderr, "ZR_SNAPSHOT RAM file %s\n", status ? "FAILED" : "written");
}
#endif

/* PATH.part becomes PATH when all of it is written. On macOS a forked child writes its
 * copy-on-write view, so the camera stops for the fork only and not for the disk. Linux keeps
 * guest RAM out of children (MADV_DONTFORK): there the writer is this thread. */
static bool zr_snap_ram_save(ZrSnap *z, uint8_t *board)
{
    g_autofree ZrSnapFile *f = g_new0(ZrSnapFile, 1);
    bool ok = false;

    if (!z->ram_path) { return zr_snap_fail(z, "zr-snapshot-ram names no file"); }
    if (!zr_snap_regions(z, f, board)) { return false; }
    g_autofree char *part = g_strconcat(z->ram_path, ".part", NULL);
    f->fd = open(part, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (f->fd < 0 || deflateInit(&f->deflate, 1) != Z_OK) {
        zr_snap_fail(z, "cannot create the RAM file: %s", strerror(errno));
        goto out;
    }
    f->buffer_size = deflateBound(&f->deflate, ZR_SNAP_CHUNK);
    f->buffer = g_malloc(f->buffer_size);
    for (uint64_t i = 0; i < f->h.chunks; i++) {
        size_t size;
        uint8_t *p = zr_snap_chunk(f, i, &size);
        f->chunk[i].size = zr_snap_used(p, size);       /* until the chunk is written */
    }
#ifdef __APPLE__
    /* The child must not hold the lock of the card image: "cont" takes that lock again. */
    int ready[2], limit = MIN(getdtablesize(), 10240);     /* descriptors are given from below */
    char none;
    if (pipe(ready)) { zr_snap_fail(z, "pipe: %s", strerror(errno)); goto out; }
    pid_t child = fork();
    if (child == 0) {
        for (int i = 3; i < limit; i++) { if (i != f->fd && i != ready[1]) { close(i); } }
        close(ready[1]);
        ok = zr_snap_write(f) && !rename(part, z->ram_path);
        if (!ok) { unlink(part); }
        _exit(!ok);
    }
    close(ready[1]);
    while (child > 0 && read(ready[0], &none, 1) < 0 && errno == EINTR) { }
    close(ready[0]);
    ok = child > 0 || zr_snap_fail(z, "fork: %s", strerror(errno));
    if (ok) { g_child_watch_add(child, zr_snap_reap, NULL); }
#else
    ok = (zr_snap_write(f) && !rename(part, z->ram_path)) || zr_snap_fail(z, "RAM file: %s", strerror(errno));
#endif
out:
    if (f->fd >= 0) { close(f->fd); }
    deflateEnd(&f->deflate);
    g_free(f->buffer);
    g_free(f->chunk);
    return ok;
}

static gpointer zr_snap_read(gpointer opaque)
{
    ZrSnapFile *f = opaque;
    g_autofree uint8_t *in = g_malloc(compressBound(ZR_SNAP_CHUNK) + 64);
    int i;

    while (!qatomic_read(&f->failed) && (i = qatomic_fetch_inc(&f->next)) < f->h.chunks) {
        const ZrSnapChunk *c = &f->chunk[i];
        size_t size;
        uint8_t *p = zr_snap_chunk(f, i, &size);
        uLongf got = size;
        if (!c->offset) { continue; }
        int64_t before = g_get_monotonic_time();
        bool read = c->size <= compressBound(ZR_SNAP_CHUNK) + 64 &&
                    pread(f->fd, in, c->size, c->offset) == c->size;
        qatomic_add(&f->read_us, g_get_monotonic_time() - before);
        if (!read || crc32(0, in, c->size) != c->crc || uncompress(p, &got, in, c->size) != Z_OK || got != size) {
            qatomic_set(&f->failed, 1);
        }
    }
    return NULL;
}

static bool zr_snap_ram_load(ZrSnap *z)
{
    g_autofree ZrSnapFile *f = g_new0(ZrSnapFile, 1);
    g_autofree ZrSnapHeader *h = g_new0(ZrSnapHeader, 1);
    g_autofree uint8_t *board = NULL;
    GThread *thread[ZR_SNAP_THREADS];
    int64_t start = g_get_monotonic_time();
    bool ok = false;

    if (!z->ram_path) { return zr_snap_fail(z, "zr-snapshot-ram names no file"); }
    board = g_try_malloc0(z->length);
    if (!board || !zr_snap_regions(z, f, board)) { return zr_snap_fail(z, "no memory"); }
    size_t table = f->h.chunks * sizeof(*f->chunk);
    f->fd = open(z->ram_path, O_RDONLY | O_CLOEXEC);
    if (f->fd < 0) { zr_snap_fail(z, "cannot open the RAM file: %s", strerror(errno)); goto out; }
    if (pread(f->fd, h, sizeof(*h), 0) != sizeof(*h) || memcmp(h, &f->h, sizeof(*h)) ||
        pread(f->fd, f->chunk, table, sizeof(*h)) != table) {
        zr_snap_fail(z, "the RAM file is damaged or from other options");
        goto out;
    }
    /* Zero chunks are not in the file, but the board has written to RAM during its start. */
    for (unsigned i = 1; i < h->regions; i++) {
        if (mmap(f->host[i], h->region[i].length, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != f->host[i]) {
            zr_snap_fail(z, "RAM block %s: %s", h->region[i].name, strerror(errno));
            goto out;
        }
    }
    int64_t mapped = g_get_monotonic_time();
    for (unsigned i = 0; i < ZR_SNAP_THREADS; i++) { thread[i] = g_thread_new("zr-snapshot", zr_snap_read, f); }
    for (unsigned i = 0; i < ZR_SNAP_THREADS; i++) { g_thread_join(thread[i]); }
    if (f->failed) { zr_snap_fail(z, "the RAM file is damaged"); goto out; }
    int64_t filled = g_get_monotonic_time();
    z->in = board;
    z->end = board + z->length;
    ok = zr_snap_load(z, &zr_snap_board, (uint8_t *)z->s);
    if (ok && z->in != z->end) { ok = zr_snap_fail(z, "%zd bytes left", (ssize_t)(z->end - z->in)); }
    /* The host surface still has its size from the start (1x1). The scanout only resizes it when the
     * mode changes, and would write a whole frame behind its end. */
    if (ok && z->s->engine1548_console && z->s->engine1548_scanout_width) {
        qemu_console_resize(z->s->engine1548_console, z->s->engine1548_scanout_width,
                            z->s->engine1548_scanout_height);
    }
    info_report("ZR snapshot: open %" PRId64 " ms, RAM %" PRId64 " ms (reads %" PRId64 " ms in %d threads), board %"
                PRId64 " ms", (mapped - start) / 1000, (filled - mapped) / 1000, f->read_us / 1000,
                ZR_SNAP_THREADS, (g_get_monotonic_time() - filled) / 1000);
out:
    if (f->fd >= 0) { close(f->fd); }
    g_free(f->chunk);
    return ok;
}

static int zr_snap_pre_save(void *opaque)
{
    ZrSnap *z = opaque;
    int64_t start = g_get_monotonic_time();
    z->error[0] = 0;
    if (runstate_is_running()) {
        error_report("ZR snapshot refused: the machine must be stopped first");
        return -EBUSY;
    }
    z->out = g_byte_array_new();
    bool ok = zr_snap_save(z, &zr_snap_board, (uint8_t *)z->s);
    if (ok && zr_cfe.absent) { ok = zr_snap_fail(z, "the CFexpress card was pulled by the fault model"); }
    /* A microSD card adds alias regions made at run time and the state of its fault model. */
    if (ok && (zr_card_time.holding || zr_card_time_open(&zr_card_time))) {
        ok = zr_snap_fail(z, "a card request is open on the host");
    }
    if (ok && z->s->zr_sdhci) { ok = zr_snap_fail(z, "a microSD card is attached"); }
    z->length = z->out->len;
    g_autofree uint8_t *data = g_byte_array_free(g_steal_pointer(&z->out), false);
    int64_t board = g_get_monotonic_time();
    ok = ok && zr_snap_ram_save(z, data);
    if (!ok) {
        error_report("ZR snapshot refused: %s", z->error);
        return -EBUSY;
    }
    fprintf(stderr, "ZR_SNAPSHOT board %u bytes in %" PRId64 " us, RAM handed over in %" PRId64 " us\n",
            z->length, board - start, g_get_monotonic_time() - board);
    return 0;
}

static int zr_snap_post_load(void *opaque, int version_id)
{
    ZrSnap *z = opaque;
    z->error[0] = 0;
    if (!zr_snap_ram_load(z)) {
        error_report("ZR snapshot not restored: %s", z->error);
        return -EINVAL;
    }
    /* Host monotonic timestamps are local to the process that saved the VM. */
    z->s->perf_epoch.valid = false;
    z->s->engine1524_luma_key.valid = false;
    return 0;
}

static const VMStateDescription vmstate_zr_snapshot = {
    .name = "nikon-zr-board",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = zr_snap_pre_save,
    .post_load = zr_snap_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(length, ZrSnap),
        VMSTATE_END_OF_LIST()
    }
};

static char *get_zr_snapshot_ram(Object *obj, Error **errp)
{
    return g_strdup(zr_snap_state.ram_path ?: "");
}

static void set_zr_snapshot_ram(Object *obj, const char *value, Error **errp)
{
    g_free(zr_snap_state.ram_path);
    zr_snap_state.ram_path = *value ? g_strdup(value) : NULL;
}

/* All blocks exist now. The board writes them to its own file, the stream has none. */
static void zr_snapshot_machine_done(Notifier *n, void *data)
{
    RAMBlock *block;

    RCU_READ_LOCK_GUARD();
    RAMBLOCK_FOREACH(block) { qemu_ram_unset_migratable(block); }
}

static void zr_snapshot_init(NikonZ9State *s)
{
    zr_snap_state.s = s;
    if (s->nor_model) { vmstate_register_ram_global(&s->image_ram); }   /* made without a name */
    vmstate_register(NULL, 0, &vmstate_zr_snapshot, &zr_snap_state);
    zr_snap_state.machine_done.notify = zr_snapshot_machine_done;
    qemu_add_machine_init_done_notifier(&zr_snap_state.machine_done);
}
