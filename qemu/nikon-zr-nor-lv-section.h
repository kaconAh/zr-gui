/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Valid framing for the missing factory NOR section 0x0d of the ZR.
 *
 * Every camera carries a per-unit live view data section in NOR: two copies
 * at 0x46840000 and 0x46c20000, 0xa0000 bytes each, closed by a generation
 * counter and "ENDM". It is not part of the update package, so the lab has
 * none. C2.00 loads it in boot stage 3 (0x40f82bf0 -> 0x40f85438) and then
 * reports 0x043b0045/0xd, which sets flag 0x200000 of 0xa05681c10. Without a
 * valid copy the report never comes and the first live view start (0x412abe50,
 * CAPSVC 0x412ae5b8) sits out its 3000 ms firmware timeout. The sensor clock
 * runs meanwhile; the queued source events then take all 20 FRONTEND headers
 * before the ISP delivers its first frame, and the next photo gets a NULL
 * header (data abort 0x4116553c) or no header at all.
 *
 * Only the framing is supplied. The data stay zero, i.e. exactly what the
 * firmware used so far after the timeout (its destination is zeroed BSS);
 * they are not a calibration and nothing here claims so. A valid copy that
 * is already in the media is never touched. */
#ifndef NIKON_ZR_NOR_LV_SECTION_H
#define NIKON_ZR_NOR_LV_SECTION_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define ZR_NOR_LV_COPY0     0x06840000u   /* media offset = address - 0x40000000 */
#define ZR_NOR_LV_COPY1     0x06c20000u
#define ZR_NOR_LV_SIZE      0x000a0000u
#define ZR_NOR_LV_DATA      0x0003c0a6u   /* bytes the firmware copies */

/* Same test as the firmware: 0x40f87330 (counter) and 0x40f88530 ("ENDM"). */
static inline bool zr_nor_lv_copy_valid(const uint8_t *copy)
{
    const uint8_t *c = copy + ZR_NOR_LV_SIZE - 8;
    uint32_t generation = c[0] | (uint32_t)c[1] << 8 | (uint32_t)c[2] << 16 | (uint32_t)c[3] << 24;
    return generation <= 0xfffffff0u && !memcmp(c + 4, "ENDM", 4);
}

/* Returns true when the framing had to be supplied. */
static inline bool zr_nor_lv_section_frame(uint8_t *media, uint64_t size)
{
    static const uint8_t trailer[8] = { 1, 0, 0, 0, 'E', 'N', 'D', 'M' };
    if (!media || size < ZR_NOR_LV_COPY1 + ZR_NOR_LV_SIZE ||
        zr_nor_lv_copy_valid(media + ZR_NOR_LV_COPY0) ||
        zr_nor_lv_copy_valid(media + ZR_NOR_LV_COPY1)) {
        return false;
    }
    memset(media + ZR_NOR_LV_COPY0, 0, ZR_NOR_LV_DATA);
    memcpy(media + ZR_NOR_LV_COPY0 + ZR_NOR_LV_SIZE - sizeof(trailer), trailer, sizeof(trailer));
    return true;
}

#endif
