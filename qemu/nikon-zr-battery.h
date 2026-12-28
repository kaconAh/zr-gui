/* SPDX-License-Identifier: GPL-2.0-or-later
 * zr-battery: adjustable battery charge for free-running zrui.
 *
 * The MCU family-4 status body that feeds the firmware's battery record is
 * not decoded yet, so this functional input keeps the record itself filled
 * (ZR C2.00: 0xa03ed1d30, 0x8c bytes, read by GUI getter 0x410adddc):
 *   +0x00 valid, +0x10 source 0..2, +0x20 icon stage 0..5, +0x34 charge %.
 * Written every 200 ms of virtual time once the firmware has marked the record
 * valid, so the LV icon, Setup > Battery info and OSD read the chosen value.
 * Property value: "off" or "<pct>[:<record address>]".
 */
#define ZR_BATTERY_RECORD_C200 0xa03ed1d30ULL

static void zr_battery_tick(void *opaque)
{
    NikonZ9State *s = opaque;
    if (s->zr_battery_on) {
        uint32_t valid = 0;
        uint64_t rec = s->zr_battery_record;
        if (address_space_read(&address_space_memory, rec, MEMTXATTRS_UNSPECIFIED,
                               &valid, 4) == MEMTX_OK && le32_to_cpu(valid) == 1) {
            uint32_t pct = s->zr_battery_pct;
            uint32_t stage = pct >= 90 ? 5 : pct >= 70 ? 4 : pct >= 50 ? 3 :
                             pct >= 30 ? 2 : pct >= 10 ? 1 : 0;
            uint32_t src = 0, cur = 0;
            uint32_t src_type = 0;
            if (s->zr_p2_inited && s->zr_power.enabled) {
                src_type = s->zr_power.source_type;
                uint32_t cut_word = 0;
                if (address_space_read(&address_space_memory, ZR_POWER_TEMP_CUTOUT_C200,
                                       MEMTXATTRS_UNSPECIFIED, &cut_word, 4) == MEMTX_OK) {
                    uint32_t cv = le32_to_cpu(cut_word);
                    if (cv <= 1u && (cv == 1u) != s->zr_power.thermal_cutout_high) {
                        zr_power_set_thermal(&s->zr_power, s->zr_power.thermal_step, cv == 1u);
                    }
                }
                if (s->zr_power.interlock_ram_write) {
                    uint8_t il = s->zr_power.low_power_interlock ? 1u : 0u;
                    address_space_write(&address_space_memory, ZR_POWER_INTERLOCK_C200,
                                        MEMTXATTRS_UNSPECIFIED, &il, 1);
                }
            }
            address_space_read(&address_space_memory, rec + 0x34, MEMTXATTRS_UNSPECIFIED, &cur, 4);
            if (le32_to_cpu(cur) != pct) {
                s->zr_battery_writes++;
            }
            pct = cpu_to_le32(pct);
            stage = cpu_to_le32(stage);
            src_type = cpu_to_le32(src_type);
            address_space_write(&address_space_memory, rec + 0x04, MEMTXATTRS_UNSPECIFIED, &src_type, 4);
            address_space_write(&address_space_memory, rec + 0x10, MEMTXATTRS_UNSPECIFIED, &src, 4);
            address_space_write(&address_space_memory, rec + 0x20, MEMTXATTRS_UNSPECIFIED, &stage, 4);
            address_space_write(&address_space_memory, rec + 0x34, MEMTXATTRS_UNSPECIFIED, &pct, 4);
        }
    }
    timer_mod(s->zr_battery_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 200000000);
}

static char *get_zr_battery(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (!s->zr_battery_on) {
        return g_strdup("off");
    }
    return g_strdup_printf("%d:0x%" PRIx64 " writes=%" PRIu64, s->zr_battery_pct,
                           s->zr_battery_record, s->zr_battery_writes);
}

static void set_zr_battery(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    if (!strcmp(value, "off")) {
        s->zr_battery_on = false;
        return;
    }
    char *end = NULL;
    long pct = strtol(value, &end, 10);
    uint64_t rec = ZR_BATTERY_RECORD_C200;
    if (end && (*end == ':' || *end == '/')) {
        rec = strtoull(end + 1, &end, 0);
    }
    if (pct < 0 || pct > 100 || !end || *end || rec < 0xa00000000ULL || rec > 0xa3fffff00ULL) {
        error_setg(errp, "zr-battery: off | 0..100[:record address]");
        return;
    }
    s->zr_battery_pct = pct;
    s->zr_battery_on = true;
    s->zr_battery_record = rec;
    if (!s->zr_battery_timer) {
        s->zr_battery_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, zr_battery_tick, s);
        timer_mod(s->zr_battery_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 200000000);
    }
}
