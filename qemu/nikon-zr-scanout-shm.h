/* Publishes LCD frames through shared memory that the frontend created.
 *
 * ZR_SCANOUT_SHM=<memory fd>,<pipe fd> names two inherited descriptors. The
 * memory is already unlinked, so nothing is left behind however either process
 * ends. Three slots hold packed RGB; each has a sequence lock and the producer
 * never touches the newest one, so a reader normally copies it undisturbed and
 * can detect the rare case that it did not. A byte in the pipe wakes the reader
 * and its end-of-file says that QEMU is gone. Nothing here waits: a full pipe
 * means that a wake-up is already pending. Layout: zrui/scanout_shm.py. */
#ifndef NIKON_ZR_SCANOUT_SHM_H
#define NIKON_ZR_SCANOUT_SHM_H

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define ZR_SCANOUT_SHM_MAGIC 0x314d4353525aULL     /* "ZRSCM1" */
#define ZR_SCANOUT_SHM_SLOTS 3u
#define ZR_SCANOUT_SHM_DATA 16384u                 /* offset of slot 0 */

typedef struct ZrScanoutSlot {
    _Atomic uint64_t lock;             /* odd while the producer writes */
    uint64_t changed;                  /* number of this picture, from 1 */
    uint32_t width, height;
    uint64_t composed;                 /* composition that changed this slot */
    uint8_t pad[32];
} ZrScanoutSlot;

typedef struct ZrScanoutHeader {
    _Atomic uint64_t magic;            /* set last, the producer is attached */
    uint64_t slot_bytes;
    uint8_t pad0[48];
    _Atomic uint64_t composed;         /* every frame, also unchanged ones */
    _Atomic uint64_t latest;           /* changed * 4 + slot, 0 = none yet */
    uint8_t pad1[48];
    ZrScanoutSlot slot[ZR_SCANOUT_SHM_SLOTS];
} ZrScanoutHeader;

_Static_assert(sizeof(ZrScanoutSlot) == 64 && sizeof(ZrScanoutHeader) == 320, "shared layout");

typedef struct ZrScanoutShm {
    ZrScanoutHeader *h;
    size_t bytes, slot_bytes;
    int wake_fd;
    unsigned fill, last;               /* slot being filled, newest slot */
    uint64_t changed;
    /* Private to this producer, not part of the shared memory ABI. Bit i
     * means slot i already has the latest bytes of this row. */
    uint8_t current[8192];
    bool rows_valid;
    uint64_t rows_packed, rows_reused, rows_copied;
} ZrScanoutShm;

static ZrScanoutShm *zr_scanout_shm_new(const char *spec)
{
    int mem, wake;
    char end;
    struct stat st;
    if (!spec || sscanf(spec, "%d,%d%c", &mem, &wake, &end) != 2 || fstat(mem, &st) != 0 ||
        st.st_size <= (off_t)ZR_SCANOUT_SHM_DATA) {
        return NULL;
    }
    ZrScanoutShm *m = calloc(1, sizeof(*m));
    if (!m) { return NULL; }
    m->bytes = (size_t)st.st_size;
    m->slot_bytes = (m->bytes - ZR_SCANOUT_SHM_DATA) / ZR_SCANOUT_SHM_SLOTS & ~(size_t)4095;
    m->wake_fd = wake;
    void *p = mmap(NULL, m->bytes, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0);
    int flags = fcntl(wake, F_GETFL);
    if (p == MAP_FAILED || !m->slot_bytes || flags < 0 ||
        fcntl(wake, F_SETFL, flags | O_NONBLOCK) < 0) {
        if (p != MAP_FAILED) { munmap(p, m->bytes); }
        free(m);
        return NULL;
    }
    /* Helper processes must not keep the pipe open after QEMU has ended. */
    fcntl(wake, F_SETFD, FD_CLOEXEC);
    close(mem);
    m->h = p;
    m->h->slot_bytes = m->slot_bytes;
    atomic_store_explicit(&m->h->magic, ZR_SCANOUT_SHM_MAGIC, memory_order_release);
    return m;
}

static uint8_t *zr_scanout_shm_data(ZrScanoutShm *m, unsigned slot)
{
    return (uint8_t *)m->h + ZR_SCANOUT_SHM_DATA + slot * m->slot_bytes;
}

/* Slot for the caller to pack width x height RGB into, then submit. NULL when it does not fit. */
static uint8_t *zr_scanout_shm_begin(ZrScanoutShm *m, unsigned width, unsigned height)
{
    if (!width || !height || (uint64_t)width * height > m->slot_bytes / 3u) {
        m->rows_valid = false;
        return NULL;
    }
    m->fill = (m->last + 1u) % ZR_SCANOUT_SHM_SLOTS;
    ZrScanoutSlot *s = &m->h->slot[m->fill];
    uint64_t lock = atomic_load_explicit(&s->lock, memory_order_relaxed);
    atomic_store_explicit(&s->lock, lock | 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    s->width = width;
    s->height = height;
    return zr_scanout_shm_data(m, m->fill);
}

static void zr_scanout_shm_publish(ZrScanoutShm *m, bool same)
{
    ZrScanoutSlot *s = &m->h->slot[m->fill];
    if (!same) {
        s->changed = ++m->changed;
        /* A reader can see latest before the channel counter advances.
         * Carry this frame's count inside the same sequence lock. */
        s->composed = atomic_load_explicit(&m->h->composed, memory_order_relaxed) + 1;
    }
    atomic_store_explicit(&s->lock, atomic_load_explicit(&s->lock, memory_order_relaxed) + 1u,
                          memory_order_release);
    if (!same) {
        m->last = m->fill;
        atomic_store_explicit(&m->h->latest, m->changed * 4u + m->last, memory_order_release);
    }
    /* After the picture: a reader that sees this count also sees its picture. */
    atomic_fetch_add_explicit(&m->h->composed, 1, memory_order_release);
    ssize_t n;
    do { n = write(m->wake_fd, "", 1); } while (n < 0 && errno == EINTR);
}

static void zr_scanout_shm_submit(ZrScanoutShm *m)
{
    ZrScanoutSlot *s = &m->h->slot[m->fill], *old = &m->h->slot[m->last];
    bool same = m->changed && s->width == old->width && s->height == old->height &&
        !memcmp(zr_scanout_shm_data(m, m->fill), zr_scanout_shm_data(m, m->last),
                (size_t)s->width * s->height * 3u);
    m->rows_valid = false;
    m->rows_packed += s->height;
    zr_scanout_shm_publish(m, same);
}

static inline void zr_scanout_rgb_row(uint8_t *restrict out, const uint32_t *restrict row,
                                      unsigned width)
{
    for (unsigned x = 0; x < width; x++) {
        uint32_t px = row[x];
        out[3 * x] = (uint8_t)(px >> 16);
        out[3 * x + 1] = (uint8_t)(px >> 8);
        out[3 * x + 2] = (uint8_t)px;
    }
}

/* dirty covers all composition inputs plus both the current and previous
 * overlay spans. Only skip conversion if the final row is guaranteed equal.
 * The old slot is read-only until the full replacement is published. */
static inline bool zr_scanout_shm_xrgb(ZrScanoutShm *m, const uint8_t *surface, size_t stride,
                                       unsigned width, unsigned height, const uint8_t *dirty)
{
    uint8_t *dst = zr_scanout_shm_begin(m, width, height);
    if (!dst) { return false; }
    size_t bytes = (size_t)width * 3;
    ZrScanoutSlot *old = &m->h->slot[m->last];
    bool cacheable = dirty && height <= sizeof(m->current);
    uint8_t bit = 1u << m->fill;
    if (!cacheable || !m->rows_valid || width != old->width || height != old->height) {
        for (unsigned y = 0; y < height; y++) {
            zr_scanout_rgb_row(dst + y * bytes, (const uint32_t *)(surface + y * stride), width);
        }
        zr_scanout_shm_submit(m);
        if (cacheable) {
            memset(m->current, 1u << m->last, height);
            m->rows_valid = true;
        }
        return true;
    }
    const uint8_t *prev = zr_scanout_shm_data(m, m->last);
    bool same = true;
    for (unsigned y = 0; y < height; y++) {
        uint8_t *out = dst + y * bytes;
        if (dirty[y]) {
            zr_scanout_rgb_row(out, (const uint32_t *)(surface + y * stride), width);
            m->rows_packed++;
            if (!same || memcmp(out, prev + y * bytes, bytes)) {
                same = false;
                m->current[y] = bit;
            } else {
                m->current[y] |= bit;
            }
        } else if (m->current[y] & bit) {
            m->rows_reused++;
        } else {
            memcpy(out, prev + y * bytes, bytes);
            m->current[y] |= bit;
            m->rows_copied++;
        }
    }
    zr_scanout_shm_publish(m, same);
    return true;
}

static void zr_scanout_shm_free(ZrScanoutShm *m)
{
    if (!m) { return; }
    close(m->wake_fd);
    munmap(m->h, m->bytes);
    free(m);
}
#endif
