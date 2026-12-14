/* platform.h — the machine as the firmware describes it (platform.c). */
#pragma once
#include <stdint.h>

typedef struct {
    int      gic_version;                 /* 2 or 3 */
    uint64_t gicd, gicc;                  /* distributor; CPU interface (GICv2) */
    uint64_t gicr, gicr_size;             /* redistributors (GICv3) */
    uint64_t uart;                        /* PL011 */
    uint32_t timer_intid;                 /* virtual timer PPI */
    uint64_t ecam, ecam_size;             /* PCIe configuration space (0: none) */
    uint8_t  bus_start, bus_end;
    uint64_t virtio_mmio;                 /* QEMU virt's 32 virtio-mmio slots (0: none) */
    uint64_t rtc;                         /* PL031 real-time clock (0: none) */
    const char *source;
} platform_t;
extern platform_t g_plat;
void platform_init(uint64_t dtb_pa, uint64_t rsdp_pa);
volatile uint8_t *virtio_mmio_slot(int i);   /* slot i's registers, mapped; 0 if none */
