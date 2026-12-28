/* SPDX-License-Identifier: GPL-2.0-or-later
 * One small pool of helper threads for the RAW codec. The caller works too and returns when every
 * part is done, so a frame costs the same guest time as before and gives the same bytes; only the
 * host needs less time. ZR_HE_THREADS=1 runs everything in the caller. */
#ifndef WONDERLANTERN_HE_PARALLEL_H
#define WONDERLANTERN_HE_PARALLEL_H
#include <atomic>
#include <condition_variable>
#include <deque>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif

namespace wl_he {
/* The caller waits for the parts, not for the helpers: one that never got a core on a busy host finds
 * nothing left and only drops its reference. */
class Pool {
    struct Job {
        const std::function<void(size_t)> *work;    /* valid until every part is done */
        size_t parts, finished = 0;
        std::atomic<size_t> next{0};
#ifdef __APPLE__
        qos_class_t qos = qos_class_self();         /* a helper must not be scheduled worse than the caller */
#endif
        std::mutex lock;
        std::condition_variable all;
        std::exception_ptr error;
    };
    std::mutex gate;
    std::condition_variable wake;
    std::deque<std::shared_ptr<Job>> waiting;
    size_t helpers = 0;

    static void take(Job &job) {
        size_t mine = 0;
        std::exception_ptr error;
        for (size_t i; (i = job.next.fetch_add(1)) < job.parts; mine++) {
            if (error) continue;
            try { (*job.work)(i); } catch (...) { error = std::current_exception(); }
        }
        if (!mine) return;
        std::lock_guard<std::mutex> lock(job.lock);
        if (error && !job.error) job.error = error;
        if ((job.finished += mine) == job.parts) job.all.notify_all();
    }
    void helper() {
        for (;;) {
            std::shared_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(gate);
                wake.wait(lock, [&] { return !waiting.empty(); });
                job = std::move(waiting.front());
                waiting.pop_front();
            }
#ifdef __APPLE__
            if (job->qos != QOS_CLASS_UNSPECIFIED && job->qos != qos_class_self()) pthread_set_qos_class_self_np(job->qos, 0);
#endif
            take(*job);
        }
    }
    static unsigned wanted() {
        if (const char *text = std::getenv("ZR_HE_THREADS")) {
            int n = std::atoi(text);
            if (n >= 1 && n <= 32) return n;
        }
        unsigned n = std::thread::hardware_concurrency() / 2;
        return n < 1 ? 1 : n > 8 ? 8 : n;
    }
public:
    Pool() {
        for (unsigned n = wanted(); n > 1; n--) {
            try { std::thread([this] { helper(); }).detach(); helpers++; } catch (...) { break; }
        }
    }
    /* f(0) .. f(n-1) in any order. The first exception is thrown again here. */
    void run(size_t n, const std::function<void(size_t)> &f) {
        if (!helpers || n < 2) { for (size_t i = 0; i < n; i++) f(i); return; }
        auto job = std::make_shared<Job>();
        job->work = &f;
        job->parts = n;
        size_t ask = n - 1 < helpers ? n - 1 : helpers;
        {
            std::lock_guard<std::mutex> lock(gate);
            for (size_t i = 0; i < ask; i++) waiting.push_back(job);
        }
        if (ask == helpers) wake.notify_all(); else while (ask--) wake.notify_one();
        take(*job);
        std::unique_lock<std::mutex> lock(job->lock);
        job->all.wait(lock, [&] { return job->finished == job->parts; });
        if (job->error) std::rethrow_exception(job->error);
    }
};
/* Never destroyed: a helper may still sleep when the process ends. */
inline Pool &pool() { static Pool *p = new Pool; return *p; }
inline void parallel(size_t n, const std::function<void(size_t)> &f) { pool().run(n, f); }
/* rows [0,n) in blocks */
template <class F> void parallel_rows(size_t n, size_t block, F f) {
    parallel((n + block - 1) / block, [&](size_t i) { f(i * block, i * block + block < n ? i * block + block : n); });
}
}
#endif
