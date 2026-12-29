# SPDX-License-Identifier: GPL-2.0-or-later
"""The vCPU thread moves the clock of an idle machine only when nothing else has to run first.
Host only: the function is taken from the QEMU patch."""
import subprocess
import tempfile
import unittest
from pathlib import Path

PATCH = Path(__file__).resolve().parents[1] / "qemu" / "speed-limit.patch"

FIXTURE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
enum { REPLAY_MODE_NONE, QEMU_CLOCK_VIRTUAL, QEMU_TIMER_ATTR_EXTERNAL };
static bool icount_sleep, qtest, running = true, locked;
static int replay_mode, ahead, bh = -1, main_loop_tlg;
static int64_t host_timer = -1, deadline = 5000;
static struct { int vm_clock_seqlock, vm_clock_lock; int64_t qemu_icount_bias; } timers_state;
static bool qtest_enabled(void) { return qtest; }
static bool runstate_is_running(void) { return running; }
static int icount_ahead_ms(void) { return ahead; }
static void *qemu_get_aio_context(void) { return 0; }
static int64_t aio_compute_timeout(void *ctx) { (void)ctx; return bh; }
static int64_t timerlistgroup_deadline_ns(int *tlg) { (void)tlg; return host_timer; }
static int64_t qemu_clock_deadline_ns_all(int type, int mask) { (void)type; (void)mask; return deadline; }
static void seqlock_write_lock(int *s, int *l) { (void)s; (void)l; assert(!locked); locked = true; }
static void seqlock_write_unlock(int *s, int *l) { (void)s; (void)l; assert(locked); locked = false; }
#define qatomic_set_i64(p, v) (*(p) = (v))
"""

CASES = r"""
static int64_t moved(bool expected)
{
    int64_t before = timers_state.qemu_icount_bias;
    assert(icount_warp_idle() == expected && !locked);
    return timers_state.qemu_icount_bias - before;
}
int main(void)
{
    assert(moved(true) == 5000);
    deadline = 0; assert(moved(true) == 0);        /* due already: only run it */
    deadline = -1; assert(moved(false) == 0);      /* no timer: wait for an event */
    deadline = 5000;
    bh = 0; assert(moved(false) == 0); bh = -1;    /* a device has work to finish */
    host_timer = 0; assert(moved(false) == 0); host_timer = 1;
    ahead = 3; assert(moved(false) == 0); ahead = 0; /* speed limit */
    running = false; assert(moved(false) == 0); running = true;
    icount_sleep = true; assert(moved(false) == 0); icount_sleep = false;
    qtest = true; assert(moved(false) == 0); qtest = false;
    assert(moved(true) == 5000);
    return 0;
}
"""


class IdleWarpTest(unittest.TestCase):
    def test_idle_warp(self):
        added = "\n".join(line[1:] for line in PATCH.read_text().splitlines()
                          if line[:1] in ("+", " ") and not line.startswith("+++"))
        start = added.index("bool icount_warp_idle(void)\n{")
        code = added[start:added.index("\n}\n", start) + 3]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "warp"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", exe],
                           input=FIXTURE + code + CASES, text=True, check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
