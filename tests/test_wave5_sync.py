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
        start = src.index("static void wave5_tick(void *opaque)\n{")
        tick = src[start:src.index("if (!done) { timer_mod(", start)] + "}\n"
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "sync"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-x", "c", "-", "-o", exe],
                           input=FIXTURE + setter + "\n" + tick + CASES, text=True, check=True)
            subprocess.run([exe], check=True)


FIXTURE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    bool wave5_sync_completion, wave5_sync_explicit, encoder_source_backpressure_model;
} NikonZ9State;
typedef NikonZ9State Object;
typedef struct Error Error;
#define NIKON_Z9_LAB(obj) (obj)
typedef struct { unsigned codec_mode; } WlWave5Instance;
typedef struct { bool done, picture; WlWave5Instance *instance; } WlWave5Job;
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
