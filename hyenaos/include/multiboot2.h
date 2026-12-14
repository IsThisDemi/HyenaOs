#pragma once
#include <stdint.h>

#define MULTIBOOT2_MAGIC  0x36d76289

/* Tag types (solo quelli che usiamo) */
#define MB2_TAG_END          0
#define MB2_TAG_MODULE       3
#define MB2_TAG_MMAP         6
#define MB2_TAG_FRAMEBUFFER  8

/* Memory map entry types */
#define MB2_MMAP_AVAILABLE   1
#define MB2_MMAP_RESERVED    2
#define MB2_MMAP_ACPI        3
#define MB2_MMAP_NVS         4
#define MB2_MMAP_BADRAM      5

/* Intestazione della struttura info (8 byte iniziali) */
typedef struct {
    uint32_t total_size;
    uint32_t reserved;
} __attribute__((packed)) mb2_info_t;

/* Header generico di ogni tag */
typedef struct {
    uint32_t type;
    uint32_t size;
} __attribute__((packed)) mb2_tag_t;

/* Singola entry della mappa di memoria */
typedef struct {
    uint64_t base_addr;
    uint64_t length;
    uint32_t type;
    uint32_t reserved;
} __attribute__((packed)) mb2_mmap_entry_t;

/* Tag modulo (type=3) — initrd o altro modulo caricato da GRUB */
typedef struct {
    uint32_t type;        /* = 3 */
    uint32_t size;
    uint32_t mod_start;   /* indirizzo fisico inizio modulo */
    uint32_t mod_end;     /* indirizzo fisico fine modulo   */
    char     cmdline[];   /* stringa di comando (null-terminated) */
} __attribute__((packed)) mb2_module_tag_t;

/* Tag mappa di memoria (type=6) */
typedef struct {
    uint32_t          type;           /* = 6 */
    uint32_t          size;
    uint32_t          entry_size;
    uint32_t          entry_version;
    mb2_mmap_entry_t  entries[];
} __attribute__((packed)) mb2_mmap_tag_t;

/* Tag framebuffer (type=8) — linear framebuffer VBE */
typedef struct {
    uint32_t type;                    /* = 8 */
    uint32_t size;
    uint64_t framebuffer_addr;        /* indirizzo fisico del framebuffer */
    uint32_t framebuffer_pitch;       /* byte per riga */
    uint32_t framebuffer_width;
    uint32_t framebuffer_height;
    uint8_t  framebuffer_bpp;         /* bit per pixel (16, 24 o 32) */
    uint8_t  framebuffer_type;        /* 1 = direct RGB */
    uint16_t reserved;
    /* Campi colore (type=1 direct-color): posizione e ampiezza di ogni canale */
    uint8_t  red_field_position;      /* bit di inizio canale R */
    uint8_t  red_mask_size;           /* ampiezza in bit canale R */
    uint8_t  green_field_position;
    uint8_t  green_mask_size;
    uint8_t  blue_field_position;
    uint8_t  blue_mask_size;
} __attribute__((packed)) mb2_framebuffer_tag_t;
