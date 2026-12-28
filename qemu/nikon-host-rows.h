/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Independent rows of one model step on several host threads.
 *
 * The caller (the vCPU thread, inside one device callback) works too and returns
 * only when every row is done, so the guest sees one step with the same bytes at
 * the same guest time as with a plain loop. The work may read and write only the
 * buffers in its argument: no machine state, no guest memory, no QEMU calls.
 *
 * The caller waits for rows, not for helpers: on a busy host a helper that never
 * got a core finds nothing left to do and only drops its reference. Between two
 * steps, in pause, during a snapshot and at power off there is no row to work on:
 * all of them happen outside a device callback, and the helpers sleep.
 *
 * ZR_HOST_ROWS=0..3 sets the number of helpers (default 3, 0: plain loop).
 */
#ifndef NIKON_HOST_ROWS_H
#define NIKON_HOST_ROWS_H

#include <glib.h>
#include <stdlib.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

#define NIKON_HOST_ROWS_HELPERS 3

typedef void NikonRowsFn(void *arg, unsigned begin, unsigned end);

typedef struct NikonRowsJob {
    NikonRowsFn *fn;
    void *arg;
    unsigned rows, step;
    int next, refs;             /* atomic */
#ifdef __APPLE__
    qos_class_t qos;            /* of the caller: a helper must not be scheduled worse */
#endif
    unsigned done;              /* lock */
    GMutex lock;
    GCond finished;
} NikonRowsJob;

static void nikon_rows_unref(NikonRowsJob *job)
{
    if (!g_atomic_int_dec_and_test(&job->refs)) { return; }
    g_mutex_clear(&job->lock);
    g_cond_clear(&job->finished);
    g_free(job);
}

static void nikon_rows_work(NikonRowsJob *job)
{
    unsigned done = 0;
    for (;;) {
        unsigned begin = (unsigned)g_atomic_int_add(&job->next, 1) * job->step;
        if (begin >= job->rows) { break; }
        unsigned end = MIN(job->rows, begin + job->step);
        job->fn(job->arg, begin, end);
        done += end - begin;
    }
    if (!done) { return; }
    g_mutex_lock(&job->lock);
    job->done += done;
    if (job->done == job->rows) { g_cond_signal(&job->finished); }
    g_mutex_unlock(&job->lock);
}

static void nikon_rows_helper(gpointer data, gpointer G_GNUC_UNUSED pool_data)
{
#ifdef __APPLE__
    qos_class_t qos = ((NikonRowsJob *)data)->qos;
    if (qos != QOS_CLASS_UNSPECIFIED && qos != qos_class_self()) { pthread_set_qos_class_self_np(qos, 0); }
#endif
    nikon_rows_work(data);
    nikon_rows_unref(data);
}

/* fn covers [0, rows) in pieces of step rows, each piece in one call. */
static void nikon_rows_run(NikonRowsFn *fn, void *arg, unsigned rows, unsigned step)
{
    static GThreadPool *pool;
    static int limit;
    static gsize ready;
    if (!rows) { return; }
    if (rows <= step) { fn(arg, 0, rows); return; }
    if (g_once_init_enter(&ready)) {
        const char *v = g_getenv("ZR_HOST_ROWS");
        limit = v && *v ? CLAMP(atoi(v), 0, NIKON_HOST_ROWS_HELPERS) : NIKON_HOST_ROWS_HELPERS;
        pool = g_thread_pool_new(nikon_rows_helper, NULL, NIKON_HOST_ROWS_HELPERS, FALSE, NULL);
        g_once_init_leave(&ready, 1);
    }
    if (!limit) {
        for (unsigned y = 0; y < rows; y += step) { fn(arg, y, MIN(rows, y + step)); }
        return;
    }
    unsigned helpers = MIN((rows - 1) / step, (unsigned)limit);
    NikonRowsJob *job = g_new0(NikonRowsJob, 1);
    job->fn = fn; job->arg = arg; job->rows = rows; job->step = step;
    job->refs = 1 + helpers;
#ifdef __APPLE__
    job->qos = qos_class_self();
#endif
    g_mutex_init(&job->lock);
    g_cond_init(&job->finished);
    for (unsigned i = 0; i < helpers; i++) { g_thread_pool_push(pool, job, NULL); }
    nikon_rows_work(job);
    g_mutex_lock(&job->lock);
    while (job->done != job->rows) { g_cond_wait(&job->finished, &job->lock); }
    g_mutex_unlock(&job->lock);
    nikon_rows_unref(job);
}
#endif
