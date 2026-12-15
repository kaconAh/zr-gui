/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <assert.h>
#include <stdlib.h>
#include "../qemu/nikon-zr-nor-lv-section.h"

int main(void)
{
    const uint64_t size = 128u << 20;
    uint8_t *m = malloc(size);
    assert(m);

    /* Missing and erased sections get one valid copy with zero data. */
    for (int fill = 0; fill <= 0xff; fill += 0xff) {
        memset(m, fill, size);
        assert(!zr_nor_lv_copy_valid(m + ZR_NOR_LV_COPY0) && !zr_nor_lv_copy_valid(m + ZR_NOR_LV_COPY1));
        assert(zr_nor_lv_section_frame(m, size));
        assert(zr_nor_lv_copy_valid(m + ZR_NOR_LV_COPY0) && !zr_nor_lv_copy_valid(m + ZR_NOR_LV_COPY1));
        for (uint32_t i = 0; i < ZR_NOR_LV_DATA; i++) { assert(!m[ZR_NOR_LV_COPY0 + i]); }
        /* nothing outside the section changes */
        for (uint64_t i = 0; i < size; i++) {
            if (i < ZR_NOR_LV_COPY0 || i >= ZR_NOR_LV_COPY0 + ZR_NOR_LV_SIZE) { assert(m[i] == fill); }
        }
        assert(!zr_nor_lv_section_frame(m, size));   /* idempotent */
    }

    /* A stored copy in either place is kept as it is. */
    for (int second = 0; second < 2; second++) {
        uint8_t *copy = m + (second ? ZR_NOR_LV_COPY1 : ZR_NOR_LV_COPY0);
        memset(m, 0xff, size);
        memset(copy, 0x5a, ZR_NOR_LV_DATA);
        memcpy(copy + ZR_NOR_LV_SIZE - 8, "\x07\0\0\0ENDM", 8);
        assert(!zr_nor_lv_section_frame(m, size));
        assert(copy[0] == 0x5a && copy[ZR_NOR_LV_SIZE - 8] == 7);
    }

    /* An unfinished write (end mark without a generation) does not count. */
    memset(m, 0xff, size);
    memcpy(m + ZR_NOR_LV_COPY0 + ZR_NOR_LV_SIZE - 4, "ENDM", 4);
    assert(zr_nor_lv_section_frame(m, size));

    assert(!zr_nor_lv_section_frame(m, ZR_NOR_LV_COPY1));
    assert(!zr_nor_lv_section_frame(NULL, size));
    free(m);
    return 0;
}
