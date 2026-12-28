/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Standalone C unit tests for HDMI, USB, and Power/Thermal peripheral models. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../qemu/nikon-zr-hdmi.h"
#include "../qemu/nikon-zr-usb.h"
#include "../qemu/nikon-zr-power.h"

static void test_hdmi_model(void)
{
    ZrHdmiState h;
    char json[1024];

    zr_hdmi_init(&h);
    assert(!h.enabled);
    assert(!h.attached);
    assert(zr_hdmi_hotplug(&h, true) == ZR_HDMI_ERR_DISABLED);
    assert(zr_hdmi_set_mode(&h, ZR_HDMI_RES_1080P) == ZR_HDMI_ERR_DISABLED);

    /* Enable opt-in synthetic sink model */
    h.enabled = true;
    assert(zr_hdmi_hotplug(&h, true) == ZR_HDMI_OK);
    assert(h.attached);
    assert(h.active_mode == ZR_HDMI_RES_2160P); /* Auto picks highest EDID cap */
    assert(!h.fallback_active);
    assert(h.hotplug_events == 1);

    /* Explicit supported mode change */
    assert(zr_hdmi_set_mode(&h, ZR_HDMI_RES_1080P) == ZR_HDMI_OK);
    assert(h.requested_mode == ZR_HDMI_RES_1080P);
    assert(h.active_mode == ZR_HDMI_RES_1080P);
    assert(!h.fallback_active);

    /* Invalid mode code (1 and 8 are invalid per C2.00) */
    assert(zr_hdmi_set_mode(&h, 1u) == ZR_HDMI_ERR_INVALID_MODE);
    assert(zr_hdmi_set_mode(&h, 8u) == ZR_HDMI_ERR_INVALID_MODE);
    assert(h.active_mode == ZR_HDMI_RES_1080P);

    /* Unsupported mode rejection + fallback on 1080p-only EDID sink */
    assert(zr_hdmi_set_edid(&h, ZR_HDMI_EDID_DEFAULT_1080P) == ZR_HDMI_OK);
    assert(zr_hdmi_set_mode(&h, ZR_HDMI_RES_2160P) == ZR_HDMI_ERR_UNSUPPORTED_FALLBACK);
    assert(h.fallback_active);
    assert(h.active_mode == ZR_HDMI_RES_1080P);
    assert(h.unsupported_rejects >= 3);

    /* HDMI TC flag & REC trigger before active REC */
    assert(zr_hdmi_set_tc_flag(&h, 1u) == ZR_HDMI_OK);
    assert(zr_hdmi_set_trigger(&h, 1u) == ZR_HDMI_OK);
    assert(zr_hdmi_tc_output_active(&h));
    assert(!zr_hdmi_rec_trigger_active(&h));

    /* Reaction during active REC */
    zr_hdmi_set_recording(&h, true);
    assert(zr_hdmi_rec_trigger_active(&h));
    assert(zr_hdmi_set_mode(&h, ZR_HDMI_RES_720P) == ZR_HDMI_ERR_REC_LOCKED);
    assert(zr_hdmi_set_tc_flag(&h, 0u) == ZR_HDMI_ERR_REC_LOCKED);
    assert(zr_hdmi_set_trigger(&h, 0u) == ZR_HDMI_ERR_REC_LOCKED);
    assert(zr_hdmi_set_display_opts(&h, 1u, 1u, 1u) == ZR_HDMI_ERR_REC_LOCKED);
    assert(h.rec_locked_rejects == 4);
    assert(h.tc_flag == 1u);
    assert(h.rec_trigger == 1u);

    /* Hotplug detach during REC: drops active output but preserves TC/trigger prefs */
    assert(zr_hdmi_hotplug(&h, false) == ZR_HDMI_OK);
    assert(!h.attached);
    assert(h.active_mode == ZR_HDMI_RES_AUTO);
    assert(h.detached_during_rec);
    assert(!zr_hdmi_tc_output_active(&h));
    assert(h.tc_flag == 1u);

    /* Hotplug re-attach during REC */
    assert(zr_hdmi_hotplug(&h, true) == ZR_HDMI_ERR_UNSUPPORTED_FALLBACK);
    assert(h.attached);
    assert(h.attached_during_rec);
    assert(h.active_mode == ZR_HDMI_RES_1080P);
    assert(zr_hdmi_tc_output_active(&h));

    zr_hdmi_set_recording(&h, false);
    assert(!h.detached_during_rec);
    assert(!h.attached_during_rec);

    /* Explicit physical boundary flags in JSON */
    assert(zr_hdmi_format_json(&h, json, sizeof(json)) > 0);
    assert(strstr(json, "\"experimental\":true") != NULL);
    assert(strstr(json, "\"tmds_transport_modeled\":false") != NULL);
    assert(strstr(json, "\"ddc_i2c_wire_modeled\":false") != NULL);
    assert(strstr(json, "\"cec_hdcp_modeled\":false") != NULL);
}

static void test_usb_model(void)
{
    ZrUsbState u;
    char json[1024];

    zr_usb_init(&u);
    assert(!u.enabled);
    assert(zr_usb_attach(&u, ZR_USB_MODE_DATA) == ZR_USB_ERR_DISABLED);

    u.enabled = true;

    /* Data mode sets fw_update_inhibit, card_lock_inhibit, conn_busy; no PD */
    assert(zr_usb_attach(&u, ZR_USB_MODE_DATA) == ZR_USB_OK);
    assert(u.attached);
    assert(u.data_active);
    assert(!u.pd_active);
    assert(u.fw_update_inhibit);
    assert(u.card_lock_inhibit);
    assert(u.conn_busy);

    /* Detach clears data and inhibits */
    assert(zr_usb_detach(&u) == ZR_USB_OK);
    assert(!u.attached);
    assert(!u.data_active);
    assert(!u.conn_busy);

    /* PD-only mode sets pd_active, does NOT inhibit FW update or lock card */
    assert(zr_usb_attach(&u, ZR_USB_MODE_PD) == ZR_USB_OK);
    assert(u.pd_active);
    assert(!u.data_active);
    assert(!u.fw_update_inhibit);
    assert(!u.card_lock_inhibit);
    assert(!u.conn_busy);

    /* Turning USB-PD preference off clears pd_active */
    assert(zr_usb_set_pd_pref(&u, false) == ZR_USB_OK);
    assert(!u.pd_active);
    assert(zr_usb_set_pd_pref(&u, true) == ZR_USB_OK);
    assert(u.pd_active);

    /* Explicit busy / card-lock inhibit */
    assert(zr_usb_set_inhibit(&u, true, false) == ZR_USB_OK);
    assert(u.fw_update_inhibit);
    assert(u.conn_busy);
    assert(zr_usb_set_inhibit(&u, false, true) == ZR_USB_OK);
    assert(u.card_lock_inhibit);
    assert(u.fw_update_inhibit);
    assert(u.conn_busy);
    assert(zr_usb_set_inhibit(&u, false, false) == ZR_USB_OK);
    assert(!u.conn_busy);

    /* Active REC inhibits USB data takeover while allowing USB-PD */
    assert(zr_usb_detach(&u) == ZR_USB_OK);
    zr_usb_set_recording(&u, true);
    assert(zr_usb_attach(&u, ZR_USB_MODE_DATA_PD) == ZR_USB_ERR_REC_INHIBITED);
    assert(u.rec_data_inhibited);
    assert(!u.data_active);
    assert(u.pd_active);

    /* Ending REC allows data_pd session */
    zr_usb_set_recording(&u, false);
    assert(!u.rec_data_inhibited);
    assert(u.data_active);
    assert(u.pd_active);
    assert(u.conn_busy);

    /* Explicit physical boundary flags in JSON */
    assert(zr_usb_format_json(&u, json, sizeof(json)) > 0);
    assert(strstr(json, "\"experimental\":true") != NULL);
    assert(strstr(json, "\"dwc3_packets_modeled\":false") != NULL);
    assert(strstr(json, "\"phy_electrical_modeled\":false") != NULL);
    assert(strstr(json, "\"usb_pd_bmc_modeled\":false") != NULL);
}

static void test_power_thermal_model(void)
{
    ZrPowerState p;
    char json[1024];

    zr_power_init(&p);
    assert(!p.enabled);
    assert(p.pct == 87u);
    assert(p.icon_stage == 4u);
    assert(p.power_level == ZR_PWR_NORMAL);
    assert(!p.low_power_interlock);

    p.enabled = true;

    /* Invalid pct / thermal step rejected */
    assert(!zr_power_set_pct(&p, 101u));
    assert(!zr_power_set_thermal(&p, 4u, false));

    /* Normal -> Warning (B18_LOW = 15%) */
    assert(zr_power_set_pct(&p, 15u));
    assert(p.power_level == ZR_PWR_WARNING);
    assert(p.low_power_interlock);
    assert(p.warning_transitions == 1);

    /* External USB-PD overrides low battery warning (+0x04=3, B55_PD=101) */
    zr_power_set_external_pd(&p, true);
    assert(p.source_type == ZR_POWER_SRC_EXTERNAL_PD);
    assert(p.effective_pct == ZR_POWER_EFFECTIVE_PD);
    assert(p.power_level == ZR_PWR_NORMAL);
    assert(!p.low_power_interlock);

    /* Unplugging USB-PD at 2% while recording -> Critical + clean REC stop + card flush */
    zr_power_update_recording(&p, true, 16u * 1024u * 1024u);
    assert(zr_power_set_pct(&p, 2u));
    zr_power_set_external_pd(&p, false);
    assert(p.power_level == ZR_PWR_CRITICAL);
    assert(p.low_power_interlock);
    assert(p.shutdown_reason == ZR_SHUTDOWN_LOW_BATTERY);
    assert(p.rec_stop_phase == ZR_REC_STOP_REQUESTED);
    assert(p.critical_transitions == 1);

    /* Camera stops REC, card still has unwritten data -> FLUSHING */
    zr_power_update_recording(&p, false, 4u * 1024u * 1024u);
    assert(p.rec_stop_phase == ZR_REC_STOP_FLUSHING);
    assert(p.clean_rec_stops == 1);
    assert(p.card_flushes_completed == 0);

    /* Card drains to 0 unwritten bytes -> COMPLETE */
    zr_power_update_recording(&p, false, 0u);
    assert(p.rec_stop_phase == ZR_REC_STOP_COMPLETE);
    assert(p.card_flushes_completed == 1);

    /* Recover battery, test discrete synthetic thermal cutout (Standard vs High) */
    assert(zr_power_set_pct(&p, 80u));
    assert(p.power_level == ZR_PWR_NORMAL);
    assert(p.rec_stop_phase == ZR_REC_STOP_NONE);

    /* Standard cutout (0x00001db5=0): step 1=warning, step 2=critical */
    assert(zr_power_set_thermal(&p, 1u, false));
    assert(p.thermal_level == ZR_THERM_WARNING);
    zr_power_update_recording(&p, true, 8u * 1024u * 1024u);
    assert(zr_power_set_thermal(&p, 2u, false));
    assert(p.thermal_level == ZR_THERM_CRITICAL);
    assert(p.shutdown_reason == ZR_SHUTDOWN_THERMAL);
    assert(p.rec_stop_phase == ZR_REC_STOP_REQUESTED);

    /* Clean stop + immediate flush */
    zr_power_update_recording(&p, false, 0u);
    assert(p.rec_stop_phase == ZR_REC_STOP_COMPLETE);
    assert(p.clean_rec_stops == 2);
    assert(p.card_flushes_completed == 2);

    /* High cutout (0x00001db5=1): step 2 is warning (not critical), step 3 is critical */
    assert(zr_power_set_thermal(&p, 2u, true));
    assert(p.thermal_level == ZR_THERM_WARNING);
    assert(p.shutdown_reason == ZR_SHUTDOWN_NONE);
    assert(zr_power_set_thermal(&p, 3u, true));
    assert(p.thermal_level == ZR_THERM_CRITICAL);
    assert(p.shutdown_reason == ZR_SHUTDOWN_THERMAL);

    /* Explicit physical boundary flags in JSON */
    assert(zr_power_format_json(&p, json, sizeof(json)) > 0);
    assert(strstr(json, "\"mcu_family4_decoded\":false") != NULL);
    assert(strstr(json, "\"thermal_adc_modeled\":false") != NULL);
    assert(strstr(json, "\"physical_runtime_valid\":false") != NULL);
    assert(strstr(json, "\"physical_thermal_valid\":false") != NULL);
}

int main(void)
{
    test_hdmi_model();
    test_usb_model();
    test_power_thermal_model();
    puts("test_zr_hdmi_usb_power: PASS");
    return 0;
}
