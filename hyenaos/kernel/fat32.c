/* kernel/fat32.c — FAT32 read/write driver.
 * Supports: ls, cat (streaming), read (buffered), write/create, remove, stat.
 * All I/O uses static BSS buffers; no dynamic allocation.               */

#include "../include/fat32.h"
#include "../include/ata.h"
#include <stdint.h>

#define SEC_SZ    512u
#define FAT_EOC   0x0FFFFFF8u
#define FAT_FREE  0x00000000u
#define ATTR_RO   0x01u
#define ATTR_DIR  0x10u
#define ATTR_VOL  0x08u
#define ATTR_LFN  0x0Fu  /* Long File Name entry (attr == 0x0F exactly) */

/* ── Static sector buffers (BSS, ~2 KB total) ──────────────────────────────── */
static uint8_t  g_sec[SEC_SZ];           /* General I/O buffer             */
static uint8_t  g_fat_buf[SEC_SZ];       /* FAT sector cache                */
static uint32_t g_fat_cached = ~0u;      /* LBA of sector in g_fat_buf      */
static uint8_t  g_dir_buf[SEC_SZ];       /* Directory scan buffer           */
static uint8_t  g_wr_buf[SEC_SZ];        /* Write scratch buffer            */

/* ── BPB-derived layout ─────────────────────────────────────────────────────── */
static uint32_t g_fat_start;   /* LBA of first FAT */
static uint32_t g_fat_secs;    /* Sectors per FAT copy */
static uint32_t g_num_fats;    /* Usually 2 */
static uint32_t g_data_start;  /* LBA of cluster 2 */
static uint32_t g_secs_clus;   /* Sectors per cluster */
static uint32_t g_root_clus;   /* First cluster of root directory */
static uint32_t g_total_clus;  /* Total data clusters */
static int      g_ok = 0;

/* ── Byte-array helpers (avoid alignment issues & libc) ─────────────────────── */
static uint16_t rd16(const uint8_t *b, uint32_t o) {
    return (uint16_t)b[o] | ((uint16_t)b[o+1] << 8);
}
static uint32_t rd32(const uint8_t *b, uint32_t o) {
    return (uint32_t)b[o] | ((uint32_t)b[o+1]<<8)
         | ((uint32_t)b[o+2]<<16) | ((uint32_t)b[o+3]<<24);
}
static void wr16(uint8_t *b, uint32_t o, uint16_t v) {
    b[o]=(uint8_t)v; b[o+1]=(uint8_t)(v>>8);
}
static void wr32(uint8_t *b, uint32_t o, uint32_t v) {
    b[o]=(uint8_t)v; b[o+1]=(uint8_t)(v>>8);
    b[o+2]=(uint8_t)(v>>16); b[o+3]=(uint8_t)(v>>24);
}
static void fmemset(void *d, uint8_t v, uint32_t n) {
    uint8_t *p=(uint8_t*)d; while(n--) *p++=v;
}
static void fmemcpy(void *d, const void *s, uint32_t n) {
    uint8_t *dp=(uint8_t*)d; const uint8_t *sp=(const uint8_t*)s;
    while(n--) *dp++=*sp++;
}
static uint32_t fstrlen(const char *s) {
    uint32_t n=0; while(*s++) n++; return n;
}

/* ── Cluster / FAT helpers ──────────────────────────────────────────────────── */
static uint32_t clus_lba(uint32_t c) {
    return g_data_start + (c - 2u) * g_secs_clus;
}

static uint32_t fat_get(uint32_t c) {
    uint32_t byte_off = c * 4u;
    uint32_t sec      = g_fat_start + byte_off / SEC_SZ;
    uint32_t off      = byte_off % SEC_SZ;
    if (sec != g_fat_cached) {
        ata_read(sec, 1u, g_fat_buf);
        g_fat_cached = sec;
    }
    return rd32(g_fat_buf, off) & 0x0FFFFFFFu;
}

/* Prossimo cluster nella catena, con validazione del range.  Su disco non
 * fidato (corrotto/malevolo) una entry può puntare fuori dall'area dati o a
 * un cluster riservato: qualsiasi valore fuori da [2, g_total_clus+2) termina
 * la catena (ritorna FAT_EOC), evitando che clus_lba/fat_get calcolino LBA
 * assurdi.  NB: la protezione dai CICLI è affidata al cap d'iterazione nei
 * loop chiamanti (una catena valida non può superare g_total_clus cluster).  */
static uint32_t fat_next(uint32_t c) {
    uint32_t n = fat_get(c);
    if (n < 2u || n >= g_total_clus + 2u) return FAT_EOC;
    return n;
}

static void fat_set(uint32_t c, uint32_t val) {
    uint32_t byte_off = c * 4u;
    uint32_t sec      = g_fat_start + byte_off / SEC_SZ;
    uint32_t off      = byte_off % SEC_SZ;
    if (sec != g_fat_cached) {
        ata_read(sec, 1u, g_fat_buf);
        g_fat_cached = sec;
    }
    uint32_t existing = rd32(g_fat_buf, off);
    val = (existing & 0xF0000000u) | (val & 0x0FFFFFFFu);
    wr32(g_fat_buf, off, val);
    /* Write to all FAT copies */
    for (uint32_t i = 0; i < g_num_fats; i++)
        ata_write(sec + i * g_fat_secs, 1u, g_fat_buf);
}

static uint32_t fat_alloc(void) {
    for (uint32_t c = 2u; c < g_total_clus + 2u; c++)
        if (fat_get(c) == FAT_FREE) {
            fat_set(c, 0x0FFFFFFFu);
            return c;
        }
    return 0u;
}

static void fat_free_chain(uint32_t start) {
    uint32_t steps = g_total_clus + 2u;   /* cap anti-ciclo su FAT corrotta */
    while (start >= 2u && start < FAT_EOC && steps--) {
        uint32_t next = fat_next(start);
        fat_set(start, FAT_FREE);
        start = next;
    }
}

/* ── Name helpers ───────────────────────────────────────────────────────────── */
/* Convert "hello.txt" → 8.3 FAT entry bytes (uppercase, space-padded).
 * Returns 0 if name is too long for 8.3.                                */
static int make_83(const char *name, uint8_t out[11]) {
    fmemset(out, ' ', 11u);
    /* Find last dot */
    const char *dot = 0;
    for (const char *p = name; *p; p++) if (*p == '.') dot = p;

    uint32_t name_len = dot ? (uint32_t)(dot - name) : fstrlen(name);
    uint32_t ext_len  = dot ? fstrlen(dot + 1u) : 0u;
    if (name_len == 0u) return 0;
    /* Silently truncate to 8.3 (like classic DOS) */
    if (name_len > 8u) name_len = 8u;
    if (ext_len  > 3u) ext_len  = 3u;

    for (uint32_t i = 0; i < name_len; i++) {
        char c = name[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        out[i] = (uint8_t)c;
    }
    if (dot) {
        const char *ep = dot + 1u;
        for (uint32_t i = 0; i < ext_len; i++) {
            char c = ep[i];
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            out[8u + i] = (uint8_t)c;
        }
    }
    return 1;
}

/* Format a directory entry's 8.3 name into buf (>= 13 bytes). */
static void fmt_83(const uint8_t *e, char *buf) {
    int bi = 0;
    for (int i = 0; i < 8; i++) {
        if (e[i] == ' ') break;
        buf[bi++] = (char)e[i];
    }
    if (e[8] != ' ') {
        buf[bi++] = '.';
        for (int i = 8; i < 11; i++) {
            if (e[i] == ' ') break;
            buf[bi++] = (char)e[i];
        }
    }
    buf[bi] = 0;
}

static int name83_eq(const uint8_t *entry, const uint8_t name83[11]) {
    for (int i = 0; i < 11; i++) if (entry[i] != name83[i]) return 0;
    return 1;
}

/* ── LFN (Long File Name) support ──────────────────────────────────────────
 * LFN entries (attr == 0x0F) precede the 8.3 entry in the directory.
 * Each LFN entry holds 13 UTF-16LE characters.  Entries are stored in
 * reverse ordinal order (highest ordinal first, ordinal 1 last).
 * The highest-ordinal entry has bit 6 of ordinal set (0x40 = LAST flag).
 * g_lfn_buf accumulates chars as dir_iter walks entries.                   */

#define LFN_MAX_CHARS 260u

static char    g_lfn_buf[LFN_MAX_CHARS + 1u];  /* accumulated name (BSS)   */
static int     g_lfn_valid = 0;                  /* 1 = name ready           */
static uint8_t g_lfn_cksum = 0;                  /* expected 8.3 checksum    */

/* Rotation-sum checksum of the 11-byte 8.3 name (Microsoft FAT spec). */
static uint8_t lfn_cksum83(const uint8_t *n83) {
    uint8_t s = 0;
    for (int i = 0; i < 11; i++)
        s = (uint8_t)(((s & 1u) ? 0x80u : 0u) + (s >> 1u) + n83[i]);
    return s;
}

/* Incorporate one LFN directory entry into g_lfn_buf. */
static void lfn_add(const uint8_t *e) {
    /* Byte offsets of the 13 UTF-16LE characters in a LFN entry */
    static const uint8_t lpos[13] = {1,3,5,7,9, 14,16,18,20,22,24, 28,30};
    uint8_t ord = e[0];

    if (ord & 0x40u) {
        /* LAST_LONG_ENTRY flag: this is the highest ordinal — reset state */
        fmemset(g_lfn_buf, 0, sizeof g_lfn_buf);
        g_lfn_valid = 1;
        g_lfn_cksum = e[13];
    }
    if (!g_lfn_valid) return;

    uint32_t base = (uint32_t)((ord & 0x1Fu) - 1u) * 13u;
    if (base >= LFN_MAX_CHARS) { g_lfn_valid = 0; return; }

    for (int i = 0; i < 13; i++) {
        if (base + (uint32_t)i >= LFN_MAX_CHARS) break;
        uint16_t uc = (uint16_t)e[lpos[i]] | ((uint16_t)e[lpos[i]+1u] << 8u);
        if (uc == 0x0000u || uc == 0xFFFFu) break;   /* end of LFN string */
        /* Map UTF-16 to ASCII; non-ASCII becomes '_' */
        g_lfn_buf[base + (uint32_t)i] = (uc < 0x80u) ? (char)(uint8_t)uc : '_';
    }
}

static void lfn_clear(void) { g_lfn_valid = 0; }

/* Validate accumulated LFN against 8.3 entry e. Returns name or NULL. */
static const char *lfn_get(const uint8_t *e) {
    if (!g_lfn_valid) return 0;
    if (lfn_cksum83(e) != g_lfn_cksum) { g_lfn_valid = 0; return 0; }
    return g_lfn_buf;
}

/* Case-insensitive ASCII compare (for LFN matching). */
static int lfn_ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return 0;
    }
    return (*a == '\0' && *b == '\0');
}

/* ── Directory entry field offsets ─────────────────────────────────────────────
 * FAT32 32-byte directory entry layout (Microsoft FAT spec):
 *  0-7   name[8]          8-10  ext[3]           11  attr
 *  12    NTRes            13    CrtTimeTenth      14  CrtTime[2]
 *  16    CrtDate[2]       18    LstAccDate[2]     20  FstClusHI[2]
 *  22    WrtTime[2]       24    WrtDate[2]         26  FstClusLO[2]
 *  28    FileSize[4]
 * Total: 32 bytes.                                                        */
#define DE_ATTR      11u
#define DE_CLUSHI    20u
#define DE_CLUSLO    26u
#define DE_SIZE      28u

static uint32_t de_clus(const uint8_t *e) {
    return ((uint32_t)rd16(e, DE_CLUSHI) << 16) | rd16(e, DE_CLUSLO);
}

/* ── Directory iteration ────────────────────────────────────────────────────── */
/* Callback: receives raw 32-byte entry, sector LBA, byte offset in sector.
 * Returns 0 = continue, 1 = stop.                                         */
typedef int (*dir_cb_t)(const uint8_t *entry, uint32_t lba, uint32_t off, void *ud);

static int dir_iter(uint32_t dir_clus, dir_cb_t cb, void *ud) {
    lfn_clear();
    uint32_t clus  = dir_clus;
    uint32_t steps = g_total_clus + 2u;   /* cap anti-ciclo su directory chain corrotta */
    while (clus >= 2u && clus < FAT_EOC && steps--) {
        uint32_t base = clus_lba(clus);
        for (uint32_t s = 0; s < g_secs_clus; s++) {
            ata_read(base + s, 1u, g_dir_buf);
            for (uint32_t o = 0; o < SEC_SZ; o += 32u) {
                const uint8_t *e = g_dir_buf + o;
                if (e[0] == 0xE5u) { lfn_clear(); continue; }   /* deleted */
                if (e[DE_ATTR] == ATTR_LFN) { lfn_add(e); continue; }
                /* Regular or end-of-dir entry: call callback */
                int r = cb(e, base + s, o, ud);
                lfn_clear();   /* clear after callback consumed it via lfn_get */
                if (r) return r;
            }
        }
        clus = fat_next(clus);
    }
    return 0;
}

/* ── dir_iter callbacks ─────────────────────────────────────────────────────── */
struct find_ud { const uint8_t *name83; const char *comp;  /* comp for LFN match */
                 uint32_t clus; uint32_t size;
                 uint8_t attr; uint32_t e_lba; uint32_t e_off; int found; };

static int cb_find(const uint8_t *e, uint32_t lba, uint32_t off, void *ud) {
    struct find_ud *f = (struct find_ud *)ud;
    if (e[0] == 0x00u) return 1;   /* end of directory */
    if (e[0] == 0xE5u) return 0;   /* deleted */
    uint8_t attr = e[DE_ATTR];
    if (attr == ATTR_LFN || (attr & ATTR_VOL)) return 0;

    /* Match by 8.3 name first; fall back to LFN if available */
    int matched = name83_eq(e, f->name83);
    if (!matched && f->comp) {
        const char *lfn = lfn_get(e);
        if (lfn) matched = lfn_ci_eq(lfn, f->comp);
    }
    if (!matched) return 0;

    f->clus  = de_clus(e);
    f->size  = rd32(e, DE_SIZE);
    f->attr  = attr;
    f->e_lba = lba;
    f->e_off = off;
    f->found = 1;
    return 1;
}

struct ls_ud { void (*cb)(const char *, uint32_t, int); };
static int cb_ls(const uint8_t *e, uint32_t lba, uint32_t off, void *ud) {
    (void)lba; (void)off;
    if (e[0] == 0x00u) return 1;
    if (e[0] == 0xE5u) return 0;
    uint8_t attr = e[DE_ATTR];
    if (attr == ATTR_LFN || (attr & ATTR_VOL)) return 0;
    if (e[0] == '.' ) return 0;   /* skip . and .. */

    /* Use LFN name if valid, otherwise format the 8.3 name */
    char name[261];
    const char *lfn = lfn_get(e);
    if (lfn) {
        uint32_t i = 0;
        while (lfn[i] && i < 260u) { name[i] = lfn[i]; i++; }
        name[i] = '\0';
    } else {
        fmt_83(e, name);   /* name[13] is enough but char[261] is safe */
    }

    ((struct ls_ud *)ud)->cb(name, rd32(e, DE_SIZE), (attr & ATTR_DIR) ? 1 : 0);
    return 0;
}

struct free_ud { uint32_t lba; uint32_t off; int found; };
static int cb_free_slot(const uint8_t *e, uint32_t lba, uint32_t off, void *ud) {
    struct free_ud *f = (struct free_ud *)ud;
    if (e[0] == 0x00u || e[0] == 0xE5u) {
        f->lba = lba; f->off = off; f->found = 1; return 1;
    }
    return 0;
}

/* ── Path resolution ────────────────────────────────────────────────────────── */
/* Split path on '/', resolve each component starting from dir_clus.
 * Returns 1 if found; sets *clus_out, *size_out, *attr_out.              */
static int resolve(const char *path, uint32_t *clus_out,
                   uint32_t *size_out, uint8_t *attr_out) {
    uint32_t cur = g_root_clus;
    *size_out = 0u; *attr_out = ATTR_DIR;

    const char *p = path;
    if (*p == '/') p++;

    while (*p) {
        /* Extract one component — buffer large enough for LFN names */
        char comp[261]; uint32_t ci = 0;
        while (*p && *p != '/' && ci < 260u) comp[ci++] = *p++;
        comp[ci] = 0;
        if (*p == '/') p++;
        if (ci == 0u) continue;

        uint8_t n83[11];
        make_83(comp, n83);   /* generates best-effort 8.3; LFN fallback below */

        struct find_ud fu; fmemset(&fu, 0, sizeof fu);
        fu.name83 = n83;
        fu.comp   = comp;   /* pass original for LFN comparison */
        dir_iter(cur, cb_find, &fu);
        if (!fu.found) return 0;

        cur = fu.clus; *size_out = fu.size; *attr_out = fu.attr;
        if (*p && !(fu.attr & ATTR_DIR)) return 0; /* not a dir, can't descend */
    }
    *clus_out = cur;
    return 1;
}

/* ── Public API ─────────────────────────────────────────────────────────────── */
int fat32_ready(void) { return g_ok; }

/* Barriera di durabilità per userspace/kernel.  Le scritture FAT sono
 * write-through e ata_write flusha ogni settore, quindi qui basta la barriera
 * hardware esplicita; il punto d'aggancio esiste per futuri layer di cache.   */
void fat32_sync(void) {
    if (g_ok) ata_flush();
}

int fat32_init(void) {
    g_ok = 0;
    if (!ata_ready()) return 0;

    if (!ata_read(0u, 1u, g_sec)) return 0;

    /* Verify FAT32 signature */
    if (rd16(g_sec, 510u) != 0xAA55u) return 0;
    /* BPB_Media should be 0xF8 for fixed disk; accept any value */
    if (g_sec[82] != 'F' || g_sec[83] != 'A' || g_sec[84] != 'T') return 0;

    uint16_t bytes_per_sec = rd16(g_sec, 11u);
    if (bytes_per_sec != 512u) return 0;   /* only 512-byte sectors */

    g_secs_clus  = g_sec[13];
    uint16_t res = rd16(g_sec, 14u);
    g_num_fats   = g_sec[16];
    g_fat_secs   = rd32(g_sec, 36u);
    g_root_clus  = rd32(g_sec, 44u);
    g_fat_start  = (uint32_t)res;
    g_data_start = g_fat_start + g_num_fats * g_fat_secs;
    uint32_t total_sec = rd32(g_sec, 32u);
    g_total_clus = (total_sec - g_data_start) / g_secs_clus;

    if (g_secs_clus == 0u || g_num_fats == 0u || g_fat_secs == 0u) return 0;
    if (g_root_clus < 2u) return 0;

    g_fat_cached = ~0u;
    g_ok = 1;
    return 1;
}

int fat32_ls(const char *path, void (*cb)(const char *name, uint32_t size, int is_dir)) {
    if (!g_ok) return 0;
    uint32_t clus, size; uint8_t attr;
    if (!resolve(path, &clus, &size, &attr)) return 0;
    if (!(attr & ATTR_DIR)) return 0;
    struct ls_ud ud; ud.cb = cb;
    dir_iter(clus, cb_ls, &ud);
    return 1;
}

/* ── fat32_readdir_idx ────────────────────────────────────────────────────
 * Return the idx-th entry (0-based, skipping . and ..) of directory path.
 *  1 → found  (name copied to name_buf, *is_dir_out set)
 *  0 → idx past end
 * -1 → path not found or not a directory                                 */
struct rdir_ud {
    uint32_t target; uint32_t count;
    char    *namebuf; uint32_t namelen;
    int      is_dir;  int      found;
};

static int cb_rdir(const uint8_t *e, uint32_t lba, uint32_t off, void *ud) {
    (void)lba; (void)off;
    if (e[0] == 0x00u) return 1;   /* end of directory */
    if (e[0] == 0xE5u) return 0;
    uint8_t attr = e[DE_ATTR];
    if (attr == ATTR_LFN || (attr & ATTR_VOL)) return 0;
    if (e[0] == '.') return 0;     /* skip . and .. */

    struct rdir_ud *d = (struct rdir_ud *)ud;
    if (d->count == d->target) {
        const char *lfn = lfn_get(e);
        if (lfn) {
            uint32_t i = 0;
            while (lfn[i] && i + 1 < d->namelen) { d->namebuf[i] = lfn[i]; i++; }
            d->namebuf[i] = '\0';
        } else {
            char fn83[14]; fmt_83(e, fn83);
            uint32_t i = 0;
            while (fn83[i] && i + 1 < d->namelen) { d->namebuf[i] = fn83[i]; i++; }
            d->namebuf[i] = '\0';
        }
        d->is_dir = (attr & ATTR_DIR) ? 1 : 0;
        d->found  = 1;
        return 1;
    }
    d->count++;
    return 0;
}

int fat32_readdir_idx(const char *path, uint32_t idx,
                      char *name_buf, uint32_t namelen, int *is_dir_out) {
    if (!g_ok) return -1;
    uint32_t clus, size; uint8_t attr;
    if (!resolve(path, &clus, &size, &attr)) return -1;
    if (!(attr & ATTR_DIR)) return -1;
    struct rdir_ud ud;
    ud.target = idx; ud.count = 0;
    ud.namebuf = name_buf; ud.namelen = namelen;
    ud.is_dir = 0; ud.found = 0;
    dir_iter(clus, cb_rdir, &ud);
    if (is_dir_out) *is_dir_out = ud.is_dir;
    return ud.found ? 1 : 0;
}

int fat32_stat(const char *path, uint32_t *size_out, int *is_dir_out) {
    if (!g_ok) return 0;
    uint32_t clus; uint8_t attr;
    uint32_t dummy_sz;
    if (!size_out) size_out = &dummy_sz;   /* resolve() scrive sempre *size_out */
    if (!resolve(path, &clus, size_out, &attr)) return 0;
    if (is_dir_out) *is_dir_out = (attr & ATTR_DIR) ? 1 : 0;
    return 1;
}

/* Streaming read — cb called once per sector of file data */
int fat32_cat(const char *path, void (*cb)(const uint8_t *data, uint32_t len)) {
    if (!g_ok) return 0;
    uint32_t clus, fsize; uint8_t attr;
    if (!resolve(path, &clus, &fsize, &attr)) return 0;
    if (attr & ATTR_DIR) return 0;

    uint32_t remaining = fsize;
    uint32_t c = clus;
    uint32_t steps = g_total_clus + 2u;   /* cap anti-ciclo */
    while (c >= 2u && c < FAT_EOC && remaining > 0u && steps--) {
        uint32_t base = clus_lba(c);
        for (uint32_t s = 0; s < g_secs_clus && remaining > 0u; s++) {
            ata_read(base + s, 1u, g_sec);
            uint32_t chunk = remaining < SEC_SZ ? remaining : SEC_SZ;
            cb(g_sec, chunk);
            remaining -= chunk;
        }
        c = fat_next(c);
    }
    return 1;
}

/* Buffered read — reads into caller-provided buffer */
int fat32_read(const char *path, uint8_t *buf, uint32_t *size_inout) {
    if (!g_ok) return 0;
    uint32_t clus, fsize; uint8_t attr;
    if (!resolve(path, &clus, &fsize, &attr)) return 0;
    if (attr & ATTR_DIR) return 0;

    uint32_t maxsz    = *size_inout < fsize ? *size_inout : fsize;
    uint32_t remaining = maxsz;
    uint8_t *dst = buf;
    uint32_t c = clus;
    uint32_t steps = g_total_clus + 2u;   /* cap anti-ciclo */
    while (c >= 2u && c < FAT_EOC && remaining > 0u && steps--) {
        uint32_t base = clus_lba(c);
        for (uint32_t s = 0; s < g_secs_clus && remaining > 0u; s++) {
            ata_read(base + s, 1u, g_sec);
            uint32_t chunk = remaining < SEC_SZ ? remaining : SEC_SZ;
            fmemcpy(dst, g_sec, chunk);
            dst       += chunk;
            remaining -= chunk;
        }
        c = fat_next(c);
    }
    *size_inout = maxsz - remaining;
    return 1;
}

int fat32_write(const char *path, const uint8_t *data, uint32_t size) {
    if (!g_ok) return 0;

    /* Split path: parent dir and filename */
    const char *slash = 0;
    for (const char *p = path; *p; p++) if (*p == '/') slash = p;

    char parent[64]; fmemset(parent, 0, sizeof parent);
    const char *fname;
    if (slash) {
        uint32_t plen = (uint32_t)(slash - path);
        if (plen >= sizeof parent) return 0;
        fmemcpy(parent, path, plen);
        fname = slash + 1u;
    } else {
        fname = path;
    }

    /* Resolve parent directory */
    uint32_t dir_clus, dummy_sz; uint8_t dummy_attr;
    if (parent[0]) {
        if (!resolve(parent, &dir_clus, &dummy_sz, &dummy_attr)) return 0;
        if (!(dummy_attr & ATTR_DIR)) return 0;
    } else {
        dir_clus = g_root_clus;
    }

    uint8_t name83[11];
    if (!make_83(fname, name83)) return 0;

    /* Check if file already exists */
    struct find_ud fu; fmemset(&fu, 0, sizeof fu); fu.name83 = name83; fu.comp = fname;
    dir_iter(dir_clus, cb_find, &fu);
    uint32_t old_clus = 0u;
    if (fu.found) {
        if (fu.attr & ATTR_DIR) return 0;   /* can't overwrite directory */
        old_clus = fu.clus;
    }

    /* Allocate cluster chain for new data */
    uint32_t first_clus = 0u;
    if (size > 0u) {
        uint32_t secs  = (size + SEC_SZ - 1u) / SEC_SZ;
        uint32_t cluss = (secs + g_secs_clus - 1u) / g_secs_clus;
        uint32_t prev  = 0u;
        for (uint32_t i = 0u; i < cluss; i++) {
            uint32_t c = fat_alloc();
            if (!c) {
                if (first_clus) fat_free_chain(first_clus);
                return 0;
            }
            if (i == 0u) first_clus = c;
            else         fat_set(prev, c);
            prev = c;
        }

        /* Write data */
        const uint8_t *dp = data;
        uint32_t rem = size;
        uint32_t c = first_clus;
        uint32_t steps = g_total_clus + 2u;   /* cap anti-ciclo */
        while (c >= 2u && c < FAT_EOC && rem > 0u && steps--) {
            uint32_t base = clus_lba(c);
            for (uint32_t s = 0; s < g_secs_clus && rem > 0u; s++) {
                fmemset(g_wr_buf, 0, SEC_SZ);
                uint32_t chunk = rem < SEC_SZ ? rem : SEC_SZ;
                fmemcpy(g_wr_buf, dp, chunk);
                ata_write(base + s, 1u, g_wr_buf);
                dp  += chunk;
                rem -= chunk;
            }
            c = fat_next(c);
        }
    }

    /* Update or create directory entry.
     * ORDINE CRASH-SAFE: dati scritti (sopra) → dir entry aggiornata (qui) →
     * SOLO DOPO si libera la vecchia catena.  Così in ogni stato intermedio la
     * dir entry punta a una catena completa e valida: un crash può al più
     * lasciare cluster orfani (spazio perso, recuperabile), mai una entry che
     * punta a cluster liberati/riallocabili (che sarebbe corruzione).          */
    if (fu.found) {
        /* Overwrite in-place */
        ata_read(fu.e_lba, 1u, g_dir_buf);
        uint8_t *e = g_dir_buf + fu.e_off;
        wr16(e, DE_CLUSHI, (uint16_t)(first_clus >> 16));
        wr16(e, DE_CLUSLO, (uint16_t)(first_clus & 0xFFFFu));
        wr32(e, DE_SIZE,   size);
        ata_write(fu.e_lba, 1u, g_dir_buf);
    } else {
        /* Find a free slot in the directory */
        struct free_ud fu2; fmemset(&fu2, 0, sizeof fu2);
        dir_iter(dir_clus, cb_free_slot, &fu2);

        if (!fu2.found) {
            /* Extend directory with a new cluster */
            uint32_t last = dir_clus;
            uint32_t steps = g_total_clus + 2u;   /* cap anti-ciclo */
            for (uint32_t nxt = fat_next(last); nxt >= 2u && nxt < FAT_EOC && steps--;
                 last = nxt, nxt = fat_next(last)) {}
            uint32_t nc = fat_alloc();
            if (!nc) { if (first_clus) fat_free_chain(first_clus); return 0; }
            fat_set(last, nc);
            uint32_t base = clus_lba(nc);
            fmemset(g_wr_buf, 0, SEC_SZ);
            for (uint32_t s = 0; s < g_secs_clus; s++)
                ata_write(base + s, 1u, g_wr_buf);
            fu2.lba = base; fu2.off = 0u; fu2.found = 1;
        }

        ata_read(fu2.lba, 1u, g_dir_buf);
        uint8_t *e = g_dir_buf + fu2.off;
        fmemset(e, 0, 32u);
        fmemcpy(e, name83, 11u);
        e[DE_ATTR] = 0x20u;   /* ATTR_ARCHIVE */
        wr16(e, DE_CLUSHI, (uint16_t)(first_clus >> 16));
        wr16(e, DE_CLUSLO, (uint16_t)(first_clus & 0xFFFFu));
        wr32(e, DE_SIZE, size);
        ata_write(fu2.lba, 1u, g_dir_buf);
    }

    /* Ora che la dir entry punta alla nuova catena, la vecchia è liberabile. */
    if (old_clus) fat_free_chain(old_clus);
    return 1;
}

int fat32_remove(const char *path) {
    if (!g_ok) return 0;

    /* Split to parent + filename */
    const char *slash = 0;
    for (const char *p = path; *p; p++) if (*p == '/') slash = p;
    char parent[64]; fmemset(parent, 0, sizeof parent);
    const char *fname;
    if (slash) {
        uint32_t plen = (uint32_t)(slash - path);
        if (plen >= sizeof parent) return 0;
        fmemcpy(parent, path, plen);
        fname = slash + 1u;
    } else { fname = path; }

    uint32_t dir_clus, dummy_sz; uint8_t dummy_attr;
    if (parent[0]) {
        if (!resolve(parent, &dir_clus, &dummy_sz, &dummy_attr)) return 0;
    } else { dir_clus = g_root_clus; }

    uint8_t name83[11];
    if (!make_83(fname, name83)) return 0;

    struct find_ud fu; fmemset(&fu, 0, sizeof fu); fu.name83 = name83; fu.comp = fname;
    dir_iter(dir_clus, cb_find, &fu);
    if (!fu.found) return 0;
    if (fu.attr & ATTR_DIR) return 0;   /* only files */

    /* Free cluster chain */
    fat_free_chain(fu.clus);

    /* Mark directory entry as deleted (0xE5) */
    ata_read(fu.e_lba, 1u, g_dir_buf);
    g_dir_buf[fu.e_off] = 0xE5u;
    ata_write(fu.e_lba, 1u, g_dir_buf);
    return 1;
}

int fat32_mkdir(const char *path) {
    if (!g_ok) return 0;

    /* Split into parent + dirname */
    const char *slash = 0;
    for (const char *p = path; *p; p++) if (*p == '/') slash = p;
    char parent[64]; fmemset(parent, 0, sizeof parent);
    const char *dname;
    if (slash) {
        uint32_t plen = (uint32_t)(slash - path);
        if (plen >= sizeof parent) return 0;
        fmemcpy(parent, path, plen);
        dname = slash + 1u;
    } else { dname = path; }

    uint32_t dir_clus, dummy_sz; uint8_t dummy_attr;
    if (parent[0]) {
        if (!resolve(parent, &dir_clus, &dummy_sz, &dummy_attr)) return 0;
        if (!(dummy_attr & ATTR_DIR)) return 0;
    } else { dir_clus = g_root_clus; }

    uint8_t name83[11];
    if (!make_83(dname, name83)) return 0;

    /* Check if name already exists */
    struct find_ud fu; fmemset(&fu, 0, sizeof fu); fu.name83 = name83; fu.comp = dname;
    dir_iter(dir_clus, cb_find, &fu);
    if (fu.found) return 0;  /* already exists */

    /* Allocate one cluster for the new directory */
    uint32_t new_clus = fat_alloc();
    if (!new_clus) return 0;

    /* Zero out the cluster and write . and .. entries */
    uint32_t base = clus_lba(new_clus);
    fmemset(g_wr_buf, 0, SEC_SZ);
    for (uint32_t s = 0; s < g_secs_clus; s++) ata_write(base + s, 1u, g_wr_buf);

    /* . entry (current dir) */
    ata_read(base, 1u, g_wr_buf);
    uint8_t *e = g_wr_buf;
    fmemset(e, ' ', 11u); e[0] = '.';
    e[DE_ATTR] = ATTR_DIR;
    wr16(e, DE_CLUSHI, (uint16_t)(new_clus >> 16));
    wr16(e, DE_CLUSLO, (uint16_t)(new_clus & 0xFFFFu));
    /* .. entry (parent dir) */
    e += 32u;
    fmemset(e, ' ', 11u); e[0] = '.'; e[1] = '.';
    e[DE_ATTR] = ATTR_DIR;
    wr16(e, DE_CLUSHI, (uint16_t)(dir_clus >> 16));
    wr16(e, DE_CLUSLO, (uint16_t)(dir_clus & 0xFFFFu));
    ata_write(base, 1u, g_wr_buf);

    /* Create directory entry in parent */
    struct free_ud fu2; fmemset(&fu2, 0, sizeof fu2);
    dir_iter(dir_clus, cb_free_slot, &fu2);
    if (!fu2.found) {
        /* Extend parent directory */
        uint32_t last = dir_clus;
        uint32_t steps = g_total_clus + 2u;   /* cap anti-ciclo */
        for (uint32_t nxt = fat_next(last); nxt >= 2u && nxt < FAT_EOC && steps--;
             last = nxt, nxt = fat_next(last)) {}
        uint32_t nc = fat_alloc();
        if (!nc) { fat_free_chain(new_clus); return 0; }
        fat_set(last, nc);
        uint32_t b2 = clus_lba(nc);
        fmemset(g_wr_buf, 0, SEC_SZ);
        for (uint32_t s = 0; s < g_secs_clus; s++) ata_write(b2 + s, 1u, g_wr_buf);
        fu2.lba = b2; fu2.off = 0u; fu2.found = 1;
    }
    ata_read(fu2.lba, 1u, g_dir_buf);
    e = g_dir_buf + fu2.off;
    fmemset(e, 0, 32u);
    fmemcpy(e, name83, 11u);
    e[DE_ATTR] = ATTR_DIR;
    wr16(e, DE_CLUSHI, (uint16_t)(new_clus >> 16));
    wr16(e, DE_CLUSLO, (uint16_t)(new_clus & 0xFFFFu));
    wr32(e, DE_SIZE, 0u);
    ata_write(fu2.lba, 1u, g_dir_buf);
    return 1;
}

/* Disk usage helpers */
uint32_t fat32_free_kb(void) {
    if (!g_ok) return 0u;
    uint32_t free_clus = 0u;
    for (uint32_t c = 2u; c < g_total_clus + 2u; c++)
        if (fat_get(c) == FAT_FREE) free_clus++;
    return (free_clus * g_secs_clus * SEC_SZ) / 1024u;
}

uint32_t fat32_total_kb(void) {
    if (!g_ok) return 0u;
    return (g_total_clus * g_secs_clus * SEC_SZ) / 1024u;
}
