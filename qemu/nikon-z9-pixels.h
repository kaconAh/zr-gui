/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Functional streaming RAW -> IMPRSZ output exploration. Run234 provides
 * A0/B0..2/F0..2 and bank0 descriptors. 40c2590c registers INTID6a.
 * Resampling, NV12/NV16 selection, ring pacing and frame bit0 are explicit
 * model assumptions; this does not emulate physical EXPEED processing. */
static void raw_pipeline_irq_update(NikonZ9State *s)
{
    uint32_t pending = 0;
    if (!s->engine1542_irq || !(s->raw_pipeline_model || s->video_preview_model || s->engine1543_stop_ack_model)) { return; }
    for (unsigned i = 0; i < 15; i++) {
        unsigned off = i < 10 ? 0x18 : i < 13 ? 0x10 : i == 13 ? 0x14 : 0x50;
        pending |= s->engine1542_pending[i] & s->engine1542_config[i][off / 4];
    }
    qemu_set_irq(s->engine1542_irq, pending != 0);
}

static bool raw_pipeline_address(NikonZ9State *s, uint64_t encoded,
                                 uint64_t bytes, uint64_t *physical)
{
    /* Native B register versus C ring pairs differ by0x400000000:
     * E -> A and C ->8. Already physical8/A addresses are retained. */
    if (encoded >= UINT64_C(0xc00000000) && encoded < UINT64_C(0x1000000000)) {
        encoded -= UINT64_C(0x400000000);
    }
    *physical = encoded;
    return dma_ram_range(s, encoded, bytes);
}

/* Input timing is independent of IMPRSZ destination setup. Original ZR
 * 412aa7a0 maps primary subgroup1 bit29 to source wait400000; Z9 uses the
 * same cause at410b6ae8. No OS state is written by the device. This source
 * model produces no guest DMA, resize completion or saved RAW file. */
static void raw_source_boundary_receive(NikonZ9State *s, bool single_input)
{
    if (!s->raw_source_boundary_model || !s->raw_pixels ||
        (!single_input && (!s->event_timing_active || primary_d980_finite_input_owned(s))) ||
        s->primary_reset_stage) {
        return;
    }
    uint32_t active = s->engine150c_active &
        ~(s->engine150c_stop_requested | s->engine150c_stop_done |
          s->engine_150c_init[0x18 / 4]);
    active = raw_source_handshake_filter(s, active, single_input);
    uint32_t causes = ((active & 2) ? 0x20000000 : 0) |
                      ((active & 0x10000) ? 0x40000000 : 0);
    if (!causes) {
        return;
    }
    s->raw_source_boundaries++;
    s->raw_source_notifications += !!(causes & ~s->raw_source_pending);
    s->raw_source_pending |= causes;
    engine150c_stop_irq_update(s);
}

static void raw_source_boundary_tick(NikonZ9State *s)
{
    /* The selected full RAW FIFO owns this source boundary. An empty
     * periodic placeholder cannot preempt every actual queued DMA. */
    if (s->primary_d980_input_pair_model && (s->engine150c_active & 0x4000) &&
        !video_raw_descriptor(s)) { return; }
    raw_source_boundary_receive(s, false);
}

static bool get_raw_source_boundary_model(Object *obj, Error **errp)
{
    return NIKON_Z9_LAB(obj)->raw_source_boundary_model;
}

static void set_raw_source_boundary_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->image_ram.ram || s->image_ram.rom_device) {
        error_setg(errp, "raw-source-boundary-model is immutable after realization");
        return;
    }
    s->raw_source_boundary_model = value;
}

static char *get_raw_source_boundary_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    return g_strdup_printf("{\"enabled\":%s,\"pending\":%u,\"boundaries\":%" PRIu64
        ",\"notifications\":%" PRIu64 ",\"acks\":%" PRIu64 ",\"cancelled\":%" PRIu64
        ",\"pixel_dma_bytes\":0,\"physical_timing_verified\":false}",
        s->raw_source_boundary_model ? "true" : "false", s->raw_source_pending,
        s->raw_source_boundaries, s->raw_source_notifications, s->raw_source_acks,
        s->raw_source_cancelled);
}

/* Functional histogram bins, not the original ISP statistic algorithm.
 * The original reader exposes256 24-bit words for Y, or three such arrays.
 * This approximation bins the selected completed output's active pixels;
 * padding is excluded. Source index0..2 and Y-vs-RGB selection are declared
 * functional routing, not verified physical EXPEED register semantics.
 * No raw-source screenshot or LCD destination participates in this path. */
/* C2.00 40e27b5c packs +8 bits0..3 from cfg0xc..0xf (result planes
 * +0/+0x400/+0x800 at 15c00000) and +10 = cfg0x12 | cfg0x13<<4.
 * The stock playback RGB histogram (4081b978 mode2) programs 0x12=0,
 * 0x13=1 with a YCbCr->RGB matrix: nine s3.8 11-bit coefficients in
 * +20..+30 (lo/hi halfwords, row-major R,G,B x Y,Cb,Cr), BT.601 from
 * 4443e0b0 = 100 0 167 / 100 -58 -b7 / 100 1c6 0. Functional model:
 * Cb/Cr are centred at128; offsets in +40/+44 are not applied. */
static bool raw_histogram_matrix_mode(const uint32_t *cfg)
{
    return (cfg[0x10/4]&0xf)==0 && ((cfg[0x10/4]>>4)&0xf)==1;
}

static int raw_histogram_coef(const uint32_t *cfg, unsigned k)
{
    uint32_t v=(cfg[0x20/4+k/2]>>((k&1)*16))&0x7ff;
    return (int)v-((v&0x400)?0x800:0);
}

/* P7: bins from an explicit NV16/NV12 image (playback A1 job input);
 * raw_histogram_complete() passes the completed LV output. */
static void raw_histogram_image(NikonZ9State *s, unsigned source, const uint8_t *y,
                                const uint8_t *uv, unsigned w, unsigned h,
                                unsigned stride, bool half)
{
    const uint32_t *cfg=s->engine1542_config[14];
    /* P6: matrix mode on by default; ZR_HISTOGRAM_MATRIX=0 restores the
     * previous fixed-BT.601/luma routing for comparison. */
    if (!s->raw_histogram_matrix_model_known) {
        const char *e=getenv("ZR_HISTOGRAM_MATRIX");
        s->raw_histogram_matrix_model=!(e && e[0]=='0');
        s->raw_histogram_matrix_model_known=true;
    }
    bool matrix=s->raw_histogram_matrix_model && raw_histogram_matrix_mode(cfg);
    bool luma=!matrix && !!(cfg[8/4]&1);
    unsigned planes=matrix ? (cfg[8/4]&7) : 7;
    int m[9];
    for (unsigned k=0;k<9;k++) { m[k]=raw_histogram_coef(cfg,k); }
    nikon_histogram(&s->pixel_cache,y,uv,w,h,stride,half,matrix,luma,planes,m,s->raw_histogram);
    s->raw_histogram_source=source;s->raw_histogram_luma=luma;
    s->raw_histogram_matrix=matrix;s->raw_histogram_planes=matrix?planes:luma?1:7;
    if (matrix && !s->raw_histogram_matrix_frames++) {
        fprintf(stderr,"Z9_HISTOGRAM_MATRIX planes=%x m=%d,%d,%d/%d,%d,%d/%d,%d,%d src=%u %ux%u\n",
            planes,m[0],m[1],m[2],m[3],m[4],m[5],m[6],m[7],m[8],source,w,h);
    }
    s->raw_histogram_samples=(uint64_t)w*h;s->raw_histogram_frames++;
}

static void raw_histogram_complete(NikonZ9State *s, unsigned source)
{
    unsigned w=s->raw_pipeline_width[source], h=s->raw_pipeline_height[source];
    unsigned stride=s->raw_pipeline_stride[source];
    const uint8_t *y=s->raw_pipeline_cache[source];
    raw_histogram_image(s,source,y,y+(size_t)stride*h,w,h,stride,s->raw_pipeline_uv_half[source]);
}

#include "nikon-expeed-main-output.h"
#include "nikon-z9-source-ram.h"


/* Read-only bounded gate history, retained across source STOP. */
/* A1 +4 is mode 2 with an output mask in bits 8..14. C2.00 may start the
 * stream with an empty mask: worker 41089a40..b78 then skips the enable
 * (41073600), waits without a time limit for the ISP frame end (event
 * 4116003x bit0 -> flag fb40:2000), and another task posts the mask later.
 * The ISP therefore runs without output DMA; holding its input until the
 * mask arrives stops both sides, e.g. VIDEO right after a photo. Playback
 * (3801) and still conversion (3802) are other modes and stay gated. */
static bool video_supplier_outputs_off(NikonZ9State *s)
{
    return (s->engine1542_config[1][1] & 0x7fff) == 2;
}

static void raw_admission_observe(NikonZ9State *s, bool primary, bool secondary,
    bool sensor_secondary, const NikonRawPixels *pixels)
{
    bool video=primary||secondary, internal=video&&s->video_raw_transport_model;
    unsigned isp=primary?0:1, source=primary?0:2, input=video?1:0;
    unsigned selected=s->engine1542_config[internal?11:10][2]&1;
    unsigned initial=internal?selected:0;
    uint32_t mask=0;
#define RAW_GATE(bit, condition) do { if (condition) { mask|=1U<<(bit); } } while (0)
    RAW_GATE(0,internal && s->video_primary_boundaries_model && s->video_primary_boundaries_pending);
    RAW_GATE(1,internal && !(sensor_secondary?s->video_secondary_sensor_ready:s->video_raw_frame_ready));
    RAW_GATE(2,!pixels);
    RAW_GATE(3,internal && !s->video_raw_ring_latched &&
        (s->engine1543_buffer_valid[0]&UINT64_C(0xfff0fff0fff0fff0))!=UINT64_C(0xfff0fff0fff0fff0));
    RAW_GATE(4,internal && !s->video_raw_ring_latched && video_main_armed(s) && s->video_main_valid[initial]!=0xffff);
    RAW_GATE(5,video && s->video_receiver_before_supplier_model && !(s->engine1542_config[1][1]&0x200) &&
        !video_supplier_outputs_off(s));
    RAW_GATE(6,s->primary_stopped_source_reset_model && s->primary_reset_stage);
    RAW_GATE(7,s->primary_stopped_source_reset_model && !(s->engine150c_active&2));
    RAW_GATE(8,s->primary_stopped_source_reset_model && (s->engine_150c_init[0x18/4]&2));
    RAW_GATE(9,!internal && (!s->engine1543_active[0]||s->engine1543_held[0]));
    RAW_GATE(10,!s->engine151_active[isp]);
    RAW_GATE(11,!s->engine1518[source].config[0x30/4]);
    RAW_GATE(12,video && (!s->engine1543_active[1]||s->engine1543_held[1]));
    RAW_GATE(13,s->engine1542_pending[input]);
    RAW_GATE(14,s->engine1542_pending[10]);
    RAW_GATE(15,s->raw_primary_pending);
    RAW_GATE(16,s->engine1542_pending[14]&1);
    RAW_GATE(17,video && s->engine1542_pending[11]);
    RAW_GATE(18,s->raw_pipeline_1514_completion_model && (s->engine151_pending[isp]&8));
    RAW_GATE(19,s->raw_pipeline_151c_completion_model && (s->engine1518[source].pending&0x08100000));
    RAW_GATE(20,s->video_source_end_model && source==0 && (s->engine1518[0].pending&0x20000000));
    RAW_GATE(21,sensor_secondary && s->video_secondary_source_end_model && (s->engine1518[2].pending&0x20000000));
    RAW_GATE(22,!event_global1_secondary_owns_start(s) && s->event1508_global1_model && (s->event_global1_pending&0x10));
    RAW_GATE(23,s->primary_stopped_source_reset_model && !s->event_timing_active);
    RAW_GATE(24,internal && (s->video_yuv_output_events_model || video_main_armed(s)) && s->raw_pipeline_wait_bank &&
        ((s->raw_pipeline_bank_written[selected]&UINT64_C(0xfff0fff0fff0fff0))!=UINT64_C(0xfff0fff0fff0fff0) ||
         (video_main_armed(s) && s->video_main_written[selected]!=0xffff)));
#undef RAW_GATE
    s->raw_admission_ticks++;
    for (unsigned b=0;b<32;b++) { if (mask&(1U<<b)) { s->raw_admission_counts[b]++; } }
    unsigned route=primary?1:secondary?2:0;
    unsigned previous=(s->raw_admission_changes-1)%128;
    if (s->raw_admission_changes && s->raw_admission_history[previous].blocked==mask &&
        s->raw_admission_history[previous].route==route &&
        s->raw_admission_history[previous].frames==s->raw_pipeline_frames &&
        s->raw_admission_history[previous].epoch==s->video_raw_decoded_epoch) { return; }
    unsigned n=s->raw_admission_changes++%128;
    s->raw_admission_history[n].time_ns=qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->raw_admission_history[n].blocked=mask;s->raw_admission_history[n].route=route;
    s->raw_admission_history[n].frames=s->raw_pipeline_frames;
    s->raw_admission_history[n].epoch=s->video_raw_decoded_epoch;
    s->raw_admission_history[n].row=s->raw_pipeline_row;
}

static void raw_admission_json(NikonZ9State *s,GString *out)
{
    static const char *names[]={"primary_boundary","decoded_input","pixels","preview_words","main_words",
        "supplier","reset_stage","source_inactive","source_hold","photo_header","isp_inactive",
        "source_gate","video_header","input_pending","output_pending","primary_pending","histogram_pending",
        "video_header_pending","isp_pending","source_pending","source_end","secondary_end","global_pending",
        "source_clock","fresh_bank"};
    g_string_truncate(out,out->len-1);
    g_string_append_printf(out,",\"admission\":{\"ticks\":%"PRIu64",\"changes\":%"PRIu64",\"gates\":[",
        s->raw_admission_ticks,s->raw_admission_changes);
    for (unsigned b=0;b<G_N_ELEMENTS(names);b++) {
        g_string_append_printf(out,"%s{\"bit\":%u,\"name\":\"%s\",\"ticks\":%"PRIu64"}",
            b?",":"",b,names[b],s->raw_admission_counts[b]);
    }
    g_string_append(out,"],\"history\":[");
    uint64_t start=s->raw_admission_changes>128?s->raw_admission_changes-128:0;
    for (uint64_t i=start;i<s->raw_admission_changes;i++) {
        unsigned n=i%128;
        g_string_append_printf(out,"%s{\"ns\":%"PRIu64",\"mask\":%u,\"route\":%u,"
            "\"frames\":%"PRIu64",\"epoch\":%"PRIu64",\"row\":%u}",i==start?"":",",
            s->raw_admission_history[n].time_ns,s->raw_admission_history[n].blocked,
            s->raw_admission_history[n].route,s->raw_admission_history[n].frames,
            s->raw_admission_history[n].epoch,s->raw_admission_history[n].row);
    }
    g_string_append(out,"]}}");
}

/* Delay of the free ISP tick: the previous fixed period or the model's clock. */
static uint64_t raw_tick_delay(NikonZ9State *s, bool ticking)
{
    return s->timing_model.enabled && s->timing_model.raw.num ?
        nikon_tm_delay(&s->timing_model.raw, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), ticking) :
        s->raw_tick_ns;
}

/* ---- free running source (timing model src_free) ----
 * The source clock never waits. Its inputs stand in a queue of bounded depth and
 * leave the ISP in order, each not before its own latency has passed: in steady
 * state one output per input, with latency / period inputs in flight. One that
 * finds the queue full is lost, and the firmware keeps the header it took.
 *
 * The packet of a waiting input is made when the receiver takes it, so its
 * picture can be newer than its source cycle. */
static bool video_raw_primary_route(NikonZ9State *s);
static bool photo_preview_running(NikonZ9State *s);
static bool primary_d980_receive(NikonZ9State *s, bool single_input);
enum { SOURCE_NONE, SOURCE_PRIMARY, SOURCE_SECONDARY, SOURCE_PHOTO };

static unsigned source_route(NikonZ9State *s)
{
    return video_raw_primary_route(s) ? SOURCE_PRIMARY :
        s->video_raw_transport_model && video_secondary_sensor_route(s) ? SOURCE_SECONDARY :
        photo_preview_running(s) ? SOURCE_PHOTO : SOURCE_NONE;
}

static uint64_t source_epoch(NikonZ9State *s)
{
    return s->source_free_route == SOURCE_SECONDARY ? s->video_secondary_sensor_epoch :
        s->video_raw_epoch;
}

static void source_free_event(NikonZ9State *s, const char *event, uint64_t input, uint64_t ns)
{
    zr_frame_event(s, event, 0, 0, 0, 0, 0, 0, s->timing_model.count, input, ns);
}

static void source_free_flush(NikonZ9State *s)
{
    if (s->timing_model.count) {
        source_free_event(s, "src_flush", s->timing_model.src_inputs, 0);
    }
    nikon_tm_src_flush(&s->timing_model);
}

static void source_free_route_update(NikonZ9State *s)
{
    unsigned route = source_route(s);
    if (route != s->source_free_route) {
        source_free_flush(s);
        s->source_free_route = route;
    }
}

static void source_free_wake(NikonZ9State *s, uint64_t now)
{
    const NikonTmInput *head = nikon_tm_src_head(&s->timing_model);
    if (!head || !s->source_free_retries) { return; }   /* else the ordinary tick */
    uint64_t next = now + NIKON_SOURCE_PACING_STEP_NS;
    if (s->timing_model.delivered && head->due_ns > next) {
        next = head->due_ns;
    } else {
        s->source_free_retries--;
    }
    timer_mod_anticipate_ns(s->raw_pipeline_timer, next);
}

/* One source cycle, with the receiver epoch from before the cycle's own attempt. */
static void source_free_cycle(NikonZ9State *s, uint64_t epoch)
{
    if (!s->source_free_route) { return; }
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool queued = nikon_tm_src_push(&s->timing_model, now, event_source_period_ns(s, 0));
    source_free_event(s, queued ? "src_in" : "src_reject", s->timing_model.src_inputs, 0);
    if (source_epoch(s) != epoch || s->source_free_route == SOURCE_PHOTO) {
        nikon_tm_src_delivered(&s->timing_model);
    }
    s->source_free_retries = 64;
    source_free_wake(s, now);
}

/* No output of this input yet. PHOTO starts the ISP on the input itself; a VIDEO
 * input from before the queue may still leave without an entry. */
static bool source_output_early(NikonZ9State *s)
{
    if (!source_free(s)) { return false; }
    source_free_route_update(s);
    const NikonTmInput *head = nikon_tm_src_head(&s->timing_model);
    return s->source_free_route && (head ? (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < head->due_ns :
                                    s->source_free_route == SOURCE_PHOTO);
}

static void source_free_after_tick(NikonZ9State *s, uint64_t frames)
{
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (!s->source_free_route) { return; }
    if (s->raw_pipeline_frames != frames) {
        NikonTmInput done = nikon_tm_src_pop(&s->timing_model, now);
        source_free_event(s, "src_out", done.seq, done.seq ? s->timing_model.src_latency_last : 0);
        s->source_free_retries = 64;
    }
    if (s->source_free_route != SOURCE_PHOTO &&
        s->timing_model.delivered < s->timing_model.count) {
        uint64_t epoch = source_epoch(s);
        primary_d980_receive(s, false);
        if (source_epoch(s) != epoch) {
            nikon_tm_src_delivered(&s->timing_model);
            s->source_free_retries = 64;
        }
    }
    source_free_wake(s, now);
}

static void raw_pipeline_frame_tick(void *opaque)
{
    NikonZ9State *s = opaque;
    unsigned row = s->raw_pipeline_row;
    bool primary_video = s->engine151_video_stream_model && s->engine151_active[0] &&
        (s->engine151_latched[0][0x200/4] & ~0x10000u) == 1;   /* 5.4K posts 0x10001 */
    bool secondary_video = !primary_video && video_secondary_isp_ready(s);
    bool video = primary_video || secondary_video;
    unsigned isp = primary_video ? 0 : 1, source = primary_video ? 0 : 2, input = video ? 1 : 0;
    uint64_t ys[3], uvs[3], total = 0;
    unsigned widths[3], heights[3], strides[3];
    bool halves[3];
    if (!s->raw_pipeline_model) { return; }
    zr_scene_tick(s);
    zr_face_detect_tick(s);
    timer_mod(s->raw_pipeline_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              nikon_tf_raw_period(&s->timing_fault, raw_tick_delay(s, true)));
    if (source_output_early(s)) { return; }
    bool internal = video && s->video_raw_transport_model;
    bool sensor_secondary=secondary_video && video_secondary_sensor_route(s);
    bool yuv_events=internal && s->video_yuv_output_events_model;
    const NikonRawPixels *pixel_source = sensor_secondary ? s->video_secondary_sensor_pixels :
        internal ? s->video_raw_pixels : s->raw_pixels;
    if (internal) { video_primary_input_boundary_tick(s,sensor_secondary); }
    raw_admission_observe(s,primary_video,secondary_video,sensor_secondary,pixel_source);
    if (internal && s->video_primary_boundaries_model && s->video_primary_boundaries_pending) { return; }
    if (internal) {
        if (!(sensor_secondary ? s->video_secondary_sensor_ready : s->video_raw_frame_ready) || !pixel_source) { return; }
        if (!s->video_raw_ring_latched) {
            /* Native video C1 headers own the stream; C0 posts its global
             * output slots without a separate C0 source-start transaction. */
            /* PHOTO leaves valid header words in this retained register
             * table. Only the six paired video addresses in every row own
             * output spans; extra header validity cannot invalidate them.
             * Subsequent refills still require a whole fresh generation. */
            const uint64_t addresses=UINT64_C(0xfff0fff0fff0fff0);
            if ((s->engine1543_buffer_valid[0] & addresses) != addresses) { return; }
            unsigned main_bank=s->engine1542_config[11][2]&1;
            if (video_main_armed(s) && s->video_main_valid[main_bank]!=0xffff) { return; }
            memcpy(s->engine1543_latched[0],s->engine1542_config[10],sizeof(s->engine1543_latched[0]));
            s->raw_pipeline_bank=s->engine1542_config[11][2]&1;
            s->raw_pipeline_row=0;row=0;
            s->raw_pipeline_wait_bank=false;s->raw_pipeline_refill_notified=false;
            s->video_raw_ring_latched=true;s->video_raw_ring_latches++;
            s->raw_pipeline_bank_written[s->raw_pipeline_bank]=0;
            s->video_main_written[s->raw_pipeline_bank]=0;
        }
    }

    /* Receiver START is valid before its already configured A1 producer
     * is enabled. It grants no output transfer: keep an actual decoded or
     * owned sensor input until the original supplier enable is submitted,
     * unless the guest runs the ISP with all outputs off. */
    bool outputs_off = video && s->video_receiver_before_supplier_model && video_supplier_outputs_off(s);
    if (video && s->video_receiver_before_supplier_model && !outputs_off &&
        !(s->engine1542_config[1][4/4]&0x200)) { return; }

    /* Stopped-source reset profile: input clock and primary source unit
     * own new pixel work. Holding/resetting primary cancels future work,
     * without acknowledging a completed downstream frame on its behalf. */
    if (s->primary_stopped_source_reset_model &&
        (s->primary_reset_stage || !(s->engine150c_active & 2) ||
         (s->engine_150c_init[0x18 / 4] & 2))) {
        return;
    }
    /* Wait for the original parameter and source-gate submissions. Holding
     * a pending frame prevents overwriting buffers before the ISR accepts it. */
    if (!pixel_source || (!internal && (!s->engine1543_active[0] || s->engine1543_held[0])) ||
        !s->engine151_active[isp] || !s->engine1518[source].config[0x30 / 4] ||
        (video && (!s->engine1543_active[1] || s->engine1543_held[1])) ||
        s->engine1542_pending[input] || s->engine1542_pending[10] || s->raw_primary_pending ||
        (s->engine1542_pending[14] & 1) ||
        (video && s->engine1542_pending[11]) ||
        (s->raw_pipeline_1514_completion_model && (s->engine151_pending[isp] & 8)) ||
        (s->raw_pipeline_151c_completion_model && (s->engine1518[source].pending & 0x08100000)) ||
        (s->video_source_end_model && source==0 && (s->engine1518[0].pending&0x20000000)) ||
        (sensor_secondary && s->video_secondary_source_end_model && (s->engine1518[2].pending&0x20000000)) ||
        (!event_global1_secondary_owns_start(s) && s->event1508_global1_model && (s->event_global1_pending & 0x10))) { return; }
    /* Request the following batch separately, before its final frame.
     * The original callback wakes the frame task before storing its refill
     * byte. Combining bits0/3 can race that task on another CPU. Giving the
     * refill its own IRQ before the next frame preserves the original
     * software ordering without touching task flags or firmware code. */
    if (row == 3 && !s->raw_pipeline_refill_notified) {
        s->raw_pipeline_refill_notified = true;
        s->engine1542_pending[internal ? 11 : 10] |= 8;
        s->raw_pipeline_refill_requests++; s->raw_pipeline_refill_ns=qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        if (yuv_events) { s->engine1542_pending[10]|=8;s->video_yuv_output_refills++; }
        raw_pipeline_irq_update(s);
        return;
    }
    /* A watermark for completed buffers may outlive the input trigger.
     * Native ZR293/295 stop that trigger at row3. Requiring another input
     * clock before requesting its next descriptor bank stranded the owner.
     * New DMA remains strictly gated by the original source control. */
    if (s->primary_stopped_source_reset_model && !s->event_timing_active) {
        return;
    }
    /* Video C1 owns the bank selector while its four output planes are
     * programmed into that bank of C0. They are separate MMIO controllers:
     * consulting the retained photo C0 selector silently skips video bank1.
     * Native bank selection precedes posting the entire paired address table.
     * Keep the current batch until all words for the selected bank arrive.
     * Bank ownership is independent of the optional C0 output IRQ.
     * Four-frame refill pacing remains functional, not measured chip timing. */
    const uint32_t *submitted = s->engine1542_config[10];
    unsigned bank = s->raw_pipeline_bank;
    if (row == 0 && s->raw_pipeline_wait_bank) {
        unsigned selected = s->engine1542_config[internal?11:10][2] & 1;
        const uint64_t required = internal ? UINT64_C(0xfff0fff0fff0fff0) : UINT64_MAX;
        /* Video posts six preview pairs plus the optional main pair per row.
         * C1 selects the next C0 address bank; a retained C0 selector is not
         * video ownership. Require the whole new address generation, even
         * when the selected bank is unchanged. Partial pairs never replace it. */
        if ((internal || selected != bank) &&
            (s->raw_pipeline_bank_written[selected] & required) == required &&
            (!internal || !video_main_armed(s) ||
             s->video_main_written[selected]==0xffff)) {
            memcpy(&s->engine1543_latched[0][(0x200 + selected * 0x200) / 4],
                   &submitted[(0x200 + selected * 0x200) / 4], 0x200);
            s->raw_pipeline_bank_written[internal ? selected : bank] = 0;
            s->video_main_written[selected]=0;
            if (internal) { s->video_raw_ring_latches++; }
            bank = s->raw_pipeline_bank = selected;
            s->raw_pipeline_wait_bank = false;
            if (yuv_events) { s->video_yuv_output_banks++; }
        } else {
            if (yuv_events || (internal && video_main_armed(s))) { s->video_yuv_output_waits++; return; }
            /* Continuous capture retains the current complete table until
             * its replacement is available. 260/262's artificial stall
             * also stopped the combined input boundaries and deadlocked
             * the stream. Count reuse explicitly; do not consume partial
             * new descriptors or invent an LCD destination. */
            s->raw_pipeline_repeated_batches++;
        }
    }
    const uint32_t *ring = s->engine1543_latched[0];
    for (unsigned ch = 0; ch < 3; ch++) {
        const uint32_t *b = s->engine1542_config[3 + ch];
        const uint32_t *f = s->engine1542_config[15 + ch];
        unsigned off = (0x210 + bank * 0x200 + row * 0x80 + ch * 0x10) / 4;
        uint64_t y = ring[off] | (uint64_t)ring[off + 1] << 32;
        uint64_t uv = ring[off + 2] | (uint64_t)ring[off + 3] << 32;
        unsigned w = f[0x2c / 4], h = f[0x30 / 4], stride = b[0x38 / 4];
        if (s->frame_trace_lv1 && ch == 1) {
            zr_frame_event(s, "lv1_sample", 0, 0, w, h, 0, 0, 1, 0, 0);
        }
        bool half = !(b[0xc / 4] & 0x10);
        uint64_t ybytes = (uint64_t)stride * h, uvbytes = ybytes / (half ? 2 : 1);
        if (!w || !h || ((w | h | stride) & 1) || w > 8192 || h > 4320 ||
            stride < w || stride > 8192 || stride != b[0x3c / 4] || ybytes > 64 * MiB ||
            b[0x10 / 4] != 1 || !raw_pipeline_address(s, y, ybytes, &ys[ch]) ||
            !raw_pipeline_address(s, uv, uvbytes, &uvs[ch]) ||
            !(ys[ch] + ybytes <= uvs[ch] || uvs[ch] + uvbytes <= ys[ch])) {
            s->raw_pipeline_rejects++;
            return;
        }
        widths[ch] = w; heights[ch] = h; strides[ch] = stride; halves[ch] = half;
    }
    unsigned histogram_source=(s->engine1542_config[14][4/4]>>4)&15;
    /* Selector 0xe feeds playback resize (B6). It can remain enabled
     * on return to live view. Only playback may publish its bins/IRQ. */
    bool lv_histogram = (s->engine1542_config[14][0] & 1) && histogram_source != 0xe;
    if (lv_histogram && histogram_source >= 3) {
        s->raw_pipeline_rejects++;return;
    }
    WlMainPlan main_plan={0};
    /* A whole video frame preflights all six output spans together. An
     * overlapping/bad later plane must not corrupt an earlier destination. */
    if (video) {
        uint64_t p[6], n[6];
        for (unsigned ch = 0; ch < 3; ch++) {
            p[2*ch] = ys[ch]; p[2*ch+1] = uvs[ch];
            n[2*ch] = (uint64_t)strides[ch]*heights[ch];
            n[2*ch+1] = n[2*ch]/(halves[ch] ? 2 : 1);
        }
        if (video_main_prepare(s,pixel_source,sensor_secondary ? s->video_secondary_sensor_epoch : s->video_raw_decoded_epoch,
                ring,bank,row,p,n,&main_plan,internal)<0) {
            s->raw_pipeline_rejects++;return;
        }
        for (unsigned j = 0; j < 6; j++) {
            for (unsigned k = 0; k < j; k++) {
                if (p[j] < p[k]+n[k] && p[k] < p[j]+n[j]) {
                    s->raw_pipeline_rejects++;return;
                }
            }
        }
    }
    uint64_t generation = video_raw_content_generation(s,pixel_source);
    bool reuse_conversion = video_raw_conversion_cache_enabled();
    for (unsigned ch = 0; ch < 3; ch++) {
        unsigned w = widths[ch], h = heights[ch], stride = strides[ch];
        bool half = halves[ch];
        size_t ybytes = (size_t)stride * h, uvbytes = ybytes / (half ? 2 : 1);
        uint64_t input_frame = !s->raw_temporal_input_model ? 0 :
            pixel_source==s->raw_pixels ? s->raw_temporal_input_frames :
            pixel_source==s->video_secondary_sensor_pixels ? s->video_secondary_sensor_input_frame : 0;
        uint64_t scene_epoch = pixel_source==s->raw_pixels ? s->zr_scene.epoch :
            pixel_source==s->video_secondary_sensor_pixels ? s->video_secondary_sensor_scene_epoch :
            s->video_raw_decoded_epoch;
        unsigned rx = 0, ry = 0, rw = pixel_source->width, rh = pixel_source->height;
        const uint32_t *ref = video && ch == 1 && video_main_armed(s) ?
            s->engine1542_config[18] : NULL;
        nikon_raw_lv_roi(s->engine1542_config[15 + ch], ref, pixel_source,
                         s->raw_pixels, w, h, &rx, &ry, &rw, &rh);
        uint32_t ev_gain = ch == 1 ? zr_ev_gain_now(s) : ZR_EV_GAIN_ONE;
        if (!reuse_conversion || !s->raw_pipeline_cache[ch] || (ch == 1 && s->zr_ev_gain.cache_gain != ev_gain) || s->raw_pipeline_cache_input_frame[ch]!=input_frame ||
            s->raw_pipeline_cache_scene_epoch[ch]!=generation ||
            s->raw_pipeline_cache_secondary[ch]!=sensor_secondary ||
            s->raw_pipeline_cache_internal[ch]!=internal || s->raw_pipeline_width[ch] != w ||
            s->raw_pipeline_height[ch] != h || s->raw_pipeline_stride[ch] != stride ||
            s->raw_pipeline_uv_half[ch] != half ||
            s->raw_pipeline_roi_x[ch] != rx || s->raw_pipeline_roi_y[ch] != ry ||
            s->raw_pipeline_roi_w[ch] != rw || s->raw_pipeline_roi_h[ch] != rh) {
            g_free(s->raw_pipeline_cache[ch]);
            NikonRawPixels ev_view = zr_ev_gain_view(pixel_source, ev_gain);
            if (ch == 1) { s->zr_ev_gain.cache_gain = ev_gain; }
            s->raw_pipeline_cache[ch] = nikon_raw_pixels_yuv_roi(&ev_view, rx, ry, rw, rh, w, h, stride, half);
            s->raw_pipeline_cache_internal[ch]=internal;
            s->raw_pipeline_cache_input_frame[ch]=input_frame;
            s->raw_pipeline_cache_scene_epoch[ch]=generation;
            s->raw_pipeline_cache_secondary[ch]=sensor_secondary;
            s->raw_pipeline_width[ch] = w; s->raw_pipeline_height[ch] = h;
            s->raw_pipeline_stride[ch] = stride; s->raw_pipeline_uv_half[ch] = half;
            s->raw_pipeline_roi_x[ch] = rx; s->raw_pipeline_roi_y[ch] = ry;
            s->raw_pipeline_roi_w[ch] = rw; s->raw_pipeline_roi_h[ch] = rh;
            s->raw_pipeline_cache_misses++;
        } else {
            s->raw_pipeline_cache_hits++;
        }
        if (outputs_off && s->raw_pipeline_cache[ch]) { continue; }   /* events only, no output DMA */
        if (s->raw_pipeline_cache[ch]) {
            dsp_pass_advance(s);
            shown_picture_write(s, SHOWN_BY_LV1, ys[ch], uvs[ch], h, stride, half ? 2 : 1);
            if (s->preview_history.enabled) {
                preview_invalidate(&s->preview_history, ys[ch], uvs[ch], h,
                                   stride, half ? 2 : 1);
            }
            nikon_tm_buffer_lost(&s->timing_model, ys[ch], ybytes);
            nikon_tm_buffer_lost(&s->timing_model, uvs[ch], uvbytes);
            zr_frame_event(s, "writing", ys[ch], uvs[ch], w, h, stride,
                           half ? 2 : 1, ch, input_frame, scene_epoch);
        }
        if (!s->raw_pipeline_cache[ch] ||
            address_space_write(&address_space_memory, ys[ch], MEMTXATTRS_UNSPECIFIED,
                                s->raw_pipeline_cache[ch], ybytes) != MEMTX_OK ||
            address_space_write(&address_space_memory, uvs[ch], MEMTXATTRS_UNSPECIFIED,
                                s->raw_pipeline_cache[ch] + ybytes, uvbytes) != MEMTX_OK) {
            s->raw_pipeline_rejects++;
            return;
        }
        if (s->preview_history.enabled && half) {
            preview_publish(&s->preview_history, ys[ch], uvs[ch], w, h, stride);
            nikon_tm_buffer_written(&s->timing_model, ys[ch], uvs[ch], h, stride);
        }
        zr_frame_event(s, "raw", ys[ch], uvs[ch], w, h, stride,
                       half ? 2 : 1, ch, input_frame, scene_epoch);
        s->raw_pipeline_y[ch] = ys[ch]; s->raw_pipeline_uv[ch] = uvs[ch];
        total += ybytes + uvbytes;
    }
    s->video_outputs_off_frames += outputs_off;
    if (!outputs_off && !video_main_commit(s,&main_plan)) { s->raw_pipeline_rejects++;return; }
    if (main_plan.active && !outputs_off) { total+=main_plan.surface.stored[0]+main_plan.surface.stored[1]; }
    if (internal && primary_video) {
        video_source_ram_frame(s, pixel_source, s->video_raw_decoded_epoch);
    }
    /* The enabled inline15430100 stage belongs to this actual image job.
     * Native original event41160002 bit0 releases the graph's auxiliary
     * image wait. Retaining its registers alone left the downstream table
     * refill waiting forever while the other frame counters kept advancing.
     * It now supplies actual Y/RGB histogram bins from a completed output;
     * original processing and silicon timing are unproved. Completion follows all
     * six successful plane writes above, never a configuration/clock alone.
     * Masking retains pending; its own W1C is required before another frame.
     * No firmware version, CPU address, task flag or LCD target is consulted.
     */
    if (lv_histogram) {
        raw_histogram_complete(s,histogram_source);
        s->engine1542_pending[14] |= 1;
    }
    /* Native ZR40e0db5c -> 40eac290 dispatches event410b0002.
     * Registered consumer4107eaa8 tests bit3 and wakes the stream worker;
     * bit1 only sets a generic driver flag and is ignored by that consumer.
     * Bit3 follows all actual RAW-derived plane writes. W1C owns reuse and
     * continuous mode retains its request. Physical line timing unverified. */
    if (s->raw_pipeline_1514_completion_model) {
        lv_flag_event(s, 0);
        s->engine151_pending[isp] |= 8;
        s->raw_pipeline_1514_completions += !video;
        engine151_update_irq(s, isp);
    }
    /* Functional combined-ISP completion after all three real Y/UV
     * transfers. Original ZR40e0ae38 W1C,40e9c8a8 and4107ae48 deliver
     * these bits to the native graph. No guest references, task flags or
     * callbacks are written. Both causes must be acknowledged before reuse.
     * Disabled masks retain status; reset cancels ownership normally.
     * Physical latency and exact silicon processing remain unverified. */
    if (s->raw_pipeline_151c_completion_model) {
        Z9Engine1518 *e = &s->engine1518[source];
        e->pending |= 0x08100000;
        e->stream_frames++;
        /* Original source1 worker compares its data counter3 and then
         * waits for800000. Publish source2 bit29 only after these three
         * completed owned sensor inputs and all six actual Y/UV writes.
         * Never modify its wait flags, callbacks or acknowledge on behalf. */
        if (sensor_secondary && s->video_secondary_source_end_model) {
            s->video_secondary_source_group++;
            if (s->video_secondary_source_group==3) {
                e->pending|=0x20000000;s->video_secondary_source_ends++;
            }
        }
        /* Only completed, decoded internal RAW transfers advance the group.
         * Source0 bit29 is forwarded by the original client to its ordinary
         * frame-end wait; masks retain it and native W1C alone retires it. */
        if (internal && video && source==0 && s->video_source_end_model) {
            s->video_source_group_transfers++;
            if (s->video_source_group_transfers==3) {
                e->pending|=0x20000000;s->video_source_group_ends++;
            }
        }
        engine1518_update_irq(e);
        /* P10 (video-companion-stream-model, opt-in): a primary movie frame
         * (UHD/H.265 STBY and REC) also completes the configured companion
         * source stream (model1518[2], native instance1, LV-size input).
         * Firmware movie modes wait for its bit27 (callback4107c87c ->
         * flag fb40:0x80, LVREG task4108..7fa4) before the frame graph can
         * finish and release its FRONTEND header (0x040e0040 -> bit2).
         * Without it the 20-header pool drains after 20 LV frames. Only
         * the existing W1C retires it; held while still pending. Functional
         * pairing, not measured silicon timing. */
        if (s->video_companion_stream_model && internal && primary_video && source==0) {
            Z9Engine1518 *c2=&s->engine1518[2];
            if (c2->config[0x30/4] && !(c2->pending&0x08100000)) {
                c2->pending|=0x08100000; c2->stream_frames++;
                s->video_companion_stream_events++;
                engine1518_update_irq(c2);
            } else if (c2->config[0x30/4]) {
                s->video_companion_stream_held++;
            }
        }
    }
    /* Complete the configured primary/secondary input pair only
     * after all actual RAW-derived Y/UV transfers succeed. The original
     * group1 ISR/W1C and consumer own the source callbacks and references.
     * Pending is retained while masked and prevents reuse until ACK.
     * The exact physical stage behind bit31 remains unverified. */
    if (s->raw_pipeline_input_pair_model) {
        s->raw_primary_pending |= 0x80000000;
        s->raw_pipeline_input_pair_completions++;
        engine150c_stop_irq_update(s);
    }
    if (internal && s->video_primary_boundaries_model) {
        s->video_primary_boundaries_pending |= s->video_primary_input_boundary_model ? 0x10 : 0x18;
        s->video_primary_boundaries_frames++;
        engine150c_stop_irq_update(s);
    }
    if (sensor_secondary) {
        s->video_secondary_sensor_consumed=s->video_secondary_sensor_epoch;s->video_secondary_sensor_ready=false;
    } else if (internal) {
        s->video_raw_consumed_epoch=s->video_raw_decoded_epoch;s->video_raw_frame_ready=false;
    }
    s->raw_pipeline_frames++;
    s->raw_pipeline_video_frames += video;
    s->video_secondary_isp_frames += secondary_video;
    s->raw_pipeline_bytes += total;
    s->raw_pipeline_row = (row + 1) & 3;
    /* The original40e94934 callback consumes A0 bits0/4 as input boundary
     * notifications, distinct from C0 output bit0. This combined functional
     * ISP completes both sides after the RAW-derived writes. It does not
     * claim physical line timing. Disabled A0 produces no source event. */
    if (s->engine1542_config[input][0x10 / 4] == 1) {
        s->engine1542_pending[input] |= 0x11;
    }
    if (video) { s->engine1542_pending[11] |= 1; }
    /* C1 reports RAW supplier ownership. C0 reports the three actual
     * output plane transfers above. Neither event ACKs the other; the
     * existing pending guard prevents overwriting output until native W1C. */
    if (!internal || yuv_events) { s->engine1542_pending[10] |= 1; }
    if (yuv_events) { s->video_yuv_output_frames++; }
    if (row == 3) {
        s->raw_pipeline_refill_notified = false;
        s->raw_pipeline_wait_bank = true;
        s->raw_pipeline_batches++;
    }
    raw_pipeline_irq_update(s);
    /* Native255 CAPTG waits in410b6c50 for the second input's boundary.
     * The original ISR supplies +210 in payload+4; PPC410b677c maps bit30
     * to flag800000, and410b6ae8 maps bit29 to flag400000. Complete these
     * two active upper paths after real output writes in this combined ISP.
     * This is a functional frame boundary, not measured physical ISP timing. */
    uint32_t primary = ((s->engine150c_active & 2) ? 0x20000000 : 0) |
                       ((s->engine150c_active & 0x10000) ? 0x40000000 : 0);
    primary &= s->engine_150c_init[0x20c / 4];
    if (primary && !s->raw_source_boundary_model) {
        s->raw_primary_pending |= primary;
        s->raw_primary_events++;
        engine150c_stop_irq_update(s);
    }
    /* Native4115a914..a974 consumes global1 bit4, dispatches the firmware's
     * current sequence event and sets its stream boundary flag. The older
     * timing-only model supplied bit7 alone. Here bit4 follows real pixels. */
    event_global1_pixel_boundary(s);
    if (s->raw_pipeline_frames <= 8) {
        fprintf(stderr, "Z9_RAW_PIPELINE frame=%" PRIu64 " row=%u bytes=%" PRIu64
            " Y=%" PRIx64 ":%" PRIx64 ":%" PRIx64 " bank=%u pending=%x; functional Bayer output\n",
            s->raw_pipeline_frames, row, total, ys[0], ys[1], ys[2], bank, s->engine1542_pending[10]);
    }
}

/* Optional prompt pipeline retry (raw-pipeline-prompt-retry-model).
 * The fixed 33 ms lab tick spends whole ticks on a refill IRQ, a bank wait
 * or a gate that clears microseconds later; a newer input then replaces the
 * pending one and that sensor frame never gets its output boundary. The
 * firmware keeps a 0x2d48-byte R3D frontend header (pool of 20) per frame
 * until both its input and output consumers report, so every missed output
 * leaks one header until the next live-view restart. While an actual input
 * frame waits, retry after 1 ms instead of 33 ms (bounded per input).
 * Admission rules are unchanged; only the lab tick spacing differs. */
static bool primary_d980_receive(NikonZ9State *s, bool single_input);
/* PHOTO live view: the ISP is started on the sensor input itself (C0 owns the
 * outputs, no RAW receiver in between) and its source runs. Same submissions as
 * raw_pipeline_frame_tick asks for. */
static bool photo_preview_running(NikonZ9State *s)
{
    return s->raw_pipeline_model && s->raw_pixels && !video_raw_descriptor(s) &&
        !(s->engine151_video_stream_model && s->engine151_active[0] &&
          (s->engine151_latched[0][0x200/4]&~0x10000u)==1) && !video_secondary_isp_ready(s) &&
        s->engine1543_active[0] && !s->engine1543_held[0] && s->engine151_active[1] &&
        s->engine1518[2].config[0x30/4] && !s->primary_reset_stage &&
        (s->engine150c_active&2) && !(s->engine_150c_init[0x18/4]&2) &&
        !(s->engine150c_stop_requested&2);
}
static void raw_pipeline_tick(void *opaque)
{
    NikonZ9State *s = opaque;
    uint64_t frames = s->raw_pipeline_frames;
    uint64_t refills = s->raw_pipeline_refill_requests;
    raw_pipeline_frame_tick(opaque);
    if (source_free(s)) {
        source_free_after_tick(s, frames);
        return;
    }
    if (s->source_pacing.output_owed) {
        if (s->raw_pipeline_frames != frames) {
            s->source_pacing.output_owed = false;
        } else if (s->source_pacing.output_retries) {
            /* refill request or an interrupt not yet taken: this cycle's output follows */
            s->source_pacing.output_retries--;
            timer_mod_anticipate_ns(s->raw_pipeline_timer,
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NIKON_SOURCE_PACING_STEP_NS);
            return;
        }
    }
    if (!s->raw_pipeline_model || !s->raw_pipeline_prompt_retry_model) { return; }
    /* P11 (zr-photo-capture-model): in PHOTO live view the separate refill
     * IRQ at row 3 used a whole 33 ms tick, so only 4 outputs per 5 source
     * inputs completed. Each missing output keeps one frontend header
     * (pool of 20) busy; with a full pool the still capture's own header
     * allocation returns NULL and CAPSVC later faults on its +0xa58.
     * Deliver the following frame 1 ms after the refill request instead. */
    if (s->zr_photo_capture_model && s->raw_pipeline_refill_requests != refills &&
        s->raw_pipeline_frames == frames && !video_raw_descriptor(s) &&
        !(s->engine151_video_stream_model && s->engine151_active[0] &&
          (s->engine151_latched[0][0x200/4] & ~0x10000u) == 1) &&
        !video_secondary_isp_ready(s)) {
        s->zr_photo_refill_retries++;
        timer_mod(s->raw_pipeline_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
        return;
    }
    /* A source-clock input skipped only because the previous secondary
     * input was still in the pipeline is admitted once the pipeline frees
     * it (at most two owed inputs; the normal admission rules decide). */
    uint64_t ticks=s->event_channel_inputs-s->raw_pipeline_prompt_seen_ticks;
    uint64_t inputs=s->video_secondary_sensor_epoch-s->raw_pipeline_prompt_seen_epoch;
    s->raw_pipeline_prompt_seen_ticks=s->event_channel_inputs;
    s->raw_pipeline_prompt_seen_epoch=s->video_secondary_sensor_epoch;
    if (!video_secondary_sensor_route(s) || !s->video_raw_transport_model) {
        s->raw_pipeline_prompt_owed=0;
    } else {
        int64_t owed=(int64_t)s->raw_pipeline_prompt_owed+(int64_t)ticks-(int64_t)inputs;
        s->raw_pipeline_prompt_owed=owed<0?0:owed>2?2:owed;
        if (s->raw_pipeline_prompt_owed && !s->video_secondary_sensor_ready &&
            primary_d980_receive(s,false) &&
            s->video_secondary_sensor_epoch!=s->raw_pipeline_prompt_seen_epoch) {
            s->raw_pipeline_prompt_owed--;s->raw_pipeline_prompt_late_inputs++;
            s->raw_pipeline_prompt_seen_epoch=s->video_secondary_sensor_epoch;
        }
    }
    /* A secondary VIDEO input may still be queued after the ISP switches
     * to PHOTO. Only its own route can consume it. Retrying every 1 ms
     * on that stale input produces spurious PHOTO frames, each restarting
     * the 5 ms PDAF readout timer before it can fire. */
    bool waiting = s->video_raw_frame_ready ||
        (s->video_secondary_sensor_ready && video_secondary_sensor_route(s)) ||
        s->raw_pipeline_prompt_owed;
    if (!waiting) { s->raw_pipeline_prompt_retries_left = 64; return; }
    if (s->raw_pipeline_frames != frames) { s->raw_pipeline_prompt_retries_left = 64; }
    if (s->raw_pipeline_prompt_retries_left) {
        s->raw_pipeline_prompt_retries_left--;s->raw_pipeline_prompt_retries++;
        timer_mod(s->raw_pipeline_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    }
}

static bool get_raw_source_pacing_model(Object *obj, Error **errp)
{ return NIKON_Z9_LAB(obj)->source_pacing.enabled; }
static void set_raw_source_pacing_model(Object *obj, bool value, Error **errp)
{ NIKON_Z9_LAB(obj)->source_pacing.enabled = value; }
static char *get_raw_source_pacing_state(Object *obj, Error **errp)
{
    NikonSourcePacing *p=&NIKON_Z9_LAB(obj)->source_pacing;
    return g_strdup_printf("{\"enabled\":%s,\"holding\":%s,\"holds\":%" PRIu64
        ",\"steps\":%" PRIu64 ",\"timeouts\":%" PRIu64 "}",p->enabled?"true":"false",
        p->holding?"true":"false",p->holds,p->steps,p->timeouts);
}

static bool get_encoder_source_backpressure_model(Object *obj, Error **errp)
{ return NIKON_Z9_LAB(obj)->encoder_source_backpressure_model; }
static void set_encoder_source_backpressure_model(Object *obj, bool value, Error **errp)
{ NIKON_Z9_LAB(obj)->encoder_source_backpressure_model = value; }

static bool get_video_companion_stream_model(Object *obj, Error **errp)
{ return NIKON_Z9_LAB(obj)->video_companion_stream_model; }
static void set_video_companion_stream_model(Object *obj, bool value, Error **errp)
{ NIKON_Z9_LAB(obj)->video_companion_stream_model = value; }
static char *get_video_companion_stream_state(Object *obj, Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);
    return g_strdup_printf("{\"enabled\":%s,\"events\":%" PRIu64 ",\"held\":%" PRIu64 ",\"pending\":%u,\"stream_enabled\":%u,"
        "\"encoder_backpressure\":%s,\"encoder_waits\":%" PRIu64 "}",
        s->video_companion_stream_model?"true":"false",s->video_companion_stream_events,
        s->video_companion_stream_held,s->engine1518[2].pending,s->engine1518[2].config[0x30/4],
        s->encoder_source_backpressure_model?"true":"false",s->encoder_source_backpressure_waits);
}

static bool get_raw_pipeline_prompt_retry_model(Object *obj, Error **errp)
{ return NIKON_Z9_LAB(obj)->raw_pipeline_prompt_retry_model; }

static void set_raw_pipeline_prompt_retry_model(Object *obj, bool value, Error **errp)
{ NIKON_Z9_LAB(obj)->raw_pipeline_prompt_retry_model = value; }

static bool get_raw_pipeline_model(Object *obj, Error **errp)
{
    return NIKON_Z9_LAB(obj)->raw_pipeline_model;
}

static void set_raw_pipeline_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->engine1542_irq) {
        error_setg(errp, "raw-pipeline-model is immutable after realization");
        return;
    }
    s->raw_pipeline_model = value;
}

static char *get_raw_pipeline_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    GString *out = g_string_new(NULL);
    g_string_append_printf(out, "{\"enabled\":%s,\"frames\":%" PRIu64
        ",\"bytes\":%" PRIu64 ",\"rejects\":%" PRIu64 ",\"next_row\":%u,"
        "\"primary_pending\":%u,\"primary_events\":%" PRIu64 ",\"primary_acks\":%" PRIu64 ","
        "\"bank\":%u,\"wait_bank\":%s,\"batches\":%" PRIu64 ",\"repeated_batches\":%" PRIu64 ","
        "\"outputs_off_frames\":%" PRIu64 ",\"cache_hits\":%" PRIu64 ",\"cache_misses\":%" PRIu64 ","
        "\"input_sha256\":\"%s\",\"camera_acceptance\":false,\"outputs\":[",
        s->raw_pipeline_model ? "true" : "false", s->raw_pipeline_frames,
        s->raw_pipeline_bytes, s->raw_pipeline_rejects, s->raw_pipeline_row,
        s->raw_primary_pending, s->raw_primary_events, s->raw_primary_acks,
        s->raw_pipeline_bank, s->raw_pipeline_wait_bank ? "true" : "false", s->raw_pipeline_batches,
        s->raw_pipeline_repeated_batches, s->video_outputs_off_frames,
        s->raw_pipeline_cache_hits, s->raw_pipeline_cache_misses,
        s->statistics_raw_sha256 ? s->statistics_raw_sha256 : "");
    for (unsigned ch = 0; ch < 3; ch++) {
        g_string_append_printf(out, "%s{\"width\":%u,\"height\":%u,\"stride\":%u,"
            "\"y\":%" PRIu64 ",\"uv\":%" PRIu64 ",\"format\":\"%s\","
            "\"roi\":[%u,%u,%u,%u]}",
            ch ? "," : "", s->raw_pipeline_width[ch], s->raw_pipeline_height[ch],
            s->raw_pipeline_stride[ch], s->raw_pipeline_y[ch], s->raw_pipeline_uv[ch],
            s->raw_pipeline_uv_half[ch] ? "NV12" : "NV16",
            s->raw_pipeline_roi_x[ch], s->raw_pipeline_roi_y[ch],
            s->raw_pipeline_roi_w[ch], s->raw_pipeline_roi_h[ch]);
    }
    /* Live register words, distinct from the last rendered Bayer ROI. */
    g_string_append(out, "],\"scalers\":[");
    for (unsigned ch = 0; ch < 4; ch++) {
        g_string_append(out, ch ? ",[" : "[");
        for (unsigned i = 0; i < 16; i++) {
            g_string_append_printf(out, "%s%u", i ? "," : "", s->engine1542_config[15 + ch][i]);
        }
        g_string_append_c(out, ']');
    }
    g_string_append_printf(out,"],\"video_stream_enabled\":%s,\"video_frames\":%" PRIu64 ",\"video_isp_acks\":%" PRIu64 ",\"video_source_acks\":%" PRIu64 ",\"video_isp_pending\":%u,\"video_source_pending\":%u,\"scope\":\"functional streamed Bayer, simplified ISP, checked RAM outputs and original IRQ ownership; physical sensor protocol and movie encoding unproved\"}",
        s->engine151_video_stream_model ? "true" : "false",s->raw_pipeline_video_frames,
        s->raw_pipeline_video_acks,s->engine1518[0].stream_acks,
        s->engine151_pending[0],s->engine1518[0].pending);
    g_string_truncate(out,out->len-1);
    g_string_append_printf(out,",\"bank_written\":[%" PRIu64 ",%" PRIu64 "],\"main_written\":[%u,%u],\"main_armed\":%s,"
        "\"c1_selected\":%u,\"c0_selected\":%u,\"refill_notified\":%s,\"refill_requests\":%" PRIu64 ",\"refill_ns\":%" PRIu64
        ",\"bank_writes\":%" PRIu64 ",\"bank_write_ns\":%" PRIu64 ",\"ring_latched\":%s,\"now_ns\":%" PRId64 ",\"pend10\":%u,\"pend11\":%u",
        s->raw_pipeline_bank_written[0],s->raw_pipeline_bank_written[1],s->video_main_written[0],s->video_main_written[1],
        video_main_armed(s)?"true":"false",s->engine1542_config[11][2]&1,s->engine1542_config[10][2]&1,
        s->raw_pipeline_refill_notified?"true":"false",s->raw_pipeline_refill_requests,s->raw_pipeline_refill_ns,
        s->raw_pipeline_bank_writes,s->raw_pipeline_bank_write_ns,s->video_raw_ring_latched?"true":"false",
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),s->engine1542_pending[10],s->engine1542_pending[11]);
    g_string_append_printf(out,",\"prompt_retries\":%"PRIu64",\"photo_refill_retries\":%"PRIu64",\"photo_stopped_clock_frames\":%"PRIu64",\"prompt_late_inputs\":%"PRIu64",\"histogram_frames\":%"PRIu64
        ",\"histogram_samples\":%"PRIu64",\"histogram_source\":%u,\"histogram_luma\":%s,"
        "\"histogram_matrix\":%s,\"histogram_planes\":%u,\"histogram_matrix_frames\":%"PRIu64
        ",\"histogram_cfg\":[%u,%u,%u,%u,%u]}",
        s->raw_pipeline_prompt_retries,s->zr_photo_refill_retries,s->zr_photo_stopped_clock_frames,s->raw_pipeline_prompt_late_inputs,s->raw_histogram_frames,s->raw_histogram_samples,s->raw_histogram_source,
        s->raw_histogram_luma?"true":"false",s->raw_histogram_matrix?"true":"false",
        s->raw_histogram_planes,s->raw_histogram_matrix_frames,
        s->engine1542_config[14][0],s->engine1542_config[14][1],s->engine1542_config[14][2],
        s->engine1542_config[14][3],s->engine1542_config[14][4]);
    raw_admission_json(s,out);
    return g_string_free(out, false);
}

static bool get_raw_pipeline_1514_completion_model(Object *obj, Error **errp)
{
    return NIKON_Z9_LAB(obj)->raw_pipeline_1514_completion_model;
}

static void set_raw_pipeline_1514_completion_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->engine1542_irq) {
        error_setg(errp, "raw-pipeline-1514-completion-model is immutable after realization");
        return;
    }
    s->raw_pipeline_1514_completion_model = value;
}

static char *get_raw_pipeline_1514_completion_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    return g_strdup_printf("{\"enabled\":%s,\"completions\":%" PRIu64
        ",\"acks\":%" PRIu64 ",\"pending\":%u,\"camera_acceptance\":false,"
        "\"scope\":\"optional streaming ISP completion after real pixel DMA; physical timing unverified\"}",
        s->raw_pipeline_1514_completion_model ? "true" : "false",
        s->raw_pipeline_1514_completions, s->raw_pipeline_1514_acks,
        s->engine151_pending[1] & 8);
}

static bool get_raw_pipeline_151c_completion_model(Object *obj, Error **errp)
{
    return NIKON_Z9_LAB(obj)->raw_pipeline_151c_completion_model;
}

static void set_raw_pipeline_151c_completion_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->image_ram.ram || s->image_ram.rom_device) {
        error_setg(errp, "raw-pipeline-151c-completion-model is immutable after realization");
        return;
    }
    s->raw_pipeline_151c_completion_model = value;
}

static char *get_raw_pipeline_151c_completion_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    Z9Engine1518 *e = &s->engine1518[2];
    return g_strdup_printf("{\"enabled\":%s,\"completions\":%" PRIu64
        ",\"acks\":%" PRIu64 ",\"cancelled\":%" PRIu64 ",\"pending\":%u,"
        "\"scope\":\"functional combined ISP source boundary after actual pixel DMA\","
        "\"physical_timing_verified\":false}",
        s->raw_pipeline_151c_completion_model ? "true" : "false",
        e->stream_frames, e->stream_acks, e->stream_cancelled,
        e->pending & 0x08100000);
}

static bool get_raw_pipeline_input_pair_model(Object *obj, Error **errp)
{
    return NIKON_Z9_LAB(obj)->raw_pipeline_input_pair_model;
}

static void set_raw_pipeline_input_pair_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (s->image_ram.ram || s->image_ram.rom_device) {
        error_setg(errp, "raw-pipeline-input-pair-model is immutable after realization");
        return;
    }
    s->raw_pipeline_input_pair_model = value;
}

static char *get_raw_pipeline_input_pair_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    return g_strdup_printf("{\"enabled\":%s,\"completions\":%" PRIu64
        ",\"acks\":%" PRIu64 ",\"cancelled\":%" PRIu64 ",\"pending\":%u,"
        "\"scope\":\"functional source input pair after actual pixel DMA\","
        "\"physical_timing_verified\":false}",
        s->raw_pipeline_input_pair_model ? "true" : "false",
        s->raw_pipeline_input_pair_completions, s->raw_pipeline_input_pair_acks,
        s->raw_pipeline_input_pair_cancelled, s->raw_primary_pending & 0x80000000);
}
