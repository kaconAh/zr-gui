/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Explicit functional fourth ISP output and registered YUVCMP source view.
 * Native configuration relates logical C0 aliases to real backing RAM.
 * This optional model stores uncompressed NV12 byte8 or packed10 big-word data;
 * it does not implement Nikon YUVCMP, ISP arithmetic or physical bus timing.
 * Packed10 preserves ten component bits through tone mapping and YUV. No
 * firmware PC, task flag, version or display address selects this behavior.
 *
 * The firmware sizes the compact reservation for the camera's own compressor,
 * which is not modelled. A zlib packet of a detailed picture can be larger, so
 * its rest stays with the surface in the model (spill) and only the start is in
 * camera RAM. Rejecting the picture instead stops the source for good: the same
 * input is offered again, the encoder gets nothing and the camera ends REC.
 */
#include <zlib.h>
#include "nikon-host-rows.h"

#define WL_MAIN_HEADER 64
#define WL_MAIN_SURFACES 32

/* Delivery epochs advance even for identical packet RAM. Only the decoder
 * can retain its content generation, after checking every byte and the
 * format. The generation key is private to the conversion caches. */
static bool video_raw_output_cache_enabled(void)
{
    return g_strcmp0(g_getenv("ZR_PERF_CACHE"), "0") != 0;
}

/* The full RAW reference mode also rebuilds the older static and
 * secondary Bayer conversions. It leaves every DMA and its owner intact. */
static bool video_raw_conversion_cache_enabled(void)
{
    return g_strcmp0(g_getenv("ZR_RAW_CACHE"), "0") != 0;
}

static uint64_t video_raw_content_generation(const NikonZ9State *s,
                                              const NikonRawPixels *pixels)
{
    if (pixels == s->raw_pixels) { return s->zr_scene.epoch; }
    if (pixels == s->video_secondary_sensor_pixels) { return s->video_secondary_sensor_scene_epoch; }
    return video_raw_output_cache_enabled() ? s->video_raw_decompressions : s->video_raw_decoded_epoch;
}

typedef struct WlMainSurface {
    bool valid, leased, transported;
    unsigned width, height, storage_height, stride, table, table_row, source_format;
    uint64_t alias[2], physical[2], bytes[2], epoch;
    uint64_t capacity[2], stored[2];
    uint64_t seq; /* commit order; epochs restart with a new live view */
    uint8_t *spill[2]; /* packet bytes beyond the reservation, owned by the slot */
    uint64_t spilled[2];
} WlMainSurface;

/* Read-only bounded production evidence, retained when slots are recycled. */
typedef struct WlMainProduction {
    uint64_t time_ns, epoch, physical[2], alias[2];
    unsigned bank, row, selected, table, table_row;
} WlMainProduction;

typedef struct WlMainOutputState {
    WlMainSurface surface[WL_MAIN_SURFACES];
    WlMainProduction history[128];
    uint8_t *cache;
    const NikonRawPixels *cache_source;
    uint8_t *packed_packet[2];
    uLongf packet_bytes[2];
    uint32_t cache_crc, packet_crc[2];
    bool cache_secondary, packet_crc_valid;
    unsigned cache_w, cache_h, cache_storage_h, cache_stride, cache_format;
    unsigned cache_roi_x, cache_roi_y, cache_roi_w, cache_roi_h;
    unsigned source_w, source_h, source_white;
    uint64_t cache_input_frame, cache_scene_epoch;
    uint64_t frames, bytes, rejects, blocked, cache_builds, cache_hits, acquisitions, releases;
    uint64_t transport_frames, packet_builds, rebound_reads, spill_frames, spill_bytes;
    const char *rejection;
} WlMainOutputState;

typedef struct WlMainPlan {
    bool active;
    unsigned slot, bank, row;
    WlMainSurface surface;
} WlMainPlan;

static const uint32_t main_table_bases[] = {0x15649000,0x15649800,0x15661000};
/* Output and reader clients have separate alias namespaces. Original client
 * dispatch selects +9000/+9800 versus +21000 from the common15640000 base.
 * Native566 enables both with the same aliases and different backing rows.
 * These are functional routes; physical compression remains unimplemented. */
static const uint32_t main_output_table_bases[] = {0x15649000,0x15649800};

/* Both four-row groups share the controller's geometry/format registers.
 * The original client writes group0 at +280/+2a0 and group1 at +380/+3a0.
 * Keep group identity in table_row rather than treating +100 as a controller. */
static unsigned main_row_offset(unsigned row)
{ return (row&3)*8+(row>>2)*0x100; }

static uint32_t main_register(NikonZ9State *s, uint32_t address)
{
    return s->yuvcmp_config[(address-0x15640000)/4];
}

static uint64_t main_pointer(NikonZ9State *s, uint32_t address)
{
    uint32_t hi=main_register(s,address+4);
    return hi>15 ? UINT64_MAX : main_register(s,address) | (uint64_t)hi<<32;
}

static bool main_overlap(uint64_t a,uint64_t an,uint64_t b,uint64_t bn)
{ return a<b+bn && b<a+an; }

static bool video_main_armed(NikonZ9State *s)
{
    return s->video_main_model && s->engine1542_config[6][0x10/4]==1 &&
        s->engine1542_config[18][0x2c/4] && s->engine1542_config[18][0x30/4];
}

static bool video_main_locked(NikonZ9State *s,uint64_t address,uint64_t bytes)
{
    if (!s->video_main) { return false; }
    for (unsigned k=0;k<WL_MAIN_SURFACES;k++) {
        const WlMainSurface *f=&s->video_main->surface[k];
        for (unsigned p=0;p<2;p++) {
            if (f->leased && main_overlap(address,bytes,f->physical[p],f->stored[p])) { return true; }
        }
    }
    return false;
}

static void main_spill_free(WlMainSurface *f)
{
    for (unsigned p=0;p<2;p++) { g_clear_pointer(&f->spill[p],g_free);f->spilled[p]=0; }
}

static int main_reject(WlMainOutputState *m,const char *reason)
{ m->rejects++;m->rejection=reason;return -1; }

/* A producer row can be rebound while a separate reader still names its old
 * physical frame. Keep bounded metadata for actual RAM, not a row-index cache.
 * At most24 pairs are named by these three eight-row ports; spare slots allow
 * a new production while preserving all named or borrowed frames. */
static bool main_surface_named(NikonZ9State *s,const WlMainSurface *f)
{
    if (!f->epoch) { return false; }
    for (unsigned k=0;k<G_N_ELEMENTS(main_table_bases);k++) {
        for (unsigned plane=0;plane<2;plane++) {
            uint32_t pb=main_table_bases[k]+plane*0x400;
            for (unsigned row=0;row<8;row++) {
                uint64_t physical=main_pointer(s,pb+0x2a0+main_row_offset(row));
                if (physical==f->physical[0] || physical==f->physical[1]) { return true; }
            }
        }
    }
    return false;
}

/* One zlib stream for a plane, made in pieces on several threads: every piece but the
 * last ends on a byte with an empty stored block, so they follow each other. An
 * ordinary uncompress() reads it. The result does not depend on the threads. */
#define WL_MAIN_PACK_STEP (512*1024)

typedef struct WlMainPack {
    const uint8_t *from;
    uint64_t bytes;
    unsigned parts;
    uint8_t *out[256];
    uint32_t len[256],sum[256];
} WlMainPack;

static void main_pack_parts(void *opaque,unsigned begin,unsigned end)
{
    WlMainPack *c=opaque;
    for (unsigned n=begin;n<end;n++) {
        const uint8_t *from=c->from+(uint64_t)n*WL_MAIN_PACK_STEP;
        bool last=n==c->parts-1;
        unsigned bytes=last ? c->bytes-(uint64_t)n*WL_MAIN_PACK_STEP : WL_MAIN_PACK_STEP;
        unsigned room=compressBound(bytes)+16;
        z_stream z={0};
        if (deflateInit2(&z,1,Z_DEFLATED,-15,8,Z_DEFAULT_STRATEGY)!=Z_OK) { continue; }
        c->out[n]=g_malloc(room);
        z.next_in=(Bytef *)from;z.avail_in=bytes;z.next_out=c->out[n];z.avail_out=room;
        int result=deflate(&z,last ? Z_FINISH : Z_SYNC_FLUSH);
        if (last ? result!=Z_STREAM_END : result!=Z_OK || z.avail_in || !z.avail_out) {
            g_clear_pointer(&c->out[n],g_free);
        }
        c->len[n]=room-z.avail_out;
        c->sum[n]=adler32(1,from,bytes);
        deflateEnd(&z);
    }
}

static uint8_t *main_pack(const uint8_t *from,uint64_t bytes,uLongf *packed)
{
    WlMainPack c={.from=from,.bytes=bytes,.parts=(bytes+WL_MAIN_PACK_STEP-1)/WL_MAIN_PACK_STEP};
    if (!bytes || c.parts>G_N_ELEMENTS(c.out)) { return NULL; }
    nikon_rows_run(main_pack_parts,&c,c.parts,1);
    bool ok=true;uint64_t total=6;uLong sum=1;
    for (unsigned n=0;n<c.parts;n++) { ok&=!!c.out[n];total+=c.len[n]; }
    uint8_t *packet=ok ? g_malloc(total) : NULL;
    uint64_t at=2;
    if (packet) { packet[0]=0x78;packet[1]=0x01; }
    for (unsigned n=0;n<c.parts;n++) {
        if (packet) {
            memcpy(packet+at,c.out[n],c.len[n]);at+=c.len[n];
            uint64_t piece=n==c.parts-1 ? bytes-(uint64_t)n*WL_MAIN_PACK_STEP : WL_MAIN_PACK_STEP;
            sum=adler32_combine(sum,c.sum[n],piece);
        }
        g_free(c.out[n]);
    }
    if (packet) { stl_be_p(packet+at,sum);*packed=total; }
    return packet;
}

static int video_main_prepare(NikonZ9State *s,const NikonRawPixels *pixels,uint64_t epoch,
    const uint32_t *ring,unsigned bank,unsigned row,const uint64_t *preview,
    const uint64_t *preview_bytes,WlMainPlan *plan,bool primary)
{
    memset(plan,0,sizeof(*plan));
    if (!s->video_main_model) { return 0; }
    if (!s->video_main) { s->video_main=g_new0(WlMainOutputState,1); }
    WlMainOutputState *m=s->video_main;
    for (unsigned j=0;j<6;j++) {
        if (video_main_locked(s,preview[j],preview_bytes[j])) {
            m->blocked++;m->rejection="preview overlaps borrowed main surface";return -1;
        }
    }
    if (!primary || !video_main_armed(s)) { return 0; }
    const uint32_t *b=s->engine1542_config[6],*g=s->engine1542_config[18];
    unsigned width=g[0x2c/4],height=g[0x30/4],stride=b[0x38/4];
    /* Original pre-recording B3 lacks bit9, table class0 and byte pitch;
     * REC posts bit9, class9 and three10-bit samples per32-bit word. This
     * is a typed functional view of those two observed configurations,
     * not a verified physical YUVCMP/ISP format specification. F3+18/1c
     * are distinct input/scaler dimensions and need not equal its output. */
    bool packed10=!!(b[0xc/4]&0x200);
    unsigned format=packed10?0x332:0x302;
    unsigned minrow=packed10?(width+2)/3*4:((width+3)&~3U);
    if (!pixels || !epoch || !width || !height || ((width|height)&1) ||
        /* ZR records H.265 up to 5376x3024 (5.4K): a 4096 cap rejected every 5.4K frame. */
        width>8192 || height>4320 || (stride&3) || stride<minrow ||
        stride>8192 || stride!=b[0x3c/4] ||
        (b[0xc/4]&0x10) || b[0x40/4]!=0x22 || b[0x48/4]!=0x22) {
        return main_reject(m,"unsupported main packed10 geometry or format");
    }
    WlMainSurface f={.width=width,.height=height,.stride=stride,.epoch=epoch,.source_format=format};
    unsigned off=(0x240+bank*0x200+row*0x80)/4,matches=0;
    f.alias[0]=ring[off] | (uint64_t)ring[off+1]<<32;
    f.alias[1]=ring[off+2] | (uint64_t)ring[off+3]<<32;
    for (unsigned k=0;k<G_N_ELEMENTS(main_output_table_bases);k++) {
        uint32_t base=main_output_table_bases[k];
        if (!(main_register(s,base)&1) || !(main_register(s,base+0x400)&1)) { continue; }
        for (unsigned r=0;r<8;r++) {
            unsigned ro=main_row_offset(r);
            if (main_pointer(s,base+0x280+ro)!=f.alias[0] ||
                main_pointer(s,base+0x680+ro)!=f.alias[1]) { continue; }
            unsigned wh=main_register(s,base+0x244),uh=main_register(s,base+0x644);
            unsigned declared_h=wh>>16;
            uint64_t reservation=main_register(s,base+0x218);
            unsigned storage_h=stride ? reservation/stride : 0;
            /* Active producer geometry and allocated rows differ for AVC:
             * native674 posts1080 but reserves1088. Both plane lengths must
             * agree on the padded allocation; no implicit extra RAM span. */
            if ((wh&0xffff)!=width || (uh&0xffff)!=width || storage_h<height ||
                storage_h-height>64 || (storage_h&1) || reservation!=(uint64_t)stride*storage_h ||
                declared_h<height || declared_h>storage_h || (declared_h&1) || (uh>>16)!=declared_h/2 ||
                main_register(s,base+0x200)!=(packed10?9:0) ||
                main_register(s,base+0x600)!=(packed10?9:0)) {
                return main_reject(m,"registered main table geometry or format mismatch");
            }
            for (unsigned p=0;p<2;p++) {
                uint32_t pb=base+p*0x400;
                uint64_t bytes=(uint64_t)stride*storage_h/(p?2:1),physical;
                if (!bytes || bytes>32*MiB || main_register(s,pb+0x21c)!=stride ||
                    main_register(s,pb+0x220)!=stride || main_register(s,pb+0x218)!=bytes ||
                    !raw_pipeline_address(s,main_pointer(s,pb+0x2a0+ro),1,&physical)) {
                    return main_reject(m,"registered main backing span is invalid");
                }
                f.physical[p]=physical;f.bytes[p]=bytes;
            }
            f.table=base;f.table_row=r;f.storage_height=storage_h;matches++;
        }
    }
    if (matches!=1 || f.physical[0]==f.physical[1]) {
        return main_reject(m,"main aliases have no unique separate registered backing");
    }
    /* Logical YUVCMP surface sizes can overlap when applied to compact
     * physical allocations. Bound a functional packet by the next distinct
     * registered backing, rather than writing a logical-sized raw plane
     * through another buffer. This conservative model bound is not a
     * recovered Nikon compression/allocation specification. */
    for (unsigned p=0;p<2;p++) {
        f.capacity[p]=f.bytes[p];
        for (unsigned k=0;k<G_N_ELEMENTS(main_table_bases);k++) {
            uint32_t base=main_table_bases[k];
            for (unsigned plane=0;plane<2;plane++) {
                uint32_t pb=base+plane*0x400;
                if (!main_register(s,pb+0x244)) { continue; }
                for (unsigned r=0;r<8;r++) {
                    uint64_t next=main_pointer(s,pb+0x2a0+main_row_offset(r));
                    if (next>f.physical[p] && next-f.physical[p]<f.capacity[p]) {
                        f.capacity[p]=next-f.physical[p];
                    }
                }
            }
        }
        /* The distance is only an upper limit. Unregistered camera memory can follow
         * a compact chroma plane: the UHD recording rings step 5,570,560 (luma) and
         * 10,944,512 bytes (chroma), the live-view ring without other buffers steps
         * 1,114,112 and 557,056. 4:2:0 chroma gets its share of the luma room. */
        if (p && f.capacity[0]<f.bytes[0]) {
            f.capacity[1]=MIN(f.capacity[1],f.capacity[0]*f.bytes[1]/f.bytes[0]);
        }
        f.transported|=f.capacity[p]<f.bytes[p];
        if (!dma_ram_range(s,f.physical[p],f.capacity[p])) {
            return main_reject(m,"main physical reservation is unmapped");
        }
    }
    unsigned slot=WL_MAIN_SURFACES;
    for (unsigned k=0;k<WL_MAIN_SURFACES;k++) {
        const WlMainSurface *old=&m->surface[k];
        if (old->epoch && old->physical[0]==f.physical[0] && old->physical[1]==f.physical[1]) {
            slot=k;break;
        }
    }
    if (slot==WL_MAIN_SURFACES && !m->surface[bank*4+row].epoch) { slot=bank*4+row; }
    for (unsigned k=0;slot==WL_MAIN_SURFACES && k<WL_MAIN_SURFACES;k++) {
        if (!m->surface[k].epoch) { slot=k; }
    }
    /* After a format change (e.g. H.265 4K REC, then R3D with a 1080p proxy)
     * surfaces of the previous geometry can never be read by the new
     * readers; recycle those first. Frame epochs restart with each live
     * view, so age is the commit order, not the epoch. */
    for (unsigned k=0;slot==WL_MAIN_SURFACES && k<WL_MAIN_SURFACES;k++) {
        const WlMainSurface *old=&m->surface[k];
        if (!old->leased && (old->width!=f.width || old->height!=f.height ||
            old->stride!=f.stride || old->source_format!=f.source_format)) { slot=k; }
    }
    if (slot==WL_MAIN_SURFACES) {
        uint64_t oldest=UINT64_MAX;
        for (unsigned k=0;k<WL_MAIN_SURFACES;k++) {
            const WlMainSurface *old=&m->surface[k];
            if (!old->leased && old->seq<oldest && !main_surface_named(s,old)) {
                oldest=old->seq;slot=k;
            }
        }
    }
    if (slot==WL_MAIN_SURFACES || m->surface[slot].leased) {
        m->blocked++;m->rejection="all physical main slots remain named or borrowed";return -1;
    }
    unsigned white=pixels->white;
    uint64_t input_frame = !s->raw_temporal_input_model ? 0 :
        pixels==s->raw_pixels ? s->raw_temporal_input_frames :
        pixels==s->video_secondary_sensor_pixels ? s->video_secondary_sensor_input_frame : 0;
    uint64_t scene_epoch = video_raw_content_generation(s,pixels);
    bool secondary = pixels == s->video_secondary_sensor_pixels;
    unsigned rx = 0, ry = 0, rw = pixels->width, rh = pixels->height;
    nikon_raw_f_roi(g, pixels, s->raw_pixels, width, height, &rx, &ry, &rw, &rh);
    if (!video_raw_conversion_cache_enabled() || !m->cache || m->cache_input_frame!=input_frame || m->cache_scene_epoch!=scene_epoch ||
        m->cache_secondary!=secondary || m->cache_source!=pixels || m->cache_crc!=s->video_raw_pixels_crc ||
        m->cache_w!=width || m->cache_h!=height || m->cache_storage_h!=f.storage_height ||
        m->cache_stride!=stride || m->cache_format!=format ||
        m->cache_roi_x!=rx || m->cache_roi_y!=ry || m->cache_roi_w!=rw || m->cache_roi_h!=rh ||
        m->source_w!=pixels->width || m->source_h!=pixels->height ||
        m->source_white!=white) {
        g_autofree uint8_t *nv12=packed10?NULL:nikon_raw_pixels_yuv_roi(pixels,rx,ry,rw,rh,width,height,width,true);
        g_autofree uint16_t *nv12_10=packed10?nikon_raw_pixels_yuv10_roi(pixels,rx,ry,rw,rh,width,height):NULL;
        if (packed10?!nv12_10:!nv12) { return main_reject(m,"main Bayer conversion failed"); }
        uint8_t *packed=g_malloc0(f.bytes[0]+f.bytes[1]);
        for (unsigned p=0;p<2;p++) {
            unsigned rows=height/(p?2:1);
            const uint8_t *input=nv12?nv12+(p?(uint64_t)width*height:0):NULL;
            const uint16_t *input10=nv12_10?nv12_10+(p?(uint64_t)width*height:0):NULL;
            uint8_t *output=packed+(p?f.bytes[0]:0);
            for (unsigned y=0;y<rows;y++) {
                if (format==0x302) {
                    for (unsigned x=0;x<width;x++) {
                        output[(size_t)y*stride+(x^3U)]=input[(size_t)y*width+x];
                    }
                    continue;
                }
                for (unsigned x=0;x<width;x+=3) {
                    uint32_t word=0;
                    for (unsigned n=0;n<3 && x+n<width;n++) {
                        unsigned v=input10[(size_t)y*width+x+n];
                        word|=v<<(22-n*10);
                    }
                    stl_be_p(output+(size_t)y*stride+(x/3)*4,word);
                }
            }
        }
        m->packet_crc_valid=false;
        for (unsigned p=0;p<2;p++) {
            g_clear_pointer(&m->packed_packet[p],g_free);m->packet_bytes[p]=0;
        }
        g_free(m->cache);m->cache=packed;m->cache_crc=s->video_raw_pixels_crc;
        m->cache_source=pixels;m->cache_input_frame=input_frame;
        m->cache_scene_epoch=scene_epoch;m->cache_secondary=secondary;
        m->cache_w=width;m->cache_h=height;m->cache_storage_h=f.storage_height;
        m->cache_stride=stride;m->cache_format=format;
        m->cache_roi_x=rx;m->cache_roi_y=ry;m->cache_roi_w=rw;m->cache_roi_h=rh;
        m->source_w=pixels->width;m->source_h=pixels->height;
        m->source_white=white;m->cache_builds++;
    } else {
        m->cache_hits++;
    }
    if (f.transported && !m->packed_packet[0]) {
        for (unsigned p=0;p<2;p++) {
            const uint8_t *plane=m->cache+(p?f.bytes[0]:0);
            m->packed_packet[p]=main_pack(plane,f.bytes[p],&m->packet_bytes[p]);
        }
        if (!m->packed_packet[0] || !m->packed_packet[1]) {
            for (unsigned q=0;q<2;q++) { g_clear_pointer(&m->packed_packet[q],g_free); }
            return main_reject(m,"functional compact main packet failed");
        }
        m->packet_builds++;
    }
    for (unsigned p=0;p<2;p++) {
        f.stored[p]=f.transported?WL_MAIN_HEADER+m->packet_bytes[p]:f.bytes[p];
        if (f.capacity[p]<=WL_MAIN_HEADER) {
            return main_reject(m,"compact reservation has no room for the packet header");
        }
        if (f.stored[p]>f.capacity[p]) {
            f.spilled[p]=f.stored[p]-f.capacity[p];f.stored[p]=f.capacity[p];
        }
        if (video_main_locked(s,f.physical[p],f.stored[p])) {
            m->blocked++;m->rejection="main backing remains borrowed until result query";return -1;
        }
        for (unsigned j=0;j<6;j++) {
            if (main_overlap(f.physical[p],f.stored[p],preview[j],preview_bytes[j])) {
                return main_reject(m,"main and preview spans overlap");
            }
        }
    }
    plan->active=true;plan->slot=slot;plan->bank=bank;plan->row=row;plan->surface=f;
    m->rejection=NULL;return 1;
}

static bool video_main_commit(NikonZ9State *s,const WlMainPlan *plan)
{
    if (!plan->active) { return true; }
    WlMainOutputState *m=s->video_main;const WlMainSurface *f=&plan->surface;
    /* Checksum immutable plane data once per build, or once per delivery
     * with reuse disabled. The lease header and its CRC are always new. */
    if (f->transported && (!m->packet_crc_valid || !video_raw_output_cache_enabled())) {
        for (unsigned p=0;p<2;p++) {
            m->packet_crc[p]=crc32(0,m->cache+(p?f->bytes[0]:0),f->bytes[p]);
        }
        m->packet_crc_valid=true;
    }
    for (unsigned p=0;p<2;p++) {
        if (f->transported) {
            uint8_t h[WL_MAIN_HEADER]={0};memcpy(h,"WLUV0001",8);
            stl_le_p(h+8,1);stl_le_p(h+12,p);stl_le_p(h+16,f->width);stl_le_p(h+20,f->height);
            stl_le_p(h+24,f->storage_height);stl_le_p(h+28,f->stride);stl_le_p(h+32,f->source_format);
            stl_le_p(h+36,m->packet_bytes[p]);stq_le_p(h+40,f->bytes[p]);stq_le_p(h+48,f->epoch);
            stl_le_p(h+56,m->packet_crc[p]);
            stl_le_p(h+60,crc32(0,h,60));
            if (address_space_write(&address_space_memory,f->physical[p],MEMTXATTRS_UNSPECIFIED,h,sizeof(h))!=MEMTX_OK ||
                address_space_write(&address_space_memory,f->physical[p]+WL_MAIN_HEADER,MEMTXATTRS_UNSPECIFIED,
                    m->packed_packet[p],f->stored[p]-WL_MAIN_HEADER)!=MEMTX_OK) {
                main_reject(m,"compact main RAM transfer failed");return false;
            }
        } else if (address_space_write(&address_space_memory,f->physical[p],MEMTXATTRS_UNSPECIFIED,
                       m->cache+(p?f->bytes[0]:0),f->bytes[p])!=MEMTX_OK) {
            main_reject(m,"main RAM transfer failed");return false;
        }
    }
    for (unsigned k=0;k<WL_MAIN_SURFACES;k++) {
        WlMainSurface *old=&m->surface[k];
        if (!old->epoch || old->leased) { continue; }
        bool replaced=false;
        for (unsigned p=0;p<2;p++) {
            for (unsigned q=0;q<2;q++) {
                replaced|=main_overlap(old->physical[p],old->stored[p],f->physical[q],f->stored[q]);
            }
        }
        if (replaced) { old->valid=false;old->epoch=0;main_spill_free(old); }
    }
    WlMainSurface *slot=&m->surface[plan->slot];
    main_spill_free(slot);
    *slot=*f;slot->valid=true;slot->seq=m->frames+1;
    for (unsigned p=0;p<2;p++) {
        if (!f->spilled[p]) { continue; }
        slot->spill[p]=g_memdup2(m->packed_packet[p]+f->stored[p]-WL_MAIN_HEADER,f->spilled[p]);
        m->spill_bytes+=f->spilled[p];
    }
    m->spill_frames+=f->spilled[0] || f->spilled[1];
    WlMainProduction *record=&m->history[m->frames%G_N_ELEMENTS(m->history)];
    *record=(WlMainProduction){.time_ns=qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
        .epoch=f->epoch,.physical={f->physical[0],f->physical[1]},
        .alias={f->alias[0],f->alias[1]},.bank=plan->bank,.row=plan->row,
        .selected=s->engine1542_config[10][2]&1,.table=f->table,.table_row=f->table_row};
    m->frames++;m->bytes+=f->stored[0]+f->stored[1];m->transport_frames+=f->transported;return true;
}

static uint64_t video_main_physical_bytes(NikonZ9State *s,unsigned token,unsigned plane)
{ return s->video_main->surface[token-1].stored[plane]; }

/* The planes unpacked last. A DMA copies a picture in many pieces, and each piece needed the whole plane
 * unpacked again. An entry is used only while the packet in guest RAM is byte for byte the one it came from. */
#define WL_MAIN_UNPACKED 4
#define WL_MAIN_UNPACKED_BYTES (160*MiB)
typedef struct WlMainUnpacked {
    uint8_t *packet,*body;uint64_t packed,bytes,used;uint32_t crc;
} WlMainUnpacked;
static struct { WlMainUnpacked entry[WL_MAIN_UNPACKED];uint64_t clock,held,hits,misses; } wl_main_unpacked;

static void video_main_forget(WlMainUnpacked *e)
{
    wl_main_unpacked.held-=e->packed+e->bytes;
    g_free(e->packet);g_free(e->body);*e=(WlMainUnpacked){0};
}

static WlMainUnpacked *video_main_oldest(void)
{
    WlMainUnpacked *old=wl_main_unpacked.entry;
    for (unsigned n=1;n<WL_MAIN_UNPACKED;n++) {
        WlMainUnpacked *e=&wl_main_unpacked.entry[n];
        if (e->body && (!old->body || e->used<old->used)) { old=e; }
    }
    return old;
}

/* *decoded belongs to the store above and is valid until the next call. NULL: the plane is stored plain. */
static bool video_main_read(NikonZ9State *s,unsigned token,unsigned plane,const uint8_t **decoded)
{
    const WlMainSurface *f=&s->video_main->surface[token-1];
    if (!f->transported) { *decoded=NULL;return true; }
    uint8_t h[WL_MAIN_HEADER];
    if (address_space_read(&address_space_memory,f->physical[plane],MEMTXATTRS_UNSPECIFIED,h,sizeof(h))!=MEMTX_OK ||
        memcmp(h,"WLUV0001",8) || ldl_le_p(h+8)!=1 || ldl_le_p(h+12)!=plane ||
        ldl_le_p(h+16)!=f->width || ldl_le_p(h+20)!=f->height || ldl_le_p(h+24)!=f->storage_height ||
        ldl_le_p(h+28)!=f->stride || ldl_le_p(h+32)!=f->source_format ||
        (uint32_t)ldl_le_p(h+36)+(uint64_t)WL_MAIN_HEADER!=f->stored[plane]+f->spilled[plane] ||
        ldq_le_p(h+40)!=f->bytes[plane] || ldq_le_p(h+48)!=f->epoch ||
        /* QEMU ldl_le_p returns signed int; zlib crc32 returns uLong.
         * Preserve the checksum's 32 bits before the LP64 comparison. */
        (uint32_t)ldl_le_p(h+60)!=crc32(0,h,60)) { return false; }
    uint64_t in_ram=f->stored[plane]-WL_MAIN_HEADER,packed=in_ram+f->spilled[plane];
    g_autofree uint8_t *packet=g_malloc(packed);
    if (address_space_read(&address_space_memory,f->physical[plane]+WL_MAIN_HEADER,MEMTXATTRS_UNSPECIFIED,
            packet,in_ram)!=MEMTX_OK) { return false; }
    if (f->spilled[plane]) { memcpy(packet+in_ram,f->spill[plane],f->spilled[plane]); }
    uint32_t crc=ldl_le_p(h+56);
    for (unsigned n=0;n<WL_MAIN_UNPACKED;n++) {
        WlMainUnpacked *e=&wl_main_unpacked.entry[n];
        if (e->body && e->packed==packed && e->bytes==f->bytes[plane] && e->crc==crc &&
            !memcmp(e->packet,packet,packed)) {
            e->used=++wl_main_unpacked.clock;wl_main_unpacked.hits++;*decoded=e->body;return true;
        }
    }
    wl_main_unpacked.misses++;
    uint8_t *body=g_malloc(f->bytes[plane]);uLongf size=f->bytes[plane];
    if (uncompress(body,&size,packet,packed)!=Z_OK ||
        size!=f->bytes[plane] || crc32(0,body,size)!=crc) {
        g_free(body);return false;
    }
    WlMainUnpacked *e=NULL;
    for (unsigned n=0;n<WL_MAIN_UNPACKED && !e;n++) {
        if (!wl_main_unpacked.entry[n].body) { e=&wl_main_unpacked.entry[n]; }
    }
    while (!e || (wl_main_unpacked.held && wl_main_unpacked.held+packed+size>WL_MAIN_UNPACKED_BYTES)) {
        e=video_main_oldest();video_main_forget(e);
    }
    *e=(WlMainUnpacked){.packet=g_steal_pointer(&packet),.body=body,.packed=packed,.bytes=size,.crc=crc,
        .used=++wl_main_unpacked.clock};
    wl_main_unpacked.held+=packed+size;
    *decoded=body;return true;
}


/* The row DMA client reads one logical plane after codec result retirement.
 * A retired codec token is not erased RAM. Resolve the current reader table
 * to an actually produced backing and read its bytes/packet, without reviving
 * encoder ownership or synthesizing a new frame. */
static int video_main_dma_snapshot(NikonZ9State *s,uint64_t source,uint64_t span,
    uint8_t **snapshot,uint64_t *backing,uint64_t *stored)
{
    if (!s->video_main_model) { return 0; }
    bool reader=(main_register(s,0x15661000)&1)||(main_register(s,0x15661400)&1);
    bool declared=false;unsigned declarations=0,matches=0,token=0,selected_plane=0;
    uint64_t selected_offset=0;
    for (unsigned k=0;k<G_N_ELEMENTS(main_table_bases);k++) {
        uint32_t table=main_table_bases[k];
        if ((table==0x15661000)!=reader) { continue; }
        for (unsigned plane=0;plane<2;plane++) {
            uint32_t pb=table+plane*0x400;
            for (unsigned row=0;row<8;row++) {
                unsigned ro=main_row_offset(row);
                uint64_t alias=main_pointer(s,pb+0x280+ro);
                uint64_t length=main_register(s,pb+0x218);
                if (!alias || alias==UINT64_MAX || source<alias || source-alias>=length) { continue; }
                declared=true;declarations++;uint64_t offset=source-alias,physical;
                if (!(main_register(s,pb)&1) || !span || span>length-offset ||
                    !raw_pipeline_address(s,main_pointer(s,pb+0x2a0+ro),1,&physical) || !s->video_main) { continue; }
                for (unsigned n=0;n<WL_MAIN_SURFACES;n++) {
                    const WlMainSurface *f=&s->video_main->surface[n];
                    if (!f->epoch || f->physical[plane]!=physical || offset>=f->bytes[plane] ||
                        span>f->bytes[plane]-offset ||
                        main_register(s,pb+0x200)!=(f->source_format==0x332?9:0) ||
                        (main_register(s,pb+0x244)&0xffff)!=f->width ||
                        main_register(s,pb+0x21c)!=f->stride || main_register(s,pb+0x220)!=f->stride ||
                        length!=(uint64_t)f->stride*(main_register(s,pb+0x244)>>16) ||
                        (main_register(s,pb+0x244)>>16)<f->height/(plane?2:1)) { continue; }
                    token=n+1;selected_plane=plane;selected_offset=offset;matches++;
                }
            }
        }
    }
    if (matches!=1 || declarations!=1) {
        if (declared) {
            fprintf(stderr,"Z9_MAIN_SNAPSHOT_FAIL source=%" PRIx64 " span=%" PRIx64 " matches=%u declarations=%u\n",
                    source,span,matches,declarations);
        }
        return declared ? -1 : 0;
    }
    const WlMainSurface *f=&s->video_main->surface[token-1];
    const uint8_t *decoded=NULL;
    if (!video_main_read(s,token,selected_plane,&decoded)) { return -1; }
    uint8_t *body=g_malloc(span);
    if (decoded) { memcpy(body,decoded+selected_offset,span); }
    else if (address_space_read(&address_space_memory,f->physical[selected_plane]+selected_offset,
        MEMTXATTRS_UNSPECIFIED,body,span)!=MEMTX_OK) { g_free(body);return -1; }
    *snapshot=body;*backing=f->physical[selected_plane];*stored=f->stored[selected_plane];
    return 1;
}

/* Reader-side aliases may select a different producer row. Never use
 * alias equality across clients as proof of actual frame identity. */
static int video_main_reader_route(NikonZ9State *s,unsigned ybus,unsigned uvbus,
    unsigned width,unsigned height,unsigned sy,unsigned sc,unsigned format,uint64_t *physical)
{
    const uint32_t base=0x15661000;
    bool yactive=main_register(s,base)&1,uvactive=main_register(s,base+0x400)&1;
    if (!yactive && !uvactive) { return 0; }
    unsigned matches=0;
    for (unsigned r=0;r<8;r++) {
        unsigned ro=main_row_offset(r);
        uint64_t y=main_pointer(s,base+0x280+ro),uv=main_pointer(s,base+0x680+ro);
        if (y==UINT64_MAX || uv==UINT64_MAX || !y || !uv) { continue; }
        if ((uint32_t)y!=ybus || (uint32_t)uv!=uvbus) { continue; }
        if (!yactive || !uvactive || sy!=sc) {
            fprintf(stderr,"Z9_MAIN_READER_FAIL active y=%d uv=%d sy=%u sc=%u\n",yactive,uvactive,sy,sc);
            return -1;
        }
        unsigned yh=main_register(s,base+0x244),uh=main_register(s,base+0x644);
        unsigned stored=yh>>16;
        /* 5.4K (5376x3024): the encoder reader is programmed per stripe and
         * declares 1536 rows (two stripes cover the frame); full-height
         * readers declare the frame plus at most 64 padding rows. */
        bool striped=stored<height && stored*2>=height && stored>=height/2;
        if ((yh&0xffff)!=width || (uh&0xffff)!=width || (stored<height && !striped) ||
            (!striped && stored-height>64) || (stored&1) || (uh>>16)!=stored/2) {
            fprintf(stderr,"Z9_MAIN_READER_FAIL geometry yh=%x uh=%x width=%u height=%u\n",yh,uh,width,height);
            return -1;
        }
        for (unsigned plane=0;plane<2;plane++) {
            uint32_t pb=base+plane*0x400;
            /* striped reader: 0x218 reserves both stripes, 0x220 is not a row pitch */
            if (main_register(s,pb+0x200)!=(format==0x332?9:0) ||
                main_register(s,pb+0x21c)!=sy || (!striped && main_register(s,pb+0x220)!=sy) ||
                main_register(s,pb+0x218)!=(uint64_t)sy*stored*(striped?2:1)/(plane?2:1) ||
                !raw_pipeline_address(s,main_pointer(s,pb+0x2a0+ro),1,&physical[plane])) {
                fprintf(stderr,"Z9_MAIN_READER_FAIL plane=%u fmt=%x sy=%u r21c=%x r220=%x r218=%x stored=%u\n",plane,
                        main_register(s,pb+0x200),sy,main_register(s,pb+0x21c),main_register(s,pb+0x220),
                        main_register(s,pb+0x218),stored);
                return -1;
            }
        }
        matches++;
    }
    return matches==1 ? 1 : -1;
}

/* Source-only alias resolution. Program/work/bitstream DMA retains its own
 * existing address translator. A registered but unproduced or mixed pair
 * is rejected; it cannot fall back to zero-filled code-address RAM. */
static int video_main_resolve(NikonZ9State *s,unsigned ybus,unsigned uvbus,
    unsigned width,unsigned height,unsigned visible_width,unsigned visible_height,
    unsigned sy,unsigned sc,unsigned format,uint64_t *physical,unsigned *token)
{
    if (!s->video_main_model) { return 0; }
    uint64_t reader_physical[2]={0};
    int reader=video_main_reader_route(s,ybus,uvbus,width,height,sy,sc,format,reader_physical);
    if (reader<0) { return -1; }
    bool declared=reader>0;
    for (unsigned k=0;k<G_N_ELEMENTS(main_table_bases);k++) {
        uint32_t base=main_table_bases[k];
        if (!main_register(s,base+0x244)) { continue; }
        for (unsigned r=0;r<8;r++) {
            unsigned ro=main_row_offset(r);
            declared|=(uint32_t)main_pointer(s,base+0x280+ro)==ybus ||
                (uint32_t)main_pointer(s,base+0x680+ro)==uvbus;
        }
    }
    WlMainOutputState *m=s->video_main;unsigned matches=0;
    if (m) {
        for (unsigned k=0;k<WL_MAIN_SURFACES;k++) {
            const WlMainSurface *f=&m->surface[k];
            if (!f->valid) { continue; }
            if (reader>0) {
                if (f->physical[0]!=reader_physical[0] || f->physical[1]!=reader_physical[1]) { continue; }
            } else if ((uint32_t)f->alias[0]!=ybus || (uint32_t)f->alias[1]!=uvbus) { continue; }
            declared=true;
            /* Registered reader reconstructs its declared byte lanes from the
             * stored functional packet. Endian is a reader property, whereas
             * packing, chroma order, visible geometry and owned RAM must match.
             * Byte8 justification is irrelevant; packed10 justification is not. */
            unsigned typed_mask=((format>>3)&3) ? 0x3f : 0x1f;
            if (f->leased || (f->source_format&typed_mask)!=(format&typed_mask) ||
                f->width!=width || f->width!=visible_width || f->height!=visible_height ||
                height<f->height || height>f->storage_height ||
                sy!=f->stride || sc!=f->stride) { continue; }
            bool current=true;
            for (unsigned p=0;p<2;p++) {
                uint32_t base=f->table+p*0x400;
                unsigned ro=main_row_offset(f->table_row);
                current&=main_pointer(s,base+0x280+ro)==f->alias[p] &&
                    main_pointer(s,base+0x2a0+ro)==f->physical[p] &&
                    main_register(s,base+0x218)==f->bytes[p] &&
                    main_register(s,base+0x21c)==f->stride &&
                    main_register(s,base+0x200)==(format==0x332?9:0);
            }
            /* A live reader supplies its own physical mapping. Rebinding the
             * producer does not erase an earlier frame still in actual RAM. */
            if (!reader && !current) { continue; }
            physical[0]=f->physical[0];physical[1]=f->physical[1];*token=k+1;matches++;
        }
    }
    /* Rebound producer row (R3D proxy ring after a live-view restart, e.g.
     * an EI change during REC): the firmware may rebind an output alias row
     * to another physical buffer before the encoder reads that alias. The
     * encoder then reads through the current binding, as the dma_snapshot
     * reader already does: the alias row's present physical pair. Accept an
     * actually produced (possibly already retired) surface at exactly that
     * physical pair; never synthesize data for an unproduced backing. Only
     * reached where resolution would otherwise fail. */
    if (!matches && !reader && m) {
        unsigned candidates=0,found=0;
        for (unsigned k=0;k<G_N_ELEMENTS(main_output_table_bases);k++) {
            uint32_t base=main_output_table_bases[k];
            if (!(main_register(s,base)&1) || !(main_register(s,base+0x400)&1)) { continue; }
            for (unsigned r=0;r<8;r++) {
                unsigned ro=main_row_offset(r);
                uint64_t bound[2];
                if ((uint32_t)main_pointer(s,base+0x280+ro)!=ybus ||
                    (uint32_t)main_pointer(s,base+0x680+ro)!=uvbus ||
                    !raw_pipeline_address(s,main_pointer(s,base+0x2a0+ro),1,&bound[0]) ||
                    !raw_pipeline_address(s,main_pointer(s,base+0x6a0+ro),1,&bound[1])) { continue; }
                candidates++;
                for (unsigned n=0;n<WL_MAIN_SURFACES;n++) {
                    const WlMainSurface *f=&m->surface[n];
                    unsigned typed_mask=((format>>3)&3) ? 0x3f : 0x1f;
                    if (!f->epoch || f->leased || f->physical[0]!=bound[0] || f->physical[1]!=bound[1] ||
                        (f->source_format&typed_mask)!=(format&typed_mask) ||
                        f->width!=width || f->width!=visible_width || f->height!=visible_height ||
                        height<f->height || height>f->storage_height ||
                        sy!=f->stride || sc!=f->stride ||
                        main_register(s,base+0x218)!=f->bytes[0] || main_register(s,base+0x618)!=f->bytes[1] ||
                        main_register(s,base+0x21c)!=f->stride || main_register(s,base+0x200)!=(format==0x332?9:0)) { continue; }
                    physical[0]=f->physical[0];physical[1]=f->physical[1];*token=n+1;found++;
                }
            }
        }
        if (candidates==1 && found==1) { matches=1;m->rebound_reads++; }
    }
    if (matches!=1 && declared) {
        fprintf(stderr,"Z9_MAIN_RESOLVE_FAIL matches=%u reader=%d ybus=%x uvbus=%x %ux%u vis %ux%u sy=%u sc=%u fmt=%x\n",
                matches,reader,ybus,uvbus,width,height,visible_width,visible_height,sy,sc,format);
    }
    return matches==1 ? 1 : declared ? -1 : 0;
}

static void video_main_acquire(NikonZ9State *s,unsigned token)
{
    if (token) { s->video_main->surface[token-1].leased=true;s->video_main->acquisitions++; }
}

static void video_main_release(NikonZ9State *s,unsigned token)
{
    if (token && s->video_main && s->video_main->surface[token-1].leased) {
        s->video_main->surface[token-1].leased=false;
        /* Item 9 (zr-extended-shutter-model): in extended shutter (>1/fps, e.g. 1/4 s),
         * the firmware duplicates frames by re-submitting the same physical surface
         * to Wave5 multiple times before the next sensor readout overwrites it.
         * Keep valid=true while the surface bytes remain intact in guest RAM. */
        if (!s->zr_extended_shutter_model) {
            s->video_main->surface[token-1].valid=false;
        }
        s->video_main->releases++;
    }
}

static bool get_video_main_model(Object *obj,Error **errp)
{ return NIKON_Z9_LAB(obj)->video_main_model; }

static void set_video_main_model(Object *obj,bool value,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);
    if (s->image_ram.ram || s->image_ram.rom_device) {
        error_setg(errp,"video-main-output-model is immutable after realization");return;
    }
    s->video_main_model=value;
}

static char *get_video_main_state(Object *obj,Error **errp)
{
    NikonZ9State *s=NIKON_Z9_LAB(obj);WlMainOutputState empty={0};
    WlMainOutputState *m=s->video_main?s->video_main:&empty;
    GString *out=g_string_new(NULL);
    g_string_append_printf(out,"{\"enabled\":%s,\"frames\":%"PRIu64",\"bytes\":%"PRIu64
        ",\"rejects\":%"PRIu64",\"blocked\":%"PRIu64",\"cache_builds\":%"PRIu64
        ",\"cache_hits\":%"PRIu64",\"acquisitions\":%"PRIu64",\"releases\":%"PRIu64
        ",\"transport_frames\":%"PRIu64",\"packet_builds\":%"PRIu64",\"rebound_reads\":%"PRIu64
        ",\"spill_frames\":%"PRIu64",\"spill_bytes\":%"PRIu64",\"valid_words\":[%u,%u],"
        "\"fresh_words\":[%u,%u],\"rejection\":\"%s\",\"surfaces\":[",
        s->video_main_model?"true":"false",m->frames,m->bytes,m->rejects,m->blocked,
        m->cache_builds,m->cache_hits,m->acquisitions,m->releases,m->transport_frames,m->packet_builds,m->rebound_reads,
        m->spill_frames,m->spill_bytes,
        s->video_main_valid[0],s->video_main_valid[1],
        s->video_main_written[0],s->video_main_written[1],m->rejection?m->rejection:"");
    for (unsigned k=0;k<WL_MAIN_SURFACES;k++) {
        WlMainSurface *f=&m->surface[k];
        g_string_append_printf(out,"%s{\"valid\":%s,\"leased\":%s,\"epoch\":%"PRIu64
            ",\"aliases\":[%"PRIu64",%"PRIu64"],\"physical\":[%"PRIu64",%"PRIu64
            "],\"width\":%u,\"height\":%u,\"storage_height\":%u,\"stride\":%u,\"source_format\":%u,"
            "\"transported\":%s,\"logical_bytes\":[%"PRIu64",%"PRIu64"],"
            "\"stored_bytes\":[%"PRIu64",%"PRIu64"],\"capacities\":[%"PRIu64",%"PRIu64"]}",
            k?",":"",f->valid?"true":"false",f->leased?"true":"false",f->epoch,
            f->alias[0],f->alias[1],f->physical[0],f->physical[1],f->width,f->height,
            f->storage_height,f->stride,f->source_format,f->transported?"true":"false",
            f->bytes[0],f->bytes[1],f->stored[0],f->stored[1],f->capacity[0],f->capacity[1]);
    }
    g_string_append(out,"],\"production_history\":[");
    uint64_t count=MIN(m->frames,G_N_ELEMENTS(m->history)),first=m->frames-count;
    for (uint64_t j=0;j<count;j++) {
        WlMainProduction *r=&m->history[(first+j)%G_N_ELEMENTS(m->history)];
        g_string_append_printf(out,"%s{\"sequence\":%"PRIu64",\"time_ns\":%"PRIu64
            ",\"epoch\":%"PRIu64",\"physical\":[%"PRIu64",%"PRIu64
            "],\"aliases\":[%"PRIu64",%"PRIu64"],\"bank\":%u,\"row\":%u,"
            "\"selected\":%u,\"table\":%u,\"table_row\":%u}",
            j?",":"",first+j+1,r->time_ns,r->epoch,r->physical[0],r->physical[1],
            r->alias[0],r->alias[1],r->bank,r->row,r->selected,r->table,r->table_row);
    }
    g_string_append_printf(out,"],\"storage_bits\":%u,\"component_precision_bits\":%u,"
        "\"source_format\":%u,\"original_algorithm\":false,\"compression_verified\":false,"
        "\"transport\":\"optional WLUV/zlib compact RAM; not Nikon YUVCMP\","
        "\"scope\":\"functional configured main NV12 byte8/packed10 RAM view; complete result query owns reuse\"}",
        m->cache_format==0x302?8:10,m->cache_format==0x332?10:8,m->cache_format);
    return g_string_free(out,false);
}
