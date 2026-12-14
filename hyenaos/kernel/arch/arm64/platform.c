/* platform.c — what machine are we on: the interrupt controller, the timer,
 * the serial port and PCI Express, found in the firmware's description.
 *
 *   - ACPI (UEFI machines: servers, SystemReady boards, QEMU with ACPI): the
 *     boot loader passes the RSDP; MADT gives the GIC (v2 or v3, its
 *     distributor, CPU interface or redistributors), GTDT the virtual timer's
 *     interrupt, SPCR the serial port, MCFG the PCIe configuration space;
 *   - else the device tree ("arm,gic-v3" / "arm,cortex-a15-gic",
 *     "arm,pl011", "pci-host-ecam-generic");
 *   - else QEMU virt's fixed layout (GICv2 at 0x0800_0000, PL011 at 0x0900_0000).
 *
 * ACPI is preferred when present: it is what real machines provide. */
#include <stdint.h>
#include "arm64.h"
#include "platform.h"

uint64_t g_uart_pa = PA_UART0;
volatile uint8_t *g_uart;                 /* mapped in platform_init (boot.S maps QEMU virt's at once) */

platform_t g_plat = {
    .gic_version = 2, .gicd = PA_GICD, .gicc = PA_GICC,
    .uart = PA_UART0, .timer_intid = 27, .source = "QEMU virt (built in)",
    .virtio_mmio = PA_VIRTIO_MMIO, .rtc = PA_RTC,
};

/* QEMU virt's virtio-mmio transport: 32 slots of 0x200 bytes. */
volatile uint8_t *virtio_mmio_slot(int i) {
    static volatile uint8_t *base;
    if (!g_plat.virtio_mmio || i < 0 || i >= 32) return 0;
    if (!base) base = kmap_device(g_plat.virtio_mmio, 32 * 0x200);
    return base ? base + i * 0x200 : 0;
}

static void up(const char *s) { while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void uh(uint64_t v) { up("0x"); for (int i = 60; i >= 0; i -= 4) { int d = (int)((v >> i) & 15); klog_putc((uint32_t)(d < 10 ? '0' + d : 'a' + d - 10)); } }

/* ── the device tree ────────────────────────────────────────────────────── */
extern int fdt_find_compatible(uint64_t dtb_pa, const char *compat, uint64_t *out, int max);

static void from_dtb(uint64_t dtb) {
    uint64_t r[8]; int n;
    if ((n = fdt_find_compatible(dtb, "arm,gic-v3", r, 8)) >= 4) {
        g_plat.gic_version = 3; g_plat.gicd = r[0]; g_plat.gicr = r[2]; g_plat.gicr_size = r[3]; g_plat.gicc = 0;
    } else if ((n = fdt_find_compatible(dtb, "arm,cortex-a15-gic", r, 8)) >= 4) {
        g_plat.gic_version = 2; g_plat.gicd = r[0]; g_plat.gicc = r[2];
    }
    if (fdt_find_compatible(dtb, "arm,pl011", r, 8) >= 1) g_plat.uart = r[0];
    if (fdt_find_compatible(dtb, "pci-host-ecam-generic", r, 8) >= 2) { g_plat.ecam = r[0]; g_plat.ecam_size = r[1]; g_plat.bus_end = (uint8_t)((r[1] >> 20) - 1); }
    uint64_t lo = ~0ull;                              /* virtio-mmio: the lowest slot */
    r[0] = 0;
    if (fdt_find_compatible(dtb, "virtio,mmio", r, 8) >= 1) { lo = r[0]; g_plat.virtio_mmio = lo & ~0x3fffull; }
    else g_plat.virtio_mmio = 0;
    g_plat.rtc = fdt_find_compatible(dtb, "arm,pl031", r, 8) >= 1 ? r[0] : 0;
    g_plat.source = "device tree";
}

/* ── ACPI ───────────────────────────────────────────────────────────────── */
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static int sig(const uint8_t *t, const char *s) { return t[0] == s[0] && t[1] == s[1] && t[2] == s[2] && t[3] == s[3]; }
static int checksum_ok(const uint8_t *p, uint32_t len) { uint8_t c = 0; for (uint32_t i = 0; i < len; i++) c = (uint8_t)(c + p[i]); return c == 0; }

/* The table with signature s (XSDT entries), or 0. */
/* ACPI tables are in RAM, possibly outside the part mapped yet: through
 * kmap_firmware, a table at a time (64 KB covers the ones read here). */
static const uint8_t *fw(uint64_t pa) { return kmap_firmware(pa, 0x10000); }
static const uint8_t *acpi_table(uint64_t rsdp_pa, const char *s) {
    const uint8_t *rsdp = fw(rsdp_pa);
    if (!rsdp || !(rsdp[0] == 'R' && rsdp[1] == 'S' && rsdp[2] == 'D' && rsdp[3] == ' ')) return 0;
    if (rsdp[15] < 2) return 0;                       /* ACPI 1.0: no XSDT (not on AArch64) */
    const uint8_t *x = fw(rd64(rsdp + 24));
    if (!x || !sig(x, "XSDT")) return 0;
    uint32_t len = rd32(x + 4);
    for (uint32_t o = 36; o + 8 <= len; o += 8) {
        const uint8_t *t = fw(rd64(x + o));
        if (t && sig(t, s) && checksum_ok(t, rd32(t + 4))) return t;
    }
    return 0;
}

static void from_acpi(uint64_t rsdp) {
    const uint8_t *madt = acpi_table(rsdp, "APIC");
    if (!madt) { up("acpi: no MADT\n"); return; }
    uint32_t len = rd32(madt + 4);
    uint64_t gicc = 0, gicr = 0, gicr_size = 0, gicd = 0; int ver = 0;
    for (uint32_t o = 44; o + 2 <= len; ) {
        uint8_t type = madt[o], l = madt[o + 1];
        if (l < 2) break;
        const uint8_t *e = madt + o;
        if (type == 0x0B && l >= 76 && !gicc) {        /* GICC: this CPU's interface (v2) / redistributor (v3) */
            gicc = rd64(e + 32);
            if (rd64(e + 60)) gicr = rd64(e + 60);     /* GICR base (68 is the MPIDR) */
        } else if (type == 0x0C && l >= 24) {          /* GICD */
            gicd = rd64(e + 8); ver = e[20];
        } else if (type == 0x0E && l >= 16 && !gicr_size) {   /* GICR discovery range */
            gicr = rd64(e + 4); gicr_size = rd32(e + 12);
        }
        o += l;
    }
    if (gicd) {
        g_plat.gicd = gicd;
        if (ver >= 3 || (!ver && gicr)) { g_plat.gic_version = 3; g_plat.gicr = gicr; g_plat.gicr_size = gicr_size ? gicr_size : 0x20000; g_plat.gicc = 0; }
        else { g_plat.gic_version = 2; g_plat.gicc = gicc; }
    }
    const uint8_t *gtdt = acpi_table(rsdp, "GTDT");
    if (gtdt && rd32(gtdt + 4) >= 72) { uint32_t v = rd32(gtdt + 64); if (v >= 16 && v < 32) g_plat.timer_intid = v; }
    const uint8_t *spcr = acpi_table(rsdp, "SPCR");
    if (spcr && rd32(spcr + 4) >= 52 && (spcr[36] == 0x03 || spcr[36] == 0x0E)) {   /* PL011, SBSA UART */
        uint64_t a = rd64(spcr + 44); if (a) g_plat.uart = a;
    }
    const uint8_t *mcfg = acpi_table(rsdp, "MCFG");
    if (mcfg && rd32(mcfg + 4) >= 60) {
        g_plat.ecam = rd64(mcfg + 44); g_plat.bus_start = mcfg[54]; g_plat.bus_end = mcfg[55];
        g_plat.ecam_size = ((uint64_t)g_plat.bus_end - g_plat.bus_start + 1) << 20;
    }
    g_plat.source = "ACPI";
    /* QEMU's virt board ("BOCHS " tables) keeps its virtio-mmio slots and RTC
     * (described in the DSDT's AML, which is not read here); other machines'
     * are unknown */
    const uint8_t *r = fw(rsdp);
    if (!(r && r[9] == 'B' && r[10] == 'O' && r[11] == 'C' && r[12] == 'H' && r[13] == 'S')) { g_plat.virtio_mmio = 0; g_plat.rtc = 0; }
}

void platform_init(uint64_t dtb_pa, uint64_t rsdp_pa) {
    if (!dtb_pa && g_pv_off == KOFF && *(const volatile uint32_t *)P2V(0x40000000ull) == 0xedfe0dd0u)
        dtb_pa = 0x40000000ull;                       /* QEMU -kernel: the tree at the start of RAM */
    if (rsdp_pa) from_acpi(rsdp_pa);
    else if (dtb_pa) from_dtb(dtb_pa);
    g_uart_pa = g_plat.uart;
    int was = g_uart != 0;
    g_uart = g_uart_pa ? kmap_device(g_uart_pa, 0x1000) : 0;
    if (g_uart && !was) { extern void klog_replay(void); klog_replay(); }
    up("platform: "); up(g_plat.source); up(", GICv"); klog_putc((uint32_t)('0' + g_plat.gic_version));
    up(" distributor "); uh(g_plat.gicd);
    if (g_plat.gic_version >= 3) { up(" redistributors "); uh(g_plat.gicr); } else { up(" cpu "); uh(g_plat.gicc); }
    up(", timer "); uh(g_plat.timer_intid); up(", uart "); uh(g_plat.uart);
    if (g_plat.ecam) { up(", pcie "); uh(g_plat.ecam); }
    up("\n");
}
