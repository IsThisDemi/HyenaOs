/* binfmt.c — binfmt_misc: programs in other formats run through an interpreter.
 *
 * The Linux interface (Documentation/admin-guide/binfmt-misc.rst):
 *   /proc/sys/fs/binfmt_misc/register   write ":name:type:offset:magic:mask:interpreter:flags"
 *                                        type M matches `magic` (\xHH escapes) at
 *                                        `offset`, under `mask`; type E matches the
 *                                        file-name extension given in `magic`
 *   /proc/sys/fs/binfmt_misc/status     "enabled"/"disabled"; write 1, 0, or -1 (remove all)
 *   /proc/sys/fs/binfmt_misc/<name>     the entry; write 1, 0, or -1 (remove it)
 * When execve finds a match, it runs `interpreter` with the program's path as
 * its first argument (flag P keeps the original argv[0] after it).  Flags O
 * and C (pass an open descriptor / the program's credentials) are accepted
 * but the interpreter always gets the path and the caller's credentials; F
 * (open the interpreter at registration) makes no difference here, the
 * interpreter being looked up at exec time either way.
 *
 * At boot, binfmt_load_config() registers the lines of /etc/binfmt.d/ *.conf
 * and /usr/lib/binfmt.d/ *.conf (systemd-binfmt's format), which is how the
 * system image associates Windows programs (MZ) with Wine. */
#include <stdint.h>
#include "arm64.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
typedef void (*dirent_cb)(const char *, int, uint32_t, uint16_t, uint16_t, uint16_t);
extern int vfs2_readdir(const char *, dirent_cb, uint32_t, uint32_t);
extern int vfs2_read(const char *, uint8_t *, uint32_t *, uint32_t, uint32_t);

#define NBF      32
#define MAGIC_MAX 128
typedef struct {
    int     used, enabled;
    char    name[64];
    char    type;                       /* 'M' magic, 'E' extension */
    int     off, len;
    uint8_t magic[MAGIC_MAX], mask[MAGIC_MAX];
    char    interp[128];
    char    flags[8];
} bfmt_t;
static bfmt_t g_bf[NBF];
static int    g_bf_on = 1;

static void uart(const char *s) { while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static int  slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int  seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void scpy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static int  hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* Decodes `s` (n bytes, \xHH and \\ escapes) into out; returns its length or -1. */
static int unescape(const char *s, int n, uint8_t *out) {
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (k >= MAGIC_MAX) return -1;
        if (s[i] == '\\' && i + 1 < n && s[i + 1] == 'x') {
            int h = i + 2 < n ? hexv(s[i + 2]) : -1, l = i + 3 < n ? hexv(s[i + 3]) : -1;
            if (h < 0 || l < 0) return -1;
            out[k++] = (uint8_t)(h * 16 + l); i += 3;
        } else if (s[i] == '\\' && i + 1 < n && s[i + 1] == '\\') { out[k++] = '\\'; i++; }
        else out[k++] = (uint8_t)s[i];
    }
    return k;
}

static bfmt_t *find(const char *name) {
    for (int i = 0; i < NBF; i++) if (g_bf[i].used && seq(g_bf[i].name, name)) return &g_bf[i];
    return 0;
}

/* Parses one registration string.  Returns 0 or a negative errno. */
long binfmt_register(const char *s, long n) {
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ')) n--;
    if (n < 2) return -22;
    char del = s[0];
    const char *field[7]; int flen[7], nf = 0, start = 1;
    for (int i = 1; i <= n && nf < 7; i++)
        if (i == n || s[i] == del) { field[nf] = s + start; flen[nf] = i - start; nf++; start = i + 1; }
    if (nf < 6) return -22;                                /* the flags field may be missing */
    if (nf == 6) { field[6] = s + n; flen[6] = 0; }
    bfmt_t e; for (uint64_t i = 0; i < sizeof e; i++) ((uint8_t *)&e)[i] = 0;
    if (flen[0] < 1 || flen[0] >= (int)sizeof e.name) return -22;
    for (int i = 0; i < flen[0]; i++) { char c = field[0][i]; if (c == '/' || (i == 0 && c == '.')) return -22; e.name[i] = c; }
    if (seq(e.name, "register") || seq(e.name, "status")) return -22;
    if (flen[1] != 1 || (field[1][0] != 'M' && field[1][0] != 'E')) return -22;
    e.type = field[1][0];
    for (int i = 0; i < flen[2]; i++) {
        if (field[2][i] < '0' || field[2][i] > '9') return -22;
        e.off = e.off * 10 + (field[2][i] - '0');
        if (e.off > 4096) return -22;
    }
    if (e.type == 'M') {
        e.len = unescape(field[3], flen[3], e.magic);
        if (e.len <= 0 || e.off + e.len > 256) return -22;
        if (flen[4]) {
            if (unescape(field[4], flen[4], e.mask) != e.len) return -22;
        } else for (int i = 0; i < e.len; i++) e.mask[i] = 0xFF;
    } else {
        if (flen[3] < 1 || flen[3] >= MAGIC_MAX || flen[4] || flen[2]) return -22;   /* E: no offset or mask */
        for (int i = 0; i < flen[3]; i++) { if (field[3][i] == '/') return -22; e.magic[i] = (uint8_t)field[3][i]; }
        e.len = flen[3];
    }
    if (flen[5] < 2 || flen[5] >= (int)sizeof e.interp || field[5][0] != '/') return -22;
    for (int i = 0; i < flen[5]; i++) e.interp[i] = field[5][i];
    for (int i = 0, k = 0; i < flen[6]; i++) {
        char c = field[6][i];
        if (c != 'P' && c != 'O' && c != 'C' && c != 'F') return -22;
        if (k < (int)sizeof e.flags - 1) e.flags[k++] = c;
    }
    if (find(e.name)) return -17;                           /* -EEXIST */
    for (int i = 0; i < NBF; i++)
        if (!g_bf[i].used) { g_bf[i] = e; g_bf[i].used = 1; g_bf[i].enabled = 1; return 0; }
    return -28;                                             /* -ENOSPC */
}

void binfmt_load_config(void);
/* The configuration is read on first use (the first execve, or a look at
 * /proc/sys/fs/binfmt_misc): early in boot the filesystem is not up yet. */
static void init_once(void) { static int done; if (!done) { done = 1; binfmt_load_config(); } }

static int has_flag(const bfmt_t *e, char f) { for (int i = 0; e->flags[i]; i++) if (e->flags[i] == f) return 1; return 0; }

/* The entry for a program: `head` holds its first `n` bytes. */
static const bfmt_t *match(const char *path, const uint8_t *head, uint64_t n) {
    init_once();
    if (!g_bf_on) return 0;
    const char *base = path; for (const char *p = path; *p; p++) if (*p == '/') base = p + 1;
    const char *dot = 0; for (const char *p = base; *p; p++) if (*p == '.') dot = p;
    for (int i = 0; i < NBF; i++) {
        const bfmt_t *e = &g_bf[i];
        if (!e->used || !e->enabled) continue;
        if (e->type == 'M') {
            if ((uint64_t)(e->off + e->len) > n) continue;
            int ok = 1;
            for (int k = 0; k < e->len && ok; k++) ok = ((head[e->off + k] ^ e->magic[k]) & e->mask[k]) == 0;
            if (ok) return e;
        } else if (dot && slen(dot + 1) == e->len) {
            int ok = 1;
            for (int k = 0; k < e->len && ok; k++) ok = dot[1 + k] == (char)e->magic[k];
            if (ok) return e;
        }
    }
    return 0;
}

/* execve: the interpreter and argument vector for `path`, or 0 if no entry
 * matches.  nargv must have room for `max` pointers (NULL-terminated). */
const char *binfmt_rewrite(const char *path, const uint8_t *head, uint64_t n,
                           char *const argv[], char **nargv, int max) {
    const bfmt_t *e = match(path, head, n);
    if (!e) return 0;
    int k = 0;
    nargv[k++] = (char *)e->interp;
    nargv[k++] = (char *)path;
    if (has_flag(e, 'P') && argv && argv[0]) nargv[k++] = argv[0];
    for (int j = 1; argv && argv[0] && argv[j] && k < max - 1; j++) nargv[k++] = argv[j];
    nargv[k] = 0;
    return e->interp;
}

/* ── /proc/sys/fs/binfmt_misc ──────────────────────────────────────────── */
int binfmt_count(void) { init_once(); int n = 0; for (int i = 0; i < NBF; i++) n += g_bf[i].used; return n; }
const char *binfmt_name(int idx) {
    for (int i = 0; i < NBF; i++) if (g_bf[i].used && idx-- == 0) return g_bf[i].name;
    return 0;
}
int binfmt_exists(const char *name) { return find(name) != 0; }

/* Text of the status file (name "status") or of an entry, into buf; length or -1. */
int binfmt_text(const char *name, char *buf, int max) {
    int n = 0;
    init_once();
    #define PUT(s) do { const char *s_ = (s); while (*s_ && n < max - 1) buf[n++] = *s_++; } while (0)
    if (seq(name, "status")) { PUT(g_bf_on ? "enabled\n" : "disabled\n"); buf[n] = 0; return n; }
    if (seq(name, "register")) { buf[0] = 0; return 0; }
    const bfmt_t *e = find(name);
    if (!e) return -1;
    PUT(e->enabled ? "enabled\n" : "disabled\n");
    PUT("interpreter "); PUT(e->interp); PUT("\nflags: "); PUT(e->flags); PUT("\n");
    if (e->type == 'E') { PUT("extension ."); char x[MAGIC_MAX + 1]; for (int i = 0; i < e->len; i++) x[i] = (char)e->magic[i]; x[e->len] = 0; PUT(x); PUT("\n"); }
    else {
        char num[12]; int k = 0, v = e->off; char d[12]; int m = 0;
        do { d[m++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (m) num[k++] = d[--m]; num[k] = 0;
        PUT("offset "); PUT(num); PUT("\nmagic ");
        static const char hx[] = "0123456789abcdef";
        for (int i = 0; i < e->len && n < max - 3; i++) { buf[n++] = hx[e->magic[i] >> 4]; buf[n++] = hx[e->magic[i] & 15]; }
        int full = 1; for (int i = 0; i < e->len; i++) if (e->mask[i] != 0xFF) full = 0;
        if (!full) { PUT("\nmask "); for (int i = 0; i < e->len && n < max - 3; i++) { buf[n++] = hx[e->mask[i] >> 4]; buf[n++] = hx[e->mask[i] & 15]; } }
        PUT("\n");
    }
    #undef PUT
    buf[n] = 0;
    return n;
}

/* A write to register, status or an entry (root only, checked by the caller). */
long binfmt_write(const char *name, const uint8_t *b, long n) {
    init_once();
    if (seq(name, "register")) { long r = binfmt_register((const char *)b, n); return r ? r : n; }
    int v; long i = 0, neg = 0;
    while (i < n && (b[i] == ' ' || b[i] == '\t')) i++;
    if (i < n && b[i] == '-') { neg = 1; i++; }
    if (i >= n || (b[i] != '0' && b[i] != '1')) return -22;
    v = b[i] - '0';
    if (neg && v != 1) return -22;
    if (seq(name, "status")) {
        if (neg) { for (int k = 0; k < NBF; k++) g_bf[k].used = 0; }
        else g_bf_on = v;
        return n;
    }
    bfmt_t *e = find(name);
    if (!e) return -2;
    if (neg) e->used = 0; else e->enabled = v;
    return n;
}

/* ── Boot: /etc/binfmt.d and /usr/lib/binfmt.d ─────────────────────────── */
static char g_cfg_dir[64];
static char g_cfg_names[16][64];
static int  g_cfg_n;
static void cfg_entry(const char *name, int is_dir, uint32_t size, uint16_t m, uint16_t u, uint16_t g) {
    (void)size; (void)m; (void)u; (void)g;
    int l = slen(name);
    if (is_dir || l < 6 || !seq(name + l - 5, ".conf") || g_cfg_n >= 16) return;
    scpy(g_cfg_names[g_cfg_n++], name, 64);
}
static void load_file(const char *path) {
    uint32_t len = 4096;
    char *buf = kmalloc(len + 1);
    if (!buf) return;
    if (vfs2_read(path, (uint8_t *)buf, &len, 0, 0) == 1) {
        buf[len] = 0;
        for (uint32_t i = 0; i < len; ) {
            uint32_t j = i; while (j < len && buf[j] != '\n') j++;
            uint32_t a = i; while (a < j && (buf[a] == ' ' || buf[a] == '\t')) a++;
            if (a < j && buf[a] != '#' && buf[a] != ';') {
                long r = binfmt_register(buf + a, (long)(j - a));
                uart("binfmt: "); for (uint32_t k = a; k < j && k < a + 60; k++) { char c[2] = { buf[k], 0 }; uart(c); }
                uart(r == 0 || r == -17 ? "  registered\n" : "  rejected\n");
            }
            i = j + 1;
        }
    }
    kfree(buf);
}
void binfmt_load_config(void) {
    static const char *dirs[] = { "/etc/binfmt.d", "/usr/lib/binfmt.d", 0 };
    for (int d = 0; dirs[d]; d++) {
        g_cfg_n = 0; scpy(g_cfg_dir, dirs[d], sizeof g_cfg_dir);
        vfs2_readdir(dirs[d], cfg_entry, 0, 0);
        for (int i = 0; i < g_cfg_n; i++) {
            char p[160]; int k = 0;
            for (const char *s = g_cfg_dir; *s; s++) p[k++] = *s;
            p[k++] = '/';
            for (const char *s = g_cfg_names[i]; *s && k < 159; s++) p[k++] = *s;
            p[k] = 0;
            load_file(p);
        }
    }
}
