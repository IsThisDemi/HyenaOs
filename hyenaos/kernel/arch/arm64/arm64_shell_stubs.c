/* arm64_shell_stubs.c — stub del "layer processi/exec" per far girare la shell
 * interattiva (kernel/shell.c) sul core ARM.  I comandi BUILT-IN (help, ls, echo,
 * cat, meminfo, …) funzionano; l'exec di programmi esterni (ELF/PE) e l'editor
 * sono no-op finché non si porta il layer processi completo.
 * Fornisce anche kb_getchar leggendo la tastiera via virtio-input. */
#include <stdint.h>

/* ── ATA init (i read/write master+slave sono in blk_shim.c) ─────────────── */
int ata_init(void)       { return 1; }
int ata_init_slave(void) { return 1; }

/* ── Auth: su ARM il login è saltato; questi soddisfano i comandi utente ──── */
int  auth_init(void) { return 0; }
int  auth_verify(const char *n, const char *p, uint32_t *uid, uint32_t *gid) {
    (void)n; (void)p; if (uid) *uid = 0; if (gid) *gid = 0; return 1;
}
int  auth_add_user(const char *n, const char *p, uint32_t uid, uint32_t gid) {
    (void)n; (void)p; (void)uid; (void)gid; return 0;
}
int  auth_set_password(const char *n, const char *p) { (void)n; (void)p; return 0; }
int  auth_user_count(void) { return 1; }
const char *auth_user_name(int idx, uint32_t *uid_out) { (void)idx; if (uid_out) *uid_out = 0; return "root"; }

/* ── Config (impostazioni persistenti) — valori di default ───────────────── */
void        config_load(void) { }
const char *config_get(const char *k) { (void)k; return ""; }
int         config_set(const char *k, const char *v) { (void)k; (void)v; return 0; }
const char *config_hostname(void) { return "hyena"; }

/* ── Loader ELF Linux aarch64 + exec (M-ARM.15) ──────────────────────────── */
void     editor_run(const char *path) { (void)path; }
uint64_t elf_load(const uint8_t *d, uint64_t s, uint64_t **pml4, uint64_t *a, uint64_t *b) {
    (void)d; (void)s; (void)pml4; (void)a; (void)b; return 0;
}
int      pe_is_win64(const uint8_t *d, uint64_t s) { (void)d; (void)s; return 0; }
uint64_t pe_load(const uint8_t *d, uint64_t s, uint64_t **pml4, uint64_t *a, uint64_t *b) {
    (void)d; (void)s; (void)pml4; (void)a; (void)b; return 0;
}

/* ELF loading and process creation live in exec.c. */

/* ── Legacy kernel-shell hooks (x86 process layer) ───────────────────────── */
void sched_foreach(void *cb) { (void)cb; }
void sched_kill(uint32_t id) { (void)id; }
void syscall_request_stdin_flush(void) { }
void builtin_r0_task(void) { }
void builtin_r3_task(void) { }
void task_create_user(void (*fn)(void)) { (void)fn; }
uint32_t task_wait(uint32_t id) { (void)id; return 0; }
uint32_t task_getuid(void) { return 0; }
uint32_t task_getgid(void) { return 0; }
void     task_setugid(uint32_t uid, uint32_t gid) { (void)uid; (void)gid; }
void     task_set_linux_compat(int32_t id) { (void)id; }
static char g_cwd[256] = "/";
const char *task_getcwd(void) { return g_cwd; }
void task_setcwd(const char *p) { int i = 0; while (p[i] && i < 255) { g_cwd[i] = p[i]; i++; } g_cwd[i] = 0; }

