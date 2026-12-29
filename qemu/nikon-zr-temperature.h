/* SPDX-License-Identifier: GPL-2.0-or-later
 * zr-temperature: the camera's own temperature sensors with chosen values.
 *
 * The firmware reads five sensors about once a second and decides alone what follows: the
 * warning on the display, the minutes left, the end of a recording, the refusal to start one
 * and the power-off. This file only answers the reads.
 *   - image sensor: a two-wire temperature sensor on channel 3, address 0x48: pointer byte, then
 *     registers of two bytes; register 0 is the temperature, 12 bits, 1/16 degree, left-aligned.
 *     It must answer while the camera starts, the firmware asks for it only once.
 *   - processor, Wi-Fi, card slot (two sensors): the 10-bit converter. The firmware turns a
 *     reading into degrees with its own table; the reading for a chosen temperature is looked up
 *     in that table in guest memory (C2.00), so nothing of it is stored here.
 * The limits come from the camera's own adjustment data. The temperatures are input, never a
 * statement about how warm a real camera gets.
 */
#define ZR_TEMP_TABLE_C200 0x418723b0ULL   /* 1024 signed values, 1/256 degree, falling */
#define ZR_TEMP_I2C_CH 3
#define ZR_TEMP_I2C_ADDR 0x48

enum { ZR_TEMP_PROCESSOR, ZR_TEMP_WIFI, ZR_TEMP_CARD, ZR_TEMP_CARD2, ZR_TEMP_SENSOR };

static bool zr_temp_enabled(const NikonZ9State *s)
{
    return s->zr_temp_on && s->bootstrap_fixtures;
}

/* The first reading that is not warmer than the chosen temperature; false without a usable table. */
static bool zr_temp_adc_code(int sixteenths, uint16_t *code)
{
    int16_t table[1024];
    if (address_space_read(&address_space_memory, ZR_TEMP_TABLE_C200, MEMTXATTRS_UNSPECIFIED,
                           table, sizeof(table)) != MEMTX_OK) {
        return false;
    }
    for (unsigned i = 0; i < 1024; i++) {
        table[i] = le16_to_cpu(table[i]);
        if (i && table[i] > table[i - 1]) {
            return false;
        }
    }
    if (table[0] < 100 * 256 || table[1023] > 0) {
        return false;
    }
    unsigned i = 0;
    while (i < 1022 && table[i] > sixteenths * 16) {
        i++;
    }
    *code = i;
    return true;
}

static bool zr_temp_transfer(NikonZ9State *s, unsigned ch)
{
    uint32_t *r = s->i2c[ch];
    if ((r[0] & 0x21) == 0x20 && !s->i2c_tx_count[ch]) {
        s->i2c_monitor[ch] = true;
        r[4] |= 0x10;
        return true;
    }
    if (r[0] & 1) {
        unsigned n = r[5];
        if (!n || n > 2 || s->i2c_rx_count[ch]) {
            return false;
        }
        uint16_t v = s->zr_temp_pointer ? s->zr_temp_regs[s->zr_temp_pointer]
                                        : (uint16_t)(s->zr_temp[ZR_TEMP_SENSOR] * 16);
        s->i2c_rx[ch][0] = v >> 8;
        s->i2c_rx[ch][1] = v & 0xff;
        s->i2c_rx_count[ch] = n;
        s->i2c_rx_head[ch] = 0;
        s->zr_temp_reads += !s->zr_temp_pointer;
        r[5] = 0;
    } else {
        unsigned n = s->i2c_tx_count[ch];
        if ((n != 1 && n != 3) || s->i2c_tx[ch][0] > 3 || (n == 3 && !s->i2c_tx[ch][0])) {
            return false;
        }
        s->zr_temp_pointer = s->i2c_tx[ch][0];
        if (n == 3) {
            s->zr_temp_regs[s->zr_temp_pointer] = s->i2c_tx[ch][1] << 8 | s->i2c_tx[ch][2];
        }
        s->i2c_tx_count[ch] = 0;
    }
    r[4] |= 1;
    return true;
}

static char *get_zr_temperature(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    const int *t = s->zr_temp;
    if (!s->zr_temp_on) {
        return g_strdup("{\"enabled\":false}");
    }
    return g_strdup_printf("{\"enabled\":true,\"processor\":%.1f,\"wifi\":%.1f,\"card\":%.1f,"
                           "\"sensor\":%.1f,\"sensor_reads\":%" PRIu64 ",\"converter_reads\":%" PRIu64 "}",
                           t[ZR_TEMP_PROCESSOR] / 16.0, t[ZR_TEMP_WIFI] / 16.0,
                           t[ZR_TEMP_CARD] / 16.0, t[ZR_TEMP_SENSOR] / 16.0,
                           s->zr_temp_reads, s->zr_temp_adc_reads);
}

/* "off" or "<processor>:<wifi>:<card>:<image sensor>" in degrees Celsius */
static void set_zr_temperature(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (!strcmp(value, "off")) {
        s->zr_temp_on = false;
        return;
    }
    int t[4];
    const char *p = value;
    for (unsigned i = 0; i < 4; i++) {
        char *end = NULL;
        double c = g_ascii_strtod(p, &end);
        if (end == p || !(c >= -20 && c <= 120) || *end != (i == 3 ? '\0' : ':')) {
            error_setg(errp, "zr-temperature: \"off\" or four temperatures of -20..120 degrees Celsius, "
                       "processor:wifi:card:sensor");
            return;
        }
        t[i] = (int)lrint(c * 16);
        p = end + 1;
    }
    s->zr_temp[ZR_TEMP_PROCESSOR] = t[0];
    s->zr_temp[ZR_TEMP_WIFI] = t[1];
    s->zr_temp[ZR_TEMP_CARD] = s->zr_temp[ZR_TEMP_CARD2] = t[2];
    s->zr_temp[ZR_TEMP_SENSOR] = t[3];
    s->zr_temp_on = true;
}
