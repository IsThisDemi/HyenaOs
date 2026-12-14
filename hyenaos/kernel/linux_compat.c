/* kernel/linux_compat.c — Linux x86-64 ELF + syscall compatibility layer
 *
 * Allows running static Linux x86-64 ELF binaries (musl-libc --static, etc.)
 * directly on HyenaOS without modification.
 *
 * How it works:
 *   1. linux_compat_init() sets MSR_LSTAR = &linux_syscall_entry (asm stub)
 *      so the `syscall` instruction routes here instead of the host OS.
 *   2. elf_is_linux() detects static Linux binaries (no PT_INTERP, osabi 0/3,
 *      entry point below 0x60000000).
 *   3. elf_load_linux() loads segments at their native virtual addresses using
 *      vmm_map_page_linux() which auto-splits identity-mapped huge pages.
 *   4. linux_syscall_c_handler() implements ~30 Linux syscalls by forwarding
 *      to HyenaOS kernel primitives.
 */

#include "../include/linux_compat.h"
#include "../include/io.h"
#include "../include/vmm.h"
#include "../include/pmm.h"
#include "../include/mm.h"
#include "../include/sched.h"
#include "../include/vga.h"
#include "../include/keyboard.h"
#include "../include/fat32.h"
#include "../include/vfs.h"
#include "../include/vfs2.h"
#include "../include/kmalloc.h"
#include "../include/net.h"
#include "../include/fb.h"
#include "../include/virtgpu.h"
#include "../include/wm.h"        /* display server: /dev/wm */
#include <stdint.h>
#include <stddef.h>

extern int kb_get_rawevent(void);   /* coda eventi tastiera raw (idt.c) → evdev */

/* ── Libc substitutes ────────────────────────────────────────────────────── */
static void lc_memcpy(void *dst, const void *src, uint64_t n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (uint64_t i = 0; i < n; i++) d[i] = s[i];
}
static void lc_memset(void *dst, uint8_t v, uint64_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint64_t i = 0; i < n; i++) d[i] = v;
}
static uint64_t lc_strlen(const char *s) {
    uint64_t n = 0; while (s[n]) n++; return n;
}
__attribute__((unused))
static int lc_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (uint8_t)*a - (uint8_t)*b;
}
static void lc_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (i < max - 1 && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

/* ── ELF64 structures ────────────────────────────────────────────────────── */
#define ELF_MAGIC     0x464C457FU   /* \x7FELF */
#define ET_EXEC       2
#define EM_X86_64     62
#define PT_LOAD       1
#define PT_INTERP     3

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} __attribute__((packed)) Elf64_Ehdr;

typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} __attribute__((packed)) Elf64_Phdr;

/* ── Modello file/fd stile Unix ──────────────────────────────────────────────
 * Due livelli, come nel kernel Linux:
 *   • Open File Description (OFD): l'oggetto aperto (file o estremità di pipe),
 *     in un POOL globale, con refcount (condiviso da dup/fork).
 *   • Tabella fd PER-PROCESSO (chiave = cr3): mappa il numero fd → indice OFD.
 * Così fork/exec isolano i fd, e le pipe fra processi concorrenti funzionano
 * (ognuno ha la sua vista dei fd, ma l'OFD/buffer pipe è condiviso).          */
#define LX_MAX_FDS   32          /* dimensione del pool globale di OFD          */
#define LX_NFD       32          /* fd per processo                            */

typedef struct {
    const uint8_t *data;
    uint64_t       size;
    uint64_t       pos;
    uint8_t        used;
    uint8_t        writable;
    uint8_t        fat_owned;
    uint8_t        is_dir;       /* fd su directory (per getdents64)          */
    uint32_t       dir_off;      /* posizione di lettura in getdents64        */
    char           path[128];
    uint8_t       *wbuf;
    uint32_t       wbuf_len;
    uint32_t       wbuf_cap;
    int            refcount;     /* # di fd (fra tutti i processi) che lo usano */
    int            pipe_idx;     /* >=0 = estremità di pipe (indice in g_pipes) */
    uint8_t        pipe_write;   /* 1 = estremità di scrittura                 */
    uint8_t        dev_type;     /* 0=file, 1=fb0, 2=input, 3=wm, 4=socket */
    int            wm_handle;    /* LX_DEV_WM: handle finestra client (-1=nessuna) */
    uint8_t        sock_type;    /* LX_DEV_SOCK: 1=TCP(STREAM), 2=UDP(DGRAM)   */
    int            sock_conn;    /* TCP: handle connessione net_tcp_* (-1=none) */
    uint32_t       sock_dip;     /* dest IP (host order) per UDP connesso       */
    uint16_t       sock_dport;   /* dest port                                   */
} lx_file_t;
#define LX_DEV_FB     1
#define LX_DEV_EVDEV  2
#define LX_DEV_WM     3
#define LX_DEV_SOCK   4

static lx_file_t lx_files[LX_MAX_FDS];
#define WBUF_SZ (64u * 1024u)
#define LX_FD_MIN 3              /* i file aperti partono da fd 3               */

/* Pool di pipe: buffer circolare condiviso fra le due estremità. */
typedef struct {
    uint8_t  *buf;
    uint32_t  cap, rpos, wpos, count;
    int       readers, writers;  /* # estremità aperte (per EOF / SIGPIPE)     */
} lx_pipe_t;
#define LX_MAX_PIPES 8
static lx_pipe_t g_pipes[LX_MAX_PIPES];

/* Tabella fd per-processo. */
typedef struct { uint64_t cr3; int16_t map[LX_NFD]; } lx_fdtab_t;
static lx_fdtab_t g_fdtab[16];

static lx_fdtab_t *lx_fdtab(uint64_t cr3, int alloc) {
    for (int i = 0; i < 16; i++) if (g_fdtab[i].cr3 == cr3) return &g_fdtab[i];
    if (!alloc) return 0;
    for (int i = 0; i < 16; i++) if (!g_fdtab[i].cr3) {
        g_fdtab[i].cr3 = cr3;
        for (int j = 0; j < LX_NFD; j++) g_fdtab[i].map[j] = -1;
        return &g_fdtab[i];
    }
    return 0;
}

/* fd → OFD del processo corrente. */
static lx_file_t *lx_fd_get(uint64_t fd) {
    if (fd >= LX_NFD) return 0;
    lx_fdtab_t *t = lx_fdtab(task_get_cr3(), 0);
    if (!t) return 0;
    int idx = t->map[fd];
    if (idx < 0 || idx >= LX_MAX_FDS) return 0;
    return lx_files[idx].used ? &lx_files[idx] : 0;
}

/* Alloca un OFD libero nel pool (refcount=1); ritorna l'indice o -1. */
static int lx_ofd_alloc(void) {
    for (int i = 0; i < LX_MAX_FDS; i++) if (!lx_files[i].used) {
        lc_memset(&lx_files[i], 0, sizeof(lx_files[i]));
        lx_files[i].used = 1; lx_files[i].refcount = 1; lx_files[i].pipe_idx = -1;
        return i;
    }
    return -1;
}

/* Assegna l'OFD `oidx` a un fd libero (>=3) del processo corrente. */
static int lx_fd_install(int oidx) {
    lx_fdtab_t *t = lx_fdtab(task_get_cr3(), 1);
    if (!t) return -1;
    for (int fd = LX_FD_MIN; fd < LX_NFD; fd++) if (t->map[fd] < 0) {
        t->map[fd] = (int16_t)oidx; return fd;
    }
    return -1;
}

/* Indice OFD associato a un fd del processo corrente (-1 se non aperto). */
static int lx_fd_idx(uint64_t fd) {
    if (fd >= LX_NFD) return -1;
    lx_fdtab_t *t = lx_fdtab(task_get_cr3(), 0);
    return t ? t->map[fd] : -1;
}

/* Aggiunge un riferimento a un OFD (dup/dup2/fork). */
static void lx_ofd_ref(int idx) {
    if (idx < 0 || idx >= LX_MAX_FDS || !lx_files[idx].used) return;
    lx_files[idx].refcount++;
    if (lx_files[idx].pipe_idx >= 0) {
        lx_pipe_t *p = &g_pipes[lx_files[idx].pipe_idx];
        if (lx_files[idx].pipe_write) p->writers++; else p->readers++;
    }
}

/* Rilascia un riferimento all'OFD `oidx` (flush/free all'ultimo). */
static void lx_ofd_release(int oidx) {
    if (oidx < 0 || oidx >= LX_MAX_FDS) return;
    lx_file_t *f = &lx_files[oidx];
    if (!f->used) return;
    if (f->pipe_idx >= 0) {               /* estremità di pipe                 */
        lx_pipe_t *p = &g_pipes[f->pipe_idx];
        if (f->pipe_write) { if (p->writers > 0) p->writers--; }
        else               { if (p->readers > 0) p->readers--; }
        task_wake((uint64_t)(uintptr_t)p, 64);   /* sveglia i bloccati: EOF/EPIPE */
        if (p->readers == 0 && p->writers == 0) {
            if (p->buf) kfree(p->buf);
            lc_memset(p, 0, sizeof(*p));
        }
    }
    if (f->dev_type == LX_DEV_FB) fb_set_user_mapped(0);  /* la WM riprende */
    if (f->dev_type == LX_DEV_SOCK) {                     /* chiudi la connessione */
        if (f->sock_type == 1) net_tcp_shut(f->sock_conn); else net_udp_close();
    }
    if (f->dev_type == LX_DEV_WM && f->wm_handle >= 0) {  /* distruggi la finestra */
        wm_client_destroy(f->wm_handle); f->wm_handle = -1;
    }
    if (--f->refcount > 0) return;        /* ancora referenziato (dup/fork)    */
    if (f->writable && f->wbuf && f->wbuf_len > 0 && f->path[0]) {
        const char *fp = f->path;
        if (fp[0]=='/'&&fp[1]=='m'&&fp[2]=='n'&&fp[3]=='t'&&fp[4]=='/') fp += 4;
        fat32_write(fp, f->wbuf, f->wbuf_len);
    }
    if (f->writable && f->wbuf) kfree(f->wbuf);
    if (f->fat_owned && f->data) krealloc_free((void *)f->data);
    lc_memset(f, 0, sizeof(*f));
}

/* fork: il figlio eredita una COPIA della tabella fd (OFD condivisi, refcount++). */
void lx_fdtab_fork(uint64_t parent, uint64_t child) {
    lx_fdtab_t *ct = lx_fdtab(child, 1);
    if (!ct) return;
    lx_fdtab_t *pt = lx_fdtab(parent, 0);
    if (!pt) { for (int j = 0; j < LX_NFD; j++) ct->map[j] = -1; return; }
    for (int j = 0; j < LX_NFD; j++) {
        int idx = pt->map[j];
        ct->map[j] = (int16_t)idx;
        if (idx >= 0 && idx < LX_MAX_FDS && lx_files[idx].used) {
            lx_files[idx].refcount++;
            if (lx_files[idx].pipe_idx >= 0) {
                lx_pipe_t *p = &g_pipes[lx_files[idx].pipe_idx];
                if (lx_files[idx].pipe_write) p->writers++; else p->readers++;
            }
        }
    }
}
/* execve: i fd sopravvivono (la cr3 cambia → ri-chiavo la tabella). */
void lx_fdtab_exec(uint64_t oldc, uint64_t newc) {
    lx_fdtab_t *t = lx_fdtab(oldc, 0);
    if (t) t->cr3 = newc;
}
/* uscita processo: rilascia tutti i fd e libera la tabella. */
void lx_fdtab_free(uint64_t cr3) {
    lx_fdtab_t *t = lx_fdtab(cr3, 0);
    if (!t) return;
    for (int j = 0; j < LX_NFD; j++)
        if (t->map[j] >= 0) { lx_ofd_release(t->map[j]); t->map[j] = -1; }
    t->cr3 = 0;
}

/* Chiamata da sched_reap quando l'address space del processo viene liberato:
 * rilascia i fd (gli slot mmap/segnali si auto-riciclano via reset all'execve). */
void lx_process_cleanup(uint64_t cr3) {
    lx_fdtab_free(cr3);
}

/* ── getdents64: raccolta entry via VFS in un buffer utente ─────────────────
 * struct linux_dirent64 { u64 d_ino; s64 d_off; u16 d_reclen; u8 d_type; char d_name[]; } */
static uint8_t *g_gd_buf; static uint32_t g_gd_cap, g_gd_len; static uint64_t g_gd_ino;
static uint32_t gd_strlen(const char *s){ uint32_t n=0; while(s[n]) n++; return n; }
static void gd_cb(const char *name, int is_dir, uint32_t size, uint16_t mode,
                  uint16_t uid, uint16_t gid) {
    (void)size; (void)mode; (void)uid; (void)gid;
    uint32_t nlen = gd_strlen(name);
    uint32_t reclen = (19u + nlen + 1u + 7u) & ~7u;
    if (g_gd_len + reclen > g_gd_cap) return;          /* niente spazio: salta  */
    uint8_t *p = g_gd_buf + g_gd_len;
    *(uint64_t *)(p + 0)  = ++g_gd_ino;                /* d_ino (fittizio)      */
    *(int64_t  *)(p + 8)  = (int64_t)(g_gd_len + reclen); /* d_off              */
    *(uint16_t *)(p + 16) = (uint16_t)reclen;          /* d_reclen              */
    p[18] = (uint8_t)(is_dir ? 4 : 8);                 /* d_type: DT_DIR/DT_REG */
    for (uint32_t i = 0; i < nlen; i++) p[19 + i] = (uint8_t)name[i];
    p[19 + nlen] = 0;
    g_gd_len += reclen;
}

/* ── linux_compat_init ────────────────────────────────────────────────────── */
/* MSR numbers */
#define MSR_EFER   0xC0000080u
#define MSR_STAR   0xC0000081u
#define MSR_LSTAR  0xC0000082u
#define MSR_FMASK  0xC0000084u

extern void linux_syscall_entry(void);
extern uint64_t linux_syscall_kstack_top;

/* Kernel stack for Linux syscall path (separate from TSS stack) */
static uint8_t lx_kstack[4096] __attribute__((aligned(16)));

void linux_compat_init(void) {
    linux_syscall_kstack_top = (uint64_t)(lx_kstack + sizeof(lx_kstack));

    /* CR0.WP=1: anche in ring-0 le pagine read-only sono protette in scrittura.
     * Necessario per il copy-on-write: se il kernel scrive su un buffer utente
     * che è una pagina CoW (es. read() in un buffer ereditato dal fork), deve
     * generare una #PF (risolta da vmm_cow_fault) invece di corrompere il frame
     * condiviso col processo padre. */
    {
        uint64_t cr0;
        __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
        cr0 |= (1ULL << 16);                       /* WP */
        __asm__ volatile("mov %0, %%cr0" :: "r"(cr0) : "memory");
    }

    /* Enable SYSCALL/SYSRET (SCE bit in EFER) */
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | 1u);

    /* STAR: bits [63:48] = user CS-8 (0x1B-8=0x13 not right; use 0x10 for
     * sysretq: CS=STAR[63:48]+16, SS=STAR[63:48]+8).
     * For sysretq to ring-3: CS = STAR[63:48]+16, SS = STAR[63:48]+8.
     * We want CS=0x1B, SS=0x23. So STAR[63:48] = 0x1B - 16 = 0x0B.
     * Kernel selectors: CS=0x08, SS=0x10 → STAR[47:32] = 0x08. */
    wrmsr(MSR_STAR, ((uint64_t)0x001B0008u << 32));
    wrmsr(MSR_LSTAR, (uint64_t)linux_syscall_entry);
    /* FMASK: clear IF (bit 9) and DF (bit 10) on syscall entry */
    wrmsr(MSR_FMASK, 0x600u);
}

/* ── elf_is_linux ─────────────────────────────────────────────────────────── */
int elf_is_linux(const uint8_t *data, uint64_t size) {
    if (size < sizeof(Elf64_Ehdr)) return 0;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;
    if (*(const uint32_t *)eh->e_ident != ELF_MAGIC) return 0;
    if (eh->e_type != ET_EXEC || eh->e_machine != EM_X86_64) return 0;
    uint8_t osabi = eh->e_ident[7];
    if (osabi != 0 && osabi != 3) return 0;
    /* HyenaOS ELFs load at ≥ 0x60000000; Linux ELFs at ≤ 0x10000000 */
    if (eh->e_entry >= 0x60000000ULL) return 0;
    /* I binari dinamici (con PT_INTERP) sono ora supportati (vedi elf_load_linux). */
    return 1;
}

/* ── elf_load_linux ───────────────────────────────────────────────────────── */
/* Linux x86-64 auxv constants */
#define AT_NULL   0
#define AT_PHDR   3
#define AT_PHENT  4
#define AT_PHNUM  5
#define AT_PAGESZ 6
#define AT_ENTRY  9
#define AT_UID   11
#define AT_EUID  12
#define AT_GID   13
#define AT_EGID  14
#define AT_RANDOM 25
#define AT_BASE    7

/* Base di caricamento dell'interprete (ld-musl, ET_DYN). */
#define LX_INTERP_BASE  0x30000000ULL

void lx_mmap_reset(uint64_t cr3);   /* forward: resetta il cursore mmap del cr3 */

/* Mappa i segmenti PT_LOAD di `data` in `pml4`, con `bias` (0 = ET_EXEC, base =
 * ET_DYN).  Aggiorna *highest_va; se phdr_va != NULL vi scrive l'indirizzo dei
 * program header in memoria (per AT_PHDR).  Ritorna 1, 0 su errore.           */
static int lx_map_segments(const uint8_t *data, uint64_t size, uint64_t *pml4,
                           uint64_t bias, uint64_t *highest_va, uint64_t *phdr_va) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (eh->e_phoff + (uint64_t)(i + 1) * eh->e_phentsize > size) break;
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(data + eh->e_phoff +
                                (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD) continue;
        uint64_t va = ph->p_vaddr + bias, memsz = ph->p_memsz;
        uint64_t filesz = ph->p_filesz, off = ph->p_offset;
        uint64_t va_aligned = va & ~0xFFFULL, va_inpage = va & 0xFFF;
        uint64_t npages = (va_inpage + memsz + 4095u) / 4096u;
        for (uint64_t p = 0; p < npages; p++) {
            uint8_t *frame = (uint8_t *)pmm_alloc_frame();
            if (!frame) return 0;
            lc_memset(frame, 0, 4096);
            uint64_t ps = va_aligned + p * 4096, pe = ps + 4096;
            uint64_t sfe = va + filesz;
            uint64_t cs = (va > ps) ? va : ps, ce = (sfe < pe) ? sfe : pe;
            if (cs < ce) {
                uint64_t fo = off + (cs - va), cl = ce - cs;
                if (fo + cl <= size) lc_memcpy(frame + (cs - ps), data + fo, cl);
            }
            if (vmm_map_page_linux(pml4, ps, v2p(frame), 0x7) < 0) return 0;
        }
        if (phdr_va && eh->e_phoff >= off && eh->e_phoff < off + filesz)
            *phdr_va = va + (eh->e_phoff - off);
        if (va + memsz > *highest_va) *highest_va = va + memsz;
    }
    return 1;
}

/* Estrae il path dell'interprete (PT_INTERP) da un ELF, o NULL se statico. */
static const char *lx_interp_path(const uint8_t *data, uint64_t size) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (eh->e_phoff + (uint64_t)(i + 1) * eh->e_phentsize > size) break;
        const Elf64_Phdr *ph = (const Elf64_Phdr *)(data + eh->e_phoff +
                                (uint64_t)i * eh->e_phentsize);
        if (ph->p_type == PT_INTERP && ph->p_offset + ph->p_filesz <= size)
            return (const char *)(data + ph->p_offset);
    }
    return NULL;
}

uint64_t elf_load_linux(const uint8_t *data, uint64_t size,
                        uint64_t **pml4_out,
                        int argc, const char * const *argv,
                        uint64_t *initial_rsp_out,
                        uint64_t *heap_brk_out) {
    if (!elf_is_linux(data, size)) return 0;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;

    uint64_t *pml4 = vmm_alloc_pml4();
    if (!pml4) return 0;
    lx_mmap_reset(v2p(pml4));   /* nuovo address space: cursore mmap da capo */

    /* Track the highest mapped VA to place heap after it */
    uint64_t highest_va = 0;
    uint64_t phdr_va    = 0;

    /* Programma principale (ET_EXEC, bias 0). */
    if (!lx_map_segments(data, size, pml4, 0, &highest_va, &phdr_va)) return 0;

    /* ── Dynamic linking ────────────────────────────────────────────────────
     * Se il binario ha PT_INTERP, carica l'interprete (ld-musl, ET_DYN) a
     * LX_INTERP_BASE e salta al suo entry; l'auxv (AT_BASE/AT_PHDR/AT_ENTRY)
     * consente al linker di completare il lavoro (relocazioni, .so) in userspace.*/
    uint64_t entry_point = eh->e_entry;   /* statico: entry del programma       */
    uint64_t at_base     = 0;
    const char *interp = lx_interp_path(data, size);
    if (interp) {
        const char *bn = interp;
        for (const char *q = interp; *q; q++) if (*q == '/') bn = q + 1;
        uint64_t isz = 0;
        const uint8_t *idata = vfs_open(bn, &isz);   /* initrd per basename      */
        uint8_t *ibuf = NULL;
        if (!idata) {                                 /* fallback: ext2 /data/lib */
            char ip[128]; int k = 0; const char *pre = "/data/lib/";
            while (pre[k]) { ip[k] = pre[k]; k++; }
            for (int j = 0; bn[j] && k < 126; j++) ip[k++] = bn[j];
            ip[k] = '\0';
            uint32_t vs = 0; int isdir = 0;
            if (vfs2_stat(ip, &vs, &isdir, 0, 0) && !isdir && vs) {
                ibuf = (uint8_t *)kmalloc(vs);
                if (ibuf) { uint32_t rd = vs;
                    if (vfs2_read(ip, ibuf, &rd, 0, 0) == 1) { idata = ibuf; isz = rd; }
                    else { kfree(ibuf); ibuf = NULL; }
                }
            }
        }
        if (!idata) return 0;                         /* interprete non trovato   */
        const Elf64_Ehdr *ieh = (const Elf64_Ehdr *)idata;
        uint64_t ihi = 0;
        if (!lx_map_segments(idata, isz, pml4, LX_INTERP_BASE, &ihi, NULL)) {
            if (ibuf) kfree(ibuf); return 0;
        }
        entry_point = LX_INTERP_BASE + ieh->e_entry;
        at_base     = LX_INTERP_BASE;
        if (ihi > highest_va) highest_va = ihi;
        if (ibuf) kfree(ibuf);
    }

    /* ── Set up Linux-compatible stack ──────────────────────────────────────
     * Layout on stack (from RSP upward):
     *   argc, argv[0..n-1], NULL, NULL(envp), AT_RANDOM,16bytes, AT_NULL,...
     * We use the same VMM_USER_STACK_BASE physical page. */
    uint8_t *ustack = (uint8_t *)pmm_alloc_frame();
    if (!ustack) return 0;
    lc_memset(ustack, 0, 4096);

    /* Place argv strings at the top of the stack */
    uint8_t *wr = ustack + 4096;
    int ac = argc < 16 ? argc : 16;
    uint64_t str_virt[16];

    for (int i = ac - 1; i >= 0; i--) {
        int n = (int)lc_strlen(argv[i]) + 1;
        wr -= n;
        lc_memcpy(wr, argv[i], (uint64_t)n);
        str_virt[i] = 0x40000000ULL + (uint64_t)(wr - ustack);
    }

    /* Variabili d'ambiente: PATH (comandi in busybox sh) e LD_LIBRARY_PATH
     * (ricerca delle librerie .so da parte del dynamic linker). */
    static const char env_path[] = "PATH=/data/bin:/bin";
    static const char env_ldlib[] = "LD_LIBRARY_PATH=/data/lib:/lib";
    wr -= (int)sizeof(env_path);
    lc_memcpy(wr, env_path, sizeof(env_path));
    uint64_t path_virt = 0x40000000ULL + (uint64_t)(wr - ustack);
    wr -= (int)sizeof(env_ldlib);
    lc_memcpy(wr, env_ldlib, sizeof(env_ldlib));
    uint64_t ldlib_virt = 0x40000000ULL + (uint64_t)(wr - ustack);

    /* 16 random bytes for AT_RANDOM (deterministic here) */
    wr -= 16;
    for (int i = 0; i < 16; i++) wr[i] = (uint8_t)(0x42 ^ i);
    uint64_t random_virt = 0x40000000ULL + (uint64_t)(wr - ustack);

    /* Align RSP to 8 bytes */
    uint64_t off = ((uint64_t)(wr - ustack)) & ~7ULL;
    wr = ustack + off;

    /* Costruisci le entry nell'ordine ABI System V dal basso (RSP) verso l'alto:
     *   argc, argv[0..n-1], NULL, envp[] (vuoto) NULL, auxv[] (type,value), AT_NULL */
    uint64_t stack_entries[64];
    int se = 0;

    stack_entries[se++] = (uint64_t)ac;                 /* argc */
    for (int i = 0; i < ac; i++) stack_entries[se++] = str_virt[i];  /* argv[] */
    stack_entries[se++] = 0;                             /* argv NULL */
    stack_entries[se++] = path_virt;                     /* envp[0] = PATH=...  */
    stack_entries[se++] = ldlib_virt;                    /* envp[1] = LD_LIBRARY_PATH */
    stack_entries[se++] = 0;                             /* envp NULL */
    /* auxv: coppie (type, value) — corrette per il dynamic linker */
    stack_entries[se++] = AT_PHDR;    stack_entries[se++] = phdr_va;      /* phdr reali */
    stack_entries[se++] = AT_PHENT;   stack_entries[se++] = eh->e_phentsize;
    stack_entries[se++] = AT_PHNUM;   stack_entries[se++] = eh->e_phnum;
    stack_entries[se++] = AT_PAGESZ;  stack_entries[se++] = 4096;
    stack_entries[se++] = AT_ENTRY;   stack_entries[se++] = eh->e_entry;  /* entry programma */
    if (at_base) { stack_entries[se++] = AT_BASE; stack_entries[se++] = at_base; }
    stack_entries[se++] = AT_RANDOM;  stack_entries[se++] = random_virt;
    stack_entries[se++] = AT_UID;     stack_entries[se++] = 0;
    stack_entries[se++] = AT_EUID;    stack_entries[se++] = 0;
    stack_entries[se++] = AT_GID;     stack_entries[se++] = 0;
    stack_entries[se++] = AT_EGID;    stack_entries[se++] = 0;
    stack_entries[se++] = AT_NULL;    stack_entries[se++] = 0;

    /* RSP (= argc) 16-byte allineato; blocco scritto in AVANTI da RSP. */
    uint64_t block_off = (((uint64_t)(wr - ustack)) - (uint64_t)se * 8u) & ~15ULL;
    uint8_t *base = ustack + block_off;
    for (int i = 0; i < se; i++)
        *(uint64_t *)(base + (uint64_t)i * 8u) = stack_entries[i];

    /* 16-byte align RSP */
    uint64_t rsp_off = block_off;
    uint64_t initial_rsp = 0x40000000ULL + rsp_off;

    vmm_map_page_linux(pml4, 0x40000000ULL, v2p(ustack), 0x7);

    /* Stack aggiuntivo SOTTO 0x40000000: i programmi reali (musl/glibc) usano
     * molto piu' di 4 KB di stack.  Mappiamo 64 pagine (256 KB) verso il basso. */
    for (int i = 1; i <= 64; i++) {
        uint8_t *sp = (uint8_t *)pmm_alloc_frame();
        if (!sp) break;
        lc_memset(sp, 0, 4096);
        vmm_map_page_linux(pml4, 0x40000000ULL - (uint64_t)i * 4096u, v2p(sp), 0x7);
    }

    *pml4_out       = pml4;
    *initial_rsp_out = initial_rsp;
    /* Heap starts page-aligned above the highest segment */
    *heap_brk_out  = (highest_va + 4095u) & ~4095ULL;

    return entry_point;   /* interprete (dinamico) o programma (statico) */
}

/* ── Linux errno values ───────────────────────────────────────────────────── */
#define EPERM    1
#define ENOENT   2
#define ENOEXEC  8
#define EBADF    9
#define ECHILD  10
#define ENOMEM  12
#define EACCES  13
#define EFAULT  14
#define ENOTTY  25
#define ENOSYS  38
#define ENOTSUP 95

#define LXERR(e)  ((uint64_t)(int64_t)(-(int64_t)(e)))

/* Linux open flags */
#define LX_O_RDONLY  0
#define LX_O_WRONLY  1
#define LX_O_RDWR    2
#define LX_O_CREAT   0100
#define LX_O_TRUNC   01000
#define LX_O_APPEND  02000

/* Linux mmap flags */
#define LX_PROT_NONE  0
#define LX_PROT_READ  1
#define LX_PROT_WRITE 2
#define LX_MAP_SHARED    0x01
#define LX_MAP_PRIVATE   0x02
#define LX_MAP_FIXED     0x10
#define LX_MAP_ANON      0x20

/* Linux seek */
#define LX_SEEK_SET 0
#define LX_SEEK_CUR 1
#define LX_SEEK_END 2

/* Linux arch_prctl ops */
#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

/* Linux syscall numbers (x86-64) */
#define SYS_LX_READ         0
#define SYS_LX_WRITE        1
#define SYS_LX_OPEN         2
#define SYS_LX_CLOSE        3
#define SYS_LX_PIPE        22
#define SYS_LX_DUP         32
#define SYS_LX_DUP2        33
#define SYS_LX_DUP3       292
#define SYS_LX_PIPE2      293
#define SYS_LX_STAT         4
#define SYS_LX_FSTAT        5
#define SYS_LX_LSTAT        6
#define SYS_LX_LSEEK        8
#define SYS_LX_MMAP        9
#define SYS_LX_MPROTECT    10
#define SYS_LX_MUNMAP      11
#define SYS_LX_BRK         12
#define SYS_LX_IOCTL       16
#define SYS_LX_WRITEV      20
#define SYS_LX_READV       19
#define SYS_LX_PREAD64     17
#define SYS_LX_PWRITE64    18
#define SYS_LX_ACCESS      21
#define SYS_LX_NANOSLEEP   35
#define SYS_LX_GETPID      39
#define SYS_LX_RT_SIGACTION   13
#define SYS_LX_RT_SIGPROCMASK 14
#define SYS_LX_RT_SIGRETURN   15
#define SYS_LX_GETPPID     110
#define SYS_LX_CLONE       56
#define SYS_LX_FORK        57
#define SYS_LX_VFORK       58
#define SYS_LX_EXECVE      59
#define SYS_LX_WAIT4       61
#define SYS_LX_FUTEX       202
#define SYS_LX_POLL          7
#define SYS_LX_PPOLL       271
#define SYS_LX_SELECT       23
#define SYS_LX_PSELECT6    270
#define SYS_LX_SCHED_YIELD  24
#define SYS_LX_SYSINFO      99
#define SYS_LX_GETRANDOM   318
/* poll/select events */
#define LX_POLLIN   0x001
#define LX_POLLOUT  0x004
#define LX_CLONE_VM        0x00000100u
#define LX_CLONE_SETTLS         0x00080000u
#define LX_CLONE_PARENT_SETTID  0x00100000u
#define LX_CLONE_CHILD_CLEARTID 0x00200000u

/* Contesto utente esposto da linux_syscall_entry (isr_stubs.asm). */
extern uint64_t linux_syscall_user_rip;
extern uint64_t linux_syscall_user_rflags;
extern uint64_t linux_syscall_user_rsp;
extern uint64_t linux_syscall_kstack_top;
extern uint64_t lx_saved_regs[15];   /* stato registri utente (ordine POPALL) */
/* Loader ELF Linux (definito sopra). */
#define SYS_LX_SOCKET      41
#define SYS_LX_CONNECT     42
#define SYS_LX_SENDTO      44
#define SYS_LX_RECVFROM    45
#define SYS_LX_SENDMSG     46
#define SYS_LX_RECVMSG     47
#define SYS_LX_SHUTDOWN    48
#define SYS_LX_BIND        49
#define SYS_LX_SETSOCKOPT  54
#define SYS_LX_GETSOCKOPT  55
#define SYS_LX_EXIT        60
#define SYS_LX_UNAME       63
#define SYS_LX_FCNTL       72
#define SYS_LX_GETDENTS    78
#define SYS_LX_GETCWD      79
#define SYS_LX_CHDIR       80
#define SYS_LX_MKDIR       83
#define SYS_LX_UNLINK      87
#define SYS_LX_READLINK    89
#define SYS_LX_CHMOD       90
#define SYS_LX_GETUID      102
#define SYS_LX_GETGID      104
#define SYS_LX_GETEUID     107
#define SYS_LX_GETEGID     108
#define SYS_LX_GETTID      186
#define SYS_LX_KILL        62
#define SYS_LX_TKILL       200
#define SYS_LX_GETDENTS64  217
#define SYS_LX_GETGROUPS   115
#define SYS_LX_SET_TID_ADDR 218
#define SYS_LX_CLOCK_GETTIME 228
#define SYS_LX_EXIT_GROUP  231
#define SYS_LX_TGKILL      234
#define SYS_LX_OPENAT      257
#define SYS_LX_MKDIRAT     258
#define SYS_LX_NEWFSTATAT  262
#define SYS_LX_SET_ROBUST_LIST 273
#define SYS_LX_ARCH_PRCTL  158
#define SYS_LX_PRLIMIT64   302

/* AT_FDCWD */
#define LX_AT_FDCWD  ((uint64_t)(int64_t)-100)

/* ── Minimal struct stat for fstat/stat ──────────────────────────────────── */
typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t __pad0;
    uint64_t st_rdev;
    int64_t  st_size;
    int64_t  st_blksize;
    int64_t  st_blocks;
    uint64_t st_atime_sec, st_atime_nsec;
    uint64_t st_mtime_sec, st_mtime_nsec;
    uint64_t st_ctime_sec, st_ctime_nsec;
    int64_t  _pad_unused[3];
} lx_stat_t;

/* ── utsname ─────────────────────────────────────────────────────────────── */
typedef struct {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
} lx_utsname_t;

/* ── iovec ───────────────────────────────────────────────────────────────── */
typedef struct { uint64_t iov_base; uint64_t iov_len; } lx_iovec_t;

/* ── timespec ────────────────────────────────────────────────────────────── */
typedef struct { int64_t tv_sec; int64_t tv_nsec; } lx_timespec_t;

/* ── dirent64 ────────────────────────────────────────────────────────────── */
typedef struct {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[256];
} __attribute__((packed)) lx_dirent64_t;

/* ── Helper: write string to VGA/terminal ────────────────────────────────── */
static void lx_write_stdout(const char *buf, uint64_t len) {
    for (uint64_t i = 0; i < len; i++) vga_putchar(buf[i]);
}

/* Prontezza di un fd per poll/select (semplificata). */
static short lx_fd_ready(uint64_t fd, short events);   /* fwd (usa g_pipes) */

/* ── Pipe: read/write bloccanti su buffer circolare condiviso ───────────────
 * Il blocco usa `sti; hlt` (come la futex): il task cede la CPU al timer, lo
 * scheduler fa girare l'altra estremità, e al risveglio ricontrolla.          */
static int64_t lx_pipe_read(lx_pipe_t *p, char *buf, uint64_t cnt) {
    if (cnt == 0) return 0;
    while (p->count == 0) {
        if (p->writers == 0) return 0;              /* EOF: nessuno scriverà più */
        task_block((uint64_t)(uintptr_t)p);         /* attesa senza polling      */
    }
    uint64_t n = cnt; if (n > p->count) n = p->count;
    for (uint64_t i = 0; i < n; i++) {
        buf[i] = (char)p->buf[p->rpos];
        p->rpos = (p->rpos + 1) % p->cap;
    }
    p->count -= (uint32_t)n;
    task_wake((uint64_t)(uintptr_t)p, 64);          /* sveglia gli scrittori in attesa di spazio */
    return (int64_t)n;
}
static int64_t lx_pipe_write(lx_pipe_t *p, const char *buf, uint64_t cnt) {
    uint64_t w = 0;
    while (w < cnt) {
        while (p->count == p->cap) {                 /* pieno: attendi il lettore */
            if (p->readers == 0) return w ? (int64_t)w : LXERR(32); /* EPIPE */
            task_block((uint64_t)(uintptr_t)p);
        }
        if (p->readers == 0) return w ? (int64_t)w : LXERR(32);
        p->buf[p->wpos] = (uint8_t)buf[w];
        p->wpos = (p->wpos + 1) % p->cap;
        p->count++; w++;
    }
    task_wake((uint64_t)(uintptr_t)p, 64);          /* sveglia i lettori in attesa di dati */
    return (int64_t)w;
}

/* Scancode PS/2 set-1 → keycode input Linux.  Per il blocco base il keycode
 * coincide con lo scancode (KEY_ESC=1, KEY_SPACE=57, …); i tasti estesi (E0,
 * frecce) hanno keycode dedicati.  Standard evdev → ogni programma li mappa.  */
static uint16_t lx_scancode_to_keycode(int sc, int ext) {
    if (ext) switch (sc) {
        case 0x48: return 103;   /* UP    */   case 0x50: return 108;  /* DOWN  */
        case 0x4B: return 105;   /* LEFT  */   case 0x4D: return 106;  /* RIGHT */
        case 0x1D: return 97;    /* RCTRL */   case 0x38: return 100;  /* RALT  */
        case 0x1C: return 96;    /* KPENTER*/  default:   return 0;
    }
    return (uint16_t)sc;         /* blocco base: keycode == scancode */
}

/* Prontezza di un fd per poll/select.  Semplificazioni: file regolari sempre
 * pronti, stdin sempre leggibile, stdout/stderr sempre scrivibili.            */
static short lx_fd_ready(uint64_t fd, short events) {
    short r = 0;
    lx_file_t *f = lx_fd_get(fd);
    if (f) {
        if (f->pipe_idx >= 0) {
            lx_pipe_t *p = &g_pipes[f->pipe_idx];
            if ((events & LX_POLLIN)  && (p->count > 0 || p->writers == 0)) r |= LX_POLLIN;
            if ((events & LX_POLLOUT) && (p->count < p->cap || p->readers == 0)) r |= LX_POLLOUT;
        } else {
            if (events & LX_POLLIN)  r |= LX_POLLIN;      /* file: sempre pronto */
            if (events & LX_POLLOUT) r |= LX_POLLOUT;
        }
    } else if (fd == 0) {
        if (events & LX_POLLIN)  r |= LX_POLLIN;          /* stdin (semplificato) */
    } else if (fd == 1 || fd == 2) {
        if (events & LX_POLLOUT) r |= LX_POLLOUT;
    }
    return r;
}

/* ── Helper: path resolution (cwd-relative) ─────────────────────────────── */
static void lx_resolve(const char *path, char out[256]) {
    char tmp[256]; int ti = 0;
    if (path[0] == '/') {
        while (ti < 255 && path[ti]) { tmp[ti] = path[ti]; ti++; }
    } else {
        const char *cwd = task_getcwd();
        while (ti < 250 && cwd[ti]) { tmp[ti] = cwd[ti]; ti++; }
        if (ti > 0 && tmp[ti-1] != '/') tmp[ti++] = '/';
        for (int i = 0; ti < 255 && path[i]; i++) tmp[ti++] = path[i];
    }
    tmp[ti] = '\0';
    /* Normalizza: split su '/', gestisci "." e ".." (es. "/mnt/." → "/mnt"). */
    char segs[24][64]; int nseg = 0;
    const char *p = tmp;
    while (*p) {
        if (*p == '/') { p++; continue; }
        char seg[64]; int si = 0;
        while (*p && *p != '/' && si < 63) seg[si++] = *p++;
        seg[si] = '\0';
        if (si == 1 && seg[0] == '.') continue;
        if (si == 2 && seg[0] == '.' && seg[1] == '.') { if (nseg > 0) nseg--; continue; }
        if (nseg < 24) { for (int k = 0; k <= si; k++) segs[nseg][k] = seg[k]; nseg++; }
    }
    int oi = 0;
    for (int i = 0; i < nseg && oi < 254; i++) {
        out[oi++] = '/';
        for (int k = 0; segs[i][k] && oi < 255; k++) out[oi++] = segs[i][k];
    }
    if (oi == 0) { out[0] = '/'; out[1] = '\0'; } else out[oi] = '\0';
}

/* ── Helper: allocate anonymous pages for mmap ───────────────────────────── */
/* ── Allocatore mmap PER-PROCESSO (keyed per cr3) ───────────────────────────
 * I thread condividono l'address space (cr3) ma hanno heap_brk separati; usare
 * heap_brk per l'mmap farebbe collidere gli mmap dei thread.  Un cursore per
 * cr3 (condiviso dai thread di un processo) dà regioni distinte.  Fork copia il
 * cursore del padre; execve lo resetta (vedi hook).                           */
#define LX_MMAP_BASE   0xB0000000ULL
#define LX_MMAP_SLOTS  16
static struct { uint64_t cr3, next; } g_mmap[LX_MMAP_SLOTS];

static uint64_t *lx_mmap_slot(uint64_t cr3) {
    for (int i = 0; i < LX_MMAP_SLOTS; i++) if (g_mmap[i].cr3 == cr3) return &g_mmap[i].next;
    for (int i = 0; i < LX_MMAP_SLOTS; i++) if (!g_mmap[i].cr3) {
        g_mmap[i].cr3 = cr3; g_mmap[i].next = LX_MMAP_BASE; return &g_mmap[i].next;
    }
    return NULL;
}
/* Hook: fork copia il cursore, execve lo resetta. */
void lx_mmap_fork(uint64_t parent_cr3, uint64_t child_cr3) {
    uint64_t *p = lx_mmap_slot(parent_cr3), *c = lx_mmap_slot(child_cr3);
    if (p && c) *c = *p;
}
void lx_mmap_reset(uint64_t cr3) {
    uint64_t *s = lx_mmap_slot(cr3); if (s) *s = LX_MMAP_BASE;
}

static uint64_t lx_mmap_anon(uint64_t hint, uint64_t len) {
    uint32_t nf = (uint32_t)((len + 4095) / 4096);
    uint64_t cr3 = task_get_cr3();

    if (hint) {
        /* mmap con indirizzo fisso: mappa subito frame azzerati. */
        uint8_t *frames = (uint8_t *)pmm_alloc_frames(nf);
        if (!frames) return LXERR(ENOMEM);
        lc_memset(frames, 0, (uint64_t)nf * 4096);
        uint64_t vaddr = hint & ~4095ULL;
        uint64_t *pml4 = (uint64_t *)p2v(cr3);
        for (uint32_t i = 0; i < nf; i++)
            vmm_map_page_linux(pml4, vaddr + (uint64_t)i * 4096,
                               v2p(frames) + (uint64_t)i * 4096, 0x7);
        return vaddr;
    }

    /* Demand paging: riserva l'intervallo virtuale nell'arena mmap ma NON
     * alloca frame.  Le pagine vengono allocate/azzerate al primo accesso da
     * lx_demand_fault() (vedi il gestore #PF).  Vantaggi: mmap istantanea,
     * niente RAM per pagine mai toccate, mapping sparsi grandi.               */
    uint64_t *slot = lx_mmap_slot(cr3);
    if (!slot) return LXERR(ENOMEM);
    uint64_t vaddr = *slot;
    *slot += (uint64_t)nf * 4096;                 /* riserva (cursore per cr3) */
    return vaddr;
}

/* ── lx_demand_fault ─────────────────────────────────────────────────────────
 * Gestisce una #PF NON-present su un indirizzo dell'arena mmap anonima riservata
 * lazy: alloca una pagina azzerata e la mappa.  Ritorna 1 se gestita.         */
int lx_demand_fault(uint64_t vaddr) {
    if (vaddr < LX_MMAP_BASE) return 0;
    uint64_t cr3 = task_get_cr3();
    for (int i = 0; i < LX_MMAP_SLOTS; i++) {
        if (g_mmap[i].cr3 != cr3) continue;
        if (vaddr >= g_mmap[i].next) return 0;    /* oltre la parte riservata   */
        uint8_t *f = (uint8_t *)pmm_alloc_frame();
        if (!f) return 0;
        lc_memset(f, 0, 4096);
        vmm_map_page_linux((uint64_t *)p2v(cr3), vaddr & ~4095ULL, v2p(f), 0x7);
        return 1;
    }
    return 0;
}

/* ── linux_syscall_c_handler ─────────────────────────────────────────────── */
/* ── Segnali POSIX (delivery reale + rt_sigreturn) ──────────────────────────
 * Storage handler per-processo (chiave = cr3).  Alla consegna costruiamo sullo
 * stack utente un rt_sigframe compatibile con l'ABI Linux x86-64 e reindirizziamo
 * l'esecuzione all'handler; al ritorno il trampolino (sa_restorer) chiama
 * rt_sigreturn che ripristina il contesto interrotto.                         */
#define LX_NSIG 64
typedef struct {
    uint64_t cr3;
    uint64_t handler[LX_NSIG];   /* 0=SIG_DFL, 1=SIG_IGN, altro=indirizzo       */
    uint64_t mask[LX_NSIG];      /* sa_mask per handler (non ancora applicata)  */
    uint64_t restorer;           /* sa_restorer (trampolino, comune)            */
} lx_sigtab_t;
static lx_sigtab_t g_sigtab[16];

static lx_sigtab_t *lx_sig_find(uint64_t cr3, int alloc) {
    for (int i = 0; i < 16; i++) if (g_sigtab[i].cr3 == cr3) return &g_sigtab[i];
    if (!alloc) return 0;
    for (int i = 0; i < 16; i++)
        if (g_sigtab[i].cr3 == 0) { g_sigtab[i].cr3 = cr3; return &g_sigtab[i]; }
    return 0;
}

/* Chiamata da idt.c (Ctrl+C): il processo ha un handler per `signo`? */
int lx_process_has_handler(uint64_t cr3, int signo) {
    lx_sigtab_t *t = lx_sig_find(cr3, 0);
    return t && signo > 0 && signo < LX_NSIG && t->handler[signo] > 1;
}

void lx_sig_reset(uint64_t cr3) {          /* execve: azzera gli handler        */
    lx_sigtab_t *t = lx_sig_find(cr3, 0);
    if (t) { for (int i = 0; i < LX_NSIG; i++) { t->handler[i] = 0; t->mask[i] = 0; } t->restorer = 0; }
}

/* Frame dei registri utente sul kernel stack all'epilogo della syscall
 * (vedi isr_stubs.asm: ordine dei pop).  lx_signal_dispatch lo può modificare
 * per reindirizzare l'esecuzione all'handler.                                 */
typedef struct {
    uint64_t r9, r8, r10, rdx, rsi, rdi;
    uint64_t r15, r14, r13, r12, rbp, rbx;
    uint64_t rflags;             /* slot di r11 */
    uint64_t rip;                /* slot di rcx */
    uint64_t rsp;                /* rsp utente  */
} lx_sframe_t;

#define LX_SIGFRAME_SIZE  1024u

/* Consegna un eventuale segnale pendente costruendo il rt_sigframe.  Chiamata
 * dall'ASM dopo ogni syscall (rax = valore di ritorno della syscall).         */
void lx_signal_dispatch(lx_sframe_t *f, uint64_t rax) {
    uint64_t pend = task_get_sigpending();
    if (!pend) return;
    lx_sigtab_t *t = lx_sig_find(task_get_cr3(), 0);

    for (int s = 1; s < LX_NSIG; s++) {
        if (!(pend & (1ULL << s))) continue;
        task_clear_sigpending(s);
        uint64_t h = t ? t->handler[s] : 0;
        if (h <= 1) continue;                 /* SIG_DFL/SIG_IGN: niente handler */

        /* Costruisci il rt_sigframe sullo stack utente (sotto la red zone). */
        uint64_t sp = (f->rsp - 128 - LX_SIGFRAME_SIZE) & ~15ULL;
        for (uint32_t i = 0; i < LX_SIGFRAME_SIZE; i++) *((uint8_t *)sp + i) = 0;

        uint64_t uc = sp + 8;                 /* ucontext dopo il pretcode       */
        uint64_t mc = uc + 40;                /* uc_mcontext (offset ABI)        */
        uint64_t *g = (uint64_t *)mc;         /* gregs sigcontext x86-64         */
        g[0]=f->r8;  g[1]=f->r9;  g[2]=f->r10; g[3]=f->rflags; g[4]=f->r12;
        g[5]=f->r13; g[6]=f->r14; g[7]=f->r15; g[8]=f->rdi;    g[9]=f->rsi;
        g[10]=f->rbp; g[11]=f->rbx; g[12]=f->rdx; g[13]=rax;   g[14]=f->rip;
        g[15]=f->rsp; g[16]=f->rip; g[17]=f->rflags;

        *(uint64_t *)sp = t->restorer;        /* pretcode = trampolino rt_sigreturn */

        /* Reindirizza: handler(signum, siginfo, ucontext) con stack = frame. */
        f->rip = h;
        f->rsp = sp;
        f->rdi = (uint64_t)s;                 /* signum          */
        f->rsi = 0;                           /* siginfo (nullo) */
        f->rdx = uc;                          /* ucontext        */
        return;                               /* un segnale per volta */
    }
}

uint64_t linux_syscall_c_handler(uint64_t nr,
                                 uint64_t a1, uint64_t a2, uint64_t a3,
                                 uint64_t a4, uint64_t a5, uint64_t a6) {
    (void)a5; (void)a6;

    switch (nr) {

    /* ── read(fd, buf, count) ── */
    case SYS_LX_READ: {
        uint64_t fd  = a1;
        char    *buf = (char *)a2;
        uint64_t cnt = a3;
        lx_file_t *f = lx_fd_get(fd);
        if (f) {
            if (f->dev_type == LX_DEV_SOCK) {         /* read() su socket = recv */
                __asm__ volatile("sti");
                if (f->sock_type == 1) { int n = net_tcp_read(f->sock_conn, (uint8_t *)buf, cnt, 600u); return (n < 0) ? 0 : (uint64_t)n; }
                ip4_t sr; uint16_t sp; int n = net_udp_recv((uint8_t *)buf, cnt, &sr, &sp, 600u);
                return (n < 0) ? LXERR(11) : (uint64_t)n;
            }
            if (f->dev_type == LX_DEV_WM) {           /* display server: eventi seat */
                if (f->wm_handle < 0 || cnt < 16) return 0;
                return (uint64_t)wm_client_read_events(f->wm_handle, (uint8_t *)buf, (int)cnt);
            }
            if (f->dev_type == LX_DEV_EVDEV) {        /* evdev: struct input_event */
                if (cnt < 24) return 0;
                int ev = kb_get_rawevent();
                if (ev < 0) return LXERR(11);         /* EAGAIN: nessun evento     */
                uint8_t *ie = (uint8_t *)buf; lc_memset(ie, 0, 24);
                *(uint16_t *)(ie + 16) = 1;           /* type = EV_KEY             */
                *(uint16_t *)(ie + 18) = lx_scancode_to_keycode(ev & 0x7F,
                                                                (ev & 0x200) ? 1 : 0);
                *(int32_t  *)(ie + 20) = (ev & 0x100) ? 1 : 0;   /* press/release  */
                return 24;
            }
            if (f->pipe_idx >= 0)
                return (uint64_t)lx_pipe_read(&g_pipes[f->pipe_idx], buf, cnt);
            uint64_t avail = f->size - f->pos;
            if (cnt > avail) cnt = avail;
            if (cnt == 0) return 0;
            lc_memcpy(buf, f->data + f->pos, cnt);
            f->pos += cnt;
            return cnt;
        }
        if (fd == 0) {                          /* stdin di default: tastiera   */
            if (cnt == 0) return 0;
            int ch = kb_getchar();
            if (ch < 0) return 0;
            buf[0] = (char)ch;
            return 1;
        }
        return LXERR(EBADF);
    }

    /* ── write(fd, buf, count) ── */
    case SYS_LX_WRITE: {
        uint64_t    fd  = a1;
        const char *buf = (const char *)a2;
        uint64_t    cnt = a3;
        lx_file_t *f = lx_fd_get(fd);
        if (f) {
            if (f->dev_type == LX_DEV_SOCK) {         /* write() su socket = send */
                if (f->sock_type == 1) { int n = net_tcp_write(f->sock_conn, (const uint8_t *)buf, (uint32_t)cnt); return (n <= 0) ? LXERR(32) : (uint64_t)cnt; }
                __asm__ volatile("sti");
                int n = net_udp_sendto(f->sock_dip, f->sock_dport, (const uint8_t *)buf, (uint32_t)cnt);
                return (n < 0) ? LXERR(5) : (uint64_t)n;
            }
            if (f->pipe_idx >= 0)
                return (uint64_t)lx_pipe_write(&g_pipes[f->pipe_idx], buf, cnt);
            if (!f->writable) return LXERR(EBADF);
            uint64_t space = f->wbuf_cap - f->wbuf_len;
            if (cnt > space) cnt = space;
            lc_memcpy(f->wbuf + f->wbuf_len, buf, cnt);
            f->wbuf_len += (uint32_t)cnt;
            return cnt;
        }
        if (fd == 1 || fd == 2) {               /* stdout/stderr di default     */
            lx_write_stdout(buf, cnt);
            return cnt;
        }
        return LXERR(EBADF);
    }

    /* ── open(path, flags, mode) ── */
    case SYS_LX_OPEN:
    case SYS_LX_OPENAT: {
        const char *path = (const char *)(nr == SYS_LX_OPENAT ? a2 : a1);
        uint64_t flags   =  (nr == SYS_LX_OPENAT ? a3 : a2);
        if (nr == SYS_LX_OPENAT && a1 != LX_AT_FDCWD) return LXERR(EBADF);

        char rpath[256];
        lx_resolve(path, rpath);

        /* /etc/resolv.conf sintetico → il resolver DNS di musl usa il nameserver
         * ottenuto via DHCP (g_net_dns), senza bisogno di un file su disco. */
        if (lc_strcmp(rpath, "/etc/resolv.conf") == 0) {
            static char resolv[48];
            uint32_t d = g_net_dns; int p = 0;
            for (const char *s = "nameserver "; *s; s++) resolv[p++] = *s;
            for (int sh = 24; sh >= 0; sh -= 8) {
                int oct = (int)((d >> sh) & 0xFFu);
                if (oct >= 100) resolv[p++] = (char)('0' + oct / 100);
                if (oct >= 10)  resolv[p++] = (char)('0' + (oct / 10) % 10);
                resolv[p++] = (char)('0' + oct % 10);
                if (sh) resolv[p++] = '.';
            }
            resolv[p++] = '\n'; resolv[p] = 0;
            int oidx = lx_ofd_alloc();
            if (oidx < 0) return LXERR(ENOMEM);
            lx_files[oidx].data = (const uint8_t *)resolv;
            lx_files[oidx].size = (uint64_t)p;
            lx_files[oidx].pos  = 0;
            int fd = lx_fd_install(oidx);
            if (fd < 0) { lx_ofd_release(oidx); return LXERR(24); }
            return (uint64_t)fd;
        }

        /* Device speciali: framebuffer e input (interfacce standard Linux). */
        {
            int dt = 0;
            if (lc_strcmp(rpath, "/dev/fb0") == 0) dt = LX_DEV_FB;
            else if (lc_strcmp(rpath, "/dev/input/event0") == 0) dt = LX_DEV_EVDEV;
            else if (lc_strcmp(rpath, "/dev/wm") == 0) dt = LX_DEV_WM;  /* display server */
            if (dt) {
                int oidx = lx_ofd_alloc();
                if (oidx < 0) return LXERR(ENOMEM);
                lx_files[oidx].dev_type = (uint8_t)dt;
                lx_files[oidx].wm_handle = -1;
                int fd = lx_fd_install(oidx);
                if (fd < 0) { lx_ofd_release(oidx); return LXERR(24); }
                return (uint64_t)fd;
            }
        }

        int slot = -1;
        for (int i = 0; i < LX_MAX_FDS; i++) {
            if (!lx_files[i].used) { slot = i; break; }
        }
        if (slot < 0) return LXERR(ENOMEM);

        lx_file_t *f = &lx_files[slot];
        lc_memset(f, 0, sizeof(*f));
        f->pipe_idx = -1;

        int wronly = (flags & LX_O_WRONLY) || (flags & LX_O_RDWR);
        if (wronly) {
            f->wbuf = (uint8_t *)kmalloc(WBUF_SZ);
            if (!f->wbuf) return LXERR(ENOMEM);
            f->wbuf_cap = WBUF_SZ;
            f->wbuf_len = 0;
            f->writable = 1;
            lc_strcpy(f->path, rpath, 128);
        } else {
            /* Read: via VFS (vede /mnt FAT32 e /data ext2).  Supporta directory
             * (fd di dir per getdents64) e file regolari.                       */
            uint32_t uid = task_getuid(), gid = task_getgid();
            int is_dir = 0; uint32_t vsz = 0;
            if (vfs2_stat(rpath, &vsz, &is_dir, uid, gid)) {
                if (is_dir) {
                    lc_strcpy(f->path, rpath, 128);
                    f->is_dir = 1; f->dir_off = 0;
                } else {
                    uint8_t *buf = (uint8_t *)krealloc_malloc((uint64_t)vsz + 1);
                    if (!buf) return LXERR(ENOMEM);
                    uint32_t rd = vsz;
                    int r = vfs2_read(rpath, buf, &rd, uid, gid);
                    if (r != 1) { krealloc_free(buf); return r == -1 ? LXERR(EACCES) : LXERR(ENOENT); }
                    buf[rd] = '\0';
                    f->data = buf; f->size = rd; f->fat_owned = 1;
                }
            } else {
                /* Fallback: FAT32 relativo (path non montati / initrd). */
                const char *fpath = rpath;
                if (rpath[0]=='/' && rpath[1]=='m' && rpath[2]=='n' &&
                    rpath[3]=='t' && rpath[4]=='/') fpath = rpath + 4;
                uint32_t fsz = 0;
                if (!fat32_stat(fpath, &fsz, NULL)) return LXERR(ENOENT);
                uint8_t *buf = (uint8_t *)krealloc_malloc((uint64_t)fsz + 1);
                if (!buf) return LXERR(ENOMEM);
                uint32_t rd = fsz;
                if (!fat32_read(fpath, buf, &rd)) { krealloc_free(buf); return LXERR(ENOENT); }
                buf[rd] = '\0';
                f->data = buf; f->size = rd; f->fat_owned = 1;
            }
        }
        f->used = 1; f->refcount = 1;
        int newfd = lx_fd_install(slot);
        if (newfd < 0) { lx_ofd_release(slot); return LXERR(ENOMEM); }
        return (uint64_t)newfd;
    }

    /* ── close(fd) ── */
    case SYS_LX_CLOSE: {
        uint64_t fd = a1;
        lx_fdtab_t *t = lx_fdtab(task_get_cr3(), 0);
        if (!t || fd >= LX_NFD) return (fd < LX_FD_MIN) ? 0 : LXERR(EBADF);
        int idx = t->map[fd];
        t->map[fd] = -1;                       /* libera lo slot fd            */
        if (idx < 0) return (fd < LX_FD_MIN) ? 0 : LXERR(EBADF);
        lx_ofd_release(idx);                   /* flush/free all'ultimo rif.   */
        return 0;
    }

    /* ── pipe(fds[2]) / pipe2 ── crea una pipe: fds[0]=lettura, fds[1]=scrittura */
    case SYS_LX_PIPE:
    case SYS_LX_PIPE2: {
        int *ufds = (int *)a1;
        int pi = -1;
        for (int i = 0; i < LX_MAX_PIPES; i++)
            if (!g_pipes[i].buf && g_pipes[i].readers == 0 && g_pipes[i].writers == 0) { pi = i; break; }
        if (pi < 0) return LXERR(ENOMEM);
        uint8_t *pb = (uint8_t *)kmalloc(WBUF_SZ);
        if (!pb) return LXERR(ENOMEM);
        lc_memset(&g_pipes[pi], 0, sizeof(g_pipes[pi]));
        g_pipes[pi].buf = pb; g_pipes[pi].cap = WBUF_SZ;
        g_pipes[pi].readers = 1; g_pipes[pi].writers = 1;

        int orr = lx_ofd_alloc(), oww = lx_ofd_alloc();
        if (orr < 0 || oww < 0) { kfree(pb); lc_memset(&g_pipes[pi], 0, sizeof(g_pipes[pi]));
                                  if (orr>=0) lx_files[orr].used=0; if (oww>=0) lx_files[oww].used=0;
                                  return LXERR(ENOMEM); }
        lx_files[orr].pipe_idx = pi; lx_files[orr].pipe_write = 0;
        lx_files[oww].pipe_idx = pi; lx_files[oww].pipe_write = 1;
        int fdr = lx_fd_install(orr), fdw = lx_fd_install(oww);
        if (fdr < 0 || fdw < 0) { lx_ofd_release(orr); lx_ofd_release(oww); return LXERR(24); /*EMFILE*/ }
        ufds[0] = fdr; ufds[1] = fdw;
        return 0;
    }

    /* ── dup(oldfd) → fd libero più basso ── */
    case SYS_LX_DUP: {
        int idx = lx_fd_idx(a1);
        if (idx < 0) return LXERR(EBADF);
        int nf = lx_fd_install(idx);
        if (nf < 0) return LXERR(24);          /* EMFILE */
        lx_ofd_ref(idx);
        return (uint64_t)nf;
    }

    /* ── dup2(oldfd, newfd) / dup3 ── newfd riferisce lo stesso OFD di oldfd ── */
    case SYS_LX_DUP2:
    case SYS_LX_DUP3: {
        int idx = lx_fd_idx(a1);
        if (idx < 0) return LXERR(EBADF);
        uint64_t newfd = a2;
        if (newfd >= LX_NFD) return LXERR(EBADF);
        if (newfd == a1) return newfd;
        lx_fdtab_t *t = lx_fdtab(task_get_cr3(), 1);
        if (!t) return LXERR(ENOMEM);
        if (t->map[newfd] >= 0) lx_ofd_release(t->map[newfd]);   /* chiudi il vecchio */
        t->map[newfd] = (int16_t)idx;
        lx_ofd_ref(idx);
        return newfd;
    }

    /* ── lseek(fd, offset, whence) ── */
    case SYS_LX_LSEEK: {
        uint64_t  fd     = a1;
        int64_t   offset = (int64_t)a2;
        uint64_t  whence = a3;
        lx_file_t *f = lx_fd_get(fd);
        if (!f) return LXERR(EBADF);
        int64_t newpos;
        if (whence == LX_SEEK_SET)       newpos = offset;
        else if (whence == LX_SEEK_CUR)  newpos = (int64_t)f->pos + offset;
        else if (whence == LX_SEEK_END)  newpos = (int64_t)f->size + offset;
        else return LXERR(EBADF);
        if (newpos < 0) newpos = 0;
        if ((uint64_t)newpos > f->size) newpos = (int64_t)f->size;
        f->pos = (uint64_t)newpos;
        return (uint64_t)newpos;
    }

    /* ── stat / fstat / lstat ── */
    case SYS_LX_STAT:
    case SYS_LX_LSTAT:
    case SYS_LX_FSTAT: {
        lx_stat_t *st = (lx_stat_t *)a2;
        uint64_t   fd = a1;
        uint64_t   sz = 0;
        int        isdir = 0;
        if (nr == SYS_LX_FSTAT) {
            lx_file_t *f = lx_fd_get(fd);
            if (f && f->pipe_idx >= 0) {           /* pipe → S_IFIFO            */
                lc_memset(st, 0, sizeof(*st));
                st->st_mode = 0x1180;              /* S_IFIFO | 0600           */
                return 0;
            }
            if (fd == 0 || fd == 1 || fd == 2) {   /* console → S_IFCHR        */
                lc_memset(st, 0, sizeof(*st));
                st->st_mode = 0x2190;              /* S_IFCHR | 0600           */
                return 0;
            }
            if (!f) return LXERR(EBADF);
            sz = f->size; isdir = f->is_dir;
        } else {
            const char *path = (const char *)a1;
            char rp[256]; lx_resolve(path, rp);
            uint32_t vsz = 0; int id = 0;
            if (vfs2_stat(rp, &vsz, &id, task_getuid(), task_getgid())) {
                sz = vsz; isdir = id;
            } else {
                const char *fp = rp;
                if (rp[0]=='/' && rp[1]=='m' && rp[2]=='n' &&
                    rp[3]=='t' && rp[4]=='/') fp = rp + 4;
                uint32_t fsz32 = 0;
                if (!fat32_stat(fp, &fsz32, NULL)) return LXERR(ENOENT);
                sz = fsz32;
            }
        }
        lc_memset(st, 0, sizeof(*st));
        st->st_mode    = isdir ? 0x41EDu : 0x81A4u; /* S_IFDIR|0755 : S_IFREG|0644 */
        st->st_size    = (int64_t)sz;
        st->st_blksize = 4096;
        st->st_blocks  = (int64_t)((sz + 511) / 512);
        return 0;
    }

    /* ── mmap ── */
    case SYS_LX_MMAP: {
        /* a1=addr, a2=len, a3=prot, a4=flags, a5=fd(-1 for anon), a6=offset */
        uint64_t hint  = a1;
        uint64_t len   = a2;
        uint64_t flags = a4;
        uint64_t fd    = a5;
        uint64_t foff  = a6;

        /* ── mmap di /dev/fb0: mappa i frame FISICI del framebuffer nell'utente
         * (condivisi, non una copia) → il programma disegna direttamente sullo
         * schermo; l'idle loop presenta g_fb→host.  Interfaccia fbdev standard. */
        {
            lx_file_t *fbf = lx_fd_get(fd);
            if (fbf && fbf->dev_type == LX_DEV_FB && fb_ready()) {
                uint64_t phys = fb_phys();
                uint32_t nf = (uint32_t)((len + 4095) / 4096);
                uint64_t cr3 = task_get_cr3();
                uint64_t *slot = lx_mmap_slot(cr3);
                if (!slot) return LXERR(ENOMEM);
                uint64_t vaddr = *slot;
                *slot += (uint64_t)nf * 4096;
                uint64_t *pml4 = (uint64_t *)p2v(cr3);
                for (uint32_t i = 0; i < nf; i++)
                    vmm_map_page_linux(pml4, vaddr + (uint64_t)i * 4096,
                                       phys + (uint64_t)i * 4096, 0x7);
                fb_set_user_mapped(1);
                return vaddr;
            }
        }

        /* ── mmap di /dev/wm: mappa il buffer RGBA della finestra client. ── */
        {
            lx_file_t *wf = lx_fd_get(fd);
            if (wf && wf->dev_type == LX_DEV_WM && wf->wm_handle >= 0) {
                uint64_t phys = wm_client_phys(wf->wm_handle);
                uint32_t bsz  = wm_client_bufsize(wf->wm_handle);
                if (!phys || !bsz) return LXERR(ENOMEM);
                uint32_t nf = (uint32_t)((bsz + 4095) / 4096);
                uint64_t cr3 = task_get_cr3();
                uint64_t *slot = lx_mmap_slot(cr3);
                if (!slot) return LXERR(ENOMEM);
                uint64_t vaddr = *slot; *slot += (uint64_t)nf * 4096;
                uint64_t *pml4 = (uint64_t *)p2v(cr3);
                for (uint32_t i = 0; i < nf; i++)
                    vmm_map_page_linux(pml4, vaddr + (uint64_t)i * 4096,
                                       phys + (uint64_t)i * 4096, 0x7);
                return vaddr;
            }
        }

        if (flags & LX_MAP_ANON) return lx_mmap_anon(hint, len);

        /* ── File-backed mmap ────────────────────────────────────────────────
         * Necessario al dynamic linker per caricare le librerie .so (mmap dei
         * segmenti PT_LOAD, spesso con MAP_FIXED).  Mappiamo pagine azzerate e
         * vi copiamo il contenuto del file [foff, foff+len).                  */
        lx_file_t *f = lx_fd_get(fd);
        if (!f || !f->data) return lx_mmap_anon(hint, len);   /* fallback zeros */

        uint64_t vaddr;
        if ((flags & LX_MAP_FIXED) && hint) {
            /* Indirizzo esatto: mappa (sovrascrivendo) pagine fresche. */
            vaddr = hint & ~4095ULL;
            uint32_t nf = (uint32_t)((len + 4095) / 4096);
            uint8_t *frames = (uint8_t *)pmm_alloc_frames(nf);
            if (!frames) return LXERR(ENOMEM);
            lc_memset(frames, 0, (uint64_t)nf * 4096);
            uint64_t *pml4 = (uint64_t *)p2v(task_get_cr3());
            for (uint32_t i = 0; i < nf; i++)
                vmm_map_page_linux(pml4, vaddr + (uint64_t)i * 4096,
                                   v2p(frames) + (uint64_t)i * 4096, 0x7);
        } else {
            vaddr = lx_mmap_anon(0, len);            /* alloca al cursore */
            if ((int64_t)vaddr < 0) return vaddr;
        }
        /* Copia il contenuto del file nella regione mappata (bounded). */
        uint64_t copy = len;
        if (foff >= f->size) copy = 0;
        else if (foff + copy > f->size) copy = f->size - foff;
        if (copy) lc_memcpy((void *)vaddr, f->data + foff, copy);
        return vaddr;
    }

    /* ── munmap: no-op (we don't track individual regions yet) ── */
    case SYS_LX_MUNMAP:
    case SYS_LX_MPROTECT:
        return 0;

    /* ── brk ── */
    case SYS_LX_BRK: {
        uint64_t addr = a1;
        uint64_t cur  = task_get_heap_brk();
        if (addr == 0 || addr <= cur) return cur;
        /* Map new pages */
        uint64_t *pml4 = (uint64_t *)p2v(task_get_cr3());
        while (cur < addr) {
            uint8_t *f = (uint8_t *)pmm_alloc_frame();
            if (!f) break;
            lc_memset(f, 0, 4096);
            vmm_map_page_linux(pml4, cur, v2p(f), 0x7);
            cur += 4096;
            task_advance_heap_brk(4096);
        }
        return task_get_heap_brk();
    }

    /* ── arch_prctl ── */
    case SYS_LX_ARCH_PRCTL: {
        uint64_t op   = a1;
        uint64_t addr = a2;
        if (op == ARCH_SET_FS) {
            wrmsr(0xC0000100u, addr);   /* MSR_FS_BASE */
            task_set_fs_base(addr);     /* aggiorna anche il task: fork/switch  */
            return 0;
        }
        if (op == ARCH_GET_FS) {
            *(uint64_t *)addr = rdmsr(0xC0000100u);
            return 0;
        }
        if (op == ARCH_SET_GS) {
            wrmsr(0xC0000101u, addr); /* MSR_GS_BASE */
            return 0;
        }
        return LXERR(ENOSYS);
    }

    /* ── ioctl: stub everything as ENOTTY ── */
    /* ── Socket (ABI Linux) sul net stack nativo — TCP e UDP ────────────────── */
    case SYS_LX_SOCKET: {
        if (a1 != 2) return LXERR(97);               /* solo AF_INET (EAFNOSUPPORT) */
        int st = ((a2 & 0xFFu) == 1) ? 1 : (((a2 & 0xFFu) == 2) ? 2 : 0);
        if (!st) return LXERR(22);                   /* EINVAL */
        int oidx = lx_ofd_alloc();
        if (oidx < 0) return LXERR(ENOMEM);
        lx_files[oidx].dev_type   = LX_DEV_SOCK;
        lx_files[oidx].sock_type  = (uint8_t)st;
        lx_files[oidx].sock_conn  = -1;
        lx_files[oidx].sock_dip   = 0;
        lx_files[oidx].sock_dport = 0;
        if (st == 2) net_udp_open();
        int fd = lx_fd_install(oidx);
        if (fd < 0) { lx_ofd_release(oidx); return LXERR(24); }
        return (uint64_t)fd;
    }
    case SYS_LX_CONNECT: {
        lx_file_t *f = lx_fd_get(a1);
        if (!f || f->dev_type != LX_DEV_SOCK) return LXERR(EBADF);
        const uint8_t *sa = (const uint8_t *)a2;
        if (!sa) return LXERR(EFAULT);
        f->sock_dport = (uint16_t)((sa[2] << 8) | sa[3]);
        f->sock_dip   = ((uint32_t)sa[4] << 24) | ((uint32_t)sa[5] << 16) |
                        ((uint32_t)sa[6] << 8) | sa[7];
        if (f->sock_type == 1) {                     /* TCP: handshake bloccante */
            __asm__ volatile("sti");
            f->sock_conn = net_tcp_open(f->sock_dip, f->sock_dport);
            if (f->sock_conn < 0) return LXERR(111);  /* ECONNREFUSED */
        }
        return 0;
    }
    case SYS_LX_SENDTO: {
        lx_file_t *f = lx_fd_get(a1);
        if (!f || f->dev_type != LX_DEV_SOCK) return LXERR(EBADF);
        const uint8_t *buf = (const uint8_t *)a2; uint32_t len = (uint32_t)a3;
        if (f->sock_type == 1) {                     /* TCP */
            int n = net_tcp_write(f->sock_conn, buf, len);
            return (n <= 0) ? LXERR(32) : (uint64_t)len; /* byte inviati (EPIPE se non conn.) */
        }
        uint32_t dip = f->sock_dip; uint16_t dport = f->sock_dport;
        if (a5) { const uint8_t *sa = (const uint8_t *)a5;   /* dest esplicito */
                  dport = (uint16_t)((sa[2] << 8) | sa[3]);
                  dip = ((uint32_t)sa[4]<<24)|((uint32_t)sa[5]<<16)|((uint32_t)sa[6]<<8)|sa[7]; }
        __asm__ volatile("sti");
        int n = net_udp_sendto(dip, dport, buf, len);
        return (n < 0) ? LXERR(5) : (uint64_t)n;      /* EIO */
    }
    case SYS_LX_RECVFROM: {
        lx_file_t *f = lx_fd_get(a1);
        if (!f || f->dev_type != LX_DEV_SOCK) return LXERR(EBADF);
        uint8_t *buf = (uint8_t *)a2; uint32_t len = (uint32_t)a3;
        __asm__ volatile("sti");
        if (f->sock_type == 1) {                     /* TCP */
            int n = net_tcp_read(f->sock_conn, buf, len, 600u);   /* ~6 s */
            return (n < 0) ? 0 : (uint64_t)n;        /* connessione chiusa → EOF */
        }
        ip4_t src = 0; uint16_t sport = 0;
        int n = net_udp_recv(buf, len, &src, &sport, 600u);
        if (n < 0) return LXERR(11);                 /* EAGAIN (timeout) */
        if (a5) { uint8_t *sa = (uint8_t *)a5; lc_memset(sa, 0, 16);
                  sa[0] = 2; sa[2] = (uint8_t)(sport >> 8); sa[3] = (uint8_t)sport;
                  sa[4]=(uint8_t)(src>>24); sa[5]=(uint8_t)(src>>16);
                  sa[6]=(uint8_t)(src>>8); sa[7]=(uint8_t)src; }
        return (uint64_t)n;
    }
    /* recvmsg/sendmsg: usati dal resolver DNS di musl (scatter/gather iovec). */
    case SYS_LX_RECVMSG: {
        lx_file_t *f = lx_fd_get(a1);
        if (!f || f->dev_type != LX_DEV_SOCK) return LXERR(EBADF);
        struct lx_msghdr { void *name; uint32_t namelen; uint32_t _p; void *iov;
                           uint64_t iovlen; void *ctrl; uint64_t ctrllen; int flags; } *mh
                         = (struct lx_msghdr *)a2;
        if (!mh) return LXERR(EFAULT);
        struct lx_iovec { uint8_t *base; uint64_t len; } *iov = (struct lx_iovec *)mh->iov;
        __asm__ volatile("sti");
        uint8_t tmp[2048]; ip4_t src = 0; uint16_t sport = 0; int n;
        if (f->sock_type == 1) n = net_tcp_read(f->sock_conn, tmp, sizeof(tmp), 600u);
        else                   n = net_udp_recv(tmp, sizeof(tmp), &src, &sport, 600u);
        if (n < 0) return (f->sock_type == 1) ? 0 : LXERR(11);
        uint32_t off = 0;
        for (uint64_t i = 0; i < mh->iovlen && off < (uint32_t)n; i++) {
            uint32_t c = (uint32_t)iov[i].len; if (c > (uint32_t)n - off) c = (uint32_t)n - off;
            for (uint32_t j = 0; j < c; j++) iov[i].base[j] = tmp[off + j];
            off += c;
        }
        if (mh->name && mh->namelen >= 16) {
            uint8_t *sa = (uint8_t *)mh->name; lc_memset(sa, 0, 16);
            sa[0] = 2; sa[2] = (uint8_t)(sport >> 8); sa[3] = (uint8_t)sport;
            sa[4]=(uint8_t)(src>>24); sa[5]=(uint8_t)(src>>16);
            sa[6]=(uint8_t)(src>>8);  sa[7]=(uint8_t)src;
            mh->namelen = 16;
        }
        return (uint64_t)off;
    }
    case SYS_LX_SENDMSG: {
        lx_file_t *f = lx_fd_get(a1);
        if (!f || f->dev_type != LX_DEV_SOCK) return LXERR(EBADF);
        struct lx_msghdr { void *name; uint32_t namelen; uint32_t _p; void *iov;
                           uint64_t iovlen; void *ctrl; uint64_t ctrllen; int flags; } *mh
                         = (struct lx_msghdr *)a2;
        if (!mh) return LXERR(EFAULT);
        struct lx_iovec { uint8_t *base; uint64_t len; } *iov = (struct lx_iovec *)mh->iov;
        uint8_t tmp[2048]; uint32_t tot = 0;
        for (uint64_t i = 0; i < mh->iovlen && tot < sizeof(tmp); i++) {
            uint32_t c = (uint32_t)iov[i].len; if (c > sizeof(tmp) - tot) c = sizeof(tmp) - tot;
            for (uint32_t j = 0; j < c; j++) tmp[tot + j] = iov[i].base[j];
            tot += c;
        }
        if (f->sock_type == 1) { int n = net_tcp_write(f->sock_conn, tmp, tot); return (n <= 0) ? LXERR(32) : (uint64_t)tot; }
        uint32_t dip = f->sock_dip; uint16_t dport = f->sock_dport;
        if (mh->name) { const uint8_t *sa = (const uint8_t *)mh->name;
                        dport = (uint16_t)((sa[2] << 8) | sa[3]);
                        dip = ((uint32_t)sa[4]<<24)|((uint32_t)sa[5]<<16)|((uint32_t)sa[6]<<8)|sa[7]; }
        __asm__ volatile("sti");
        int n = net_udp_sendto(dip, dport, tmp, tot);
        return (n < 0) ? LXERR(5) : (uint64_t)tot;
    }
    case SYS_LX_SETSOCKOPT:
    case SYS_LX_GETSOCKOPT:
    case SYS_LX_BIND:
    case SYS_LX_SHUTDOWN:
        return 0;                                    /* stub sufficiente */

    case SYS_LX_IOCTL: {
        lx_file_t *f = lx_fd_get(a1);
        if (f && f->dev_type == LX_DEV_WM) {         /* display server /dev/wm  */
            if (a2 == 0x5700u) {                     /* WM_CREATE {w,h,title}   */
                struct { uint32_t w, h; char title[64]; } *cr = (void *)a3;
                if (f->wm_handle >= 0) return LXERR(22);   /* EINVAL: già creata */
                int h = wm_client_create(cr->w, cr->h, cr->title);
                if (h < 0) return LXERR(ENOMEM);
                f->wm_handle = h;
                return 0;
            }
            if (a2 == 0x5701u) {                     /* WM_PRESENT (commit)     */
                if (f->wm_handle < 0) return LXERR(22);
                wm_client_present(f->wm_handle);
                return 0;
            }
            return LXERR(ENOTTY);
        }
        if (f && f->dev_type == LX_DEV_FB) {         /* ioctl framebuffer fbdev */
            if (a2 == 0x4600u) {                     /* FBIOGET_VSCREENINFO     */
                uint32_t *v = (uint32_t *)a3;
                lc_memset(v, 0, 160);
                v[0] = fb_width();  v[1] = fb_height();      /* xres, yres        */
                v[2] = fb_width();  v[3] = fb_height();      /* *_virtual         */
                v[6] = fb_bpp();                             /* bits_per_pixel    */
                v[8]  = fb_rpos();  v[9]  = fb_rsz();         /* red offset/len    */
                v[11] = fb_gpos();  v[12] = fb_gsz();         /* green             */
                v[14] = fb_bpos();  v[15] = fb_bsz();         /* blue              */
                return 0;
            }
            if (a2 == 0x4602u) {                     /* FBIOGET_FSCREENINFO     */
                uint8_t *fx = (uint8_t *)a3;
                lc_memset(fx, 0, 80);
                fx[0]='f'; fx[1]='b';                        /* id[16]="fb"       */
                *(uint64_t *)(fx + 16) = fb_phys();          /* smem_start        */
                *(uint32_t *)(fx + 24) = fb_size();          /* smem_len          */
                *(uint32_t *)(fx + 48) = fb_pitch();         /* line_length       */
                return 0;
            }
            if (a2 == 0x4680u) {                     /* FBIO_PRESENT (HyenaOS):  */
                /* l'app dichiara la regione dirty {x,y,w,h} e la presenta subito
                 * → trasferimento parziale (economico) invece di full-screen.  */
                const uint32_t *r = (const uint32_t *)a3;
                virtgpu_flush_rect(r[0], r[1], r[2], r[3]);
                fb_set_app_present(1);               /* l'idle loop non presenta più */
                return 0;
            }
            return 0;
        }
        return LXERR(ENOTTY);
    }

    /* ── writev(fd, iov, iovcnt) ── */
    case SYS_LX_WRITEV: {
        uint64_t     fd    = a1;
        lx_iovec_t  *iov   = (lx_iovec_t *)a2;
        uint64_t     iovcnt = a3;
        uint64_t total = 0;
        for (uint64_t i = 0; i < iovcnt; i++) {
            if (!iov[i].iov_base || !iov[i].iov_len) continue;
            linux_syscall_c_handler(SYS_LX_WRITE, fd,
                                    iov[i].iov_base, iov[i].iov_len,
                                    0, 0, 0);
            total += iov[i].iov_len;
        }
        return total;
    }

    /* ── readv(fd, iov, iovcnt): usato dalla stdio di musl (fread!) ── */
    case SYS_LX_READV: {
        uint64_t     fd     = a1;
        lx_iovec_t  *iov    = (lx_iovec_t *)a2;
        uint64_t     iovcnt = a3;
        int64_t total = 0;
        for (uint64_t i = 0; i < iovcnt; i++) {
            if (!iov[i].iov_base || !iov[i].iov_len) continue;
            int64_t n = (int64_t)linux_syscall_c_handler(SYS_LX_READ, fd,
                            (uint64_t)iov[i].iov_base, iov[i].iov_len, 0, 0, 0);
            if (n < 0) return total ? (uint64_t)total : (uint64_t)n;
            total += n;
            if ((uint64_t)n < iov[i].iov_len) break;      /* short read (EOF)      */
        }
        return (uint64_t)total;
    }

    /* ── pread64/pwrite64(fd, buf, cnt, off): I/O a un offset senza muovere pos ── */
    case SYS_LX_PREAD64: {
        char *buf = (char *)a2; uint64_t cnt = a3, off = a4;
        lx_file_t *f = lx_fd_get(a1);
        if (!f || f->pipe_idx >= 0 || f->dev_type) return LXERR(EBADF);
        if (off >= f->size) return 0;
        uint64_t avail = f->size - off; if (cnt > avail) cnt = avail;
        lc_memcpy(buf, f->data + off, cnt);
        return cnt;
    }
    case SYS_LX_PWRITE64: {
        const char *buf = (const char *)a2; uint64_t cnt = a3;
        lx_file_t *f = lx_fd_get(a1);
        if (!f || !f->writable) return LXERR(EBADF);
        uint64_t space = f->wbuf_cap - f->wbuf_len; if (cnt > space) cnt = space;
        lc_memcpy(f->wbuf + f->wbuf_len, buf, cnt); f->wbuf_len += (uint32_t)cnt;
        return cnt;
    }

    /* ── access: check if file exists ── */
    case SYS_LX_ACCESS: {
        const char *path = (const char *)a1;
        char rp[256]; lx_resolve(path, rp);
        const char *fp = rp;
        if (rp[0]=='/' && rp[1]=='m' && rp[2]=='n' &&
            rp[3]=='t' && rp[4]=='/') fp = rp + 4;
        uint32_t fsz = 0;
        return fat32_stat(fp, &fsz, NULL) ? 0 : LXERR(ENOENT);
    }

    /* ── nanosleep: stub (yield) ── */
    case SYS_LX_NANOSLEEP: {
        /* Dorme davvero cedendo la CPU: il task si mette in attesa fino allo
         * scadere del tempo → gli altri task (e l'idle loop che presenta il
         * framebuffer) girano.  Granularità = 1 tick (10ms @100Hz).           */
        const uint64_t *ts = (const uint64_t *)a1;   /* struct timespec {sec,nsec} */
        if (!ts) return 0;
        uint64_t ns = ts[0] * 1000000000ull + ts[1];
        uint64_t ticks = ns / 10000000ull;
        if (ticks == 0) return 0;                    /* < 10ms: non vale la pena  */
        uint32_t start = timer_ticks;
        while ((uint32_t)(timer_ticks - start) < ticks)
            __asm__ volatile("sti; hlt; cli");
        return 0;
    }

    /* ── getpid / gettid ── */
    case SYS_LX_GETPID:
    case SYS_LX_GETTID:
        return (uint64_t)task_current_id();

    /* ── getuid / geteuid / getgid / getegid → 0 (root) ── */
    case SYS_LX_GETUID: case SYS_LX_GETEUID:
    case SYS_LX_GETGID: case SYS_LX_GETEGID:
        return 0;

    /* ── uname ── */
    case SYS_LX_UNAME: {
        lx_utsname_t *u = (lx_utsname_t *)a1;
        if (!u) return LXERR(EFAULT);
        lc_memset(u, 0, sizeof(*u));
        lc_strcpy(u->sysname,    "HyenaOS",  65);
        lc_strcpy(u->nodename,   "hyena",    65);
        lc_strcpy(u->release,    "1.0.0",    65);
        lc_strcpy(u->version,    "#1 HyenaOS", 65);
        lc_strcpy(u->machine,    "x86_64",   65);
        lc_strcpy(u->domainname, "(none)",   65);
        return 0;
    }

    /* ── getcwd ── */
    case SYS_LX_GETCWD: {
        char    *buf = (char *)a1;
        uint64_t sz  = a2;
        const char *cwd = task_getcwd();
        uint64_t len = lc_strlen(cwd) + 1;
        if (len > sz) return LXERR(ENOENT);
        lc_memcpy(buf, cwd, len);
        return (uint64_t)buf;
    }

    /* ── chdir ── */
    case SYS_LX_CHDIR: {
        const char *path = (const char *)a1;
        task_setcwd(path);
        return 0;
    }

    /* ── mkdir / mkdirat ── */
    case SYS_LX_MKDIR:
    case SYS_LX_MKDIRAT: {
        const char *path = (const char *)(nr == SYS_LX_MKDIRAT ? a2 : a1);
        char rp[256]; lx_resolve(path, rp);
        const char *fp = rp;
        if (rp[0]=='/' && rp[1]=='m' && rp[2]=='n' &&
            rp[3]=='t' && rp[4]=='/') fp = rp + 4;
        return fat32_mkdir(fp) ? 0 : LXERR(EACCES);
    }

    /* ── unlink ── */
    case SYS_LX_UNLINK: {
        const char *path = (const char *)a1;
        char rp[256]; lx_resolve(path, rp);
        const char *fp = rp;
        if (rp[0]=='/' && rp[1]=='m' && rp[2]=='n' &&
            rp[3]=='t' && rp[4]=='/') fp = rp + 4;
        return fat32_remove(fp) ? 0 : LXERR(ENOENT);
    }

    /* ── readlink: return EINVAL (no symlinks) ── */
    case SYS_LX_READLINK:
        return LXERR(ENOENT);

    /* ── clock_gettime ── */
    case SYS_LX_CLOCK_GETTIME: {
        lx_timespec_t *ts = (lx_timespec_t *)a2;
        if (!ts) return LXERR(EFAULT);
        uint64_t wall = net_get_time();
        if (wall > 0) {
            ts->tv_sec  = (int64_t)wall;
            ts->tv_nsec = 0;
        } else {
            ts->tv_sec  = (int64_t)(timer_ticks / 100u);
            ts->tv_nsec = (int64_t)(timer_ticks % 100u) * 10000000LL;
        }
        return 0;
    }

    /* ── fcntl: stub ── */
    case SYS_LX_FCNTL:
        return 0;

    /* ── set_tid_address, set_robust_list: no-op ── */
    case SYS_LX_SET_TID_ADDR:
        return (uint64_t)task_current_id();
    case SYS_LX_SET_ROBUST_LIST:
        return 0;

    /* ── prlimit64: stub ── */
    case SYS_LX_PRLIMIT64:
        return 0;

    /* ── kill / tgkill / tkill: solleva il segnale sul task corrente. ──
     * raise()/abort() mirano al thread chiamante; la consegna avviene al
     * ritorno di questa syscall (lx_signal_dispatch).  tgkill: sig=a3;
     * tkill/kill: sig=a2.                                                  */
    case SYS_LX_TGKILL:
        task_raise_signal(task_current_id(), (int)a3);
        return 0;
    case SYS_LX_TKILL:
    case SYS_LX_KILL:
        task_raise_signal(task_current_id(), (int)a2);
        return 0;

    /* ── exit / exit_group ── */
    case SYS_LX_EXIT:
    case SYS_LX_EXIT_GROUP:
        task_set_exit_code((uint32_t)a1);
        task_exit();
        /* unreachable */
        return 0;

    case SYS_LX_GETDENTS64: {
        lx_file_t *f = lx_fd_get(a1);
        if (!f || !f->is_dir) return LXERR(EBADF);
        if (f->dir_off) return 0;                 /* già enumerata → EOF        */
        g_gd_buf = (uint8_t *)a2; g_gd_cap = (uint32_t)a3; g_gd_len = 0; g_gd_ino = 1;
        vfs2_readdir(f->path, gd_cb, task_getuid(), task_getgid());
        f->dir_off = 1;
        return g_gd_len;
    }

    case SYS_LX_GETGROUPS:
        return 0;                                 /* nessun gruppo supplementare */

    /* ── futex(uaddr, op, val, …) ── sincronizzazione thread (mutex, join) ──
     * FUTEX_WAIT(0): attende finché *uaddr == val, cedendo la CPU (sti;hlt →
     * il timer preempta e schedula gli altri thread).  FUTEX_WAKE(1): no-op,
     * i waiter fanno polling (spin cooperativo, corretto anche se non ottimale).*/
    case SYS_LX_FUTEX: {
        volatile int *uaddr = (volatile int *)a1;
        int op = (int)(a2 & 0x7f);                /* togli FUTEX_PRIVATE_FLAG   */
        if (op == 0) {                            /* FUTEX_WAIT                 */
            int val = (int)a3;
            /* Blocca finché *uaddr cambia (svegliato da FUTEX_WAKE).  Niente
             * polling: il task va in TASK_BLOCKED e non consuma CPU. */
            while (*uaddr == val)
                task_block((uint64_t)(uintptr_t)uaddr);
            return 0;
        }
        if (op == 1) {                            /* FUTEX_WAKE                 */
            int cnt = (int)a3;                    /* quanti waiter svegliare    */
            if (cnt <= 0) cnt = 1;
            return (uint64_t)(uint32_t)task_wake((uint64_t)(uintptr_t)uaddr, cnt);
        }
        return 0;                                 /* altri op: no-op            */
    }

    /* ── rt_sigaction: registra l'handler del segnale (per-processo). ──
     * struct k_sigaction { void(*handler); ulong flags; void(*restorer); ulong mask } */
    case SYS_LX_RT_SIGACTION: {
        int sig = (int)a1;
        if (sig <= 0 || sig >= LX_NSIG) return LXERR(22);   /* EINVAL */
        lx_sigtab_t *t = lx_sig_find(task_get_cr3(), 1);
        if (!t) return LXERR(ENOMEM);
        if (a3) {                                  /* oldact                      */
            uint64_t *o = (uint64_t *)a3;
            o[0] = t->handler[sig]; o[1] = 0; o[2] = t->restorer; o[3] = t->mask[sig];
        }
        if (a2) {                                  /* newact                      */
            const uint64_t *act = (const uint64_t *)a2;
            t->handler[sig] = act[0];
            if (act[2]) t->restorer = act[2];      /* sa_restorer (trampolino)    */
            t->mask[sig] = act[3];
        }
        return 0;
    }

    /* ── rt_sigreturn: ripristina il contesto salvato nel rt_sigframe. ──
     * All'ingresso rsp utente = &ucontext; uc_mcontext = rsp+40.  Riscriviamo
     * i registri salvati sul kernel stack (offset da linux_syscall_kstack_top,
     * vedi isr_stubs.asm) così l'epilogo/iretq riprende il codice interrotto.  */
    case SYS_LX_RT_SIGRETURN: {
        uint64_t ktop = linux_syscall_kstack_top;
        uint64_t user_rsp = *(uint64_t *)(ktop - 8);
        const uint64_t *g = (const uint64_t *)(user_rsp + 40);   /* gregs        */
        *(uint64_t *)(ktop - 112) = g[0];    /* r8  */
        *(uint64_t *)(ktop - 120) = g[1];    /* r9  */
        *(uint64_t *)(ktop - 104) = g[2];    /* r10 */
        *(uint64_t *)(ktop - 48)  = g[4];    /* r12 */
        *(uint64_t *)(ktop - 56)  = g[5];    /* r13 */
        *(uint64_t *)(ktop - 64)  = g[6];    /* r14 */
        *(uint64_t *)(ktop - 72)  = g[7];    /* r15 */
        *(uint64_t *)(ktop - 80)  = g[8];    /* rdi */
        *(uint64_t *)(ktop - 88)  = g[9];    /* rsi */
        *(uint64_t *)(ktop - 40)  = g[10];   /* rbp */
        *(uint64_t *)(ktop - 32)  = g[11];   /* rbx */
        *(uint64_t *)(ktop - 96)  = g[12];   /* rdx */
        *(uint64_t *)(ktop - 8)   = g[15];   /* rsp */
        *(uint64_t *)(ktop - 16)  = g[16];   /* rip */
        *(uint64_t *)(ktop - 24)  = g[17];   /* rflags */
        return g[13];                        /* rax (risultato interrotto)        */
    }

    case SYS_LX_RT_SIGPROCMASK:
        return 0;                                  /* mask non ancora applicata   */
    case SYS_LX_GETPPID:
        return 1;                                 /* ppid fittizio (init)        */

    /* ── fork / vfork / clone (fork-like) ── */
    case SYS_LX_FORK:
    case SYS_LX_VFORK:
    case SYS_LX_CLONE: {
        /* clone(flags=a1, stack=a2, ptid=a3, ctid=a4, tls=a5).
         * Se CLONE_VM con stack proprio → THREAD (address space condiviso). */
        if ((a1 & LX_CLONE_VM) && a2) {
            uint64_t tls  = (a1 & LX_CLONE_SETTLS)  ? a5 : 0;
            uint64_t ctid = (a1 & LX_CLONE_CHILD_CLEARTID) ? a4 : 0;
            int32_t tid = task_create_thread(linux_syscall_user_rip,
                                             linux_syscall_user_rflags,
                                             a2, task_get_cr3(), lx_saved_regs,
                                             tls, ctid);
            if (tid < 0) return LXERR(ENOMEM);
            if (a1 & LX_CLONE_PARENT_SETTID) *(volatile int *)a3 = tid;
            return (uint64_t)(uint32_t)tid;
        }
        /* altrimenti: fork (copia dell'address space) */
        uint64_t *cpml4 = vmm_clone_pml4((uint64_t *)p2v(task_get_cr3()));
        if (!cpml4) return LXERR(ENOMEM);
        int32_t cid = task_create_fork_child(linux_syscall_user_rip,
                                             linux_syscall_user_rflags,
                                             linux_syscall_user_rsp, cpml4,
                                             lx_saved_regs);
        if (cid < 0) return LXERR(ENOMEM);
        lx_mmap_fork(task_get_cr3(), v2p(cpml4));   /* eredita il cursore mmap */
        lx_fdtab_fork(task_get_cr3(), v2p(cpml4));   /* eredita i file descriptor */
        task_set_linux_compat(cid);
        return (uint64_t)(uint32_t)cid;
    }

    /* ── execve(path, argv, envp) ── */
    case SYS_LX_EXECVE: {
        const char *path = (const char *)a1;
        const char *const *uargv = (const char *const *)a2;
        if (!path || !path[0]) return LXERR(ENOENT);

        /* Copia argv dallo spazio utente corrente in buffer kernel. */
        static char eargbuf[2048];
        static const char *eargv[16];
        int eargc = 0; uint32_t ep = 0;
        if (uargv) {
            for (; eargc < 15 && uargv[eargc]; eargc++) {
                const char *s = uargv[eargc]; uint32_t st = ep;
                while (*s && ep < sizeof(eargbuf) - 1) eargbuf[ep++] = *s++;
                eargbuf[ep++] = '\0';
                eargv[eargc] = &eargbuf[st];
            }
        }
        if (eargc == 0) {                          /* almeno argv[0] = path */
            uint32_t st = ep; const char *s = path;
            while (*s && ep < sizeof(eargbuf) - 1) eargbuf[ep++] = *s++;
            eargbuf[ep++] = '\0'; eargv[eargc++] = &eargbuf[st];
        }
        eargv[eargc] = NULL;

        /* Trova il binario: VFS (/mnt, /data) → initrd. */
        char rpath[256]; lx_resolve(path, rpath);
        uint8_t *fbuf = NULL; const uint8_t *data = NULL; uint64_t size = 0;
        uint32_t vsz = 0; int id = 0;
        if (vfs2_stat(rpath, &vsz, &id, task_getuid(), task_getgid()) && !id && vsz) {
            fbuf = (uint8_t *)kmalloc(vsz);
            if (fbuf) {
                uint32_t rd = vsz;
                if (vfs2_read(rpath, fbuf, &rd, task_getuid(), task_getgid()) == 1) {
                    data = fbuf; size = rd;
                } else { kfree(fbuf); fbuf = NULL; }
            }
        }
        if (!data) { uint64_t s2 = 0; data = vfs_open(path, &s2); size = s2; }  /* initrd */
        if (!data) return LXERR(ENOENT);

        uint64_t *npml4 = NULL, entry = 0, nrsp = 0, brk = 0;
        entry = elf_load_linux(data, size, &npml4, eargc, eargv, &nrsp, &brk);
        if (fbuf) kfree(fbuf);
        if (!entry || !npml4) return LXERR(ENOEXEC);

        uint64_t old_cr3 = task_get_cr3();
        task_update_exec(v2p(npml4), brk);
        lx_mmap_reset(v2p(npml4));                 /* nuovo processo: cursore mmap da capo */
        lx_sig_reset(v2p(npml4));                  /* exec azzera gli handler dei segnali  */
        lx_fdtab_exec(old_cr3, v2p(npml4));        /* i fd sopravvivono all'exec           */
        __asm__ volatile("mov %0, %%cr3" :: "r"(v2p(npml4)) : "memory");

        /* Redirige il ritorno del syscall al nuovo entry: patcha RIP/RFLAGS
         * salvati sul kernel stack Linux + nuovo RSP utente. */
        /* Redirige il ritorno del syscall.  Layout del kernel stack (per-task)
         * salvato all'ingresso: [ktop-8]=user RSP, [ktop-16]=user RIP,
         * [ktop-24]=user RFLAGS.  L'iretq li userà. */
        uint64_t ktop = linux_syscall_kstack_top;
        *(uint64_t *)(ktop - 8)  = nrsp;           /* user RSP (per-task)         */
        *(uint64_t *)(ktop - 16) = entry;          /* user RIP  (popato in rcx)   */
        *(uint64_t *)(ktop - 24) = 0x202u;         /* user RFLAGS (popato in r11) */
        return 0;
    }

    /* ── wait4(pid, wstatus, options, rusage) ── */
    case SYS_LX_WAIT4: {
        int32_t pid = (int32_t)a1;
        int    *wst = (int *)a2;
        uint32_t code = 0;
        if (pid <= 0) {                            /* wait(-1): un figlio qualsiasi */
            int32_t got = task_wait_any(&code);
            if (got < 0) return LXERR(ECHILD);
            if (wst) *wst = (int)((code & 0xffu) << 8);
            return (uint64_t)(uint32_t)got;
        }
        code = task_wait((uint32_t)pid);
        if (wst) *wst = (int)((code & 0xffu) << 8);/* WIFEXITED + exit code       */
        return (uint64_t)(uint32_t)pid;
    }

    /* ── poll / ppoll: attende prontezza su un insieme di fd ── */
    case SYS_LX_POLL:
    case SYS_LX_PPOLL: {
        struct pf { int fd; short events; short revents; } *pfd = (struct pf *)a1;
        uint64_t nfds = a2;
        int64_t tmo = -1;                          /* tick, -1 = infinito         */
        if (nr == SYS_LX_POLL) { int ms = (int)a3; tmo = (ms < 0) ? -1 : ms / 10; }
        else if (a3) { const uint64_t *ts = (const uint64_t *)a3;
                       tmo = (int64_t)((ts[0]*1000 + ts[1]/1000000) / 10); }
        uint32_t start = timer_ticks;
        for (;;) {
            int ready = 0;
            for (uint64_t i = 0; i < nfds; i++) {
                pfd[i].revents = lx_fd_ready((uint64_t)pfd[i].fd, pfd[i].events);
                if (pfd[i].revents) ready++;
            }
            if (ready) return (uint64_t)(uint32_t)ready;
            if (tmo == 0) return 0;
            if (tmo > 0 && (uint32_t)(timer_ticks - start) >= (uint32_t)tmo) return 0;
            __asm__ volatile("sti; hlt; cli");
        }
    }

    /* ── select / pselect6 (fd_set = array di uint64, un bit per fd) ── */
    case SYS_LX_SELECT:
    case SYS_LX_PSELECT6: {
        int nfds = (int)a1;
        uint64_t *rfds = (uint64_t *)a2, *wfds = (uint64_t *)a3;
        int64_t tmo = -1;
        if (a5) { const uint64_t *tv = (const uint64_t *)a5;
                  uint64_t us = (nr == SYS_LX_SELECT) ? (tv[0]*1000000 + tv[1])
                                                      : (tv[0]*1000000 + tv[1]/1000);
                  tmo = (int64_t)(us / 10000); }
        if (nfds < 0) nfds = 0; if (nfds > 1024) nfds = 1024;
        int words = (nfds + 63) / 64;
        uint32_t start = timer_ticks;
        for (;;) {
            uint64_t rout[16] = {0}, wout[16] = {0}; int ready = 0;
            for (int fd = 0; fd < nfds; fd++) {
                int w = fd >> 6, b = fd & 63;
                int wr = rfds && (rfds[w] & (1ULL << b));
                int ww = wfds && (wfds[w] & (1ULL << b));
                if (!wr && !ww) continue;
                short rv = lx_fd_ready((uint64_t)fd,
                                       (short)((wr?LX_POLLIN:0) | (ww?LX_POLLOUT:0)));
                if (rv & LX_POLLIN)  { rout[w] |= (1ULL<<b); ready++; }
                if (rv & LX_POLLOUT) { wout[w] |= (1ULL<<b); ready++; }
            }
            if (ready) {
                if (rfds) for (int i=0;i<words;i++) rfds[i]=rout[i];
                if (wfds) for (int i=0;i<words;i++) wfds[i]=wout[i];
                return (uint64_t)(uint32_t)ready;
            }
            if (tmo == 0 || (tmo > 0 && (uint32_t)(timer_ticks-start) >= (uint32_t)tmo)) {
                if (rfds) for (int i=0;i<words;i++) rfds[i]=0;
                if (wfds) for (int i=0;i<words;i++) wfds[i]=0;
                return 0;
            }
            __asm__ volatile("sti; hlt; cli");
        }
    }

    case SYS_LX_SCHED_YIELD:
        __asm__ volatile("sti; hlt; cli");         /* cede la CPU per un tick     */
        return 0;

    case SYS_LX_SYSINFO: {
        char *si = (char *)a1;
        if (si) {
            lc_memset(si, 0, 128);
            *(uint64_t *)(si + 0)   = timer_ticks / 100;               /* uptime (s) */
            *(uint64_t *)(si + 32)  = pmm_get_total() * 4096ULL;       /* totalram   */
            *(uint64_t *)(si + 40)  = pmm_get_free()  * 4096ULL;       /* freeram    */
            *(uint32_t *)(si + 112) = 1;                               /* mem_unit   */
        }
        return 0;
    }

    case SYS_LX_GETRANDOM: {
        uint8_t *buf = (uint8_t *)a1; uint64_t len = a2;
        static uint64_t st = 0x9E3779B97F4A7C15ULL;
        for (uint64_t i = 0; i < len; i++) {
            st ^= st << 13; st ^= st >> 7; st ^= st << 17;             /* xorshift64 */
            st += (uint64_t)timer_ticks + i + 0x2545F4914F6CDD1DULL;
            buf[i] = (uint8_t)(st >> 33);
        }
        return (uint64_t)len;
    }

    default:
        return LXERR(ENOSYS);
    }
}
