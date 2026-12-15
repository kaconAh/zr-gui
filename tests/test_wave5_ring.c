/* SPDX-License-Identifier: GPL-2.0-or-later
 * Encoder bitstream buffers: the model's writer against the arithmetic of the
 * ZR driver (40e3c1d8 buffer full, 40e3d400 picture done). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../qemu/nikon-wave5-ring.h"

#define BUFFERS 2
static uint8_t ram[4096];              /* guard bytes around both buffers */
static const uint32_t base[BUFFERS] = {512, 2048};
static uint32_t size, current, full_wr, last_wr, full_events, splits;
static WlWave5Ring ring;

static void driver_full(void)          /* interrupt bit 15 */
{
    full_events++;
    full_wr = wl_ring_wr(&ring);       /* QUERY 6 */
    assert(full_wr == base[current] + size);
    current = (current + 1) % BUFFERS;
    wl_ring_grant(&ring, base[current], base[current], size); /* UPDATE_BS */
}

static void encode(const uint8_t *data, uint32_t len)
{
    for (uint32_t done = 0; done < len;) {
        uint64_t to; uint32_t n = wl_ring_take(&ring, len - done, &to);
        if (!n) { driver_full(); continue; }
        assert(to >= base[current] && to + n <= base[current] + size);
        memcpy(ram + to, data + done, n); done += n;
    }
}

static void driver_done(const uint8_t *data, uint32_t len) /* interrupt bit 8 */
{
    uint32_t rd = wl_ring_rd(&ring), wr = wl_ring_wr(&ring), start = wr - len;
    if (start >= base[current] && start < base[current] + size) {
        assert(!memcmp(ram + start, data, len));
    } else {
        uint32_t first = full_wr - last_wr, second = wr - rd;
        assert(first + second == len);
        assert(!memcmp(ram + last_wr, data, first));
        assert(!memcmp(ram + rd, data + first, second));
        splits++;
    }
    last_wr = wr;
}

int main(void)
{
    static uint8_t picture[1024];
    for (unsigned test = 0; test < 400; test++) {
        srand(test); memset(ram, 0xa5, sizeof(ram)); memset(&ring, 0, sizeof(ring));
        size = 64 + rand() % 900; current = 0; last_wr = base[0]; full_wr = 0;
        wl_ring_grant(&ring, base[0], base[0], size);
        for (unsigned n = 0; n < 300; n++) {
            uint32_t len = 1 + rand() % size;                     /* at most one switch */
            if (n % 7 == 0 && wl_ring_space(&ring)) { len = wl_ring_space(&ring); } /* exact fit */
            for (uint32_t k = 0; k < len; k++) { picture[k] = rand(); }
            encode(picture, len); driver_done(picture, len);
        }
        for (unsigned k = 0; k < sizeof(ram); k++) {
            if ((k >= base[0] && k < base[0] + size) || (k >= base[1] && k < base[1] + size)) { continue; }
            assert(ram[k] == 0xa5);
        }
    }
    assert(full_events > 1000 && splits > 1000 && splits < full_events);
    printf("wave5 ring: %u buffer changes, %u split pictures\n", full_events, splits);
    return 0;
}
