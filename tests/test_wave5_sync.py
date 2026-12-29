# SPDX-License-Identifier: GPL-2.0-or-later
"""Wave5 wait policy, host only. No QEMU binary or guest files required."""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]


class Wave5SyncTest(unittest.TestCase):
    @unittest.skipIf(sys.version_info < (3, 10), "zrui requires Python 3.10 or later")
    def test_machine_options(self):
        with patch.object(sys, "path", [str(ROOT / "zrui"), *sys.path]):
            import server

        for faithful in ("0", "1"):
            for override in (None, "0", "1"):
                env = {"ZRUI_TIMING_FAITHFUL": faithful, "ZRUI_SCENE": "fixture"}
                if override is not None:
                    env["ZRUI_WAVE5_SYNC"] = override
                with self.subTest(faithful=faithful, override=override), \
                        tempfile.TemporaryDirectory() as tmp, patch.dict(os.environ, env, clear=True):
                    record = Path(tmp) / "manifest.json"
                    record.write_text('{"command":["qemu","-M","nikon-z9-lab"]}')
                    with patch.object(server, "RUN_RECORD", record):
                        machine = server.ZRNativeMachine("qemu", Path(tmp), card_inserted=False)
                        argv = machine._build_argv(machine.runs_root)[0]
                    params = [p for arg in argv for p in arg.split(",")]
                    self.assertIn("encoder-source-backpressure-model=on", params)
                    sync = [p for p in params if p.startswith("wave5-sync-completion=")]
                    expected = {None: ["on"] if faithful == "1" else [], "0": ["off"], "1": ["on"]}
                    self.assertEqual(sync, ["wave5-sync-completion=" + mode for mode in expected[override]])

    def test_wait_policy(self):
        # The real setter, picture time, host wait and tick up to its re-arm branch.
        # The mocked encoder needs a number of host slices; the guest clock is counted.
        src = (ROOT / "qemu" / "nikon-z9-wave5.h").read_text()
        start = src.index("static void set_wave5_sync_completion(")
        setter = src[start:src.index("}", start) + 1]
        start = src.index("#define WL_W5_PICTURE_MIN_NS")
        wait = src[start:src.index("static void wave5_tick(void *opaque)\n{", start)]
        start = src.index("static void wave5_tick(void *opaque)\n{")
        tick = src[start:src.index("    WlWave5Instance *i=job->instance;", start)] + "    ended = true;\n}\n"
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "sync"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-x", "c", "-", "-o", exe],
                           input=FIXTURE + setter + "\n" + wait + tick + CASES, text=True, check=True)
            subprocess.run([exe], check=True)

    def test_failed_picture_ends_its_command(self):
        """The real failure branch and the real answer: an interrupt always comes, the next command is
        taken, GET_RESULT says why, once, and a stalled picture ends the same way."""
        src = (ROOT / "qemu" / "nikon-z9-wave5.h").read_text()
        start = src.index("static void wave5_complete(")
        complete = src[start:src.index("\n}\n", start) + 3]
        start = src.index("static void wave5_release_taken(")
        release = src[start:src.index("\n}\n", start) + 3]
        start = src.index("        /* An actual encoder error or overflow is a failed picture")
        branch = src[start:src.index("    }\n    wave5_job_free(job);", start)]
        start = src.index("            if (i->failure) {")
        query = src[start:src.index("            /* Read and write pointer.", start)]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "failure"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                            "-Wno-unused-variable", "-x", "c", "-", "-o", exe], text=True, check=True,
                           input=FAILURE_FIXTURE + complete + release +
                           "static void fail(WlWave5State *w,WlWave5Instance *i,WlWave5Job *job,bool resumed)\n{\n" + branch + "}\n" +
                           "static bool query(WlWave5State *w,WlWave5Instance *i)\n{\n"
                           "unsigned command=0x4000;uint32_t *r=w->regs;\n" + query + "return false;\n}\n" + FAILURE_CASES)
            log = subprocess.run([exe], check=True, capture_output=True, text=True).stderr
            self.assertEqual(log.count("wave5: encoder failure, picture lost:"), 3)


FAILURE_FIXTURE = r"""
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define G_N_ELEMENTS(a) (sizeof(a) / sizeof((a)[0]))
#define WL_W5_REG(a) ((a) / 4)
typedef struct { bool wave5_busy; uint64_t serial5_pcm_encoded_pictures; } NikonZ9State;
typedef struct { unsigned len; } GByteArray;
typedef struct {
    bool ring, result; unsigned width, height, bytes, source_index, failure; int recon_index;
    uint32_t complete_tick; uint64_t pictures, sources, encode_failures;
    struct { unsigned surface; } taken[8];
} WlWave5Instance;
typedef struct {
    bool valid, picture, flush; unsigned capacity, main_surface; uint64_t pts, output; GByteArray *encoded;
} WlWave5Job;
typedef struct {
    NikonZ9State *board; WlWave5Job *job; WlWave5Instance instance[2]; uint32_t regs[0x800];
    bool busy; unsigned pending, last_command; uint64_t commands, rejections;
} WlWave5State;
static unsigned released;
static void video_main_release(NikonZ9State *s, unsigned surface) { if (surface) { released |= 1u << surface; } }
static bool dma_ram_range(NikonZ9State *s, uint64_t at, uint64_t n) { return true; }
static uint32_t wave5_virtual_tick(void) { return 7; }
static void wave5_raise(WlWave5State *w, unsigned instance, unsigned reason) { assert(instance < 2); w->pending |= reason; }
"""

FAILURE_CASES = r"""
int main(void)
{
    static NikonZ9State board; static WlWave5State w; GByteArray encoded = {0};
    w.board = &board; WlWave5Instance *i = &w.instance[1];
    for (unsigned n = 0; n < 3; n++) { /* codec error, buffer too small, error after a full bitstream buffer */
        WlWave5Job job = { .valid = n == 1, .picture = true, .capacity = 100, .main_surface = 5 + n, .pts = n, .encoded = &encoded };
        encoded.len = n == 1 ? 200 : 0;
        i->taken[3].surface = 1; i->taken[4].surface = 2; released = 0; /* two pictures wait for the reordering */
        w.busy = board.wave5_busy = true; w.pending = 0;
        w.regs[WL_W5_REG(0x70)] = 1; w.regs[WL_W5_REG(0x110)] = 1; w.regs[WL_W5_REG(0x108)] = 0;
        fail(&w, i, &job, n == 2);
        assert(w.pending & 1u << 8); /* the interrupt that STOP waits for */
        assert(!board.wave5_busy && released == (6u | 1u << (5 + n)) && i->result && i->encode_failures == n + 1 && i->sources == n + 1);
        if (n < 2) { assert(!w.busy && !w.regs[WL_W5_REG(0x70)] && w.regs[WL_W5_REG(0x108)] == 1); }
        w.regs[WL_W5_REG(0x1dc)] = 1;
        assert(query(&w, i));
        assert(!w.regs[WL_W5_REG(0x1dc)] && w.regs[WL_W5_REG(0x1d8)] == (n == 1 ? 0x10000 : 1) && !i->result);
        assert(!query(&w, i)); /* told once */
    }
    return 0;
}
"""


FIXTURE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

typedef struct { bool wave5_sync_completion, wave5_sync_explicit; } NikonZ9State;
typedef NikonZ9State Object;
typedef struct Error Error;
#define NIKON_Z9_LAB(obj) (obj)
typedef struct { unsigned fps_n, fps_d; } WlWave5Instance;
typedef struct { bool done; } WlWave5Job;
typedef struct { NikonZ9State *board; WlWave5Job *job; int lock, finished; int64_t *timer; } WlWave5State;

static WlWave5Job job;
static bool icount = true, bql = true, ended;
static unsigned slices, slices_needed;
static int64_t now, due;
enum { QEMU_CLOCK_VIRTUAL };
static bool icount_enabled(void) { return icount; }
static void bql_lock(void) { assert(!bql); bql = true; }
static void bql_unlock(void) { assert(bql); bql = false; }
static void qemu_mutex_lock(int *lock) { assert(*lock == 0); *lock = 1; }
static void qemu_mutex_unlock(int *lock) { assert(*lock == 1); *lock = 0; }
static bool qemu_cond_timedwait(int *cond, int *lock, int ms)
{
    assert(!bql && *lock == 1 && ms > 0 && ms <= 50); /* the window and a pause are not blocked */
    job.done = ++slices >= slices_needed;
    return job.done;
}
static int64_t qemu_clock_get_ns(int clock) { return now; }
static void timer_mod(int64_t *timer, int64_t at) { *timer = at; }
"""

CASES = r"""
/* Guest time from the first tick until the command ends. */
static int64_t run(NikonZ9State *board, unsigned needed)
{
    WlWave5State w = { .board = board, .job = &job, .timer = &due };
    int64_t begin = now;
    job.done = needed == 0; slices = 0; slices_needed = needed; ended = false;
    for (unsigned n = 0; !ended && n < 1000; n++) {
        wave5_tick(&w);
        assert(bql && w.lock == 0);
        if (!ended) { assert(due > now); now = due; }
    }
    return now - begin;
}

int main(void)
{
    NikonZ9State board = {0};
    assert(run(&board, 0) == 0 && ended);
    /* A slow host, here 10 s: more slices, and still no guest time to speak of. */
    assert(run(&board, 1) == 0 && ended && slices == 1);
    assert(run(&board, 500) < 1000 && ended && slices == 500);
    set_wave5_sync_completion(&board, true, NULL);
    assert(run(&board, 500) < 1000 && ended);
    /* Off: the old polling, one guest millisecond each. It never waits on the host. */
    set_wave5_sync_completion(&board, false, NULL);
    assert(run(&board, 500) == INT64_C(1000000000) && !ended && slices == 0);
    /* The clock of the host cannot be held. */
    set_wave5_sync_completion(&board, true, NULL); icount = false;
    assert(run(&board, 1) == INT64_C(1000000000) && !ended && slices == 0);

    /* The time of a picture comes from the recording: below the frame period, never 0. */
    const unsigned rates[][2] = {{24000, 1001}, {25, 1}, {30000, 1001}, {50, 1}, {60000, 1001}, {120000, 1001}};
    for (unsigned n = 0; n < sizeof(rates) / sizeof(rates[0]); n++) {
        WlWave5Instance i = { rates[n][0], rates[n][1] };
        int64_t frame = INT64_C(1000000000) * i.fps_d / i.fps_n, ns = wave5_picture_ns(&i, false);
        assert(ns >= 1000000 && ns <= frame / 2 + 1 && ns <= 20000000);
        assert(wave5_picture_ns(&i, true) == 1000000);
    }
    WlWave5Instance unknown = {0};
    assert(wave5_picture_ns(&unknown, false) == 1000000);
    return 0;
}
"""


if __name__ == "__main__":
    unittest.main()
