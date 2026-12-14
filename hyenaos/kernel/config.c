#include "../include/config.h"
#include "../include/fat32.h"
#include "../include/keyboard.h"
#include <stdint.h>

/* ── Config store persistente su /mnt/system/config ────────────────────────
 * Tabella in-memory chiave→valore, serializzata come righe "chiave=valore".
 * Paths FAT32 relativi alla root del volume (senza prefisso /mnt).            */

#define CFG_MAX      32
#define CFG_KEY_SZ   32
#define CFG_VAL_SZ   64
#define CFG_PATH     "system/config"
#define CFG_IO_SZ    2048

typedef struct { char key[CFG_KEY_SZ]; char val[CFG_VAL_SZ]; uint8_t used; } cfg_entry_t;

static cfg_entry_t g_cfg[CFG_MAX];
static char        g_cfg_io[CFG_IO_SZ];        /* buffer I/O (BSS)            */
static char        g_hostname[CFG_VAL_SZ] = "hyena";
static int         g_loaded = 0;

/* ── string helpers (freestanding) ─────────────────────────────────────────── */
static int cstreq(const char *a, const char *b) {
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}
static void cstrcpy(char *d, const char *s, int max) {
    int i = 0;
    for (; s[i] && i < max - 1; i++) d[i] = s[i];
    d[i] = '\0';
}

/* ── tabella ────────────────────────────────────────────────────────────────── */
static cfg_entry_t *cfg_find(const char *key) {
    for (int i = 0; i < CFG_MAX; i++)
        if (g_cfg[i].used && cstreq(g_cfg[i].key, key)) return &g_cfg[i];
    return 0;
}

static cfg_entry_t *cfg_slot(const char *key) {
    cfg_entry_t *e = cfg_find(key);
    if (e) return e;
    for (int i = 0; i < CFG_MAX; i++)
        if (!g_cfg[i].used) { g_cfg[i].used = 1; cstrcpy(g_cfg[i].key, key, CFG_KEY_SZ); return &g_cfg[i]; }
    return 0;   /* tabella piena */
}

/* Applica una impostazione nota (chiamato da load e da set). */
static void cfg_apply(const char *key, const char *val) {
    if (cstreq(key, "keyboard")) {
        if (cstreq(val, "it")) kb_set_layout(KB_LAYOUT_IT);
        else if (cstreq(val, "us")) kb_set_layout(KB_LAYOUT_US);
    } else if (cstreq(key, "hostname")) {
        cstrcpy(g_hostname, val, CFG_VAL_SZ);
    }
}

/* ── layout /mnt/{system,home,bin} ─────────────────────────────────────────── */
void fs_layout_init(void) {
    if (!fat32_ready()) return;
    /* fat32_mkdir è idempotente ai fini pratici: se la dir esiste già fallisce
     * silenziosamente, e va bene.                                              */
    fat32_mkdir("system");
    fat32_mkdir("home");
    fat32_mkdir("bin");
}

/* ── parse del contenuto "chiave=valore\n" ─────────────────────────────────── */
static void cfg_parse(const char *buf, uint32_t len) {
    uint32_t i = 0;
    while (i < len) {
        char key[CFG_KEY_SZ]; char val[CFG_VAL_SZ];
        int ki = 0, vi = 0; int in_val = 0;
        while (i < len && buf[i] != '\n') {
            char c = buf[i++];
            if (!in_val && c == '=') { in_val = 1; continue; }
            if (!in_val) { if (ki < CFG_KEY_SZ - 1) key[ki++] = c; }
            else         { if (vi < CFG_VAL_SZ - 1) val[vi++] = c; }
        }
        if (i < len) i++;   /* salta '\n' */
        key[ki] = '\0'; val[vi] = '\0';
        if (ki > 0 && in_val) {
            cfg_entry_t *e = cfg_slot(key);
            if (e) { cstrcpy(e->val, val, CFG_VAL_SZ); cfg_apply(e->key, e->val); }
        }
    }
}

void config_load(void) {
    for (int i = 0; i < CFG_MAX; i++) g_cfg[i].used = 0;
    g_loaded = 1;
    if (!fat32_ready()) return;
    uint32_t sz = CFG_IO_SZ;
    if (!fat32_read(CFG_PATH, (uint8_t *)g_cfg_io, &sz)) return;  /* file assente = ok */
    cfg_parse(g_cfg_io, sz);
}

/* Serializza la tabella su disco. */
static int cfg_persist(void) {
    if (!fat32_ready()) return 0;
    uint32_t n = 0;
    for (int i = 0; i < CFG_MAX && n < CFG_IO_SZ - CFG_KEY_SZ - CFG_VAL_SZ - 2; i++) {
        if (!g_cfg[i].used) continue;
        for (int k = 0; g_cfg[i].key[k]; k++) g_cfg_io[n++] = g_cfg[i].key[k];
        g_cfg_io[n++] = '=';
        for (int k = 0; g_cfg[i].val[k]; k++) g_cfg_io[n++] = g_cfg[i].val[k];
        g_cfg_io[n++] = '\n';
    }
    return fat32_write(CFG_PATH, (const uint8_t *)g_cfg_io, n);
}

const char *config_get(const char *key) {
    cfg_entry_t *e = cfg_find(key);
    return e ? e->val : 0;
}

int config_set(const char *key, const char *val) {
    if (!g_loaded) config_load();
    cfg_entry_t *e = cfg_slot(key);
    if (!e) return 0;
    cstrcpy(e->val, val, CFG_VAL_SZ);
    cfg_apply(e->key, e->val);
    return cfg_persist();
}

const char *config_hostname(void) { return g_hostname; }
