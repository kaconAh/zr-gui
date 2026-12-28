/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Opt-in runtime faults of the ZR microSD slot (zr-sd-card=on,zr-sd-fault-model=on).
 * Without the model nothing here is reachable: no extra region, IRQ or timer.
 *
 * What the original C2.00 driver reads (MAIN):
 *  - card detect = inverted bit0 of 0x17a0000c (40291648), polled by the drive
 *    table entry 402eb71c and tested again when the slot is opened (40292878);
 *  - card-detect interrupt = GIC INTID 0x8a, ISR 402be078: ten channel words at
 *    0x17a01000 + 4*n with two W1C flags each. Channel 1 is the microSD slot
 *    (callback 40290f14, installed by 40290ef0): flag 0 makes it switch off the
 *    card supply and the slot (0x17a00008 = 0). It ignores flag 1;
 *  - the SDHCI ISR 40292430 takes insert/remove, transfer complete and the
 *    error bits of +0x30 and mirrors them for the waiting task (40293600).
 * The flag raised on insertion is unknown, so insertion raises none.
 *
 * Runtime property zr-sd-fault: writes take one command, reads return JSON.
 *   remove | insert[:IMAGE]
 *   write-error:crc|timeout[:COUNT[:AFTER[:LBA_MIN[:LBA_MAX]]]] (COUNT 0 = until clear,
 *     AFTER matching writes succeed first)
 *   slow:KIB_PER_S[:LATENCY_US] (guest time) | clear
 */
#ifndef NIKON_ZR_SD_FAULT_H
#define NIKON_ZR_SD_FAULT_H

#include "nikon-zr-card-cache.h"
#include "block/block_int-common.h"
#include "qapi/qapi-commands-block.h"
#include "qobject/qdict.h"
#include "qemu/crc32c.h"
#include "qemu/main-loop.h"

#define ZR_SD_CD_INTID          0x8a
#define ZR_SD_CD_BASE           0x17a01000
#define ZR_SD_CD_CHANNELS       10
#define ZR_SD_CD_SLOT           1

/* SD Host Controller register bits (hw/sd/sdhci-internal.h is private). */
#define ZR_SDHC_TRNS_DMA        0x0001
#define ZR_SDHC_NIS_TRSCMP      0x0002
#define ZR_SDHC_NIS_WBUFRDY     0x0010
#define ZR_SDHC_NIS_ERR         0x8000
#define ZR_SDHC_EIS_DATATIMEOUT 0x0010
#define ZR_SDHC_EIS_DATACRC     0x0020
#define ZR_SDHC_DATA_INHIBIT    0x00000002
#define ZR_SDHC_DAT_ACTIVE      0x00000004
#define ZR_SDHC_DOING_WRITE     0x00000100
#define ZR_SDHC_SPACE_AVAILABLE 0x00000400
#define ZR_SDHC_DAT0_LEVEL      0x00100000

typedef struct ZRSdFault {
    MemoryRegion cd;
    uint32_t cd_word[ZR_SD_CD_CHANNELS];
    qemu_irq cd_irq, sd_irq;
    BlockBackend *blk;
    char *image;
    char *drive;
    /* injected write errors */
    uint16_t error_bit, pending_error;
    uint32_t error_left;            /* 0 with error_bit set = until cleared */
    uint64_t error_after;           /* matching writes let through first */
    uint64_t error_lba_min, error_lba_max;
    QEMUTimer *error_timer;
    /* slow card: transfer complete held back in guest time */
    uint64_t slow_kib_s, slow_latency_us;
    bool busy;
    QEMUTimer *busy_timer;
    /* evidence */
    uint32_t asked;             /* block count of the last write command */
    uint64_t removals, insertions, cd_irqs, cd_irq_acks, aborted_transfers;
    uint64_t write_cmds, write_blocks, errors, held, held_ns;
    uint32_t last_write_lba, last_error_lba;
} ZRSdFault;

static ZRSdFault zr_sdf;

static SDHCIState *zr_sdf_hc(NikonZ9State *s)
{
    return SYSBUS_SDHCI(s->zr_sdhci);
}

static bool zr_sdf_present(NikonZ9State *s)
{
    return blk_is_inserted(zr_sdf.blk);
}

/* One line per intervention: guest time, command, LBA, requested and really
 * written blocks, SDHCI error bits (0x10 data timeout, 0x20 data CRC). */
static void zr_sdf_log(const char *what, unsigned cmd, uint32_t lba, uint32_t asked,
                       uint32_t written, unsigned errint)
{
    fprintf(stderr, "ZR_SD fault t_ns=%" PRId64 " %s cmd=%u lba=%u blocks=%u written=%u "
            "errint=0x%x\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), what, cmd, lba, asked,
            written, errint);
}

static void zr_sdf_update_irq(NikonZ9State *s)
{
    SDHCIState *hc = zr_sdf_hc(s);
    uint16_t normal = hc->norintsts;

    if (zr_sdf.busy) {
        normal &= ~ZR_SDHC_NIS_TRSCMP;
    }
    qemu_set_irq(zr_sdf.sd_irq, (normal & hc->norintsigen) ||
                                (hc->errintsts & hc->errintsigen));
}

static void zr_sdf_sdhci_irq(void *opaque, int n, int level)
{
    zr_sdf_update_irq(opaque);
}

static void zr_sdf_raise_error(void *opaque)
{
    NikonZ9State *s = opaque;
    SDHCIState *hc = zr_sdf_hc(s);
    uint16_t bit = zr_sdf.pending_error & hc->errintstsen;

    zr_sdf.pending_error = 0;
    if (bit) {
        hc->errintsts |= bit;
        hc->norintsts |= ZR_SDHC_NIS_ERR;
    }
    zr_sdf_update_irq(s);
}

static void zr_sdf_busy_end(void *opaque)
{
    zr_sdf.busy = false;
    zr_sdf_update_irq(opaque);
}

static uint64_t zr_sdf_filter_read(NikonZ9State *s, hwaddr addr, unsigned size, uint64_t v)
{
    if (!zr_sdf.busy || addr >= 0x34) {
        return v;
    }
    if (addr <= 0x30 && addr + size > 0x30) {
        v &= ~((uint64_t)ZR_SDHC_NIS_TRSCMP << ((0x30 - addr) * 8));
    } else if ((addr & ~3) == 0x24) {
        unsigned sh = (addr & 3) * 8;
        uint32_t set = ZR_SDHC_DATA_INHIBIT | ZR_SDHC_DAT_ACTIVE | ZR_SDHC_DOING_WRITE;
        v = (v | (set >> sh)) & ~(uint64_t)(ZR_SDHC_DAT0_LEVEL >> sh);
        v &= size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1;
    }
    return v;
}

static void zr_sdf_dispatch(NikonZ9State *s, hwaddr addr, uint64_t v, unsigned size)
{
    memory_region_dispatch_write(zr_sd_sdhci_mr(s), addr, v, size_memop(size),
                                 MEMTXATTRS_UNSPECIFIED);
}

/* Is this write the one to fail? Counts down matching writes let through. */
static bool zr_sdf_error_due(uint32_t lba)
{
    if (!zr_sdf.error_bit || lba < zr_sdf.error_lba_min || lba > zr_sdf.error_lba_max) {
        return false;
    }
    if (zr_sdf.error_after) {
        zr_sdf.error_after--;
        return false;
    }
    return true;
}

/* CMD24/25 argument: a block number, but a byte address on cards up to 2 GiB
 * (SDSC, the same limit as hw/sd/sd.c). Everything here reports blocks. */
static uint32_t zr_sdf_lba(uint32_t argument)
{
    return blk_getlength(zr_sdf.blk) > 2 * GiB ? argument : argument / 512;
}

/* Forward one SDHCI register write, with the armed fault applied to CMD24/25. */
static void zr_sdf_write(NikonZ9State *s, hwaddr addr, uint64_t v, unsigned size)
{
    SDHCIState *hc = zr_sdf_hc(s);
    unsigned cmd = addr <= 0x0f && addr + size > 0x0f ? (v >> ((0x0f - addr) * 8)) & 0x3f : 0;
    uint32_t blocks = cmd == 25 ? hc->blkcnt : 1;
    uint32_t lba;

    if (addr <= 0x2f && addr + size > 0x2f && (v >> ((0x2f - addr) * 8)) & 5) {
        /* software reset for all / the DAT line ends a held or failed transfer */
        timer_del(zr_sdf.error_timer);
        timer_del(zr_sdf.busy_timer);
        zr_sdf.pending_error = 0;
        zr_sdf.busy = false;
    }
    if (zr_sdf.busy && addr <= 0x30 && addr + size > 0x30) {
        v &= ~((uint64_t)ZR_SDHC_NIS_TRSCMP << ((0x30 - addr) * 8));
    }
    if (cmd != 24 && cmd != 25) {
        zr_sdf_dispatch(s, addr, v, size);
        return;
    }
    zr_sdf.write_cmds++;
    zr_sdf.asked = blocks;
    zr_sdf.last_write_lba = lba = zr_sdf_lba(hc->argument);
    if (!zr_sdf_error_due(lba)) {
        zr_sdf.write_blocks += blocks;
        if (zr_sdf.slow_kib_s || zr_sdf.slow_latency_us) {
            uint64_t ns = zr_sdf.slow_latency_us * 1000;
            if (zr_sdf.slow_kib_s) {
                ns += (uint64_t)blocks * 512 * NANOSECONDS_PER_SECOND / (zr_sdf.slow_kib_s * KiB);
            }
            zr_sdf.busy = true;        /* on the image, not yet acknowledged */
            zr_sdf.held++;
            zr_sdf.held_ns += ns;
            zr_sdf_log("slow", cmd, lba, blocks, blocks, 0);
            timer_mod(zr_sdf.busy_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
        }
        zr_sdf_dispatch(s, addr, v, size);
        return;
    }
    /* The card accepts the command (normal response), then the data phase
     * fails: no block reaches the card, ACMD22 reports 0 written blocks and
     * the host controller ends with a data CRC / data timeout error. */
    if (addr <= 0x0c) {
        v &= ~((uint64_t)ZR_SDHC_TRNS_DMA << ((0x0c - addr) * 8));
    } else {
        hc->trnmod &= ~ZR_SDHC_TRNS_DMA;
    }
    zr_sdf_dispatch(s, addr, v, size);
    hc->prnsts &= ~ZR_SDHC_SPACE_AVAILABLE;
    hc->norintsts &= ~ZR_SDHC_NIS_WBUFRDY;
    zr_sdf_update_irq(s);
    zr_sdf.errors++;
    zr_sdf.last_error_lba = lba;
    zr_sdf.pending_error = zr_sdf.error_bit;
    zr_sdf_log("write-error", cmd, lba, blocks, 0, zr_sdf.error_bit);
    /* CRC status arrives after the first block, the timeout after 100 ms. */
    timer_mod(zr_sdf.error_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (zr_sdf.error_bit == ZR_SDHC_EIS_DATACRC ? 20 * SCALE_US : 100 * SCALE_MS));
    if (zr_sdf.error_left && !--zr_sdf.error_left) {
        zr_sdf.error_bit = 0;
    }
}

static uint64_t zr_sdf_cd_read(void *opaque, hwaddr addr, unsigned size)
{
    return addr / 4 < ZR_SD_CD_CHANNELS ? zr_sdf.cd_word[addr / 4] : 0;
}

static void zr_sdf_cd_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    bool any = false;

    if (addr / 4 < ZR_SD_CD_CHANNELS) {
        uint32_t *w = &zr_sdf.cd_word[addr / 4];
        zr_sdf.cd_irq_acks += !!(*w & v & 3);
        *w = (v & ~3u) | (*w & ~v & 3);
    }
    for (unsigned i = 0; i < ZR_SD_CD_CHANNELS; i++) {
        any |= zr_sdf.cd_word[i] & 3;
    }
    qemu_set_irq(zr_sdf.cd_irq, any);
}

static const MemoryRegionOps zr_sdf_cd_ops = {
    .read = zr_sdf_cd_read,
    .write = zr_sdf_cd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void zr_sdf_remove(NikonZ9State *s, Error **errp)
{
    SDHCIState *hc = zr_sdf_hc(s);
    Error *err = NULL;
    unsigned cmd = hc->cmdreg >> 8;
    bool active = hc->prnsts & ZR_SDHC_DATA_INHIBIT || zr_sdf.busy || zr_sdf.pending_error;
    uint32_t lba = active && zr_sdf_present(s) ? zr_sdf_lba(hc->argument) : 0;
    uint32_t asked = cmd == 24 || cmd == 25 ? zr_sdf.asked : hc->blkcnt;
    uint32_t written = zr_sdf.busy ? asked : cmd == 25 && !zr_sdf.pending_error &&
                       hc->blkcnt <= asked ? asked - hc->blkcnt : 0;

    if (!zr_sdf_present(s)) {
        error_setg(errp, "microSD is already removed");
        return;
    }
    /* Standard removable-media path: blk eject -> sd_cardchange -> SDHCI
     * present state, removal interrupt, bus power and clock off. */
    qmp_eject(zr_sdf.drive, NULL, true, true, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }
    zr_sdf.removals++;
    zr_sdf_log(active ? "remove-during-transfer" : "remove", cmd, lba,
               active ? asked : 0, active ? written : 0, active ? ZR_SDHC_EIS_DATATIMEOUT : 0);
    if (active) {
        /* Nobody answers the data phase any more. */
        timer_del(hc->transfer_timer);
        timer_del(zr_sdf.busy_timer);
        zr_sdf.busy = false;
        zr_sdf.aborted_transfers++;
        zr_sdf.pending_error = ZR_SDHC_EIS_DATATIMEOUT;
        timer_mod(zr_sdf.error_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * SCALE_MS);
    }
    zr_sdf.cd_word[ZR_SD_CD_SLOT] |= 1;
    zr_sdf.cd_irqs++;
    qemu_set_irq(zr_sdf.cd_irq, 1);
}

static void zr_sdf_insert(NikonZ9State *s, const char *image, Error **errp)
{
    Error *err = NULL;

    if (zr_sdf_present(s)) {
        error_setg(errp, "microSD is already inserted");
        return;
    }
    if (image && *image) {
        g_free(zr_sdf.image);
        zr_sdf.image = g_strdup(image);
    }
    qmp_blockdev_change_medium(zr_sdf.drive, NULL, zr_sdf.image, "raw", false, false,
                               false, 0, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }
    zr_sdf.insertions++;
    zr_sdf_log("insert", 0, 0, 0, 0, 0);
}

static void zr_sdf_set(Object *obj, const char *value, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);
    g_auto(GStrv) arg = g_strsplit(value, ":", 6);
    unsigned n = g_strv_length(arg);
    uint64_t a = 0, b = 0, lo = 0, hi = UINT32_MAX;

    if (!s->zr_sd_fault_model || !s->zr_sdhci) {
        error_setg(errp, "zr-sd-fault requires a realized zr-sd-card=on,zr-sd-fault-model=on");
        return;
    }
    if (!strcmp(value, "remove")) {
        zr_sdf_remove(s, errp);
    } else if (g_str_has_prefix(value, "insert") && (!value[6] || value[6] == ':')) {
        zr_sdf_insert(s, value[6] ? value + 7 : NULL, errp);
    } else if (!strcmp(value, "clear")) {
        zr_sdf.error_bit = 0;
        zr_sdf.error_left = 0;
        zr_sdf.slow_kib_s = zr_sdf.slow_latency_us = 0;
    } else if (n >= 2 && !strcmp(arg[0], "write-error") &&
               (!strcmp(arg[1], "crc") || !strcmp(arg[1], "timeout")) &&
               (n < 3 || (!qemu_strtou64(arg[2], NULL, 10, &a) && a <= UINT32_MAX)) &&
               (n < 4 || !qemu_strtou64(arg[3], NULL, 10, &b)) &&
               (n < 5 || !qemu_strtou64(arg[4], NULL, 10, &lo)) &&
               (n < 6 || !qemu_strtou64(arg[5], NULL, 10, &hi)) && lo <= hi) {
        zr_sdf.error_left = a;
        zr_sdf.error_after = b;
        zr_sdf.error_lba_min = lo;
        zr_sdf.error_lba_max = hi;
        zr_sdf.error_bit = arg[1][0] == 'c' ? ZR_SDHC_EIS_DATACRC : ZR_SDHC_EIS_DATATIMEOUT;
    } else if (n >= 2 && n <= 3 && !strcmp(arg[0], "slow") && !qemu_strtou64(arg[1], NULL, 10, &a) &&
               a <= 1u << 30 && (n < 3 || (!qemu_strtou64(arg[2], NULL, 10, &b) && b <= 60000000)) &&
               (a || b)) {
        zr_sdf.slow_kib_s = a;
        zr_sdf.slow_latency_us = b;
    } else {
        error_setg(errp, "zr-sd-fault: unknown command '%s'", value);
    }
}

static char *zr_sdf_get(Object *obj, Error **errp)
{
    NikonZ9State *s = NIKON_Z9_LAB(obj);

    if (!s->zr_sd_fault_model || !s->zr_sdhci) {
        return g_strdup("{\"enabled\":false}");
    }
    SDHCIState *hc = zr_sdf_hc(s);
    return g_strdup_printf(
        "{\"enabled\":true,\"present\":%s,\"write_error\":\"%s\",\"write_errors_left\":%u,"
        "\"write_error_after\":%" PRIu64 ",\"write_error_lba\":[%" PRIu64 ",%" PRIu64 "],"
        "\"slow_kib_s\":%" PRIu64 ",\"slow_latency_us\":%" PRIu64 ",\"busy\":%s,"
        "\"removals\":%" PRIu64 ",\"insertions\":%" PRIu64 ",\"cd_irqs\":%" PRIu64
        ",\"cd_irq_acks\":%" PRIu64 ",\"aborted_transfers\":%" PRIu64
        ",\"write_cmds\":%" PRIu64 ",\"write_blocks\":%" PRIu64 ",\"injected_errors\":%" PRIu64
        ",\"held_writes\":%" PRIu64 ",\"held_ms\":%" PRIu64
        ",\"last_write_lba\":%u,\"last_error_lba\":%u,\"slot_switch\":%u,\"cd_config\":%u,"
        "\"sdhci_present_state\":%u,\"sdhci_status\":%u,\"guest_ns\":%" PRId64 "}",
        zr_sdf_present(s) ? "true" : "false",
        !zr_sdf.error_bit ? "" : zr_sdf.error_bit == ZR_SDHC_EIS_DATACRC ? "crc" : "timeout",
        zr_sdf.error_left, zr_sdf.error_after, zr_sdf.error_lba_min, zr_sdf.error_lba_max,
        zr_sdf.slow_kib_s, zr_sdf.slow_latency_us,
        zr_sdf.busy ? "true" : "false", zr_sdf.removals, zr_sdf.insertions, zr_sdf.cd_irqs,
        zr_sdf.cd_irq_acks, zr_sdf.aborted_transfers, zr_sdf.write_cmds, zr_sdf.write_blocks,
        zr_sdf.errors, zr_sdf.held, zr_sdf.held_ns / SCALE_MS, zr_sdf.last_write_lba,
        zr_sdf.last_error_lba, s->zr_control1782_config[4], s->zr_control1782_config[3],
        hc->prnsts, hc->norintsts | (uint32_t)hc->errintsts << 16,
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

/*
 * CFexpress exchange in standby (property zr-cfe-media: "remove", "insert[:IMAGE]").
 * The firmware's only presence input is bit1 of 0x17a00034 + 8 * port (ZR 4028fd30,
 * port 2 for this slot). The NVMe endpoint stays on the link; its medium is
 * detached, so a late access fails, and the next image must have the same size
 * because the namespace was built for it.
 */
static struct { bool absent; uint64_t reads, size, cache_mb; char *image; } zr_cfe;

static bool zr_cfe_absent(NikonZ9State *s)
{
    zr_cfe.reads++;
    return zr_cfe.absent;
}

static char *zr_cfe_get(Object *obj, Error **errp)
{
    BlockBackend *blk = blk_by_name("card");

    return g_strdup_printf("{\"present\":%s,\"medium\":%s,\"present_reads\":%" PRIu64 "}",
                           zr_cfe.absent ? "false" : "true",
                           blk && blk_bs(blk) ? "true" : "false", zr_cfe.reads);
}

/*
 * The first 128 bytes of the VIDEO dispatch function are common to C2.00
 * and C1.11 at different addresses (tools/zr/c200-address-map.json).
 * Identify the layout, not the filename. Only a positive C1.11 match
 * permits the old exchange behaviour without reading C2.00 RAM.
 */
static bool zr_cfe_standby(Error **errp)
{
    uint8_t code[128];
    uint32_t recorder, flags, button;

    if (address_space_read(&address_space_memory, 0x40f74100,
                           MEMTXATTRS_UNSPECIFIED, code, sizeof(code)) != MEMTX_OK) {
        goto unavailable;
    }
    if (crc32c(UINT32_MAX, code, sizeof(code)) != 0x17543b33) {
        if (address_space_read(&address_space_memory, 0x40f729cc,
                               MEMTXATTRS_UNSPECIFIED, code, sizeof(code)) == MEMTX_OK &&
            crc32c(UINT32_MAX, code, sizeof(code)) == 0x17543b33) {
            return true;
        }
        goto unavailable;
    }

    /* C2.00: tests/live_short_rec.py and zrui/server.py. STOPPING (7)
     * can outlast the LCD indication. Require all three idle indicators. */
    if (address_space_read(&address_space_memory, 0xa0544ea6cULL,
                           MEMTXATTRS_UNSPECIFIED, &recorder, 4) != MEMTX_OK ||
        address_space_read(&address_space_memory, 0xa03ee2718ULL,
                           MEMTXATTRS_UNSPECIFIED, &flags, 4) != MEMTX_OK ||
        address_space_read(&address_space_memory, 0xa02830f88ULL,
                           MEMTXATTRS_UNSPECIFIED, &button, 4) != MEMTX_OK) {
        goto unavailable;
    }
    if (recorder || (le32_to_cpu(flags) & 0x10) || button) {
        error_setg(errp, "zr-cfe-media requires recorder standby "
                   "(recorder=%u flags=%#x button=%u)", le32_to_cpu(recorder),
                   le32_to_cpu(flags), le32_to_cpu(button));
        return false;
    }
    return true;

unavailable:
    error_setg(errp, "zr-cfe-media cannot verify recorder standby");
    return false;
}

static void zr_cfe_exchange(BlockBackend *blk, const char *value, Error **errp)
{
    BlockDriverState *bs;
    Error *err = NULL;

    if (!strcmp(value, "remove")) {
        if (!blk_bs(blk)) {
            error_setg(errp, "CFexpress is already removed");
            return;
        }
        blk_drain(blk);
        blk_flush(blk);
        g_free(zr_cfe.image);
        zr_cfe.cache_mb = zr_card_cache ? zr_card_cache->limit / MiB : 0;
        zr_cfe.image = g_strdup(zr_card_cache ? blk_bs(blk)->file->bs->filename : blk_bs(blk)->filename);
        zr_cfe.size = blk_getlength(blk);
        blk_remove_bs(blk);
        zr_cfe.absent = true;
    } else if (g_str_has_prefix(value, "insert") && (!value[6] || value[6] == ':')) {
        QDict *options;

        if (blk_bs(blk)) {
            error_setg(errp, "CFexpress is already inserted");
            return;
        }
        options = qdict_new();
        if (zr_cfe.cache_mb) {
            qdict_put_str(options, "driver", "zr-card-cache");
            qdict_put_int(options, "limit-mb", zr_cfe.cache_mb);
            qdict_put_str(options, "file.driver", "file");
            qdict_put_str(options, "file.cache.no-flush", "on");
            qdict_put_str(options, "file.filename", value[6] ? value + 7 : zr_cfe.image);
        } else {
            qdict_put_str(options, "driver", "raw");
        }
        bs = bdrv_open(zr_cfe.cache_mb ? NULL : value[6] ? value + 7 : zr_cfe.image, NULL, options,
                       BDRV_O_RDWR, errp);
        if (!bs) {
            return;
        }
        if (bdrv_getlength(bs) != zr_cfe.size) {
            error_setg(errp, "the inserted CFexpress image must have the same size");
        } else if (blk_insert_bs(blk, bs, &err) < 0) {
            error_propagate(errp, err);
        } else {
            zr_cfe.absent = false;
        }
        bdrv_unref(bs);
    } else {
        error_setg(errp, "zr-cfe-media: unknown command '%s'", value);
    }
}

static void zr_cfe_set(Object *obj, const char *value, Error **errp)
{
    BlockBackend *blk = blk_by_name("card");
    static bool exchanging;
    bool running = runstate_is_running();

    if (!NIKON_Z9_LAB(obj)->zr_sd_fault_model || !blk) {
        error_setg(errp, "zr-cfe-media requires zr-sd-fault-model=on and a CFexpress drive");
        return;
    }
    if (!bql_locked() || qemu_in_vcpu_thread() || exchanging ||
        (!running && !runstate_check(RUN_STATE_PAUSED))) {
        error_setg(errp, "zr-cfe-media requires a running or paused VM and an idle monitor");
        return;
    }

    /* In-band QMP holds the BQL but TCG can still execute guest RAM
     * accesses. Park the vCPUs through drain/open and the actual swap.
     * Block nested exchanges if block I/O re-enters the main loop. */
    exchanging = true;
    if (running) {
        pause_all_vcpus();
    }
    if (running != runstate_is_running()) {
        error_setg(errp, "zr-cfe-media: VM state changed");
    } else if (zr_cfe_standby(errp)) {
        zr_cfe_exchange(blk, value, errp);
    }
    if (running) {
        resume_all_vcpus();
    }
    exchanging = false;
}

static void zr_sdf_init(NikonZ9State *s, MemoryRegion *mem, DeviceState *gic, BlockBackend *blk)
{
    zr_sdf.blk = blk;
    zr_sdf.drive = g_strdup(blk_name(blk));
    zr_sdf.image = g_strdup(blk_bs(blk)->filename);
    zr_sdf.cd_irq = qdev_get_gpio_in(gic, ZR_SD_CD_INTID - 32);
    zr_sdf.sd_irq = qdev_get_gpio_in(gic, ZR_SD_SDHCI_INTID - 32);
    sysbus_connect_irq(SYS_BUS_DEVICE(s->zr_sdhci), 0,
                       qemu_allocate_irq(zr_sdf_sdhci_irq, s, 0));
    zr_sdf.error_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, zr_sdf_raise_error, s);
    zr_sdf.busy_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, zr_sdf_busy_end, s);
    memory_region_init_io(&zr_sdf.cd, OBJECT(s), &zr_sdf_cd_ops, s, "zr.card-detect-irq",
                          ZR_SD_CD_CHANNELS * 4);
    memory_region_add_subregion_overlap(mem, ZR_SD_CD_BASE, &zr_sdf.cd, 10);
    fprintf(stderr, "ZR_SD fault model on (card detect intid=0x%x)\n", ZR_SD_CD_INTID);
}

#endif
