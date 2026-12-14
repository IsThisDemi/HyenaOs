/* kernel/pci.c — PCI bus configuration-space access and device discovery.
 * Uses the legacy I/O-port mechanism (0xCF8/0xCFC).                        */

#include "../include/pci.h"
#include "../include/io.h"
#include <stdint.h>

#define PCI_ADDR_PORT 0xCF8u
#define PCI_DATA_PORT 0xCFCu

static inline uint32_t mk_addr(uint8_t bus, uint8_t dev,
                                uint8_t func, uint8_t reg) {
    return (1u << 31)
         | ((uint32_t)bus  << 16)
         | ((uint32_t)dev  << 11)
         | ((uint32_t)func <<  8)
         | (reg & 0xFCu);
}

uint32_t pci_read32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t reg) {
    outl(PCI_ADDR_PORT, mk_addr(bus, dev, func, reg));
    return inl(PCI_DATA_PORT);
}

void pci_write32(uint8_t bus, uint8_t dev, uint8_t func,
                 uint8_t reg, uint32_t val) {
    outl(PCI_ADDR_PORT, mk_addr(bus, dev, func, reg));
    outl(PCI_DATA_PORT, val);
}

uint16_t pci_read16(uint8_t bus, uint8_t dev, uint8_t func, uint8_t reg) {
    uint32_t v = pci_read32(bus, dev, func, reg & 0xFCu);
    return (uint16_t)((v >> ((reg & 2u) * 8u)) & 0xFFFFu);
}

int pci_find_device(uint16_t vendor, uint16_t device,
                    uint8_t *bus_out, uint8_t *dev_out, uint8_t *func_out) {
    for (uint8_t bus = 0; bus < 32; bus++) {
        for (uint8_t d = 0; d < 32; d++) {
            /* Check function 0 first; skip if no device */
            uint32_t id0 = pci_read32(bus, d, 0, 0);
            if ((id0 & 0xFFFFu) == 0xFFFFu) continue;  /* no device */

            /* Check header type to know if multi-function */
            uint32_t hdr = pci_read32(bus, d, 0, 0x0Cu);
            uint8_t  htype = (uint8_t)((hdr >> 16) & 0xFFu);
            uint8_t  nfunc = (htype & 0x80u) ? 8u : 1u;

            for (uint8_t f = 0; f < nfunc; f++) {
                uint32_t id = pci_read32(bus, d, f, 0);
                if ((id & 0xFFFFu) == 0xFFFFu) continue;
                uint16_t vid = (uint16_t)(id & 0xFFFFu);
                uint16_t did = (uint16_t)(id >> 16);
                if (vid == vendor && did == device) {
                    *bus_out  = bus;
                    *dev_out  = d;
                    *func_out = f;
                    return 1;
                }
            }
        }
    }
    return 0;
}

void pci_enable_busmaster(uint8_t bus, uint8_t dev, uint8_t func) {
    uint32_t cmd = pci_read32(bus, dev, func, 0x04u);
    /* bit 0 = I/O Space Enable, bit 1 = Memory Space Enable,
       bit 2 = Bus Master Enable                                */
    cmd |= 0x0007u;
    pci_write32(bus, dev, func, 0x04u, cmd);
}

uint32_t pci_bar(uint8_t bus, uint8_t dev, uint8_t func, int bar_n) {
    return pci_read32(bus, dev, func, (uint8_t)(0x10u + (uint8_t)bar_n * 4u));
}
