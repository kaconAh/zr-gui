/* SPDX-License-Identifier: GPL-2.0-or-later
 * The sensor on the two-wire bus and the converter readings of qemu/nikon-zr-temperature.h,
 * read the way the C2.00 driver reads them. */
#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <glib.h>

typedef struct NikonZ9State {
    uint32_t i2c[4][11];
    uint8_t i2c_tx[4][16], i2c_rx[4][64];
    unsigned i2c_tx_count[4], i2c_rx_count[4], i2c_rx_head[4];
    bool i2c_monitor[4], bootstrap_fixtures, zr_temp_on;
    int zr_temp[5];
    uint16_t zr_temp_regs[4];
    uint8_t zr_temp_pointer;
    uint64_t zr_temp_reads, zr_temp_adc_reads;
} NikonZ9State;
typedef NikonZ9State Object;
typedef int Error;
#define NIKON_Z9_LAB(o) (o)
static Error an_error;
#define error_setg(e, ...) (*(e) = &an_error)
#define MEMTXATTRS_UNSPECIFIED 0
#define MEMTX_OK 0
#define le16_to_cpu(v) (v)
static int address_space_memory;
static int16_t guest_table[1024];
static int address_space_read(int *as, uint64_t addr, int attrs, void *buf, size_t len)
{
    (void)as; (void)attrs;
    assert(addr == 0x418723b0 && len == sizeof(guest_table));
    memcpy(buf, guest_table, len);
    return MEMTX_OK;
}
#include "../qemu/nikon-zr-temperature.h"

static bool send(NikonZ9State *s, const uint8_t *b, unsigned n)
{
    memcpy(s->i2c_tx[3], b, n);
    s->i2c_tx_count[3] = n;
    s->i2c[3][0] = 2;
    s->i2c[3][4] = 0;
    return zr_temp_transfer(s, 3) && s->i2c[3][4] == 1 && !s->i2c_tx_count[3];
}

static double measure(NikonZ9State *s)
{
    assert(send(s, (const uint8_t[]){ 0 }, 1));
    s->i2c[3][0] = 3;
    s->i2c[3][5] = 2;
    s->i2c_rx_count[3] = 0;
    assert(zr_temp_transfer(s, 3) && s->i2c_rx_count[3] == 2);
    return ((int16_t)(s->i2c_rx[3][0] << 8 | s->i2c_rx[3][1]) >> 4) / 16.0;
}

int main(void)
{
    NikonZ9State s = { .bootstrap_fixtures = true };
    Error *err = NULL, **errp = &err;
    uint16_t code;
    assert(!zr_temp_enabled(&s));
    set_zr_temperature(&s, "45:40:35:66.5", errp);
    assert(!err && zr_temp_enabled(&s));
    assert(send(&s, (const uint8_t[]){ 1, 0x60, 0xa0 }, 3));      /* set-up at start */
    assert(measure(&s) == 66.5);
    set_zr_temperature(&s, "45:40:35:-10.25", errp);
    assert(measure(&s) == -10.25 && s.zr_temp_reads == 2);
    assert(!send(&s, (const uint8_t[]){ 0, 1, 2 }, 3));           /* the temperature is read-only */

    const char *bad[] = { "", "1:2:3", "1:2:3:4:5", "1:2:3:121", "1:2:3:-21", "1:2:3:x", "nan:1:2:3" };
    for (unsigned i = 0; i < G_N_ELEMENTS(bad); i++) {
        err = NULL;
        set_zr_temperature(&s, bad[i], errp);
        assert(err && s.zr_temp[ZR_TEMP_SENSOR] == -164);
    }

    assert(!zr_temp_adc_code(50 * 16, &code));                    /* other firmware: no table */
    for (int i = 0; i < 1024; i++) {
        guest_table[i] = 127 * 256 - i * 40;
    }
    for (int c = -20; c <= 120; c++) {
        assert(zr_temp_adc_code(c * 16, &code));
        assert(guest_table[code] <= c * 256 && guest_table[code] > c * 256 - 41);
    }
    guest_table[500] = guest_table[499] + 1;
    assert(!zr_temp_adc_code(50 * 16, &code));

    char *state = get_zr_temperature(&s, errp);
    assert(strstr(state, "\"enabled\":true,\"processor\":45.0,") && strstr(state, "\"sensor\":-10.2"));
    g_free(state);
    set_zr_temperature(&s, "off", errp);
    assert(!zr_temp_enabled(&s));
    return 0;
}
