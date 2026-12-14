#pragma once
#include <stdint.h>

uint32_t pci_read32 (uint8_t bus, uint8_t dev, uint8_t func, uint8_t reg);
void     pci_write32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t reg, uint32_t val);
uint16_t pci_read16 (uint8_t bus, uint8_t dev, uint8_t func, uint8_t reg);

/* Scan buses 0-15 for a device with the given vendor/device IDs.
 * Returns 1 and fills *bus_out, *dev_out, *func_out on success; 0 if not found. */
int pci_find_device(uint16_t vendor, uint16_t device,
                    uint8_t *bus_out, uint8_t *dev_out, uint8_t *func_out);

/* Enable I/O, Memory and Bus-Master bits in the PCI command register. */
void pci_enable_busmaster(uint8_t bus, uint8_t dev, uint8_t func);

/* Return the raw value of BARn (bar_n = 0..5). */
uint32_t pci_bar(uint8_t bus, uint8_t dev, uint8_t func, int bar_n);
