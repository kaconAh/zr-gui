/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Nikon ZR Battery, External/USB-PD Power & Synthetic Thermal Cutout Model.
 *
 * CONFIRMED interface anchors (ZR C2.00):
 *   - Battery record at 0xa03ed1d30 (0x8c B, GUI getter 0x410adddc):
 *       +0x00 valid (u8/u32 = 1)
 *       +0x04 source_type (u32: 0=internal battery, 3..4=external/USB-PD -> B55_PD=101)
 *       +0x08 multi_source (u32: 0=single, 1=multi-battery page)
 *       +0x10 active_source (u32: 0..2)
 *       +0x20 icon_stage (u32: 0..5)
 *       +0x34 charge_pct (u32: 0..100)
 *   - Low-battery threshold in HUD & service interlock: B18_LOW = 15 (battery55.h)
 *   - Low-power interlock flag: 0xa040bcf85 (u8) & config 0x2901
 *   - Auto temperature cutout setting: 0x00001db5 at 0xa040a5164 (0=Standard, 1=High)
 *
 * OPT-IN EXPERIMENTAL state machine (off by default, zr-power-model=on):
 *   - Low battery warning (<=15%) -> critical (<=2%) transitions, external/USB-PD
 *     power indication (+0x04=3), discrete synthetic thermal states (0..3, NOT
 *     degrees Celsius) respecting Standard vs High cutout policy, and clean
 *     termination of active recording + safe clip/card flush handoff.
 *
 * UNMODELLED (HW ONLY — NEVER derive physical runtime or thermal limits here):
 *   - MCU family-4 status body wire bytes (112 B, only body[0]=3 confirmed).
 *   - Real cell voltage, battery health, charging current, or thermal ADC sensors.
 */
#ifndef NIKON_ZR_POWER_H
#define NIKON_ZR_POWER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define ZR_POWER_BATT_RECORD_C200    0xa03ed1d30ULL
#define ZR_POWER_INTERLOCK_C200      0xa040bcf85ULL
#define ZR_POWER_TEMP_CUTOUT_C200    0xa040a5164ULL

#define ZR_POWER_LOW_PCT             15u   /* battery55.h B18_LOW */
#define ZR_POWER_CRITICAL_PCT        2u    /* synthetic critical-shutdown threshold */
#define ZR_POWER_EFFECTIVE_PD        101u  /* battery55.h B55_PD */
#define ZR_POWER_SRC_INTERNAL        0u
#define ZR_POWER_SRC_EXTERNAL_PD     3u    /* battery55.h: ld32(p+4)-3 <= 1 */

typedef enum ZrPowerLevel {
    ZR_PWR_NORMAL   = 0,
    ZR_PWR_WARNING  = 1,
    ZR_PWR_CRITICAL = 2,
} ZrPowerLevel;

typedef enum ZrThermalLevel {
    ZR_THERM_NORMAL   = 0,
    ZR_THERM_WARNING  = 1,
    ZR_THERM_CRITICAL = 2,
} ZrThermalLevel;

typedef enum ZrRecStopPhase {
    ZR_REC_STOP_NONE      = 0,
    ZR_REC_STOP_REQUESTED = 1,
    ZR_REC_STOP_FLUSHING  = 2,
    ZR_REC_STOP_COMPLETE  = 3,
} ZrRecStopPhase;

typedef enum ZrShutdownReason {
    ZR_SHUTDOWN_NONE        = 0,
    ZR_SHUTDOWN_LOW_BATTERY = 1,
    ZR_SHUTDOWN_THERMAL     = 2,
} ZrShutdownReason;

typedef struct ZrPowerState {
    bool enabled;                /* Opt-in experimental state machine */
    bool interlock_ram_write;    /* Opt-in: mirror interlock byte to 0xa040bcf85 */

    uint32_t pct;                /* 0..100 */
    uint32_t icon_stage;         /* 0..5 */
    bool external_pd;            /* External / USB-PD power present */
    uint32_t source_type;        /* 0=internal, 3=external/USB-PD */
    uint32_t effective_pct;      /* 0..100 or 101 (B55_PD) */

    ZrPowerLevel power_level;
    bool low_power_interlock;    /* Matches 0xa040bcf85 / 0x2901 interlock */

    /* Discrete synthetic thermal injection (0..3, NOT physical temperature) */
    uint32_t thermal_step;       /* 0=nominal, 1=elevated, 2=std-cutout, 3=high-cutout */
    bool thermal_cutout_high;    /* Mirrors 0x00001db5: false=Standard, true=High */
    ZrThermalLevel thermal_level;

    /* Active recording clean-stop & safe clip/card flush coordination */
    bool recording_active;
    uint64_t card_unwritten_bytes;
    ZrRecStopPhase rec_stop_phase;
    ZrShutdownReason shutdown_reason;

    /* Transition counters */
    uint64_t warning_transitions;
    uint64_t critical_transitions;
    uint64_t clean_rec_stops;
    uint64_t card_flushes_completed;
} ZrPowerState;

static inline uint32_t zr_power_stage_from_pct(uint32_t pct)
{
    return pct >= 90u ? 5u : pct >= 70u ? 4u : pct >= 50u ? 3u :
           pct >= 30u ? 2u : pct >= 10u ? 1u : 0u;
}

static inline const char *zr_power_level_name(ZrPowerLevel lvl)
{
    switch (lvl) {
    case ZR_PWR_NORMAL:   return "normal";
    case ZR_PWR_WARNING:  return "warning";
    case ZR_PWR_CRITICAL: return "critical";
    default:              return "unknown";
    }
}

static inline const char *zr_thermal_level_name(ZrThermalLevel lvl)
{
    switch (lvl) {
    case ZR_THERM_NORMAL:   return "normal";
    case ZR_THERM_WARNING:  return "warning";
    case ZR_THERM_CRITICAL: return "critical";
    default:                return "unknown";
    }
}

static inline const char *zr_rec_stop_phase_name(ZrRecStopPhase p)
{
    switch (p) {
    case ZR_REC_STOP_NONE:      return "none";
    case ZR_REC_STOP_REQUESTED: return "stop_requested";
    case ZR_REC_STOP_FLUSHING:  return "flushing_card";
    case ZR_REC_STOP_COMPLETE:  return "clean_complete";
    default:                    return "unknown";
    }
}

static inline const char *zr_shutdown_reason_name(ZrShutdownReason r)
{
    switch (r) {
    case ZR_SHUTDOWN_NONE:        return "none";
    case ZR_SHUTDOWN_LOW_BATTERY: return "low_battery";
    case ZR_SHUTDOWN_THERMAL:     return "thermal_cutout";
    default:                      return "unknown";
    }
}

static inline void zr_power_recompute(ZrPowerState *st)
{
    ZrPowerLevel prev_pwr = st->power_level;
    ZrThermalLevel prev_thm = st->thermal_level;

    st->icon_stage = zr_power_stage_from_pct(st->pct);
    st->source_type = st->external_pd ? ZR_POWER_SRC_EXTERNAL_PD : ZR_POWER_SRC_INTERNAL;
    st->effective_pct = st->external_pd ? ZR_POWER_EFFECTIVE_PD : st->pct;

    if (st->external_pd) {
        st->power_level = ZR_PWR_NORMAL;
    } else if (st->pct <= ZR_POWER_CRITICAL_PCT) {
        st->power_level = ZR_PWR_CRITICAL;
    } else if (st->pct <= ZR_POWER_LOW_PCT) {
        st->power_level = ZR_PWR_WARNING;
    } else {
        st->power_level = ZR_PWR_NORMAL;
    }

    st->low_power_interlock = (st->power_level != ZR_PWR_NORMAL);

    /* Discrete synthetic thermal mapping respecting 0x00001db5 (Standard vs High). */
    if (st->thermal_step == 0u) {
        st->thermal_level = ZR_THERM_NORMAL;
    } else if (!st->thermal_cutout_high) {
        st->thermal_level = (st->thermal_step >= 2u) ? ZR_THERM_CRITICAL : ZR_THERM_WARNING;
    } else {
        st->thermal_level = (st->thermal_step >= 3u) ? ZR_THERM_CRITICAL : ZR_THERM_WARNING;
    }

    if ((prev_pwr == ZR_PWR_NORMAL && st->power_level == ZR_PWR_WARNING) ||
        (prev_thm == ZR_THERM_NORMAL && st->thermal_level == ZR_THERM_WARNING)) {
        st->warning_transitions++;
    }
    if ((prev_pwr != ZR_PWR_CRITICAL && st->power_level == ZR_PWR_CRITICAL) ||
        (prev_thm != ZR_THERM_CRITICAL && st->thermal_level == ZR_THERM_CRITICAL)) {
        st->critical_transitions++;
    }

    bool crit_pwr = (st->power_level == ZR_PWR_CRITICAL);
    bool crit_thm = (st->thermal_level == ZR_THERM_CRITICAL);
    if (crit_pwr || crit_thm) {
        st->shutdown_reason = crit_pwr ? ZR_SHUTDOWN_LOW_BATTERY : ZR_SHUTDOWN_THERMAL;
        if (st->recording_active && st->rec_stop_phase == ZR_REC_STOP_NONE) {
            st->rec_stop_phase = ZR_REC_STOP_REQUESTED;
        }
    } else {
        st->shutdown_reason = ZR_SHUTDOWN_NONE;
        if (st->rec_stop_phase == ZR_REC_STOP_COMPLETE) {
            st->rec_stop_phase = ZR_REC_STOP_NONE;
        }
    }
}

static inline void zr_power_init(ZrPowerState *st)
{
    memset(st, 0, sizeof(*st));
    st->pct = 87u;
    st->icon_stage = zr_power_stage_from_pct(st->pct);
    st->effective_pct = st->pct;
}

static inline bool zr_power_set_pct(ZrPowerState *st, uint32_t pct)
{
    if (pct > 100u) {
        return false;
    }
    st->pct = pct;
    zr_power_recompute(st);
    return true;
}

static inline void zr_power_set_external_pd(ZrPowerState *st, bool pd_on)
{
    st->external_pd = pd_on;
    zr_power_recompute(st);
}

static inline bool zr_power_set_thermal(ZrPowerState *st, uint32_t step, bool cutout_high)
{
    if (step > 3u) {
        return false;
    }
    st->thermal_step = step;
    st->thermal_cutout_high = cutout_high;
    zr_power_recompute(st);
    return true;
}

static inline void zr_power_update_recording(ZrPowerState *st, bool recording_active,
                                             uint64_t card_unwritten_bytes)
{
    bool was_rec = st->recording_active;
    st->recording_active = recording_active;
    st->card_unwritten_bytes = card_unwritten_bytes;

    if (st->rec_stop_phase == ZR_REC_STOP_REQUESTED && !recording_active) {
        if (was_rec) {
            st->clean_rec_stops++;
        }
        st->rec_stop_phase = (card_unwritten_bytes == 0u) ?
            ZR_REC_STOP_COMPLETE : ZR_REC_STOP_FLUSHING;
        if (st->rec_stop_phase == ZR_REC_STOP_COMPLETE) {
            st->card_flushes_completed++;
        }
    } else if (st->rec_stop_phase == ZR_REC_STOP_FLUSHING &&
               !recording_active && card_unwritten_bytes == 0u) {
        st->rec_stop_phase = ZR_REC_STOP_COMPLETE;
        st->card_flushes_completed++;
    }
    zr_power_recompute(st);
}

static inline size_t zr_power_format_json(const ZrPowerState *st, char *buf, size_t cap)
{
    int n = snprintf(
        buf, cap,
        "{\"enabled\":%s,\"experimental\":true,"
        "\"pct\":%u,\"icon_stage\":%u,\"external_pd\":%s,"
        "\"source_type\":%u,\"effective_pct\":%u,"
        "\"power_level\":\"%s\",\"low_power_interlock\":%s,\"interlock_ram_write\":%s,"
        "\"thermal_step\":%u,\"thermal_cutout_high\":%s,\"thermal_level\":\"%s\","
        "\"recording_active\":%s,\"card_unwritten_bytes\":%llu,"
        "\"rec_stop_phase\":\"%s\",\"shutdown_reason\":\"%s\","
        "\"warning_transitions\":%llu,\"critical_transitions\":%llu,"
        "\"clean_rec_stops\":%llu,\"card_flushes_completed\":%llu,"
        "\"mcu_family4_decoded\":false,\"thermal_adc_modeled\":false,"
        "\"physical_runtime_valid\":false,\"physical_thermal_valid\":false}",
        st->enabled ? "true" : "false",
        st->pct, st->icon_stage,
        st->external_pd ? "true" : "false",
        st->source_type, st->effective_pct,
        zr_power_level_name(st->power_level),
        st->low_power_interlock ? "true" : "false",
        st->interlock_ram_write ? "true" : "false",
        st->thermal_step,
        st->thermal_cutout_high ? "true" : "false",
        zr_thermal_level_name(st->thermal_level),
        st->recording_active ? "true" : "false",
        (unsigned long long)st->card_unwritten_bytes,
        zr_rec_stop_phase_name(st->rec_stop_phase),
        zr_shutdown_reason_name(st->shutdown_reason),
        (unsigned long long)st->warning_transitions,
        (unsigned long long)st->critical_transitions,
        (unsigned long long)st->clean_rec_stops,
        (unsigned long long)st->card_flushes_completed);
    return n > 0 ? (size_t)n : 0u;
}

#endif /* NIKON_ZR_POWER_H */
