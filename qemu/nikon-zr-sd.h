/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Optional ZR microSD slot (machine property zr-sd-card=on).
 *
 * Original C2.00 driver (MAIN 40290d54 init, 40292430 ISR, 40291648 card
 * presence) drives a standard SDHCI register file at 0x17820000 (Socionext
 * F_SDH30 class, vendor words at +0x100..+0x2ff) and a UHS-II link block at
 * 0x17828000.  ISR registration 40e00710(0x84, 40292430) / (0x87, 40292680):
 * GIC INTID 0x84 = SDHCI, 0x87 = UHS-II block.  Card presence: inverted bit0
 * of 0x17a0000c (selector 3 of table a02808508), left clear = card inserted.
 *
 * The SDHCI is QEMU's generic-sdhci (SD spec v3, UHS-I) with an sd-card on
 * its bus, backed by the -drive named by zr-sd-drive (default "zrsd") or by
 * -drive if=sd,index=0.  DMA goes to system memory like the NVMe card.
 * A 64 KiB window at 0x17820000 forwards 0x000..0x0ff to the SDHCI and
 * retains every other (vendor / UHS-II) word; the UHS-II PHY never reports
 * a link, so the original driver falls back to UHS-I (40292934: +0x244 bit3).
 * ZR_SD_TRACE=1 logs every non-data access with the CPU PC.
 */
#ifndef NIKON_ZR_SD_H
#define NIKON_ZR_SD_H

#define ZR_SD_SDHCI_BASE    0x17820000
#define ZR_SD_SDHCI_INTID   0x84

static MemoryRegion *zr_sd_sdhci_mr(NikonZ9State *s)
{
    return sysbus_mmio_get_region(SYS_BUS_DEVICE(s->zr_sdhci), 0);
}

#include "nikon-zr-sd-fault.h"

static uint64_t zr_sd_window_read(void *opaque, hwaddr addr, unsigned size)
{
    NikonZ9State *s = opaque;
    uint64_t v = 0;
    if (addr < 0x100) {
        memory_region_dispatch_read(zr_sd_sdhci_mr(s), addr, &v,
                                    size_memop(size), MEMTXATTRS_UNSPECIFIED);
        /* Host Controller Version, vendor byte (0xff): the original driver
         * selects ADMA2 only for vendor version 1 (40293968..4029397c,
         * transfer mode word a02fe988 = 3); otherwise it takes a PIO path
         * that never enables the status it polls. */
        if (addr <= 0xff && addr + size > 0xff) {
            unsigned sh = (0xff - addr) * 8;
            v = (v & ~((uint64_t)0xff << sh)) | ((uint64_t)0x01 << sh);
        }
        if (s->zr_sd_fault_model) {
            v = zr_sdf_filter_read(s, addr, size, v);
        }
    } else {
        uint32_t w = s->zr_sd_vendor[addr / 4];
        v = (w >> ((addr & 3) * 8)) & (size == 4 ? 0xffffffffu : (1u << (size * 8)) - 1);
    }
    if (s->zr_sd_trace && addr != 0x20) {
        fprintf(stderr, "ZR_SD rd pc=%" PRIx64 " +%03" HWADDR_PRIx "/%u -> %" PRIx64 "\n",
                current_cpu ? ARM_CPU(current_cpu)->env.pc : 0, addr, size, v);
    }
    return v;
}

static void zr_sd_window_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    NikonZ9State *s = opaque;
    if (s->zr_sd_trace && addr != 0x20) {
        fprintf(stderr, "ZR_SD wr pc=%" PRIx64 " +%03" HWADDR_PRIx "/%u <- %" PRIx64 "\n",
                current_cpu ? ARM_CPU(current_cpu)->env.pc : 0, addr, size, v);
    }
    if (addr < 0x100 && s->zr_sd_fault_model) {
        zr_sdf_write(s, addr, v, size);
        return;
    }
    if (addr < 0x100) {
        memory_region_dispatch_write(zr_sd_sdhci_mr(s), addr, v,
                                     size_memop(size), MEMTXATTRS_UNSPECIFIED);
        return;
    }
    uint32_t *w = &s->zr_sd_vendor[addr / 4];
    unsigned sh = (addr & 3) * 8;
    uint32_t m = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1) << sh;
    *w = (*w & ~m) | (((uint32_t)v << sh) & m);
}

static const MemoryRegionOps zr_sd_window_ops = {
    .read = zr_sd_window_read,
    .write = zr_sd_window_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* SDHCI bus addresses are 32-bit apertures of bus master 0xc (native
 * translator 402eb120 -> 40ec1a7c(0xc, 0, va) scans SW windows 140..147 =
 * HW group 12 even entries 0,2,..,14, first match wins).  The DMA view is
 * rebuilt from the live window words exactly as the native readback
 * 41384818 decodes them: start = w0 & ~0x3f, span = -(w1 & ~0x3f),
 * target = 0x800000000 (bank 1) + (w2 & ~0x3f).  Aliases (not MMIO) so the
 * SDHCI ADMA "memory" transactions still land in RAM. */
static void zr_sd_dma_update(NikonZ9State *s)
{
    bool same = true;
    for (unsigned i = 0; i < 8; i++) {
        for (unsigned k = 0; k < 3; k++) {
            same &= s->zr_sd_dma_key[i][k] == s->bus_windows[12][1][2 * i][k];
        }
    }
    if (same && s->zr_sd_dma_built) {
        return;
    }
    s->zr_sd_dma_built = true;
    memory_region_transaction_begin();
    for (unsigned i = 0; i < 8; i++) {
        uint64_t *w = s->bus_windows[12][1][2 * i];
        memcpy(s->zr_sd_dma_key[i], w, sizeof(s->zr_sd_dma_key[i]));
        MemoryRegion *mr = &s->zr_sd_dma_alias[i];
        if (s->zr_sd_dma_live[i]) {
            memory_region_del_subregion(&s->zr_sd_dma, mr);
            object_unparent(OBJECT(mr));
            s->zr_sd_dma_live[i] = false;
        }
        uint32_t start = w[0] & 0xffffffc0;
        uint64_t span = (-(w[1] & UINT64_C(0xfffffffc0))) & UINT64_C(0xfffffffff);
        hwaddr phys = (UINT64_C(0x800000000) + (w[2] & UINT64_C(0xfffffffc0))) &
                      UINT64_C(0xfffffffc0);
        if (!span || (uint64_t)start + span > (UINT64_C(1) << 32)) {
            continue;
        }
        g_autofree char *name = g_strdup_printf("zr.microsd-dma-%u", i);
        memory_region_init_alias(mr, OBJECT(s), name, get_system_memory(), phys, span);
        /* earlier SW window wins on overlap, like the native scan */
        memory_region_add_subregion_overlap(&s->zr_sd_dma, start, mr, 8 - i);
        s->zr_sd_dma_live[i] = true;
        if (s->zr_sd_trace) {
            fprintf(stderr, "ZR_SD dma window %u bus=%x span=%" PRIx64 " -> %" HWADDR_PRIx "\n",
                    i, start, span, phys);
        }
    }
    memory_region_transaction_commit();
}

static void zr_sd_init(NikonZ9State *s, MemoryRegion *mem, DeviceState *gic)
{
    const char *id = s->zr_sd_drive && *s->zr_sd_drive ? s->zr_sd_drive : "zrsd";
    BlockBackend *blk = blk_by_name(id);
    if (!blk) {
        DriveInfo *di = drive_get(IF_SD, 0, 0);
        blk = di ? blk_by_legacy_dinfo(di) : NULL;
    }
    if (!s->bus_window_fixture) {
        error_report("zr-sd-card=on requires bus-window-fixture=on (SD DMA aperture)");
        exit(1);
    }
    if (!blk) {
        error_report("zr-sd-card=on needs -drive if=none,id=%s (or -drive if=sd)", id);
        exit(1);
    }
    memory_region_init(&s->zr_sd_dma, OBJECT(s), "zr.microsd-dma", UINT64_C(1) << 32);
    zr_sd_dma_update(s);
    DeviceState *dev = qdev_new(TYPE_SYSBUS_SDHCI);
    object_property_set_link(OBJECT(dev), "dma", OBJECT(&s->zr_sd_dma), &error_fatal);
    qdev_prop_set_uint8(dev, "sd-spec-version", 3);
    qdev_prop_set_uint8(dev, "uhs", UHS_I);
    /* v3 capabilities: 3.3/1.8 V, ADMA2, SDMA, high speed, 64-bit, 512 B
     * blocks, base clock 200 MHz, timeout clock 50 MHz; SDR50/SDR104/DDR50. */
    qdev_prop_set_uint64(dev, "capareg", 0x000000071568c8b2ull);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    s->zr_sdhci = dev;
    if (s->zr_sd_fault_model) {
        zr_sdf_init(s, mem, gic, blk);
    } else {
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, ZR_SD_SDHCI_INTID - 32));
    }
    BusState *bus = qdev_get_child_bus(dev, "sd-bus");
    DeviceState *card = qdev_new(TYPE_SD_CARD);
    qdev_prop_set_drive_err(card, "drive", blk, &error_fatal);
    qdev_realize_and_unref(card, bus, &error_fatal);
    s->zr_sd_trace = g_strcmp0(g_getenv("ZR_SD_TRACE"), "1") == 0;
    memory_region_init_io(&s->zr_sd_window, OBJECT(s), &zr_sd_window_ops, s,
                          "zr.microsd", 0x10000);
    memory_region_add_subregion_overlap(mem, ZR_SD_SDHCI_BASE, &s->zr_sd_window, 10);
    fprintf(stderr, "ZR_SD card attached drive=%s sdhci=0x%x intid=0x%x\n",
            id, ZR_SD_SDHCI_BASE, ZR_SD_SDHCI_INTID);
}

#endif
