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
        # Exercise the actual QOM setter and tick up to its timer/requeue branch.
        # The mocked worker stays busy so every bounded wait runs to its limit.
        src = (ROOT / "qemu" / "nikon-z9-wave5.h").read_text()
        start = src.index("static void set_wave5_sync_completion(")
        setter = src[start:src.index("}", start) + 1]
        start = src.index("static bool wave5_period_start(")
        period = src[start:src.index("\n}\n", start) + 3]
        start = src.index("static void wave5_tick(void *opaque)\n{")
        tick = src[start:src.index("if (!done) { timer_mod(", start)] + "}\n"
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "sync"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-x", "c", "-", "-o", exe],
                           input=FIXTURE + setter + "\n" + period + tick + CASES, text=True, check=True)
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

typedef struct {
    bool wave5_sync_completion, wave5_sync_explicit, encoder_source_backpressure_model;
} NikonZ9State;
typedef NikonZ9State Object;
typedef struct Error Error;
#define NIKON_Z9_LAB(obj) (obj)
typedef struct { unsigned codec_mode, keyframe_period; struct { unsigned size; } gop; } WlWave5Instance;
typedef struct { bool done, picture, flush; uint64_t pts; WlWave5Instance *instance; } WlWave5Job;
typedef struct { NikonZ9State *board; WlWave5Job *job; int lock; } WlWave5State;

static unsigned waits;
static void g_usleep(unsigned us) { assert(us == 500); assert(++waits <= 20000); }
static void qemu_mutex_lock(int *lock) { assert(*lock == 0); *lock = 1; }
static void qemu_mutex_unlock(int *lock) { assert(*lock == 1); *lock = 0; }
"""

CASES = r"""
static void check(WlWave5State *w, unsigned expected)
{
    waits = 0;
    wave5_tick(w);
    assert(w->lock == 0 && waits == expected);
}

int main(void)
{
    NikonZ9State board = { .encoder_source_backpressure_model = true };
    WlWave5Instance instance = { .codec_mode = 1 }; /* HEVC */
    WlWave5Job job = { .instance = &instance, .picture = true };
    WlWave5State w = { .board = &board, .job = &job };

    check(&w, 20000);
    job.done = true;
    check(&w, 0);
    job.done = false;
    job.picture = false;
    check(&w, 0); /* header */
    job.picture = true;
    instance.codec_mode = 3; /* AVC proxy */
    check(&w, 0);
    /* Reordered proxy: only the call that makes the start of a period waits. */
    instance.gop.size = 3; instance.keyframe_period = 24;
    for (unsigned n = 0; n < 60; n++) {
        job.pts = n;
        check(&w, n == 2 || n == 26 || n == 50 ? 20000 : 0);
    }
    job.pts = 26; job.flush = true;
    check(&w, 0);
    job.flush = false;
    set_wave5_sync_completion(&board, false, NULL);
    check(&w, 0); /* explicit off overrides it as well */
    board.wave5_sync_explicit = false;
    instance.gop.size = 0;
    check(&w, 0);
    instance.codec_mode = 1;
    board.encoder_source_backpressure_model = false;
    check(&w, 0);

    board.encoder_source_backpressure_model = true;
    set_wave5_sync_completion(&board, false, NULL);
    check(&w, 0); /* explicit off overrides automatic HEVC wait */
    set_wave5_sync_completion(&board, true, NULL);
    board.encoder_source_backpressure_model = false;
    instance.codec_mode = 3;
    check(&w, 20000);
    job.picture = false;
    check(&w, 20000); /* forced on also covers non-picture requests */
    set_wave5_sync_completion(&board, false, NULL);
    check(&w, 0);
    return 0;
}
"""


if __name__ == "__main__":
    unittest.main()
