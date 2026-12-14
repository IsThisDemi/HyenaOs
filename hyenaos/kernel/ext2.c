#include "../include/ext2.h"
#include "../include/ata.h"
#include <stdint.h>

/* ── Strutture on-disk ext2 (rev 0/1) ────────────────────────────────────────
 * Riferimento: OSDev Ext2, nongnu ext2-doc.  Tutti i campi little-endian.      */

typedef struct __attribute__((packed)) {
    uint32_t inodes_count;
    uint32_t blocks_count;
    uint32_t r_blocks_count;
    uint32_t free_blocks_count;
    uint32_t free_inodes_count;
    uint32_t first_data_block;
    uint32_t log_block_size;     /* block size = 1024 << log_block_size        */
    uint32_t log_frag_size;
    uint32_t blocks_per_group;
    uint32_t frags_per_group;
    uint32_t inodes_per_group;
    uint32_t mtime;
    uint32_t wtime;
    uint16_t mnt_count;
    uint16_t max_mnt_count;
    uint16_t magic;              /* 0xEF53                                     */
    uint16_t state;
    uint16_t errors;
    uint16_t minor_rev;
    uint32_t lastcheck;
    uint32_t checkinterval;
    uint32_t creator_os;
    uint32_t rev_level;          /* 0 = rev0 (inode 128B), 1 = dynamic         */
    uint16_t def_resuid;
    uint16_t def_resgid;
    /* rev1+ */
    uint32_t first_ino;
    uint16_t inode_size;
    uint16_t block_group_nr;
    uint32_t feature_compat;
    uint32_t feature_incompat;
    uint32_t feature_ro_compat;
    uint8_t  uuid[16];
    char     volume_name[16];
    /* … resto non necessario                                                  */
} ext2_superblock_t;

typedef struct __attribute__((packed)) {
    uint32_t block_bitmap;
    uint32_t inode_bitmap;
    uint32_t inode_table;
    uint16_t free_blocks_count;
    uint16_t free_inodes_count;
    uint16_t used_dirs_count;
    uint16_t pad;
    uint8_t  reserved[12];
} ext2_bgd_t;

typedef struct __attribute__((packed)) {
    uint16_t mode;               /* tipo (top 4 bit) + permessi (low 12)       */
    uint16_t uid;
    uint32_t size;               /* size (low 32 bit)                          */
    uint32_t atime, ctime, mtime, dtime;
    uint16_t gid;
    uint16_t links_count;
    uint32_t blocks;             /* in settori da 512 byte                     */
    uint32_t flags;
    uint32_t osd1;
    uint32_t block[15];          /* 12 diretti, 1 single, 1 double, 1 triple   */
    uint32_t generation;
    uint32_t file_acl;
    uint32_t size_high;          /* dir_acl / size alto per file regolari      */
    uint32_t faddr;
    uint8_t  osd2[12];
} ext2_inode_t;

typedef struct __attribute__((packed)) {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    /* seguito da name[name_len] */
} ext2_dirent_t;

#define EXT2_MAGIC     0xEF53u
#define EXT2_ROOT_INO  2u
#define EXT2_S_IFMT    0xF000u
#define EXT2_S_IFDIR   0x4000u
#define EXT2_S_IFREG   0x8000u
#define EXT2_S_IFLNK   0xA000u

/* Diritti richiesti (maschera rwx). */
#define ACC_R  4u
#define ACC_W  2u
#define ACC_X  1u

/* Controllo permessi Unix: root (uid 0) bypassa; altrimenti si scelgono i bit
 * owner/group/other in base a uid/gid del chiamante.  1 = accesso concesso.   */
static int perm_ok(uint16_t mode, uint16_t fuid, uint16_t fgid, uint32_t want,
                   uint32_t uid, uint32_t gid) {
    if (uid == 0) return 1;                     /* root                        */
    uint32_t bits;
    if (uid == fuid)      bits = (mode >> 6) & 7u;
    else if (gid == fgid) bits = (mode >> 3) & 7u;
    else                  bits = mode & 7u;
    return (bits & want) == want;
}

/* ── Stato del volume montato ────────────────────────────────────────────── */
static int      g_mounted = 0;
static ext2_superblock_t g_sb;
static uint32_t g_block_size = 1024;
static uint32_t g_spb        = 2;      /* settori (512B) per blocco            */
static uint32_t g_inode_size = 128;
static uint32_t g_bgdt_block = 2;      /* blocco della tabella descrittori     */
static uint32_t g_ngroups    = 0;

/* Buffer scratch (blocco corrente + indiretto + bitmap).  Max block size 4096. */
static uint8_t  g_blk[4096];
static uint8_t  g_ind[4096];
static uint8_t  g_bm[4096];             /* bitmap alloc (non collide con g_blk) */
static uint8_t  g_sbbuf[1024];          /* superblock raw (per riscrittura)     */
void ext2_set_clean(int clean);

/* Tipi di dirent (file_type) */
#define EXT2_FT_REG  1u
#define EXT2_FT_DIR  2u

/* ── helper ────────────────────────────────────────────────────────────────── */
static void e_memcpy(void *d, const void *s, uint32_t n) {
    uint8_t *dd = d; const uint8_t *ss = s;
    uint32_t i = 0;
    if ((((uintptr_t)dd | (uintptr_t)ss) & 7) == 0)
        for (; i + 8 <= n; i += 8) *(uint64_t *)(dd + i) = *(const uint64_t *)(ss + i);
    for (; i < n; i++) dd[i] = ss[i];
}
static void e_memset(void *d, uint8_t v, uint32_t n) {
    uint8_t *dd = d; for (uint32_t i = 0; i < n; i++) dd[i] = v;
}
static uint32_t e_strlen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
static int e_strncmp(const char *a, const char *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) { if (a[i] != b[i]) return 1; }
    return 0;
}

/* ── Block cache ────────────────────────────────────────────────────────────
 * Metadata (superblock, group descriptors, bitmaps, inode tables, directories,
 * indirect blocks) is read through a set-associative LRU cache: a path lookup
 * or a stat then costs no disk request once warm.  Writes go to the disk at
 * once (write-through) and refresh a cached copy, but do not add one, so a
 * large file write does not flush the metadata out.  File data is read
 * around the cache (ext2_ino_read_pages): the page cache above keeps it. */
#define BC_SETS 512
#define BC_WAYS 8                                /* 4096 blocks: 16 MB at 4 KB */
typedef struct { uint32_t blk, age; uint8_t *data; } bc_ent_t;
static bc_ent_t g_bc[BC_SETS][BC_WAYS];
static uint32_t g_bc_clock;
extern void *kmalloc(uint64_t);

static bc_ent_t *bc_find(uint32_t blk) {
    bc_ent_t *set = g_bc[blk % BC_SETS];
    for (int w = 0; w < BC_WAYS; w++) if (set[w].blk == blk && set[w].data) return &set[w];
    return 0;
}
static void bc_insert(uint32_t blk, const void *src) {
    bc_ent_t *set = g_bc[blk % BC_SETS], *v = &set[0];
    for (int w = 0; w < BC_WAYS; w++) {
        if (!set[w].data || !set[w].blk) { v = &set[w]; break; }
        if (set[w].age < v->age) v = &set[w];
    }
    if (!v->data && !(v->data = kmalloc(4096))) return;
    v->blk = blk; v->age = ++g_bc_clock;
    e_memcpy(v->data, src, g_block_size);
}
static void bc_forget_all(void) {
    for (int i = 0; i < BC_SETS; i++) for (int w = 0; w < BC_WAYS; w++) g_bc[i][w].blk = 0;
}

/* The page cache above (kernel/arch/arm64/file.c) caches file contents by
 * inode: it is told when an inode goes away or is rewritten by name. */
__attribute__((weak)) void ext2_hook_freed(uint32_t ino) { (void)ino; }
/* Wall-clock seconds for timestamps (the kernel provides it). */
__attribute__((weak)) uint32_t ext2_hook_now(void) { return 0; }
__attribute__((weak)) void ext2_hook_rewritten(uint32_t ino, uint32_t size) { (void)ino; (void)size; }

/* Legge un blocco ext2 (`blk`) in `dst` (g_block_size byte). */
static int read_block(uint32_t blk, void *dst) {
    if (!blk) { /* blocco "buco": zero-fill */
        uint8_t *d = dst;
        for (uint32_t i = 0; i < g_block_size; i++) d[i] = 0;
        return 1;
    }
    bc_ent_t *e = bc_find(blk);
    if (e) { e->age = ++g_bc_clock; e_memcpy(dst, e->data, g_block_size); return 1; }
    if (!ata_read_slave(blk * g_spb, g_spb, dst)) return 0;
    bc_insert(blk, dst);
    return 1;
}

/* Scrive un blocco ext2 (`blk`) da `src`. */
static int write_block(uint32_t blk, const void *src) {
    if (!blk) return 0;
    bc_ent_t *e = bc_find(blk);
    if (e) e_memcpy(e->data, src, g_block_size);       /* keep the cached copy exact */
    return ata_write_slave(blk * g_spb, g_spb, src);
}

/* Legge l'inode `ino` (1-based). */
static int read_inode(uint32_t ino, ext2_inode_t *out) {
    if (ino == 0) return 0;
    uint32_t group = (ino - 1) / g_sb.inodes_per_group;
    uint32_t index = (ino - 1) % g_sb.inodes_per_group;
    if (group >= g_ngroups) return 0;

    /* Leggi il descrittore del gruppo (nel blocco BGDT). */
    uint32_t bgd_per_block = g_block_size / sizeof(ext2_bgd_t);
    uint32_t bgd_block = g_bgdt_block + group / bgd_per_block;
    uint32_t bgd_idx   = group % bgd_per_block;
    if (!read_block(bgd_block, g_blk)) return 0;
    ext2_bgd_t bgd;
    e_memcpy(&bgd, g_blk + bgd_idx * sizeof(ext2_bgd_t), sizeof(ext2_bgd_t));

    /* Posizione dell'inode nella inode table. */
    uint32_t byte_off   = index * g_inode_size;
    uint32_t itbl_block = bgd.inode_table + byte_off / g_block_size;
    uint32_t in_off     = byte_off % g_block_size;
    if (!read_block(itbl_block, g_blk)) return 0;
    e_memcpy(out, g_blk + in_off, sizeof(ext2_inode_t));
    return 1;
}

/* Mappa il blocco logico `lblk` di un file al blocco fisico (diretto/indiretto). */
static uint32_t bmap(const ext2_inode_t *in, uint32_t lblk) {
    uint32_t ppb = g_block_size / 4;    /* puntatori per blocco                */
    if (lblk < 12) return in->block[lblk];
    lblk -= 12;
    if (lblk < ppb) {                   /* single indirect */
        if (!read_block(in->block[12], g_ind)) return 0;
        return ((uint32_t *)g_ind)[lblk];
    }
    lblk -= ppb;
    if (lblk < ppb * ppb) {             /* double indirect */
        if (!read_block(in->block[13], g_ind)) return 0;
        uint32_t mid = ((uint32_t *)g_ind)[lblk / ppb];
        if (!read_block(mid, g_ind)) return 0;
        return ((uint32_t *)g_ind)[lblk % ppb];
    }
    return 0;                            /* triple indirect: non supportato     */
}

static uint32_t alloc_block(void);
/* A new block for inode `in`, zeroed on disk (counted in in->blocks). */
static uint32_t new_zero_block(ext2_inode_t *in) {
    static uint8_t zero[4096];
    uint32_t b = alloc_block();
    if (!b || !write_block(b, zero)) return 0;
    in->blocks += g_block_size / 512;
    return b;
}
/* Entry `idx` of indirect table `tbl`, allocated (zeroed) if missing. */
static uint32_t table_slot(ext2_inode_t *in, uint32_t tbl, uint32_t idx) {
    static uint32_t t[1024];                 /* 4 KB blocks at most */
    if (!read_block(tbl, t)) return 0;
    if (!t[idx]) {
        uint32_t nb = new_zero_block(in);
        if (!nb) return 0;
        t[idx] = nb;
        if (!write_block(tbl, t)) return 0;
    }
    return t[idx];
}
/* Like bmap(), but allocates the block — and any indirect table on the way —
 * when it is missing (directories grow past their 12 direct blocks). */
static uint32_t bmap_alloc(ext2_inode_t *in, uint32_t lblk) {
    uint32_t ppb = g_block_size / 4;
    if (lblk < 12) {
        if (!in->block[lblk]) in->block[lblk] = new_zero_block(in);
        return in->block[lblk];
    }
    lblk -= 12;
    if (lblk < ppb) {
        if (!in->block[12] && !(in->block[12] = new_zero_block(in))) return 0;
        return table_slot(in, in->block[12], lblk);
    }
    lblk -= ppb;
    if (lblk < ppb * ppb) {
        if (!in->block[13] && !(in->block[13] = new_zero_block(in))) return 0;
        uint32_t mid = table_slot(in, in->block[13], lblk / ppb);
        return mid ? table_slot(in, mid, lblk % ppb) : 0;
    }
    return 0;
}

/* ── risoluzione path ───────────────────────────────────────────────────────
 * Cerca `name` (lunghezza nlen) nella directory `dir_ino`; ritorna l'inode o 0. */
static uint32_t dir_lookup(uint32_t dir_ino, const char *name, uint32_t nlen) {
    ext2_inode_t in;
    if (!read_inode(dir_ino, &in)) return 0;
    if ((in.mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return 0;

    uint32_t nblocks = (in.size + g_block_size - 1) / g_block_size;
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = bmap(&in, b);
        if (!phys) continue;
        if (!read_block(phys, g_blk)) return 0;
        uint32_t off = 0;
        while (off < g_block_size) {
            ext2_dirent_t *de = (ext2_dirent_t *)(g_blk + off);
            if (de->rec_len == 0) break;
            if (de->inode && de->name_len == nlen &&
                e_strncmp((const char *)(g_blk + off + sizeof(ext2_dirent_t)), name, nlen) == 0)
                return de->inode;
            off += de->rec_len;
        }
    }
    return 0;
}

/* Risolve un path assoluto/relativo alla root ext2 → inode (0 = non trovato). */
/* Legge il target di un symlink (fast = inline in i_block; slow = blocco 0). */
static uint32_t read_symlink(const ext2_inode_t *in, char *buf) {
    uint32_t sz = in->size;
    if (sz > 255) sz = 255;
    if (in->size < 60) {                       /* fast symlink: inline */
        const char *s = (const char *)in->block;
        for (uint32_t i = 0; i < sz; i++) buf[i] = s[i];
    } else {                                   /* slow symlink: blocco dati 0 */
        if (!read_block(in->block[0], g_ind)) return 0;
        for (uint32_t i = 0; i < sz; i++) buf[i] = (char)g_ind[i];
    }
    buf[sz] = '\0';
    return sz;
}

/* Risolve `path` a partire da `start_ino`, seguendo i symlink (max profondità).*/
static uint32_t resolve_at(uint32_t start_ino, const char *path, int depth) {
    if (depth > 8) return 0;
    uint32_t ino    = (path[0] == '/') ? EXT2_ROOT_INO : start_ino;
    uint32_t parent = ino;
    const char *p = path;
    while (*p == '/') p++;
    while (*p) {
        const char *start = p;
        while (*p && *p != '/') p++;
        uint32_t nlen = (uint32_t)(p - start);
        parent = ino;
        ino = dir_lookup(ino, start, nlen);
        if (!ino) return 0;
        /* Se è un symlink, segui il target (relativo alla dir che lo contiene).*/
        ext2_inode_t in;
        if (read_inode(ino, &in) && (in.mode & EXT2_S_IFMT) == EXT2_S_IFLNK) {
            char tgt[256];
            if (!read_symlink(&in, tgt)) return 0;
            ino = resolve_at(parent, tgt, depth + 1);
            if (!ino) return 0;
        }
        while (*p == '/') p++;
    }
    return ino;
}

static uint32_t resolve(const char *path) {
    return resolve_at(EXT2_ROOT_INO, path, 0);
}

/* ── Scrittura: bgd / superblock / bitmap / inode ─────────────────────────── */
static int read_bgd(uint32_t group, ext2_bgd_t *out) {
    uint32_t per = g_block_size / sizeof(ext2_bgd_t);
    uint32_t blk = g_bgdt_block + group / per, idx = group % per;
    if (!read_block(blk, g_blk)) return 0;
    e_memcpy(out, g_blk + idx * sizeof(ext2_bgd_t), sizeof(ext2_bgd_t));
    return 1;
}
static int write_bgd(uint32_t group, const ext2_bgd_t *in) {
    uint32_t per = g_block_size / sizeof(ext2_bgd_t);
    uint32_t blk = g_bgdt_block + group / per, idx = group % per;
    if (!read_block(blk, g_blk)) return 0;
    e_memcpy(g_blk + idx * sizeof(ext2_bgd_t), in, sizeof(ext2_bgd_t));
    return write_block(blk, g_blk);
}
/* Riscrive il superblock (aggiorna i contatori liberi in g_sbbuf). */
static void write_superblock(void) {
    e_memcpy(g_sbbuf + 12, &g_sb.free_blocks_count, 4);
    e_memcpy(g_sbbuf + 16, &g_sb.free_inodes_count, 4);
    ata_write_slave(2, 2, g_sbbuf);
}
/* Trova e marca il primo bit libero in un blocco bitmap; ritorna l'indice o -1. */
static int bitmap_alloc(uint32_t bitmap_block, uint32_t nbits) {
    if (!read_block(bitmap_block, g_bm)) return -1;
    for (uint32_t i = 0; i < nbits; i++)
        if (!(g_bm[i / 8] & (1u << (i % 8)))) {
            g_bm[i / 8] |= (1u << (i % 8));
            if (!write_block(bitmap_block, g_bm)) return -1;
            return (int)i;
        }
    return -1;
}
/* Alloca un blocco dati (azzerato); ritorna il numero di blocco o 0. */
static uint32_t alloc_block(void) {
    for (uint32_t g = 0; g < g_ngroups; g++) {
        ext2_bgd_t bgd;
        if (!read_bgd(g, &bgd) || bgd.free_blocks_count == 0) continue;
        int idx = bitmap_alloc(bgd.block_bitmap, g_sb.blocks_per_group);
        if (idx < 0) continue;
        bgd.free_blocks_count--; write_bgd(g, &bgd);
        g_sb.free_blocks_count--; write_superblock();
        uint32_t blkno = g * g_sb.blocks_per_group + g_sb.first_data_block + (uint32_t)idx;
        e_memset(g_bm, 0, g_block_size); write_block(blkno, g_bm);
        return blkno;
    }
    return 0;
}
/* Alloca un inode; ritorna il numero (1-based) o 0. */
static uint32_t alloc_inode(uint32_t group_dir) {
    for (uint32_t g = 0; g < g_ngroups; g++) {
        ext2_bgd_t bgd;
        if (!read_bgd(g, &bgd) || bgd.free_inodes_count == 0) continue;
        int idx = bitmap_alloc(bgd.inode_bitmap, g_sb.inodes_per_group);
        if (idx < 0) continue;
        bgd.free_inodes_count--;
        if (group_dir) bgd.used_dirs_count++;
        write_bgd(g, &bgd);
        g_sb.free_inodes_count--; write_superblock();
        return g * g_sb.inodes_per_group + (uint32_t)idx + 1;
    }
    return 0;
}
static int write_inode(uint32_t ino, const ext2_inode_t *in) {
    uint32_t group = (ino - 1) / g_sb.inodes_per_group;
    uint32_t index = (ino - 1) % g_sb.inodes_per_group;
    ext2_bgd_t bgd;
    if (!read_bgd(group, &bgd)) return 0;
    uint32_t byte_off   = index * g_inode_size;
    uint32_t itbl_block = bgd.inode_table + byte_off / g_block_size;
    uint32_t in_off     = byte_off % g_block_size;
    if (!read_block(itbl_block, g_blk)) return 0;
    e_memcpy(g_blk + in_off, in, sizeof(ext2_inode_t));
    return write_block(itbl_block, g_blk);
}

/* Inserisce (child, name) nella directory dir_ino.  Gestisce split di slack e
 * allocazione di un nuovo blocco directory se necessario.  1 = ok.            */
/* A directory whose entries changed: mtime and ctime are now.  If e2fsck (or
 * Linux) had given it an htree index (EXT2_INDEX_FL), the index no longer
 * matches the entries: the flag goes, as Linux does when it cannot maintain
 * the index — the blocks stay a valid linear directory (htree nodes are made
 * to look like empty entries), and e2fsck -D may index it again. */
#define EXT2_INDEX_FL 0x1000u
static void touch_dir(uint32_t dir_ino) {
    ext2_inode_t din;
    if (!read_inode(dir_ino, &din)) return;
    din.mtime = din.ctime = ext2_hook_now();
    din.flags &= ~EXT2_INDEX_FL;
    write_inode(dir_ino, &din);
}
static int dir_add_entry_raw(uint32_t dir_ino, const char *name, uint32_t nlen, uint32_t child, uint8_t ftype);
static int dir_add_entry(uint32_t dir_ino, const char *name, uint32_t nlen, uint32_t child, uint8_t ftype) {
    int r = dir_add_entry_raw(dir_ino, name, nlen, child, ftype);
    if (r) touch_dir(dir_ino);
    return r;
}
static int dir_add_entry_raw(uint32_t dir_ino, const char *name, uint32_t nlen,
                             uint32_t child, uint8_t ftype) {
    ext2_inode_t din;
    if (!read_inode(dir_ino, &din)) return 0;
    uint32_t need = 8 + ((nlen + 3) & ~3u);
    uint32_t nblocks = din.size / g_block_size;

    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = bmap(&din, b);
        if (!phys || !read_block(phys, g_blk)) continue;
        uint32_t off = 0;
        while (off < g_block_size) {
            ext2_dirent_t *de = (ext2_dirent_t *)(g_blk + off);
            if (de->rec_len == 0) break;
            uint32_t actual = de->inode ? (8u + ((de->name_len + 3u) & ~3u)) : 0u;
            if (de->rec_len - actual >= need) {
                uint16_t oldrec = de->rec_len;
                ext2_dirent_t *ne = (ext2_dirent_t *)(g_blk + off + actual);
                if (actual) de->rec_len = (uint16_t)actual;
                ne->inode = child;
                ne->rec_len = (uint16_t)(oldrec - actual);
                ne->name_len = (uint8_t)nlen;
                ne->file_type = ftype;
                e_memcpy(g_blk + off + actual + 8, name, nlen);
                return write_block(phys, g_blk);
            }
            off += de->rec_len;
        }
    }
    /* No room: the directory grows by one block (direct or indirect). */
    uint32_t nb = bmap_alloc(&din, nblocks);
    if (!nb) return 0;
    din.size += g_block_size;
    e_memset(g_blk, 0, g_block_size);
    ext2_dirent_t *de = (ext2_dirent_t *)g_blk;
    de->inode = child; de->rec_len = (uint16_t)g_block_size;
    de->name_len = (uint8_t)nlen; de->file_type = ftype;
    e_memcpy(g_blk + 8, name, nlen);
    if (!write_block(nb, g_blk)) return 0;
    return write_inode(dir_ino, &din);
}

/* Risolve il parent di `path` → inode; scrive il basename in `base`. */
static uint32_t resolve_parent(const char *path, char *base) {
    const char *slash = 0;
    for (const char *q = path; *q; q++) if (*q == '/') slash = q;
    if (!slash) {                       /* nessuno slash → parent = root */
        uint32_t i = 0; while (path[i] && i < 255) { base[i] = path[i]; i++; }
        base[i] = '\0';
        return EXT2_ROOT_INO;
    }
    uint32_t i = 0; const char *b = slash + 1;
    while (b[i] && i < 255) { base[i] = b[i]; i++; } base[i] = '\0';
    if (slash == path) return EXT2_ROOT_INO;   /* "/base" */
    char parent[256]; uint32_t n = 0;
    while (path + n < slash && n < 255) { parent[n] = path[n]; n++; }
    parent[n] = '\0';
    return resolve(parent);
}

/* Crea un inode figlio in una directory; ritorna il nuovo inode o 0. */
static void free_inode_nr(uint32_t ino, int is_dir);
static void free_inode_blocks(ext2_inode_t *in);
static uint32_t create_node(const char *path, uint16_t mode, uint16_t uid,
                            uint16_t gid, int is_dir) {
    if (!g_mounted) return 0;
    char base[256];
    uint32_t parent = resolve_parent(path, base);
    if (!parent || !base[0]) return 0;
    uint32_t blen = e_strlen(base);
    if (dir_lookup(parent, base, blen)) return 0;      /* esiste già */

    uint32_t ino = alloc_inode(is_dir);
    if (!ino) return 0;

    ext2_inode_t in;
    e_memset(&in, 0, sizeof in);
    in.mode = (uint16_t)((mode & 0x0FFFu) | (is_dir ? EXT2_S_IFDIR : EXT2_S_IFREG));
    in.uid = uid; in.gid = gid; in.size = 0;
    in.links_count = (uint16_t)(is_dir ? 2 : 1);
    in.atime = in.mtime = in.ctime = ext2_hook_now();

    if (is_dir) {
        /* Blocco directory con '.' e '..'. */
        uint32_t db = alloc_block();
        if (!db) { free_inode_nr(ino, 1); return 0; }
        in.block[0] = db;
        in.size = g_block_size;
        in.blocks = g_block_size / 512;
        e_memset(g_blk, 0, g_block_size);
        ext2_dirent_t *dot = (ext2_dirent_t *)g_blk;
        dot->inode = ino; dot->rec_len = 12; dot->name_len = 1; dot->file_type = EXT2_FT_DIR;
        g_blk[8] = '.';
        ext2_dirent_t *dd = (ext2_dirent_t *)(g_blk + 12);
        dd->inode = parent; dd->rec_len = (uint16_t)(g_block_size - 12);
        dd->name_len = 2; dd->file_type = EXT2_FT_DIR;
        g_blk[20] = '.'; g_blk[21] = '.';
        write_block(db, g_blk);
    }
    write_inode(ino, &in);

    if (!dir_add_entry(parent, base, blen, ino, is_dir ? EXT2_FT_DIR : EXT2_FT_REG)) {
        free_inode_blocks(&in);                         /* no entry for it: undo, leak nothing */
        in.links_count = 0; in.size = 0; in.dtime = ext2_hook_now() ? ext2_hook_now() : 0x7FFFFFFF;
        write_inode(ino, &in);
        free_inode_nr(ino, is_dir);
        return 0;
    }

    if (is_dir) {   /* '..' del figlio referenzia il parent → +1 link */
        ext2_inode_t pin;
        if (read_inode(parent, &pin)) { pin.links_count++; write_inode(parent, &pin); }
    }
    return ino;
}

/* ── API pubblica ────────────────────────────────────────────────────────── */
int ext2_mount(void) {
    g_mounted = 0;
    bc_forget_all();                                  /* another disk may be mounted */
    if (!ata_ready_slave()) return 0;
    /* Superblock: byte 1024 → LBA 2, 2 settori da 512 = 1024 byte. */
    if (!ata_read_slave(2, 2, g_sbbuf)) return 0;
    e_memcpy(&g_sb, g_sbbuf, sizeof(ext2_superblock_t));
    if (g_sb.magic != EXT2_MAGIC) return 0;

    g_block_size = 1024u << g_sb.log_block_size;
    if (g_block_size > sizeof(g_blk)) return 0;   /* block size non supportato */
    g_spb        = g_block_size / 512u;
    g_inode_size = (g_sb.rev_level >= 1 && g_sb.inode_size) ? g_sb.inode_size : 128u;
    g_bgdt_block = (g_block_size == 1024u) ? 2u : 1u;
    g_ngroups    = (g_sb.blocks_count + g_sb.blocks_per_group - 1) / g_sb.blocks_per_group;

    g_mounted = 1;
    ext2_set_clean(0);
    return 1;
}

/* The superblock's state: "not clean" while the system runs, "clean" after an
 * orderly shutdown (shell_do_poweroff).  e2fsck -p then checks the disk only
 * when the system stopped without shutting down. */
void ext2_set_clean(int clean) {
    if (!g_mounted) return;
    uint16_t st; e_memcpy(&st, g_sbbuf + 58, 2);
    st = (uint16_t)((st & ~1u) | (clean ? 1u : 0u));        /* EXT2_VALID_FS; EXT2_ERROR_FS kept */
    e_memcpy(g_sbbuf + 58, &st, 2);
    if (!clean) { uint16_t n; e_memcpy(&n, g_sbbuf + 52, 2); n++; e_memcpy(g_sbbuf + 52, &n, 2); }   /* mount count */
    ata_write_slave(2, 2, g_sbbuf);
}

int ext2_ready(void) { return g_mounted; }

int ext2_stat(const char *path, uint16_t *mode, uint16_t *uid,
              uint16_t *gid, uint32_t *size) {
    if (!g_mounted) return 0;
    uint32_t ino = resolve(path);
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in)) return 0;
    if (mode) *mode = in.mode;
    if (uid)  *uid  = in.uid;
    if (gid)  *gid  = in.gid;
    if (size) *size = in.size;
    return 1;
}

int ext2_read(const char *path, uint8_t *buf, uint32_t *len,
              uint32_t uid, uint32_t gid) {
    if (!g_mounted) return 0;
    uint32_t ino = resolve(path);
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in)) return 0;
    if ((in.mode & EXT2_S_IFMT) != EXT2_S_IFREG) return 0;
    if (!perm_ok(in.mode, in.uid, in.gid, ACC_R, uid, gid)) return -1;  /* EACCES */

    uint32_t want = in.size;
    if (want > *len) want = *len;
    uint32_t done = 0;
    uint32_t b = 0;
    while (done < want) {
        uint32_t phys = bmap(&in, b++);
        if (!read_block(phys, g_blk)) return 0;
        uint32_t n = want - done;
        if (n > g_block_size) n = g_block_size;
        e_memcpy(buf + done, g_blk, n);
        done += n;
    }
    *len = done;
    return 1;
}

int ext2_ls(const char *path, ext2_ls_cb cb, uint32_t uid, uint32_t gid) {
    if (!g_mounted) return 0;
    uint32_t ino = resolve(path);
    if (!ino) return 0;
    ext2_inode_t din;
    if (!read_inode(ino, &din)) return 0;
    if ((din.mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return 0;
    if (!perm_ok(din.mode, din.uid, din.gid, ACC_R, uid, gid)) return -1;  /* EACCES */

    uint32_t nblocks = (din.size + g_block_size - 1) / g_block_size;
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = bmap(&din, b);
        if (!phys) continue;
        /* Copia il blocco directory fuori da g_blk: read_inode lo riusa. */
        static uint8_t dbuf[4096];
        if (!read_block(phys, dbuf)) return 0;
        uint32_t off = 0;
        while (off < g_block_size) {
            ext2_dirent_t *de = (ext2_dirent_t *)(dbuf + off);
            if (de->rec_len == 0) break;
            if (de->inode) {
                char name[256];
                uint32_t nl = de->name_len; if (nl > 255) nl = 255;
                e_memcpy(name, dbuf + off + sizeof(ext2_dirent_t), nl);
                name[nl] = '\0';
                ext2_inode_t ein;
                if (read_inode(de->inode, &ein))
                    cb(name, ein.mode, ein.uid, ein.gid, ein.size);
            }
            off += de->rec_len;
        }
    }
    return 1;
}

int ext2_create(const char *path, uint16_t mode, uint16_t uid, uint16_t gid) {
    return create_node(path, mode ? mode : 0644u, uid, gid, 0) ? 1 : 0;
}
int ext2_mkdir(const char *path, uint16_t mode, uint16_t uid, uint16_t gid) {
    return create_node(path, mode ? mode : 0755u, uid, gid, 1) ? 1 : 0;
}

/* ── Freeing blocks and inodes ─────────────────────────────────────────── */
static int bitmap_clear(uint32_t bitmap_block, uint32_t idx) {
    if (!read_block(bitmap_block, g_bm)) return 0;
    if (!(g_bm[idx / 8] & (1u << (idx % 8)))) return 0;       /* already free */
    g_bm[idx / 8] &= (uint8_t)~(1u << (idx % 8));
    return write_block(bitmap_block, g_bm);
}
static void free_block(uint32_t blk) {
    if (!blk || blk < g_sb.first_data_block) return;
    uint32_t rel = blk - g_sb.first_data_block;
    uint32_t g = rel / g_sb.blocks_per_group, idx = rel % g_sb.blocks_per_group;
    ext2_bgd_t bgd;
    if (!read_bgd(g, &bgd)) return;
    if (!bitmap_clear(bgd.block_bitmap, idx)) return;
    bgd.free_blocks_count++; write_bgd(g, &bgd);
    g_sb.free_blocks_count++; write_superblock();
}
static void free_inode_nr(uint32_t ino, int is_dir) {
    uint32_t g = (ino - 1) / g_sb.inodes_per_group, idx = (ino - 1) % g_sb.inodes_per_group;
    ext2_bgd_t bgd;
    if (!read_bgd(g, &bgd)) return;
    if (!bitmap_clear(bgd.inode_bitmap, idx)) return;
    bgd.free_inodes_count++;
    if (is_dir && bgd.used_dirs_count) bgd.used_dirs_count--;
    write_bgd(g, &bgd);
    g_sb.free_inodes_count++; write_superblock();
}

static uint32_t s_tbl[1024], s_top[1024], s_mid[1024];   /* indirect tables (4 KB blocks max) */

/* Frees every data and indirect block of an inode (fast symlinks have none). */
static void free_inode_blocks(ext2_inode_t *in) {
    if ((in->mode & EXT2_S_IFMT) == EXT2_S_IFLNK && in->size < 60) return;
    uint32_t ppb = g_block_size / 4;
    for (int i = 0; i < 12; i++) free_block(in->block[i]);
    if (in->block[12] && read_block(in->block[12], s_tbl)) {
        for (uint32_t i = 0; i < ppb; i++) free_block(s_tbl[i]);
        free_block(in->block[12]);
    }
    if (in->block[13] && read_block(in->block[13], s_top)) {
        for (uint32_t i = 0; i < ppb; i++) {
            if (!s_top[i]) continue;
            if (read_block(s_top[i], s_mid)) for (uint32_t k = 0; k < ppb; k++) free_block(s_mid[k]);
            free_block(s_top[i]);
        }
        free_block(in->block[13]);
    }
    for (int i = 0; i < 15; i++) in->block[i] = 0;
    in->blocks = 0;
}

/* Writes `len` bytes as the whole new content of a regular file (truncate +
 * write), using direct, single- and double-indirect blocks.  The bytes come
 * from `fill`, block by block, so callers need no contiguous buffer. */
/* Replaces the contents of inode `ino` with `len` bytes produced by `fill`. */
static int write_data(uint32_t ino, ext2_inode_t *inp, uint32_t len, ext2_fill_cb fill, void *ctx) {
    ext2_inode_t in = *inp;
    free_inode_blocks(&in);
    uint32_t ppb = g_block_size / 4, spb = g_block_size / 512;
    uint32_t nblk = (len + g_block_size - 1) / g_block_size;
    if (nblk > 12 + ppb + ppb * ppb) return 0;              /* > ~4 GB */
    uint32_t mid_blk = 0, done = 0;
    int rc = 1;
    for (uint32_t b = 0; b < nblk && rc; b++) {
        uint32_t data = alloc_block();
        if (!data) { rc = 0; break; }
        done = b + 1;
        uint32_t n = len - b * g_block_size; if (n > g_block_size) n = g_block_size;
        e_memset(g_blk, 0, g_block_size);
        fill(ctx, b * g_block_size, g_blk, n);
        write_block(data, g_blk);
        in.blocks += spb;
        if (b < 12) { in.block[b] = data; continue; }
        uint32_t i = b - 12;
        if (i < ppb) {
            if (!in.block[12]) { in.block[12] = alloc_block(); in.blocks += spb; e_memset(s_tbl, 0, g_block_size); if (!in.block[12]) { rc = 0; break; } }
            s_tbl[i] = data;
            if (i == ppb - 1 || b == nblk - 1) write_block(in.block[12], s_tbl);
            continue;
        }
        i -= ppb;
        uint32_t top = i / ppb, low = i % ppb;
        if (!in.block[13]) { in.block[13] = alloc_block(); in.blocks += spb; e_memset(s_top, 0, g_block_size); if (!in.block[13]) { rc = 0; break; } }
        if (low == 0) {
            mid_blk = alloc_block(); in.blocks += spb;
            if (!mid_blk) { rc = 0; break; }
            s_top[top] = mid_blk;
            e_memset(s_mid, 0, g_block_size);
        }
        s_mid[low] = data;
        if (low == ppb - 1 || b == nblk - 1) { write_block(mid_blk, s_mid); write_block(in.block[13], s_top); }
    }
    /* Out of space: keep what fits (never an empty file); the caller retries. */
    in.size = rc ? len : (done * g_block_size < len ? done * g_block_size : len);
    in.mtime = in.ctime = ext2_hook_now();               /* contents changed */
    write_inode(ino, &in);
    *inp = in;
    return rc;
}

int ext2_write_cb(const char *path, uint32_t len, ext2_fill_cb fill, void *ctx,
                  uint32_t uid, uint32_t gid) {
    if (!g_mounted) return 0;
    uint32_t ino = resolve(path);
    if (!ino) {
        /* new file: needs write permission on the parent directory */
        char base[256];
        uint32_t parent = resolve_parent(path, base);
        ext2_inode_t pin;
        if (!parent || !read_inode(parent, &pin)) return 0;
        if (!perm_ok(pin.mode, pin.uid, pin.gid, ACC_W, uid, gid)) return -1;
        if (!ext2_create(path, 0644u, (uint16_t)uid, (uint16_t)gid)) return 0;
        ino = resolve(path);
    }
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in)) return 0;
    if ((in.mode & EXT2_S_IFMT) != EXT2_S_IFREG) return 0;
    if (!perm_ok(in.mode, in.uid, in.gid, ACC_W, uid, gid)) return -1;

    int rc = write_data(ino, &in, len, fill, ctx);
    ext2_hook_rewritten(ino, in.size);
    return rc;
}

static void fill_from_buf(void *ctx, uint32_t off, uint8_t *dst, uint32_t n) {
    e_memcpy(dst, (const uint8_t *)ctx + off, n);
}
int ext2_write(const char *path, const uint8_t *buf, uint32_t len, uint32_t uid, uint32_t gid) {
    return ext2_write_cb(path, len, fill_from_buf, (void *)buf, uid, gid);
}
/* ── Inode-level I/O for the page cache ─────────────────────────────────── */
static uint32_t resolve_nofollow(const char *path);
uint32_t ext2_lookup(const char *path) { return g_mounted ? resolve(path) : 0; }
uint32_t ext2_lookup_nofollow(const char *path) { return g_mounted ? resolve_nofollow(path) : 0; }

/* Size and link count of a regular file's inode (0 when it is gone). */
int ext2_ino_info(uint32_t ino, uint32_t *size, uint32_t *links) {
    ext2_inode_t in;
    if (!g_mounted || !read_inode(ino, &in) || (in.mode & EXT2_S_IFMT) != EXT2_S_IFREG) return 0;
    if (size) *size = in.size;
    if (links) *links = in.links_count;
    return in.links_count != 0;
}

/* Reads [off, off+len) of inode `ino` into consecutive pages of `pgsz` bytes
 * (`off` is page-aligned; the pages are zeroed by the caller, holes stay so).
 * Physically contiguous blocks are fetched with one request. */
#define RUN_MAX (128u * 1024u)
static uint8_t g_run[RUN_MAX] __attribute__((aligned(4096)));
int ext2_ino_read_pages(uint32_t ino, uint32_t off, uint32_t len, uint8_t **pages, uint32_t pgsz) {
    ext2_inode_t in;
    if (!g_mounted || !read_inode(ino, &in) || (in.mode & EXT2_S_IFMT) != EXT2_S_IFREG) return 0;
    if (off >= in.size) return 1;
    if (len > in.size - off) len = in.size - off;
    uint32_t bs = g_block_size, first = off / bs, last = (off + len - 1) / bs;
    uint32_t b = first;
    while (b <= last) {
        uint32_t phys = bmap(&in, b);
        if (!phys) { b++; continue; }                      /* a hole: already zero */
        uint32_t n = 1;
        while (b + n <= last && (n + 1) * bs <= RUN_MAX && bmap(&in, b + n) == phys + n) n++;
        if (!ata_read_slave(phys * g_spb, n * g_spb, g_run)) return 0;
        for (uint32_t k = 0; k < n; k++) {
            uint32_t pos = (b + k) * bs - off;             /* byte offset in the request */
            uint32_t cnt = bs; if (pos + cnt > len) cnt = len - pos;
            e_memcpy(pages[pos / pgsz] + pos % pgsz, g_run + k * bs, cnt);
        }
        b += n;
    }
    return 1;
}

/* Replaces the contents of inode `ino` (the page cache writing a file back). */
int ext2_ino_write(uint32_t ino, uint32_t len, ext2_fill_cb fill, void *ctx) {
    ext2_inode_t in;
    if (!g_mounted || !read_inode(ino, &in) || (in.mode & EXT2_S_IFMT) != EXT2_S_IFREG) return 0;
    return write_data(ino, &in, len, fill, ctx);
}

/* ── Directory entry removal, unlink, rmdir, rename, links ─────────────── */
/* Removes `name` from directory `dir_ino`; returns the inode it pointed to. */
static uint32_t dir_remove_entry_raw(uint32_t dir_ino, const char *name, uint32_t nlen);
static uint32_t dir_remove_entry(uint32_t dir_ino, const char *name, uint32_t nlen) {
    uint32_t r = dir_remove_entry_raw(dir_ino, name, nlen);
    if (r) touch_dir(dir_ino);
    return r;
}
static uint32_t dir_remove_entry_raw(uint32_t dir_ino, const char *name, uint32_t nlen) {
    ext2_inode_t din;
    if (!read_inode(dir_ino, &din)) return 0;
    uint32_t nblocks = (din.size + g_block_size - 1) / g_block_size;
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = bmap(&din, b);
        if (!phys || !read_block(phys, g_blk)) continue;
        uint32_t off = 0, prev = 0xFFFFFFFFu;
        while (off < g_block_size) {
            ext2_dirent_t *de = (ext2_dirent_t *)(g_blk + off);
            if (de->rec_len == 0) break;
            if (de->inode && de->name_len == nlen &&
                e_strncmp((const char *)(g_blk + off + sizeof(ext2_dirent_t)), name, nlen) == 0) {
                uint32_t ino = de->inode;
                if (prev != 0xFFFFFFFFu) ((ext2_dirent_t *)(g_blk + prev))->rec_len += de->rec_len;
                else de->inode = 0;
                write_block(phys, g_blk);
                return ino;
            }
            prev = off;
            off += de->rec_len;
        }
    }
    return 0;
}

static int dir_is_empty(uint32_t ino) {
    ext2_inode_t din;
    if (!read_inode(ino, &din)) return 0;
    uint32_t nblocks = (din.size + g_block_size - 1) / g_block_size;
    static uint8_t dbuf[4096];
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = bmap(&din, b);
        if (!phys || !read_block(phys, dbuf)) continue;
        for (uint32_t off = 0; off < g_block_size; ) {
            ext2_dirent_t *de = (ext2_dirent_t *)(dbuf + off);
            if (de->rec_len == 0) break;
            const char *n = (const char *)(dbuf + off + 8);
            if (de->inode && !(de->name_len == 1 && n[0] == '.') && !(de->name_len == 2 && n[0] == '.' && n[1] == '.')) return 0;
            off += de->rec_len;
        }
    }
    return 1;
}

static void drop_link(uint32_t ino) {
    ext2_inode_t in;
    if (!read_inode(ino, &in)) return;
    if (in.links_count) in.links_count--;
    if (in.links_count == 0) {
        ext2_hook_freed(ino);
        int is_dir = (in.mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
        free_inode_blocks(&in);
        in.size = 0;
        in.dtime = ext2_hook_now();                      /* a time: small values read as orphan-list links */
        if (!in.dtime) in.dtime = 0x7FFFFFFF;
        write_inode(ino, &in);
        free_inode_nr(ino, is_dir);
    } else write_inode(ino, &in);
}

/* Returns 1 ok, 0 ENOENT, -1 EACCES, -2 EISDIR, -3 ENOTEMPTY, -4 ENOTDIR. */
int ext2_unlink(const char *path, uint32_t uid, uint32_t gid) {
    if (!g_mounted) return 0;
    char base[256];
    uint32_t parent = resolve_parent(path, base);
    if (!parent || !base[0]) return 0;
    ext2_inode_t pin;
    if (!read_inode(parent, &pin)) return 0;
    if (!perm_ok(pin.mode, pin.uid, pin.gid, ACC_W, uid, gid)) return -1;
    uint32_t ino = dir_lookup(parent, base, e_strlen(base));
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in)) return 0;
    if ((in.mode & EXT2_S_IFMT) == EXT2_S_IFDIR) return -2;
    dir_remove_entry(parent, base, e_strlen(base));
    drop_link(ino);
    return 1;
}

int ext2_rmdir(const char *path, uint32_t uid, uint32_t gid) {
    if (!g_mounted) return 0;
    char base[256];
    uint32_t parent = resolve_parent(path, base);
    if (!parent || !base[0]) return 0;
    ext2_inode_t pin;
    if (!read_inode(parent, &pin)) return 0;
    if (!perm_ok(pin.mode, pin.uid, pin.gid, ACC_W, uid, gid)) return -1;
    uint32_t ino = dir_lookup(parent, base, e_strlen(base));
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in)) return 0;
    if ((in.mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -4;
    if (!dir_is_empty(ino)) return -3;
    dir_remove_entry(parent, base, e_strlen(base));
    in.links_count = 1;                                       /* "." only now  */
    write_inode(ino, &in);
    drop_link(ino);
    if (read_inode(parent, &pin) && pin.links_count > 2) { pin.links_count--; write_inode(parent, &pin); }  /* its ".." */
    return 1;
}

static uint8_t ftype_of(uint16_t mode) {
    switch (mode & EXT2_S_IFMT) {
    case EXT2_S_IFDIR: return EXT2_FT_DIR;
    case EXT2_S_IFLNK: return 7;
    default: return EXT2_FT_REG;
    }
}

/* Rewrites the ".." entry of directory `ino` to point at `parent`. */
static void set_dotdot(uint32_t ino, uint32_t parent) {
    ext2_inode_t din;
    if (!read_inode(ino, &din) || !din.block[0] || !read_block(din.block[0], g_blk)) return;
    ext2_dirent_t *dot = (ext2_dirent_t *)g_blk;
    ext2_dirent_t *dd = (ext2_dirent_t *)(g_blk + dot->rec_len);
    if (dd->name_len == 2) { dd->inode = parent; write_block(din.block[0], g_blk); }
}

int ext2_rename(const char *from, const char *to, uint32_t uid, uint32_t gid) {
    if (!g_mounted) return 0;
    char ob[256], nb[256];
    uint32_t op = resolve_parent(from, ob), np = resolve_parent(to, nb);
    if (!op || !np || !ob[0] || !nb[0]) return 0;
    ext2_inode_t opin, npin;
    if (!read_inode(op, &opin) || !read_inode(np, &npin)) return 0;
    if (!perm_ok(opin.mode, opin.uid, opin.gid, ACC_W, uid, gid) ||
        !perm_ok(npin.mode, npin.uid, npin.gid, ACC_W, uid, gid)) return -1;
    uint32_t ino = dir_lookup(op, ob, e_strlen(ob));
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in)) return 0;
    int is_dir = (in.mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
    uint32_t existing = dir_lookup(np, nb, e_strlen(nb));
    if (existing == ino) return 1;
    if (existing) {                                           /* replace target */
        ext2_inode_t ein;
        if (!read_inode(existing, &ein)) return 0;
        int edir = (ein.mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
        if (edir != is_dir) return edir ? -2 : -4;
        int r = edir ? ext2_rmdir(to, uid, gid) : ext2_unlink(to, uid, gid);
        if (r != 1) return r;
    }
    if (!dir_add_entry(np, nb, e_strlen(nb), ino, ftype_of(in.mode))) return -5;
    dir_remove_entry(op, ob, e_strlen(ob));
    if (is_dir && op != np) {
        set_dotdot(ino, np);
        if (read_inode(op, &opin) && opin.links_count > 2) { opin.links_count--; write_inode(op, &opin); }
        if (read_inode(np, &npin)) { npin.links_count++; write_inode(np, &npin); }
    }
    return 1;
}

int ext2_link(const char *from, const char *to, uint32_t uid, uint32_t gid) {
    if (!g_mounted) return 0;
    uint32_t ino = resolve(from);
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in) || (in.mode & EXT2_S_IFMT) == EXT2_S_IFDIR) return -2;
    char nb[256];
    uint32_t np = resolve_parent(to, nb);
    if (!np || !nb[0]) return 0;
    if (dir_lookup(np, nb, e_strlen(nb))) return -5;
    ext2_inode_t npin;
    if (!read_inode(np, &npin) || !perm_ok(npin.mode, npin.uid, npin.gid, ACC_W, uid, gid)) return -1;
    if (!dir_add_entry(np, nb, e_strlen(nb), ino, ftype_of(in.mode))) return -5;
    in.links_count++;
    write_inode(ino, &in);
    return 1;
}

int ext2_symlink(const char *target, const char *linkpath, uint32_t uid, uint32_t gid) {
    if (!g_mounted) return 0;
    char nb[256];
    uint32_t np = resolve_parent(linkpath, nb);
    if (!np || !nb[0]) return 0;
    if (dir_lookup(np, nb, e_strlen(nb))) return -5;
    ext2_inode_t npin;
    if (!read_inode(np, &npin) || !perm_ok(npin.mode, npin.uid, npin.gid, ACC_W, uid, gid)) return -1;
    uint32_t tl = e_strlen(target);
    if (tl >= g_block_size) return -5;
    uint32_t ino = alloc_inode(0);
    if (!ino) return -5;
    ext2_inode_t in;
    e_memset(&in, 0, sizeof in);
    in.mode = (uint16_t)(EXT2_S_IFLNK | 0777u);
    in.uid = (uint16_t)uid; in.gid = (uint16_t)gid;
    in.links_count = 1; in.size = tl;
    if (tl < 60) e_memcpy(in.block, target, tl);              /* fast symlink */
    else {
        uint32_t db = alloc_block();
        if (!db) return -5;
        e_memset(g_blk, 0, g_block_size); e_memcpy(g_blk, target, tl);
        write_block(db, g_blk);
        in.block[0] = db; in.blocks = g_block_size / 512;
    }
    write_inode(ino, &in);
    if (!dir_add_entry(np, nb, e_strlen(nb), ino, 7)) return -5;
    return 1;
}

/* stat with inode number and link count (follows symlinks unless nofollow). */
static uint32_t resolve_nofollow(const char *path);
/* Timestamps of a path: atime, mtime, ctime (seconds). */
int ext2_times(const char *path, int nofollow, uint32_t *a, uint32_t *m, uint32_t *c) {
    if (!g_mounted) return 0;
    int root = path[0] == 0 || (path[0] == '/' && path[1] == 0);
    uint32_t ino = root ? EXT2_ROOT_INO : (nofollow ? resolve_nofollow(path) : resolve(path));
    ext2_inode_t in;
    if (!ino || !read_inode(ino, &in)) return 0;
    *a = in.atime; *m = in.mtime; *c = in.ctime;
    return 1;
}
/* utimensat: sets atime/mtime (~0u = leave it); ctime becomes now. */
static int set_times_ino(uint32_t ino, uint32_t a, uint32_t m) {
    ext2_inode_t in;
    if (!ino || !read_inode(ino, &in)) return 0;
    if (a != ~0u) in.atime = a;
    if (m != ~0u) in.mtime = m;
    in.ctime = ext2_hook_now();
    write_inode(ino, &in);
    return 1;
}
int ext2_set_times(const char *path, int nofollow, uint32_t a, uint32_t m) {
    if (!g_mounted) return 0;
    return set_times_ino(nofollow ? resolve_nofollow(path) : resolve(path), a, m);
}
int ext2_ino_set_times(uint32_t ino, uint32_t a, uint32_t m) { return g_mounted ? set_times_ino(ino, a, m) : 0; }
int ext2_stat_ex(const char *path, int nofollow, uint16_t *mode, uint16_t *uid, uint16_t *gid,
                 uint32_t *size, uint32_t *ino_out, uint16_t *nlink) {
    if (!g_mounted) return 0;
    int root = path[0] == 0 || (path[0] == '/' && path[1] == 0);
    uint32_t ino = root ? EXT2_ROOT_INO : (nofollow ? resolve_nofollow(path) : resolve(path));
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in)) return 0;
    if (mode) *mode = in.mode;
    if (uid) *uid = in.uid;
    if (gid) *gid = in.gid;
    if (size) *size = in.size;
    if (ino_out) *ino_out = ino;
    if (nlink) *nlink = in.links_count;
    return 1;
}

/* lstat/readlink: the final component is NOT followed. */
static uint32_t resolve_nofollow(const char *path) {
    char base[256];
    uint32_t parent = resolve_parent(path, base);
    if (!parent) return 0;
    if (!base[0]) return parent;
    return dir_lookup(parent, base, e_strlen(base));
}
int ext2_lstat(const char *path, uint16_t *mode, uint16_t *uid, uint16_t *gid, uint32_t *size) {
    if (!g_mounted) return 0;
    uint32_t ino = (path[0] == 0 || (path[0] == '/' && path[1] == 0)) ? EXT2_ROOT_INO : resolve_nofollow(path);
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in)) return 0;
    if (mode) *mode = in.mode;
    if (uid) *uid = in.uid;
    if (gid) *gid = in.gid;
    if (size) *size = in.size;
    return 1;
}
int ext2_readlink(const char *path, char *buf, uint32_t max) {
    if (!g_mounted) return 0;
    uint32_t ino = resolve_nofollow(path);
    if (!ino) return 0;
    ext2_inode_t in;
    if (!read_inode(ino, &in) || (in.mode & EXT2_S_IFMT) != EXT2_S_IFLNK) return -2;
    char tgt[256];
    uint32_t n = read_symlink(&in, tgt);
    if (n > max) n = max;
    e_memcpy(buf, tgt, n);
    return (int)n;
}

/* chmod: solo owner o root.  1 = ok, -1 = negato, 0 = non trovato. */
int ext2_chmod(const char *path, uint16_t mode, uint32_t uid, uint32_t gid) {
    (void)gid;
    if (!g_mounted) return 0;
    uint32_t ino = resolve(path); if (!ino) return 0;
    ext2_inode_t in; if (!read_inode(ino, &in)) return 0;
    if (uid != 0 && uid != in.uid) return -1;
    in.mode = (uint16_t)((in.mode & EXT2_S_IFMT) | (mode & 0x0FFFu));
    in.ctime = ext2_hook_now();
    write_inode(ino, &in);
    return 1;
}

/* chown: root only.  1 = ok, -1 = denied, 0 = not found.  lchown changes a
 * symbolic link itself instead of its target. */
static int chown_ino(uint32_t ino, uint16_t newuid, uint16_t newgid);
int ext2_lchown(const char *path, uint16_t newuid, uint16_t newgid, uint32_t uid) {
    if (!g_mounted) return 0;
    if (uid != 0) return -1;
    uint32_t ino = resolve_nofollow(path); if (!ino) return 0;
    return chown_ino(ino, newuid, newgid);
}
int ext2_chown(const char *path, uint16_t newuid, uint16_t newgid, uint32_t uid) {
    if (!g_mounted) return 0;
    if (uid != 0) return -1;
    uint32_t ino = resolve(path); if (!ino) return 0;
    return chown_ino(ino, newuid, newgid);
}
static int chown_ino(uint32_t ino, uint16_t newuid, uint16_t newgid) {
    ext2_inode_t in; if (!read_inode(ino, &in)) return 0;
    in.uid = newuid; in.gid = newgid; in.ctime = ext2_hook_now();
    write_inode(ino, &in);
    return 1;
}

uint32_t ext2_block_size(void)   { return g_mounted ? g_block_size : 0; }
uint32_t ext2_blocks_count(void) { return g_mounted ? g_sb.blocks_count : 0; }
uint32_t ext2_free_blocks(void)  { return g_mounted ? g_sb.free_blocks_count : 0; }
uint32_t ext2_reserved_blocks(void) { return g_mounted ? g_sb.r_blocks_count : 0; }   /* root's 5% */
uint32_t ext2_blksize(void)      { return g_mounted ? g_block_size : 4096; }
/* Blocks (data + indirect) an inode holds on disk. */
uint32_t ext2_ino_nblocks(uint32_t ino) {
    ext2_inode_t in;
    if (!g_mounted || !read_inode(ino, &in)) return 0;
    return in.blocks / (g_block_size / 512);
}
