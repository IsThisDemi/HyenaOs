#include "../include/vfs.h"
#include "../include/multiboot2.h"
#include "../include/pmm.h"
#include "../include/mm.h"
#include <stdint.h>
#include <stddef.h>

/* ── USTAR header (512 bytes) ─────────────────────────────────────────────
 * Standard POSIX.1-1988 tar format.  Every file is preceded by a 512-byte
 * header; data follows immediately, padded to the next 512-byte boundary.
 * Two consecutive all-zero blocks mark the end of the archive.           */
typedef struct {
    char name[100];
    char mode[8];
    char uid[8];
    char gid[8];
    char size[12];      /* octal ASCII, null-padded */
    char mtime[12];
    char checksum[8];
    char typeflag;      /* '0' or '\0' = regular, '5' = directory        */
    char linkname[100];
    char magic[6];      /* "ustar"                                        */
    char version[2];
    char uname[32];
    char gname[32];
    char devmajor[8];
    char devminor[8];
    char prefix[155];
    char pad[12];
} __attribute__((packed)) ustar_hdr_t;

/* ── Module state ─────────────────────────────────────────────────────── */
static const uint8_t *initrd_base = NULL;
static uint64_t       initrd_size = 0;

/* ── Helpers ──────────────────────────────────────────────────────────── */

static uint64_t octal_to_u64(const char *s, int len) {
    uint64_t v = 0;
    for (int i = 0; i < len && s[i] >= '0' && s[i] <= '7'; i++)
        v = v * 8 + (uint64_t)(s[i] - '0');
    return v;
}

static int str_eq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == '\0' && *b == '\0';
}

/* Strip a leading "./" that GNU/BSD tar adds when archiving with -C dir . */
static const char *strip_dotslash(const char *s) {
    return (s[0] == '.' && s[1] == '/') ? s + 2 : s;
}

/* ── vfs_init ─────────────────────────────────────────────────────────── */
void vfs_init(void *mbi) {
    mb2_tag_t *tag = (mb2_tag_t *)((uint8_t *)mbi + 8);

    while (tag->type != MB2_TAG_END) {
        if (tag->type == MB2_TAG_MODULE) {
            mb2_module_tag_t *mod = (mb2_module_tag_t *)tag;
            initrd_base = (const uint8_t *)p2v((uint64_t)mod->mod_start);
            initrd_size = (uint64_t)(mod->mod_end - mod->mod_start);
            /* Reserve the initrd pages in the PMM before any allocation */
            pmm_reserve((uint64_t)mod->mod_start,
                        (uint64_t)(mod->mod_end - mod->mod_start));
            break;
        }
        uintptr_t next = (uintptr_t)tag + tag->size;
        tag = (mb2_tag_t *)((next + 7) & ~7UL);
    }
}

/* ── USTAR iteration helper ───────────────────────────────────────────── */

/* Advance p past one USTAR entry (header + padded data).
 * Returns NULL if the archive ends or p would go past end.              */
static const uint8_t *ustar_next(const uint8_t *p, const uint8_t *end) {
    if (p + 512 > end) return NULL;
    const ustar_hdr_t *hdr = (const ustar_hdr_t *)p;
    if (hdr->name[0] == '\0') return NULL;         /* end-of-archive     */
    uint64_t fsize = octal_to_u64(hdr->size, 12);
    uint64_t skip  = 512 + ((fsize + 511) & ~(uint64_t)511);
    return (p + skip <= end) ? p + skip : NULL;
}

/* ── vfs_open ─────────────────────────────────────────────────────────── */
const uint8_t *vfs_open(const char *path, uint64_t *size_out) {
    if (!initrd_base || !path) return NULL;
    const uint8_t *p   = initrd_base;
    const uint8_t *end = initrd_base + initrd_size;

    while (p && p + 512 <= end) {
        const ustar_hdr_t *hdr = (const ustar_hdr_t *)p;
        if (hdr->name[0] == '\0') break;

        uint64_t fsize = octal_to_u64(hdr->size, 12);

        if (hdr->typeflag == '0' || hdr->typeflag == '\0') {
            const char *name = strip_dotslash(hdr->name);
            if (str_eq(name, path)) {
                if (size_out) *size_out = fsize;
                return p + 512;
            }
        }
        p = ustar_next(p, end);
    }
    return NULL;
}

/* ── vfs_readdir ──────────────────────────────────────────────────────── */
uint32_t vfs_readdir(uint32_t idx, char *buf, uint64_t buflen) {
    if (!initrd_base || !buf || buflen == 0) return 0;
    const uint8_t *p   = initrd_base;
    const uint8_t *end = initrd_base + initrd_size;
    uint32_t count = 0;

    while (p && p + 512 <= end) {
        const ustar_hdr_t *hdr = (const ustar_hdr_t *)p;
        if (hdr->name[0] == '\0') break;

        if (hdr->typeflag == '0' || hdr->typeflag == '\0') {
            const char *name = strip_dotslash(hdr->name);
            if (name[0] != '\0') {
                if (count == idx) {
                    uint64_t i = 0;
                    while (name[i] && i + 1 < buflen) { buf[i] = name[i]; i++; }
                    buf[i] = '\0';
                    return (uint32_t)i;
                }
                count++;
            }
        }
        p = ustar_next(p, end);
    }
    return 0;
}

/* ── vfs_ls ───────────────────────────────────────────────────────────── */
void vfs_ls(void (*cb)(const char *name)) {
    if (!initrd_base || !cb) return;
    const uint8_t *p   = initrd_base;
    const uint8_t *end = initrd_base + initrd_size;

    while (p && p + 512 <= end) {
        const ustar_hdr_t *hdr = (const ustar_hdr_t *)p;
        if (hdr->name[0] == '\0') break;

        if (hdr->typeflag == '0' || hdr->typeflag == '\0') {
            const char *name = strip_dotslash(hdr->name);
            if (name[0] != '\0')   /* skip the bare "." entry if present */
                cb(name);
        }
        p = ustar_next(p, end);
    }
}
