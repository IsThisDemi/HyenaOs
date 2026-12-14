/* pci.c — PCI Express: the devices on the buses of the ECAM configuration
 * space the firmware described (platform.c), and their drivers.
 *
 * Under UEFI the firmware has already given every device its memory windows
 * (BARs); booted without firmware (QEMU -kernel) they are assigned here from
 * QEMU virt's 32-bit MMIO window.  Memory decoding and bus mastering are
 * turned on for the devices a driver takes. */
#include <stdint.h>
#include "arm64.h"
#include "platform.h"
#include "pci.h"

extern void *kmap_device(uint64_t pa, uint64_t size);
static void up(const char *s) { while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void uh(uint64_t v, int digits) { for (int i = (digits - 1) * 4; i >= 0; i -= 4) { int d = (int)((v >> i) & 15); klog_putc((uint32_t)(d < 10 ? '0' + d : 'a' + d - 10)); } }

static volatile uint8_t *g_ecam;
pci_dev_t g_pci[PCI_MAX];
int g_npci;
static uint64_t g_win = 0x10000000ull, g_win_end = 0x3eff0000ull;   /* QEMU virt: 32-bit MMIO window */

static volatile uint8_t *cfg(int bus, int dev, int fn) {
    return g_ecam + ((uint64_t)(bus - g_plat.bus_start) << 20 | (uint64_t)dev << 15 | (uint64_t)fn << 12);
}
uint32_t pci_r32(pci_dev_t *d, int off) { return mmio_r32(d->cfg + off); }
void pci_w32(pci_dev_t *d, int off, uint32_t v) { mmio_w32(d->cfg + off, v); }
uint16_t pci_r16(pci_dev_t *d, int off) { return (uint16_t)(pci_r32(d, off & ~3) >> ((off & 2) * 8)); }
void pci_w16(pci_dev_t *d, int off, uint16_t v) {
    uint32_t w = pci_r32(d, off & ~3), sh = (uint32_t)(off & 2) * 8;
    pci_w32(d, off & ~3, (w & ~(0xffffu << sh)) | ((uint32_t)v << sh));
}

/* The device's memory BARs: their addresses (assigned here if the firmware did not) and sizes. */
static void read_bars(pci_dev_t *d) {
    uint16_t cmd = pci_r16(d, 0x04);
    pci_w16(d, 0x04, cmd & ~0x3);                     /* decoding off while sizing */
    for (int i = 0; i < 6; i++) {
        int off = 0x10 + 4 * i;
        uint32_t lo = pci_r32(d, off);
        if (lo & 1) continue;                         /* I/O space: not used on ARM */
        int is64 = ((lo >> 1) & 3) == 2;
        uint32_t hi = is64 ? pci_r32(d, off + 4) : 0;
        pci_w32(d, off, 0xffffffffu); if (is64) pci_w32(d, off + 4, 0xffffffffu);
        uint64_t mask = (pci_r32(d, off) & ~0xfull) | (is64 ? (uint64_t)pci_r32(d, off + 4) << 32 : 0xffffffff00000000ull);
        uint64_t size = mask ? (~mask + 1) : 0;
        uint64_t addr = (lo & ~0xfull) | (uint64_t)hi << 32;
        if (size && !addr) {                          /* no firmware: place it in the window */
            uint64_t a = (g_win + size - 1) & ~(size - 1);
            if (a + size <= g_win_end) { addr = a; g_win = a + size; }
        }
        pci_w32(d, off, (uint32_t)addr | (lo & 0xf)); if (is64) pci_w32(d, off + 4, (uint32_t)(addr >> 32));
        d->bar[i] = addr; d->barsz[i] = size;
        if (is64) i++;
    }
    pci_w16(d, 0x04, cmd);
}

void pci_enable(pci_dev_t *d) { pci_w16(d, 0x04, (uint16_t)(pci_r16(d, 0x04) | 0x6)); }   /* memory space, bus master */
void *pci_map_bar(pci_dev_t *d, int i) { return d->bar[i] ? kmap_device(d->bar[i], d->barsz[i]) : 0; }

extern void nvme_probe(pci_dev_t *d), xhci_probe(pci_dev_t *d), e1000_probe(pci_dev_t *d);

void pci_init(void) {
    if (!g_plat.ecam) { up("pci: no PCI Express\n"); return; }
    g_ecam = kmap_device(g_plat.ecam, g_plat.ecam_size ? g_plat.ecam_size : (256ull << 20));
    if (!g_ecam) { up("pci: configuration space out of reach\n"); return; }
    int last = g_plat.bus_end > 15 ? 15 : g_plat.bus_end;   /* bridges beyond: not yet */
    for (int bus = g_plat.bus_start; bus <= last; bus++)
        for (int dev = 0; dev < 32; dev++)
            for (int fn = 0; fn < 8; fn++) {
                volatile uint8_t *c = cfg(bus, dev, fn);
                uint32_t id = mmio_r32(c);
                if ((id & 0xffff) == 0xffff) { if (!fn) break; else continue; }
                if (g_npci == PCI_MAX) return;
                pci_dev_t *d = &g_pci[g_npci++];
                d->cfg = c; d->bus = (uint8_t)bus; d->dev = (uint8_t)dev; d->fn = (uint8_t)fn;
                d->vendor = (uint16_t)id; d->device = (uint16_t)(id >> 16);
                d->cls = mmio_r32(c + 8) >> 8;
                uint8_t htype = (uint8_t)(mmio_r32(c + 0x0c) >> 16);
                if ((htype & 0x7f) == 0) read_bars(d);
                up("pci: "); uh((uint64_t)bus, 2); klog_putc(':'); uh((uint64_t)dev, 2); klog_putc('.'); uh((uint64_t)fn, 1);
                up(" "); uh(d->vendor, 4); klog_putc(':'); uh(d->device, 4); up(" class "); uh(d->cls, 6);
                if (d->bar[0]) { up(" bar0 "); uh(d->bar[0], 12); }
                up("\n");
                if (d->cls == 0x010802) nvme_probe(d);     /* mass storage, NVM, NVMe */
                if (d->cls == 0x0c0330) xhci_probe(d);     /* serial bus, USB, xHCI */
                if (d->cls == 0x020000) e1000_probe(d);    /* Ethernet (Intel e1000 family) */
                if (fn == 0 && !(htype & 0x80)) break;       /* single-function device */
            }
}
