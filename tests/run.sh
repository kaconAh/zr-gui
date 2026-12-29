#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
cd "$(dirname "$0")/.."
export ZRUI_RUN_RECORD="$PWD/tests/launch-fixture.json"   # no camera data needed
"${PYTHON:-python3.12}" -B -m unittest discover -s tests -v
test_binary=$(mktemp)
trap 'rm -f "$test_binary"' EXIT HUP INT TERM
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_pixels.c $(pkg-config --cflags --libs glib-2.0) -lm -o "$test_binary"
"$test_binary"
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_gdma_window.c -o "$test_binary"
"$test_binary"
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_nor_lv_section.c -o "$test_binary"
"$test_binary"
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_pdaf_zones.c -o "$test_binary"
"$test_binary"
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_af_contrast.c -o "$test_binary"
"$test_binary"
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_tg_stop.c -o "$test_binary"
"$test_binary"
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_display_boxes.c -o "$test_binary"
"$test_binary"
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_ipu.c -o "$test_binary"
"$test_binary"
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_dsp_tracker.c -lm -o "$test_binary"
"$test_binary"
cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_template_match.c -o "$test_binary"
"$test_binary"
cc -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Werror tests/test_temperature.c $(pkg-config --cflags --libs glib-2.0) -lm -o "$test_binary"
"$test_binary"
cc -std=gnu11 -O2 -Wall -Wextra -Werror -Itests/host-stub tests/test_lens_telemetry.c -lm -o "$test_binary"
"$test_binary"
