#pragma once
#include <stdint.h>

int      ata_init(void);           /* Returns 1 if primary-master disk found */
int      ata_ready(void);
int      ata_read(uint32_t lba, uint32_t count, void *buf);
int      ata_write(uint32_t lba, uint32_t count, const void *buf);
int      ata_flush(void);          /* forza flush cache di scrittura (barriera) */
uint32_t ata_sectors(void);        /* Total 28-bit LBA sector count */

/* Drive 1 = slave del canale primario (usato per il volume ext2). */
int      ata_init_slave(void);     /* 1 se lo slave è presente               */
int      ata_ready_slave(void);
int      ata_read_slave(uint32_t lba, uint32_t count, void *buf);
int      ata_write_slave(uint32_t lba, uint32_t count, const void *buf);
uint32_t ata_sectors_slave(void);
