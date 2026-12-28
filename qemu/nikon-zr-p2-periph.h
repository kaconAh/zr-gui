/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * QEMU QOM glue for opt-in HDMI, USB, and Power/Thermal peripheral models.
 *
 * All three models are OFF by default (zr-hdmi-model=false, zr-usb-model=false,
 * zr-power-model=false) so default emulator behavior is unchanged unless
 * explicitly enabled.
 */
#ifndef NIKON_ZR_P2_PERIPH_H
#define NIKON_ZR_P2_PERIPH_H

static void zr_p2_ensure_init(NikonZ9State *s)
{
    if (!s->zr_p2_inited) {
        zr_hdmi_init(&s->zr_hdmi);
        zr_usb_init(&s->zr_usb);
        zr_power_init(&s->zr_power);
        s->zr_p2_inited = true;
    }
}

/* ---- HDMI QOM properties ---- */

static bool get_zr_hdmi_model(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    zr_p2_ensure_init(s);
    return s->zr_hdmi.enabled;
}

static void set_zr_hdmi_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    zr_p2_ensure_init(s);
    s->zr_hdmi.enabled = value;
    if (!value) {
        s->zr_hdmi.attached = false;
        s->zr_hdmi.active_mode = ZR_HDMI_RES_AUTO;
        s->zr_hdmi.fallback_active = false;
    }
}

static void zr_hdmi_sync_from_guest(NikonZ9State *s)
{
    uint32_t w = 0;
    if (address_space_read(&address_space_memory, ZR_HDMI_BASE_C200,
                           MEMTXATTRS_UNSPECIFIED, &w, 4) == MEMTX_OK) {
        uint32_t res = le32_to_cpu(w);
        if (zr_hdmi_res_valid(res) && !s->zr_hdmi.recording_active) {
            s->zr_hdmi.requested_mode = res;
        }
    }
    if (address_space_read(&address_space_memory, ZR_HDMI_TRIGGER_C200,
                           MEMTXATTRS_UNSPECIFIED, &w, 4) == MEMTX_OK) {
        uint32_t trig = le32_to_cpu(w);
        if (trig <= 1u) {
            s->zr_hdmi.rec_trigger = trig;
        }
    }
    if (address_space_read(&address_space_memory, ZR_HDMI_TC_FLAG_C200,
                           MEMTXATTRS_UNSPECIFIED, &w, 4) == MEMTX_OK) {
        uint32_t tc = le32_to_cpu(w);
        if (tc <= 1u) {
            s->zr_hdmi.tc_flag = tc;
        }
    }
}

static char *get_zr_hdmi_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    char buf[1024];
    zr_p2_ensure_init(s);
    zr_hdmi_format_json(&s->zr_hdmi, buf, sizeof(buf));
    return g_strdup(buf);
}

static void set_zr_hdmi_control(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    zr_p2_ensure_init(s);
    if (!value || !*value) {
        error_setg(errp, "zr-hdmi-control: empty command");
        return;
    }
    if (!strcmp(value, "sync")) {
        zr_hdmi_sync_from_guest(s);
        if (s->zr_hdmi.enabled && s->zr_hdmi.attached) {
            zr_hdmi_resolve_mode(&s->zr_hdmi);
        }
        return;
    }
    if (!strcmp(value, "attach")) {
        ZrHdmiResult r = zr_hdmi_hotplug(&s->zr_hdmi, true);
        if (r == ZR_HDMI_ERR_DISABLED) {
            error_setg(errp, "zr-hdmi-control: enable zr-hdmi-model first");
        }
        return;
    }
    if (!strcmp(value, "detach")) {
        ZrHdmiResult r = zr_hdmi_hotplug(&s->zr_hdmi, false);
        if (r == ZR_HDMI_ERR_DISABLED) {
            error_setg(errp, "zr-hdmi-control: enable zr-hdmi-model first");
        }
        return;
    }
    if (!strncmp(value, "edid=", 5)) {
        char *end = NULL;
        unsigned long mask = strtoul(value + 5, &end, 0);
        if (!end || *end) {
            error_setg(errp, "zr-hdmi-control: bad edid mask");
            return;
        }
        ZrHdmiResult r = zr_hdmi_set_edid(&s->zr_hdmi, (uint32_t)mask);
        if (r == ZR_HDMI_ERR_DISABLED) {
            error_setg(errp, "zr-hdmi-control: enable zr-hdmi-model first");
        }
        return;
    }
    if (!strncmp(value, "mode=", 5)) {
        char *end = NULL;
        unsigned long mode = strtoul(value + 5, &end, 0);
        if (!end || *end) {
            error_setg(errp, "zr-hdmi-control: bad mode");
            return;
        }
        ZrHdmiResult r = zr_hdmi_set_mode(&s->zr_hdmi, (uint32_t)mode);
        if (r == ZR_HDMI_ERR_DISABLED) {
            error_setg(errp, "zr-hdmi-control: enable zr-hdmi-model first");
        } else if (r == ZR_HDMI_ERR_INVALID_MODE) {
            error_setg(errp, "zr-hdmi-control: invalid mode (0 or 2..7)");
        }
        return;
    }
    if (!strncmp(value, "tc=", 3)) {
        unsigned long tc = strtoul(value + 3, NULL, 0);
        ZrHdmiResult r = zr_hdmi_set_tc_flag(&s->zr_hdmi, (uint32_t)tc);
        if (r == ZR_HDMI_ERR_DISABLED) {
            error_setg(errp, "zr-hdmi-control: enable zr-hdmi-model first");
        } else if (r == ZR_HDMI_ERR_INVALID_MODE) {
            error_setg(errp, "zr-hdmi-control: tc must be 0 or 1");
        }
        return;
    }
    if (!strncmp(value, "trigger=", 8)) {
        unsigned long trig = strtoul(value + 8, NULL, 0);
        ZrHdmiResult r = zr_hdmi_set_trigger(&s->zr_hdmi, (uint32_t)trig);
        if (r == ZR_HDMI_ERR_DISABLED) {
            error_setg(errp, "zr-hdmi-control: enable zr-hdmi-model first");
        } else if (r == ZR_HDMI_ERR_INVALID_MODE) {
            error_setg(errp, "zr-hdmi-control: trigger must be 0 or 1");
        }
        return;
    }
    if (!strncmp(value, "rec=", 4)) {
        zr_hdmi_set_recording(&s->zr_hdmi, value[4] == '1');
        return;
    }
    error_setg(errp, "zr-hdmi-control: unknown command '%s'", value);
}

/* ---- USB QOM properties ---- */

static bool get_zr_usb_model(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    zr_p2_ensure_init(s);
    return s->zr_usb.enabled;
}

static void set_zr_usb_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    zr_p2_ensure_init(s);
    s->zr_usb.enabled = value;
    if (!value) {
        s->zr_usb.attached = false;
        s->zr_usb.mode = ZR_USB_MODE_NONE;
        s->zr_usb.explicit_busy = false;
        s->zr_usb.explicit_card_lock = false;
        zr_usb_recompute(&s->zr_usb);
    }
}

static char *get_zr_usb_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    char buf[1024];
    zr_p2_ensure_init(s);
    zr_usb_format_json(&s->zr_usb, buf, sizeof(buf));
    return g_strdup(buf);
}

static void set_zr_usb_control(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    zr_p2_ensure_init(s);
    if (!value || !*value) {
        error_setg(errp, "zr-usb-control: empty command");
        return;
    }
    if (!strcmp(value, "detach")) {
        ZrUsbResult r = zr_usb_detach(&s->zr_usb);
        if (r == ZR_USB_ERR_DISABLED) {
            error_setg(errp, "zr-usb-control: enable zr-usb-model first");
        }
        return;
    }
    if (!strncmp(value, "attach:", 7)) {
        const char *m = value + 7;
        ZrUsbMode mode = ZR_USB_MODE_NONE;
        if (!strcmp(m, "data")) {
            mode = ZR_USB_MODE_DATA;
        } else if (!strcmp(m, "pd")) {
            mode = ZR_USB_MODE_PD;
        } else if (!strcmp(m, "data_pd")) {
            mode = ZR_USB_MODE_DATA_PD;
        } else {
            error_setg(errp, "zr-usb-control: mode must be data, pd, or data_pd");
            return;
        }
        ZrUsbResult r = zr_usb_attach(&s->zr_usb, mode);
        if (r == ZR_USB_ERR_DISABLED) {
            error_setg(errp, "zr-usb-control: enable zr-usb-model first");
        }
        return;
    }
    if (!strncmp(value, "pd-pref=", 8)) {
        ZrUsbResult r = zr_usb_set_pd_pref(&s->zr_usb, value[8] == '1');
        if (r == ZR_USB_ERR_DISABLED) {
            error_setg(errp, "zr-usb-control: enable zr-usb-model first");
        }
        return;
    }
    if (!strncmp(value, "busy=", 5)) {
        ZrUsbResult r = zr_usb_set_inhibit(&s->zr_usb, value[5] == '1',
                                           s->zr_usb.explicit_card_lock);
        if (r == ZR_USB_ERR_DISABLED) {
            error_setg(errp, "zr-usb-control: enable zr-usb-model first");
        }
        return;
    }
    if (!strncmp(value, "card-lock=", 10)) {
        ZrUsbResult r = zr_usb_set_inhibit(&s->zr_usb, s->zr_usb.explicit_busy,
                                           value[10] == '1');
        if (r == ZR_USB_ERR_DISABLED) {
            error_setg(errp, "zr-usb-control: enable zr-usb-model first");
        }
        return;
    }
    if (!strncmp(value, "rec=", 4)) {
        zr_usb_set_recording(&s->zr_usb, value[4] == '1');
        return;
    }
    error_setg(errp, "zr-usb-control: unknown command '%s'", value);
}

/* ---- Power / Battery / Synthetic Thermal QOM properties ---- */

static bool get_zr_power_model(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    zr_p2_ensure_init(s);
    return s->zr_power.enabled;
}

static void set_zr_power_model(Object *obj, bool value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    zr_p2_ensure_init(s);
    s->zr_power.enabled = value;
    if (value) {
        zr_power_set_pct(&s->zr_power, (uint32_t)(s->zr_battery_on ? s->zr_battery_pct : 87));
    }
}

static char *get_zr_power_state(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    char buf[1024];
    zr_p2_ensure_init(s);
    zr_power_format_json(&s->zr_power, buf, sizeof(buf));
    return g_strdup(buf);
}

static void set_zr_power_control(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    zr_p2_ensure_init(s);
    if (!value || !*value) {
        error_setg(errp, "zr-power-control: empty command");
        return;
    }
    if (!s->zr_power.enabled) {
        error_setg(errp, "zr-power-control: enable zr-power-model first");
        return;
    }
    if (!strncmp(value, "pct=", 4)) {
        char *end = NULL;
        long pct = strtol(value + 4, &end, 10);
        if (!end || *end || pct < 0 || pct > 100) {
            error_setg(errp, "zr-power-control: pct must be 0..100");
            return;
        }
        zr_power_set_pct(&s->zr_power, (uint32_t)pct);
        s->zr_battery_pct = (int)pct;
        return;
    }
    if (!strncmp(value, "pd=", 3)) {
        zr_power_set_external_pd(&s->zr_power, value[3] == '1');
        return;
    }
    if (!strncmp(value, "thermal=", 8)) {
        char *end = NULL;
        unsigned long step = strtoul(value + 8, &end, 10);
        if (!end || *end || step > 3u) {
            error_setg(errp, "zr-power-control: thermal step must be 0..3");
            return;
        }
        zr_power_set_thermal(&s->zr_power, (uint32_t)step, s->zr_power.thermal_cutout_high);
        return;
    }
    if (!strncmp(value, "cutout=", 7)) {
        if (!strcmp(value + 7, "std")) {
            zr_power_set_thermal(&s->zr_power, s->zr_power.thermal_step, false);
        } else if (!strcmp(value + 7, "high")) {
            zr_power_set_thermal(&s->zr_power, s->zr_power.thermal_step, true);
        } else {
            error_setg(errp, "zr-power-control: cutout must be std or high");
        }
        return;
    }
    if (!strncmp(value, "interlock-ram=", 14)) {
        s->zr_power.interlock_ram_write = (value[14] == '1');
        return;
    }
    if (!strncmp(value, "rec=", 4)) {
        bool active = (value[4] == '1');
        uint64_t unw = s->zr_power.card_unwritten_bytes;
        const char *sep = strchr(value + 4, ':');
        if (sep) {
            unw = strtoull(sep + 1, NULL, 10);
        }
        zr_power_update_recording(&s->zr_power, active, unw);
        return;
    }
    if (!strcmp(value, "flush-done")) {
        zr_power_update_recording(&s->zr_power, false, 0u);
        return;
    }
    error_setg(errp, "zr-power-control: unknown command '%s'", value);
}

#endif /* NIKON_ZR_P2_PERIPH_H */
