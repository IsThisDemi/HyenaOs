#ifndef EXT2_H
#define EXT2_H
#include <stdint.h>

/* ── Driver ext2 (read-only, B.1) ───────────────────────────────────────────
 * Monta un volume ext2 dal disco IDE slave (drive 1).  A differenza di FAT32,
 * ext2 conserva permessi Unix (mode rwx), owner (uid/gid) e metadata — la base
 * per i permessi file reali (pilastro B della roadmap).                       */

/* Metadata di un'entry (callback di ls / stat). */
typedef void (*ext2_ls_cb)(const char *name, uint16_t mode,
                           uint16_t uid, uint16_t gid, uint32_t size);

int  ext2_mount(void);          /* legge il superblock dallo slave; 1 = ok    */
int  ext2_ready(void);

/* stat: scrive mode/uid/gid/size del path.  1 = trovato.  I puntatori NULL sono
 * ammessi.  Path assoluti ext2 (es. "/etc/passwd") o relativi alla root ext2. */
int  ext2_stat(const char *path, uint16_t *mode, uint16_t *uid,
               uint16_t *gid, uint32_t *size);

/* Le operazioni ricevono le credenziali del chiamante (uid/gid) e applicano i
 * permessi Unix: ritorno 1 = ok, 0 = non trovato/errore, -1 = permesso negato. */

/* Legge il contenuto di un file in buf (max *len byte); richiede permesso R. */
int  ext2_read(const char *path, uint8_t *buf, uint32_t *len,
               uint32_t uid, uint32_t gid);

/* Elenca le entry della directory `path`; richiede permesso R sulla dir.      */
int  ext2_ls(const char *path, ext2_ls_cb cb, uint32_t uid, uint32_t gid);

/* ── Scrittura (B.3) + permessi (B.4) ───────────────────────────────────────
 * Crea/scrive con owner uid/gid; richiede permesso W (sul file, o sulla dir
 * parent per i nuovi file).  File finora solo a blocchi diretti (≤12).        */
int  ext2_create(const char *path, uint16_t mode, uint16_t uid, uint16_t gid);
int  ext2_mkdir (const char *path, uint16_t mode, uint16_t uid, uint16_t gid);
int  ext2_write (const char *path, const uint8_t *buf, uint32_t len,
                 uint32_t uid, uint32_t gid);
/* Same, with the content supplied block by block by `fill`. */
typedef void (*ext2_fill_cb)(void *ctx, uint32_t off, uint8_t *dst, uint32_t n);
int  ext2_write_cb(const char *path, uint32_t len, ext2_fill_cb fill, void *ctx,
                   uint32_t uid, uint32_t gid);
/* Ranged read of a regular file; *got = bytes read (0 at EOF).  1 = ok. */
/* Inode-level I/O for the page cache (kernel/arch/arm64/file.c). */
uint32_t ext2_lookup(const char *path);
uint32_t ext2_lookup_nofollow(const char *path);
int  ext2_times(const char *path, int nofollow, uint32_t *a, uint32_t *m, uint32_t *c);
int  ext2_set_times(const char *path, int nofollow, uint32_t a, uint32_t m);   /* ~0u: unchanged */
int  ext2_ino_set_times(uint32_t ino, uint32_t a, uint32_t m);
int  ext2_ino_info(uint32_t ino, uint32_t *size, uint32_t *links);
int  ext2_ino_read_pages(uint32_t ino, uint32_t off, uint32_t len, uint8_t **pages, uint32_t pgsz);
int  ext2_ino_write(uint32_t ino, uint32_t len, ext2_fill_cb fill, void *ctx);

/* chmod (solo owner o root) / chown (solo root). */
int  ext2_chmod(const char *path, uint16_t mode, uint32_t uid, uint32_t gid);
int  ext2_chown(const char *path, uint16_t newuid, uint16_t newgid, uint32_t uid);
int  ext2_lchown(const char *path, uint16_t newuid, uint16_t newgid, uint32_t uid);

/* Removal, renaming and links.  1 = ok, 0 = ENOENT, -1 = EACCES, -2 = EISDIR,
 * -3 = ENOTEMPTY, -4 = ENOTDIR, -5 = EEXIST/ENOSPC.  lstat/readlink do not
 * follow a final symlink. */
int  ext2_unlink (const char *path, uint32_t uid, uint32_t gid);
int  ext2_rmdir  (const char *path, uint32_t uid, uint32_t gid);
int  ext2_rename (const char *from, const char *to, uint32_t uid, uint32_t gid);
int  ext2_link   (const char *from, const char *to, uint32_t uid, uint32_t gid);
int  ext2_symlink(const char *target, const char *linkpath, uint32_t uid, uint32_t gid);
int  ext2_lstat  (const char *path, uint16_t *mode, uint16_t *uid, uint16_t *gid, uint32_t *size);
int  ext2_readlink(const char *path, char *buf, uint32_t max);

/* Info sul volume (per un comando tipo `df`). */
uint32_t ext2_block_size(void);
uint32_t ext2_blocks_count(void);
uint32_t ext2_free_blocks(void);
uint32_t ext2_reserved_blocks(void);
uint32_t ext2_blksize(void);
uint32_t ext2_ino_nblocks(uint32_t ino);

#endif /* EXT2_H */
