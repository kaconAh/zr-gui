/* SPDX-License-Identifier: GPL-2.0-or-later
 * Authored functional Wave5-compatible HEVC/AVC device. The compatible 5210
 * identity is an explicit virtual profile, not measured Nikon silicon.
 * Original microcode execution is required by default and is not available.
 * Explicit diagnostic mode: actual input RAM -> x265 -> actual output RAM.
 * Opaque code DMA checks never prove vendor ISA execution. No files or RTOS
 * flags are injected. The host reference buffers belong to this backend.
 */
#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "exec/icount.h"
#include "nikon-wave5-codec.h"
#include "nikon-wave5-decode.h"
#include "nikon-wave5-ring.h"
#include "nikon-wave5-source.h"

#define WL_W5_BASE UINT64_C(0x16010000)
#define WL_W5_INSTANCES 4
#define WL_W5_DEC_MAX_FB 32
#define WL_W5_REG(off) ((off) / 4)

typedef struct WlWave5DecFb {
    bool valid;
    uint32_t bus_y, bus_cb, bus_cr;
    uint32_t stride;
    uint32_t pic_info; /* W5_COMMON_PIC_INFO (0x118) */
    uint32_t sfb_opt;  /* W5_SFB_OPTION (0x104) */
} WlWave5DecFb;

typedef struct WlWave5Instance {
    bool created, configured, buffers, result, sequence_result, ring;
    bool is_dec, high_tier;
    unsigned width, height, depth, fps_n, fps_d;
    unsigned keyframe_period;
    unsigned source_index, bytes, nal_type, output_bus;
    unsigned main_surface;
    unsigned codec_mode;
    unsigned crop[4]; /* left, top, right, bottom: coded-surface pixels */
    int recon_index;
    uint32_t submit_tick, complete_tick;
    uint64_t pictures, output;
    WlWave5Ring bitstream; /* valid when ring is set */
    uint64_t work_physical;
    unsigned work_bus, work_capacity;
    bool report_requested;
    uint32_t header_lengths[4]; /* AUD, VPS (HEVC only), SPS, PPS; no prefix */
    WlHevcCodec *codec;
    /* ENC: sources taken, and per source (index & 7) what its coded picture
     * returns. The GOP group has at most 4 pictures. */
    WlGopRequest gop;
    WlRateRequest rate;
    uint32_t gop_pictures[8];
    unsigned gop_count, pic_type;
    uint64_t sources, result_pts;
    struct { unsigned index, surface; } taken[8];
    /* DEC state (modes 0 = HEVC DEC, 2 = AVC DEC) */
    WlVideoDecoder *dec;
    uint32_t bs_start, bs_size, bs_rd_ptr, bs_wr_ptr;
    uint64_t bs_physical;
    uint32_t bs_endian, bs_mode;
    bool bs_end_flag, dec_wtl;
    unsigned dec_min_fb, dec_delay, dec_profile, dec_level;
    uint32_t disp_flag, dec_written; /* decoded slots with a successful DMA pending display */
    int32_t dec_display_idx, dec_decoded_idx;
    uint32_t dec_pic_type, dec_poc;
    uint32_t dec_rd_ptr, dec_wr_ptr;
    unsigned dec_linear_count, dec_fbc_count;
    WlWave5DecFb dec_linear_fb[WL_W5_DEC_MAX_FB];
    WlWave5DecFb dec_fbc_fb[WL_W5_DEC_MAX_FB];
    unsigned failure;     /* reason for GET_RESULT when the picture command failed, 0: it did not */
    uint64_t encode_failures;
} WlWave5Instance;

typedef struct WlWave5Job {
    struct WlWave5State *owner;
    WlWave5Instance *instance;
    uint8_t *input;
    unsigned strides[3], source_index, nal_type;
    unsigned main_surface;
    uint64_t output, pts;
    unsigned capacity, input_bytes, output_bus;
    uint32_t input_crc;
    GByteArray *encoded;
    unsigned stored;      /* encoded bytes already in guest RAM */
    bool stalled;         /* waits (or waited) for the next bitstream buffer */
    bool picture;         /* false: parameter sets or EOS */
    bool flush;           /* no source; a picture of the reordered GOP is due */
    WlVideoResult coded;
    int recon_index;
    bool done, valid;
} WlWave5Job;

typedef struct WlWave5State {
    NikonZ9State *board;
    uint32_t regs[0x2000 / 4], pending, interrupt_mask;
    bool booted, sleeping, busy, lossless;
    unsigned last_command, instances, fio_address;
    uint32_t fio_data, fio_words[18];
    uint64_t writes, reads, commands, completions, rejections, resets;
    uint32_t external_reset_held;
    uint64_t external_resets;
    uint64_t boot_bytes, input_bytes, output_bytes;
    uint64_t boot_physical;
    uint32_t boot_crc, input_crc, output_crc;
    const char *boot_rejection, *source_rejection;
    WlWave5Instance instance[WL_W5_INSTANCES];
    WlWave5Job *job;
    QemuMutex lock;
    QemuCond finished;    /* a job is done; lock */
    QEMUTimer *timer;
    qemu_irq irq;
} WlWave5State;

static const uint16_t wave5_fio_offsets[] = {
    0x88f0,0x88f4,0xfe10,0xfe14,0x8e10,0x8e14,0x9e10,0x9e14,
    0xfe0c,0xfec0,0xfee0,0xfea0,0xfea4,0xfea8,0xfeac,0xff00,
    0xfe64,0xfe6c
};

static bool wave5_bus_stopped(WlWave5State *w)
{
    return w->fio_words[0] || w->fio_words[2] || w->fio_words[4] || w->fio_words[6];
}

static bool wave5_fio(WlWave5State *w,uint32_t control)
{
    if (control&~0x1ffffU) { return false; }
    unsigned address=control&0xffff,index;
    for (index=0;index<G_N_ELEMENTS(wave5_fio_offsets);index++) {
        if (wave5_fio_offsets[index]==address) { break; }
    }
    if (index==G_N_ELEMENTS(wave5_fio_offsets)) { return false; }
    uint32_t value=w->regs[WL_W5_REG(0x24)];
    bool status=index==1 || index==3 || index==5 || index==7;
    if (control&0x10000) {
        /* Original INIT40e53eb8 posts both SRAM-side configuration words
         * before the core-start request. These retain configuration only;
         * they cannot release or complete any microcode work. */
        if ((w->busy && index>=8) || ((index==16 || index==17) && value&~15U)) { return false; }
        if (status || (index==0 && value!=0 && value!=0x100) ||
            (index==2 && value!=0 && value!=7 && value!=255) ||
            ((index==4 || index==6) && value!=0 && value!=7)) { return false; }
        w->fio_words[index]=value;
    } else if (status) {
        bool held=w->fio_words[index-1]!=0;
        /* Existing accepted DMA drains before the bus-stop status becomes
         * idle. An unretired result/IRQ is still separately reset-protected. */
        if (!held || w->busy) { value=0; }
        else if (index==3 && w->fio_words[2]==255) { value=0; }
        else { value=0x3f; } /* pinned Nikon VDI compares exactly 0x3f */
        w->regs[WL_W5_REG(0x24)]=value;
    } else { w->regs[WL_W5_REG(0x24)]=w->fio_words[index]; }
    w->fio_address=address;w->regs[WL_W5_REG(0x20)]=control|0x80000000;
    return true;
}

static bool wave5_address(NikonZ9State *s, uint64_t address, uint64_t bytes, uint64_t *physical)
{
    if (!bytes || bytes > 256 * MiB) { return false; }
    /* Original VDI supplies the AXI address high word through FIO FEC0.
     * Apply it consistently to code, source and bitstream reservations;
     * otherwise a native low address can refer to an unrelated lab bank. */
    if (s->wave5 && s->wave5->fio_words[9]) {
        uint64_t extended=((uint64_t)s->wave5->fio_words[9]<<32)|address;
        if (!dma_ram_range(s,extended,bytes)) { return false; }
        *physical=extended;return true;
    }
    if (address>=UINT64_C(0x40000000) && address<UINT64_C(0x60000000)) {
        /* Declared virtual 32-bit AXI aperture, independently checked
         * against actual work RAM. Physical EXPEED master16 is unmeasured. */
        uint64_t mapped=UINT64_C(0xa00000000)+address-UINT64_C(0x40000000);
        if (address+bytes>UINT64_C(0x60000000) || !dma_ram_range(s,mapped,bytes)) { return false; }
        *physical=mapped;return true;
    }
    /* The explicit lab bus aperture overlaps low physical firmware RAM.
     * Resolve encoded DMA addresses first, rather than silently reading or
     * writing another RAM region at the same numerical 32-bit address. */
    if (raw_pipeline_address(s,address,bytes,physical) && dma_ram_range(s,*physical,bytes)) { return true; }
    if (address>=UINT64_C(0xa00000000) && dma_ram_range(s,address,bytes)) { *physical=address;return true; }
    return false;
}

static bool wave5_code_address(WlWave5State *w,uint32_t address,uint64_t bytes,uint64_t *physical)
{
    uint32_t high=w->fio_words[9]; /* FEC0: original VDI program extension */
    if (high) {
        uint64_t extended=((uint64_t)high<<32)|address;
        if (!bytes || bytes>4*MiB || !dma_ram_range(w->board,extended,bytes)) { return false; }
        *physical=extended;return true;
    }
    return wave5_address(w->board,address,bytes,physical);
}

static void wave5_irq_update(WlWave5State *w)
{
    bool asserted=(w->pending&w->interrupt_mask)!=0;
    w->regs[WL_W5_REG(0x30)]=w->pending;
    w->regs[WL_W5_REG(0x44)]=w->pending != 0;
    w->regs[WL_W5_REG(0x4c)]=w->pending;
    /* Original ZR ISR reads the shared controller before the VPU reason.
     * Only completed, enabled VPU work owns aggregate bit0. */
    w->board->video_processing_global[3]=
        (w->board->video_processing_global[3]&~1U)|asserted;
    if (w->irq) { qemu_set_irq(w->irq,asserted); }
}

/* Interrupt only: work that ends outside a command must not touch the
 * command registers, the driver may be filling them. */
static void wave5_raise(WlWave5State *w, unsigned instance, unsigned reason)
{
    if (instance<WL_W5_INSTANCES) {
        /* Native ISR retires per-instance bitmaps by read/modify/write.
         * Do not advertise an instance before its command has completed. */
        if (reason&((1U<<6)|(1U<<9))) { w->regs[WL_W5_REG(0x1fc)]|=1U<<instance; }
        if (reason&(1U<<8)) { w->regs[WL_W5_REG(0x1e8)]|=1U<<instance; }
        if (reason&(1U<<15)) { w->regs[WL_W5_REG(0x1e4)]|=1U<<instance; }
    }
    w->pending|=reason;w->completions++;wave5_irq_update(w);
}

static void wave5_complete(WlWave5State *w, unsigned reason)
{
    /* A picture waiting for a bitstream buffer still occupies the encoder,
     * but not the command interface. */
    w->busy=false;w->board->wave5_busy=w->job!=NULL;
    w->regs[WL_W5_REG(0x70)]=0;
    w->regs[WL_W5_REG(0x108)]=1;w->regs[WL_W5_REG(0x10c)]=0;
    wave5_raise(w,w->regs[WL_W5_REG(0x110)]&0xffff,reason);
}

static uint32_t wave5_virtual_tick(void)
{
    /* Recorded command latency on the lab virtual clock. These are not
     * vendor instruction counts or measured physical silicon timing. */
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)/256;
}

static bool wave5_report(WlWave5State *w,WlWave5Instance *i)
{
    if (!i->report_requested) { return true; }
    /* Original ZR40e3c810 reads RET1a8+100 into the four header lengths;
     * 402ff918 adds a four-byte prefix to each before copying AUD/VPS/SPS/PPS.
     * Zero-filled header reports formerly produced four-byte empty NALs.
     * Report actual output lengths in the guest-owned CREATE reservation.
     * Picture statistics remain unmodeled, not original ISP arithmetic. */
    uint8_t report[16]={0};
    for (unsigned n = 0; n < 4; n++) { stl_le_p(report + 4 * n, i->header_lengths[n]); }
    return i->work_capacity>=0x110 &&
        address_space_write(&address_space_memory,i->work_physical+0x100,
            MEMTXATTRS_UNSPECIFIED,report,sizeof(report))==MEMTX_OK;
}

static void *wave5_encode_worker(void *opaque)
{
    WlWave5Job *job=opaque;WlWave5Instance *i=job->instance;
    unsigned bpp=i->depth>8 ? 2 : 1;
    uint8_t *planes[3]={job->input,job->input+(uint64_t)i->width*i->height*bpp,
        job->input+(uint64_t)i->width*i->height*bpp*5/4};
    if (!job->flush) { job->input_crc=crc32(0,job->input,job->input_bytes); }
    bool valid=wl_video_picture(i->codec,job->flush ? NULL : planes,job->strides,job->pts,job->encoded,&job->coded);
    /* Tests only: this picture and all later ones fail like after a codec error. */
    const char *fail=getenv("ZR_WAVE5_FAIL_PICTURE");
    if (fail && *fail && !job->flush && job->pts>=(uint64_t)atoi(fail)) { valid=false; }
    if (!valid && job->flush && i->encode_failures) {
        /* The failure is reported already. The stream still ends, so STOP does too. */
        memset(&job->coded,0,sizeof(job->coded));g_byte_array_set_size(job->encoded,0);
        job->coded.end=valid=true;
    }
    job->nal_type=job->coded.nal_type;
    /* Diagnostic only (P13): ZR_WAVE5_HOST_DELAY_MS simulates a slow host encoder. */
    static int host_delay_ms=-1;
    if (host_delay_ms<0) { const char *e=getenv("ZR_WAVE5_HOST_DELAY_MS"); host_delay_ms=e?atoi(e):0; }
    if (host_delay_ms>0) { g_usleep((gulong)host_delay_ms*1000); }
    qemu_mutex_lock(&job->owner->lock);
    job->valid=valid;job->done=true;
    qemu_cond_signal(&job->owner->finished);
    qemu_mutex_unlock(&job->owner->lock);
    return NULL;
}

/* Leases of sources whose coded picture was not returned. */
static void wave5_release_taken(WlWave5State *w,WlWave5Instance *i)
{
    for (unsigned n=0;n<G_N_ELEMENTS(i->taken);n++) {
        video_main_release(w->board,i->taken[n].surface);i->taken[n].surface=0;
    }
}

static void wave5_job_free(WlWave5Job *job)
{
    g_free(job->input);g_byte_array_unref(job->encoded);g_free(job);
}

/* Copy the encoded bytes to the guest. 1: all stored, 0: bitstream buffer
 * full, -1: error. */
static int wave5_store(WlWave5State *w,WlWave5Instance *i,WlWave5Job *job)
{
    if (!i->ring) {
        return job->encoded->len<=job->capacity &&
            dma_ram_range(w->board,job->output,job->capacity) &&
            address_space_write(&address_space_memory,job->output,MEMTXATTRS_UNSPECIFIED,
                                job->encoded->data,job->encoded->len)==MEMTX_OK ? 1 : -1;
    }
    while (job->stored<job->encoded->len) {
        uint64_t to;
        unsigned n=wl_ring_take(&i->bitstream,job->encoded->len-job->stored,&to);
        if (!n) { return 0; }
        if (address_space_write(&address_space_memory,to,MEMTXATTRS_UNSPECIFIED,
                                job->encoded->data+job->stored,n)!=MEMTX_OK) { return -1; }
        job->stored+=n;
    }
    return 1;
}

/* Bitstream buffer full: keep the rest of the picture, accept the command
 * and tell the driver. UPDATE_BS continues. */
static void wave5_stall(WlWave5State *w,WlWave5Instance *i,WlWave5Job *job,bool resumed)
{
    job->stalled=true;
    fprintf(stderr,"wave5: bitstream buffer full, instance=%u bus=%x size=%x stored=%u of %u pictures=%u\n",
            (unsigned)(i-w->instance),i->bitstream.bus,i->bitstream.size,job->stored,job->encoded->len,(unsigned)i->pictures);
    if (resumed) { wave5_raise(w,i-w->instance,1U<<15); }
    else { w->regs[WL_W5_REG(0x1e0)]=1;wave5_complete(w,1U<<15); }
}

static void wave5_result(WlWave5State *w,WlWave5Instance *i,WlWave5Job *job)
{
    i->bytes=job->encoded->len;i->output=job->output;i->output_bus=job->output_bus;
    i->nal_type=job->nal_type;i->source_index=job->source_index;i->result=true;
    i->complete_tick=wave5_virtual_tick();
    if (job->picture) {
        if (!job->flush) {
            /* The video clock counts sources, not returned pictures. */
            i->sources++;w->board->serial5_pcm_encoded_pictures++;
            i->taken[job->pts&7].index=job->source_index;i->taken[job->pts&7].surface=job->main_surface;
            w->input_bytes+=job->input_bytes;w->input_crc=job->input_crc;
        }
        if (job->coded.delayed) {
            /* RECON_IDX_FLAG_ENC_DELAY: ZR 40e3c8e0 takes no picture and no
             * released source from this result and goes on. */
            i->recon_index=-2;i->source_index=UINT32_MAX;
        } else {
            unsigned slot=job->coded.pts&7;
            i->pictures++;i->recon_index=(i->pictures-1)%2;
            i->pic_type=job->coded.pic_type;i->result_pts=job->coded.pts;
            i->source_index=i->taken[slot].index;
            i->main_surface=i->taken[slot].surface;i->taken[slot].surface=0;
        }
    } else { i->recon_index=job->recon_index; }
    w->output_bytes+=i->bytes;w->output_crc=crc32(0,job->encoded->data,job->encoded->len);
}

/* Instance closed or core reset while a picture waits for a buffer. */
static void wave5_discard_stalled(WlWave5State *w)
{
    if (!w->job || w->busy) { return; }
    timer_del(w->timer);
    video_main_release(w->board,w->job->main_surface);
    wave5_job_free(w->job);w->job=NULL;w->board->wave5_busy=false;
}

/*
 * Guest time of one picture. The VPU works in parallel with the CPUs, so the
 * command takes time that depends on the recording and never on the host: half
 * a frame period, a functional value, not a measured one. The host encoder runs
 * during it; when it needs longer, the guest clock waits (wave5_host_wait).
 * A flush has no source left and only returns what was made before.
 */
#define WL_W5_PICTURE_MIN_NS 1000000
#define WL_W5_PICTURE_MAX_NS 20000000
#define WL_W5_HOST_SLICE_MS 20

static int64_t wave5_picture_ns(const WlWave5Instance *i, bool flush)
{
    if (flush || !i->fps_n || !i->fps_d) { return WL_W5_PICTURE_MIN_NS; }
    uint64_t half = UINT64_C(500000000) * i->fps_d / i->fps_n;
    return MIN(MAX(half, WL_W5_PICTURE_MIN_NS), WL_W5_PICTURE_MAX_NS);
}

/* Host time must not become guest time: an idle guest skips from timer to timer,
 * so polling the encoder once per guest millisecond let a slow one use up the 1 s
 * request timeouts of the firmware. It then repeated the picture, STOP found no end
 * of stream and the next REC crashed. The timer runs in the vCPU thread, no guest
 * instruction runs and the clock stands still until this returns. The BQL is free
 * meanwhile: the monitor and the window go on. */
static bool wave5_host_wait(WlWave5State *w, WlWave5Job *job)
{
    bql_unlock();
    qemu_mutex_lock(&w->lock);
    if (!job->done) { qemu_cond_timedwait(&w->finished, &w->lock, WL_W5_HOST_SLICE_MS); }
    bool done = job->done;
    qemu_mutex_unlock(&w->lock);
    bql_lock();
    return done;
}

static void wave5_tick(void *opaque)
{
    WlWave5State *w=opaque;WlWave5Job *job=w->job;
    if (!job) { return; }
    qemu_mutex_lock(&w->lock);bool done=job->done;qemu_mutex_unlock(&w->lock);
    /* wave5-sync-completion=off keeps the old polling for A/B runs. Without icount the
     * guest clock is the host's and nothing can hold it. */
    bool hold=icount_enabled() && (w->board->wave5_sync_completion || !w->board->wave5_sync_explicit);
    if (!done && hold) { done=wave5_host_wait(w,job); }
    if (!done) {
        /* 1 ns: due again at once, the clock does not get past it. Also lets a pause or power off in. */
        timer_mod(w->timer,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+(hold ? 1 : 1000000));return;
    }
    WlWave5Instance *i=job->instance;
    bool resumed=job->stalled;
    if (job->valid && job->coded.end) {
        /* Last answer after the flush: the same end of stream as without reordering. */
        static const uint8_t eos[]={0,0,0,1,0x0a,0x80};
        g_byte_array_append(job->encoded,eos,sizeof(eos));
        job->coded.end=false;job->picture=false;job->recon_index=-1;job->nal_type=10;
    }
    int stored=job->valid && job->coded.delayed ? 1 :
        job->valid && job->encoded->len ? wave5_store(w,i,job) : -1;
    if (!stored) { wave5_stall(w,i,job,resumed);return; }
    if (stored>0 && !wave5_report(w,i)) { stored=-1; }
    w->job=NULL;
    if (stored>0) {
        wave5_result(w,i,job);
        if (resumed) { wave5_raise(w,i-w->instance,1U<<8);w->board->wave5_busy=false; }
        else { w->regs[WL_W5_REG(0x1e0)]=1;wave5_complete(w,1U<<8); }
    } else {
        /* An actual encoder error or overflow is a failed picture, never a
         * zero-byte successful one. The command itself was accepted: it ends
         * with its interrupt, and GET_RESULT tells the failure (1dc = 0, reason
         * in 1d8; ZR 40e599f8 -> 40e59c34). Without the interrupt the firmware
         * waits for ever and recording cannot be stopped. The reason of an
         * overflow (10000) is known from that code, the one of a codec error is not. */
        bool overflow=job->valid && !i->ring && job->encoded->len>job->capacity;
        fprintf(stderr,"wave5: encoder failure, picture lost: instance=%u source=%" PRIu64 " returned=%" PRIu64 " %s\n",
                (unsigned)(i-w->instance),job->pts,i->pictures,
                !job->valid ? "codec error" : overflow ? "output buffer too small" : "no output");
        fprintf(stderr,"Z9_WAVE5_ENCODE_FAIL valid=%d len=%u capacity=%" PRIu64 " dma=%d width=%u height=%u pictures=%u\n",
                job->valid,job->encoded->len,(uint64_t)job->capacity,
                dma_ram_range(w->board,job->output,job->capacity),i->width,i->height,(unsigned)i->pictures);
        i->failure=overflow ? 0x10000 : 1;i->encode_failures++;
        i->bytes=0;i->result=true;i->recon_index=-2;i->source_index=UINT32_MAX;
        i->complete_tick=wave5_virtual_tick();
        if (job->picture && !job->flush) { i->sources++;w->board->serial5_pcm_encoded_pictures++; }
        w->rejections++;
        /* Pictures held for the reordering are not returned any more. The
         * firmware sends no other command after an error, so a surface kept
         * here would stop the camera output, and with it the end of REC. */
        wave5_release_taken(w,i);
        video_main_release(w->board,job->main_surface);
        if (resumed) { wave5_raise(w,i-w->instance,1U<<8);w->board->wave5_busy=false; }
        else { w->regs[WL_W5_REG(0x1e0)]=1;wave5_complete(w,1U<<8); }
    }
    wave5_job_free(job);
}

typedef struct WlWave5Unpack {
    WlWave5Job *job;
    const uint8_t *decoded;
    const uint64_t *offsets;
    unsigned plane,samples,stride,endian,packing;
    bool justified,interleaved,nv21;
} WlWave5Unpack;

static void wave5_unpack_row(const WlWave5Unpack *c,unsigned y,const uint8_t *row)
{
    /* Native SRC_FORMAT332 inverts VDI32-bit-big code3 to12.
     * Reverse byte lanes within each 32-bit storage word before
     * sample unpacking. Complete rows and padding remain intact;
     * another endian/layout still requires its own contract. */
    WlWave5Job *job=c->job;
    bool pair=c->interleaved && c->plane==1;
    unsigned first=pair && c->nv21 ? 2 : c->plane;
    wl_wave5_source_row(job->input+c->offsets[first]+(uint64_t)y*job->strides[first],
        pair ? job->input+c->offsets[3-first]+(uint64_t)y*job->strides[3-first] : NULL,
        row,c->samples,c->packing,c->endian==12,c->justified);
}

static void wave5_unpack_rows(void *opaque,unsigned begin,unsigned end)
{
    const WlWave5Unpack *c=opaque;
    for (unsigned y=begin;y<end;y++) { wave5_unpack_row(c,y,c->decoded+(uint64_t)y*c->stride); }
}

static bool wave5_snapshot(WlWave5State *w,WlWave5Instance *i,WlWave5Job *job)
{
    w->source_rejection="unsupported source format";
    uint32_t format=w->regs[WL_W5_REG(0x158)];
    unsigned packing=(format>>3)&3,justified=(format>>5)&1,layout=format&7;
    unsigned endian=(format>>6)&15;
    if (format&~0x3ffU || packing==3 || layout>3 || (endian!=0 && endian!=15 && endian!=12) ||
        (i->depth==10 && packing==0) || (i->depth==8 && packing!=0)) { return false; }
    unsigned sy=w->regs[WL_W5_REG(0x154)]>>16,sc=w->regs[WL_W5_REG(0x154)]&0xffff;
    unsigned bpp=i->depth>8 ? 2 : 1;
    bool interleaved=layout&2,nv21=layout&1;
    uint64_t addresses[3],sizes[3];
    unsigned rows[3]={i->height,i->height/2,i->height/2};
    unsigned samples[3]={i->width,interleaved ? i->width : i->width/2,i->width/2};
    unsigned strides[3]={sy,sc,sc};
    unsigned main_token=0;
    w->source_rejection="registered source pair is unavailable or changed";
    int main_mapping=video_main_resolve(w->board,w->regs[WL_W5_REG(0x148)],
        w->regs[WL_W5_REG(0x14c)],i->width,i->height,
        i->width-i->crop[0]-i->crop[2],i->height-i->crop[1]-i->crop[3],
        sy,sc,format,addresses,&main_token);
    if (main_mapping<0) { return false; }
    /* The registered hardware reader changes byte lanes; the actual stored
     * packet retains the producer's format. Direct RAM uses command endian. */
    if (main_mapping) {
        endian=(w->board->video_main->surface[main_token-1].source_format>>6)&15;
    }
    w->source_rejection="source stride, DMA span or output/work overlap";
    for (unsigned p=0;p<(interleaved ? 2 : 3);p++) {
        unsigned minrow=packing==2 ? (samples[p]+2)/3*4 : samples[p]*bpp;
        sizes[p]=(uint64_t)strides[p]*rows[p];
        uint64_t physical_size=main_mapping?video_main_physical_bytes(w->board,main_token,p):sizes[p];
        if (strides[p]<minrow || strides[p]>32768 || (endian==12 && (strides[p]&3)) ||
            (!main_mapping && !wave5_address(w->board,w->regs[WL_W5_REG(0x148+p*4)],sizes[p],&addresses[p])) ||
            !dma_ram_range(w->board,addresses[p],physical_size) ||
            graphics_spans_overlap(addresses[p],physical_size,i->work_physical,i->work_capacity) ||
            graphics_spans_overlap(addresses[p],physical_size,job->output,job->capacity)) { return false; }
        for (unsigned q=0;q<p;q++) {
            uint64_t other_size=main_mapping?video_main_physical_bytes(w->board,main_token,q):sizes[q];
            if (graphics_spans_overlap(addresses[p],physical_size,addresses[q],other_size)) {
                w->source_rejection="source planes overlap";return false;
            }
        }
    }
    uint64_t total=(uint64_t)i->width*i->height*bpp*3/2;
    if (total>128*MiB) { w->source_rejection="source exceeds copy bound";return false; }
    job->input=g_malloc(total);job->input_bytes=total;
    job->strides[0]=i->width*bpp;job->strides[1]=job->strides[2]=i->width/2*bpp;
    uint64_t offsets[3]={0,(uint64_t)i->width*i->height*bpp,(uint64_t)i->width*i->height*bpp*5/4};
    for (unsigned p=0;p<(interleaved ? 2 : 3);p++) {
        g_autofree uint8_t *row=g_malloc(strides[p]);
        const uint8_t *decoded=NULL;
        w->source_rejection="compact source header, generation or payload integrity";
        if (main_mapping && !video_main_read(w->board,main_token,p,&decoded)) { return false; }
        w->source_rejection="source RAM read failed";
        WlWave5Unpack unpack={.job=job,.decoded=decoded,.offsets=offsets,.plane=p,.samples=samples[p],.stride=strides[p],
            .endian=endian,.packing=packing,.justified=justified,.interleaved=interleaved,.nv21=nv21};
        if (decoded) { nikon_rows_run(wave5_unpack_rows,&unpack,rows[p],32);continue; }
        for (unsigned y=0;y<rows[p];y++) {
            if (address_space_read(&address_space_memory,addresses[p]+(uint64_t)y*strides[p],
                                  MEMTXATTRS_UNSPECIFIED,row,strides[p])!=MEMTX_OK) { return false; }
            wave5_unpack_row(&unpack,y,row);
        }
    }
    video_main_acquire(w->board,main_token);job->main_surface=main_token;
    w->source_rejection=NULL;
    return true;
}

/* The read and the write pointer must lie in the bitstream buffer. The address
 * just after it means the start. */
static bool wave5_dec_pointer(const WlWave5Instance *i, uint32_t *ptr)
{
    uint32_t off = *ptr - i->bs_start;
    if (!i->bs_size || *ptr < i->bs_start || off > i->bs_size) { return false; }
    if (off == i->bs_size) { *ptr = i->bs_start; }
    return true;
}

/* Copy [rd_ptr, wr_ptr) over the end of the buffer. Equal pointers mean no
 * data: *data stays NULL. False: bad pointers or unreadable memory. */
static bool wave5_dec_read_bs(WlWave5State *w, WlWave5Instance *i,
                              uint32_t rd_ptr, uint32_t wr_ptr, uint8_t **data, size_t *out_len)
{
    *data = NULL;
    *out_len = 0;
    if (!wave5_dec_pointer(i, &rd_ptr) || !wave5_dec_pointer(i, &wr_ptr)) { return false; }
    if (rd_ptr == wr_ptr) { return true; }
    size_t len = 0;
    if (wr_ptr >= rd_ptr) {
        len = wr_ptr - rd_ptr;
    } else {
        len = (i->bs_start + i->bs_size - rd_ptr) + (wr_ptr - i->bs_start);
    }
    if (len > 64 * MiB) { return false; }
    uint8_t *buf = g_malloc(len + AV_INPUT_BUFFER_PADDING_SIZE);
    memset(buf + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    if (wr_ptr >= rd_ptr) {
        uint64_t phys = 0;
        if (!wave5_address(w->board, rd_ptr, len, &phys) ||
            address_space_read(&address_space_memory, phys, MEMTXATTRS_UNSPECIFIED, buf, len) != MEMTX_OK) {
            g_free(buf); return false;
        }
    } else {
        size_t part1 = i->bs_start + i->bs_size - rd_ptr;
        size_t part2 = wr_ptr - i->bs_start;
        uint64_t p1 = 0, p2 = 0;
        if (!wave5_address(w->board, rd_ptr, part1, &p1) ||
            address_space_read(&address_space_memory, p1, MEMTXATTRS_UNSPECIFIED, buf, part1) != MEMTX_OK) {
            g_free(buf); return false;
        }
        if (part2 && (!wave5_address(w->board, i->bs_start, part2, &p2) ||
            address_space_read(&address_space_memory, p2, MEMTXATTRS_UNSPECIFIED, buf + part1, part2) != MEMTX_OK)) {
            g_free(buf); return false;
        }
    }
    *out_len = len;
    *data = buf;
    return true;
}

static uint32_t wave5_dec_advance_ptr(const WlWave5Instance *i, uint32_t ptr, size_t delta)
{
    if (!i->bs_size) { return ptr; }
    uint64_t off = (uint64_t)(ptr - i->bs_start) + delta;
    off %= i->bs_size;
    return i->bs_start + (uint32_t)off;
}

static bool wave5_dec_write_frame(WlWave5State *w, WlWave5Instance *i,
                                  unsigned fb_idx, const AVFrame *f)
{
    if (!f || fb_idx >= WL_W5_DEC_MAX_FB) { return false; }
    const WlWave5DecFb *fb = i->dec_linear_fb[fb_idx].valid ? &i->dec_linear_fb[fb_idx] :
                             i->dec_fbc_fb[fb_idx].valid ? &i->dec_fbc_fb[fb_idx] : NULL;
    if (!fb || !fb->bus_y || !fb->bus_cb || !fb->stride) { return false; }

    unsigned fw = (unsigned)f->width, fh = (unsigned)f->height;
    unsigned stride = fb->stride;
    /* Wave5 W5_COMMON_PIC_INFO (0x118): bit 23 = cbcrInterleave (NV12/NV21), bit 24 = nv21 */
    bool cbcr_interleave = (fb->pic_info & (1U << 23)) != 0;
    bool nv21 = (fb->pic_info & (1U << 24)) != 0;
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get((enum AVPixelFormat)f->format);
    unsigned src_depth = (desc && desc->comp[0].depth > 8) ? (unsigned)desc->comp[0].depth : 8;
    /* Check if destination expects 8-bit or 10-bit based on stride vs width */
    bool dst_10bit = (i->depth > 8) && (stride >= fw * 2);
    unsigned dst_bpp = dst_10bit ? 2 : 1;
    unsigned row_bytes = fw * dst_bpp;
    if (stride < row_bytes || stride > 32768 || fh > 8192) { return false; }

    uint64_t y_bytes = (uint64_t)stride * fh;
    uint64_t c_rows = fh / 2;
    uint64_t c_stride = cbcr_interleave ? stride : stride / 2;
    uint64_t c_bytes = c_stride * c_rows;
    uint64_t py = 0, pcb = 0, pcr = 0;
    if (!wave5_address(w->board, fb->bus_y, y_bytes, &py) ||
        !wave5_address(w->board, fb->bus_cb, c_bytes, &pcb)) {
        return false;
    }
    if (!cbcr_interleave && (!fb->bus_cr || !wave5_address(w->board, fb->bus_cr, c_bytes, &pcr))) {
        return false;
    }

    g_autofree uint8_t *row = g_malloc0(stride);
    /* A packed 8-bit plane needs no conversion. Only combine rows when
     * there is no guest or source padding. The DMA range was checked above. */
    bool direct_y = src_depth == 8 && !dst_10bit;
    bool packed_y = direct_y && stride == fw && f->linesize[0] == (int)fw;
    if (packed_y && address_space_write(&address_space_memory, py,
                                        MEMTXATTRS_UNSPECIFIED, f->data[0], y_bytes) != MEMTX_OK) {
        return false;
    }
    for (unsigned y = 0; !packed_y && y < fh; y++) {
        const uint8_t *src = f->data[0] + (size_t)y * f->linesize[0];
        if (src_depth > 8 && !dst_10bit) {
            unsigned shift = src_depth - 8;
            for (unsigned x = 0; x < fw; x++) {
                row[x] = (uint8_t)(lduw_le_p(src + x * 2) >> shift);
            }
        } else if (src_depth > 8 && dst_10bit) {
            unsigned shift = 16 - src_depth; /* MSB-aligned 10-bit in 16-bit (P010) */
            for (unsigned x = 0; x < fw; x++) {
                stw_le_p(row + x * 2, (uint16_t)(lduw_le_p(src + x * 2) << shift));
            }
        } else if (dst_10bit) {
            for (unsigned x = 0; x < fw; x++) {
                stw_le_p(row + x * 2, (uint16_t)src[x] << 8);
            }
        }
        if (address_space_write(&address_space_memory, py + (uint64_t)y * stride,
                                MEMTXATTRS_UNSPECIFIED, direct_y ? src : row, row_bytes) != MEMTX_OK) {
            return false;
        }
    }

    /* Write Cb/Cr planes (4:2:0) */
    unsigned cw = fw / 2;
    if (cbcr_interleave) {
        const unsigned p0 = nv21 ? 2 : 1, p1 = nv21 ? 1 : 2;
        for (unsigned y = 0; y < c_rows; y++) {
            const uint8_t *s0 = f->data[p0] + (size_t)y * f->linesize[p0];
            const uint8_t *s1 = f->data[p1] + (size_t)y * f->linesize[p1];
            if (src_depth == 8 && !dst_10bit) {
                for (unsigned x = 0; x < cw; x++) {
                    row[x * 2] = s0[x];
                    row[x * 2 + 1] = s1[x];
                }
            } else if (src_depth > 8 && !dst_10bit) {
                unsigned shift = src_depth - 8;
                for (unsigned x = 0; x < cw; x++) {
                    row[x * 2] = (uint8_t)(lduw_le_p(s0 + x * 2) >> shift);
                    row[x * 2 + 1] = (uint8_t)(lduw_le_p(s1 + x * 2) >> shift);
                }
            } else if (src_depth > 8 && dst_10bit) {
                unsigned shift = 16 - src_depth;
                for (unsigned x = 0; x < cw; x++) {
                    stw_le_p(row + x * 4, (uint16_t)(lduw_le_p(s0 + x * 2) << shift));
                    stw_le_p(row + x * 4 + 2, (uint16_t)(lduw_le_p(s1 + x * 2) << shift));
                }
            } else {
                for (unsigned x = 0; x < cw; x++) {
                    stw_le_p(row + x * 4, (uint16_t)s0[x] << 8);
                    stw_le_p(row + x * 4 + 2, (uint16_t)s1[x] << 8);
                }
            }
            if (address_space_write(&address_space_memory, pcb + (uint64_t)y * stride,
                                    MEMTXATTRS_UNSPECIFIED, row, row_bytes) != MEMTX_OK) {
                return false;
            }
        }
    } else {
        unsigned c_row_bytes = cw * dst_bpp;
        for (unsigned plane = 1; plane <= 2; plane++) {
            uint64_t dst_base = plane == 1 ? pcb : pcr;
            for (unsigned y = 0; y < c_rows; y++) {
                const uint8_t *src = f->data[plane] + (size_t)y * f->linesize[plane];
                if (src_depth == 8 && !dst_10bit) {
                    memcpy(row, src, cw);
                } else if (src_depth > 8 && !dst_10bit) {
                    unsigned shift = src_depth - 8;
                    for (unsigned x = 0; x < cw; x++) {
                        row[x] = (uint8_t)(lduw_le_p(src + x * 2) >> shift);
                    }
                } else if (src_depth > 8 && dst_10bit) {
                    unsigned shift = 16 - src_depth;
                    for (unsigned x = 0; x < cw; x++) {
                        stw_le_p(row + x * 2, (uint16_t)(lduw_le_p(src + x * 2) << shift));
                    }
                } else {
                    for (unsigned x = 0; x < cw; x++) {
                        stw_le_p(row + x * 2, (uint16_t)src[x] << 8);
                    }
                }
                if (address_space_write(&address_space_memory, dst_base + (uint64_t)y * c_stride,
                                        MEMTXATTRS_UNSPECIFIED, row, c_row_bytes) != MEMTX_OK) {
                    return false;
                }
            }
        }
    }
    return true;
}

/* ZR_WAVE5_TRACE=1: one line per command and per decoded picture. */
static bool wave5_trace(void)
{
    static int trace = -1;
    if (trace < 0) { const char *e = getenv("ZR_WAVE5_TRACE"); trace = e && *e == '1'; }
    return trace;
}

static bool wave5_dec_command(WlWave5State *w, WlWave5Instance *i, unsigned command)
{
    uint32_t *r = w->regs;
    if (command == 0x40) { /* INIT_SEQ */
        uint32_t rd_ptr = r[WL_W5_REG(0x118)];
        uint32_t wr_ptr = r[WL_W5_REG(0x11c)];
        uint32_t bs_opt = r[WL_W5_REG(0x120)];
        uint32_t cmd_opt = r[WL_W5_REG(0x104)];
        size_t bs_len = 0;
        g_autofree uint8_t *bs = NULL;
        wave5_dec_read_bs(w, i, rd_ptr, wr_ptr, &bs, &bs_len);
        fprintf(stderr, "Z9_WAVE5_DEC_INIT_SEQ mode=%u rd=%x wr=%x len=%zu opt=%x cmd_opt=%x bs_endian=%x",
                i->codec_mode, rd_ptr, wr_ptr, bs_len, bs_opt, cmd_opt, i->bs_endian);
        if (bs && bs_len >= 8) {
            fprintf(stderr, " head=%02x%02x%02x%02x %02x%02x%02x%02x",
                    bs[0], bs[1], bs[2], bs[3], bs[4], bs[5], bs[6], bs[7]);
        }
        fprintf(stderr, "\n");
        if (!bs || !bs_len) { return false; }
        WlDecSeqInfo seq;
        if (!wl_dec_probe_seq(i->codec_mode, bs, bs_len, &seq)) {
            fprintf(stderr, "Z9_WAVE5_DEC_INIT_SEQ error probe failed len=%zu\n", bs_len);
            return false;
        }
        bool ready = i->dec ? wl_dec_flush(i->dec) : (i->dec = wl_dec_open(i->codec_mode)) != NULL;
        if (!ready) {
            fprintf(stderr, "Z9_WAVE5_DEC_INIT_SEQ error decoder not available mode=%u\n", i->codec_mode);
            return false;
        }
        i->width = seq.width; i->height = seq.height;
        memcpy(i->crop, seq.crop, sizeof(i->crop));
        i->depth = seq.depth; i->fps_n = seq.fps_n; i->fps_d = seq.fps_d;
        i->dec_min_fb = seq.min_fb_count; i->dec_delay = seq.frame_buf_delay;
        i->dec_profile = seq.profile; i->dec_level = seq.level;
        i->bs_rd_ptr = rd_ptr; i->bs_wr_ptr = wr_ptr;
        i->bs_end_flag = (bs_opt & 1) != 0;
        /* Only the unread display slot belongs to the discarded result.
         * Slots already reported by GET_RESULT remain owned by the driver. */
        if (i->result && i->dec_display_idx >= 0) {
            i->disp_flag &= ~(1U << i->dec_display_idx);
        }
        i->result = false; i->dec_written = 0;
        i->configured = true; i->sequence_result = true;
        fprintf(stderr, "Z9_WAVE5_DEC_INIT_SEQ_OK %ux%u crop=[%u,%u,%u,%u] depth=%u fps=%u/%u min_fb=%u\n",
                i->width, i->height, i->crop[0], i->crop[1], i->crop[2], i->crop[3],
                i->depth, i->fps_n, i->fps_d, i->dec_min_fb);
        r[WL_W5_REG(0x1e0)] = (1U << 16);
        wave5_complete(w, 1U << 6);
        return true;
    } else if (command == 0x80) { /* SET_FB */
        uint32_t sfb_opt = r[WL_W5_REG(0x104)];
        uint32_t pic_info = r[WL_W5_REG(0x118)];
        uint32_t pic_size = r[WL_W5_REG(0x11c)];
        uint32_t fb_num = r[WL_W5_REG(0x120)];
        unsigned start_idx = (fb_num >> 8) & 0xff;
        unsigned end_idx = fb_num & 0xff;
        unsigned map_type = (pic_info >> 28) & 0xf;
        /* Wave5 W5_COMMON_PIC_INFO (0x118): bit 16 = bwbEnable (linear display output
         * written to RAM and read by 1542 resizer, observed as map=1 range=0..29 stride=3840). */
        bool is_linear = (pic_info & (1U << 16)) != 0 || (map_type == 1);
        fprintf(stderr, "Z9_WAVE5_DEC_SET_FB opt=%x pic_info=%x pic_size=%x range=%u..%u map=%u stride=%u\n",
                sfb_opt, pic_info, pic_size, start_idx, end_idx, map_type, pic_info & 0xffff);
        if (end_idx < start_idx || end_idx >= WL_W5_DEC_MAX_FB || (end_idx - start_idx) >= 8) {
            return false;
        }
        WlWave5DecFb *table = is_linear ? i->dec_linear_fb : i->dec_fbc_fb;
        for (unsigned idx = start_idx; idx <= end_idx; idx++) {
            unsigned k = idx - start_idx;
            table[idx].valid = true;
            table[idx].bus_y = r[WL_W5_REG(0x134 + k * 0x10)];
            table[idx].bus_cb = r[WL_W5_REG(0x138 + k * 0x10)];
            table[idx].bus_cr = r[WL_W5_REG(0x13c + k * 0x10)];
            table[idx].stride = pic_info & 0xffff;
            table[idx].pic_info = pic_info;
            table[idx].sfb_opt = sfb_opt;
            if (idx == start_idx) {
                fprintf(stderr, "  fb[%u]: y=%x cb=%x cr=%x\n", idx, table[idx].bus_y, table[idx].bus_cb, table[idx].bus_cr);
            }
        }
        if (is_linear) {
            if (end_idx + 1 > i->dec_linear_count) { i->dec_linear_count = end_idx + 1; }
            i->dec_wtl = true;
        } else {
            if (end_idx + 1 > i->dec_fbc_count) { i->dec_fbc_count = end_idx + 1; }
        }
        i->buffers = true;
        wave5_complete(w, 0);
        return true;
    } else if (command == 0x8000) { /* UPDATE_BS */
        uint32_t wr_ptr = r[WL_W5_REG(0x11c)];
        uint32_t bs_opt = r[WL_W5_REG(0x120)];
        if (!wave5_dec_pointer(i, &wr_ptr)) {
            fprintf(stderr, "Z9_WAVE5_DEC_UPDATE_BS error wr=%x bs=%x/%x\n", wr_ptr, i->bs_start, i->bs_size);
            return false;
        }
        i->bs_wr_ptr = wr_ptr;
        i->bs_end_flag = (bs_opt & 1) != 0;
        wave5_complete(w, 0);
        return true;
    } else if (command == 0x100) { /* DEC_PIC */
        if (!i->configured || !i->buffers || !i->dec) { return false; }
        uint32_t rd_ptr = r[WL_W5_REG(0x118)];
        uint32_t wr_ptr = r[WL_W5_REG(0x11c)];
        uint32_t bs_opt = r[WL_W5_REG(0x120)];
        bool stream_end = (bs_opt & 1) != 0 || i->bs_end_flag;
        /* In ring-buffer mode (bs_mode == 0), bs_opt == 3 signals EOF with
         * multiple access units still queued in [rd_ptr, wr_ptr); keep using
         * the AU parser so all remaining frames decode one by one. */
        bool pic_end = (i->bs_mode == 2);
        size_t bs_len = 0;
        g_autofree uint8_t *bs = NULL;
        if (!wave5_dec_read_bs(w, i, rd_ptr, wr_ptr, &bs, &bs_len)) {
            fprintf(stderr, "Z9_WAVE5_DEC_PIC error pointers rd=%x wr=%x bs=%x/%x\n",
                    rd_ptr, wr_ptr, i->bs_start, i->bs_size);
            return false;
        }
        i->submit_tick = wave5_virtual_tick();

        /* A buffer is taken from the decoded picture on until it was shown and
         * UPDATE_DISP_FLAG clears it. Without a free one nothing is decoded and
         * no byte is consumed; the driver sees "no frame buffer" (-1/-3) and
         * repeats the command. */
        unsigned fb_count = i->dec_linear_count ? i->dec_linear_count : i->dec_fbc_count;
        int chosen = -1;
        for (unsigned n = 0; n < fb_count && n < WL_W5_DEC_MAX_FB; n++) {
            if (!((i->disp_flag | i->dec->waiting) & (1U << n))) { chosen = (int)n; break; }
        }
        size_t consumed = 0;
        WlDecResult pic;
        bool ok = wl_dec_step(i->dec, bs, bs_len, stream_end, pic_end, chosen, &consumed, &pic);
        i->dec_rd_ptr = rd_ptr;
        i->bs_rd_ptr = wave5_dec_advance_ptr(i, rd_ptr, consumed);
        i->dec_wr_ptr = i->bs_rd_ptr;
        i->dec_pic_type = pic.pic_type;
        if (!ok || pic.damaged) {
            fprintf(stderr, "Z9_WAVE5_DEC_PIC %s rd=%x wr=%x len=%zu opt=%x\n", ok ? "damaged" : "error", rd_ptr, wr_ptr, bs_len, bs_opt);
        }
        /* The decoded index follows the stream and carries the pixels, the
         * display index follows the picture order and may be another, earlier
         * buffer: -3 while the order is still open, -1 only for the end (the
         * driver stops the instance on it). */
        i->dec_decoded_idx = -1;
        if (pic.decoded) {
            i->dec_written &= ~(1U << chosen);
            if (wave5_dec_write_frame(w, i, (unsigned)chosen, i->dec->frame)) {
                i->dec_written |= 1U << chosen;
                i->dec_decoded_idx = chosen;
                i->dec_poc = (uint32_t)pic.poc;
                i->pictures++;
                if (i->pictures <= 5 || (i->pictures % 30) == 0) {
                    fprintf(stderr, "Z9_WAVE5_DEC_PIC frame=%" PRIu64 " fb=%d display=%d %dx%d fmt=%d consumed=%zu/%zu opt=%x disp_flag=%x\n",
                            i->pictures, chosen, pic.display, i->dec->frame->width, i->dec->frame->height,
                            i->dec->frame->format, consumed, bs_len, bs_opt, i->disp_flag);
                }
            } else {
                fprintf(stderr, "Z9_WAVE5_DEC_WRITE error fb=%d fb_count=%u\n", chosen, fb_count);
            }
        }
        /* A delayed display can refer to an earlier failed write. Its
         * destination still holds old or partial pixels, never show it. */
        if (pic.display >= 0) {
            uint32_t bit = 1U << pic.display;
            if (i->dec_written & bit) {
                i->dec_written &= ~bit;
                i->disp_flag |= bit;
            } else {
                pic.display = -1;
            }
        }
        i->dec_display_idx = pic.display >= 0 ? pic.display : i->dec->ended ? -1 : -3;
        if (wave5_trace()) {
            fprintf(stderr, "Z9_W5T DEC_PIC idx=%u rd=%x wr=%x len=%zu opt=%x end=%d mode=%u latency=%x consumed=%zu newrd=%x ok=%d frame=%d type=%u poc=%d display=%d flag=%x written=%d damaged=%d\n",
                    (unsigned)(i - w->instance), rd_ptr, wr_ptr, bs_len, bs_opt, stream_end, i->bs_mode, r[WL_W5_REG(0x134)],
                    consumed, i->bs_rd_ptr, ok, pic.decoded ? chosen : -1, pic.pic_type, pic.poc, i->dec_display_idx, i->disp_flag,
                    i->dec_decoded_idx >= 0, pic.damaged);
        }
        i->complete_tick = wave5_virtual_tick();
        i->result = true;
        r[WL_W5_REG(0x1e0)] = (1U << 16);
        wave5_complete(w, 1U << 8);
        return true;
    } else if (command == 0x4000) { /* QUERY */
        unsigned query = r[WL_W5_REG(0x104)];
        if (query == 2) { /* GET_RESULT */
            if (!i->sequence_result && !i->result) {
                /* Report queue is empty: complete command with W5_RET_SUCCESS=0
                 * and WAVE5_SYSERR_RESULT_NOT_READY (0x800) so the driver loop
                 * exits cleanly instead of timing out on W5_VPU_BUSY_STATUS. */
                w->busy = false; w->board->wave5_busy = false;
                r[WL_W5_REG(0x70)] = 0;
                r[WL_W5_REG(0x108)] = 0;
                r[WL_W5_REG(0x10c)] = 0x800;
                r[WL_W5_REG(0x1e0)] = 0;
                return true;
            }
            r[WL_W5_REG(0x1dc)] = 1;
            r[WL_W5_REG(0x1d4)] = 0; r[WL_W5_REG(0x1d8)] = 0;
            r[WL_W5_REG(0x148)] = 0; r[WL_W5_REG(0x1e0)] = 0;
            if (i->sequence_result && !i->result) {
                r[WL_W5_REG(0x17c)] = i->disp_flag;
                r[WL_W5_REG(0x14c)] = (i->width << 16) | (i->height & 0xffff);
                r[WL_W5_REG(0x138)] = i->fps_n;
                r[WL_W5_REG(0x13c)] = i->fps_d;
                r[WL_W5_REG(0x154)] = (i->crop[0] << 16) | (i->crop[2] & 0xffff);
                r[WL_W5_REG(0x150)] = (i->crop[1] << 16) | (i->crop[3] & 0xffff);
                r[WL_W5_REG(0x130)] = i->dec_min_fb ? i->dec_min_fb : 6;
                r[WL_W5_REG(0x134)] = i->dec_delay;
                r[WL_W5_REG(0x124)] = (i->depth & 0xf) | ((i->depth & 0xf) << 4) | (1U << 8);
                r[WL_W5_REG(0x12c)] = 0;
                r[WL_W5_REG(0x140)] = 0;
                r[WL_W5_REG(0x120)] = ((i->dec_profile & 0x7f) << 24) | (i->dec_level & 0xff);
                r[WL_W5_REG(0x1b0)] = 4096;
                r[WL_W5_REG(0x1b4)] = 4096;
                i->sequence_result = false;
            } else {
                r[WL_W5_REG(0x160)] = i->dec_pic_type;
                r[WL_W5_REG(0x174)] = (uint32_t)i->dec_display_idx;
                r[WL_W5_REG(0x170)] = (uint32_t)i->dec_decoded_idx;
                r[WL_W5_REG(0x164)] = i->dec_poc;
                r[WL_W5_REG(0x140)] = 0;
                r[WL_W5_REG(0x144)] = 0;
                r[WL_W5_REG(0x14c)] = (i->width << 16) | (i->height & 0xffff);
                r[WL_W5_REG(0x180)] = 0;
                r[WL_W5_REG(0x158)] = i->dec_rd_ptr;
                r[WL_W5_REG(0x15c)] = i->dec_wr_ptr;
                r[WL_W5_REG(0x19c)] = i->dec_rd_ptr;
                r[WL_W5_REG(0x168)] = i->disp_flag;
                r[WL_W5_REG(0x17c)] = i->disp_flag;
                r[WL_W5_REG(0x1b8)] = i->submit_tick;
                r[WL_W5_REG(0x1bc)] = r[WL_W5_REG(0x1c0)] = i->submit_tick;
                r[WL_W5_REG(0x1c4)] = r[WL_W5_REG(0x1c8)] = i->submit_tick;
                r[WL_W5_REG(0x1cc)] = i->submit_tick;
                r[WL_W5_REG(0x1d0)] = i->complete_tick;
                i->result = false;
            }
            wave5_complete(w, 0);
            return true;
        } else if (query == 3) { /* UPDATE_DISP_FLAG */
            uint32_t set_mask = r[WL_W5_REG(0x118)];
            uint32_t clr_mask = r[WL_W5_REG(0x11c)];
            i->disp_flag = (i->disp_flag | set_mask) & ~clr_mask;
            r[WL_W5_REG(0x17c)] = i->disp_flag;
            wave5_complete(w, 0);
            return true;
        } else if (query == 4) { /* GET_BW_REPORT */
            for (unsigned off = 0x118; off <= 0x148; off += 4) { r[WL_W5_REG(off)] = 0; }
            wave5_complete(w, 0);
            return true;
        } else if (query == 5) { /* GET_BS_RD_PTR */
            r[WL_W5_REG(0x11c)] = i->bs_rd_ptr;
            wave5_complete(w, 0);
            return true;
        } else if (query == 8) { /* SET_BS_RD_PTR */
            uint32_t rd_ptr = r[WL_W5_REG(0x11c)];
            if (!wave5_dec_pointer(i, &rd_ptr)) { return false; }
            i->bs_rd_ptr = rd_ptr;
            wave5_complete(w, 0);
            return true;
        } else if (query == 0x61) {
            r[WL_W5_REG(0x114)] = 0;
            wave5_complete(w, 0);
            return true;
        }
        return false;
    } else if (command == 0x10 || command == 0x20) { /* FLUSH / DESTROY */
        if (command == 0x10) {
            fprintf(stderr, "Z9_WAVE5_DEC_FLUSH frames=%" PRIu64 " disp_flag=%x\n", i->pictures, i->disp_flag);
            /* The command itself succeeds; DEC_PIC tries again and reports a failure. */
            if (i->dec && !wl_dec_flush(i->dec)) { fprintf(stderr, "Z9_WAVE5_DEC_FLUSH error no parser\n"); }
            i->disp_flag = i->dec_written = 0;
            i->result = i->sequence_result = false; i->bs_end_flag = false;
        } else {
            fprintf(stderr, "Z9_WAVE5_DEC_DESTROY mode=%u frames=%" PRIu64 "\n", i->codec_mode, i->pictures);
            wl_dec_close(i->dec);
            memset(i, 0, sizeof(*i));
            w->instances--;
        }
        wave5_complete(w, 0);
        return true;
    }
    return false;
}

static bool wave5_command_body(WlWave5State *w,unsigned command,bool core_start);
/* Diagnostic only (P13): ZR_WAVE5_TRACE=1 logs every command and its outcome. */
static bool wave5_command(WlWave5State *w,unsigned command,bool core_start)
{
    bool trace=wave5_trace();
    unsigned idx=w->regs[WL_W5_REG(0x110)]&0xffff;
    bool ok=wave5_command_body(w,command,core_start);
    if (trace) {
        WlWave5Instance *i=idx<WL_W5_INSTANCES ? &w->instance[idx] : NULL;
        fprintf(stderr,"Z9_W5T ns=%" PRId64 " cmd=%x idx=%u ok=%d busy=%d q=%x opt=%x src=%x pics=%" PRIu64 " recon=%d res=%d\n",
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),command,idx,ok,w->busy,
                w->regs[WL_W5_REG(0x104)],w->regs[WL_W5_REG(0x164)],w->regs[WL_W5_REG(0x144)],
                i?i->pictures:0,i?i->recon_index:0,i?i->result:0);
    }
    return ok;
}
static bool wave5_command_body(WlWave5State *w,unsigned command,bool core_start)
{
    uint32_t *r=w->regs;
    unsigned info=r[WL_W5_REG(0x110)],idx=info&0xffff;
    if (w->external_reset_held) { return false; }
    if (w->busy || (w->sleeping && command!=2)) { return false; }
    if (wave5_bus_stopped(w) && command!=4) { return false; }
    bool global=command==1 || command==2 || command==4 ||
                (command==0x4000 && r[WL_W5_REG(0x104)]==0);
    if (!global && idx>=WL_W5_INSTANCES) { return false; }
    if (global) { idx=0; }
    WlWave5Instance *i=&w->instance[idx];
    if (!global && command!=8 && i->created && (info>>16)!=i->codec_mode) { return false; }
    if (command==1) {
        uint64_t code,temp;unsigned bytes=r[WL_W5_REG(0x114)],tmp=r[WL_W5_REG(0x120)];
        w->boot_rejection=NULL;
        if (!core_start || w->booted || !bytes || bytes>4*MiB || (bytes&4095)) {
            w->boot_rejection="invalid core request or code size";return false;
        }
        if (!wave5_code_address(w,r[WL_W5_REG(0x110)],bytes,&code)) {
            w->boot_rejection="unmapped original code address";return false;
        }
        if (!wave5_code_address(w,r[WL_W5_REG(0x11c)],tmp,&temp)) {
            w->boot_rejection="unmapped original temporary address";return false;
        }
        if (graphics_spans_overlap(code,bytes,temp,tmp)) {
            w->boot_rejection="code and temporary spans overlap";return false;
        }
        g_autofree uint8_t *program=g_malloc(bytes);
        if (address_space_read(&address_space_memory,code,MEMTXATTRS_UNSPECIFIED,program,bytes)!=MEMTX_OK) { return false; }
        bool nonzero=false;
        for (unsigned n=0;n<bytes;n++) { nonzero|=program[n]!=0; }
        if (!nonzero) { w->boot_rejection="supplied code is all zero";return false; }
        w->boot_crc=crc32(0,program,bytes);w->boot_bytes=bytes;w->boot_physical=code;
        if (!w->board->wave5_host_codec_diagnostic) {
            /* The original driver has supplied code, but there is no vendor
             * core decoder yet. Preserve its DMA evidence and refuse INIT;
             * never substitute a host service PC or fabricate boot success. */
            w->boot_rejection="original VPU instruction core unavailable";return false;
        }
        w->booted=true;
        r[WL_W5_REG(4)]=4; /* functional service entry; not executed microcode PC */
        wave5_complete(w,0);
    } else if (!w->booted) { return false; }
    else if (command==2) {
        w->sleeping=false;wave5_complete(w,0);
    }
    else if (command==8) {
        unsigned mode = info >> 16;
        bool is_dec = (mode == 0 || mode == 2);
        if (i->created) { return false; }
        if (is_dec) {
            if (w->board->wave5_decode_disabled) { return false; }
            uint64_t work = 0, bs_phys = 0;
            unsigned work_bus = r[WL_W5_REG(0x114)], work_capacity = r[WL_W5_REG(0x118)];
            unsigned bs_start = r[WL_W5_REG(0x11c)], bs_size = r[WL_W5_REG(0x120)];
            if (work_capacity < 0x110 || work_capacity > 16 * MiB ||
                !wave5_address(w->board, work_bus, work_capacity, &work) ||
                !bs_size || bs_size > 256 * MiB ||
                !wave5_address(w->board, bs_start, bs_size, &bs_phys)) {
                fprintf(stderr, "Z9_WAVE5_DEC_CREATE error mode=%u work=%x/%x bs=%x/%x\n",
                        mode, work_bus, work_capacity, bs_start, bs_size);
                return false;
            }
            i->is_dec = true;
            i->work_physical = work; i->work_bus = work_bus; i->work_capacity = work_capacity;
            i->bs_start = bs_start; i->bs_size = bs_size; i->bs_physical = bs_phys;
            i->bs_rd_ptr = bs_start; i->bs_wr_ptr = bs_start;
            i->bs_endian = r[WL_W5_REG(0x124)] & 0xf;
            i->bs_mode = (r[WL_W5_REG(0x140)] >> 2) & 3;
            i->codec_mode = mode; i->created = true; w->instances++;
            fprintf(stderr, "Z9_WAVE5_DEC_CREATE idx=%u mode=%u work=%x/%x bs=%x/%x endian=%x bs_mode=%u\n",
                    idx, mode, work_bus, work_capacity, bs_start, bs_size, i->bs_endian, i->bs_mode);
            wave5_complete(w, 1U << 3);
            w->commands++; w->last_command = command; return true;
        }
        if (mode != 1 && mode != 3) { return false; }
        bool ring=(r[WL_W5_REG(0x124)]&(1U<<9))!=0;
        uint64_t physical=0,work=0;
        unsigned ring_bus=r[WL_W5_REG(0x11c)],capacity=r[WL_W5_REG(0x120)];
        unsigned work_bus=r[WL_W5_REG(0x114)],work_capacity=r[WL_W5_REG(0x118)];
        if (work_capacity<0x110 || work_capacity>4*MiB ||
            !wave5_address(w->board,work_bus,work_capacity,&work) ||
            graphics_spans_overlap(work,work_capacity,w->boot_physical,w->boot_bytes)) { return false; }
        /* Original ZR40e57cb8 supplies ring start/size during CREATE.
         * Later SET_PARAM/SET_FB overwrite the command register window. */
        if (ring && (!capacity || capacity>256*MiB ||
            !wave5_address(w->board,ring_bus,capacity,&physical) ||
            graphics_spans_overlap(physical,capacity,work,work_capacity))) { return false; }
        i->work_physical=work;i->work_bus=work_bus;i->work_capacity=work_capacity;
        i->ring=ring;
        if (ring) { wl_ring_grant(&i->bitstream,physical,ring_bus,capacity); }
        i->codec_mode=mode;i->created=true;w->instances++;wave5_complete(w,1U<<3);
    } else if (!global && i->created && i->is_dec) {
        if (!wave5_dec_command(w, i, command)) { return false; }
    } else if (command==0x200) {
        if (!i->created || i->result || i->codec) { return false; }
        if (r[WL_W5_REG(0x104)]==1) {
            if (wave5_trace()) {
                fprintf(stderr,"Z9_W5T CUSTOM_GOP idx=%u count=%x pic=%x,%x,%x,%x,%x,%x,%x,%x\n",idx,r[WL_W5_REG(0x11c)],
                        r[WL_W5_REG(0x120)],r[WL_W5_REG(0x124)],r[WL_W5_REG(0x128)],r[WL_W5_REG(0x12c)],
                        r[WL_W5_REG(0x130)],r[WL_W5_REG(0x134)],r[WL_W5_REG(0x138)],r[WL_W5_REG(0x13c)]);
            }
            /* Used by SEQ_PARAM when it selects preset 0, the custom GOP. */
            i->gop_count=r[WL_W5_REG(0x11c)]&0xff;
            if (i->gop_count>8) { i->gop_count=0;return false; }
            for (unsigned n=0;n<8;n++) { i->gop_pictures[n]=r[WL_W5_REG(0x120)+n]; }
            wave5_complete(w,1U<<9);
        } else if (r[WL_W5_REG(0x104)]==0) {
            if (wave5_trace()) {
                fprintf(stderr,"Z9_W5T SEQ_PARAM idx=%u mode=%u size=%x sps=%x gop=%x intra=%x r128=%x rate=%u rc=%x\n",idx,i->codec_mode,
                        r[WL_W5_REG(0x11c)],r[WL_W5_REG(0x124)],r[WL_W5_REG(0x12c)],r[WL_W5_REG(0x130)],r[WL_W5_REG(0x128)],
                        r[WL_W5_REG(0x154)],r[WL_W5_REG(0x158)]); /* bits per second; bit 0 = rate control on */
                fprintf(stderr,"Z9_W5T SEQ_REGS idx=%u",idx);
                for (unsigned o=0x104;o<0x200;o+=4) { if (r[WL_W5_REG(o)]) { fprintf(stderr," %x=%x",o,r[WL_W5_REG(o)]); } }
                fputc('\n',stderr);
            }
            unsigned size=r[WL_W5_REG(0x11c)],depth=(r[WL_W5_REG(0x124)]>>14)&15;
            unsigned width=size&0xffff,height=size>>16;
            unsigned n=r[WL_W5_REG(0x178)],d=r[WL_W5_REG(0x174)];
            unsigned crop[4]={r[WL_W5_REG(0x138)]&0xffff,r[WL_W5_REG(0x134)]&0xffff,
                r[WL_W5_REG(0x138)]>>16,r[WL_W5_REG(0x134)]>>16};
            if (!n || !d) { n=r[WL_W5_REG(0x150)];d=1; }
            else if (i->codec_mode==3) {
                if (d>500000) { return false; }
                d*=2; /* AVC VUI: time_scale/(2*num_units_in_tick). */
            }
            if (!width || !height || (width|height)&1 || (depth!=8 && depth!=10) ||
                !n || !d || n>1000000 || d>1000000 || r[WL_W5_REG(0x170)] ||
                ((crop[0]|crop[1]|crop[2]|crop[3])&1) || crop[0]+crop[2]>=width ||
                crop[1]+crop[3]>=height || (i->codec_mode!=3 && (crop[0] || crop[1]))) {
                fprintf(stderr,"wave5: sequence refused, mode=%u size=%x depth=%u rate=%u/%u crop=%x,%x r170=%x\n",
                        i->codec_mode,size,depth,n,d,r[WL_W5_REG(0x138)],r[WL_W5_REG(0x134)],r[WL_W5_REG(0x170)]);
                return false;
            }
            if (i->codec_mode!=3 && (crop[2] || crop[3])) {
                fprintf(stderr,"wave5: HEVC sequence %ux%u shown %ux%u rate=%u/%u\n",
                        width,height,width-crop[2],height-crop[3],n,d);
            }
            memcpy(i->crop,crop,sizeof(crop));
            /* Public Wave5 INTRA_PARAM field layout. Native MOV indexing
             * follows the configured intra period; a host default250 GOP
             * cannot substitute for a requested15-frame GOP. */
            unsigned intra=r[WL_W5_REG(0x130)];
            i->keyframe_period=i->codec_mode==3 ? ((intra>>17)&0x7ff) : intra>>16;
            if (i->codec_mode==3 && !i->keyframe_period) {
                i->keyframe_period=(intra>>6)&0x7ff;
            }
            i->width=width;i->height=height;i->depth=depth;i->fps_n=n;i->fps_d=d;
            memset(&i->gop,0,sizeof(i->gop));
            if (i->codec_mode==3 && !(r[WL_W5_REG(0x12c)]&0xff) && i->gop_count) {
                bool coded=wl_gop_parse(i->gop_count,i->gop_pictures,intra&63,&i->gop);
                if (coded && i->gop.size && (w->lossless || i->keyframe_period%i->gop.size ||
                                            !i->gop.qp_i || !i->gop.qp_p)) { coded=false;i->gop.size=0; }
                if (!coded) {
                    fprintf(stderr,"wave5: UNMODELLED AVC GOP coded as low delay, count=%u pic=%x,%x,%x,%x period=%u lossless=%d\n",
                            i->gop_count,i->gop_pictures[0],i->gop_pictures[1],i->gop_pictures[2],i->gop_pictures[3],i->keyframe_period,w->lossless);
                }
            }
            /* QPs of the first pictures: the GOP has its own, else INTRA_PARAM has the I QP. */
            unsigned key_qp=i->codec_mode==3 ? intra&63 : (intra>>3)&63;
            key_qp=key_qp && key_qp<=51 ? key_qp : 20;
            unsigned first[3]={key_qp,MIN(51,key_qp+1),MIN(51,key_qp+1)};
            if (i->gop.size) { first[0]=i->gop.qp_i;first[1]=i->gop.qp_p;first[2]=i->gop.qp_b[0] ? i->gop.qp_b[0] : i->gop.qp_p; }
            i->rate=wl_rate_parse(r[WL_W5_REG(0x154)],r[WL_W5_REG(0x158)],r[WL_W5_REG(0x15c)],r[WL_W5_REG(0x168)],first);
            i->high_tier = ((r[WL_W5_REG(0x124)] >> 12) & 1) != 0;
            i->configured=true;
            /* P12: recording frame period for serial5-pcm-source-clock (audio paced by video). */
            if (n && d) { w->board->serial5_pcm_auto_frame_ns=(uint64_t)d*1000000000ULL/n; }
            i->sequence_result=true;r[WL_W5_REG(0x1e0)]=1;
            wave5_complete(w,1U<<9);
        } else { return false; }
    } else if (command==0x80) {
        if (!i->configured || i->result) { return false; }
        /* Retained framebuffer descriptors are management reservations;
         * codec references live in x265, no fictitious FBC bytes are made. */
        i->buffers=true;wave5_complete(w,0);
    } else if (command==0x8000) {
        /* UPDATE_BS: the driver answers BSBUF_FULL with the next buffer of
         * its list (ZR 40e3c294 -> 40e455e8 -> 40e579fc). */
        uint64_t physical;unsigned bus=r[WL_W5_REG(0x118)],size=r[WL_W5_REG(0x11c)];
        if (!i->created || !i->ring || !size || size>256*MiB ||
            !wave5_address(w->board,bus,size,&physical) ||
            graphics_spans_overlap(physical,size,i->work_physical,i->work_capacity)) { return false; }
        wl_ring_grant(&i->bitstream,physical,bus,size);
        fprintf(stderr,"wave5: next bitstream buffer, instance=%u bus=%x size=%x grant=%u\n",idx,bus,size,i->bitstream.grants);
        wave5_complete(w,0);
        if (w->job && w->job->instance==i) { timer_mod(w->timer,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+1000000); }
    } else if (command==0x100 && w->job) {
        /* The encoder still waits for a bitstream buffer: queueing failure,
         * which the driver returns as "try again" (ZR 40e598fc). */
        r[WL_W5_REG(0x108)]=0;r[WL_W5_REG(0x10c)]=1;r[WL_W5_REG(0x70)]=0;
    } else if (command==0x100) {
        if (!i->configured || !i->buffers || i->result || w->pending) {
            fprintf(stderr,"Z9_WAVE5_ENCPIC_FAIL state configured=%d buffers=%d result=%d pending=%x\n",
                    i->configured,i->buffers,i->result,w->pending);
            return false;
        }
        uint64_t output;unsigned output_bus=r[WL_W5_REG(0x118)];
        unsigned capacity=r[WL_W5_REG(0x11c)];
        if (i->ring) {
            /* Checked when the buffer was given. It may already be full. */
            output_bus=wl_ring_wr(&i->bitstream);capacity=wl_ring_space(&i->bitstream);
            output=i->bitstream.physical+i->bitstream.used;
        } else if (!capacity || capacity>64*MiB ||
            !wave5_address(w->board,output_bus,capacity,&output) ||
            graphics_spans_overlap(output,capacity,i->work_physical,i->work_capacity)) {
            fprintf(stderr,"Z9_WAVE5_ENCPIC_FAIL output capacity=%u bus=%x\n",capacity,output_bus);
            return false;
        }
        if (!i->codec) {
            i->codec=wl_video_open_rate(i->codec_mode,i->width,i->height,i->depth,i->fps_n,i->fps_d,w->lossless,i->crop,
                                        i->keyframe_period,i->high_tier,&i->gop,&i->rate);
            if (!i->codec) { fprintf(stderr,"Z9_WAVE5_ENCPIC_FAIL codec open %ux%u\n",i->width,i->height); return false; }
        }
        unsigned option=r[WL_W5_REG(0x164)],source=r[WL_W5_REG(0x144)];
        if (wave5_trace() && source!=UINT32_MAX && i->sources<4) {
            fprintf(stderr,"Z9_W5T PIC_REGS idx=%u n=%" PRIu64,idx,i->sources);
            for (unsigned o=0x104;o<0x200;o+=4) { if (r[WL_W5_REG(o)]) { fprintf(stderr," %x=%x",o,r[WL_W5_REG(o)]); } }
            fputc('\n',stderr);
        }
        /* Bit0 implicit headers, bit1 VCL; bit4 is PPS, not a picture.
         * Native header-only40e59dac requests VPS/SPS/PPS/AUD with0x3c. */
        bool headers=!(option&3);
        i->submit_tick=wave5_virtual_tick();
        i->report_requested=(r[WL_W5_REG(0x128)]&4)!=0;
        memset(i->header_lengths, 0, sizeof(i->header_lengths));
        bool flush=!headers && source==UINT32_MAX && i->gop.size;
        if (!flush && (headers || source==UINT32_MAX)) {
            GByteArray *payload=g_byte_array_new();
            bool ok=true;
            if (headers) { ok=wl_hevc_headers(i->codec,payload,option,i->header_lengths); }
            else {
                static const uint8_t hevc_eos[]={0,0,0,1,0x48,1,0x80};
                static const uint8_t avc_eos[]={0,0,0,1,0x0a,0x80};
                if (i->codec_mode==3) { g_byte_array_append(payload,avc_eos,sizeof(avc_eos)); }
                else { g_byte_array_append(payload,hevc_eos,sizeof(hevc_eos)); }
            }
            WlWave5Job *job=g_new0(WlWave5Job,1);job->owner=w;job->instance=i;job->encoded=payload;
            job->source_index=UINT32_MAX;job->output=output;job->output_bus=output_bus;job->capacity=capacity;
            job->nal_type=i->codec_mode==3 ? (headers ? 7 : 10) : (headers ? 32 : 36);
            job->recon_index=headers ? -3 : -1;job->valid=job->done=true;
            int stored=ok && payload->len && wave5_report(w,i) ? wave5_store(w,i,job) : -1;
            if (stored<0) { wave5_job_free(job);return false; }
            if (!stored) { w->job=job;wave5_stall(w,i,job,false); }
            else {
                wave5_result(w,i,job);wave5_job_free(job);
                r[WL_W5_REG(0x1e0)]=1;wave5_complete(w,1U<<8);
            }
        } else {
            WlWave5Job *job=g_new0(WlWave5Job,1);job->owner=w;job->instance=i;
            job->source_index=source;job->pts=i->sources;job->flush=flush;job->output=output;job->output_bus=output_bus;job->capacity=capacity;
            job->encoded=g_byte_array_new();job->picture=true;
            if (!flush && !wave5_snapshot(w,i,job)) {
                fprintf(stderr,"Z9_WAVE5_ENCPIC_FAIL snapshot %s\n",w->source_rejection?w->source_rejection:"");
                wave5_job_free(job);return false;
            }
            w->job=job;w->busy=true;w->board->wave5_busy=true;r[WL_W5_REG(0x70)]=1;
            QemuThread worker;qemu_thread_create(&worker,"wl-hevc",wave5_encode_worker,job,QEMU_THREAD_DETACHED);
            timer_mod(w->timer,qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)+wave5_picture_ns(i,flush));
        }
    } else if (command==0x4000) {
        unsigned query=r[WL_W5_REG(0x104)];
        if (query==0) {
            r[WL_W5_REG(0x118)]=0x10000;r[WL_W5_REG(0x11c)]=0x574c3556;
            r[WL_W5_REG(0x120)]=0x5210;r[WL_W5_REG(0x124)]=0;
            r[WL_W5_REG(0x128)]=3; /* Public Wave5 convention: HEVC/AVC encoders. */
            r[WL_W5_REG(0x12c)]=(1U<<3)|(1U<<11); /* Functional 10-bit HEVC/AVC. */
            r[WL_W5_REG(0x130)]=0;r[WL_W5_REG(0x134)]=0;r[WL_W5_REG(0x140)]=0;
        } else if (query==2) {
            if (!i->created || (!i->sequence_result && !i->result)) { return false; }
            /* Command acceptance (108) is independent of operation success
             * (1dc). Native ZR40e5890c reads sequence requirements before
             * allocating reference/task reservations. Never return stale
             * SET_PARAM addresses as byte counts or a fake picture result. */
            r[WL_W5_REG(0x1dc)]=1;
            r[WL_W5_REG(0x1d4)]=0;r[WL_W5_REG(0x1d8)]=0;
            r[WL_W5_REG(0x1e0)]=0;
            if (i->sequence_result && !i->result) {
                /* References, and sources held at once: one whole GOP group. */
                r[WL_W5_REG(0x11c)]=2;r[WL_W5_REG(0x120)]=MAX(2,i->gop.size);
                r[WL_W5_REG(0x16c)]=0;
                /* Explicit virtual management reservations. The host codec
                 * owns references; these are not measured VPU/FBC sizes. */
                r[WL_W5_REG(0x1b0)]=4096;r[WL_W5_REG(0x1b4)]=4096;
                i->sequence_result=false;
                wave5_complete(w,0);
                w->commands++;w->last_command=command;return true;
            }
            if (i->failure) {
                r[WL_W5_REG(0x1dc)]=0;r[WL_W5_REG(0x1d8)]=i->failure;
                i->failure=0;i->result=false;
                wave5_complete(w,0);
                w->commands++;w->last_command=command;return true;
            }
            /* Read and write pointer. For a picture split over two buffers
             * the driver takes RD..WR as its second part (ZR 40e3d548). */
            r[WL_W5_REG(0x114)]=i->ring ? wl_ring_rd(&i->bitstream) : i->output_bus;
            r[WL_W5_REG(0x118)]=i->ring ? wl_ring_wr(&i->bitstream) : i->output_bus+i->bytes;
            r[WL_W5_REG(0x11c)]=2;r[WL_W5_REG(0x120)]=MAX(2,i->gop.size);
            /* Key pictures can recur after the first frame. Report the
             * actual encoded access unit, not the lifetime frame count. */
            r[WL_W5_REG(0x124)]=i->gop.size && i->recon_index>=0 ? i->pic_type :
                i->codec_mode==3 ? (i->nal_type==5 ? 0 : 1) :
                (i->nal_type>=16 && i->nal_type<=23 ? 0 : 1);
            /* Display position. ZR passes it on but takes its times from 154. */
            r[WL_W5_REG(0x128)]=i->gop.size ? (uint32_t)i->result_pts : i->pictures ? i->pictures-1 : 0;
            /* Native40e59c1c explicitly recognizes HEADER_ONLY=-3. A
             * header has no reconstructed picture or consumed source. */
            r[WL_W5_REG(0x12c)]=(uint32_t)i->recon_index;
            r[WL_W5_REG(0x14c)]=i->result ? i->bytes : 0;
            r[WL_W5_REG(0x154)]=i->result ? i->source_index : UINT32_MAX;
            r[WL_W5_REG(0x158)]=i->pictures;
            r[WL_W5_REG(0x130)]=1;r[WL_W5_REG(0x134)]=0;
            r[WL_W5_REG(0x138)]=0;r[WL_W5_REG(0x13c)]=0;
            r[WL_W5_REG(0x144)]=0;r[WL_W5_REG(0x148)]=0;
            r[WL_W5_REG(0x150)]=i->pictures ? i->pictures-1 : 0;
            r[WL_W5_REG(0x16c)]=0;r[WL_W5_REG(0x170)]=0;
            r[WL_W5_REG(0x164)]=0;r[WL_W5_REG(0x168)]=0;
            r[WL_W5_REG(0x18c)]=i->source_index<32 ? 1U<<i->source_index : 0;
            r[WL_W5_REG(0x19c)]=0;
            r[WL_W5_REG(0x1a8)]=i->report_requested ? i->work_bus : 0;
            r[WL_W5_REG(0x1b8)]=i->submit_tick;
            r[WL_W5_REG(0x1bc)]=r[WL_W5_REG(0x1c0)]=i->submit_tick;
            r[WL_W5_REG(0x1c4)]=r[WL_W5_REG(0x1c8)]=i->submit_tick;
            r[WL_W5_REG(0x1cc)]=i->submit_tick;r[WL_W5_REG(0x1d0)]=i->complete_tick;
            r[WL_W5_REG(0x15c)]=i->nal_type;r[WL_W5_REG(0x1e0)]=0;
            video_main_release(w->board,i->main_surface);i->main_surface=0;
            i->result=false;
        } else if (query==6) { /* GET_BS_WR_PTR; ZR 40e57abc reads RD and WR */
            r[WL_W5_REG(0x114)]=i->ring ? wl_ring_rd(&i->bitstream) : i->output_bus;
            r[WL_W5_REG(0x118)]=i->ring ? wl_ring_wr(&i->bitstream) : i->output_bus+i->bytes;
        }
        else if (query==7) { r[WL_W5_REG(0x114)]=0; }
        else { return false; }
        wave5_complete(w,0);
    } else if (command==0x20 || command==0x10) {
        if (!i->created || i->result || w->pending) { return false; }
        if (w->job && w->job->instance==i) { wave5_discard_stalled(w); }
        wave5_release_taken(w,i);
        wl_hevc_close(i->codec);i->codec=NULL;
        if (command==0x20) { memset(i,0,sizeof(*i));w->instances--; }
        wave5_complete(w,0);
    } else if (command==4) {
        if (w->pending || w->job) { return false; }
        w->sleeping=true;wave5_complete(w,0);
    } else { return false; }
    w->commands++;w->last_command=command;return true;
}

/* The native movie power sequence asserts all seven bank8 bits16..22
 * after destroying its codec, and releases them before the next INIT.
 * Previously these writes only changed the bootstrap latch: CUR_PC stayed
 * nonzero and the original VDI returned CALLED_BEFORE on a fresh session.
 * Model the observed complete reset bundle, not an invented mapping of an
 * individual bit to a physical subcore. Active DMA/results remain protected.
 */
static bool wave5_external_reset(NikonZ9State *s,hwaddr address,uint32_t value)
{
    const uint32_t bundle=0x007f0000;
    WlWave5State *w=s->wave5;
    if (!s->wave5_model || !(value&bundle)) { return true; }
    bool release=address==0x0d154248;
    if (!release && (w->busy || w->job || w->pending || w->instances)) {
        w->rejections++;return false;
    }
    uint32_t held=release ? w->external_reset_held&~value :
                           w->external_reset_held|(value&bundle);
    if (held==bundle && w->external_reset_held!=bundle) {
        memset(w->regs,0,sizeof(w->regs));
        memset(w->fio_words,0,sizeof(w->fio_words));
        w->fio_address=0;w->fio_data=0;
        w->booted=false;w->sleeping=false;w->interrupt_mask=0;
        w->boot_physical=0;w->boot_bytes=0;w->boot_crc=0;
        w->external_resets++;wave5_irq_update(w);
    }
    w->external_reset_held=held;
    return true;
}

static bool wave5_access(NikonZ9State *s,hwaddr address,uint64_t *value,unsigned size,bool write)
{
    if (!s->wave5_model || address<WL_W5_BASE || address>=WL_W5_BASE+0x2000) { return false; }
    WlWave5State *w=s->wave5;unsigned off=address-WL_W5_BASE;
    if (size!=4 || (off&3) || (off>=0x200 && off!=0x1040 && off!=0x1044)) { goto rejected; }
    unsigned word=off/4;
    if (!write) {
        *value=off==0x1044 ? 0x5210 : off==0x1040 ? 0x574c3556 : w->regs[word];w->reads++;return true;
    }
    if (off==0x1044 || off==0x1040 || off==4 || off==8) { goto rejected; }
    if (w->busy && off!=0x34 && off!=0x3c && off!=0x48 && off!=0x20 && off!=0x24) { goto rejected; }
    uint32_t v=*value;
    if (off==0x34) { w->pending&=~v;wave5_irq_update(w); }
    else if (off==0x3c) { if (v!=1) { goto rejected; }wave5_irq_update(w); }
    else if (off==0x48) { w->interrupt_mask=v;w->regs[word]=v;wave5_irq_update(w); }
    else if (off==0x50) {
        if (w->pending || (v&~0x3fffffffU)) { goto rejected; }
        for (unsigned i=0;i<WL_W5_INSTANCES;i++) {
            if (w->instance[i].result) { goto rejected; }
        }
        if (v) {
            wave5_discard_stalled(w);
            for (unsigned i=0;i<WL_W5_INSTANCES;i++) { wave5_release_taken(w,&w->instance[i]);wl_hevc_close(w->instance[i].codec);wl_dec_close(w->instance[i].dec);memset(&w->instance[i],0,sizeof(w->instance[i])); }
            memset(w->regs,0,sizeof(w->regs));w->booted=false;w->sleeping=false;w->instances=0;w->resets++;
        }
        w->regs[word]=v;w->regs[WL_W5_REG(0x54)]=0;
    } else if (off==0x100) { w->regs[word]=v; }
    else if (off==0x6c || off==0x38) {
        if (v!=1 || !w->regs[WL_W5_REG(0x70)] ||
            !wave5_command(w,w->regs[WL_W5_REG(0x100)],off==0x6c)) { goto rejected; }
    } else if (off==0x20) {
        if (!wave5_fio(w,v)) { goto rejected; }
    } else if (off==0x70) { if (v>1) { goto rejected; }w->regs[word]=v; }
    else if (off==0 || off==0x58 || off==0x5c || off==0x60 || off==0x64 || off==0x68 || off==0x24 || (off>=0x104 && off<0x200)) { w->regs[word]=v; }
    else { goto rejected; }
    w->writes++;return true;
rejected:
    w->rejections++;
    fprintf(stderr,"Z9_WAVE5_reject off=%x write=%u value=%" PRIx64 " cmd=%x opt=%x info=%x r70=%x busy=%u boot=%u pend=%x\n",
            off,write,*value,w->regs[WL_W5_REG(0x100)],w->regs[WL_W5_REG(0x104)],
            w->regs[WL_W5_REG(0x110)],w->regs[WL_W5_REG(0x70)],w->busy,w->booted,w->pending);
    return false;
}

static bool get_wave5_model(Object *obj,Error **errp) { return NIKON_Z9_LAB(obj)->wave5_model; }
static char *get_wave5_irq(Object *obj,Error **errp) { return g_strdup_printf("%u",NIKON_Z9_LAB(obj)->wave5_irq_number); }
static void set_wave5_irq(Object *obj,const char *text,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);const char *end;unsigned long number;
    if (qemu_strtoul(text,&end,0,&number) || *end || (number && (number<32 || number>=512)) || s->wave5_busy ||
        (s->wave5_realized && number!=s->wave5_irq_number)) {
        error_setg(errp,"Wave5 SPI must be an explicit virtual GIC binding or zero for polling");return;
    }
    s->wave5_irq_number=number;
}
static void set_wave5_model(Object *obj,bool value,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);
    if (s->wave5 && (s->wave5_busy || s->wave5->pending || s->wave5->instances)) { error_setg(errp,"Wave5 owns a command, instance or completion");return; }
    if (value && !s->wave5) {
        s->wave5=g_new0(WlWave5State,1);s->wave5->board=s;s->wave5->lossless=s->wave5_lossless_requested;
        qemu_mutex_init(&s->wave5->lock);qemu_cond_init(&s->wave5->finished);s->wave5->timer=timer_new_ns(QEMU_CLOCK_VIRTUAL,wave5_tick,s->wave5);
    }
    s->wave5_model=value;
}
static bool get_wave5_sync_completion(Object *obj,Error **errp) { return NIKON_Z9_LAB(obj)->wave5_sync_completion; }
static void set_wave5_sync_completion(Object *obj,bool value,Error **errp) {
    NikonZ9State *s=NIKON_Z9_LAB(obj);
    s->wave5_sync_completion=value;
    s->wave5_sync_explicit=true;
}
static bool get_wave5_lossless(Object *obj,Error **errp) { return NIKON_Z9_LAB(obj)->wave5_lossless_requested; }
static bool get_wave5_diagnostic(Object *obj,Error **errp) { return NIKON_Z9_LAB(obj)->wave5_host_codec_diagnostic; }
static bool get_wave5_decode_model(Object *obj, Error **errp) { return !NIKON_Z9_LAB(obj)->wave5_decode_disabled; }
static void set_wave5_decode_model(Object *obj, bool value, Error **errp)
{
    NIKON_Z9_LAB(obj)->wave5_decode_disabled = !value;
}
static void set_wave5_diagnostic(Object *obj,bool value,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);
    if (s->wave5_realized) { error_setg(errp,"Choose diagnostic host codec before realization");return; }
    s->wave5_host_codec_diagnostic=value;
}
static void set_wave5_lossless(Object *obj,bool value,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);
    if ((s->wave5 && s->wave5->instances) || s->wave5_busy) { error_setg(errp,"Choose lossless before any instance");return; }
    s->wave5_lossless_requested=value;
    if (s->wave5) { s->wave5->lossless=value; }
}
static char *get_wave5_state(Object *obj,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);WlWave5State *w=s->wave5;
    if (!w) { return g_strdup("{\"enabled\":false}"); }
    GString *j=g_string_new(NULL);
    g_string_append_printf(j,"{\"external_reset_held\":%u,\"external_resets\":%" PRIu64 ",",
        w->external_reset_held,w->external_resets);
    g_string_append_printf(j,"\"enabled\":%s,\"virtual_product\":%u,\"booted\":%s,\"busy\":%s,\"pending\":%u,"
        "\"writes\":%" PRIu64 ",\"reads\":%" PRIu64 ",\"commands\":%" PRIu64 ",\"completions\":%" PRIu64 ","
        "\"rejects\":%" PRIu64 ",\"boot_bytes\":%" PRIu64 ",\"boot_crc\":%u,\"input_bytes\":%" PRIu64 ","
        "\"output_bytes\":%" PRIu64 ",\"input_crc\":%u,\"output_crc\":%u,"
        "\"irq_number\":%u,\"interrupt_mask\":%u,\"irq_asserted\":%s,\"last_command\":%u,\"instances\":[",
        s->wave5_model ? "true" : "false",0x5210,w->booted ? "true" : "false",w->busy ? "true" : "false",w->pending,
        w->writes,w->reads,w->commands,w->completions,w->rejections,w->boot_bytes,w->boot_crc,w->input_bytes,w->output_bytes,w->input_crc,w->output_crc,
        s->wave5_irq_number,w->interrupt_mask,(w->pending&w->interrupt_mask) ? "true" : "false",w->last_command);
    for (unsigned n=0;n<WL_W5_INSTANCES;n++) {
        WlWave5Instance *i=&w->instance[n];
        g_string_append_printf(j,"%s{\"created\":%s,\"configured\":%s,\"is_dec\":%s,\"width\":%u,\"height\":%u,\"depth\":%u,\"pictures\":%" PRIu64 ",\"result\":%s,\"bytes\":%u,"
            "\"ring\":%s,\"ring_bus\":%u,\"ring_capacity\":%u,\"ring_written\":%u,\"ring_grants\":%u,"
            "\"codec_mode\":%u,\"display_width\":%u,\"display_height\":%u,\"crop\":[%u,%u,%u,%u],\"fps_n\":%u,\"fps_d\":%u,\"keyframe_period\":%u,\"reordered_gop\":%u,\"sources\":%" PRIu64 ",\"encode_failures\":%" PRIu64 "}",
            n ? "," : "",i->created ? "true" : "false",i->configured ? "true" : "false",i->is_dec ? "true" : "false",i->width,i->height,i->depth,i->pictures,i->result ? "true" : "false",i->bytes,
            i->ring ? "true" : "false",i->bitstream.bus,i->bitstream.size,i->bitstream.used,i->bitstream.grants,
            i->codec_mode,i->width-i->crop[0]-i->crop[2],i->height-i->crop[1]-i->crop[3],
            i->crop[0],i->crop[1],i->crop[2],i->crop[3],i->fps_n,i->fps_d,i->keyframe_period,i->gop.size,i->sources,i->encode_failures);
    }
    g_string_append(j,"],\"fio_configuration\":{");
    for (unsigned n=0;n<G_N_ELEMENTS(wave5_fio_offsets);n++) {
        g_string_append_printf(j,"%s\"0x%x\":%u",n ? "," : "",wave5_fio_offsets[n],w->fio_words[n]);
    }
    g_string_append(j,"},\"command_registers\":{");
    for (unsigned n=0x100;n<0x200;n+=4) {
        g_string_append_printf(j,"%s\"0x%x\":%u",n==0x100 ? "" : ",",n,w->regs[n/4]);
    }
    g_string_append_printf(j,"},\"source_rejection\":\"%s\",\"boot_rejection\":\"%s\",\"original_execution_required\":%s,\"diagnostic_host_codec\":%s,\"decode_model\":%s,\"boot_physical\":%" PRIu64 ","
        "\"physical_identity_verified\":false,\"vendor_microcode_executed\":false,"
        "\"scope\":\"virtual VDI control; original code DMA evidence; explicitly optional diagnostic host codec\"}",
        w->source_rejection ? w->source_rejection : "",w->boot_rejection ? w->boot_rejection : "",s->wave5_host_codec_diagnostic ? "false" : "true",
        s->wave5_host_codec_diagnostic ? "true" : "false",s->wave5_decode_disabled ? "false" : "true",w->boot_physical);
    return g_string_free(j,false);
}
