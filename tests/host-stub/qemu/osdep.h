/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What the pure device headers need from QEMU's osdep.h, for host tests. */
#ifndef HOST_STUB_OSDEP_H
#define HOST_STUB_OSDEP_H
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
