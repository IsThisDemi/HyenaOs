#include "../include/syscall.h"
#include "../include/vga.h"
#include "../include/sched.h"
#include "../include/keyboard.h"
#include "../include/vfs.h"
#include "../include/ramfs.h"
#include "../include/vmm.h"
#include "../include/pmm.h"
#include "../include/mm.h"
#include "../include/fat32.h"
#include "../include/kmalloc.h"
#include "../include/elf.h"
#include <stdint.h>
#include <stddef.h>

/* ── Globals per SYS_FORK / SYS_EXEC — scritti da int80_handler (asm) ───── */
uint64_t  g_syscall_user_rip;
uint64_t  g_syscall_user_rflags;
uint64_t  g_syscall_user_rsp;
uint64_t *g_syscall_iret_frame;

/* Set by cmd_exec before launching a foreground ELF task.  The first
 * SYS_READ(fd=0) call will flush the keyboard buffer before blocking,
 * discarding any '\n' that arrived after exec (QEMU duplicate key events). */
static volatile uint8_t stdin_flush_pending = 0;

/* ── resolve_path ─────────────────────────────────────────────────────────
 * Resolve a user-supplied path against the current task's CWD.
 * Absolute paths (starting with '/') are used as-is.
 * Relative paths are prepended with CWD.
 * '.' and '..' components are normalised.
 * out must be at least 128 bytes.                                          */
static void resolve_path(const char *path, char out[128]) {
    char tmp[256]; int ti = 0;

    if (path[0] == '/') {
        while (ti < 255 && path[ti]) { tmp[ti] = path[ti]; ti++; }
        tmp[ti] = '\0';
    } else {
        const char *cwd = task_getcwd();
        while (ti < 127 && cwd[ti]) { tmp[ti] = cwd[ti]; ti++; }
        if (ti > 0 && tmp[ti-1] != '/') tmp[ti++] = '/';
        for (int i = 0; ti < 255 && path[i]; i++, ti++) tmp[ti] = path[i];
        tmp[ti] = '\0';
    }

    /* Normalise: split on '/', handle . and .. */
    char segs[16][64]; int nseg = 0;
    const char *p = tmp;
    while (*p) {
        if (*p == '/') { p++; continue; }
        char seg[64]; int si = 0;
        while (*p && *p != '/' && si < 63) seg[si++] = *p++;
        seg[si] = '\0';
        if (si == 1 && seg[0] == '.') continue;
        if (si == 2 && seg[0] == '.' && seg[1] == '.') {
            if (nseg > 0) nseg--;
        } else if (nseg < 16) {
            for (int k = 0; k <= si; k++) segs[nseg][k] = seg[k];
            nseg++;
        }
    }

    /* Reconstruct */
    int oi = 0;
    for (int i = 0; i < nseg && oi < 126; i++) {
        out[oi++] = '/';
        for (int k = 0; segs[i][k] && oi < 127; k++) out[oi++] = segs[i][k];
    }
    if (oi == 0) { out[0] = '/'; out[1] = '\0'; }
    else out[oi] = '\0';
}

void syscall_request_stdin_flush(void) {
    stdin_flush_pending = 1;
}

/* /mnt/system è protetto: contiene il database utenti/config di sistema.
 * Solo root (uid 0) può modificarlo — altrimenti un utente potrebbe riscrivere
 * /mnt/system/users e aggirare l'autenticazione.  `abs` è un path assoluto
 * normalizzato prodotto da resolve_path().                                    */
static int deny_protected_write(const char *abs) {
    const char *pfx = "/mnt/system";
    int i = 0; for (; pfx[i]; i++) if (abs[i] != pfx[i]) return 0;
    if (abs[i] != '\0' && abs[i] != '/') return 0;   /* es. /mnt/systemX ≠ */
    return task_getuid() != 0;                        /* protetto se non-root */
}

/* ── Global open-file table ───────────────────────────────────────────────
 * fd returned to user is (slot index + 1); fd 0 is always the keyboard.  */
#define MAX_FDS     8
#define WBUF_FRAMES 32                          /* contiguous PMM frames       */
#define WBUF_MAX    (WBUF_FRAMES * 4096UL)     /* 128 KB per writable fd      */

typedef struct {
    const uint8_t *data;         /* read data pointer                        */
    uint64_t       size;         /* data size                                */
    uint64_t       pos;          /* current read position                    */
    uint8_t        used;         /* slot is in use                           */
    uint8_t        writable;     /* opened for writing (O_WRONLY)            */
    uint8_t        fat32_owned;  /* data was kmalloc'd → kfree on close      */
    uint8_t        fat32_frames; /* data was pmm_alloc_frames(n) → free n    */
    uint8_t        append_mode;  /* O_APPEND: pre-loaded with existing data  */
    uint8_t       *wbuf;         /* write buffer (pmm frames, WBUF_MAX bytes)*/
    uint32_t       wbuf_cap;     /* write buffer capacity                    */
    uint32_t       wbuf_len;     /* bytes written so far                     */
    char           fat32_path[128]; /* FAT32 path — flushed on close         */
} open_file_t;

static open_file_t open_files[MAX_FDS];

/* ── Validazione puntatori utente ──────────────────────────────────────────
 * Le syscall arrivano SOLO da task ring-3 (int80_handler); i puntatori passati
 * sono virtuali nello spazio utente corrente (CR3 attivo).  Prima di
 * dereferenziarli, il kernel verifica che l'intero range sia mappato (e
 * scrivibile, se serve) camminando le page table dal CR3.  Così una syscall
 * con puntatore invalido risponde -1 invece di corrompere il kernel o
 * affidarsi al gestore di fault (che ucciderebbe il task).                   */
#define PG_PRESENT  0x1ULL
#define PG_WRITABLE 0x2ULL
#define PG_HUGE     0x80ULL
#define PG_ADDR(e)  ((e) & 0x000FFFFFFFFFF000ULL)

static int user_range_ok(uint64_t vaddr, uint64_t len, int need_write) {
    if (len == 0) return 1;
    if (vaddr < VMM_USER_BASE) return 0;            /* null / kernel / basso */
    uint64_t end;
    if (__builtin_add_overflow(vaddr, len, &end)) return 0;
    if (end > VMM_USER_END) return 0;               /* fuori dallo spazio utente */

    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    uint64_t *pml4 = (uint64_t *)p2v(PG_ADDR(cr3));

    for (uint64_t p = vaddr & ~0xFFFULL; p < end; p += 0x1000) {
        uint64_t i4 = (p >> 39) & 0x1FF, i3 = (p >> 30) & 0x1FF,
                 i2 = (p >> 21) & 0x1FF, i1 = (p >> 12) & 0x1FF;
        uint64_t e = pml4[i4];
        if (!(e & PG_PRESENT)) return 0;
        uint64_t *pdpt = (uint64_t *)p2v(PG_ADDR(e));
        e = pdpt[i3];
        if (!(e & PG_PRESENT)) return 0;
        if (e & PG_HUGE) { if (need_write && !(e & PG_WRITABLE)) return 0; continue; }
        uint64_t *pd = (uint64_t *)p2v(PG_ADDR(e));
        e = pd[i2];
        if (!(e & PG_PRESENT)) return 0;
        if (e & PG_HUGE) { if (need_write && !(e & PG_WRITABLE)) return 0; continue; }
        uint64_t *pt = (uint64_t *)p2v(PG_ADDR(e));
        e = pt[i1];
        if (!(e & PG_PRESENT)) return 0;
        if (need_write && !(e & PG_WRITABLE)) return 0;
    }
    return 1;
}

/* Valida una stringa C utente NUL-terminata, validando ogni pagina man mano
 * che la scorre.  Restituisce 1 se trova il NUL entro `max` byte (tutti
 * mappati), 0 altrimenti.                                                    */
static int user_str_ok(uint64_t vaddr, uint64_t max) {
    for (uint64_t i = 0; i < max; i++) {
        uint64_t a = vaddr + i;
        if (i == 0 || (a & 0xFFF) == 0) {          /* nuova pagina → valida */
            if (!user_range_ok(a, 1, 0)) return 0;
        }
        if (*(const char *)a == '\0') return 1;
    }
    return 0;   /* nessun NUL entro max byte */
}

/* Pre-validazione centralizzata: per ogni syscall che riceve puntatori utente,
 * verifica gli argomenti prima di entrare nell'handler.  Ritorna 0 se OK,
 * -1 (come uint64_t) se un puntatore è invalido.                             */
#define UFAIL ((uint64_t)-1ULL)
static uint64_t validate_user_args(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) {
    switch (nr) {
        case SYS_WRITE:      return user_range_ok(a2, a3, 0) ? 0 : UFAIL;
        case SYS_READ:       return user_range_ok(a2, a3, 1) ? 0 : UFAIL;
        case SYS_READDIR:    return user_range_ok(a2, a3, 1) ? 0 : UFAIL;
        case SYS_GETCWD:     return user_range_ok(a1, a2, 1) ? 0 : UFAIL;
        case SYS_CLIP_SET:   return user_range_ok(a1, a2, 0) ? 0 : UFAIL;
        case SYS_CLIP_GET:   return user_range_ok(a1, a2, 1) ? 0 : UFAIL;
        case SYS_WRITE_FILE: return (user_str_ok(a1, 256) && user_range_ok(a2, a3, 0)) ? 0 : UFAIL;
        case SYS_STAT:       return (user_str_ok(a1, 256) &&
                                     (a2 == 0 || user_range_ok(a2, 8, 1))) ? 0 : UFAIL;
        case SYS_GETDENTS:   return (user_str_ok(a1, 256) && user_range_ok(a3, 263, 1)) ? 0 : UFAIL;
        case SYS_OPEN:
        case SYS_REMOVE:
        case SYS_MKDIR:
        case SYS_CHDIR:
        case SYS_EXEC:       return user_str_ok(a1, 256) ? 0 : UFAIL;
        default:             return 0;   /* nessun puntatore utente */
    }
}

/* ── syscall_c_handler ────────────────────────────────────────────────────
 * Chiamata da int80_handler con layout SysV AMD64:
 *   rdi=nr, rsi=a1 (fd), rdx=a2 (buf/ptr), rcx=a3 (len/code)
 * Restituisce il valore di ritorno in rax (visibile al chiamante ring-3). */
uint64_t syscall_c_handler(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3) {

    /* Rifiuta i puntatori utente invalidi prima di toccarli. */
    if (validate_user_args(nr, a1, a2, a3) != 0)
        return (uint64_t)-1ULL;

    switch (nr) {

    case SYS_WRITE: {
        uint64_t    fd  = a1;
        const char *buf = (const char *)a2;
        uint64_t    len = a3;

        /* Write to an open writable file descriptor */
        if (fd > 0) {
            if (fd > MAX_FDS || !open_files[fd - 1].used || !open_files[fd - 1].writable)
                return (uint64_t)-1ULL;
            open_file_t *f = &open_files[fd - 1];
            uint32_t avail = f->wbuf_cap - f->wbuf_len;
            uint32_t n     = (uint32_t)(len < (uint64_t)avail ? len : (uint64_t)avail);
            for (uint32_t i = 0; i < n; i++) f->wbuf[f->wbuf_len + i] = (uint8_t)buf[i];
            f->wbuf_len += n;
            return (uint64_t)n;
        }

        /* fd=0: stdout — pipe_out or VGA */
        const char *pout = task_get_pipe_out();
        if (pout[0]) {
            int r = ramfs_append(pout, buf, len);
            return r < 0 ? (uint64_t)-1ULL : len;
        }
        uint8_t saved = vga_get_color();
        vga_set_color(VGA_COLOR_GREEN_ON_BLACK);
        for (uint64_t i = 0; i < len; i++)
            vga_putchar(buf[i]);
        vga_set_color(saved);
        return len;
    }

    case SYS_EXIT:
        task_set_exit_code((uint32_t)a1);   /* a1 = exit code from rdi */
        task_exit();    /* non ritorna */
        return 0;

    case SYS_SLEEP: {
        /* Yield for 'a2' PIT ticks (100 Hz → 1 tick = 10 ms).
         * With trap gate IF=1, the timer fires normally during hlt and
         * context-switches to other tasks while this one waits.           */
        uint64_t wake = timer_ticks + a2;
        while (timer_ticks < wake)
            __asm__ volatile("hlt");
        return 0;
    }

    case SYS_GETPID:
        return (uint64_t)task_current_id();

    case SYS_SYNC:
        fat32_sync();   /* barriera di durabilità: flush disco */
        return 0;

    case SYS_READ: {
        uint64_t fd  = a1;    /* 0 = keyboard, >0 = open file */
        char    *buf = (char *)a2;
        uint64_t len = a3;

        if (fd == 0) {
            /* If this task has a pipe_in file, read from it instead of keyboard. */
            const char *pin = task_get_pipe_in();
            if (pin[0]) {
                uint64_t sz = 0;
                const char *data = ramfs_read(pin, &sz);
                uint64_t pos = task_get_pipe_in_pos();
                if (!data || pos >= sz) return 0;   /* EOF */
                uint64_t n = 0;
                while (n < len && pos + n < sz) {
                    char c = data[pos + n];
                    buf[n++] = c;
                    if (c == '\n') break;
                }
                task_advance_pipe_in_pos(n);
                return n;
            }

            /* One-shot flush: discard any stale chars (e.g. duplicate '\n'
             * from the Enter that launched this program on QEMU/macOS).    */
            if (stdin_flush_pending) {
                kb_flush();
                stdin_flush_pending = 0;
            }

            /* Keyboard read with echo */
            uint64_t n = 0;
            while (n < len) {
                char c = kb_getchar();
                if (c == '\n') { vga_putchar('\n'); break; }
                if (c == '\b') {
                    if (n > 0) { n--; vga_putchar('\b'); }
                    continue;
                }
                buf[n++] = c;
                vga_putchar(c);
            }
            return n;
        }

        /* File read */
        if (fd > MAX_FDS || !open_files[fd - 1].used) return (uint64_t)-1ULL;
        open_file_t *f = &open_files[fd - 1];
        uint64_t avail = f->size - f->pos;
        uint64_t n     = len < avail ? len : avail;
        for (uint64_t i = 0; i < n; i++) buf[i] = (char)f->data[f->pos + i];
        f->pos += n;
        return n;
    }

    case SYS_OPEN: {
        char path_buf[128]; resolve_path((const char *)a1, path_buf);
        const char *path  = path_buf;
        uint64_t    flags = a2;

        int is_wronly = (flags & O_WRONLY) != 0;
        int is_append = (flags & O_APPEND) != 0;
        int is_fat32  = (path[0]=='/' && path[1]=='m' && path[2]=='n' &&
                         path[3]=='t' && (path[4]=='/' || path[4]=='\0'));

        /* Find a free slot */
        int slot = -1;
        for (int i = 0; i < MAX_FDS; i++) {
            if (!open_files[i].used) { slot = i; break; }
        }
        if (slot < 0) return (uint64_t)-1ULL;

        open_file_t *f = &open_files[slot];
        f->data = NULL; f->size = 0; f->pos = 0;
        f->used = 0; f->writable = 0; f->fat32_owned = 0; f->fat32_frames = 0;
        f->append_mode = 0;
        f->wbuf = NULL; f->wbuf_cap = 0; f->wbuf_len = 0;
        f->fat32_path[0] = '\0';

        if (is_wronly && is_fat32) {
            if (deny_protected_write(path)) return (uint64_t)-1ULL;  /* /mnt/system: solo root */
            /* Write mode on FAT32: allocate write buffer */
            {
                int pi = 0;
                while (pi < 127 && path[pi]) { f->fat32_path[pi] = path[pi]; pi++; }
                f->fat32_path[pi] = '\0';   /* null-terminate at actual end */
            }

            f->wbuf = (uint8_t *)pmm_alloc_frames(WBUF_FRAMES);
            if (!f->wbuf) return (uint64_t)-1ULL;
            f->wbuf_cap = (uint32_t)WBUF_MAX;
            f->wbuf_len = 0;

            if (is_append) {
                /* Pre-load existing content for append */
                const char *fpath = path + 4;   /* skip "/mnt" */
                if (*fpath == '/') fpath++;
                uint32_t esz = (uint32_t)WBUF_MAX;
                fat32_read(fpath, f->wbuf, &esz);
                f->wbuf_len = esz;
                f->append_mode = 1;
            }

            f->writable = 1;
            f->used     = 1;
            return (uint64_t)(slot + 1);
        }

        /* Read mode — try ramfs, then initrd, then FAT32 */
        uint64_t sz = 0;
        const uint8_t *data = NULL;

        const char *rdata = ramfs_read(path, &sz);
        if (rdata) {
            data = (const uint8_t *)rdata;
        } else {
            data = vfs_open(path, &sz);
            if (!data && is_fat32) {
                const char *fpath = path + 4;
                if (*fpath == '/') fpath++;
                uint32_t fsz = 0;
                if (fat32_stat(fpath, &fsz, NULL)) {
                    uint8_t *fbuf;
                    uint8_t  nframes = 0;
                    if ((uint64_t)fsz + 1 > 4080) {
                        /* Large file: allocate contiguous PMM frames */
                        uint32_t nf = (uint32_t)(((uint64_t)fsz + 4096) / 4096);
                        fbuf = (uint8_t *)pmm_alloc_frames(nf);
                        if (!fbuf) return (uint64_t)-1ULL;
                        nframes = (uint8_t)(nf > 255 ? 255 : nf);
                    } else {
                        fbuf = (uint8_t *)kmalloc((uint64_t)fsz + 1);
                        if (!fbuf) return (uint64_t)-1ULL;
                    }
                    uint32_t actual = fsz;
                    if (fat32_read(fpath, fbuf, &actual)) {
                        data = fbuf;
                        sz   = (uint64_t)actual;
                        if (nframes > 0) f->fat32_frames = nframes;
                        else             f->fat32_owned  = 1;
                    } else {
                        if (nframes > 0) pmm_free_frames(fbuf, (uint32_t)nframes);
                        else             kfree(fbuf);
                        return (uint64_t)-1ULL;
                    }
                }
            }
        }
        if (!data) return (uint64_t)-1ULL;

        f->data = data;
        f->size = sz;
        f->pos  = 0;
        f->used = 1;
        return (uint64_t)(slot + 1);
    }

    case SYS_CLOSE: {
        uint64_t fd = a1;
        if (fd == 0 || fd > MAX_FDS) return (uint64_t)-1ULL;
        open_file_t *f = &open_files[fd - 1];
        if (!f->used) return (uint64_t)-1ULL;

        if (f->writable && f->wbuf) {
            /* Flush write buffer to FAT32 */
            const char *fp = f->fat32_path;
            if (fp[0]=='/' && fp[1]=='m' && fp[2]=='n' && fp[3]=='t' && fp[4]=='/')
                fp += 4;   /* keep leading '/' of the subpath */
            fat32_write(fp, f->wbuf, f->wbuf_len);
            pmm_free_frames(f->wbuf, WBUF_FRAMES);
            f->wbuf = NULL;
        }
        if (f->fat32_frames > 0 && f->data) {
            pmm_free_frames((void *)f->data, (uint32_t)f->fat32_frames);
            f->data = NULL;
        } else if (f->fat32_owned && f->data) {
            kfree((void *)f->data);
            f->data = NULL;
        }
        f->used = 0;
        return 0;
    }

    case SYS_WRITE_FILE: {
        const char *path = (const char *)a1;
        const char *buf  = (const char *)a2;
        uint64_t    len  = a3;
        int ret = ramfs_write(path, buf, len);
        return ret < 0 ? (uint64_t)-1ULL : (uint64_t)len;
    }

    case SYS_READDIR: {
        /* a1=idx, a2=buf, a3=buflen
         * Iterates initrd first (indices 0..N-1), then ramfs (N..).
         * Returns name length on success, 0 when exhausted.            */
        uint32_t idx    = (uint32_t)a1;
        char    *buf    = (char *)a2;
        uint64_t buflen = a3;

        /* Count initrd entries to know the split point */
        uint32_t vfs_count = 0;
        {
            char tmp[2];
            while (vfs_readdir(vfs_count, tmp, sizeof(tmp))) vfs_count++;
        }

        uint32_t result;
        if (idx < vfs_count)
            result = vfs_readdir(idx, buf, buflen);
        else
            result = ramfs_readdir(idx - vfs_count, buf, buflen);
        return (uint64_t)result;
    }

    case SYS_STAT: {
        char path_buf[128]; resolve_path((const char *)a1, path_buf);
        const char *path     = path_buf;
        uint64_t   *size_out = (uint64_t *)a2;
        uint64_t    sz       = 0;

        const char *rdata = ramfs_read(path, &sz);
        if (!rdata) {
            const uint8_t *vdata = vfs_open(path, &sz);
            if (!vdata) {
                /* Try FAT32 */
                int is_fat32 = (path[0]=='/' && path[1]=='m' && path[2]=='n' && path[3]=='t');
                if (!is_fat32) return (uint64_t)-1ULL;
                const char *fpath = path + 4;
                if (*fpath == '/') fpath++;
                uint32_t fsz = 0;
                if (!fat32_stat(fpath, &fsz, NULL)) return (uint64_t)-1ULL;
                sz = (uint64_t)fsz;
            }
        }
        if (size_out) *size_out = sz;
        return 0;
    }

    case SYS_REMOVE: {
        char path_buf[128]; resolve_path((const char *)a1, path_buf);
        const char *path = path_buf;
        int is_fat32 = (path[0]=='/' && path[1]=='m' && path[2]=='n' && path[3]=='t');
        if (is_fat32) {
            if (deny_protected_write(path)) return (uint64_t)-1ULL;  /* /mnt/system: solo root */
            const char *fpath = path + 4;
            if (*fpath == '/') fpath++;
            return fat32_remove(fpath) ? 0 : (uint64_t)-1ULL;
        }
        int ret = ramfs_remove(path);
        return ret < 0 ? (uint64_t)-1ULL : 0;
    }

    case SYS_MKDIR: {
        char path_buf[128]; resolve_path((const char *)a1, path_buf);
        const char *path = path_buf;
        int is_fat32 = (path[0]=='/' && path[1]=='m' && path[2]=='n' && path[3]=='t');
        if (is_fat32) {
            if (deny_protected_write(path)) return (uint64_t)-1ULL;  /* /mnt/system: solo root */
            const char *fpath = path + 4;
            if (*fpath == '/') fpath++;
            return fat32_mkdir(fpath) ? 0 : (uint64_t)-1ULL;
        }
        /* ramfs directories not supported; treat as a file with zero size */
        return ramfs_write(path, "", 0) < 0 ? (uint64_t)-1ULL : 0;
    }

    case SYS_LSEEK: {
        uint64_t fd     = a1;
        int64_t  offset = (int64_t)a2;
        int      whence = (int)a3;   /* SEEK_SET=0, SEEK_CUR=1, SEEK_END=2 */
        if (fd == 0 || fd > MAX_FDS) return (uint64_t)-1ULL;
        open_file_t *f = &open_files[fd - 1];
        if (!f->used || f->writable) return (uint64_t)-1ULL;

        int64_t new_pos;
        if (whence == 1)       new_pos = (int64_t)f->pos + offset;   /* SEEK_CUR */
        else if (whence == 2)  new_pos = (int64_t)f->size + offset;  /* SEEK_END */
        else                   new_pos = offset;                       /* SEEK_SET */

        if (new_pos < 0)                      new_pos = 0;
        if ((uint64_t)new_pos > f->size)      new_pos = (int64_t)f->size;
        f->pos = (uint64_t)new_pos;
        return (uint64_t)f->pos;
    }

    case SYS_BRK: {
        /* brk(n): allocate n bytes from the user heap.
         * Maps ceil(n/4096) new pages starting at the current heap break.
         * Returns old heap break (pointer to start of newly mapped region),
         * or (uint64_t)-1 on OOM.  brk(0) returns current break. */
        uint64_t n = a1;
        uint64_t old_brk = task_get_heap_brk();
        if (n == 0) return old_brk;
        uint64_t pages = (n + 4095) >> 12;
        uint64_t *pml4 = (uint64_t *)p2v(task_get_cr3());
        for (uint64_t p = 0; p < pages; p++) {
            uint8_t *frame = (uint8_t *)pmm_alloc_frame();
            if (!frame) return (uint64_t)-1ULL;
            for (int i = 0; i < 4096; i++) frame[i] = 0;
            if (vmm_map_page(pml4, old_brk + p * 4096, v2p(frame), 0x7) < 0)
                return (uint64_t)-1ULL;
        }
        task_advance_heap_brk(pages * 4096);
        return old_brk;
    }

    case SYS_CHDIR: {
        char path_buf[128]; resolve_path((const char *)a1, path_buf);
        const char *path = path_buf;
        /* Validate: '/' always ok; '/mnt' always ok; '/mnt/<x>' must be a dir */
        if (path[0] == '/' && path[1] == '\0') { task_setcwd("/"); return 0; }
        if (path[0]=='/' && path[1]=='m' && path[2]=='n' && path[3]=='t') {
            if (path[4] == '\0') { task_setcwd("/mnt"); return 0; }
            if (path[4] == '/') {
                const char *fpath = path + 5;   /* skip "/mnt/" */
                int is_dir = 0;
                if (!fat32_stat(fpath, NULL, &is_dir)) return (uint64_t)-1ULL;
                if (!is_dir) return (uint64_t)-1ULL;
                task_setcwd(path);
                return 0;
            }
        }
        return (uint64_t)-1ULL;
    }

    case SYS_GETCWD: {
        char    *buf = (char *)a1;
        uint64_t len = a2;
        const char *cwd = task_getcwd();
        uint64_t i = 0;
        while (i + 1 < len && cwd[i]) { buf[i] = cwd[i]; i++; }
        if (len > 0) buf[i] = '\0';
        return 0;
    }

    case SYS_GETDENTS: {
        /* getdents(path, idx, buf) — enumerate a FAT32 directory by index.
         * buf must be at least 263 bytes.  Directory entries have a trailing
         * '/' appended to distinguish them from regular files.
         * Returns 1 if found, 0 at end of dir, -1 on error.               */
        char path_buf[128]; resolve_path((const char *)a1, path_buf);
        const char *path = path_buf;
        uint32_t    idx  = (uint32_t)a2;
        char       *buf  = (char *)a3;

        int is_fat32 = (path[0]=='/' && path[1]=='m' && path[2]=='n' && path[3]=='t' &&
                        (path[4]=='\0' || path[4]=='/'));
        if (!is_fat32) return (uint64_t)-1ULL;

        /* Strip "/mnt" prefix → FAT32-relative path ("" for root) */
        const char *fpath = path + 4;
        if (*fpath == '/') fpath++;

        int is_dir_entry = 0;
        int r = fat32_readdir_idx(fpath, idx, buf, 260, &is_dir_entry);
        if (r < 0) return (uint64_t)-1ULL;
        if (r == 0) return 0;
        /* Append '/' suffix for subdirectories */
        if (is_dir_entry) {
            int len = 0;
            while (buf[len]) len++;
            buf[len] = '/'; buf[len + 1] = '\0';
        }
        return 1;
    }

    case SYS_WAITPID: {
        /* waitpid(id) — block until task `id` exits; returns its exit_code.
         * a1 = task id.  Returns (uint64_t)-1 if id is invalid or self.    */
        uint32_t target_id = (uint32_t)a1;
        if (target_id == task_current_id()) return (uint64_t)-1ULL;
        return (uint64_t)task_wait(target_id);
    }

    case SYS_CLIP_SET: {
        /* clip_set(buf, len) — scrive buf nel clipboard globale (ramfs ".clip").
         * a1 = buf (user ptr), a2 = len.  Returns 0 su successo, -1 su errore. */
        const char *buf = (const char *)a1;
        uint64_t    len = a2;
        if (!buf || len == 0 || len > 65536) return (uint64_t)-1ULL;
        return ramfs_write(".clip", buf, len) ? 0 : (uint64_t)-1ULL;
    }

    case SYS_CLIP_GET: {
        /* clip_get(buf, maxlen) — copia il clipboard in buf.
         * a1 = buf (user ptr), a2 = maxlen.  Returns n bytes copiati, 0 se vuoto. */
        char    *dst    = (char *)a1;
        uint64_t maxlen = a2;
        if (!dst || maxlen == 0) return 0;
        uint64_t sz = 0;
        const char *src = ramfs_read(".clip", &sz);
        if (!src || sz == 0) return 0;
        uint64_t n = (sz < maxlen) ? sz : maxlen;
        for (uint64_t i = 0; i < n; i++) dst[i] = src[i];
        if (n < maxlen) dst[n] = '\0';
        return n;
    }

    case SYS_FORK: {
        /* fork() — crea un figlio con spazio di indirizzamento clonato.
         * Ritorna il task-id del figlio al padre; il figlio vede rax=0
         * (impostato nel PUSHALL frame da task_create_fork_child).          */
        uint64_t *child_pml4 = vmm_clone_pml4((uint64_t *)p2v(task_get_cr3()));
        if (!child_pml4) return (uint64_t)-1ULL;
        int32_t child_id = task_create_fork_child(
            g_syscall_user_rip, g_syscall_user_rflags,
            g_syscall_user_rsp, child_pml4, NULL);
        if (child_id < 0) return (uint64_t)-1ULL;
        return (uint64_t)(uint32_t)child_id;
    }

    case SYS_EXEC: {
        /* exec(path) — sostituisce l'immagine corrente con un nuovo ELF.
         * a1 = path (stringa null-terminated).
         * Dopo exec, l'iret frame viene patchato col nuovo entry point;
         * non ritorna al chiamante originale.                               */
        const char *path = (const char *)a1;
        if (!path || !path[0]) return (uint64_t)-1ULL;

        /* Cerca l'ELF: VFS (initrd) → FAT32 /bin/<name> → FAT32 /<name> */
        uint64_t         sz   = 0;
        const uint8_t   *data = NULL;
        uint8_t         *fat_buf = NULL;

        data = vfs_open(path, &sz);

        if (!data && fat32_ready()) {
            char     fpath[128];
            uint32_t fsz = 0;
            int      found = 0;

            /* /mnt/... → strip prefix */
            if (path[0]=='/' && path[1]=='m' && path[2]=='n' && path[3]=='t') {
                fat32_stat(path + 4, &fsz, NULL);
                if (fsz > 0) {
                    int n = 0;
                    while (path[4 + n] && n < 123) { fpath[n] = path[4 + n]; n++; }
                    fpath[n] = '\0';
                    found = 1;
                }
            }
            if (!found) {
                /* try /bin/<name> */
                fpath[0]='/'; fpath[1]='b'; fpath[2]='i'; fpath[3]='n'; fpath[4]='/';
                int n = 0;
                while (path[n] && n < 120) { fpath[5 + n] = path[n]; n++; }
                fpath[5 + n] = '\0';
                fat32_stat(fpath, &fsz, NULL);
                if (fsz > 0) found = 1;
            }
            if (!found) {
                /* try /<name> */
                fpath[0] = '/';
                int n = 0;
                while (path[n] && n < 125) { fpath[1 + n] = path[n]; n++; }
                fpath[1 + n] = '\0';
                fat32_stat(fpath, &fsz, NULL);
                if (fsz > 0) found = 1;
            }

            if (found && fsz > 0) {
                fat_buf = (uint8_t *)kmalloc((uint64_t)fsz);
                if (fat_buf) {
                    uint32_t actual = fsz;
                    if (fat32_read(fpath, fat_buf, &actual) && actual > 0) {
                        data = fat_buf;
                        sz   = (uint64_t)actual;
                    } else {
                        kfree(fat_buf);
                        fat_buf = NULL;
                    }
                }
            }
        }

        if (!data || sz == 0) return (uint64_t)-1ULL;

        /* Carica ELF in un nuovo spazio di indirizzamento */
        uint64_t *new_pml4  = NULL;
        uint64_t  new_entry = 0, initial_rsp = 0, argv_virt = 0, heap_brk = 0;
        const char *argv[1] = { path };
        new_entry = elf_load(data, sz, &new_pml4, 1, argv,
                             &initial_rsp, &argv_virt, &heap_brk);

        if (fat_buf) { kfree(fat_buf); fat_buf = NULL; }

        if (!new_entry || !new_pml4) return (uint64_t)-1ULL;

        /* Aggiorna task e carica il nuovo CR3 */
        task_update_exec(v2p(new_pml4), heap_brk);
        __asm__ volatile("mov %0, %%cr3" :: "r"(v2p(new_pml4)) : "memory");

        /* Patcha l'iret frame sul kernel stack in modo che all'uscita da
         * int80_handler il ring-3 riprenda al nuovo entry point.
         * [0]=RIP, [1]=CS, [2]=RFLAGS, [3]=RSP(user), [4]=SS             */
        g_syscall_iret_frame[0] = new_entry;
        g_syscall_iret_frame[3] = initial_rsp;
        return 0;
    }

    default:
        return (uint64_t)-1ULL;
    }
}
