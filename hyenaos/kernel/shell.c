#include "../include/shell.h"
#include "../include/keyboard.h"
#include <stdint.h>
#include "../include/syscall.h"
#include "../include/vga.h"
#include "../include/vfs.h"
#include "../include/sched.h"
#include "../include/kmalloc.h"
#include "../include/tasks.h"
#include "../include/ramfs.h"
#include "../include/elf.h"
#include "../include/wm.h"
#include "../include/mouse.h"
#include "../include/fb.h"
#include "../include/pmm.h"
#include "../include/net.h"
#ifndef HYENA_ARM64
#include "../include/io.h"
#else
static inline uint8_t  inb(uint16_t p){ (void)p; return 0; }
static inline void     outb(uint16_t p, uint8_t v){ (void)p; (void)v; }
static inline uint16_t inw(uint16_t p){ (void)p; return 0; }
static inline void     outw(uint16_t p, uint16_t v){ (void)p; (void)v; }
static inline uint32_t inl(uint16_t p){ (void)p; return 0; }
static inline void     outl(uint16_t p, uint32_t v){ (void)p; (void)v; }
#endif
#include "../include/ata.h"
#include "../include/fat32.h"
#include "../include/editor.h"
#include "../include/config.h"
#include "../include/auth.h"
#include "../include/ext2.h"
#include "../include/vfs2.h"
#include "../include/linux_compat.h"
#include "../include/pe_loader.h"
#include <stdint.h>
#include <stddef.h>

#define LINE_MAX   128
#define EXPAND_MAX 256   /* max length after $var expansion */

/* ── Shell I/O redirect context ───────────────────────────────────────────
 * g_sh_out: "" = write to VGA; non-empty = ramfs filename for stdout.
 * Built-in commands use sh_print/sh_putchar so that "> file" and pipes
 * work uniformly for both exec tasks and internal commands.
 *
 * Output is accumulated in g_sh_buf and flushed to ramfs in one call
 * (sh_flush) when the redirect context ends.  This avoids the heap
 * churn that resulted from hundreds of tiny ramfs_append() calls.      */
#define SH_OUT_MAX  32
#define SH_BUF_MAX  3800   /* < kmalloc single-alloc limit (4080 bytes) */
static char     g_sh_out[SH_OUT_MAX] = "";
static char     g_sh_buf[SH_BUF_MAX];
static uint32_t g_sh_buf_len = 0;

static void sh_flush(void) {
    if (g_sh_out[0] && g_sh_buf_len > 0) {
        ramfs_append(g_sh_out, g_sh_buf, (uint64_t)g_sh_buf_len);
        g_sh_buf_len = 0;
    }
}
static void sh_putchar(char c) {
    if (g_sh_out[0]) {
        if (g_sh_buf_len >= SH_BUF_MAX) { sh_flush(); }
        g_sh_buf[g_sh_buf_len++] = c;
    } else {
        vga_putchar(c);
    }
}
static void sh_print(const char *s) {
    if (g_sh_out[0]) {
        for (; *s; s++) {
            if (g_sh_buf_len >= SH_BUF_MAX) { sh_flush(); }
            g_sh_buf[g_sh_buf_len++] = *s;
        }
    } else {
        vga_print(s);
    }
}
static void sh_print_dec64(uint64_t v) {
    char buf[21]; int i = 20; buf[20] = '\0';
    if (v == 0) { buf[--i] = '0'; }
    else while (v) { buf[--i] = (char)('0' + v % 10); v /= 10; }
    sh_print(buf + i);
}
static void sh_print_hex64(uint64_t v) {
    static const char h[] = "0123456789abcdef";
    char buf[19]; int i = 18; buf[18] = '\0';
    if (v == 0) { buf[--i] = '0'; }
    else while (v) { buf[--i] = h[v & 0xF]; v >>= 4; }
    buf[--i] = 'x'; buf[--i] = '0';
    sh_print(buf + i);
}

/* ── Minimal string helpers (no libc) ────────────────────────────────────── */
static int str_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int str_starts(const char *s, const char *prefix) {
    while (*prefix)
        if (*s++ != *prefix++) return 0;
    return 1;
}

/* ── Shell variable store ─────────────────────────────────────────────────
 * Up to 16 simple scalar variables.  Persists for the shell session.      */
#define SHELL_VARS_MAX  16
#define VAR_NAME_MAX    31
#define VAR_VALUE_MAX   63

typedef struct {
    char name [VAR_NAME_MAX + 1];
    char value[VAR_VALUE_MAX + 1];
} shell_var_t;

static shell_var_t shell_vars[SHELL_VARS_MAX];
static int         shell_nvars = 0;

static int var_is_ident(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static void var_set(const char *name, const char *value) {
    /* Update existing entry */
    for (int i = 0; i < shell_nvars; i++) {
        if (str_eq(shell_vars[i].name, name)) {
            int j = 0;
            while (j < VAR_VALUE_MAX && value[j]) {
                shell_vars[i].value[j] = value[j]; j++;
            }
            shell_vars[i].value[j] = '\0';
            return;
        }
    }
    /* Add new entry */
    if (shell_nvars >= SHELL_VARS_MAX) return;
    int i = shell_nvars++;
    int j = 0;
    while (j < VAR_NAME_MAX  && name[j])  { shell_vars[i].name[j]  = name[j];  j++; }
    shell_vars[i].name[j] = '\0';
    j = 0;
    while (j < VAR_VALUE_MAX && value[j]) { shell_vars[i].value[j] = value[j]; j++; }
    shell_vars[i].value[j] = '\0';
}

static const char *var_get(const char *name) {
    for (int i = 0; i < shell_nvars; i++)
        if (str_eq(shell_vars[i].name, name))
            return shell_vars[i].value;
    return (void *)0;
}

/* Expand $name references in 'in' into 'out[outsz]'. */
static void expand_vars(const char *in, char *out, uint64_t outsz) {
    uint64_t oi = 0;
    for (const char *p = in; *p && oi + 1 < outsz; ) {
        if (*p == '$') {
            p++;
            /* $(( expr )) — arithmetic expansion */
            if (p[0] == '(' && p[1] == '(') {
                p += 2;  /* skip "((" */
                /* collect until "))" — expanding $vars inline (no recursion) */
                char arith_exp[128]; int ai = 0;
                while (*p && !(p[0]==')' && p[1]==')') && ai < 126) {
                    if (*p == '$') {
                        p++;
                        /* inline $var expansion — no recursion */
                        char vn[32]; int vni = 0;
                        while (var_is_ident(*p) && vni < 31) vn[vni++] = *p++;
                        vn[vni] = '\0';
                        if (vni > 0) {
                            const char *vv = var_get(vn);
                            if (vv) while (*vv && ai < 126) arith_exp[ai++] = *vv++;
                        }
                    } else {
                        arith_exp[ai++] = *p++;
                    }
                }
                arith_exp[ai] = '\0';
                if (p[0] == ')' && p[1] == ')') p += 2;
                /* evaluate left-to-right arithmetic */
                const char *ap = arith_exp;
                while (*ap == ' ') ap++;
                int aneg = (*ap == '-'); if (aneg) ap++;
                long acc = 0;
                while (*ap >= '0' && *ap <= '9') acc = acc*10 + (*ap++ - '0');
                if (aneg) acc = -acc;
                while (*ap) {
                    while (*ap == ' ') ap++;
                    if (!*ap) break;
                    char op = *ap++;
                    if (op != '+' && op != '-' && op != '*' && op != '/' && op != '%') break;
                    while (*ap == ' ') ap++;
                    int rneg = (*ap == '-'); if (rneg) ap++;
                    long rhs = 0;
                    while (*ap >= '0' && *ap <= '9') rhs = rhs*10 + (*ap++ - '0');
                    if (rneg) rhs = -rhs;
                    if (op == '+') acc += rhs;
                    if (op == '-') acc -= rhs;
                    if (op == '*') acc *= rhs;
                    if (op == '/' && rhs) acc /= rhs;
                    if (op == '%' && rhs) acc %= rhs;
                }
                /* convert acc to string and append to output */
                char rbuf[24]; int ri = 0;
                long tmp_acc = acc;
                if (tmp_acc < 0) { rbuf[ri++] = '-'; tmp_acc = -tmp_acc; }
                char digits[20]; int di = 0;
                if (tmp_acc == 0) { rbuf[ri++] = '0'; }
                else { while (tmp_acc) { digits[di++] = (char)('0'+tmp_acc%10); tmp_acc/=10; }
                       for (int k=di-1;k>=0;k--) rbuf[ri++] = digits[k]; }
                rbuf[ri] = '\0';
                for (int k = 0; rbuf[k] && oi+1 < outsz; ) out[oi++] = rbuf[k++];
                continue;
            }
            /* $# — argument count */
            if (*p == '#') {
                p++;
                const char *val = var_get("#");
                if (val) for (; *val && oi + 1 < outsz; ) out[oi++] = *val++;
                continue;
            }
            /* $@ — all positional params space-separated */
            if (*p == '@') {
                p++;
                const char *cnt = var_get("#");
                int argc = 0;
                if (cnt) while (*cnt >= '0' && *cnt <= '9') argc = argc*10 + (*cnt++ - '0');
                for (int i = 1; i <= argc && oi + 1 < outsz; i++) {
                    char key[3] = { (char)('0' + i), '\0', '\0' };
                    const char *v = var_get(key);
                    if (i > 1 && oi + 1 < outsz) out[oi++] = ' ';
                    if (v) for (; *v && oi + 1 < outsz; ) out[oi++] = *v++;
                }
                continue;
            }
            /* $? — last exit status */
            if (*p == '?') {
                p++;
                const char *val = var_get("?");
                if (val) for (; *val && oi + 1 < outsz; ) out[oi++] = *val++;
                continue;
            }
            /* ${ ... } — brace parameter expansion
             * Supported forms:
             *   ${var}          — same as $var (explicit boundary)
             *   ${#var}         — string length of $var
             *   ${var:-default} — value of $var, or 'default' if unset/empty
             *   ${var:+value}   — 'value' if $var is set/non-empty, else empty */
            if (*p == '{') {
                p++;  /* skip '{' */
                /* Check for ${#var} length form */
                int length_op = 0;
                if (*p == '#') { length_op = 1; p++; }
                /* Read variable name */
                char bname[VAR_NAME_MAX + 1]; int blen = 0;
                while (var_is_ident(*p) && blen < VAR_NAME_MAX)
                    bname[blen++] = *p++;
                bname[blen] = '\0';
                const char *bval = (blen > 0) ? var_get(bname) : (void *)0;
                if (!bval) bval = "";
                if (length_op) {
                    /* ${#var} — output decimal length of $var */
                    uint64_t slen = 0; while (bval[slen]) slen++;
                    char lbuf[24]; int li = 0;
                    if (slen == 0) { lbuf[li++] = '0'; }
                    else { uint64_t tmp = slen;
                           char ld[20]; int ldi = 0;
                           while (tmp) { ld[ldi++] = (char)('0'+tmp%10); tmp/=10; }
                           for (int k=ldi-1;k>=0;k--) lbuf[li++]=ld[k]; }
                    lbuf[li] = '\0';
                    for (int k=0; lbuf[k] && oi+1<outsz; ) out[oi++]=lbuf[k++];
                    while (*p && *p != '}') p++;  /* skip to '}' */
                    if (*p == '}') p++;
                } else if (p[0] == ':' && p[1] == '-') {
                    /* ${var:-default} */
                    p += 2;
                    const char *def_start = p;
                    while (*p && *p != '}') p++;
                    if (*bval) {
                        for (; *bval && oi+1<outsz; ) out[oi++] = *bval++;
                    } else {
                        for (const char *d = def_start; d < p && oi+1<outsz; )
                            out[oi++] = *d++;
                    }
                    if (*p == '}') p++;
                } else if (p[0] == ':' && p[1] == '+') {
                    /* ${var:+value} */
                    p += 2;
                    const char *val_start = p;
                    while (*p && *p != '}') p++;
                    if (*bval) {
                        for (const char *v = val_start; v < p && oi+1<outsz; )
                            out[oi++] = *v++;
                    }
                    if (*p == '}') p++;
                } else {
                    /* ${var} — plain lookup */
                    while (*p && *p != '}') p++;
                    for (; *bval && oi+1<outsz; ) out[oi++] = *bval++;
                    if (*p == '}') p++;
                }
                continue;
            }
            char vname[VAR_NAME_MAX + 1];
            int  vlen = 0;
            while (var_is_ident(*p) && vlen < VAR_NAME_MAX)
                vname[vlen++] = *p++;
            vname[vlen] = '\0';
            if (vlen > 0) {
                const char *val = var_get(vname);
                if (val)
                    for (; *val && oi + 1 < outsz; ) out[oi++] = *val++;
                /* unknown variable → expands to empty string */
            } else {
                /* lone '$' with no valid name: emit literally */
                if (oi + 1 < outsz) out[oi++] = '$';
            }
        } else {
            out[oi++] = *p++;
        }
    }
    out[oi] = '\0';
}

/* Return 1 if 'line' is a valid "name=value" assignment. */
static int is_assignment(const char *line) {
    const char *p = line;
    if (!(*p >= 'a' && *p <= 'z') && !(*p >= 'A' && *p <= 'Z') && *p != '_')
        return 0;
    while (var_is_ident(*p)) p++;
    return *p == '=';
}

static void cmd_assign(const char *line) {
    /* Expand $vars in the value side, then store. */
    const char *eq = line;
    while (*eq && *eq != '=') eq++;
    uint64_t nlen = (uint64_t)(eq - line);
    if (nlen == 0 || nlen > VAR_NAME_MAX) return;

    char name[VAR_NAME_MAX + 1];
    for (uint64_t i = 0; i < nlen; i++) name[i] = line[i];
    name[nlen] = '\0';

    char expanded_val[VAR_VALUE_MAX + 1];
    expand_vars(eq + 1, expanded_val, VAR_VALUE_MAX + 1);
    var_set(name, expanded_val);
}

static void cmd_printenv(void) {
    if (shell_nvars == 0) { sh_print("(no variables set)\n"); return; }
    for (int i = 0; i < shell_nvars; i++) {
        sh_print(shell_vars[i].name);
        sh_putchar('=');
        sh_print(shell_vars[i].value);
        sh_putchar('\n');
    }
}

/* ── cmd_let ──────────────────────────────────────────────────────────────
 * Syntax: let VAR=EXPR
 * EXPR is a left-to-right integer arithmetic expression using
 * integer literals and +, -, *, / operators.
 * $vars in EXPR are expanded before evaluation.
 * Examples:
 *   let n=0          →  n=0
 *   let n=$n+1       →  n = n + 1
 *   let x=$a*$b-3    →  x = a*b - 3                                     */
static void cmd_let(const char *arg) {
    /* arg = "VAR=EXPR" */
    const char *eq = arg;
    while (*eq && *eq != '=') eq++;
    if (*eq != '=') { vga_print("let: syntax: let VAR=EXPR\n"); return; }

    uint64_t nlen = (uint64_t)(eq - arg);
    if (nlen == 0 || nlen > VAR_NAME_MAX) { vga_print("let: bad name\n"); return; }
    char name[VAR_NAME_MAX + 1];
    for (uint64_t i = 0; i < nlen; i++) name[i] = arg[i];
    name[nlen] = '\0';

    /* Expand $vars in the expression */
    char expr_expanded[EXPAND_MAX];
    expand_vars(eq + 1, expr_expanded, EXPAND_MAX);

    /* Left-to-right integer evaluation: no precedence */
    const char *p = expr_expanded;
    /* Skip leading spaces */
    while (*p == ' ') p++;
    /* Read first number (may be negative) */
    int neg = (*p == '-');
    if (neg) p++;
    long acc = 0;
    while (*p >= '0' && *p <= '9') acc = acc * 10 + (*p++ - '0');
    if (neg) acc = -acc;

    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        char op = *p++;
        if (op != '+' && op != '-' && op != '*' && op != '/') break;
        while (*p == ' ') p++;
        int rneg = (*p == '-');
        if (rneg) p++;
        long rhs = 0;
        while (*p >= '0' && *p <= '9') rhs = rhs * 10 + (*p++ - '0');
        if (rneg) rhs = -rhs;
        if (op == '+') acc = acc + rhs;
        if (op == '-') acc = acc - rhs;
        if (op == '*') acc = acc * rhs;
        if (op == '/' && rhs != 0) acc = acc / rhs;
    }

    /* Convert result to string and store */
    char result[24];
    int ri = 0;
    if (acc < 0) { result[ri++] = '-'; acc = -acc; }
    if (acc == 0) { result[ri++] = '0'; }
    else {
        char tmp[20]; int ti = 0;
        while (acc > 0) { tmp[ti++] = (char)('0' + acc % 10); acc /= 10; }
        for (int i = ti - 1; i >= 0; i--) result[ri++] = tmp[i];
    }
    result[ri] = '\0';
    var_set(name, result);
}

/* ── Forward declarations (needed by compound-command functions below) ─── */
static void shell_exec_multi(const char *line);
static void shell_exec(const char *line);

/* ── case_match ───────────────────────────────────────────────────────────
 * Match 'word' against a case pattern.
 * Supports: exact string, '*' (match all), prefix* (trailing wildcard),
 *           *suffix (leading wildcard), *mid* (contains).               */
static int case_match(const char *word, const char *pat) {
    /* '*' matches everything */
    if (pat[0] == '*' && pat[1] == '\0') return 1;
    /* trailing wildcard: "foo*" */
    uint64_t plen = 0; while (pat[plen]) plen++;
    if (plen > 0 && pat[plen - 1] == '*') {
        /* check if word starts with pat[0..plen-2] */
        for (uint64_t i = 0; i < plen - 1; i++)
            if (word[i] != pat[i]) return 0;
        return 1;
    }
    /* leading wildcard: "*foo" */
    if (plen > 0 && pat[0] == '*') {
        const char *suffix = pat + 1;
        uint64_t slen = plen - 1;
        uint64_t wlen = 0; while (word[wlen]) wlen++;
        if (wlen < slen) return 0;
        for (uint64_t i = 0; i < slen; i++)
            if (word[wlen - slen + i] != suffix[i]) return 0;
        return 1;
    }
    /* exact match */
    uint64_t i = 0;
    while (word[i] && pat[i] && word[i] == pat[i]) i++;
    return word[i] == '\0' && pat[i] == '\0';
}

/* ── cmd_case ─────────────────────────────────────────────────────────────
 * Syntax: case WORD in PAT1) CMD ;; PAT2) CMD ;; esac
 * WORD and PAT are $-expanded.  Multiple patterns per arm: PAT1|PAT2).
 * Example: case $1 in start) echo go ;; stop) echo bye ;; *) echo huh ;; esac */
static void cmd_case(const char *line) {
    /* Skip "case " */
    const char *p = line + 5;
    while (*p == ' ') p++;

    /* Extract WORD up to " in " */
    const char *word_start = p;
    while (*p && !(p[0]==' ' && p[1]=='i' && p[2]=='n' && p[3]==' ')) p++;
    if (!*p) { vga_print("case: missing 'in'\n"); return; }
    uint64_t wlen = (uint64_t)(p - word_start);
    while (wlen > 0 && word_start[wlen-1] == ' ') wlen--;
    char raw_word[64]; if (wlen > 63) wlen = 63;
    for (uint64_t i = 0; i < wlen; i++) raw_word[i] = word_start[i];
    raw_word[wlen] = '\0';
    /* Expand $vars in WORD */
    char word[64];
    expand_vars(raw_word, word, 64);

    p += 4;   /* skip " in " */
    while (*p == ' ') p++;

    /* Parse arms: PAT) CMD ;; ... esac
     * Collect arms into a static scratch buffer to avoid stack pressure. */
    static char arm_pat[64];
    static char arm_body[EXPAND_MAX];

    while (*p) {
        /* skip whitespace */
        while (*p == ' ' || *p == '\n') p++;
        /* "esac" ends the case */
        if (p[0]=='e' && p[1]=='s' && p[2]=='a' && p[3]=='c' &&
            (p[4]=='\0'||p[4]==' ')) break;
        if (!*p) break;

        /* Read pattern(s) up to ')' — supports PAT1|PAT2 */
        int ai = 0;
        while (*p && *p != ')' && ai < 63) arm_pat[ai++] = *p++;
        arm_pat[ai] = '\0';
        if (*p == ')') p++;
        while (*p == ' ') p++;

        /* Read body up to ";;" */
        int bi = 0;
        while (*p) {
            if (p[0]==';' && p[1]==';') { p += 2; break; }
            if (bi < (int)(EXPAND_MAX - 1)) arm_body[bi++] = *p;
            p++;
        }
        /* rtrim body */
        while (bi > 0 && (arm_body[bi-1] == ' ' || arm_body[bi-1] == '\t')) bi--;
        arm_body[bi] = '\0';

        /* Check if any '|'-separated pattern matches WORD */
        const char *pp = arm_pat;
        int matched = 0;
        while (*pp && !matched) {
            char single_pat[64]; int si = 0;
            /* trim leading spaces */
            while (*pp == ' ') pp++;
            while (*pp && *pp != '|' && si < 63) single_pat[si++] = *pp++;
            /* trim trailing spaces */
            while (si > 0 && single_pat[si-1] == ' ') si--;
            single_pat[si] = '\0';
            if (*pp == '|') pp++;
            /* expand $vars in pattern */
            char exp_pat[64];
            expand_vars(single_pat, exp_pat, 64);
            if (case_match(word, exp_pat)) matched = 1;
        }

        if (matched) {
            if (arm_body[0]) shell_exec_multi(arm_body);
            return;
        }
    }
}
static void cmd_exec_io(const char *arg, const char *pipe_out, const char *pipe_in);

/* ── Loop control flags ───────────────────────────────────────────────────
 * 'break' sets shell_break; 'continue' sets shell_continue.
 * cmd_for/cmd_while check these after each body execution.
 * shell_exec_multi short-circuits when either flag is set.               */
static int shell_break    = 0;
static int shell_continue = 0;
static int shell_exit     = 0;   /* set by 'exit' builtin; stops source loop */

/* ── cmd_for ──────────────────────────────────────────────────────────────
 * Syntax: for VAR in item1 item2 ...; do BODY; done
 * Example: for x in a b c; do echo $x; done                              */

static void cmd_for(const char *line) {
    const char *p = line + 4;   /* skip "for " */
    while (*p == ' ') p++;

    /* Extract VAR name */
    char var[VAR_NAME_MAX + 1];
    int vlen = 0;
    while (*p && *p != ' ' && vlen < VAR_NAME_MAX)
        var[vlen++] = *p++;
    var[vlen] = '\0';
    if (vlen == 0) { vga_print("for: syntax error\n"); return; }
    while (*p == ' ') p++;

    /* Expect "in " */
    if (!(p[0] == 'i' && p[1] == 'n' && (p[2] == ' ' || p[2] == '\0'))) {
        vga_print("for: expected 'in'\n"); return;
    }
    p += 2;
    while (*p == ' ') p++;

    /* Find "; do " — items are everything before it */
    const char *do_pos = p;
    for (;;) {
        if (!*do_pos) { vga_print("for: missing 'do'\n"); return; }
        if (do_pos[0] == ';' && do_pos[1] == ' ' &&
            do_pos[2] == 'd' && do_pos[3] == 'o' &&
            (do_pos[4] == ' ' || do_pos[4] == '\0'))
            break;
        do_pos++;
    }

    /* Copy items string, trim trailing spaces */
    static char items[EXPAND_MAX];
    long ilen = (long)(do_pos - p);
    while (ilen > 0 && p[ilen - 1] == ' ') ilen--;
    if (ilen < 0) ilen = 0;
    if ((uint64_t)ilen >= EXPAND_MAX) ilen = (long)(EXPAND_MAX - 1);
    for (long i = 0; i < ilen; i++) items[i] = p[i];
    items[ilen] = '\0';

    /* Body starts after "; do " */
    const char *body_start = do_pos + 2;    /* skip "; " */
    while (*body_start && *body_start != ' ') body_start++;  /* skip "do" */
    while (*body_start == ' ') body_start++;

    /* Find "; done" — take the last occurrence */
    const char *done_pos = (void *)0;
    for (const char *q = body_start; *q; q++) {
        if (q[0] == ';' && q[1] == ' ' &&
            q[2] == 'd' && q[3] == 'o' && q[4] == 'n' && q[5] == 'e' &&
            (q[6] == '\0' || q[6] == ' '))
            done_pos = q;
    }

    static char body[EXPAND_MAX];
    uint64_t body_len;
    if (done_pos) {
        body_len = (uint64_t)(done_pos - body_start);
    } else {
        /* Fallback: accept "done" at very end of string (no semicolon) */
        body_len = 0;
        while (body_start[body_len]) body_len++;
        if (body_len >= 4 &&
            body_start[body_len - 4] == 'd' && body_start[body_len - 3] == 'o' &&
            body_start[body_len - 2] == 'n' && body_start[body_len - 1] == 'e') {
            body_len -= 4;
        } else {
            vga_print("for: missing 'done'\n"); return;
        }
    }
    /* Trim trailing spaces/semicolons from body */
    while (body_len > 0 &&
           (body_start[body_len - 1] == ' ' || body_start[body_len - 1] == ';'))
        body_len--;
    if (body_len >= EXPAND_MAX) body_len = EXPAND_MAX - 1;
    for (uint64_t i = 0; i < body_len; i++) body[i] = body_start[i];
    body[body_len] = '\0';

    if (body_len == 0) { vga_print("for: empty body\n"); return; }

    /* Iterate: for each space-separated item, set VAR and run BODY */
    const char *ip = items;
    while (*ip) {
        while (*ip == ' ') ip++;
        if (!*ip) break;
        char item[VAR_VALUE_MAX + 1];
        int itemlen = 0;
        while (*ip && *ip != ' ' && itemlen < VAR_VALUE_MAX)
            item[itemlen++] = *ip++;
        item[itemlen] = '\0';
        if (itemlen > 0) {
            var_set(var, item);
            shell_exec_multi(body);
            if (shell_exit)                             break;
            if (shell_break)    { shell_break = 0;    break; }
            if (shell_continue) { shell_continue = 0; /* next iteration */ }
        }
    }
}

/* ── do_cmdsub ────────────────────────────────────────────────────────────
 * Expand $(exec ...) command substitutions in 'in' into 'out[outsz]'.
 * The inner command is executed with stdout captured to a temp ramfs file;
 * the content replaces the $(…) token (trailing newlines stripped,
 * embedded newlines replaced with spaces).
 * $var references inside $(…) are expanded before execution.            */
static void do_cmdsub(const char *in, char *out, uint64_t outsz) {
    uint64_t oi = 0;
    const char *p = in;
    while (*p && oi + 1 < outsz) {
        if (p[0] == '$' && p[1] == '(' && p[2] == '(') {
            /* $((…)) is arithmetic expansion — leave it for expand_vars */
            out[oi++] = *p++;
        } else if (p[0] == '$' && p[1] == '(') {
            p += 2;
            /* Collect command up to the matching ')' */
            char cmd[LINE_MAX]; int ci = 0, depth = 1;
            while (*p && depth > 0 && ci < (int)(LINE_MAX - 1)) {
                if      (*p == '(') depth++;
                else if (*p == ')') { if (--depth == 0) break; }
                cmd[ci++] = *p++;
            }
            if (*p == ')') p++;
            cmd[ci] = '\0';

            /* Expand $vars in the inner command */
            char ecmd[LINE_MAX];
            expand_vars(cmd, ecmd, LINE_MAX);

            /* Append " > __csub__" and execute via full shell_exec so that
             * pipes, redirects, and all shell features work inside $().  */
            char redirected[LINE_MAX + 14];
            int ri = 0;
            while (ecmd[ri] && ri < LINE_MAX - 1) { redirected[ri] = ecmd[ri]; ri++; }
            static const char redir_suffix[] = " > __csub__";
            for (int i = 0; redir_suffix[i]; i++) redirected[ri++] = redir_suffix[i];
            redirected[ri] = '\0';

            ramfs_remove("__csub__");
            shell_exec(redirected);

            /* Read output, trim trailing newlines, newlines → spaces */
            uint64_t sz = 0;
            const char *data = ramfs_read("__csub__", &sz);
            if (data) {
                while (sz > 0 && data[sz - 1] == '\n') sz--;
                for (uint64_t i = 0; i < sz && oi + 1 < outsz; i++)
                    out[oi++] = (data[i] == '\n') ? ' ' : data[i];
            }
            ramfs_remove("__csub__");
        } else {
            out[oi++] = *p++;
        }
    }
    out[oi] = '\0';
}

/* ── Integer helpers shared by cmd_while, cmd_if, cmd_let ────────────────*/
static long str_to_long(const char *s) {
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    long v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

/* Evaluate a [ EXPR ] test.  'expr' is the content inside the brackets,
 * with leading/trailing spaces already trimmed.                         */
static int eval_test(const char *expr) {
    char tok[3][64];
    int  ntok = 0;
    const char *p = expr;
    while (*p && ntok < 3) {
        while (*p == ' ') p++;
        if (!*p) break;
        int ti = 0;
        while (*p && *p != ' ' && ti < 63) tok[ntok][ti++] = *p++;
        tok[ntok][ti] = '\0';
        ntok++;
    }
    if (ntok == 0) return 0;
    if (ntok == 1) return tok[0][0] != '\0';
    if (ntok == 2) {
        const char *op = tok[0], *a = tok[1];
        if (str_eq(op, "-z"))  return a[0] == '\0';              /* empty string */
        if (str_eq(op, "-n"))  return a[0] != '\0';              /* non-empty string */
        if (str_eq(op, "-e") || str_eq(op, "-f")) {              /* file exists */
            uint64_t sz = 0;
            if (ramfs_read(a, &sz)) return 1;
            return vfs_open(a, &sz) != (void *)0;
        }
        if (str_eq(op, "!"))   return a[0] == '\0';              /* logical not of string */
    }
    if (ntok == 3) {
        const char *a = tok[0], *op = tok[1], *b = tok[2];
        if (op[0]=='=' && op[1]=='\0') return str_eq(a, b);
        if (op[0]=='!' && op[1]=='=')  return !str_eq(a, b);
        long la = str_to_long(a), lb = str_to_long(b);
        if (str_eq(op, "-eq")) return la == lb;
        if (str_eq(op, "-ne")) return la != lb;
        if (str_eq(op, "-lt")) return la <  lb;
        if (str_eq(op, "-le")) return la <= lb;
        if (str_eq(op, "-gt")) return la >  lb;
        if (str_eq(op, "-ge")) return la >= lb;
    }
    return 0;
}

/* ── cmd_while ────────────────────────────────────────────────────────────
 * Syntax: while [ EXPR ]; do BODY; done
 * Re-evaluates EXPR (with fresh $var expansion) on every iteration.
 * A safety cap of 10000 iterations prevents runaway loops.              */
static void cmd_while(const char *line) {
    const char *p = line + 6;   /* skip "while " */
    while (*p == ' ') p++;

    /* Parse [ EXPR ] */
    if (*p != '[') { vga_print("while: expected '['\n"); return; }
    p++;
    while (*p == ' ') p++;

    const char *expr_start = p;
    while (*p && *p != ']') p++;
    if (*p != ']') { vga_print("while: missing ']'\n"); return; }
    uint64_t elen = (uint64_t)(p - expr_start);
    while (elen > 0 && expr_start[elen - 1] == ' ') elen--;
    char expr[128];
    if (elen >= 128) elen = 127;
    for (uint64_t i = 0; i < elen; i++) expr[i] = expr_start[i];
    expr[elen] = '\0';
    p++;   /* skip ']' */
    while (*p == ' ') p++;

    /* Expect "; do " */
    if (!(p[0]==';' && p[1]==' ' && p[2]=='d' && p[3]=='o' &&
          (p[4]==' ' || p[4]=='\0'))) {
        vga_print("while: expected '; do'\n"); return;
    }
    p += 4;   /* skip "; do" */
    while (*p == ' ') p++;

    /* Find "; done" — last occurrence */
    const char *body_start = p;
    const char *done_pos = (void *)0;
    for (const char *q = body_start; *q; q++) {
        if (q[0]==';' && q[1]==' ' &&
            q[2]=='d' && q[3]=='o' && q[4]=='n' && q[5]=='e' &&
            (q[6]=='\0' || q[6]==' '))
            done_pos = q;
    }

    static char body[EXPAND_MAX];
    uint64_t body_len;
    if (done_pos) {
        body_len = (uint64_t)(done_pos - body_start);
    } else {
        body_len = 0;
        while (body_start[body_len]) body_len++;
        if (body_len >= 4 &&
            body_start[body_len-4]=='d' && body_start[body_len-3]=='o' &&
            body_start[body_len-2]=='n' && body_start[body_len-1]=='e') {
            body_len -= 4;
        } else {
            vga_print("while: missing 'done'\n"); return;
        }
    }
    while (body_len > 0 &&
           (body_start[body_len-1]==' ' || body_start[body_len-1]==';'))
        body_len--;
    if (body_len >= EXPAND_MAX) body_len = EXPAND_MAX - 1;
    for (uint64_t i = 0; i < body_len; i++) body[i] = body_start[i];
    body[body_len] = '\0';

    if (body_len == 0) { vga_print("while: empty body\n"); return; }

    /* Execute loop */
    int limit = 10000;
    while (limit-- > 0) {
        char expanded_expr[128];
        expand_vars(expr, expanded_expr, 128);
        if (!eval_test(expanded_expr)) break;
        shell_exec_multi(body);
        if (shell_exit)                                 break;
        if (shell_break)    { shell_break    = 0; break; }
        if (shell_continue) { shell_continue = 0; /* re-check condition */ }
    }
    if (limit <= 0) vga_print("while: iteration limit reached\n");
}

/* ── cmd_if ───────────────────────────────────────────────────────────────
 * Syntax (single line):
 *   if [ EXPR ]; then BODY; fi
 *   if [ EXPR ]; then BODY; else BODY2; fi                              */
static void cmd_if(const char *line) {
    /* Skip "if " */
    const char *p = line + 3;
    while (*p == ' ') p++;

    /* Collect the test expression: expect "[ EXPR ]" */
    if (*p != '[') { vga_print("if: expected '['\n"); return; }
    p++;   /* skip '[' */
    while (*p == ' ') p++;

    /* Find matching ']' */
    const char *expr_start = p;
    while (*p && *p != ']') p++;
    if (*p != ']') { vga_print("if: missing ']'\n"); return; }
    uint64_t elen = (uint64_t)(p - expr_start);
    while (elen > 0 && expr_start[elen - 1] == ' ') elen--;  /* rtrim */
    char expr[128];
    if (elen >= 128) elen = 127;
    for (uint64_t i = 0; i < elen; i++) expr[i] = expr_start[i];
    expr[elen] = '\0';
    p++;   /* skip ']' */
    while (*p == ' ') p++;

    /* Expect "; then " */
    if (!(p[0]==';' && p[1]==' ' && p[2]=='t' && p[3]=='h' && p[4]=='e' &&
          p[5]=='n' && (p[6]==' '||p[6]=='\0'))) {
        vga_print("if: expected '; then'\n"); return;
    }
    p += 6;   /* skip "; then" */
    while (*p == ' ') p++;

    /* Find "; else" or "; fi" */
    const char *then_body_start = p;
    const char *else_pos = (void *)0;
    const char *fi_pos   = (void *)0;

    for (const char *q = p; *q; q++) {
        if (q[0]==';' && q[1]==' ') {
            if (q[2]=='e' && q[3]=='l' && q[4]=='s' && q[5]=='e' &&
                (q[6]==' '||q[6]=='\0'))
                else_pos = q;
            if (q[2]=='f' && q[3]=='i' && (q[4]=='\0'||q[4]==' '))
                fi_pos = q;
        }
    }
    /* Also check if line ends with " fi" (without preceding semicolon) */
    if (!fi_pos) {
        uint64_t ll = 0; while (line[ll]) ll++;
        if (ll >= 3 && line[ll-3]==' ' && line[ll-2]=='f' && line[ll-1]=='i')
            /* we won't need fi_pos exactly in this branch */;
        else { vga_print("if: missing 'fi'\n"); return; }
    }

    /* Extract then-body and optional else-body (static: reduce stack usage) */
    static char then_body[EXPAND_MAX];
    static char else_body[EXPAND_MAX];
    else_body[0] = '\0';

    if (else_pos && fi_pos && else_pos < fi_pos) {
        /* if [ ]; then THEN; else ELSE; fi */
        uint64_t tlen = (uint64_t)(else_pos - then_body_start);
        while (tlen > 0 && (then_body_start[tlen-1]==' '||then_body_start[tlen-1]==';'))
            tlen--;
        if (tlen >= EXPAND_MAX) tlen = EXPAND_MAX - 1;
        for (uint64_t i = 0; i < tlen; i++) then_body[i] = then_body_start[i];
        then_body[tlen] = '\0';

        const char *else_start = else_pos + 2;   /* skip "; " */
        while (*else_start && *else_start != ' ') else_start++;  /* skip "else" */
        while (*else_start == ' ') else_start++;
        uint64_t elen2 = (uint64_t)(fi_pos - else_start);
        while (elen2 > 0 && (else_start[elen2-1]==' '||else_start[elen2-1]==';'))
            elen2--;
        if (elen2 >= EXPAND_MAX) elen2 = EXPAND_MAX - 1;
        for (uint64_t i = 0; i < elen2; i++) else_body[i] = else_start[i];
        else_body[elen2] = '\0';
    } else {
        /* if [ ]; then BODY; fi */
        const char *end = fi_pos ? fi_pos : (void *)0;
        uint64_t tlen;
        if (end) {
            tlen = (uint64_t)(end - then_body_start);
        } else {
            tlen = 0; while (then_body_start[tlen]) tlen++;
            /* strip trailing " fi" */
            if (tlen >= 3 && then_body_start[tlen-3]==' ' &&
                then_body_start[tlen-2]=='f' && then_body_start[tlen-1]=='i')
                tlen -= 3;
        }
        while (tlen > 0 && (then_body_start[tlen-1]==' '||then_body_start[tlen-1]==';'))
            tlen--;
        if (tlen >= EXPAND_MAX) tlen = EXPAND_MAX - 1;
        for (uint64_t i = 0; i < tlen; i++) then_body[i] = then_body_start[i];
        then_body[tlen] = '\0';
    }

    /* Evaluate and execute */
    /* $var expansion in expr happens via expand_vars before eval_test */
    char expanded_expr[128];
    expand_vars(expr, expanded_expr, 128);

    if (eval_test(expanded_expr)) {
        if (then_body[0]) shell_exec_multi(then_body);
    } else {
        if (else_body[0]) shell_exec_multi(else_body);
    }
}

/* ── Commands ─────────────────────────────────────────────────────────────── */
static void cmd_help(void) {
    sh_print("  help              this message\n");
    sh_print("  clear             clear the screen\n");
    sh_print("  echo <text>       print text\n");
    sh_print("  uptime            seconds since boot\n");
    sh_print("  ls                list files (initrd + ramfs)\n");
    sh_print("  cat <file>        print a file\n");
    sh_print("  write <f> <text>  write text to ramfs file\n");
    sh_print("  meminfo           kernel heap statistics\n");
    sh_print("  malloc <bytes>    allocate N bytes, print address\n");
    sh_print("  free <addr>       free a previously allocated block\n");
    sh_print("  ps                list running tasks\n");
    sh_print("  spawn r0|r3       start a background task\n");
    sh_print("  kill <id>         terminate a task by id\n");
    sh_print("  rm <file>           remove a ramfs file\n");
    sh_print("  name=value          set shell variable\n");
    sh_print("  printenv            list all shell variables\n");
    sh_print("  exec <file> [a1] [a2]        run ELF (foreground)\n");
    sh_print("  exec <file> [a1] [a2] &      run ELF in background\n");
    sh_print("  cmd > file                   redirect stdout to file\n");
    sh_print("  cmd >> file                  append stdout to file\n");
    sh_print("  A | B | C                    pipeline (multi-stage)\n");
    sh_print("  cmd1; cmd2; cmd3             run commands in sequence\n");
    sh_print("  for V in a b c; do CMD; done    iterate over items\n");
    sh_print("  while [ EXPR ]; do CMD; done   loop while condition holds\n");
    sh_print("  if [ EXPR ]; then CMD; fi      conditional (else optional)\n");
    sh_print("    EXPR: STR = STR  STR != STR  N -eq|-ne|-lt|-le|-gt|-ge N\n");
    sh_print("  let VAR=EXPR    integer arithmetic (e.g. let n=$n+1)\n");
    sh_print("  break / continue / exit   loop control / stop script\n");
    sh_print("  VAR=$(exec CMD)    command substitution (capture output)\n");
    sh_print("  setlayout [us|it]  show or change keyboard layout\n");
    sh_print("  --- utenti/sicurezza ---\n");
    sh_print("  whoami | users              utente corrente / elenco utenti\n");
    sh_print("  login | logout | su [user]  autenticazione / cambio utente\n");
    sh_print("  useradd <nome>              crea utente (solo root)\n");
    sh_print("  passwd [user]               cambia password (root per altri)\n");
    sh_print("  hwinfo             show hardware compatibility info\n");
    sh_print("  sysmon             system monitor (uptime, RAM, network, display)\n");
    sh_print("  ifconfig           show NIC / IP configuration\n");
    sh_print("  dhcp               obtain IP address via DHCP\n");
    sh_print("  ntp [server-ip]    sync clock from NTP (default: time.google.com)\n");
    sh_print("  date               show current date/time\n");
    sh_print("  nslookup <host>    resolve hostname to IP via DNS\n");
    sh_print("  mount              detect & mount FAT32 disk on /mnt\n");
    sh_print("  df                 show /mnt disk usage\n");
    sh_print("  ls /mnt[/sub]      list FAT32 directory\n");
    sh_print("  cat /mnt/<file>    print FAT32 file\n");
    sh_print("  cp <src> /mnt/<f>  copy file to FAT32 disk\n");
    sh_print("  cp /mnt/<f> <dst>  copy file from FAT32 disk to ramfs\n");
    sh_print("  rm /mnt/<file>     delete file from FAT32 disk\n");
    sh_print("  mkdir /mnt/<dir>   create directory on FAT32 disk\n");
    sh_print("  wget <url> [dest]  download file from internet to /mnt\n");
    sh_print("  source F a b    run script; $0=F $1=a $2=b $#=count\n");
    sh_print("    (+ sed: exec sed s/OLD/NEW/[g] [file])\n");
    sh_print("  read VAR        read a line from keyboard into variable\n");
    sh_print("  write F TEXT    write TEXT to ramfs file (\\n = newline)\n");
    sh_print("  append F TEXT   append TEXT+newline to ramfs file\n");
    sh_print("  source FILE     execute FILE as a shell script\n");
    sh_print("    (initrd: cat tee cp rm grep sort head tail uniq seq sleep tr cut)\n");
}

static void cmd_uptime(void) {
    sh_print("uptime: ");
    sh_print_dec64(timer_ticks / 100);
    sh_print("s (");
    sh_print_dec64(timer_ticks);
    sh_print(" ticks)\n");
}

/* Diagnostica: innesca deliberatamente un'eccezione CPU per validare il
 * gestore unificato (idt.c).  Il fault avviene nel task shell (id>0), quindi
 * il kernel deve stampare la diagnostica e terminare SOLO la shell, restando
 * in piedi.  Uso: fault [div0|ud|gp|pf]  (default: ud). */
static void cmd_fault(const char *arg) {
    if (str_eq(arg, "div0")) {
        sh_print("fault: divide-by-zero (#0)\n");
        volatile int zero = 0, one = 1;
        volatile int r = one / zero;   /* volatile: niente constant-folding */
        (void)r;
    } else if (str_eq(arg, "gp")) {
        sh_print("fault: general protection, lettura non-canonica (#13)\n");
        volatile uint64_t v = *(volatile uint64_t *)0xDEAD000000000000ULL;
        (void)v;
    } else if (str_eq(arg, "pf")) {
        sh_print("fault: page fault, scrittura non mappata (#14)\n");
        *(volatile uint64_t *)0x0000050000000000ULL = 1;
    } else if (str_eq(arg, "badsys")) {
        /* Verifica la validazione dei puntatori (M95): SYS_STAT con path NULL
         * deve essere rifiutato con -1 senza dereferenziare nulla. */
        uint64_t ret;
#ifdef HYENA_ARM64
        ret = (uint64_t)-1ULL;   /* niente int 0x80 su ARM (svc) — test x86 */
#else
        __asm__ volatile("int $0x80"
                         : "=a"(ret)
                         : "a"((uint64_t)SYS_STAT), "D"((uint64_t)0), "S"((uint64_t)0)
                         : "rcx", "rdx", "r11", "memory");
#endif
        sh_print("SYS_STAT(NULL) -> ret=");
        sh_print_dec64(ret);
        sh_print(ret == (uint64_t)-1ULL ? "  [OK: rifiutato]\n" : "  [FAIL]\n");
        return;
    } else {
        sh_print("fault: invalid opcode (#6)\n");
#ifdef HYENA_ARM64
        __asm__ volatile("udf #0");
#else
        __asm__ volatile("ud2");
#endif
    }
    sh_print("fault: (non raggiunto)\n");
}

static void ls_cb(const char *name) {
    sh_print("  ");
    sh_print(name);
    sh_putchar('\n');
}

static void mnt_ls_cb(const char *name, uint32_t size, int is_dir) {
    sh_print("  "); sh_print(name);
    if (is_dir) sh_putchar('/');
    sh_print("  "); sh_print_dec64(size); sh_putchar('\n');
}

static void ext2_mode_str(uint16_t mode, char out[11]);   /* def. più sotto */

/* Costruisce un path assoluto da `arg` (assoluto o relativo alla CWD). */
static void sh_abs(const char *arg, char *out) {
    if (arg[0] == '/') {
        int i = 0; while (i < 158 && arg[i]) { out[i] = arg[i]; i++; } out[i] = '\0';
        return;
    }
    const char *cwd = task_getcwd(); int i = 0;
    while (i < 158 && cwd[i]) { out[i] = cwd[i]; i++; }
    if (i > 0 && out[i-1] != '/' && arg[0]) out[i++] = '/';
    for (int j = 0; i < 158 && arg[j]; j++) out[i++] = arg[j];
    out[i] = '\0';
}

/* Callback di ls unificato: mostra i permessi (stile ls -l) per ogni FS. */
static void vfs_ls_print(const char *name, int is_dir, uint32_t size,
                         uint16_t mode, uint16_t uid, uint16_t gid) {
    char perm[11]; ext2_mode_str(mode ? mode : (uint16_t)(is_dir ? 040755 : 0100644), perm);
    sh_print(perm); sh_print("  ");
    sh_print_dec64(uid); sh_putchar(':'); sh_print_dec64(gid); sh_print("  ");
    sh_print_dec64(size); sh_print("\t"); sh_print(name);
    if (is_dir) sh_putchar('/');
    sh_putchar('\n');
}

static void cmd_ls(const char *arg) {
    while (*arg == ' ') arg++;
    char path[160]; sh_abs(arg, path);
    const char *rel; vfs_fs_t t = vfs2_typeof(path, &rel);
    if (t != VFS_NONE) {                     /* path sotto un mount (FAT32/ext2) */
        int r = vfs2_readdir(path, vfs_ls_print, task_getuid(), task_getgid());
        if (r == -1)     sh_print("ls: permesso negato\n");
        else if (!r)     sh_print("ls: non trovato o non e' una directory\n");
        return;
    }
    /* Root "/" o path non montato → vista dei mount + initrd + ramfs. */
    sh_print("mount:\n");
    for (int i = 0; i < vfs2_mount_count(); i++) {
        vfs_fs_t ty; const char *nm = vfs2_mount_name(i, &ty);
        sh_print("  "); sh_print(nm);
        sh_print(ty == VFS_EXT2 ? "  [ext2]\n" : "  [fat32]\n");
    }
    sh_print("initrd:\n");
    vfs_ls(ls_cb);
    sh_print("ramfs:\n");
    ramfs_ls(ls_cb);
}

static void cmd_meminfo(void) {
    sh_print("RAM free    : "); sh_print_dec64(pmm_get_free() * 4 / 1024);
    sh_print(" MB ("); sh_print_dec64(pmm_get_free()); sh_print(" frames)\n");
    sh_print("RAM total   : "); sh_print_dec64(pmm_get_total() * 4 / 1024); sh_print(" MB\n");
    sh_print("heap frames : "); sh_print_dec64(kmalloc_nframes());    sh_putchar('\n');
    sh_print("bytes used  : "); sh_print_dec64(kmalloc_bytes_used()); sh_putchar('\n');
    sh_print("bytes free  : "); sh_print_dec64(kmalloc_bytes_free()); sh_putchar('\n');
}

/* Parse a simple decimal or 0x-prefixed hex number. */
static uint64_t parse_num(const char *s) {
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        uint64_t v = 0;
        for (; *s; s++) {
            uint8_t d;
            if (*s >= '0' && *s <= '9')      d = (uint8_t)(*s - '0');
            else if (*s >= 'a' && *s <= 'f') d = (uint8_t)(*s - 'a' + 10);
            else if (*s >= 'A' && *s <= 'F') d = (uint8_t)(*s - 'A' + 10);
            else break;
            v = v * 16 + d;
        }
        return v;
    }
    uint64_t v = 0;
    for (; *s >= '0' && *s <= '9'; s++) v = v * 10 + (uint64_t)(*s - '0');
    return v;
}

static void cmd_malloc(const char *arg) {
    uint64_t size = parse_num(arg);
    if (size == 0) { sh_print("usage: malloc <bytes>\n"); return; }
    void *p = kmalloc(size);
    if (!p) { sh_print("kmalloc: out of memory\n"); return; }
    sh_print("allocated "); sh_print_dec64(size);
    sh_print(" bytes at "); sh_print_hex64((uint64_t)p); sh_putchar('\n');
}

static void cmd_free(const char *arg) {
    uint64_t addr = parse_num(arg);
    if (addr == 0) { sh_print("usage: free <addr>\n"); return; }
    kfree((void *)addr);
    sh_print("freed "); sh_print_hex64(addr); sh_putchar('\n');
}

/* ── ps callback ─────────────────────────────────────────────────────────── */
static const char *state_name(task_state_t s) {
    if (s == TASK_RUNNING) return "running";
    if (s == TASK_READY)   return "ready";
    return "?";
}

static void ps_cb(uint32_t id, task_state_t state, uint8_t is_user,
                  uint8_t is_current) {
    sh_print("  [");
    sh_print_dec64(id);
    sh_print("] ");
    sh_print(is_user ? "ring3" : "ring0");
    sh_print("  ");
    sh_print(state_name(state));
    if (is_current) sh_print("  <--");
    sh_putchar('\n');
}

static void cmd_ps(void) {
    sh_print("  id   ring   state\n");
    sched_foreach(ps_cb);
}

static void cmd_spawn(const char *arg) {
    if (str_eq(arg, "r0")) {
        task_create(builtin_r0_task);
        vga_print("spawned ring-0 task\n");
    } else if (str_eq(arg, "r3")) {
        task_create_user(builtin_r3_task);
        vga_print("spawned ring-3 task\n");
    } else {
        vga_print("usage: spawn r0|r3\n");
    }
}

static void cmd_kill(const char *arg) {
    uint64_t id = parse_num(arg);
    if (id == 0) { sh_print("usage: kill <id>\n"); return; }
    sched_kill((uint32_t)id);
    sh_print("killed task "); sh_print_dec64(id); sh_putchar('\n');
}

static void fat_cat_chunk(const uint8_t *data, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) sh_putchar((char)data[i]);
}

static uint8_t g_cat_buf[131072];

static void cmd_cat(const char *name) {
    while (*name == ' ') name++;
    /* Path sotto un mount VFS (FAT32 /mnt, ext2 /data): dispatch unificato. */
    {
        char path[160]; sh_abs(name, path);
        const char *rel; vfs_fs_t t = vfs2_typeof(path, &rel);
        if (t != VFS_NONE) {
            uint32_t len = sizeof g_cat_buf;
            int r = vfs2_read(path, g_cat_buf, &len, task_getuid(), task_getgid());
            if (r == -1) { sh_print("cat: permesso negato\n"); return; }
            if (!r) { sh_print("cat: not found: "); sh_print(name); sh_putchar('\n'); return; }
            for (uint32_t i = 0; i < len; i++) sh_putchar((char)g_cat_buf[i]);
            if (len && g_cat_buf[len - 1] != '\n') sh_putchar('\n');
            return;
        }
    }
    /* Check ramfs first, then initrd */
    uint64_t size = 0;
    const char *rdata = ramfs_read(name, &size);
    if (rdata) {
        for (uint64_t i = 0; i < size; i++) sh_putchar(rdata[i]);
        if (size && rdata[size - 1] != '\n') sh_putchar('\n');
        return;
    }
    const uint8_t *data = vfs_open(name, &size);
    if (!data) {
        sh_print("cat: not found: "); sh_print(name); sh_putchar('\n');
        return;
    }
    for (uint64_t i = 0; i < size; i++) sh_putchar((char)data[i]);
    if (size && data[size - 1] != '\n') sh_putchar('\n');
}

/* ── unescape ─────────────────────────────────────────────────────────────
 * Process backslash escapes in src → dst:  \n → newline, \t → tab,
 * \\ → backslash.  Returns number of bytes written (excluding NUL).     */
static uint64_t unescape(const char *src, char *dst, uint64_t dsz) {
    uint64_t di = 0;
    for (const char *p = src; *p && di + 1 < dsz; p++) {
        if (p[0] == '\\' && p[1]) {
            p++;
            if (*p == 'n')       dst[di++] = '\n';
            else if (*p == 't')  dst[di++] = '\t';
            else if (*p == '\\') dst[di++] = '\\';
            else { dst[di++] = '\\'; if (di + 1 < dsz) dst[di++] = *p; }
        } else {
            dst[di++] = *p;
        }
    }
    dst[di] = '\0';
    return di;
}

/* Parse the leading filename out of "FILENAME REST", returning pointer
 * to REST (after the space) and writing name to namebuf[32].            */
static const char *parse_filename_arg(const char *arg, char *namebuf) {
    const char *p = arg;
    while (*p && *p != ' ') p++;
    uint64_t nlen = (uint64_t)(p - arg);
    if (nlen == 0 || nlen >= 32) return (void *)0;
    for (uint64_t i = 0; i < nlen; i++) namebuf[i] = arg[i];
    namebuf[nlen] = '\0';
    return *p ? p + 1 : p;   /* pointer to content (may be empty string) */
}

/* ── cmd_write ────────────────────────────────────────────────────────── */
static void cmd_write(const char *arg) {
    char namebuf[32];
    const char *content = parse_filename_arg(arg, namebuf);
    if (!content) { vga_print("usage: write <name> <text>\n"); return; }

    /* Process \n and \t escapes so multi-line scripts can be written */
    char unescaped[1024];
    uint64_t clen = unescape(content, unescaped, sizeof(unescaped));
    if (ramfs_write(namebuf, unescaped, clen) < 0)
        vga_print("write: out of memory\n");
    else {
        vga_print("wrote "); vga_print_dec64(clen);
        vga_print(" bytes to "); vga_print(namebuf); vga_putchar('\n');
    }
}

/* ── cmd_append ───────────────────────────────────────────────────────────
 * Append a line (with \n terminator) to a ramfs file.
 * Processes backslash escapes in TEXT before writing.
 * Usage:  append FILENAME TEXT                                           */
static void cmd_append(const char *arg) {
    char namebuf[32];
    const char *text = parse_filename_arg(arg, namebuf);
    if (!text) { vga_print("usage: append <name> <text>\n"); return; }

    char combined[1024];
    uint64_t pos = 0;

    /* Copy existing content, ensure it ends with \n */
    uint64_t existing_sz = 0;
    const char *existing = ramfs_read(namebuf, &existing_sz);
    if (existing) {
        for (uint64_t i = 0; i < existing_sz && pos + 1 < sizeof(combined); i++)
            combined[pos++] = existing[i];
    }
    if (pos > 0 && combined[pos - 1] != '\n')
        combined[pos++] = '\n';

    /* Unescape and append new line */
    char unescaped[256];
    uint64_t ulen = unescape(text, unescaped, sizeof(unescaped));
    for (uint64_t i = 0; i < ulen && pos + 2 < sizeof(combined); i++)
        combined[pos++] = unescaped[i];
    combined[pos++] = '\n';
    combined[pos]   = '\0';

    if (ramfs_write(namebuf, combined, pos) < 0)
        vga_print("append: out of memory\n");
}

/* ── cmd_read ─────────────────────────────────────────────────────────────
 * Read one line from keyboard/serial into a shell variable.
 * Usage:  read VARNAME                                                   */
static void cmd_read(const char *arg) {
    /* skip spaces, extract variable name */
    while (*arg == ' ') arg++;
    char varname[VAR_NAME_MAX + 1];
    int vlen = 0;
    while (*arg && *arg != ' ' && vlen < VAR_NAME_MAX)
        varname[vlen++] = *arg++;
    varname[vlen] = '\0';
    if (vlen == 0) { vga_print("read: usage: read VARNAME\n"); return; }

    char buf[VAR_VALUE_MAX + 1];
    int len = 0;
    for (;;) {
        char c = kb_getchar();
        if (c == '\n' || c == '\r') break;
        if (c == '\b') {
            if (len > 0) { len--; vga_putchar('\b'); }
            continue;
        }
        if (len < VAR_VALUE_MAX) {
            buf[len++] = c;
            vga_putchar(c);
        }
    }
    vga_putchar('\n');
    buf[len] = '\0';
    var_set(varname, buf);
}

/* ── cmd_source ───────────────────────────────────────────────────────────
 * Execute a ramfs (or initrd) file as a shell script, line by line.
 * Lines starting with '#' are treated as comments and skipped.
 * Usage:  source FILENAME                                                */
/* Save/restore positional vars $0..$9 and $# around a source call. */
static void pos_save(char saved[11][VAR_VALUE_MAX + 1]) {
    for (int i = 0; i <= 9; i++) {
        char key[3] = { (char)('0' + i), '\0', '\0' };
        const char *v = var_get(key);
        int j = 0;
        if (v) while (v[j] && j < VAR_VALUE_MAX) { saved[i][j] = v[j]; j++; }
        saved[i][j] = '\0';
    }
    const char *v = var_get("#");
    int j = 0;
    if (v) while (v[j] && j < VAR_VALUE_MAX) { saved[10][j] = v[j]; j++; }
    saved[10][j] = '\0';
}

static void pos_restore(char saved[11][VAR_VALUE_MAX + 1]) {
    for (int i = 0; i <= 9; i++) {
        char key[3] = { (char)('0' + i), '\0', '\0' };
        var_set(key, saved[i]);
    }
    var_set("#", saved[10]);
}

/* ── cmd_shift ────────────────────────────────────────────────────────────
 * Shift positional parameters: $2→$1, $3→$2, ..., $#--.
 * shift [N] shifts N times (default 1).                                  */
static void cmd_shift(const char *arg) {
    int n = 1;
    while (*arg == ' ') arg++;
    if (*arg >= '1' && *arg <= '9') n = *arg - '0';
    for (int s = 0; s < n; s++) {
        const char *cnt = var_get("#");
        int argc = 0;
        if (cnt) while (*cnt >= '0' && *cnt <= '9') argc = argc*10 + (*cnt++ - '0');
        if (argc <= 0) return;
        for (int i = 1; i <= argc; i++) {
            char key[3]  = { (char)('0' + i),     '\0', '\0' };
            char prev[3] = { (char)('0' + i - 1), '\0', '\0' };
            const char *v = var_get(key);
            var_set(prev, v ? v : "");
        }
        argc--;
        char nbuf[4]; int ni = 0;
        if (argc == 0) { nbuf[ni++] = '0'; }
        else { int tmp = argc; while (tmp) { nbuf[ni++] = (char)('0'+tmp%10); tmp/=10; }
               for (int l=0,r=ni-1;l<r;l++,r--){char t=nbuf[l];nbuf[l]=nbuf[r];nbuf[r]=t;} }
        nbuf[ni] = '\0';
        var_set("#", nbuf);
    }
}

/* ── cmd_source ───────────────────────────────────────────────────────────
 * Execute a file as a shell script.
 * Extra words after FILENAME are passed as positional parameters:
 *   source FILE arg1 arg2 ...   →  $0=FILE  $1=arg1  $2=arg2  $#=N
 * Lines starting with '#' are skipped as comments.
 * The 'exit' builtin stops execution early.                             */
static void cmd_source(const char *arg) {
    while (*arg == ' ') arg++;
    if (!*arg) { vga_print("source: usage: source FILENAME [args]\n"); return; }

    /* Extract filename */
    char namebuf[32];
    const char *rest = parse_filename_arg(arg, namebuf);
    if (!rest) { vga_print("source: invalid filename\n"); return; }

    uint64_t size = 0;
    const char *data = ramfs_read(namebuf, &size);
    if (!data) {
        const uint8_t *idata = vfs_open(namebuf, &size);
        if (idata) data = (const char *)idata;
    }
    if (!data) {
        vga_print("source: not found: "); vga_print(namebuf); vga_putchar('\n');
        return;
    }

    /* Save previous positional vars and set new ones */
    char saved[11][VAR_VALUE_MAX + 1];
    pos_save(saved);

    var_set("0", namebuf);
    int nargs = 0;
    const char *p = rest;
    while (*p && nargs < 9) {
        while (*p == ' ') p++;
        if (!*p) break;
        char item[VAR_VALUE_MAX + 1]; int il = 0;
        while (*p && *p != ' ' && il < VAR_VALUE_MAX) item[il++] = *p++;
        item[il] = '\0';
        if (il > 0) {
            char key[3] = { (char)('0' + nargs + 1), '\0', '\0' };
            var_set(key, item);
            nargs++;
        }
    }
    /* clear unused positional vars */
    for (int i = nargs + 1; i <= 9; i++) {
        char key[3] = { (char)('0' + i), '\0', '\0' };
        var_set(key, "");
    }
    /* set $# */
    char hbuf[12]; int hi = 0;
    int tmp = nargs;
    if (tmp == 0) { hbuf[hi++] = '0'; }
    else { char t[12]; int ti = 0; while (tmp) { t[ti++] = (char)('0'+tmp%10); tmp/=10; }
           for (int i=ti-1;i>=0;i--) hbuf[hi++]=t[i]; }
    hbuf[hi] = '\0';
    var_set("#", hbuf);

    /* Execute line by line */
    char line[LINE_MAX];
    uint64_t llen = 0;
    for (uint64_t i = 0; i <= size; i++) {
        char c = (i < size) ? data[i] : '\n';
        if (c == '\n') {
            while (llen > 0 && (line[llen-1] == ' ' || line[llen-1] == '\r')) llen--;
            line[llen] = '\0';
            if (llen > 0 && line[0] != '#')
                shell_exec_multi(line);
            llen = 0;
            if (shell_exit) { shell_exit = 0; break; }
            if (shell_break || shell_continue) break;
        } else if (c != '\r' && llen < LINE_MAX - 1) {
            line[llen++] = c;
        }
    }

    pos_restore(saved);
}

static int sh_deny_system(const char *p);   /* /mnt/system: solo root (def. sotto) */

static void cmd_rm(const char *name) {
    while (*name == ' ') name++;
    if (!name[0]) { sh_print("usage: rm <file>\n"); return; }
    if (str_starts(name, "/mnt/")) {
        if (!fat32_ready()) { sh_print("rm: /mnt not mounted\n"); return; }
        if (sh_deny_system(name)) return;
        if (!fat32_remove(name + 5)) {
            sh_print("rm: not found: "); sh_print(name); sh_putchar('\n');
        }
        return;
    }
    if (ramfs_remove(name) < 0) {
        sh_print("rm: not found: "); sh_print(name); sh_putchar('\n');
    }
}

/* ── cp: copy between ramfs/initrd ↔ FAT32 ───────────────────────────────── */
/* Static read buffer for cp /mnt/src → ramfs (max 128 KB) */
static uint8_t g_cp_buf[131072];

static void cmd_cp(const char *args) {
    /* Parse "src dst" */
    char src[64], dst[64];
    uint32_t i = 0;
    while (*args == ' ') args++;
    while (*args && *args != ' ' && i < 63) src[i++] = *args++;
    src[i] = 0;
    while (*args == ' ') args++;
    i = 0;
    while (*args && i < 63) dst[i++] = *args++;
    dst[i] = 0;

    if (!src[0] || !dst[0]) { sh_print("usage: cp <src> <dst>\n"); return; }

    int src_mnt = str_starts(src, "/mnt/");
    int dst_mnt = str_starts(dst, "/mnt/");

    if (dst_mnt) {
        if (!fat32_ready()) { sh_print("cp: /mnt not mounted\n"); return; }
        if (sh_deny_system(dst)) return;
        /* Read from ramfs or initrd */
        uint64_t size = 0;
        const uint8_t *data = (const uint8_t *)ramfs_read(src, &size);
        if (!data) data = vfs_open(src, &size);
        if (!data) { sh_print("cp: not found: "); sh_print(src); sh_putchar('\n'); return; }
        if (!fat32_write(dst + 5, data, (uint32_t)size))
            sh_print("cp: write failed (disk full?)\n");
        return;
    }

    if (src_mnt) {
        if (!fat32_ready()) { sh_print("cp: /mnt not mounted\n"); return; }
        uint32_t sz = (uint32_t)sizeof g_cp_buf;
        if (!fat32_read(src + 5, g_cp_buf, &sz)) {
            sh_print("cp: not found: "); sh_print(src); sh_putchar('\n'); return;
        }
        ramfs_append(dst, (const char *)g_cp_buf, (uint64_t)sz);
        return;
    }

    sh_print("cp: use /mnt/ prefix for disk paths\n");
}

/* ── mount / df ───────────────────────────────────────────────────────────── */
/* ── mkdir ────────────────────────────────────────────────────────────────── */
static void cmd_mkdir(const char *arg) {
    while (*arg == ' ') arg++;
    if (!arg[0]) { sh_print("usage: mkdir /mnt/<dir>\n"); return; }
    if (str_starts(arg, "/mnt/")) {
        if (!fat32_ready()) { sh_print("mkdir: /mnt not mounted\n"); return; }
        if (sh_deny_system(arg)) return;
        if (!fat32_mkdir(arg + 5))
            sh_print("mkdir: failed (exists or disk full)\n");
        return;
    }
    sh_print("mkdir: only /mnt/ paths supported\n");
}

/* ── wget ─────────────────────────────────────────────────────────────────── */
/* Static scratch buffers for wget (BSS; not on stack) */
static uint8_t g_wget_rx[4096];
static char    g_wget_url[256];
static char    g_wget_host[128];
static char    g_wget_path[128];

/* Parse "http://host/path" → host and path.  Returns 1 on success. */
static int parse_url(const char *url, char *host_out, char *path_out) {
    if (!str_starts(url, "http://")) return 0;
    const char *p = url + 7;
    uint32_t hi = 0;
    while (*p && *p != '/' && hi < 127u) host_out[hi++] = *p++;
    host_out[hi] = 0;
    if (*p == '/') {
        uint32_t pi = 0;
        while (*p && pi < 127u) path_out[pi++] = *p++;
        path_out[pi] = 0;
    } else {
        path_out[0] = '/'; path_out[1] = 0;
    }
    return hi > 0u;
}

static void cmd_wget(const char *args) {
    while (*args == ' ') args++;
    if (!args[0]) { sh_print("usage: wget <url> [/mnt/dest]\n"); return; }
    if (!g_net_ready) { sh_print("wget: network not up (run 'dhcp' first)\n"); return; }
    if (!fat32_ready()) { sh_print("wget: /mnt not mounted (run 'mount' first)\n"); return; }

    /* Split "url destfile" */
    uint32_t ui = 0;
    const char *p = args;
    while (*p && *p != ' ' && ui < 255u) g_wget_url[ui++] = *p++;
    g_wget_url[ui] = 0;
    while (*p == ' ') p++;
    /* Destination: default = last path component in /mnt/ */
    const char *dest = p[0] ? p : (void*)0;

    if (!parse_url(g_wget_url, g_wget_host, g_wget_path)) {
        sh_print("wget: only http:// URLs supported\n"); return;
    }

    /* Derive default destination filename if not specified */
    char dest_path[64];
    if (!dest) {
        /* Use last path component */
        const char *slash = g_wget_path;
        for (const char *q = g_wget_path; *q; q++) if (*q == '/') slash = q;
        if (slash[1]) {
            uint32_t di = 0;
            const char *q = slash + 1;
            while (*q && di < 60u) dest_path[di++] = *q++;
            dest_path[di] = 0;
        } else {
            sh_print("wget: specify destination file\n"); return;
        }
    } else {
        uint32_t di = 0;
        while (*dest && di < 63u) dest_path[di++] = *dest++;
        dest_path[di] = 0;
    }

    /* Strip /mnt/ prefix from dest if present */
    const char *fat_dest = str_starts(dest_path, "/mnt/") ? dest_path + 5 : dest_path;

    sh_print("wget: resolving "); sh_print(g_wget_host); sh_print("... ");
    ip4_t server_ip = 0;
    if (!net_dns_resolve(g_wget_host, &server_ip)) {
        sh_print("FAILED (DNS)\n"); return;
    }
    char ipbuf[16]; net_fmt_ip(server_ip, ipbuf);
    sh_print(ipbuf); sh_putchar('\n');

    sh_print("wget: connecting to "); sh_print(ipbuf); sh_print(":80... ");
    if (!net_tcp_connect(server_ip, 80u)) {
        sh_print("FAILED (TCP)\n"); return;
    }
    sh_print("OK\n");

    /* HTTP GET request */
    static char g_req[512];
    uint32_t rlen = 0;
    const char *r = "GET "; for (; *r; r++) g_req[rlen++] = *r;
    r = g_wget_path; for (; *r; r++) g_req[rlen++] = *r;
    r = " HTTP/1.0\r\nHost: "; for (; *r; r++) g_req[rlen++] = *r;
    r = g_wget_host; for (; *r; r++) g_req[rlen++] = *r;
    r = "\r\nConnection: close\r\nUser-Agent: HyenaOS/1.0\r\n\r\n";
    for (; *r; r++) g_req[rlen++] = *r;

    net_tcp_send((const uint8_t *)g_req, rlen);

    /* Receive and store response; skip HTTP headers */
    sh_print("wget: downloading... ");
    int headers_done = 0;
    uint32_t body_bytes = 0;
    /* Use fat32_write in chunks: accumulate in g_wget_rx, flush when full */
    static uint8_t g_wget_body[65536];  /* 64 KB max download (BSS) */
    uint32_t body_len = 0;

    /* Header skip state */
    int nl_count = 0; /* consecutive \n chars (looking for \r\n\r\n) */
    int cr_last  = 0;

    for (;;) {
        int n = net_tcp_recv(g_wget_rx, sizeof g_wget_rx, 100u);
        if (n < 0) break;  /* connection closed */
        if (n == 0) {
            /* Timeout — check if connection still open */
            if (net_tcp_state() == 4 /* CLOSE_WAIT */ ||
                net_tcp_state() == 0 /* CLOSED */) break;
            continue;
        }
        for (int i = 0; i < n; i++) {
            uint8_t c = g_wget_rx[i];
            if (!headers_done) {
                /* Look for \r\n\r\n (end of HTTP headers) */
                if (c == '\r') { cr_last = 1; continue; }
                if (c == '\n') {
                    nl_count++;
                    if (nl_count >= 2) { headers_done = 1; }
                    cr_last = 0; continue;
                }
                nl_count = 0; cr_last = 0;
            } else {
                if (body_len < sizeof g_wget_body)
                    g_wget_body[body_len++] = c;
                body_bytes++;
            }
        }
        (void)cr_last;
    }
    net_tcp_close();

    if (body_bytes == 0) { sh_print("FAILED (empty body)\n"); return; }
    sh_print_dec64(body_bytes); sh_print(" bytes\n");

    if (sh_deny_system(fat_dest)) return;
    sh_print("wget: saving to /mnt/"); sh_print(fat_dest); sh_print("... ");
    if (fat32_write(fat_dest, g_wget_body, body_len))
        sh_print("OK\n");
    else
        sh_print("FAILED (write)\n");
}

static void cmd_mount(void) {
    if (!ata_ready()) {
        ata_init();
        if (!ata_ready()) { sh_print("mount: no ATA disk found\n"); return; }
    }
    fat32_init();
    if (!fat32_ready()) { sh_print("mount: FAT32 not found on disk\n"); return; }
    sh_print("mount: /mnt mounted (FAT32)\n");
    sh_print("  total: "); sh_print_dec64(fat32_total_kb()); sh_print(" KB\n");
    sh_print("  free : "); sh_print_dec64(fat32_free_kb());  sh_print(" KB\n");
}

static void cmd_df(void) {
    if (!fat32_ready()) { sh_print("df: /mnt not mounted (run: mount)\n"); return; }
    uint32_t total = fat32_total_kb(), free_kb = fat32_free_kb();
    sh_print("/mnt  total: "); sh_print_dec64(total);
    sh_print(" KB  used: "); sh_print_dec64(total - free_kb);
    sh_print(" KB  free: "); sh_print_dec64(free_kb); sh_print(" KB\n");
}

/* ── cmd_pwd ──────────────────────────────────────────────────────────────
 * Print the current working directory.                                       */
static void cmd_pwd(void) {
    sh_print(task_getcwd());
    sh_putchar('\n');
}

/* ── cmd_cd ───────────────────────────────────────────────────────────────
 * Change current working directory.
 * Accepts absolute paths and paths relative to the current CWD.
 * Validates that the target exists and is a directory on FAT32.             */
static void cmd_cd(const char *arg) {
    while (*arg == ' ') arg++;

    /* Build resolved absolute path */
    char resolved[128];
    if (arg[0] == '/') {
        /* Absolute path */
        int i = 0;
        while (i < 127 && arg[i]) { resolved[i] = arg[i]; i++; }
        resolved[i] = '\0';
    } else if (arg[0] == '\0') {
        /* cd with no argument → go to /mnt */
        resolved[0]='/'; resolved[1]='m'; resolved[2]='n';
        resolved[3]='t'; resolved[4]='\0';
    } else {
        /* Relative: prepend CWD */
        const char *cwd = task_getcwd();
        int ci = 0;
        while (ci < 127 && cwd[ci]) { resolved[ci] = cwd[ci]; ci++; }
        if (ci > 0 && resolved[ci-1] != '/') resolved[ci++] = '/';
        for (int i = 0; ci < 127 && arg[i]; i++, ci++) resolved[ci] = arg[i];
        resolved[ci] = '\0';
    }

    /* Normalise . and .. */
    char segs[16][64]; int nseg = 0;
    const char *p = resolved;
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
    char norm[128]; int ni = 0;
    for (int i = 0; i < nseg && ni < 126; i++) {
        norm[ni++] = '/';
        for (int k = 0; segs[i][k] && ni < 127; k++) norm[ni++] = segs[i][k];
    }
    if (ni == 0) { norm[0] = '/'; norm[1] = '\0'; }
    else norm[ni] = '\0';

    /* Validate — via VFS (funziona per qualsiasi mount: /mnt FAT32, /data ext2). */
    if (norm[0] == '/' && norm[1] == '\0') { task_setcwd("/"); return; }
    if (vfs2_is_mount(norm)) { task_setcwd(norm); return; }   /* root del mount  */
    const char *rel; vfs_fs_t t = vfs2_typeof(norm, &rel);
    if (t != VFS_NONE) {
        int is_dir = 0;
        if (!vfs2_stat(norm, NULL, &is_dir, task_getuid(), task_getgid())) {
            sh_print("cd: not found: "); sh_print(norm); sh_putchar('\n'); return;
        }
        if (!is_dir) {
            sh_print("cd: not a directory: "); sh_print(norm); sh_putchar('\n'); return;
        }
        task_setcwd(norm);
        return;
    }
    sh_print("cd: not found: "); sh_print(norm); sh_putchar('\n');
}

/* ── cmd_touch ────────────────────────────────────────────────────────────
 * Create an empty file on FAT32 if it doesn't already exist.                */
static void cmd_touch(const char *arg) {
    while (*arg == ' ') arg++;
    if (!*arg) { sh_print("usage: touch /mnt/<file>\n"); return; }
    if (!fat32_ready()) { sh_print("touch: /mnt not mounted\n"); return; }
    if (sh_deny_system(arg)) return;

    const char *fp = str_starts(arg, "/mnt/") ? arg + 5 : arg;
    uint32_t sz = 0;
    if (fat32_stat(fp, &sz, NULL)) {
        /* Already exists — nothing to do (we don't track mtime) */
        return;
    }
    if (!fat32_write(fp, (const uint8_t *)"", 0))
        sh_print("touch: failed (parent dir missing or disk full)\n");
}

/* ── cmd_mv ───────────────────────────────────────────────────────────────
 * Move / rename a file: both paths must be under /mnt/.
 * Strategy: read source → write destination → remove source.               */
static void cmd_mv(const char *args) {
    char src[64], dst[64]; uint32_t i = 0;
    while (*args == ' ') args++;
    while (*args && *args != ' ' && i < 63) src[i++] = *args++;
    src[i] = '\0';
    while (*args == ' ') args++;
    i = 0;
    while (*args && i < 63) dst[i++] = *args++;
    dst[i] = '\0';

    if (!src[0] || !dst[0]) { sh_print("usage: mv /mnt/<src> /mnt/<dst>\n"); return; }
    if (!str_starts(src, "/mnt/") || !str_starts(dst, "/mnt/")) {
        sh_print("mv: both paths must start with /mnt/\n"); return;
    }
    if (!fat32_ready()) { sh_print("mv: /mnt not mounted\n"); return; }
    if (sh_deny_system(src) || sh_deny_system(dst)) return;

    uint32_t sz = (uint32_t)sizeof g_cp_buf;
    if (!fat32_read(src + 5, g_cp_buf, &sz)) {
        sh_print("mv: not found: "); sh_print(src); sh_putchar('\n'); return;
    }
    if (!fat32_write(dst + 5, g_cp_buf, sz)) {
        sh_print("mv: write failed (disk full?)\n"); return;
    }
    fat32_remove(src + 5);
}

static void cmd_exec(const char *arg);   /* forward declaration — defined below */

/* ── cmd_pkg ──────────────────────────────────────────────────────────────
 * Minimal package manager.
 *   pkg list                — list programs in /mnt/bin/
 *   pkg install <url>       — download ELF → /mnt/bin/<name>
 *   pkg remove <name>       — delete from /mnt/bin/
 *   pkg run <name> [args]   — run installed program                          */

static void pkg_ls_cb(const char *name, uint32_t size, int is_dir) {
    if (is_dir) return;
    sh_print("  "); sh_print(name);
    sh_print(" ("); sh_print_dec64((uint64_t)size); sh_print(" bytes)\n");
}

/* Extract last '/' component from a URL path into out (max out_max-1 chars) */
static void pkg_basename(const char *url, char *out, uint32_t out_max) {
    const char *last = url;
    /* skip scheme (http://) */
    if (url[0]=='h' && url[1]=='t' && url[2]=='t' && url[3]=='p' && url[4]==':'
        && url[5]=='/' && url[6]=='/') {
        url += 7;
        /* skip host */
        while (*url && *url != '/') url++;
    }
    /* find last '/' in path */
    for (const char *p = url; *p; p++) if (*p == '/') last = p + 1;
    uint32_t i = 0;
    while (*last && *last != '?' && *last != '#' && i < out_max - 1u) out[i++] = *last++;
    out[i] = '\0';
}

static void cmd_pkg(const char *args) {
    while (*args == ' ') args++;

    /* ── pkg list ─────────────────────────────────────────────────────── */
    if (str_eq(args, "list") || str_starts(args, "list ")) {
        if (!fat32_ready()) { sh_print("pkg: /mnt not mounted (run: mount)\n"); return; }
        sh_print("Packages in /mnt/bin:\n");
        if (!fat32_ls("bin", pkg_ls_cb)) sh_print("  (empty or /mnt/bin missing)\n");
        return;
    }

    /* ── pkg install <url> ────────────────────────────────────────────── */
    if (str_starts(args, "install ")) {
        const char *url = args + 8;
        while (*url == ' ') url++;
        if (!*url) { sh_print("usage: pkg install <url>\n"); return; }

        /* Derive binary name from URL */
        char name[64];
        pkg_basename(url, name, sizeof name);
        if (!name[0]) { sh_print("pkg: cannot derive name from URL\n"); return; }

        /* Ensure /mnt/bin exists */
        if (fat32_ready()) fat32_mkdir("bin");   /* silently ignore if exists */

        /* Build wget args: "<url> /mnt/bin/<name>" */
        static char pkg_wargs[320];
        uint32_t pi = 0;
        for (const char *p = url; *p && pi < 255u; p++) pkg_wargs[pi++] = *p;
        pkg_wargs[pi++] = ' ';
        const char *pfx = "/mnt/bin/";
        while (*pfx) pkg_wargs[pi++] = *pfx++;
        for (const char *p = name; *p && pi < 319u; p++) pkg_wargs[pi++] = *p;
        pkg_wargs[pi] = '\0';

        sh_print("pkg: installing "); sh_print(name); sh_putchar('\n');
        cmd_wget(pkg_wargs);
        return;
    }

    /* ── pkg remove <name> ────────────────────────────────────────────── */
    if (str_starts(args, "remove ")) {
        const char *name = args + 7;
        while (*name == ' ') name++;
        if (!*name) { sh_print("usage: pkg remove <name>\n"); return; }
        if (!fat32_ready()) { sh_print("pkg: /mnt not mounted\n"); return; }

        char path[72]; uint32_t i = 0;
        const char *pfx = "bin/";
        while (*pfx) path[i++] = *pfx++;
        while (*name && i < 71u) path[i++] = *name++;
        path[i] = '\0';

        if (fat32_remove(path)) sh_print("pkg: removed\n");
        else { sh_print("pkg: not found: "); sh_print(args + 7); sh_putchar('\n'); }
        return;
    }

    /* ── pkg run <name> [args] ────────────────────────────────────────── */
    if (str_starts(args, "run ")) {
        const char *rest = args + 4;
        while (*rest == ' ') rest++;
        if (!*rest) { sh_print("usage: pkg run <name> [args]\n"); return; }
        /* Build "/mnt/bin/<name> [args]" and exec */
        static char pkg_eargs[128];
        uint32_t ei = 0;
        const char *pfx = "/mnt/bin/";
        while (*pfx) pkg_eargs[ei++] = *pfx++;
        while (*rest && ei < 127u) pkg_eargs[ei++] = *rest++;
        pkg_eargs[ei] = '\0';
        cmd_exec(pkg_eargs);
        return;
    }

    sh_print("usage: pkg list | pkg install <url> | pkg remove <name> | pkg run <name>\n");
}

/* ── cmd_edit ─────────────────────────────────────────────────────────────
 * edit [<path>]  — open path in the full-screen text editor.
 * If path is omitted, opens a new empty buffer.                              */
static void cmd_edit(const char *arg) {
    /* skip leading spaces */
    while (arg && *arg == ' ') arg++;
    editor_run(arg ? arg : "");
}

/* ── cmd_open ──────────────────────────────────────────────────────────────
 * Apre un file o una directory nella GUI: image viewer, text editor o file
 * manager in base all'estensione.                                            */
/* estensione immagine (png/jpg/jpeg/bmp/gif), case-insensitive */
static int path_is_image(const char *s, int n) {
    if (n < 4 || s[n-4] != '.') {
        if (n >= 5 && s[n-5] == '.') {   /* .jpeg */
            char a=s[n-4]|0x20,b=s[n-3]|0x20,c=s[n-2]|0x20,d=s[n-1]|0x20;
            return a=='j'&&b=='p'&&c=='e'&&d=='g';
        }
        return 0;
    }
    char a=s[n-3]|0x20, b=s[n-2]|0x20, c=s[n-1]|0x20;
    return (a=='p'&&b=='n'&&c=='g') || (a=='j'&&b=='p'&&c=='g') ||
           (a=='b'&&b=='m'&&c=='p') || (a=='g'&&b=='i'&&c=='f');
}

static void cmd_open(const char *arg) {
    while (arg && *arg == ' ') arg++;
    if (!arg || !arg[0]) { shell_spawn_path("/data/bin/files"); return; }

    /* Risolvi percorso: se non inizia con '/' o '/mnt', anteponi /mnt/ */
    char fpath[280]; int pi = 0;
    if (arg[0] != '/') {
        fpath[pi++]='/'; fpath[pi++]='m'; fpath[pi++]='n'; fpath[pi++]='t'; fpath[pi++]='/';
    }
    const char *p = arg;
    while (*p && pi < 279) fpath[pi++] = *p++;
    fpath[pi] = '\0';

    /* Le app sono processi client: passa il file come argomento. */
    uint32_t fsz = 0; int is_dir = 0;
    if (fat32_stat(fpath, &fsz, &is_dir)) {
        if (is_dir)                    shell_spawn_path_arg("/data/bin/files", fpath);
        else if (path_is_image(fpath, pi)) shell_spawn_path_arg("/data/bin/image", fpath);
        else                           shell_spawn_path_arg("/data/bin/edit",  fpath);
    } else {
        sh_print("open: file non trovato: ");
        sh_print(fpath);
        sh_putchar('\n');
    }
}

/* ── cmd_ping ─────────────────────────────────────────────────────────────
 * ping [-c COUNT] <host|ip>
 * Sends ICMP echo requests and reports round-trip time.                      */
static void cmd_ping(const char *args) {
    if (!args || !args[0]) { sh_print("usage: ping [-c N] <host>\n"); return; }
    if (!g_net_ready) { sh_print("ping: network not up (run: net)\n"); return; }

    /* Parse optional -c COUNT */
    uint32_t count = 4u;
    const char *p  = args;
    if (p[0] == '-' && p[1] == 'c' && p[2] == ' ') {
        p += 3;
        while (*p == ' ') p++;
        count = 0u;
        while (*p >= '0' && *p <= '9') { count = count * 10u + (uint32_t)(*p++ - '0'); }
        while (*p == ' ') p++;
        if (count == 0u) count = 1u;
        if (count > 100u) count = 100u;
    }

    /* Host argument */
    char host[128]; uint32_t hi = 0;
    while (*p && *p != ' ' && hi < 127u) host[hi++] = *p++;
    host[hi] = '\0';
    if (!host[0]) { sh_print("usage: ping [-c N] <host>\n"); return; }

    /* Try to parse as dotted-decimal first ("1.2.3.4") */
    ip4_t target = 0;
    {
        const char *q = host;
        int ok = 1; uint32_t octets = 0;
        for (int i = 0; i < 4 && ok; i++) {
            uint32_t v = 0;
            if (*q < '0' || *q > '9') { ok = 0; break; }
            while (*q >= '0' && *q <= '9') v = v * 10u + (uint32_t)(*q++ - '0');
            if (v > 255u) { ok = 0; break; }
            target = (target << 8) | v;
            octets++;
            if (i < 3) { if (*q == '.') q++; else { ok = 0; break; } }
        }
        if (!ok || octets != 4u || *q) target = 0;   /* fall through to DNS */
    }

    if (!target) {
        sh_print("resolving "); sh_print(host); sh_print("...\n");
        if (!net_dns_resolve(host, &target)) {
            sh_print("ping: cannot resolve "); sh_print(host); sh_putchar('\n');
            return;
        }
    }

    char ipbuf[16]; net_fmt_ip(target, ipbuf);
    sh_print("PING "); sh_print(host);
    sh_print(" ("); sh_print(ipbuf); sh_print(") 16 bytes of data.\n");

    uint16_t id = (uint16_t)((timer_ticks ^ 0xA5A5u) & 0xFFFFu);
    uint32_t sent = 0, received = 0, rtt_sum = 0, rtt_min = 0xFFFFFFFFu, rtt_max = 0u;

    for (uint16_t seq = 1; seq <= (uint16_t)count; seq++) {
        uint32_t rtt = 0;
        int rc = net_ping(target, id, seq, &rtt);
        sent++;
        if (rc == 0) {
            received++;
            rtt_sum += rtt;
            if (rtt < rtt_min) rtt_min = rtt;
            if (rtt > rtt_max) rtt_max = rtt;
            sh_print("16 bytes from "); sh_print(ipbuf);
            sh_print(": icmp_seq="); sh_print_dec64((uint64_t)seq);
            sh_print(" ttl=64 time="); sh_print_dec64((uint64_t)rtt); sh_print(" ms\n");
        } else {
            sh_print("Request timeout for icmp_seq=");
            sh_print_dec64((uint64_t)seq); sh_putchar('\n');
        }
    }

    sh_print("--- "); sh_print(host); sh_print(" ping statistics ---\n");
    sh_print_dec64((uint64_t)sent); sh_print(" packets transmitted, ");
    sh_print_dec64((uint64_t)received); sh_print(" received");
    if (sent > 0u) {
        uint32_t loss = (sent - received) * 100u / sent;
        sh_print(", "); sh_print_dec64((uint64_t)loss); sh_print("% packet loss");
    }
    sh_putchar('\n');
    if (received > 0u) {
        sh_print("rtt min/avg/max = ");
        sh_print_dec64((uint64_t)rtt_min); sh_print("/");
        sh_print_dec64((uint64_t)(rtt_sum / received)); sh_print("/");
        sh_print_dec64((uint64_t)rtt_max); sh_print(" ms\n");
    }
}

/* ── cmd_printf ───────────────────────────────────────────────────────────
 * printf FORMAT [ARG1 ARG2 ...]
 * Supports: %s  %d  %x  %ld  %lx   and  \n  \t  \\  in FORMAT.
 * Does NOT do field-width / padding (toy implementation).                  */
static void cmd_printf(const char *args) {
    /* Tokenise: first token = format, rest = args */
    #define PRINTF_ARGS_MAX 8
    char   fmt[256];
    char   argv[PRINTF_ARGS_MAX][64];
    int    nargs = 0;
    const char *p = args;

    /* parse format (first token, may be quoted) */
    int fi = 0;
    while (*p == ' ') p++;
    int quoted = (*p == '"');
    if (quoted) p++;
    while (*p && fi < 255) {
        if (quoted && *p == '"') { p++; break; }
        if (!quoted && *p == ' ') break;
        fmt[fi++] = *p++;
    }
    fmt[fi] = '\0';

    /* parse remaining tokens as args */
    while (*p && nargs < PRINTF_ARGS_MAX) {
        while (*p == ' ') p++;
        if (!*p) break;
        int ai = 0;
        while (*p && *p != ' ' && ai < 63) argv[nargs][ai++] = *p++;
        argv[nargs][ai] = '\0';
        nargs++;
    }

    /* Process format string */
    int argi = 0;
    for (int i = 0; fmt[i]; i++) {
        if (fmt[i] == '\\') {
            i++;
            if      (fmt[i] == 'n')  sh_putchar('\n');
            else if (fmt[i] == 't')  sh_putchar('\t');
            else if (fmt[i] == '\\') sh_putchar('\\');
            else { sh_putchar('\\'); sh_putchar(fmt[i]); }
        } else if (fmt[i] == '%' && fmt[i+1]) {
            i++;
            /* skip 'l' length modifier */
            if (fmt[i] == 'l' && fmt[i+1]) i++;
            char spec = fmt[i];
            const char *av = (argi < nargs) ? argv[argi++] : "";
            if (spec == 's') {
                sh_print(av);
            } else if (spec == 'd') {
                long v = 0; int neg = 0;
                const char *cp = av;
                if (*cp == '-') { neg = 1; cp++; }
                while (*cp >= '0' && *cp <= '9') v = v * 10 + (*cp++ - '0');
                if (neg) v = -v;
                char tbuf[24]; int ti = 22; tbuf[23] = '\0';
                uint64_t uv = (v < 0) ? (uint64_t)(-(v+1)) + 1 : (uint64_t)v;
                if (uv == 0) { tbuf[ti--] = '0'; }
                else while (uv) { tbuf[ti--] = (char)('0' + uv % 10); uv /= 10; }
                if (v < 0) tbuf[ti--] = '-';
                sh_print(tbuf + ti + 1);
            } else if (spec == 'x') {
                const char *hex = "0123456789abcdef";
                uint64_t uv = 0;
                const char *cp = av;
                while (*cp >= '0' && *cp <= '9') uv = uv*10 + (uint64_t)(*cp++ - '0');
                char xbuf[20]; int xi = 18; xbuf[19] = '\0';
                if (uv == 0) { xbuf[xi--] = '0'; }
                else while (uv) { xbuf[xi--] = hex[uv & 0xf]; uv >>= 4; }
                sh_print(xbuf + xi + 1);
            } else {
                sh_putchar('%'); sh_putchar(spec);
            }
        } else {
            sh_putchar(fmt[i]);
        }
    }
    #undef PRINTF_ARGS_MAX
}

/* ── cmd_exec_io ──────────────────────────────────────────────────────────
 * Core exec implementation.  pipe_out / pipe_in are ramfs filenames for
 * I/O redirection; pass "" for normal VGA stdout / keyboard stdin.        */
static void cmd_exec_io(const char *arg,
                        const char *pipe_out, const char *pipe_in) {
    /* Parse: "<name> [arg ...] [&]" — tokenizza in un argv completo (max 16). */
    #define EXEC_MAX_ARGV 16
    char        name[32];
    uint8_t     bg = 0;
    uint64_t    i = 0;
    static char argbuf[1024];         /* storage dei token (sync: exec copia) */
    const char *argv[EXEC_MAX_ARGV + 1];
    int         argc = 0;
    uint32_t    bp = 0;

    while (arg[i]) {
        while (arg[i] == ' ') i++;
        if (!arg[i] || arg[i] == '&') break;
        if (argc >= EXEC_MAX_ARGV) break;
        uint32_t start = bp;
        while (arg[i] && arg[i] != ' ' && arg[i] != '&' && bp < sizeof(argbuf) - 1)
            argbuf[bp++] = arg[i++];
        argbuf[bp++] = '\0';
        argv[argc++] = &argbuf[start];
    }
    argv[argc] = NULL;

    /* '&' finale = background */
    while (arg[i] == ' ') i++;
    if (arg[i] == '&') bg = 1;

    if (argc == 0) return;
    /* name = argv[0] (per il lookup del file, max 31 char) */
    { int k = 0; const char *p = argv[0]; while (p[k] && k < 31) { name[k] = p[k]; k++; } name[k] = '\0'; }

    /* Look up file: ramfs first, then initrd, then /mnt/bin/ on FAT32 */
    uint64_t size = 0;
    const uint8_t *data = NULL;
    uint8_t *fat_buf = NULL;   /* kmalloc'd if loaded from FAT32 */

    const char *rdata = ramfs_read(name, &size);
    if (rdata) {
        data = (const uint8_t *)rdata;
    } else {
        data = vfs_open(name, &size);
    }

    /* Path assoluto sotto un mount VFS (/data ext2, /mnt FAT32) → via VFS2.
     * Permette `exec /data/bin/calc` senza busybox. */
    if (!data && name[0] == '/' && (name[1] == 'd' || name[1] == 'm')) {
        uint32_t vsz = 0; int isdir = 0;
        if (vfs2_stat(name, &vsz, &isdir, task_getuid(), task_getgid()) && !isdir && vsz > 0) {
            fat_buf = (uint8_t *)kmalloc(vsz);
            if (fat_buf) {
                uint32_t act = vsz;
                if (vfs2_read(name, fat_buf, &act, task_getuid(), task_getgid()) == 1 && act > 0) {
                    data = fat_buf; size = act;
                } else { kfree(fat_buf); fat_buf = NULL; }
            }
        }
    }

    /* FAT32 fallback: try /mnt/<name> verbatim, then /mnt/bin/<name> */
    if (!data && fat32_ready()) {
        char fpath[128];
        uint32_t fsz = 0;
        int found = 0;

        /* If name already starts with /mnt/, try it verbatim */
        if (name[0] == '/' && name[1] == 'm' && name[2] == 'n' && name[3] == 't') {
            fat32_stat(name + 4, &fsz, NULL);   /* skip "/mnt" prefix */
            if (fsz > 0) {
                uint64_t n = 0;
                while (name[4 + n]) { fpath[n] = name[4 + n]; n++; }
                fpath[n] = '\0';
                found = 1;
            }
        }

        /* Otherwise search /bin/<name> then /<name> */
        if (!found) {
            /* try /bin/<name> */
            fpath[0] = '/'; fpath[1] = 'b'; fpath[2] = 'i'; fpath[3] = 'n';
            fpath[4] = '/';
            uint64_t n = 0;
            while (name[n] && n < 120) { fpath[5 + n] = name[n]; n++; }
            fpath[5 + n] = '\0';
            fat32_stat(fpath, &fsz, NULL);
            if (fsz > 0) found = 1;
        }
        if (!found) {
            /* try /<name> */
            fpath[0] = '/';
            uint64_t n = 0;
            while (name[n] && n < 125) { fpath[1 + n] = name[n]; n++; }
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
                    size = (uint64_t)actual;
                } else {
                    kfree(fat_buf);
                    fat_buf = NULL;
                }
            }
        }
    }

    if (!data) {
        vga_print("exec: not found: "); vga_print(name); vga_putchar('\n');
        return;
    }

    uint64_t *pml4 = NULL;
    uint64_t initial_rsp = 0, argv_virt = 0, heap_brk = 0;
    uint64_t entry = 0;
    int is_linux = elf_is_linux(data, size);
    int is_pe    = (!is_linux) && pe_is_win64(data, size);

    if (is_linux) {
        /* Linux static ELF: load at native VAs, Linux-compatible stack */
        entry = elf_load_linux(data, size, &pml4,
                               argc, argv, &initial_rsp, &heap_brk);
        argv_virt = 0;
    } else if (is_pe) {
        /* Windows PE32+ executable */
        entry = pe_load(data, size, &pml4,
                        argc, argv, &initial_rsp, &heap_brk);
        argv_virt = 0;
    } else {
        /* HyenaOS native ELF */
        entry = elf_load(data, size, &pml4,
                         argc, argv, &initial_rsp, &argv_virt, &heap_brk);
    }

    /* FAT32 buffer is no longer needed; loader already mapped everything */
    if (fat_buf) { kfree(fat_buf); fat_buf = NULL; }

    if (!entry) {
        vga_print("exec: load failed (not a valid ELF/PE)\n");
        return;
    }

    /* Request a one-shot stdin flush so the new task's first SYS_READ(fd=0)
     * discards any stale '\n' left from the Enter that ran "exec <name>".
     * The flush happens inside the syscall handler (not here), so it catches
     * even duplicate key events that arrive after task creation.             */
    if (!bg) syscall_request_stdin_flush();

    int32_t tid = task_create_user_elf(entry, pml4, initial_rsp,
                                       (uint64_t)argc, argv_virt, heap_brk,
                                       pipe_out, pipe_in);
    if (tid < 0) {
        vga_print("exec: no task slots\n");
        return;
    }

    if (is_linux)
        task_set_linux_compat(tid);

    if (bg) {
        vga_print("[bg] task ");
        vga_print_dec64((uint64_t)tid);
        vga_putchar('\n');
    } else {
        kb_set_foreground(tid);   /* arm Ctrl+C for this task */
        uint32_t ec = task_wait((uint32_t)tid);
        kb_set_foreground(-1);    /* disarm */
        /* Store exit code in $? */
        char ecbuf[12];
        uint64_t v = ec;
        int ei = 10; ecbuf[11] = '\0';
        if (v == 0) { ecbuf[ei--] = '0'; } else {
            while (v > 0) { ecbuf[ei--] = (char)('0' + v % 10); v /= 10; }
        }
        var_set("?", ecbuf + ei + 1);
    }
}

static void cmd_exec(const char *arg) {
    cmd_exec_io(arg, "", "");
}

/* Spawn diretto di un ELF Linux dato il path — per il WM/dock (lancio app
 * client senza passare dalla shell/busybox).  Legge da initrd/ramfs o da un
 * mount VFS (/mnt FAT32, /data ext2).  Ritorna il tid o -1.
 * DA CHIAMARE IN CONTESTO TASK (es. wm_service), MAI da IRQ.                 */
int shell_spawn_path_arg(const char *path, const char *arg) {
    uint64_t size = 0;
    const uint8_t *data = NULL;
    uint8_t *heap_buf = NULL;
    if (path[0] == '/' && (path[1] == 'd' || path[1] == 'm')) {   /* /data | /mnt → VFS2 */
        uint32_t fsz = 0; int isdir = 0;
        if (!vfs2_stat(path, &fsz, &isdir, task_getuid(), task_getgid()) || isdir || fsz == 0)
            return -1;
        heap_buf = (uint8_t *)kmalloc(fsz);
        if (!heap_buf) return -1;
        uint32_t act = fsz;
        if (vfs2_read(path, heap_buf, &act, task_getuid(), task_getgid()) != 1 || act == 0) {
            kfree(heap_buf); return -1;
        }
        data = heap_buf; size = act;
    } else {                                                       /* ramfs / initrd */
        const char *r = ramfs_read(path, &size);
        data = r ? (const uint8_t *)r : (const uint8_t *)vfs_open(path, &size);
        if (!data) return -1;
    }
    if (!elf_is_linux(data, size)) { if (heap_buf) kfree(heap_buf); return -1; }

    const char *argv[3]; int ac = 0;
    argv[ac++] = path;
    if (arg && arg[0]) argv[ac++] = arg;
    argv[ac] = NULL;
    uint64_t *pml4 = NULL, initial_rsp = 0, heap_brk = 0;
    uint64_t entry = elf_load_linux(data, size, &pml4, 1, argv, &initial_rsp, &heap_brk);
    if (heap_buf) kfree(heap_buf);
    if (!entry) return -1;

    int32_t tid = task_create_user_elf(entry, pml4, initial_rsp, 1, 0, heap_brk, "", "");
    if (tid < 0) return -1;
    task_set_linux_compat(tid);
    return tid;
}

int shell_spawn_path(const char *path) { return shell_spawn_path_arg(path, NULL); }

/* ── parse_redirects ──────────────────────────────────────────────────────
 * Strip any "> outfile", ">> outfile", "< infile" tokens from 'line'.
 * *rout_append is set to 1 if ">>" was used (append mode).               */
static void parse_redirects(const char *line, char *out_buf, uint64_t bufsz,
                             char *rout, uint64_t rout_sz, int *rout_append,
                             char *rin,  uint64_t rin_sz) {
    rout[0] = rin[0] = '\0';
    *rout_append = 0;
    uint64_t olen = 0;
    const char *p = line;
    while (*p) {
        if (*p == '>' || *p == '<') {
            char which = *p++;
            int append = 0;
            if (which == '>' && *p == '>') { append = 1; p++; }
            while (*p == ' ') p++;
            char    *dst = (which == '>') ? rout : rin;
            uint64_t dsz = (which == '>') ? rout_sz : rin_sz;
            uint64_t n = 0;
            while (*p && *p != ' ' && *p != '>' && *p != '<' && n + 1 < dsz)
                dst[n++] = *p++;
            dst[n] = '\0';
            if (which == '>') *rout_append = append;
            /* trim trailing space already in out_buf */
            while (olen > 0 && out_buf[olen - 1] == ' ') olen--;
        } else {
            if (olen + 1 < bufsz) out_buf[olen++] = *p;
            p++;
        }
    }
    while (olen > 0 && out_buf[olen - 1] == ' ') olen--;
    out_buf[olen] = '\0';
}

/* ── cmd_pipe_multi ───────────────────────────────────────────────────────
 * Run a chain of up to PIPE_MAX commands joined by '|'.
 * Supports both 'exec' user-space segments and built-in commands.
 * extra_pin  = stdin  override for the first segment  (""  = keyboard)
 * extra_pout = stdout override for the last  segment  (""  = VGA)        */
#define PIPE_MAX 8

static void cmd_pipe_multi(const char *segs[], int nseg,
                           const char *extra_pin, const char *extra_pout) {
    static const char * const tmpnames[] =
        { "__p0", "__p1", "__p2", "__p3", "__p4", "__p5", "__p6" };

    /* Truncate output redirect file if specified */
    if (extra_pout[0]) ramfs_remove(extra_pout);

    /* Clean up leftover temp pipe files */
    for (int i = 0; i < nseg - 1; i++)
        ramfs_remove(tmpnames[i]);

    for (int i = 0; i < nseg; i++) {
        const char *pin  = (i == 0)        ? extra_pin  : tmpnames[i - 1];
        const char *pout = (i == nseg - 1) ? extra_pout : tmpnames[i];

        if (str_starts(segs[i], "exec ")) {
            /* User-space ELF: use dedicated I/O path */
            cmd_exec_io(segs[i] + 5, pout, pin);
        } else {
            /* Built-in command: redirect stdout via g_sh_out */
            char saved[SH_OUT_MAX];
            int  si = 0;
            while (si < SH_OUT_MAX - 1 && g_sh_out[si]) { saved[si] = g_sh_out[si]; si++; }
            saved[si] = '\0';

            if (pout[0]) {
                int pi = 0;
                while (pi < SH_OUT_MAX - 1 && pout[pi]) { g_sh_out[pi] = pout[pi]; pi++; }
                g_sh_out[pi] = '\0';
            } else {
                g_sh_out[0] = '\0';
            }

            shell_exec(segs[i]);
            sh_flush();   /* flush built-in output to pipe file */

            int ri = 0;
            while (ri < SH_OUT_MAX - 1 && saved[ri]) { g_sh_out[ri] = saved[ri]; ri++; }
            g_sh_out[ri] = '\0';
        }
    }

    for (int i = 0; i < nseg - 1; i++)
        ramfs_remove(tmpnames[i]);
}

/* ── cmd_setlayout ───────────────────────────────────────────────────────── */
static void cmd_setlayout(const char *arg) {
    if (!*arg) {
        vga_print("Layout: ");
        vga_print(kb_get_layout_name());
        vga_putchar('\n');
        return;
    }
    if (arg[0]=='u' && arg[1]=='s' && !arg[2]) {
        kb_set_layout(KB_LAYOUT_US);
        config_set("keyboard", "us");   /* persiste su /mnt/system/config */
        vga_print("Layout: us (salvato)\n");
    } else if (arg[0]=='i' && arg[1]=='t' && !arg[2]) {
        kb_set_layout(KB_LAYOUT_IT);
        config_set("keyboard", "it");   /* persiste su /mnt/system/config */
        vga_print("Layout: it (salvato)\n");
    } else {
        vga_print("usage: setlayout [us|it]\n");
    }
}

/* ── Autenticazione / multiutente ──────────────────────────────────────────── */
static char g_cur_user[AUTH_NAME_MAX] = "root";

/* Legge una riga da tastiera; se `hide`, non mostra i caratteri (echo '*'). */
static void read_field(char *buf, int max, int hide) {
    int n = 0;
    for (;;) {
        char c = kb_getchar();
        if (c == '\n') { vga_putchar('\n'); break; }
        if (c == '\b') {
            if (n > 0) { n--; vga_putchar('\b'); vga_putchar(' '); vga_putchar('\b'); }
            continue;
        }
        if (c >= ' ' && c < 127 && n < max - 1) {
            buf[n++] = c;
            vga_putchar(hide ? '*' : c);
        }
    }
    buf[n] = '\0';
}

/* Imposta la home dell'utente come CWD (/mnt/home/<user>, root → /mnt). */
static void set_home_cwd(const char *user, uint32_t uid) {
    if (uid == 0) { task_setcwd("/mnt"); return; }
    char home[128]; int n = 0;
    const char *p = "/mnt/home/";
    while (*p) home[n++] = *p++;
    for (int i = 0; user[i] && n < 126; i++) home[n++] = user[i];
    home[n] = '\0';
    fat32_mkdir(home + 4);   /* crea la home se assente (path FAT32 senza /mnt) */
    task_setcwd(home);
}

/* Prompt di login: cicla finché le credenziali non sono valide. */
static void login(void) {
    char user[AUTH_NAME_MAX], pass[64];
    uint32_t uid, gid;
    for (;;) {
        vga_set_color(VGA_COLOR_GREEN_ON_BLACK);
        vga_print("\n"); vga_print(config_hostname()); vga_print(" login: ");
        vga_set_color(VGA_COLOR_WHITE_ON_BLACK);
        read_field(user, sizeof user, 0);
        if (!user[0]) continue;
        vga_print("Password: ");
        read_field(pass, sizeof pass, 1);
        if (auth_verify(user, pass, &uid, &gid)) {
            task_setugid(uid, gid);
            int k = 0; for (; user[k] && k < AUTH_NAME_MAX - 1; k++) g_cur_user[k] = user[k];
            g_cur_user[k] = '\0';
            set_home_cwd(user, uid);
            vga_print("Benvenuto, "); vga_print(user);
            vga_print(uid == 0 ? " (root).\n" : ".\n");
            return;
        }
        vga_print("Login errato.\n");
    }
}

static void cmd_whoami(void) {
    sh_print(g_cur_user);
    sh_print(" (uid "); sh_print_dec64(task_getuid());
    sh_print(", gid "); sh_print_dec64(task_getgid()); sh_print(")\n");
}

static void cmd_users(void) {
    int n = auth_user_count();
    for (int i = 0; i < n; i++) {
        uint32_t uid; const char *nm = auth_user_name(i, &uid);
        if (!nm) break;
        sh_print("  "); sh_print(nm); sh_print("  uid="); sh_print_dec64(uid); sh_putchar('\n');
    }
}

/* useradd <name> — solo root.  Chiede la password interattivamente. */
static void cmd_useradd(const char *arg) {
    if (task_getuid() != 0) { sh_print("useradd: permesso negato (solo root)\n"); return; }
    if (!*arg) { sh_print("uso: useradd <nome>\n"); return; }
    char pass[64];
    sh_print("Nuova password per "); sh_print(arg); sh_print(": ");
    read_field(pass, sizeof pass, 1);
    /* uid/gid = 1000 + numero utenti non-root */
    uint32_t uid = 1000 + (uint32_t)auth_user_count();
    if (auth_add_user(arg, pass, uid, uid)) {
        sh_print("Utente "); sh_print(arg); sh_print(" creato (uid ");
        sh_print_dec64(uid); sh_print(").\n");
    } else sh_print("useradd: creazione fallita (esiste già o db pieno)\n");
}

/* passwd [user] — cambia la password (propria, o di un altro se root). */
static void cmd_passwd(const char *arg) {
    const char *target = (*arg) ? arg : g_cur_user;
    if (task_getuid() != 0 && !str_eq(target, g_cur_user)) {
        sh_print("passwd: solo root può cambiare la password di altri\n"); return;
    }
    char pass[64];
    sh_print("Nuova password per "); sh_print(target); sh_print(": ");
    read_field(pass, sizeof pass, 1);
    if (auth_set_password(target, pass)) sh_print("Password aggiornata.\n");
    else sh_print("passwd: utente inesistente\n");
}

/* su [user] — cambia utente (default root).  Chiede la password. */
static void cmd_su(const char *arg) {
    const char *target = (*arg) ? arg : "root";
    char pass[64];
    uint32_t uid, gid;
    sh_print("Password di "); sh_print(target); sh_print(": ");
    read_field(pass, sizeof pass, 1);
    if (auth_verify(target, pass, &uid, &gid)) {
        task_setugid(uid, gid);
        int k = 0; for (; target[k] && k < AUTH_NAME_MAX - 1; k++) g_cur_user[k] = target[k];
        g_cur_user[k] = '\0';
        set_home_cwd(target, uid);
        sh_print("Ora sei "); sh_print(target); sh_putchar('\n');
    } else sh_print("su: autenticazione fallita\n");
}

/* Blocca la modifica di /mnt/system (riservato a root: contiene utenti/config).
 * Accetta sia "/mnt/system/..." sia il path FAT32-relative "system/...".
 * 1 = negato (ed emette il messaggio).                                        */
static int sh_deny_system(const char *p) {
    if (str_starts(p, "/mnt/")) p += 5;
    else if (p[0] == '/')       p += 1;
    const char *pfx = "system";
    int i = 0; for (; pfx[i]; i++) if (p[i] != pfx[i]) return 0;
    if (p[i] != '\0' && p[i] != '/') return 0;
    if (task_getuid() == 0) return 0;
    sh_print("permesso negato: /mnt/system è riservato a root\n");
    return 1;
}

/* ── ext2 (read-only): filesystem con permessi Unix ──────────────────────── */
static void ext2_mode_str(uint16_t mode, char out[11]) {
    uint16_t t = mode & 0xF000u;
    out[0] = (t == 0x4000u) ? 'd' : (t == 0xA000u) ? 'l' : '-';
    static const char rwx[] = "rwxrwxrwx";
    for (int i = 0; i < 9; i++)
        out[1 + i] = (mode & (1u << (8 - i))) ? rwx[i] : '-';
    out[10] = '\0';
}
static void ext2_ls_print(const char *name, uint16_t mode, uint16_t uid,
                          uint16_t gid, uint32_t size) {
    char perm[11]; ext2_mode_str(mode, perm);
    sh_print(perm); sh_print("  ");
    sh_print_dec64(uid); sh_putchar(':'); sh_print_dec64(gid); sh_print("  ");
    sh_print_dec64(size); sh_print("\t"); sh_print(name); sh_putchar('\n');
}
static void cmd_ext2ls(const char *arg) {
    while (*arg == ' ') arg++;
    if (!ext2_ready()) { sh_print("ext2: nessun volume montato\n"); return; }
    int r = ext2_ls(arg[0] ? arg : "/", ext2_ls_print, task_getuid(), task_getgid());
    if (r == -1) sh_print("ext2ls: permesso negato\n");
    else if (!r) sh_print("ext2ls: path non trovato o non e' una directory\n");
}
static void cmd_ext2cat(const char *arg) {
    while (*arg == ' ') arg++;
    if (!ext2_ready()) { sh_print("ext2: nessun volume montato\n"); return; }
    static uint8_t e2buf[131072];
    uint32_t len = sizeof e2buf;
    int r = ext2_read(arg, e2buf, &len, task_getuid(), task_getgid());
    if (r == -1) { sh_print("ext2cat: permesso negato\n"); return; }
    if (!r) { sh_print("ext2cat: non trovato o non e' un file\n"); return; }
    for (uint32_t i = 0; i < len; i++) sh_putchar((char)e2buf[i]);
}
/* ext2write <path> <testo> — scrive un file su ext2, owner = utente corrente. */
static void cmd_ext2write(const char *arg) {
    while (*arg == ' ') arg++;
    if (!ext2_ready()) { sh_print("ext2: nessun volume montato\n"); return; }
    char path[128]; int i = 0;
    while (*arg && *arg != ' ' && i < 127) path[i++] = *arg++;
    path[i] = '\0';
    while (*arg == ' ') arg++;
    uint32_t len = 0; while (arg[len]) len++;
    int r = ext2_write(path, (const uint8_t *)arg, len, task_getuid(), task_getgid());
    if (r == -1) sh_print("ext2write: permesso negato\n");
    else if (r)  sh_print("ext2write: scritto\n");
    else         sh_print("ext2write: fallito\n");
}
static void cmd_ext2mkdir(const char *arg) {
    while (*arg == ' ') arg++;
    if (!ext2_ready()) { sh_print("ext2: nessun volume montato\n"); return; }
    if (ext2_mkdir(arg, 0755u, (uint16_t)task_getuid(), (uint16_t)task_getgid()))
        sh_print("ext2mkdir: creata\n");
    else sh_print("ext2mkdir: fallito (esiste o permesso negato)\n");
}
/* ext2chmod <ottale> <path> — cambia i permessi (owner o root). */
static void cmd_ext2chmod(const char *arg) {
    while (*arg == ' ') arg++;
    if (!ext2_ready()) { sh_print("ext2: nessun volume montato\n"); return; }
    uint16_t mode = 0;
    while (*arg >= '0' && *arg <= '7') { mode = (uint16_t)(mode * 8 + (*arg - '0')); arg++; }
    while (*arg == ' ') arg++;
    int r = ext2_chmod(arg, mode, task_getuid(), task_getgid());
    if (r == -1) sh_print("ext2chmod: permesso negato (solo owner/root)\n");
    else if (r)  sh_print("ext2chmod: ok\n");
    else         sh_print("ext2chmod: non trovato\n");
}
/* ext2chown <uid> <path> — cambia owner (solo root). */
static void cmd_ext2chown(const char *arg) {
    while (*arg == ' ') arg++;
    if (!ext2_ready()) { sh_print("ext2: nessun volume montato\n"); return; }
    uint16_t nuid = 0;
    while (*arg >= '0' && *arg <= '9') { nuid = (uint16_t)(nuid * 10 + (*arg - '0')); arg++; }
    while (*arg == ' ') arg++;
    int r = ext2_chown(arg, nuid, nuid, task_getuid());
    if (r == -1) sh_print("ext2chown: permesso negato (solo root)\n");
    else if (r)  sh_print("ext2chown: ok\n");
    else         sh_print("ext2chown: non trovato\n");
}

/* ── cmd_hostname ────────────────────────────────────────────────────────────
 * hostname            → mostra l'hostname corrente
 * hostname <nome>     → imposta e persiste l'hostname (prompt + boot successivi) */
static void cmd_hostname(const char *arg) {
    if (!*arg) { sh_print(config_hostname()); sh_putchar('\n'); return; }
    if (config_set("hostname", arg)) { sh_print("hostname: "); sh_print(arg); sh_print(" (salvato)\n"); }
    else sh_print("hostname: errore di salvataggio (disco dati assente?)\n");
}

/* ── cmd_config ──────────────────────────────────────────────────────────────
 * config              → elenca le impostazioni non ancora (solo get/set qui)
 * config <key>        → mostra il valore
 * config <key> <val>  → imposta e persiste                                    */
static void cmd_config(const char *arg) {
    if (!*arg) { sh_print("usage: config <key> [value]\n"); return; }
    /* separa key e (eventuale) value sul primo spazio */
    char key[32]; int ki = 0;
    while (arg[ki] && arg[ki] != ' ' && ki < 31) { key[ki] = arg[ki]; ki++; }
    key[ki] = '\0';
    const char *val = arg + ki;
    while (*val == ' ') val++;
    if (!*val) {
        const char *v = config_get(key);
        if (v) { sh_print(key); sh_print(" = "); sh_print(v); sh_putchar('\n'); }
        else   { sh_print(key); sh_print(": (non impostato)\n"); }
        return;
    }
    if (config_set(key, val)) { sh_print(key); sh_print(" = "); sh_print(val); sh_print(" (salvato)\n"); }
    else sh_print("config: errore di salvataggio (disco dati assente?)\n");
}

/* ── cmd_hwinfo ──────────────────────────────────────────────────────────── */
static void cmd_hwinfo(void) {
    sh_print("=== HyenaOS Hardware Compatibility Info ===\n");

    /* Display */
    sh_print("Display : ");
    if (fb_ready()) {
        sh_print_dec64(fb_width());
        sh_print("x");
        sh_print_dec64(fb_height());
        sh_print(" px  bpp=");
        sh_print_dec64(fb_bpp());
        sh_print("\n");
    } else {
        sh_print("VGA text mode (no framebuffer)\n");
    }

    /* Keyboard */
    sh_print("Keyboard: PS/2  layout=");
    sh_print(kb_get_layout_name());
    sh_print("  (setlayout us|it to change)\n");

    /* Mouse */
    sh_print("Mouse   : PS/2");
    if (mouse_intellimouse()) sh_print(" IntelliMouse (scroll wheel)");
    else                      sh_print(" standard 3-button");
    sh_print("\n");
}

/* ── cmd_sysmon ──────────────────────────────────────────────────────────── */
/* Piccoli helper ANSI inline — funzionano in GUI (via wm_terminal_putchar)
 * e producono sequenze raw in VGA text mode (ignorati dai driver serie).    */
#define ANSI_RESET   "\x1b[0m"
#define ANSI_BOLD    "\x1b[1m"
#define ANSI_CYAN    "\x1b[96m"
#define ANSI_GREEN   "\x1b[92m"
#define ANSI_YELLOW  "\x1b[93m"
#define ANSI_RED     "\x1b[91m"
#define ANSI_WHITE   "\x1b[97m"
#define ANSI_LBLUE   "\x1b[94m"
#define ANSI_GRAY    "\x1b[90m"

static void cmd_sysmon(void) {
    /* ── Intestazione ─────────────────────────────────────────────────── */
    sh_print(ANSI_CYAN ANSI_BOLD);
    sh_print("+----------------------------------+\n");
    sh_print("|     HyenaOS  System  Monitor     |\n");
    sh_print("+----------------------------------+\n");
    sh_print(ANSI_RESET);

    /* ── Uptime ───────────────────────────────────────────────────────── */
    uint32_t secs  = timer_ticks / 100;
    uint32_t mins  = secs / 60;
    uint32_t hours = mins / 60;
    sh_print(ANSI_WHITE "  Uptime   : " ANSI_YELLOW);
    sh_print_dec64(hours); sh_print("h ");
    sh_print_dec64(mins % 60); sh_print("m ");
    sh_print_dec64(secs % 60); sh_print("s\n" ANSI_RESET);

    /* ── Memoria ──────────────────────────────────────────────────────── */
    uint64_t free_mb  = pmm_get_free()  * PMM_FRAME_SIZE / (1024*1024);
    uint64_t total_mb = pmm_get_total() * PMM_FRAME_SIZE / (1024*1024);
    uint64_t used_mb  = total_mb - free_mb;
    /* Barra 32 caratteri */
    uint32_t bar_used = (total_mb > 0) ? (uint32_t)(used_mb * 32 / total_mb) : 0;
    sh_print(ANSI_WHITE "  Memory   : [" ANSI_RED);
    for (uint32_t i = 0; i < bar_used; i++) sh_print("#");
    sh_print(ANSI_GREEN);
    for (uint32_t i = bar_used; i < 32; i++) sh_print(".");
    sh_print(ANSI_WHITE "] ");
    sh_print(ANSI_YELLOW);
    sh_print_dec64(used_mb);  sh_print(ANSI_WHITE " / ");
    sh_print_dec64(total_mb); sh_print(" MB\n" ANSI_RESET);

    /* ── Display ──────────────────────────────────────────────────────── */
    sh_print(ANSI_WHITE "  Display  : " ANSI_LBLUE);
    if (fb_ready()) {
        sh_print_dec64(fb_width()); sh_print("x");
        sh_print_dec64(fb_height()); sh_print(" @ ");
        sh_print_dec64(fb_bpp()); sh_print(" bpp  ");
        sh_print(fb_bpp() >= 24 ? ANSI_GREEN "truecolor" : ANSI_YELLOW "hicolor");
    } else {
        sh_print("VGA text mode");
    }
    sh_print(ANSI_RESET "\n");

    /* ── Tastiera / Mouse ─────────────────────────────────────────────── */
    sh_print(ANSI_WHITE "  Keyboard : " ANSI_LBLUE "PS/2  layout=" ANSI_YELLOW);
    sh_print(kb_get_layout_name());
    sh_print(ANSI_RESET "\n");

    sh_print(ANSI_WHITE "  Mouse    : " ANSI_LBLUE "PS/2  ");
    if (mouse_intellimouse())
        sh_print(ANSI_GREEN "IntelliMouse (scroll)" ANSI_RESET "\n");
    else
        sh_print(ANSI_YELLOW "standard 3-button" ANSI_RESET "\n");

    sh_print(ANSI_GRAY "  (sysmon refreshes on demand - run again to update)\n" ANSI_RESET);

    /* ── Network ─────────────────────────────────────────────────────────── */
    sh_print(ANSI_WHITE "  Network  : " ANSI_RESET);
    if (!g_net_hw_ok) {
        sh_print(ANSI_GRAY "no NIC (add -device rtl8139 to QEMU)\n" ANSI_RESET);
    } else if (!g_net_ready) {
        static char macbuf[18];
        net_fmt_mac(&g_net_mac, macbuf);
        sh_print(ANSI_YELLOW "RTL8139  MAC=" ANSI_RESET); sh_print(macbuf);
        sh_print(ANSI_GRAY "  (run 'dhcp' to configure)\n" ANSI_RESET);
    } else {
        static char ipbuf[16], gwbuf[16], macbuf2[18];
        net_fmt_ip(g_net_ip, ipbuf); net_fmt_ip(g_net_gw, gwbuf);
        net_fmt_mac(&g_net_mac, macbuf2);
        sh_print(ANSI_GREEN "UP  " ANSI_RESET);
        sh_print("IP="); sh_print(ipbuf);
        sh_print("  GW="); sh_print(gwbuf);
        sh_print("  MAC="); sh_print(macbuf2); sh_putchar('\n');
    }
}

/* ── cmd_ifconfig ────────────────────────────────────────────────────────── */
static void cmd_ifconfig(void) {
    static char macbuf[18];
    net_fmt_mac(&g_net_mac, macbuf);
    sh_print("NIC   : ");
    sh_print(g_net_hw_ok ? "RTL8139 (found)" : "not found");
    sh_putchar('\n');
    if (!g_net_hw_ok) return;
    sh_print("MAC   : "); sh_print(macbuf); sh_putchar('\n');
    if (!g_net_ready) { sh_print("IP    : (not configured — run 'dhcp')\n"); return; }
    static char buf[16];
    sh_print("IP    : "); net_fmt_ip(g_net_ip,   buf); sh_print(buf); sh_putchar('\n');
    sh_print("Mask  : "); net_fmt_ip(g_net_mask,  buf); sh_print(buf); sh_putchar('\n');
    sh_print("GW    : "); net_fmt_ip(g_net_gw,    buf); sh_print(buf); sh_putchar('\n');
    sh_print("DNS   : "); net_fmt_ip(g_net_dns,   buf); sh_print(buf); sh_putchar('\n');
}

/* ── cmd_dhcp ────────────────────────────────────────────────────────────── */
static void cmd_dhcp(void) {
    if (!g_net_hw_ok) { sh_print("dhcp: no NIC detected\n"); return; }
    sh_print("DHCP: sending Discover... ");
    if (net_up()) {
        static char buf[16];
        sh_print("OK\n");
        sh_print("  IP   : "); net_fmt_ip(g_net_ip,   buf); sh_print(buf); sh_putchar('\n');
        sh_print("  Mask : "); net_fmt_ip(g_net_mask,  buf); sh_print(buf); sh_putchar('\n');
        sh_print("  GW   : "); net_fmt_ip(g_net_gw,    buf); sh_print(buf); sh_putchar('\n');
        sh_print("  DNS  : "); net_fmt_ip(g_net_dns,   buf); sh_print(buf); sh_putchar('\n');
    } else {
        sh_print("FAILED (timeout)\n");
    }
}

/* ── cmd_ntp ─────────────────────────────────────────────────────────────── */
static void cmd_ntp(const char *arg) {
    if (!g_net_ready) { sh_print("ntp: network not up (run 'dhcp' first)\n"); return; }

    /* Default NTP server: time.google.com = 216.239.35.0 */
    ip4_t server = IP4(216,239,35,0);

    /* Allow override: ntp <a.b.c.d> */
    if (arg && arg[0]) {
        /* parse dotted-decimal */
        uint32_t a=0,b=0,c=0,d=0; int n=0;
        const char *p = arg;
        while (*p>='0'&&*p<='9') { a=a*10+(*p-'0'); p++; } if (*p=='.'){p++;n++;}
        while (*p>='0'&&*p<='9') { b=b*10+(*p-'0'); p++; } if (*p=='.'){p++;n++;}
        while (*p>='0'&&*p<='9') { c=c*10+(*p-'0'); p++; } if (*p=='.'){p++;n++;}
        while (*p>='0'&&*p<='9') { d=d*10+(*p-'0'); p++; }
        if (n == 3) server = IP4((uint8_t)a,(uint8_t)b,(uint8_t)c,(uint8_t)d);
    }

    static char srvbuf[16]; net_fmt_ip(server, srvbuf);
    sh_print("NTP: querying "); sh_print(srvbuf); sh_print("... ");

    uint64_t unix_time;
    if (net_ntp(server, &unix_time)) {
        static char timebuf[26]; net_fmt_time(unix_time, timebuf);
        sh_print("OK\n  "); sh_print(timebuf); sh_putchar('\n');
    } else {
        sh_print("FAILED (timeout or no route)\n");
    }
}

/* ── cmd_date ────────────────────────────────────────────────────────────── */
static void cmd_date(void) {
    uint64_t ts = net_get_time();
    if (!ts) {
        sh_print("date: time unknown\n");
        sh_print("  Run 'dhcp' then 'ntp' to sync, or 'ntp' if already connected.\n");
        return;
    }
    static char buf[26]; net_fmt_time(ts, buf);
    sh_print(buf); sh_putchar('\n');
}

/* ── cmd_nslookup ────────────────────────────────────────────────────────── */
static void cmd_nslookup(const char *name) {
    if (!name || !name[0]) { sh_print("usage: nslookup <hostname>\n"); return; }
    if (!g_net_ready) { sh_print("nslookup: network not up (run 'dhcp' first)\n"); return; }
    sh_print("Resolving "); sh_print(name); sh_print("... ");
    ip4_t result;
    if (net_dns_resolve(name, &result)) {
        static char buf[16]; net_fmt_ip(result, buf);
        sh_print(buf); sh_putchar('\n');
    } else {
        sh_print("FAILED\n");
    }
}

static void shell_exec(const char *line) {
    /* ── for/while/if/case/write/append — bypass expand_vars (content is literal) */
    if (str_starts(line, "for "))    { cmd_for(line);           return; }
    if (str_starts(line, "while "))  { cmd_while(line);         return; }
    if (str_starts(line, "if "))     { cmd_if(line);            return; }
    if (str_starts(line, "case "))   { cmd_case(line);          return; }
    if (str_starts(line, "write "))  { cmd_write(line + 6);     return; }
    if (str_starts(line, "append ")) { cmd_append(line + 7);    return; }

    /* ── break / continue ────────────────────────────────────────────────── */
    if (str_eq(line, "break"))    { shell_break    = 1; return; }
    if (str_eq(line, "continue")) { shell_continue = 1; return; }
    if (str_eq(line, "exit"))     { shell_exit     = 1; return; }

    /* ── $() command substitution ────────────────────────────────────────── */
    static char after_csub[EXPAND_MAX];
    do_cmdsub(line, after_csub, EXPAND_MAX);
    line = after_csub;

    /* ── Variable assignment detection ───────────────────────────────────── */
    if (is_assignment(line)) {
        cmd_assign(line);
        return;
    }

    /* ── $var expansion ──────────────────────────────────────────────────── */
    static char expanded_line[EXPAND_MAX];
    expand_vars(line, expanded_line, EXPAND_MAX);
    line = expanded_line;

    /* ── Redirect detection: strip "> file", ">> file", "< file" ───────────── */
    static char clean[LINE_MAX];
    static char redir_out[32];
    static char redir_in[32];
    int redir_append = 0;
    parse_redirects(line, clean, LINE_MAX, redir_out, 32, &redir_append, redir_in, 32);
    line = clean;

    /* ── Pipe detection: split on all '|' separators ─────────────────────── */
    {
        static char seg_buf[PIPE_MAX][LINE_MAX];
        const char *segs[PIPE_MAX];
        int nseg = 0;

        const char *cur = line;
        for (;;) {
            const char *p = cur;
            while (*p && *p != '|') p++;

            uint64_t slen = (uint64_t)(p - cur);
            while (slen > 0 && cur[slen - 1] == ' ') slen--;
            if (slen >= LINE_MAX) slen = LINE_MAX - 1;
            for (uint64_t i = 0; i < slen; i++) seg_buf[nseg][i] = cur[i];
            seg_buf[nseg][slen] = '\0';
            segs[nseg] = seg_buf[nseg];
            nseg++;

            if (!*p || nseg == PIPE_MAX) break;

            cur = p + 1;
            while (*cur == ' ') cur++;
        }

        if (nseg > 1) {
            cmd_pipe_multi(segs, nseg, redir_in, redir_out);
            return;
        }
    }

    /* ── Save g_sh_out; apply redirect if set ────────────────────────────── */
    char saved_sh_out[SH_OUT_MAX];
    {
        int si = 0;
        while (si < SH_OUT_MAX - 1 && g_sh_out[si]) { saved_sh_out[si] = g_sh_out[si]; si++; }
        saved_sh_out[si] = '\0';
    }
    if (redir_out[0]) {
        if (!redir_append) ramfs_remove(redir_out);
        int pi = 0;
        while (pi < SH_OUT_MAX - 1 && redir_out[pi]) { g_sh_out[pi] = redir_out[pi]; pi++; }
        g_sh_out[pi] = '\0';
    }

    /* ── Single exec with optional redirects ─────────────────────────────── */
    if (str_starts(line, "exec ")) {
        if (redir_out[0] || redir_in[0]) {
            /* exec uses its own I/O mechanism; restore g_sh_out first */
            int ri = 0;
            while (ri < SH_OUT_MAX - 1 && saved_sh_out[ri]) { g_sh_out[ri] = saved_sh_out[ri]; ri++; }
            g_sh_out[ri] = '\0';
            if (redir_out[0] && !redir_append) ramfs_remove(redir_out);
            cmd_exec_io(line + 5, redir_out, redir_in);
        } else {
            int ri = 0;
            while (ri < SH_OUT_MAX - 1 && saved_sh_out[ri]) { g_sh_out[ri] = saved_sh_out[ri]; ri++; }
            g_sh_out[ri] = '\0';
            cmd_exec(line + 5);
        }
        return;
    }

    /* ── Built-in dispatch (uses g_sh_out set above) ─────────────────────── */
    if (str_eq(line, "true"))   { var_set("?", "0"); }
    else if (str_eq(line, "false"))  { var_set("?", "1"); }
    else if (str_eq(line, "help"))   { cmd_help(); }
    else if (str_eq(line, "clear"))  { vga_clear(); }
    else if (str_eq(line, "uptime")) { cmd_uptime(); }
    else if (str_eq(line, "fault"))       { cmd_fault(""); }
    else if (str_starts(line, "fault "))  { cmd_fault(line + 6); }
    else if (str_eq(line, "ls"))          { cmd_ls(""); }
    else if (str_starts(line, "ls "))     { cmd_ls(line + 3); }
    else if (str_eq(line, "echo"))   { sh_putchar('\n'); }
    else if (str_starts(line, "echo ")) { sh_print(line + 5); sh_putchar('\n'); }
    else if (str_starts(line, "cat "))    { cmd_cat(line + 4); }
    else if (str_eq(line, "meminfo"))    { cmd_meminfo(); }
    else if (str_starts(line, "malloc ")){ cmd_malloc(line + 7); }
    else if (str_starts(line, "free "))  { cmd_free(line + 5); }
    else if (str_eq(line, "ps"))         { cmd_ps(); }
    else if (str_starts(line, "spawn ")) { cmd_spawn(line + 6); }
    else if (str_starts(line, "kill "))  { cmd_kill(line + 5); }
    else if (str_starts(line, "rm "))    { cmd_rm(line + 3); }
    else if (str_starts(line, "cp "))    { cmd_cp(line + 3); }
    else if (str_eq(line, "mount"))           { cmd_mount(); }
    else if (str_eq(line, "df"))              { cmd_df(); }
    else if (str_eq(line, "sync"))            { fat32_sync(); sh_print("sync: dati scritti su disco\n"); }
    else if (str_starts(line, "mkdir "))      { cmd_mkdir(line + 6); }
    else if (str_starts(line, "wget "))       { cmd_wget(line + 5); }
    else if (str_eq(line, "wget"))            { cmd_wget(""); }
    else if (str_starts(line, "ping "))       { cmd_ping(line + 5); }
    else if (str_eq(line, "ping"))            { cmd_ping(""); }
    else if (str_starts(line, "edit "))       { cmd_edit(line + 5); }
    else if (str_eq(line, "edit"))            { cmd_edit(""); }
    else if (str_eq(line, "pwd"))             { cmd_pwd(); }
    else if (str_eq(line, "cd"))              { cmd_cd(""); }
    else if (str_starts(line, "cd "))         { cmd_cd(line + 3); }
    else if (str_starts(line, "touch "))      { cmd_touch(line + 6); }
    else if (str_starts(line, "mv "))         { cmd_mv(line + 3); }
    else if (str_starts(line, "pkg "))        { cmd_pkg(line + 4); }
    else if (str_eq(line, "pkg"))             { cmd_pkg(""); }
    else if (str_eq(line, "printenv"))   { cmd_printenv(); }
    else if (str_starts(line, "let "))   { cmd_let(line + 4); }
    else if (str_starts(line, "read "))  { cmd_read(line + 5); }
    else if (str_eq(line, "read"))       { cmd_read(""); }
    else if (str_starts(line, "source ")){ cmd_source(line + 7); }
    else if (str_eq(line, "source"))     { cmd_source(""); }
    else if (str_starts(line, "printf "))  { cmd_printf(line + 7); }
    else if (str_starts(line, "shift "))   { cmd_shift(line + 6); }
    else if (str_eq(line, "shift"))        { cmd_shift(""); }
    else if (str_starts(line, "setlayout ")) { cmd_setlayout(line + 10); }
    else if (str_eq(line, "setlayout"))      { cmd_setlayout(""); }
    else if (str_starts(line, "hostname ")) { cmd_hostname(line + 9); }
    else if (str_eq(line, "hostname"))      { cmd_hostname(""); }
    else if (str_starts(line, "config "))   { cmd_config(line + 7); }
    else if (str_eq(line, "config"))        { cmd_config(""); }
    else if (str_eq(line, "whoami"))        { cmd_whoami(); }
    else if (str_eq(line, "logout"))        { login(); }
    else if (str_eq(line, "users"))         { cmd_users(); }
    else if (str_starts(line, "useradd "))  { cmd_useradd(line + 8); }
    else if (str_starts(line, "passwd "))   { cmd_passwd(line + 7); }
    else if (str_eq(line, "passwd"))        { cmd_passwd(""); }
    else if (str_starts(line, "su "))       { cmd_su(line + 3); }
    else if (str_eq(line, "su"))            { cmd_su(""); }
    else if (str_starts(line, "ext2ls "))   { cmd_ext2ls(line + 7); }
    else if (str_eq(line, "ext2ls"))        { cmd_ext2ls(""); }
    else if (str_starts(line, "ext2cat "))  { cmd_ext2cat(line + 8); }
    else if (str_starts(line, "ext2write ")){ cmd_ext2write(line + 10); }
    else if (str_starts(line, "ext2mkdir ")){ cmd_ext2mkdir(line + 10); }
    else if (str_starts(line, "ext2chmod ")){ cmd_ext2chmod(line + 10); }
    else if (str_starts(line, "ext2chown ")){ cmd_ext2chown(line + 10); }
    else if (str_eq(line, "hwinfo"))              { cmd_hwinfo(); }
    else if (str_eq(line, "sysmon"))              { cmd_sysmon(); }
    else if (str_eq(line, "ifconfig"))            { cmd_ifconfig(); }
    else if (str_eq(line, "dhcp"))                { cmd_dhcp(); }
    else if (str_starts(line, "ntp "))            { cmd_ntp(line + 4); }
    else if (str_eq(line, "ntp"))                 { cmd_ntp(""); }
    else if (str_eq(line, "date"))                { cmd_date(); }
    else if (str_starts(line, "nslookup "))       { cmd_nslookup(line + 9); }
    else if (str_starts(line, "open "))           { cmd_open(line + 5); }
    else if (str_eq(line, "open"))                { shell_spawn_path("/data/bin/files"); }
    else {
        /* Restore before error output so it always goes to VGA */
        sh_flush();
        int ri = 0;
        while (ri < SH_OUT_MAX - 1 && saved_sh_out[ri]) { g_sh_out[ri] = saved_sh_out[ri]; ri++; }
        g_sh_out[ri] = '\0';
        vga_print("unknown: ");
        vga_print(line);
        vga_putchar('\n');
        return;
    }

    /* ── Restore g_sh_out ────────────────────────────────────────────────── */
    sh_flush();   /* write accumulated output to ramfs before releasing context */
    {
        int ri = 0;
        while (ri < SH_OUT_MAX - 1 && saved_sh_out[ri]) { g_sh_out[ri] = saved_sh_out[ri]; ri++; }
        g_sh_out[ri] = '\0';
    }
}

/* ── shell_exec_multi ─────────────────────────────────────────────────────
 * Split 'line' on ';' and execute each segment in order.
 * Compound commands (for/while/if) are recognised by keyword and collected
 * in full — up to and including their closing "; done" or "; fi" — so that
 * their internal semicolons are not mistaken for segment separators.
 * Example: let n=0; for i in 1 2 3; do let n=$n+$i; done; echo $n       */
static void shell_exec_multi(const char *line) {
    static char seg[EXPAND_MAX];
    const char *p = line;
    /* && / || short-circuit state:
     * sep_and/sep_or: the connector before the NEXT segment.
     * last_ok: whether the previous segment's $? was 0.              */
    int sep_and = 0, sep_or = 0, last_ok = 1;

    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;

        uint64_t slen = 0;

        if (str_starts(p, "write ") || str_starts(p, "append ")) {
            /* write/append take the rest of the line as content — no ';' split */
            while (*p) {
                if (slen + 1 < EXPAND_MAX) seg[slen++] = *p;
                p++;
            }
        } else if (str_starts(p, "for ") || str_starts(p, "while ")) {
            /* Collect until "; done" inclusive */
            while (*p) {
                if (p[0]==';' && p[1]==' ' &&
                    p[2]=='d' && p[3]=='o' && p[4]=='n' && p[5]=='e' &&
                    (p[6]=='\0' || p[6]==';' || p[6]==' ')) {
                    for (int i = 0; i < 6 && slen + 1 < EXPAND_MAX; i++)
                        seg[slen++] = p[i];
                    p += 6;
                    if (*p == ';') p++;   /* skip separator after "done" */
                    break;
                }
                if (slen + 1 < EXPAND_MAX) seg[slen++] = *p;
                p++;
            }
        } else if (str_starts(p, "if ")) {
            /* Collect until "; fi" inclusive */
            while (*p) {
                if (p[0]==';' && p[1]==' ' &&
                    p[2]=='f' && p[3]=='i' &&
                    (p[4]=='\0' || p[4]==';' || p[4]==' ')) {
                    for (int i = 0; i < 4 && slen + 1 < EXPAND_MAX; i++)
                        seg[slen++] = p[i];
                    p += 4;
                    if (*p == ';') p++;
                    break;
                }
                if (slen + 1 < EXPAND_MAX) seg[slen++] = *p;
                p++;
            }
        } else if (str_starts(p, "case ")) {
            /* Collect until " esac" or "; esac" inclusive */
            while (*p) {
                /* "esac" at end of string or followed by separator */
                if (p[0]=='e' && p[1]=='s' && p[2]=='a' && p[3]=='c' &&
                    (p[4]=='\0' || p[4]==';' || p[4]==' ')) {
                    for (int i = 0; i < 4 && slen + 1 < EXPAND_MAX; i++)
                        seg[slen++] = p[i];
                    p += 4;
                    if (*p == ';') p++;
                    break;
                }
                if (slen + 1 < EXPAND_MAX) seg[slen++] = *p;
                p++;
            }
        } else {
            /* Normal command: split at ';', '&&', or '||' */
            int next_and = 0, next_or = 0;
            while (*p) {
                if (*p == ';') { p++; break; }
                if (p[0]=='&' && p[1]=='&') { p += 2; next_and = 1; break; }
                if (p[0]=='|' && p[1]=='|') { p += 2; next_or  = 1; break; }
                if (slen + 1 < EXPAND_MAX) seg[slen++] = *p;
                p++;
            }
            /* The connector we just read applies to the NEXT segment (saved below). */
            (void)next_and; (void)next_or;  /* used after execution */
            while (slen > 0 && seg[slen - 1] == ' ') slen--;
            seg[slen] = '\0';

            /* Determine whether to execute this segment */
            int skip = 0;
            if (sep_and && !last_ok) skip = 1;  /* && but previous failed */
            if (sep_or  &&  last_ok) skip = 1;  /* || but previous succeeded */

            if (slen > 0 && !skip) {
                shell_exec(seg);
                if (shell_break || shell_continue || shell_exit) break;
                /* Update last_ok from $? */
                const char *qv = var_get("?");
                last_ok = (!qv || qv[0] == '0');
            } else if (slen > 0 && skip) {
                /* skipped: last_ok unchanged for further chaining */
            }

            sep_and = next_and;
            sep_or  = next_or;
            continue;
        }

        while (slen > 0 && seg[slen - 1] == ' ') slen--;
        seg[slen] = '\0';

        if (slen > 0) {
            int cskip = (sep_and && !last_ok) || (sep_or && last_ok);
            if (!cskip) {
                shell_exec(seg);
                if (shell_break || shell_continue || shell_exit) break;
                const char *qv = var_get("?");
                last_ok = (!qv || qv[0] == '0');
            }
            sep_and = 0; sep_or = 0;
        }
    }
}

/* ── Command history ──────────────────────────────────────────────────────
 * Circular ring of the last HIST_MAX non-empty commands.
 * hist_n   = total commands ever stored (modulo HIST_MAX gives ring index)
 * hist_cur = navigation cursor (-1 = not browsing, else distance from end) */
#define HIST_MAX 16
static char hist[HIST_MAX][LINE_MAX];
static int  hist_n   = 0;   /* total stored */
static int  hist_cur = -1;  /* -1 = live input */

static void hist_push(const char *cmd) {
    int idx = hist_n % HIST_MAX;
    int i = 0;
    while (i < LINE_MAX - 1 && cmd[i]) { hist[idx][i] = cmd[i]; i++; }
    hist[idx][i] = '\0';
    hist_n++;
}

/* Overwrite the current input line and display a new one in its place.
 * prompt_len = visible length of the prompt string already on screen.    */
static void line_redraw(const char *prompt, int prompt_len,
                        char *line, int *len, const char *newcmd) {
    /* Erase current input: go to start of line, reprint prompt,
     * write new content, blank any leftover chars from old content.     */
    int old_len = *len;
    int new_len = 0;
    while (newcmd[new_len]) new_len++;
    if (new_len >= LINE_MAX) new_len = LINE_MAX - 1;

    vga_putchar('\r');
    vga_set_color(VGA_COLOR_YELLOW_ON_BLACK);
    vga_print(prompt);
    vga_set_color(VGA_COLOR_WHITE_ON_BLACK);
    for (int i = 0; i < new_len; i++) vga_putchar(newcmd[i]);
    /* blank leftovers */
    for (int i = new_len; i < old_len + prompt_len; i++) vga_putchar(' ');
    /* move cursor back to end of new content */
    for (int i = new_len; i < old_len + prompt_len; i++) vga_putchar('\b');

    for (int i = 0; i < new_len; i++) line[i] = newcmd[i];
    *len = new_len;
}

/* ── shell_task ───────────────────────────────────────────────────────────── */
void shell_task(void) {
    /* ── Boot splash: ASCII-art hyena ─────────────────────────────────────── */
    static const char * const greetings[] = {
        "          Welcome back, hyena.",
        "          Ready to hunt?",
        "          The pack is here.",
        "          Greetings, alpha.",
        "          The savanna awaits.",
        "          Another glorious boot.",
        "          Good to see you again!",
        "          HyenaOS at your service.",
        "          Back so soon? Good.",
        "          All systems go.",
    };
    static const int ngreetings = 10;
    /* Use CMOS RTC seconds (0x00) as seed — changes every real-world second,
     * giving a different greeting each boot regardless of timer_ticks. */
    outb(0x70u, 0x00u);
    uint8_t rtc_sec_bcd = inb(0x71u);
    uint32_t rtc_sec = ((rtc_sec_bcd >> 4) * 10u) + (rtc_sec_bcd & 0x0Fu);
    const char *greeting = greetings[(rtc_sec ^ timer_ticks) % (uint32_t)ngreetings];

    vga_set_color(VGA_COLOR_YELLOW_ON_BLACK);
    vga_print(greeting);
    vga_print("\n                      /\n");
    vga_set_color(VGA_COLOR_WHITE_ON_BLACK);
    vga_print("                 _,     _,\n");
    vga_print("                /)|    /)\\\n");
    vga_print("                \\_'-\"`/(_/```\",,\n");
    vga_print("                  /   <        ``--._\n");
    vga_print("                  |. _ )     `    *  ',\n");
    vga_print("                  ^  ^/_,     *     (\\*\\\n");
    vga_print("                  (#_/  `\\)  /'  * - ))_|\n");
    vga_print("                   U      \\  \\*   _,//_ *\n");
    vga_print("                           ) >\\_* ((|\\_/\n");
    vga_print("                           \\ | \\  | # (\n");
    vga_print("                            \\#  \\#\\ \\ #\n");
    vga_print("                             \\\\  \\(  )/\n");
    vga_print("                             _)> _))/(_\n");
    vga_set_color(VGA_COLOR_CYAN_ON_BLACK);
    vga_print("             b'ger .-\\\\,, , /\\\\//\\//\\\\/),, ,,)/\n");
    vga_print("                     ,\\.        .-    -'-,)\\/.'))  \n");
    vga_set_color(VGA_COLOR_GREEN_ON_BLACK);
    vga_print("\n  HyenaOS  --  type 'help' for commands\n\n");
    vga_set_color(VGA_COLOR_WHITE_ON_BLACK);

    char prompt[160];
    int  prompt_len = 0;
    char line[LINE_MAX];

#ifndef HYENA_ARM64
    login();   /* autenticazione: cicla finché le credenziali non sono valide */
#endif

    for (;;) {
        /* Prompt stile Unix: "user@host:cwd$ " ('#' per root). */
        {
            const char *cwd  = task_getcwd();
            const char *host = config_hostname();
            int pi = 0;
            for (int i = 0; g_cur_user[i] && pi < 40; i++) prompt[pi++] = g_cur_user[i];
            prompt[pi++] = '@';
            for (int i = 0; host[i] && pi < 72; i++) prompt[pi++] = host[i];
            prompt[pi++] = ':';
            for (int i = 0; cwd[i] && pi < 150; i++) prompt[pi++] = cwd[i];
            prompt[pi++] = (task_getuid() == 0) ? '#' : '$';
            prompt[pi++] = ' ';
            prompt[pi]   = '\0';
            prompt_len   = pi;
        }

        /* Prompt */
        vga_set_color(VGA_COLOR_YELLOW_ON_BLACK);
        vga_print(prompt);
        vga_set_color(VGA_COLOR_WHITE_ON_BLACK);

        int len    = 0;
        hist_cur   = -1;   /* not browsing history */

        /* Read line */
        for (;;) {
            char c = kb_getchar();

            /* Se il focus è su un'altra finestra (calcolatrice, browser …)
             * gira il tasto al WM invece di processarlo nella shell. */
            if (!wm_focused_is_shell()) {
                wm_key_event(c);
                continue;
            }

            if (c == '\n') {
                vga_putchar('\n');
                break;
            }

            /* ── Backspace ─────────────────────────────────────────── */
            if (c == '\b') {
                if (len > 0) { len--; vga_putchar('\b'); }
                continue;
            }

            /* ── Ctrl+L: pulisci schermo, stampa prompt + input corrente ── */
            if (c == '\x0C') {
                vga_clear();
                vga_set_color(VGA_COLOR_YELLOW_ON_BLACK);
                vga_print(prompt);
                vga_set_color(VGA_COLOR_WHITE_ON_BLACK);
                for (int i = 0; i < len; i++) vga_putchar(line[i]);
                continue;
            }

            /* ── Up arrow: go back in history ──────────────────────── */
            if (c == '\x11') {
                int avail = hist_n < HIST_MAX ? hist_n : HIST_MAX;
                if (avail == 0) continue;
                if (hist_cur < avail - 1) hist_cur++;
                int idx = ((hist_n - 1 - hist_cur) % HIST_MAX + HIST_MAX) % HIST_MAX;
                line_redraw(prompt, prompt_len, line, &len, hist[idx]);
                continue;
            }

            /* ── Down arrow: go forward in history ─────────────────── */
            if (c == '\x12') {
                if (hist_cur <= 0) {
                    /* back to live (empty) input */
                    if (hist_cur == 0) {
                        hist_cur = -1;
                        line_redraw(prompt, prompt_len, line, &len, "");
                    }
                    continue;
                }
                hist_cur--;
                int idx = ((hist_n - 1 - hist_cur) % HIST_MAX + HIST_MAX) % HIST_MAX;
                line_redraw(prompt, prompt_len, line, &len, hist[idx]);
                continue;
            }

            /* ── Regular character ──────────────────────────────────── */
            if (len < LINE_MAX - 1) {
                line[len++] = c;
                vga_putchar(c);
            }
        }
        line[len] = '\0';

        if (len > 0) {
            hist_push(line);
            shell_exec_multi(line);
        }
    }
}
