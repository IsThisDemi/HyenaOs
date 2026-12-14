/* exec.c — program loading for ARM64 (Linux ELF ABI).
 *
 * Loads static Linux AArch64 executables (ET_EXEC, and static-PIE ET_DYN at a
 * fixed bias) into a NEW address space and builds the initial stack expected
 * by libc: argc | argv[] | NULL | envp[] | NULL | auxv | strings.
 * "#!" scripts are run through their interpreter; dynamically linked programs
 * (PT_INTERP) are loaded together with their ELF interpreter (ld-musl). */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern struct mm *mm_create(void);
extern void  mm_destroy(struct mm *);
extern int   mm_add_anon(struct mm *, uint64_t, uint64_t);
extern void  mm_sync_icache(uint64_t, uint64_t);
extern void  proc_set_brk(struct mm *, uint64_t);
extern void  task_set_mm(void *);
extern void *task_mm(void);
extern int   vfs2_stat_full(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);
extern int   vfs2_read(const char *, uint8_t *, uint32_t *, uint32_t, uint32_t);

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Ehdr;
typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Phdr;
#define PT_LOAD 1
#define PT_INTERP 3
#define EM_AARCH64 183
#define PIE_BIAS 0x0000005555550000ull

static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }

int elf_is_linux(const uint8_t *d, uint64_t size) {
    if (!d || size < sizeof(Ehdr)) return 0;
    const Ehdr *e = (const Ehdr *)d;
    if (e->e_ident[0] != 0x7F || e->e_ident[1] != 'E' || e->e_ident[2] != 'L' || e->e_ident[3] != 'F') return 0;
    if (e->e_ident[4] != 2 || e->e_machine != EM_AARCH64) return 0;
    return e->e_type == 2 || e->e_type == 3;
}

/* Reads a whole file into a new kernel buffer. */
/* Reads a program (or its interpreter) that `cr` may execute. */
static uint8_t *read_exec(const char *path, const cred_t *cr, uint64_t *size_out, long *err) {
    uint16_t mode, fu, fg; uint32_t size;
    if (!vfs2_stat_full(path, &mode, &fu, &fg, &size)) { *err = -2; return 0; }
    if ((mode & 0xF000) == 0x4000) { *err = -13; return 0; }
    long se = cr->euid ? cred_path_search(path) : 0;
    if (se) { *err = se; return 0; }
    if (!cred_may(cr, mode, fu, fg, 1)) { *err = -13; return 0; }
    uint8_t *buf = kmalloc(size ? size : 1);
    if (!buf) { *err = -12; return 0; }
    vnode_t *v = vnode_get(path, size);                  /* through the page cache */
    if (!v) { kfree(buf); *err = -12; return 0; }
    uint64_t got = (uint64_t)vnode_read(v, 0, buf, size);
    vnode_put(v);
    *size_out = got;
    return buf;
}
static const cred_t k_root_cred;
uint8_t *exec_read_file(const char *path, uint64_t *size_out, long *err) {
    return read_exec(path, proc_current() ? &proc_current()->cred : &k_root_cred, size_out, err);
}

/* Copies the PT_LOAD segments of an ELF image into `mm` (the current
 * address space) at `bias`.  Returns 0 or -errno; reports the highest mapped
 * address and the run-time address of the program headers. */
static long load_segments(struct mm *mm, const uint8_t *data, uint64_t size, uint64_t bias,
                          uint64_t *end_out, uint64_t *phdr_out) {
    const Ehdr *eh = (const Ehdr *)data;
    const Phdr *ph = (const Phdr *)(data + eh->e_phoff);
    uint64_t end = 0, phdr_va = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t va = ph[i].p_vaddr + bias;
        if (ph[i].p_filesz > ph[i].p_memsz || ph[i].p_offset + ph[i].p_filesz > size ||
            va + ph[i].p_memsz >= USER_STACK_TOP - USER_STACK_SIZE) return -8;
        if (!mm_add_anon(mm, va, va + ph[i].p_memsz)) return -12;
        uint8_t *dst = (uint8_t *)(uintptr_t)va;
        const uint8_t *src = data + ph[i].p_offset;
        for (uint64_t k = 0; k < ph[i].p_filesz; k++) dst[k] = src[k];
        for (uint64_t k = ph[i].p_filesz; k < ph[i].p_memsz; k++) dst[k] = 0;   /* .bss */
        if (ph[i].p_flags & 1) mm_sync_icache(va, ph[i].p_filesz);
        if (va + ph[i].p_memsz > end) end = va + ph[i].p_memsz;
        if (!phdr_va && eh->e_phoff >= ph[i].p_offset && eh->e_phoff < ph[i].p_offset + ph[i].p_filesz)
            phdr_va = va + (eh->e_phoff - ph[i].p_offset);
    }
    if (!end) return -8;
    /* Segment permissions, applied once all are filled in (they were written
     * through a writable mapping).  A page two segments share gets both. */
    extern long mm_protect_current(uint64_t, uint64_t, int);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t s0 = (ph[i].p_vaddr + bias) & ~4095ull, e0 = (ph[i].p_vaddr + bias + ph[i].p_memsz + 4095) & ~4095ull;
        for (uint64_t pg = s0; pg < e0; pg += 4096) {
            int prot = 0;
            for (int j = 0; j < eh->e_phnum; j++) {
                if (ph[j].p_type != PT_LOAD) continue;
                uint64_t s1 = (ph[j].p_vaddr + bias) & ~4095ull, e1 = (ph[j].p_vaddr + bias + ph[j].p_memsz + 4095) & ~4095ull;
                if (pg >= s1 && pg < e1)
                    prot |= ((ph[j].p_flags & 4) ? 1 : 0) | ((ph[j].p_flags & 2) ? 2 : 0) | ((ph[j].p_flags & 1) ? 4 : 0);
            }
            uint64_t run = pg;                                    /* extend over pages with the same result */
            while (run + 4096 < e0) {
                int p2 = 0;
                for (int j = 0; j < eh->e_phnum; j++) {
                    if (ph[j].p_type != PT_LOAD) continue;
                    uint64_t s1 = (ph[j].p_vaddr + bias) & ~4095ull, e1 = (ph[j].p_vaddr + bias + ph[j].p_memsz + 4095) & ~4095ull;
                    if (run + 4096 >= s1 && run + 4096 < e1)
                        p2 |= ((ph[j].p_flags & 4) ? 1 : 0) | ((ph[j].p_flags & 2) ? 2 : 0) | ((ph[j].p_flags & 1) ? 4 : 0);
                }
                if (p2 != prot) break;
                run += 4096;
            }
            mm_protect_current(pg, run + 4096 - pg, prot ? prot : 1);
            pg = run;
        }
    }
    (void)mm;
    *end_out = end;
    if (phdr_out) *phdr_out = phdr_va;
    return 0;
}

/* Linux AT_HWCAP bits derived from the CPU's ID registers, so that libraries
 * (musl, OpenSSL, zlib...) pick the optimized code paths the core supports. */
static uint64_t cpu_hwcap(void) {
    uint64_t isar0, pfr0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1; mrs %1, id_aa64pfr0_el1" : "=r"(isar0), "=r"(pfr0));
    #define FLD(r, s) (((r) >> (s)) & 0xF)
    uint64_t h = 0;
    if (FLD(pfr0, 16) != 0xF) { h |= 1u << 0; if (FLD(pfr0, 16) >= 1) h |= 1u << 9; }   /* FP, FPHP      */
    if (FLD(pfr0, 20) != 0xF) { h |= 1u << 1; if (FLD(pfr0, 20) >= 1) h |= 1u << 10; }  /* ASIMD, ASIMDHP */
    if (FLD(isar0, 4)  >= 1) h |= 1u << 3;                     /* AES      */
    if (FLD(isar0, 4)  >= 2) h |= 1u << 4;                     /* PMULL    */
    if (FLD(isar0, 8)  >= 1) h |= 1u << 5;                     /* SHA1     */
    if (FLD(isar0, 12) >= 1) h |= 1u << 6;                     /* SHA2     */
    if (FLD(isar0, 12) >= 2) h |= 1u << 21;                    /* SHA512   */
    if (FLD(isar0, 16) >= 1) h |= 1u << 7;                     /* CRC32    */
    if (FLD(isar0, 20) >= 2) h |= 1u << 8;                     /* ATOMICS  */
    if (FLD(isar0, 28) >= 1) h |= 1u << 12;                    /* ASIMDRDM */
    if (FLD(isar0, 32) >= 1) h |= 1u << 17;                    /* SHA3     */
    if (FLD(isar0, 44) >= 1) h |= 1u << 20;                    /* ASIMDDP  */
    if (FLD(isar0, 48) >= 1) h |= 1u << 23;                    /* ASIMDFHM */
    #undef FLD
    return h;
}

#define INTERP_BASE 0x0000004000000000ull   /* where ld.so goes (256 GB)   */

/* Loads `data` into a new address space.  argv/envp are kernel copies.
 * A dynamically linked program (PT_INTERP) is mapped together with its
 * interpreter, which then runs first: AT_BASE tells it where it lives and
 * AT_PHDR/AT_ENTRY where the program is (the same contract as Linux). */
static long load_image(const char *path, const cred_t *cr, const uint8_t *data, uint64_t size, char *const argv[], char *const envp[],
                     struct mm **mm_out, uint64_t *entry_out, uint64_t *sp_out) {
    if (!elf_is_linux(data, size)) return -8;                  /* -ENOEXEC */
    const Ehdr *eh = (const Ehdr *)data;
    if (eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(Phdr) > size) return -8;
    const Phdr *ph = (const Phdr *)(data + eh->e_phoff);

    /* the interpreter, if any, is read before the old image is replaced */
    uint8_t *interp = 0; uint64_t interp_size = 0;
    char ipath[256]; ipath[0] = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_INTERP) continue;
        uint64_t n = ph[i].p_filesz;
        if (n < 2 || n > sizeof ipath || ph[i].p_offset + n > size) return -8;
        for (uint64_t k = 0; k < n; k++) ipath[k] = (char)data[ph[i].p_offset + k];
        ipath[n - 1] = 0;
        long err = 0;
        interp = read_exec(ipath, cr, &interp_size, &err);
        if (!interp) return err == -2 ? -2 : err;              /* ENOENT like Linux */
        if (!elf_is_linux(interp, interp_size) || ((const Ehdr *)interp)->e_type != 3 ||
            ((const Ehdr *)interp)->e_phoff + (uint64_t)((const Ehdr *)interp)->e_phnum * sizeof(Phdr) > interp_size) {
            kfree(interp); return -8;
        }
        break;
    }
    uint64_t bias = (eh->e_type == 3) ? PIE_BIAS : 0;

    struct mm *mm = mm_create();
    if (!mm) { if (interp) kfree(interp); return -12; }
    task_set_mm(mm);

    uint64_t brk = 0, phdr_va = 0, ibase = 0, ientry = 0;
    long rc = load_segments(mm, data, size, bias, &brk, &phdr_va);
    extern void mm_name_range(uint64_t, uint64_t, const char *);
    if (!rc && path) mm_name_range(bias, brk, path);
    if (!rc && interp) {
        uint64_t iend;
        ibase = INTERP_BASE;
        rc = load_segments(mm, interp, interp_size, ibase, &iend, 0);
        if (!rc) mm_name_range(ibase, iend, ipath);
        ientry = ((const Ehdr *)interp)->e_entry + ibase;
    }
    if (interp) kfree(interp);
    if (rc) { task_set_mm(0); mm_destroy(mm); return rc; }
    if (!phdr_va) {                    /* headers not inside a segment: copy them */
        uint64_t len = (uint64_t)eh->e_phnum * sizeof(Phdr);
        uint64_t at = (brk + 15) & ~15ull;
        if (!mm_add_anon(mm, at, at + len)) { task_set_mm(0); mm_destroy(mm); return -12; }
        for (uint64_t k = 0; k < len; k++) ((uint8_t *)(uintptr_t)at)[k] = ((const uint8_t *)ph)[k];
        phdr_va = at; brk = at + len;
    }
    proc_set_brk(mm, brk);

    /* ── initial stack ── */
    int argc = 0, envc = 0;
    while (argv && argv[argc] && argc < 256) argc++;
    while (envp && envp[envc] && envc < 256) envc++;
    uint8_t *sp = (uint8_t *)(uintptr_t)USER_STACK_TOP;
    uint64_t *uargv = kmalloc(sizeof(uint64_t) * (uint64_t)(argc + envc + 2));
    if (!uargv) { task_set_mm(0); mm_destroy(mm); return -12; }
    for (int i = envc - 1; i >= 0; i--) { int n = slen(envp[i]) + 1; sp -= n; for (int k = 0; k < n; k++) sp[k] = (uint8_t)envp[i][k]; uargv[argc + i] = (uint64_t)(uintptr_t)sp; }
    for (int i = argc - 1; i >= 0; i--) { int n = slen(argv[i]) + 1; sp -= n; for (int k = 0; k < n; k++) sp[k] = (uint8_t)argv[i][k]; uargv[i] = (uint64_t)(uintptr_t)sp; }
    uint64_t execfn = argc ? uargv[0] : 0;
    sp = (uint8_t *)((uintptr_t)sp & ~15ull);
    sp -= 16;
    { extern void random_bytes(void *, uint64_t); random_bytes(sp, 16); }   /* AT_RANDOM: stack canary, pointer guard */
    uint64_t at_random = (uint64_t)(uintptr_t)sp;
    const char *plat = "aarch64";
    sp -= 16; for (int i = 0; i < 8; i++) sp[i] = (uint8_t)plat[i];
    uint64_t at_platform = (uint64_t)(uintptr_t)sp;

    uint64_t auxv[] = {
        6, 4096,                     /* AT_PAGESZ   */
        25, at_random,               /* AT_RANDOM   */
        3, phdr_va,                  /* AT_PHDR     */
        4, eh->e_phentsize,          /* AT_PHENT    */
        5, eh->e_phnum,              /* AT_PHNUM    */
        9, eh->e_entry + bias,       /* AT_ENTRY    */
        7, ibase,                    /* AT_BASE     */
        11, cr->uid, 12, cr->euid,   /* AT_UID AT_EUID */
        13, cr->gid, 14, cr->egid,   /* AT_GID AT_EGID */
        16, cpu_hwcap(),             /* AT_HWCAP    */
        26, 0,                       /* AT_HWCAP2   */
        17, 100,                     /* AT_CLKTCK   */
        23, cr->euid != cr->uid || cr->egid != cr->gid,   /* AT_SECURE: setuid */
        15, at_platform,             /* AT_PLATFORM */
        31, execfn,                  /* AT_EXECFN   */
        0, 0,
    };
    uint64_t nwords = 1 + (uint64_t)argc + 1 + (uint64_t)envc + 1 + sizeof auxv / 8;
    uint64_t *w = (uint64_t *)((uintptr_t)(sp - nwords * 8) & ~15ull);
    uint64_t *p = w;
    *p++ = (uint64_t)argc;
    for (int i = 0; i < argc; i++) *p++ = uargv[i];
    *p++ = 0;
    for (int i = 0; i < envc; i++) *p++ = uargv[argc + i];
    *p++ = 0;
    for (unsigned i = 0; i < sizeof auxv / 8; i++) *p++ = auxv[i];
    kfree(uargv);

    task_set_mm(0);
    *mm_out = mm;
    *entry_out = ibase ? ientry : eh->e_entry + bias;
    *sp_out = (uint64_t)(uintptr_t)w;
    return 0;
}
long exec_load_image(const uint8_t *data, uint64_t size, char *const argv[], char *const envp[],
                     struct mm **mm_out, uint64_t *entry_out, uint64_t *sp_out) {
    return load_image(0, &k_root_cred, data, size, argv, envp, mm_out, entry_out, sp_out);
}

/* The first bytes of a program (permission checks as for the whole file). */
static long read_head(const char *path, const cred_t *cr, uint8_t *buf, uint64_t max, uint64_t *got) {
    uint16_t mode, fu, fg; uint32_t size;
    if (!vfs2_stat_full(path, &mode, &fu, &fg, &size)) return -2;
    if ((mode & 0xF000) == 0x4000) return -13;
    long se = cr->euid ? cred_path_search(path) : 0;
    if (se) return se;
    if (!cred_may(cr, mode, fu, fg, 1)) return -13;
    uint64_t want = size < max ? size : max;
    vnode_t *v = vnode_get(path, size);
    if (!v) return -12;
    *got = want ? (uint64_t)vnode_read(v, 0, buf, want) : 0;
    vnode_put(v);
    return 0;
}

/* Loads the program at `path`.  Like Linux's search_binary_handler: a
 * binfmt_misc entry (binfmt.c), a "#!" script or an ELF image; interpreters
 * may themselves be scripts, up to 4 levels (BINPRM_MAX_RECURSION). */
extern const char *binfmt_rewrite(const char *, const uint8_t *, uint64_t, char *const[], char **, int);
static long load_path_depth(const char *path, char *const argv[], char *const envp[], const cred_t *cr,
                            struct mm **mm_out, uint64_t *entry_out, uint64_t *sp_out, int depth, exec_info_t *ei) {
    if (depth > 4) return -40;                                  /* -ELOOP */
    uint8_t head[256]; uint64_t n = 0;
    long err = read_head(path, cr, head, sizeof head, &n);
    if (err) return err;
    if (n > 2 && head[0] == '#' && head[1] == '!') {
        char interp[128]; char arg[64]; int i = 2, k = 0, a = 0;
        while (i < (int)n && (head[i] == ' ' || head[i] == '\t')) i++;
        while (i < (int)n && head[i] != ' ' && head[i] != '\t' && head[i] != '\n' && k < 127) interp[k++] = (char)head[i++];
        interp[k] = 0;
        while (i < (int)n && (head[i] == ' ' || head[i] == '\t')) i++;
        while (i < (int)n && head[i] != '\n' && a < 63) arg[a++] = (char)head[i++];
        while (a > 0 && (arg[a - 1] == ' ' || arg[a - 1] == '\r' || arg[a - 1] == '\t')) a--;
        arg[a] = 0;
        while (k > 0 && interp[k - 1] == '\r') interp[--k] = 0;
        if (!k) return -8;                                      /* -ENOEXEC */
        char *nargv[260]; int m = 0;
        nargv[m++] = interp;
        if (a) nargv[m++] = arg;
        nargv[m++] = (char *)path;
        for (int j = 1; argv && argv[0] && argv[j] && m < 258; j++) nargv[m++] = argv[j];
        nargv[m] = 0;
        return load_path_depth(interp, nargv, envp, cr, mm_out, entry_out, sp_out, depth + 1, ei);
    }
    char *nargv[260];
    const char *interp = binfmt_rewrite(path, head, n, argv, nargv, 260);
    if (interp) {
        char ip[128]; int k = 0; while (interp[k] && k < 127) { ip[k] = interp[k]; k++; } ip[k] = 0;
        nargv[0] = ip;                       /* the entry may change while we load */
        return load_path_depth(ip, nargv, envp, cr, mm_out, entry_out, sp_out, depth + 1, ei);
    }
    uint64_t size = 0;
    uint8_t *data = read_exec(path, cr, &size, &err);
    if (!data) return err;
    long rc = load_image(path, cr, data, size, argv, envp, mm_out, entry_out, sp_out);
    kfree(data);
    if (!rc && ei) {                                  /* the image that runs, and its argv */
        int i = 0; for (; path[i] && i < 255; i++) ei->exe[i] = path[i];
        ei->exe[i] = 0;
        int n = 0;
        for (int a = 0; argv && argv[a]; a++)
            for (int k = 0; n < (int)sizeof ei->cmdline; k++) { ei->cmdline[n++] = argv[a][k]; if (!argv[a][k]) break; }
        ei->cmdline_len = n;
    }
    return rc;
}
long exec_load_path(const char *path, char *const argv[], char *const envp[], const cred_t *cr,
                    struct mm **mm_out, uint64_t *entry_out, uint64_t *sp_out, exec_info_t *ei) {
    if (!cr) cr = &k_root_cred;
    return load_path_depth(path, argv, envp, cr, mm_out, entry_out, sp_out, 0, ei);
}

/* ── Process creation from the kernel (dock, Terminal, kernel shell) ───── */
extern int  task_create_el0(uint64_t entry, uint64_t sp, void *thread);
extern void thread_set_task(thread_t *, int);
/* Root's environment (serial console, kernel-started tools).  Graphical
 * programs started as root show up on the user's desktop. */
static const char *k_default_env[] = {
    "PATH=/bin:/usr/bin:/sbin:/usr/sbin", "HOME=/root", "USER=root", "LOGNAME=root",
    "SHELL=/bin/sh", "TERM=xterm-256color", "LANG=C.UTF-8", "HOSTNAME=hyena",
    "XDG_RUNTIME_DIR=/run/user/1000", "WAYLAND_DISPLAY=wayland-0", "XDG_SESSION_TYPE=wayland",
    "MOZ_ENABLE_WAYLAND=1", "GDK_BACKEND=wayland", "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus", "SDL_VIDEODRIVER=wayland", "QT_QPA_PLATFORM=wayland;xcb", "QT_QPA_GENERIC_PLUGINS=hyenadtk", "DISPLAY=:0",
    "PS1=\\[\\e[1;32m\\]\\u@hyena\\[\\e[0m\\]:\\[\\e[1;34m\\]\\w\\[\\e[0m\\]\\$ ", 0 };

/* The environment of the session user's programs (root's is k_default_env). */
static const char *k_user_env[] = {
    "PATH=/bin:/usr/bin:/sbin:/usr/sbin", "HOME=/home/hyena", "USER=hyena", "LOGNAME=hyena",
    "SHELL=/bin/sh", "TERM=xterm-256color", "LANG=C.UTF-8", "HOSTNAME=hyena",
    "XDG_RUNTIME_DIR=/run/user/1000", "WAYLAND_DISPLAY=wayland-0", "XDG_SESSION_TYPE=wayland",
    "MOZ_ENABLE_WAYLAND=1", "GDK_BACKEND=wayland", "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus", "SDL_VIDEODRIVER=wayland", "QT_QPA_PLATFORM=wayland;xcb", "QT_QPA_GENERIC_PLUGINS=hyenadtk", "DISPLAY=:0",
    "PS1=\\[\\e[1;32m\\]\\u@hyena\\[\\e[0m\\]:\\[\\e[1;34m\\]\\w\\[\\e[0m\\]\\$ ", 0 };

/* stdio: a tty, or the kernel console when tty == NULL.  `cr`: the
 * credentials it runs with (NULL = root). */
int proc_spawn_as(const char *path, char *const argv[], char *const envp[], struct tty *tty,
                  const char *cwd, const cred_t *cr, int *pid_out) {
    struct mm *mm; uint64_t entry, sp;
    if (!cr) cr = &k_root_cred;
    if (!envp) envp = (char *const *)(cr->uid ? k_user_env : k_default_env);
    exec_info_t *ei = kmalloc(sizeof *ei);
    if (!ei) return -12;
    long rc = exec_load_path(path, argv, envp, cr, &mm, &entry, &sp, ei);
    if (rc) { kfree(ei); return (int)rc; }
    proc_t *p = proc_alloc(0);
    if (!p) { mm_destroy(mm); kfree(ei); return -11; }
    p->cred = *cr;
    p->mm = mm;
    p->fds = fdtab_new();
    p->tty = tty;
    if (cwd) { int i = 0; for (; cwd[i] && i < 255; i++) p->cwd[i] = cwd[i]; p->cwd[i] = 0; }
    const char *base = path; for (const char *q = path; *q; q++) if (*q == '/') base = q + 1;
    for (int i = 0; i < 31 && base[i]; i++) p->name[i] = base[i];
    proc_set_exec_info(p, ei); kfree(ei);
    for (int fd = 0; fd < 3; fd++) {
        file_t *f = file_new(tty ? F_TTY : F_CONSOLE);
        if (!f) break;
        f->tty = tty; f->mode = 020620; f->flags = 2;
        if (tty) tty_file_path(f);
        fd_install(p, f, fd, 0);
    }
    if (tty) { extern void tty_set_fg(struct tty *, int); tty_set_fg(tty, p->pgid); }
    thread_t *th = thread_alloc(p);
    int t = th ? task_create_el0(entry, sp, th) : -1;
    if (t < 0) { fdtab_free(p->fds); mm_destroy(mm); proc_free(p); return -11; }
    thread_set_task(th, t);
    if (pid_out) *pid_out = p->pid;
    return 0;
}
int proc_spawn(const char *path, char *const argv[], char *const envp[], struct tty *tty,
               const char *cwd, int *pid_out) {
    return proc_spawn_as(path, argv, envp, tty, cwd, 0, pid_out);
}

/* ── Compatibility with kernel/shell.c ('exec' built-in, dock spawns) ──── */
uint64_t elf_load_linux(const uint8_t *data, uint64_t size, uint64_t **pml4_out,
                        int argc, const char *const *argv,
                        uint64_t *initial_rsp_out, uint64_t *heap_brk_out) {
    (void)argc;
    struct mm *mm; uint64_t entry, sp;
    if (exec_load_image(data, size, (char *const *)argv, (char *const *)k_default_env, &mm, &entry, &sp)) return 0;
    *pml4_out = (uint64_t *)mm; *initial_rsp_out = sp;
    if (heap_brk_out) *heap_brk_out = 0;
    return entry;
}
int32_t task_create_user_elf(uint64_t entry, uint64_t *pml4, uint64_t initial_rsp,
                             uint64_t argc_val, uint64_t argv_virt, uint64_t heap_brk,
                             const char *pipe_out, const char *pipe_in) {
    (void)argc_val; (void)argv_virt; (void)heap_brk; (void)pipe_out; (void)pipe_in;
    proc_t *p = proc_alloc(0);
    if (!p) { mm_destroy((struct mm *)pml4); return -1; }
    p->mm = (struct mm *)pml4;
    p->fds = fdtab_new();
    p->cwd[0] = '/'; p->cwd[1] = 0;
    for (int fd = 0; fd < 3; fd++) { file_t *f = file_new(F_CONSOLE); if (f) { f->flags = 2; fd_install(p, f, fd, 0); } }
    thread_t *th = thread_alloc(p);
    int t = th ? task_create_el0(entry, initial_rsp, th) : -1;
    if (t < 0) { fdtab_free(p->fds); mm_destroy(p->mm); proc_free(p); return -1; }
    thread_set_task(th, t);
    return t;
}
