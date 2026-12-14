#pragma once
#include <stdint.h>

/* vfs_init: trova il tag Multiboot2 MODULE (initrd.tar) e indicizza i file.
 * Deve essere chiamata dopo pmm_init() e prima di qualsiasi pmm_alloc_frame(),
 * in modo da riservare la regione initrd nel bitmap PMM.               */
void vfs_init(void *mbi);

/* vfs_open: restituisce il puntatore ai dati del file e la sua dimensione.
 * path è il nome senza slash iniziale (es. "hello.txt").
 * Ritorna NULL se il file non esiste o il filesystem non è stato caricato. */
const uint8_t *vfs_open(const char *path, uint64_t *size_out);

/* vfs_ls: chiama cb(name) per ogni file regolare nell'archivio. */
void vfs_ls(void (*cb)(const char *name));

/* vfs_readdir: copies the name of the idx-th regular file into buf (max buflen
 * bytes including '\0').  Returns the name length (>0) on success, 0 if idx
 * is out of range or the archive is not loaded.                            */
uint32_t vfs_readdir(uint32_t idx, char *buf, uint64_t buflen);
