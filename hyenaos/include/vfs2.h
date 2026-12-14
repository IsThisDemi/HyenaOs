#ifndef VFS2_H
#define VFS2_H
#include <stdint.h>

/* ── VFS unificato (pilastro B.2) ────────────────────────────────────────────
 * Modello vnode/mount (Sun/BSD): una mount table associa un mountpoint a un
 * filesystem; la risoluzione trova il mount col prefisso più lungo e dispaccia
 * l'operazione al driver giusto (FAT32, ext2, …).  Permette di usare gli stessi
 * comandi (ls/cat/cd) su filesystem diversi in modo trasparente.              */

typedef enum { VFS_NONE = 0, VFS_FAT32, VFS_EXT2 } vfs_fs_t;

/* Callback per readdir — metadata comuni (mode/uid/gid = 0 se il FS non li ha). */
typedef void (*vfs2_dirent_cb)(const char *name, int is_dir, uint32_t size,
                              uint16_t mode, uint16_t uid, uint16_t gid);

void     vfs2_mount(const char *mountpoint, vfs_fs_t type);
/* Tipo di FS che gestisce `abspath`; scrive in *rel il path relativo al FS.
 * VFS_NONE se nessun mount corrisponde.                                       */
vfs_fs_t vfs2_typeof(const char *abspath, const char **rel_out);
/* 1 se abspath è esattamente un mountpoint (es. "/data"). */
int      vfs2_is_mount(const char *abspath);
/* Itera i mountpoint attivi (per `ls /`). */
int      vfs2_mount_count(void);
const char *vfs2_mount_name(int idx, vfs_fs_t *type_out);

/* Operazioni unificate.  Ritorno: 1 = ok, 0 = non trovato/errore, -1 = EACCES. */
int vfs2_readdir(const char *abspath, vfs2_dirent_cb cb, uint32_t uid, uint32_t gid);
int vfs2_read(const char *abspath, uint8_t *buf, uint32_t *len, uint32_t uid, uint32_t gid);
int vfs2_stat(const char *abspath, uint32_t *size, int *is_dir, uint32_t uid, uint32_t gid);
int vfs2_write(const char *abspath, const uint8_t *buf, uint32_t len, uint32_t uid, uint32_t gid);
int vfs2_mkdir(const char *abspath, uint32_t uid, uint32_t gid);

#endif /* VFS2_H */
