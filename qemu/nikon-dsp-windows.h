/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Bus windows of the three DSP cores (groups 3, 4 and 5 of the window tables).
 *
 * C2.00 40e992f4 maps the same memory for each core, in each direction, with the
 * region lists that the regions of 418833e0 point to:
 *   cores 0 and 1: 4 x 256 MiB from a00000000, 4 x 512 MiB from 840000000
 *   core 2:        2 x 512 MiB from a00000000, 4 x 512 MiB from 840000000
 * Both lists are exactly the 3 GiB of local addresses 40000000..ffffffff that
 * 42ba5ecc allows these groups. 40ec1894 programs a window only if the region fits
 * into it, and ignores the region otherwise without a message: with smaller windows
 * an address in the image RAM (8_4000_0000...) has no local address at all, and the
 * playback picture never reaches the core. The local base and the size are
 * bootloader input; the backing address in word 2 is programmed by the firmware. */
#ifndef NIKON_DSP_WINDOWS_H
#define NIKON_DSP_WINDOWS_H

static inline unsigned dsp_window_ports(unsigned channel) { return channel == 2 ? 6 : 8; }
/* Hardware slots between two ports of one direction: the other direction lies
 * between them, and cores 0 and 1 have two slots for each port. */
static inline unsigned dsp_window_stride(unsigned channel) { return channel == 2 ? 2 : 4; }

static inline void dsp_boot_window(unsigned channel, unsigned entry, uint64_t *words)
{
    unsigned port = entry / dsp_window_stride(channel);
    bool small = channel != 2 && port < 4;
    uint64_t bytes = small ? UINT64_C(0x10000000) : UINT64_C(0x20000000);
    unsigned upper = channel == 2 ? port : port - 4;

    if (port >= dsp_window_ports(channel)) { return; }
    words[0] = (words[0] & 0x3f) | (small ? 0x40000000 + port * bytes :
        (channel == 2 ? UINT64_C(0x40000000) : UINT64_C(0x80000000)) + upper * bytes);
    words[1] = (UINT64_C(1) << 36) - bytes;
}

/* Local address of a core -> physical address, through its read windows. A block may
 * continue into the next window if both sides of the border do. */
static inline bool dsp_window_translate(uint64_t (*windows)[3], unsigned channel,
                                        uint32_t local, uint32_t bytes, uint64_t *physical)
{
    uint64_t at = local, end = (uint64_t)local + bytes, first = 0;

    if (!bytes) { return false; }
    for (unsigned port = 0; port < dsp_window_ports(channel); port++) {
        const uint64_t *w = windows[port * dsp_window_stride(channel)];
        uint64_t base = w[0] & ~UINT64_C(0x3f);
        uint64_t size = (UINT64_C(1) << 36) - (w[1] & UINT64_C(0xfffffffc0));
        /* 413846d4 stores the CPU address minus 800000000. Before that only the
         * first window is used, for work RAM. */
        uint64_t back = w[2] & ~UINT64_C(0x3f);
        if (at < base || at - base >= size) { continue; }
        if (!back) {
            if (port) { return false; }
            back = UINT64_C(0x200000000);
        }
        uint64_t here = UINT64_C(0x800000000) + back + (at - base);
        if (at == local) {
            first = here;
        } else if (here != first + (at - local)) {
            return false;
        }
        if (end <= base + size) {
            *physical = first;
            return true;
        }
        at = base + size;
    }
    return false;
}
#endif
