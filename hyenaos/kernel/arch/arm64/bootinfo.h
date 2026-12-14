/* bootinfo.h — what the UEFI boot loader (boot/efi/hyenaboot.c) tells the
 * kernel, at a physical address just below it (x1 at entry).  Shared by both. */
#pragma once
#include <stdint.h>

#define BOOTINFO_MEM_MAX 48

typedef struct {
    char     magic[8];                    /* "HYBOOT04" (01: up to flags, 02: up to fb_stride) */
    uint8_t  esp_guid[16];                /* unique GUID of the partition the loader started from */
    uint32_t flags;
    uint32_t fb_format;                   /* the firmware's framebuffer (0: none): 1 BGRX, 2 RGBX */
    uint64_t fb_base, fb_size;
    uint32_t fb_width, fb_height, fb_stride;   /* stride in pixels */
    uint32_t nmem;                        /* usable RAM, from the UEFI memory map (03) */
    uint64_t rsdp;                        /* ACPI 2.0 RSDP, 0: none (03) */
    struct { uint64_t base, size; } mem[BOOTINFO_MEM_MAX];
    uint64_t unix_time;                   /* the firmware's clock at start-up, seconds (04) */
} hyena_bootinfo_t;

static inline int bootinfo_version(const hyena_bootinfo_t *b) {
    if (!b || b->magic[0] != 'H' || b->magic[1] != 'Y' || b->magic[2] != 'B' || b->magic[6] != '0') return 0;
    return b->magic[7] - '0';
}
