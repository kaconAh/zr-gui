# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile the actual body MCU replies on the host: what the camera is told at power-off."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class PowerOffReplies(unittest.TestCase):
    def test_replies(self):
        src = (Path(__file__).resolve().parents[1] / "qemu/nikon-z9-lab.c").read_text()
        begin = src.index("static void zr_mcu_queue_reply(")
        body = src[begin:src.index("\n}\n", begin) + 3]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "replies"
            subprocess.run([os.getenv("CC", "cc"), "-std=c11", "-Wall", "-Werror", "-x", "c", "-", "-o", str(exe)],
                           input=PRE + body + CASES, text=True, check=True)
            subprocess.run([exe], check=True)


PRE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MIN(x, y) ((x) < (y) ? (x) : (y))
#define NANOSECONDS_PER_SECOND 1000000000LL
#define QEMU_CLOCK_VIRTUAL 0
#define qemu_clock_get_ns(c) 0
#define g_date_valid_dmy(d, m, y) ((d) && (m) && (y))
typedef struct {
    uint64_t zr_mcu_tx_frames;
    int64_t zr_next_rtc_ns;
    uint8_t zr_clock[14];
    bool zr_lens_model, zr_lens_attached;
} NikonZ9State;
static uint8_t sent[128];
static unsigned sent_family, sent_len, replies;
static void zr_mcu_enqueue_rx(NikonZ9State *s, uint8_t family, const uint8_t *body, uint16_t len)
{
    sent_family = family;
    sent_len = len;
    replies++;
    memcpy(sent, body, len);
}
"""

CASES = r"""
static void ask(NikonZ9State *s, unsigned family, unsigned kind, unsigned len, unsigned sequence)
{
    uint8_t wire[256] = { family, 2, len, 0 };
    wire[8] = kind;
    wire[12] = sequence;
    replies = 0;
    zr_mcu_queue_reply(s, wire);
}

int main(void)
{
    NikonZ9State s = { .zr_lens_model = true, .zr_lens_attached = true };
    /* No lens change while the camera is off, with and without a lens:
     * a change switches the camera on again. */
    for (int attached = 0; attached < 2; attached++) {
        s.zr_lens_attached = attached;
        ask(&s, 13, 5, 12, 7);
        assert(replies == 1 && sent_family == 13 && sent_len == 16);
        assert(sent[0] == 0x85 && sent[4] == 7 && sent[12] == 0);
    }
    /* The battery service waits for this answer before the settings are saved again. */
    ask(&s, 4, 8, 16, 1);
    assert(replies == 1 && sent_family == 4 && sent[0] == 9);
    /* No flash: a transfer fails at once and never looks like valid data.
     * Unanswered ones pile up after photos and hold the power-off. */
    ask(&s, 10, 1, 151, 0);
    assert(replies == 1 && sent_family == 10 && sent_len == 16);
    assert(sent[0] == 2 && sent[4] >= 1 && sent[4] <= 5);
    ask(&s, 10, 11, 151, 2);
    assert(replies == 1 && sent_family == 10 && sent[0] == 12 && sent[4] == 0);
    return 0;
}
"""


if __name__ == "__main__":
    unittest.main()
