/* kernel/ata.c — ATA PIO driver (primary master, LBA28).
 * Polling mode; no DMA; no interrupts.                     */

#include "../include/ata.h"
#include "../include/io.h"
#include <stdint.h>

/* ── Register addresses (primary channel) ──────────────────────────────────── */
#define R_DATA   0x1F0u
#define R_FEAT   0x1F1u
#define R_COUNT  0x1F2u
#define R_LBA0   0x1F3u
#define R_LBA1   0x1F4u
#define R_LBA2   0x1F5u
#define R_DRIVE  0x1F6u
#define R_STATUS 0x1F7u
#define R_CMD    0x1F7u
#define R_CTRL   0x3F6u   /* alternate status / device control */

/* Status bits */
#define SR_ERR  0x01u
#define SR_DRQ  0x08u
#define SR_DF   0x20u
#define SR_DRDY 0x40u
#define SR_BSY  0x80u

/* Commands */
#define CMD_READ  0x20u
#define CMD_WRITE 0x30u
#define CMD_FLUSH 0xE7u
#define CMD_IDENT 0xECu

static int      g_ata_ready = 0;    /* drive 0 = master (FAT32)              */
static uint32_t g_ata_secs  = 0;
static int      g_ata_ready2 = 0;   /* drive 1 = slave  (ext2)               */
static uint32_t g_ata_secs2  = 0;

/* ── Helpers ────────────────────────────────────────────────────────────────── */
static void delay400(void) {
    /* ~400 ns: read alternate status 4 times (~100 ns each on ISA bus) */
    inb(R_CTRL); inb(R_CTRL); inb(R_CTRL); inb(R_CTRL);
}

static int wait_not_busy(void) {
    for (uint32_t n = 0; n < 0x200000u; n++) {
        uint8_t s = inb(R_STATUS);
        if (s == 0xFFu) return 0;   /* floating bus → no device */
        if (!(s & SR_BSY)) return 1;
    }
    return 0;   /* timeout */
}

static int wait_drq(void) {
    for (uint32_t n = 0; n < 0x200000u; n++) {
        uint8_t s = inb(R_STATUS);
        if (s & SR_ERR) return 0;
        if (s & SR_DF)  return 0;
        if (s & SR_DRQ) return 1;
    }
    return 0;   /* timeout */
}

/* ── Public API ─────────────────────────────────────────────────────────────
 * Il driver supporta i due dischi del canale primario:
 *   drive 0 = master (identsel 0xA0, LBA-sel 0xE0) → FAT32
 *   drive 1 = slave  (identsel 0xB0, LBA-sel 0xF0) → ext2
 */

/* IDENTIFY di un drive; ritorna 1 e il numero di settori LBA28. */
static int probe_drive(uint8_t identsel, uint32_t *secs_out) {
    outb(R_DRIVE, identsel);
    delay400();
    if (!wait_not_busy()) return 0;

    outb(R_COUNT, 0u); outb(R_LBA0, 0u); outb(R_LBA1, 0u); outb(R_LBA2, 0u);
    outb(R_CMD, CMD_IDENT);

    uint8_t status = inb(R_STATUS);
    if (status == 0x00u || status == 0xFFu) return 0;
    if (!wait_not_busy()) return 0;
    if (inb(R_LBA1) || inb(R_LBA2)) return 0;   /* ATAPI, non ATA */
    if (!wait_drq()) return 0;

    uint16_t ident[256];
    for (int i = 0; i < 256; i++) ident[i] = inw(R_DATA);
    uint32_t secs = ((uint32_t)ident[61] << 16) | (uint32_t)ident[60];
    if (secs == 0) return 0;
    *secs_out = secs;
    return 1;
}

int ata_init(void) {
    g_ata_ready = 0; g_ata_secs = 0;
    /* Software reset del canale (agisce su entrambi i drive) */
    outb(R_CTRL, 0x04u); delay400();
    outb(R_CTRL, 0x00u); delay400();
    g_ata_ready = probe_drive(0xA0u, &g_ata_secs);   /* master */
    return g_ata_ready;
}

int ata_init_slave(void) {
    g_ata_ready2 = 0; g_ata_secs2 = 0;
    g_ata_ready2 = probe_drive(0xB0u, &g_ata_secs2); /* slave */
    return g_ata_ready2;
}

int      ata_ready(void)        { return g_ata_ready;  }
uint32_t ata_sectors(void)      { return g_ata_secs;   }
int      ata_ready_slave(void)  { return g_ata_ready2; }
uint32_t ata_sectors_slave(void){ return g_ata_secs2;  }

static void setup_lba(uint32_t lba, uint8_t drvsel) {
    outb(R_DRIVE, drvsel | (uint8_t)((lba >> 24) & 0x0Fu));
    outb(R_COUNT, 1u);
    outb(R_LBA0,  (uint8_t)(lba));
    outb(R_LBA1,  (uint8_t)(lba >>  8));
    outb(R_LBA2,  (uint8_t)(lba >> 16));
}

static int read_drive(uint8_t drvsel, uint32_t lba, uint32_t count, void *buf) {
    uint16_t *p = (uint16_t *)buf;
    for (uint32_t i = 0; i < count; i++, lba++) {
        if (!wait_not_busy()) return 0;
        setup_lba(lba, drvsel);
        outb(R_CMD, CMD_READ);
        if (!wait_drq()) return 0;
        for (int j = 0; j < 256; j++) *p++ = inw(R_DATA);
    }
    return 1;
}

int ata_read(uint32_t lba, uint32_t count, void *buf) {
    if (!g_ata_ready) return 0;
    return read_drive(0xE0u, lba, count, buf);
}

int ata_read_slave(uint32_t lba, uint32_t count, void *buf) {
    if (!g_ata_ready2) return 0;
    return read_drive(0xF0u, lba, count, buf);
}

/* Barriera di durabilità: forza il flush della cache di scrittura del disco.
 * ata_write già flusha ogni settore, ma questa è la barriera esplicita usata
 * da fat32_sync()/SYS_SYNC.  Ritorna 1 su successo.                          */
int ata_flush(void) {
    if (!g_ata_ready) return 0;
    if (!wait_not_busy()) return 0;
    outb(R_DRIVE, 0xE0u);          /* seleziona master */
    outb(R_CMD, CMD_FLUSH);
    return wait_not_busy();
}

static int write_drive(uint8_t drvsel, uint32_t lba, uint32_t count, const void *buf) {
    const uint16_t *p = (const uint16_t *)buf;
    for (uint32_t i = 0; i < count; i++, lba++) {
        if (!wait_not_busy()) return 0;
        setup_lba(lba, drvsel);
        outb(R_CMD, CMD_WRITE);
        if (!wait_drq()) return 0;
        for (int j = 0; j < 256; j++) outw(R_DATA, *p++);
        /* Flush write cache dopo ogni settore */
        if (!wait_not_busy()) return 0;
        outb(R_CMD, CMD_FLUSH);
        wait_not_busy();
    }
    return 1;
}

int ata_write(uint32_t lba, uint32_t count, const void *buf) {
    if (!g_ata_ready) return 0;
    return write_drive(0xE0u, lba, count, buf);
}

int ata_write_slave(uint32_t lba, uint32_t count, const void *buf) {
    if (!g_ata_ready2) return 0;
    return write_drive(0xF0u, lba, count, buf);
}
