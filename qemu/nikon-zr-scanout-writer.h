/* Publishes LCD frames as a binary PPM file from a thread of its own.
 *
 * The scanout tick runs on the vCPU thread under the global lock. Opening,
 * closing and renaming a 3 MB file there stopped the guest: on a busy external
 * disk more than 80 % of the wall time went into those calls. The tick now
 * only packs the pixels; the newest frame wins when the disk is slower than
 * the guest. Host side only, the guest sees no difference. */
#ifndef NIKON_ZR_SCANOUT_WRITER_H
#define NIKON_ZR_SCANOUT_WRITER_H

#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct ZrScanoutWriter {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    char *path, *tmp;
    uint8_t *fill, *next, *out;           /* tick only | waiting | writer only */
    size_t fill_cap, next_cap, out_cap;
    unsigned fill_w, fill_h, next_w, next_h;
    bool pending, stop;
    uint64_t submitted, written, replaced, errors;
} ZrScanoutWriter;

static bool zr_scanout_write_file(ZrScanoutWriter *w, unsigned width, unsigned height)
{
    FILE *f = fopen(w->tmp, "wb");
    if (!f) { return false; }
    size_t n = (size_t)width * height * 3u;
    bool ok = fprintf(f, "P6\n%u %u\n255\n", width, height) > 0;
    ok = fwrite(w->out, 1, n, f) == n && ok;
    ok = fclose(f) == 0 && ok;
    return ok && rename(w->tmp, w->path) == 0;
}

static void *zr_scanout_writer_thread(void *opaque)
{
    ZrScanoutWriter *w = opaque;
    pthread_mutex_lock(&w->lock);
    for (;;) {
        while (!w->pending && !w->stop) { pthread_cond_wait(&w->wake, &w->lock); }
        if (!w->pending) { break; }       /* stop only after the last frame */
        uint8_t *buf = w->out; w->out = w->next; w->next = buf;
        size_t cap = w->out_cap; w->out_cap = w->next_cap; w->next_cap = cap;
        unsigned width = w->next_w, height = w->next_h;
        w->pending = false;
        pthread_mutex_unlock(&w->lock);
        bool ok = zr_scanout_write_file(w, width, height);
        pthread_mutex_lock(&w->lock);
        if (ok) { w->written++; } else { w->errors++; }
    }
    pthread_mutex_unlock(&w->lock);
    return NULL;
}

static ZrScanoutWriter *zr_scanout_writer_new(const char *path)
{
    ZrScanoutWriter *w = calloc(1, sizeof(*w));
    if (!w) { return NULL; }
    size_t n = strlen(path);
    w->path = malloc(n + 1);
    w->tmp = malloc(n + 5);
    if (w->path && w->tmp) {
        memcpy(w->path, path, n + 1);
        memcpy(w->tmp, path, n);
        memcpy(w->tmp + n, ".tmp", 5);
        pthread_mutex_init(&w->lock, NULL);
        pthread_cond_init(&w->wake, NULL);
        /* QEMU handles its signals on threads of its own choice. */
        sigset_t all, old;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &old);
        int failed = pthread_create(&w->thread, NULL, zr_scanout_writer_thread, w);
        pthread_sigmask(SIG_SETMASK, &old, NULL);
        if (!failed) { return w; }
    }
    free(w->path); free(w->tmp); free(w);
    return NULL;
}

/* Buffer for the caller to pack width x height RGB into, then submit. */
static uint8_t *zr_scanout_writer_begin(ZrScanoutWriter *w, unsigned width, unsigned height)
{
    size_t n = (size_t)width * height * 3u;
    if (n > w->fill_cap) {
        uint8_t *p = realloc(w->fill, n);
        if (!p) { return NULL; }
        w->fill = p; w->fill_cap = n;
    }
    w->fill_w = width; w->fill_h = height;
    return w->fill;
}

static void zr_scanout_writer_submit(ZrScanoutWriter *w)
{
    pthread_mutex_lock(&w->lock);
    uint8_t *buf = w->next; w->next = w->fill; w->fill = buf;
    size_t cap = w->next_cap; w->next_cap = w->fill_cap; w->fill_cap = cap;
    w->next_w = w->fill_w; w->next_h = w->fill_h;
    w->replaced += w->pending;
    w->pending = true;
    w->submitted++;
    pthread_cond_signal(&w->wake);
    pthread_mutex_unlock(&w->lock);
}

static void zr_scanout_writer_free(ZrScanoutWriter *w)
{
    if (!w) { return; }
    pthread_mutex_lock(&w->lock);
    w->stop = true;
    pthread_cond_signal(&w->wake);
    pthread_mutex_unlock(&w->lock);
    pthread_join(w->thread, NULL);
    pthread_mutex_destroy(&w->lock);
    pthread_cond_destroy(&w->wake);
    free(w->fill); free(w->next); free(w->out); free(w->path); free(w->tmp); free(w);
}
#endif
