/* pci.h — PCI Express devices (pci.c). */
#pragma once
#include <stdint.h>

#define PCI_MAX 32
typedef struct {
    volatile uint8_t *cfg;               /* its 4 KB of ECAM configuration space */
    uint8_t  bus, dev, fn;
    uint16_t vendor, device;
    uint32_t cls;                        /* class, subclass, programming interface */
    uint64_t bar[6], barsz[6];           /* memory BARs (a 64-bit one in the first of its two slots) */
} pci_dev_t;
extern pci_dev_t g_pci[PCI_MAX];
extern int g_npci;
uint32_t pci_r32(pci_dev_t *d, int off);
void pci_w32(pci_dev_t *d, int off, uint32_t v);
uint16_t pci_r16(pci_dev_t *d, int off);
void pci_w16(pci_dev_t *d, int off, uint16_t v);
void pci_enable(pci_dev_t *d);
void *pci_map_bar(pci_dev_t *d, int i);
