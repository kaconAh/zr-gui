/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Sensor period of the recording mode that the user has set.
 *
 * The addresses belong to one layout of the firmware's work RAM. Another firmware
 * can hold a plausible number there, so the layout is proved by content first, never
 * by a name or version: the firmware image has a table of its settings with 24 bytes
 * each, { type, size } and { address, address of the default }. Each entry used here
 * must give the address that this code reads. Reads only. */
#ifndef NIKON_SOURCE_MODE_H
#define NIKON_SOURCE_MODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NIKON_SETTING_TABLE UINT64_C(0x442f7be8)    /* the entry of the file type */
#define NIKON_SETTING_BYTES 24u

typedef bool (*NikonModeRead)(void *opaque, uint64_t at, uint8_t *data, size_t bytes);

typedef struct NikonModeCell { uint32_t entry; uint64_t at; } NikonModeCell;

/* File type first, then the frame rate of each type. The rate codes are known from
 * R3D NE, the other types are taken to use the same list. */
static const NikonModeCell nikon_mode_type = { 0, UINT64_C(0xa04097460) };
static const NikonModeCell nikon_mode_rate[8] = {
    [2] = { 58, UINT64_C(0xa04097548) },    /* H.265 8 bit */
    [3] = { 60, UINT64_C(0xa04097550) },    /* H.265 10 bit */
    [5] = { 75, UINT64_C(0xa0409769c) },    /* ProRes RAW */
    [6] = { 74, UINT64_C(0xa04097698) },    /* N-RAW */
    [7] = { 104, UINT64_C(0xa04097710) },   /* R3D NE */
};

static inline uint64_t nikon_mode_le(const uint8_t *p, unsigned bytes)
{
    uint64_t v = 0;
    while (bytes--) {
        v = v << 8 | p[bytes];
    }
    return v;
}

/* false: the table does not name this cell, its value means nothing */
static inline bool nikon_mode_cell(NikonModeRead read, void *opaque,
                                   const NikonModeCell *cell, uint32_t *value)
{
    uint8_t e[NIKON_SETTING_BYTES], v[4];
    if (!cell->at ||
        !read(opaque, NIKON_SETTING_TABLE + cell->entry * NIKON_SETTING_BYTES, e, sizeof(e)) ||
        nikon_mode_le(e, 4) != 9 || nikon_mode_le(e + 4, 4) != 4 ||
        nikon_mode_le(e + 8, 8) != cell->at || !read(opaque, cell->at, v, sizeof(v))) {
        return false;
    }
    *value = (uint32_t)nikon_mode_le(v, 4);
    return true;
}

/* 0: unknown. proved = this firmware has the expected layout. The sensor can be read
 * faster than it is recorded. */
static inline uint64_t nikon_source_mode_period(NikonModeRead read, void *opaque, bool *proved)
{
    static const uint32_t hz[9][2] = {
        [2] = { 120000, 1001 }, [3] = { 100, 1 }, [4] = { 60000, 1001 }, [5] = { 50, 1 },
        [6] = { 30000, 1001 }, [7] = { 25, 1 }, [8] = { 24000, 1001 },
    };
    uint32_t type, rate;
    *proved = nikon_mode_cell(read, opaque, &nikon_mode_type, &type);
    if (!*proved || type >= 8 || !nikon_mode_rate[type].at) {
        return 0;
    }
    *proved = nikon_mode_cell(read, opaque, &nikon_mode_rate[type], &rate);
    if (!*proved || rate >= 9 || !hz[rate][0]) {
        return 0;
    }
    return UINT64_C(1000000000) * hz[rate][1] / hz[rate][0];
}

#endif /* NIKON_SOURCE_MODE_H */
