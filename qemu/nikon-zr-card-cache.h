/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Write-back layer in RAM between the NVMe card and its image file (block filter "zr-card-cache").
 *
 * A card write completes when its data is in RAM. One background coroutine writes it to the image,
 * oldest first, in runs of up to 4 MiB. Reads see the newest data at all times. What the image holds
 * is therefore complete only when nothing is unwritten:
 *  - normal stop, power off, QMP quit, "stop" and card removal write everything before they return;
 *  - a reader outside QEMU asks with zr-card-cache-sync and waits for "unwritten":0;
 *  - while data is unwritten the file IMAGE.unwritten exists. kill -9 or a crash of QEMU loses that
 *    data, up to the limit, in any order: the card may then need a new file system.
 * The guest's FLUSH orders data for the guest only, it does not wait for the host disk. "Written"
 * means handed to the host's page cache: it survives the end of QEMU, not a power failure of the host
 * (zrui opens the file with cache.no-flush, an fsync here took tens of seconds on a busy disk).
 * Over the limit a write waits for the disk as before (zr-card-guest-time). Under memory pressure of
 * the host the limit shrinks. A failed host write is kept and tried again, new writes get the error.
 * When the host volume disappears the camera therefore sees a card that rejects writes. The image then
 * ends where the last host write ended: a clip of that moment has no index, newer directory entries and
 * allocation bits may be missing. The data in RAM is lost when QEMU ends (stderr says how much).
 */
#ifndef NIKON_ZR_CARD_CACHE_H
#define NIKON_ZR_CARD_CACHE_H

#include "block/block_int.h"
#include "block/thread-pool.h"
#include "qemu/bitmap.h"
#include "qemu/coroutine.h"
#include "qemu/module.h"
#include "qemu/option.h"
#include "qobject/qdict.h"
#include "system/runstate.h"
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

#define ZR_CC_CHUNK (64 * KiB)
#define ZR_CC_SECTORS (ZR_CC_CHUNK / 512)
#define ZR_CC_RUN 64                    /* chunks per host write */
#define ZR_CC_REST_NS 300000000LL       /* let small writes to one place collect */

typedef struct ZRCardChunk {
    int64_t index;
    int64_t born_ns;
    uint8_t *data;
    DECLARE_BITMAP(dirty, ZR_CC_SECTORS);
    QTAILQ_ENTRY(ZRCardChunk) next;
} ZRCardChunk;

typedef struct ZRCardCache {
    BlockDriverState *bs;
    GHashTable *dirty, *writing;                /* chunk index -> ZRCardChunk */
    QTAILQ_HEAD(, ZRCardChunk) order;           /* dirty, oldest first */
    CoMutex io;                                 /* one host write at a time */
    CoQueue space;
    Coroutine *writer;
    QemuCoSleep nap;
    bool idle, stopping, hurry, through, marked;
    int quiesced, error;
    unsigned requests;                          /* guest requests not yet complete */
    unsigned waiting;                           /* of these: writes that wait for room */
    uint64_t generation;                        /* chunks that reached the image */
    uint64_t used, peak, limit, full_waits, host_writes, host_bytes, guest_bytes;
    int64_t pressure_ns, write_ns;              /* write_ns: start of the open host write */
    int pressure;
    char *marker;
} ZRCardCache;

static ZRCardCache *zr_card_cache;              /* the CFexpress card */

static uint64_t zr_cc_limit(ZRCardCache *c)
{
    const char *test = getenv("ZR_CARD_PRESSURE_FILE");         /* tests: 1, 2 or 4 as text */
    if (test) {
        g_autofree char *level = NULL;
        c->pressure = g_file_get_contents(test, &level, NULL, NULL) ? atoi(level) : 1;
    }
#ifdef __APPLE__
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (!test && now - c->pressure_ns > NANOSECONDS_PER_SECOND) {
        size_t n = sizeof(c->pressure);
        c->pressure_ns = now;
        if (sysctlbyname("kern.memorystatus_vm_pressure_level", &c->pressure, &n, NULL, 0)) {
            c->pressure = 1;
        }
    }
#endif
    return c->pressure >= 4 ? MIN(c->limit, 64 * MiB) : c->pressure >= 2 ? MIN(c->limit, MAX(c->limit / 4, 64 * MiB)) : c->limit;
}

static ZRCardChunk *zr_cc_find(GHashTable *t, int64_t index)
{
    return g_hash_table_lookup(t, &index);
}

static void zr_cc_free(ZRCardCache *c, ZRCardChunk *k)
{
    c->used -= ZR_CC_CHUNK;
    g_free(k->data);
    g_free(k);
}

static void zr_cc_wake(ZRCardCache *c)
{
    if (c->idle) {
        c->idle = false;
        aio_co_wake(c->writer);
    } else if (c->hurry || c->stopping || c->used > zr_cc_limit(c) / 2) {
        qemu_co_sleep_wake(&c->nap);
    }
}

/* Take the oldest chunk and its neighbours and write them. Called with c->io held. */
static int coroutine_fn GRAPH_RDLOCK zr_cc_write_run(ZRCardCache *c)
{
    ZRCardChunk *k = QTAILQ_FIRST(&c->order), *run[ZR_CC_RUN];
    int64_t first, last;
    int n = 0, ret = 0;

    if (!k) {
        return 0;
    }
    first = last = k->index;
    while (last - first + 1 < ZR_CC_RUN && zr_cc_find(c->dirty, last + 1)) {
        last++;
    }
    while (last - first + 1 < ZR_CC_RUN && zr_cc_find(c->dirty, first - 1)) {
        first--;
    }
    for (int64_t i = first; i <= last; i++) {
        k = run[n++] = zr_cc_find(c->dirty, i);
        QTAILQ_REMOVE(&c->order, k, next);
        g_hash_table_remove(c->dirty, &k->index);
        g_hash_table_insert(c->writing, &k->index, k);
    }
    for (unsigned at = 0, end = n * ZR_CC_SECTORS; at < end && ret >= 0;) {
        QEMUIOVector q;
        unsigned from;
        while (at < end && !test_bit(at % ZR_CC_SECTORS, run[at / ZR_CC_SECTORS]->dirty)) {
            at++;
        }
        from = at;
        if (at == end) {
            break;
        }
        qemu_iovec_init(&q, n);
        while (at < end && test_bit(at % ZR_CC_SECTORS, run[at / ZR_CC_SECTORS]->dirty)) {
            unsigned s = at % ZR_CC_SECTORS;
            unsigned e = find_next_zero_bit(run[at / ZR_CC_SECTORS]->dirty, ZR_CC_SECTORS, s);
            qemu_iovec_add(&q, run[at / ZR_CC_SECTORS]->data + s * 512, (e - s) * 512);
            at += e - s;
        }
        c->write_ns = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        ret = bdrv_co_pwritev(c->bs->file, first * ZR_CC_CHUNK + (int64_t)from * 512, q.size, &q, 0);
        c->write_ns = 0;
        c->host_writes++;
        c->host_bytes += ret < 0 ? 0 : q.size;
        qemu_iovec_destroy(&q);
    }
    for (int i = 0; i < n; i++) {
        k = run[i];
        g_hash_table_remove(c->writing, &k->index);
        if (ret < 0) {
            ZRCardChunk *newer = zr_cc_find(c->dirty, k->index);
            if (!newer) {
                g_hash_table_insert(c->dirty, &k->index, k);
                QTAILQ_INSERT_TAIL(&c->order, k, next);
                continue;
            }
            for (unsigned s = 0; s < ZR_CC_SECTORS; s++) {
                if (test_bit(s, k->dirty) && !test_and_set_bit(s, newer->dirty)) {
                    memcpy(newer->data + s * 512, k->data + s * 512, 512);
                }
            }
        }
        zr_cc_free(c, k);
    }
    c->generation++;
    if (ret < 0 && !c->error) {
        error_report("card image: host write failed: %s, %" PRIu64 " KiB kept in RAM", strerror(-ret), c->used / KiB);
    }
    c->error = MIN(ret, 0);
    qemu_co_queue_restart_all(&c->space);
    return c->error;
}

static int zr_cc_mark(void *opaque)
{
    int fd = open(opaque, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return -errno;
    }
    dprintf(fd, "%d\n", (int)getpid());         /* the server waits for this process, or reports the loss */
    return close(fd);
}

static int zr_cc_unmark(void *opaque)
{
    return unlink(opaque);
}

/* A drain waits for the guest writes in flight. Those that wait for room need the writer. */
static bool zr_cc_resting(ZRCardCache *c)
{
    return c->quiesced && !c->waiting;
}

static void coroutine_fn zr_cc_writer(void *opaque)
{
    ZRCardCache *c = opaque;

    while (!c->stopping) {
        ZRCardChunk *k = QTAILQ_FIRST(&c->order);
        if (zr_cc_resting(c) || !k) {
            c->idle = true;
            qemu_coroutine_yield();
            continue;
        }
        if (!c->marked) {                       /* before the data rests: a kill in that time loses it too */
            c->marked = true;
            bdrv_inc_in_flight(c->bs);
            thread_pool_submit_co(zr_cc_mark, c->marker);
            bdrv_dec_in_flight(c->bs);
            continue;
        }
        if (c->error) {
            qemu_co_sleep_ns_wakeable(&c->nap, QEMU_CLOCK_REALTIME, NANOSECONDS_PER_SECOND);
        } else if (!c->hurry && c->used <= zr_cc_limit(c) / 2) {
            int64_t rest = k->born_ns + ZR_CC_REST_NS - qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            if (rest > 0) {
                qemu_co_sleep_ns_wakeable(&c->nap, QEMU_CLOCK_REALTIME, rest);
            }
        }
        if (zr_cc_resting(c) || c->stopping) {
            continue;
        }
        bdrv_inc_in_flight(c->bs);              /* a drain waits for this step */
        WITH_QEMU_LOCK_GUARD(&c->io) {
            bdrv_graph_co_rdlock();
            zr_cc_write_run(c);
            bdrv_graph_co_rdunlock();
        }
        if (QTAILQ_EMPTY(&c->order)) {
            c->hurry = false;
            c->marked = false;
            thread_pool_submit_co(zr_cc_unmark, c->marker);
        }
        bdrv_dec_in_flight(c->bs);
    }
    c->writer = NULL;
    aio_wait_kick();
}

static int coroutine_fn GRAPH_RDLOCK
zr_cc_co_pwritev(BlockDriverState *bs, int64_t offset, int64_t bytes, QEMUIOVector *qiov,
                 size_t from, BdrvRequestFlags flags)
{
    ZRCardCache *c = bs->opaque;
    int64_t now;

    c->requests++;
    if (c->used && c->used + bytes > zr_cc_limit(c)) {
        c->full_waits++;
        c->waiting++;
        do {
            zr_cc_wake(c);
            qemu_co_queue_wait(&c->space, NULL);
        } while (c->used && !c->error && c->used + bytes > zr_cc_limit(c));
        c->waiting--;
    }
    if (c->error) {
        c->requests--;
        return c->error;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    c->guest_bytes += bytes;
    while (bytes) {
        int64_t index = offset / ZR_CC_CHUNK;
        unsigned at = offset % ZR_CC_CHUNK, n = MIN(bytes, ZR_CC_CHUNK - at);
        ZRCardChunk *k = zr_cc_find(c->dirty, index);
        if (!k) {
            k = g_new0(ZRCardChunk, 1);
            k->data = g_malloc(ZR_CC_CHUNK);
            k->index = index;
            k->born_ns = now;
            g_hash_table_insert(c->dirty, &k->index, k);
            QTAILQ_INSERT_TAIL(&c->order, k, next);
            c->used += ZR_CC_CHUNK;
            c->peak = MAX(c->peak, c->used);
        }
        qemu_iovec_to_buf(qiov, from, k->data + at, n);
        bitmap_set(k->dirty, at / 512, n / 512);
        offset += n;
        from += n;
        bytes -= n;
    }
    c->requests--;
    zr_cc_wake(c);
    return 0;
}

/* Copy what RAM holds of one range. Returns the bytes that are newer than the image. */
static int64_t zr_cc_overlay(ZRCardCache *c, GHashTable *t, int64_t offset, int64_t bytes,
                             QEMUIOVector *qiov, size_t from, bool *any)
{
    int64_t have = 0;
    while (bytes) {
        unsigned at = offset % ZR_CC_CHUNK, n = MIN(bytes, ZR_CC_CHUNK - at);
        ZRCardChunk *k = zr_cc_find(t, offset / ZR_CC_CHUNK);
        if (k) {
            unsigned s = at / 512, end = (at + n) / 512;
            *any = true;
            while ((s = find_next_bit(k->dirty, end, s)) < end) {
                unsigned e = find_next_zero_bit(k->dirty, end, s);
                qemu_iovec_from_buf(qiov, from + s * 512 - at, k->data + s * 512, (e - s) * 512);
                have += (e - s) * 512;
                s = e;
            }
        }
        offset += n;
        from += n;
        bytes -= n;
    }
    return have;
}

static int coroutine_fn GRAPH_RDLOCK
zr_cc_co_preadv(BlockDriverState *bs, int64_t offset, int64_t bytes, QEMUIOVector *qiov,
                size_t from, BdrvRequestFlags flags)
{
    ZRCardCache *c = bs->opaque;
    uint64_t generation;
    bool any = false;
    int ret = 0;

    c->requests++;
    zr_cc_overlay(c, c->writing, offset, bytes, qiov, from, &any);      /* sets any: it may be done before the read is */
    if (zr_cc_overlay(c, c->dirty, offset, bytes, qiov, from, &any) < bytes) {
        do {
            /* A chunk that reaches the image during this read may be missing in both: read again. */
            generation = c->generation;
            ret = bdrv_co_preadv_part(bs->file, offset, bytes, qiov, from, 0);
        } while (ret >= 0 && any && generation != c->generation);
        if (ret >= 0) {
            zr_cc_overlay(c, c->writing, offset, bytes, qiov, from, &any);
            zr_cc_overlay(c, c->dirty, offset, bytes, qiov, from, &any);
        }
    }
    c->requests--;
    return MIN(ret, 0);
}

/* Zeroes and discards go to the image. What RAM holds of the range is void. */
static int coroutine_fn GRAPH_RDLOCK
zr_cc_drop_range(BlockDriverState *bs, int64_t offset, int64_t bytes, bool zero, BdrvRequestFlags flags)
{
    ZRCardCache *c = bs->opaque;
    int ret;

    c->requests++;
    qemu_co_mutex_lock(&c->io);
    for (int64_t at = offset, end = offset + bytes; at < end;) {
        unsigned o = at % ZR_CC_CHUNK, n = MIN(end - at, ZR_CC_CHUNK - o);
        ZRCardChunk *k = zr_cc_find(c->dirty, at / ZR_CC_CHUNK);
        if (k) {
            bitmap_clear(k->dirty, o / 512, n / 512);
            if (bitmap_empty(k->dirty, ZR_CC_SECTORS)) {
                g_hash_table_remove(c->dirty, &k->index);
                QTAILQ_REMOVE(&c->order, k, next);
                zr_cc_free(c, k);
            }
        }
        at += n;
    }
    ret = zero ? bdrv_co_pwrite_zeroes(bs->file, offset, bytes, flags) : bdrv_co_pdiscard(bs->file, offset, bytes);
    c->generation++;
    qemu_co_mutex_unlock(&c->io);
    qemu_co_queue_restart_all(&c->space);
    c->requests--;
    return ret;
}

static int coroutine_fn GRAPH_RDLOCK
zr_cc_co_pwrite_zeroes(BlockDriverState *bs, int64_t offset, int64_t bytes, BdrvRequestFlags flags)
{
    return zr_cc_drop_range(bs, offset, bytes, true, flags);
}

static int coroutine_fn GRAPH_RDLOCK zr_cc_co_pdiscard(BlockDriverState *bs, int64_t offset, int64_t bytes)
{
    return zr_cc_drop_range(bs, offset, bytes, false, 0);
}

static int coroutine_fn GRAPH_RDLOCK zr_cc_co_flush(BlockDriverState *bs)
{
    ZRCardCache *c = bs->opaque;
    int ret = 0;

    if (runstate_is_running() && !c->through) {
        return 0;                               /* the guest: its data is in order in RAM */
    }
    if (!QTAILQ_EMPTY(&c->order) && !c->marked) {
        c->marked = true;
        zr_cc_mark(c->marker);
    }
    qemu_co_mutex_lock(&c->io);
    while (!QTAILQ_EMPTY(&c->order) && ret >= 0) {
        ret = zr_cc_write_run(c);
    }
    qemu_co_mutex_unlock(&c->io);
    if (ret >= 0 && c->marked) {
        c->marked = false;
        unlink(c->marker);
    }
    return ret < 0 ? ret : bdrv_co_flush(bs->file->bs);
}

static int64_t coroutine_fn GRAPH_RDLOCK zr_cc_co_getlength(BlockDriverState *bs)
{
    return bdrv_co_getlength(bs->file->bs);
}

static void zr_cc_refresh_limits(BlockDriverState *bs, Error **errp)
{
    bs->bl.request_alignment = 512;
}

static void zr_cc_drain_begin(BlockDriverState *bs)
{
    ZRCardCache *c = bs->opaque;
    c->quiesced++;
}

static void zr_cc_drain_end(BlockDriverState *bs)
{
    ZRCardCache *c = bs->opaque;
    if (!--c->quiesced) {
        zr_cc_wake(c);
    }
}

static QemuOptsList zr_cc_opts = {
    .name = "zr-card-cache",
    .head = QTAILQ_HEAD_INITIALIZER(zr_cc_opts.head),
    .desc = {
        { .name = "limit-mb", .type = QEMU_OPT_NUMBER, .help = "unwritten data in RAM, MiB" },
        { }
    },
};

static int zr_cc_open(BlockDriverState *bs, QDict *options, int flags, Error **errp)
{
    ZRCardCache *c = bs->opaque;
    QemuOpts *opts = qemu_opts_create(&zr_cc_opts, NULL, 0, &error_abort);
    int ret;

    if (!qemu_opts_absorb_qdict(opts, options, errp)) {
        qemu_opts_del(opts);
        return -EINVAL;
    }
    c->limit = MAX(qemu_opt_get_number(opts, "limit-mb", 1024), 64) * MiB;
    qemu_opts_del(opts);
    ret = bdrv_open_file_child(NULL, options, "file", bs, errp);
    if (ret < 0) {
        return ret;
    }
    GRAPH_RDLOCK_GUARD_MAINLOOP();
    bs->supported_zero_flags = (BDRV_REQ_MAY_UNMAP | BDRV_REQ_NO_FALLBACK) & bs->file->bs->supported_zero_flags;
    c->bs = bs;
    c->marker = g_strdup_printf("%s.unwritten", bs->file->bs->filename);
    c->pressure = 1;
    c->dirty = g_hash_table_new(g_int64_hash, g_int64_equal);
    c->writing = g_hash_table_new(g_int64_hash, g_int64_equal);
    QTAILQ_INIT(&c->order);
    qemu_co_mutex_init(&c->io);
    qemu_co_queue_init(&c->space);
    unlink(c->marker);                          /* of a killed run: the server has reported it */
    zr_card_cache = c;
    c->writer = qemu_coroutine_create(zr_cc_writer, c);
    qemu_coroutine_enter(c->writer);
    return 0;
}

static void zr_cc_close(BlockDriverState *bs)
{
    ZRCardCache *c = bs->opaque;

    c->through = true;
    if (bdrv_flush(bs) < 0 && c->used) {
        error_report("card image: LOST %" PRIu64 " KiB, the host disk did not take them", c->used / KiB);
    }
    c->stopping = true;
    zr_cc_wake(c);
    AIO_WAIT_WHILE_UNLOCKED(NULL, c->writer);
    if (zr_card_cache == c) {
        zr_card_cache = NULL;
    }
    g_hash_table_destroy(c->dirty);
    g_hash_table_destroy(c->writing);
    g_free(c->marker);
}

/* A saved machine state takes the image over: only when nothing is left in RAM. */
static int GRAPH_RDLOCK zr_cc_inactivate(BlockDriverState *bs)
{
    ZRCardCache *c = bs->opaque;
    return c->used ? -EBUSY : 0;
}

/* The layer still writes when its last user has gone (card removed, QEMU ends). */
static void zr_cc_child_perm(BlockDriverState *bs, BdrvChild *child, BdrvChildRole role, BlockReopenQueue *queue,
                             uint64_t perm, uint64_t shared, uint64_t *nperm, uint64_t *nshared)
{
    bdrv_default_perms(bs, child, role, queue, perm, shared, nperm, nshared);
    if ((bs->open_flags & BDRV_O_RDWR) && !(bs->open_flags & BDRV_O_INACTIVE)) {
        *nperm |= BLK_PERM_WRITE;
    }
}

static BlockDriver zr_card_cache_driver = {
    .format_name = "zr-card-cache",
    .instance_size = sizeof(ZRCardCache),
    .bdrv_open = zr_cc_open,
    .bdrv_close = zr_cc_close,
    .bdrv_inactivate = zr_cc_inactivate,
    .bdrv_child_perm = zr_cc_child_perm,
    .bdrv_co_getlength = zr_cc_co_getlength,
    .bdrv_refresh_limits = zr_cc_refresh_limits,
    .bdrv_co_preadv_part = zr_cc_co_preadv,
    .bdrv_co_pwritev_part = zr_cc_co_pwritev,
    .bdrv_co_pwrite_zeroes = zr_cc_co_pwrite_zeroes,
    .bdrv_co_pdiscard = zr_cc_co_pdiscard,
    .bdrv_co_flush = zr_cc_co_flush,
    .bdrv_drain_begin = zr_cc_drain_begin,
    .bdrv_drain_end = zr_cc_drain_end,
    .is_filter = true,
};

static void zr_card_cache_register(void)
{
    bdrv_register(&zr_card_cache_driver);
}
block_init(zr_card_cache_register);

static char *get_zr_card_cache_state(Object *obj, Error **errp)
{
    ZRCardCache *c = zr_card_cache;
    if (!c) {
        return g_strdup("{\"enabled\":false,\"unwritten\":0}");
    }
    return g_strdup_printf("{\"enabled\":true,\"unwritten\":%" PRIu64 ",\"peak\":%" PRIu64 ",\"limit\":%" PRIu64
                           ",\"limit_now\":%" PRIu64 ",\"pressure\":%d,\"full_waits\":%" PRIu64 ",\"guest_bytes\":%" PRIu64
                           ",\"host_bytes\":%" PRIu64 ",\"host_writes\":%" PRIu64 ",\"error\":%d,\"writing_ms\":%" PRId64 "}",
                           c->used, c->peak, c->limit, zr_cc_limit(c), c->pressure, c->full_waits, c->guest_bytes,
                           c->host_bytes, c->host_writes, -c->error,
                           c->write_ns ? (qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - c->write_ns) / SCALE_MS : 0);
}

static bool get_zr_card_cache_sync(Object *obj, Error **errp)
{
    return zr_card_cache && zr_card_cache->hurry;
}

static void set_zr_card_cache_sync(Object *obj, bool value, Error **errp)
{
    ZRCardCache *c = zr_card_cache;
    if (c && value && c->used) {
        c->hurry = true;
        zr_cc_wake(c);
    }
}

#endif
