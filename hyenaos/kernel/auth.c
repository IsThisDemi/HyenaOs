#include "../include/auth.h"
#include "../include/crypto.h"
#include "../include/fat32.h"
#include <stdint.h>

/* ── Database utenti (in memoria, persistito su /mnt/system/users) ────────── */
#define SALT_LEN  16
#define HASH_LEN  32
#define PBKDF2_ITER 200000u   /* OWASP: PBKDF2-SHA256 tante iterazioni + salt  */

typedef struct {
    char     name[AUTH_NAME_MAX];
    uint32_t uid, gid;
    uint32_t iter;
    uint8_t  salt[SALT_LEN];
    uint8_t  hash[HASH_LEN];
    uint8_t  used;
} user_t;

static user_t g_users[AUTH_MAX_USERS];
static int    g_nusers = 0;

/* ── helper ────────────────────────────────────────────────────────────────── */
static int a_streq(const char *a, const char *b) {
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}
static uint32_t a_strlen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }

static uint64_t rdtsc(void) {
    uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

/* Salt non-segreto: serve solo unicità → mix di rdtsc + contatore. */
static void gen_salt(uint8_t *salt) {
    static uint64_t ctr = 0x9E3779B97F4A7C15ULL;
    for (int i = 0; i < SALT_LEN; i += 8) {
        ctr = ctr * 6364136223846793005ULL + 1442695040888963407ULL + rdtsc();
        for (int j = 0; j < 8 && i + j < SALT_LEN; j++)
            salt[i + j] = (uint8_t)(ctr >> (j * 8));
    }
}

static const char HEX[] = "0123456789abcdef";
static void to_hex(const uint8_t *in, int n, char *out) {
    for (int i = 0; i < n; i++) { out[i*2] = HEX[in[i] >> 4]; out[i*2+1] = HEX[in[i] & 15]; }
    out[n*2] = '\0';
}
static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static int from_hex(const char *in, uint8_t *out, int n) {
    for (int i = 0; i < n; i++) {
        int h = hexval(in[i*2]), l = hexval(in[i*2+1]);
        if (h < 0 || l < 0) return 0;
        out[i] = (uint8_t)((h << 4) | l);
    }
    return 1;
}

/* ── serializzazione ───────────────────────────────────────────────────────── */
static char g_io[4096];

static void save_users(void) {
    if (!fat32_ready()) return;
    uint32_t n = 0;
    char saltx[SALT_LEN*2+1], hashx[HASH_LEN*2+1], num[16];
    for (int u = 0; u < AUTH_MAX_USERS; u++) {
        if (!g_users[u].used) continue;
        to_hex(g_users[u].salt, SALT_LEN, saltx);
        to_hex(g_users[u].hash, HASH_LEN, hashx);
        /* name:uid:gid:iter:salt:hash\n */
        const char *f = g_users[u].name;
        while (*f && n < sizeof(g_io)-1) g_io[n++] = *f++;
        g_io[n++] = ':';
        #define PUTNUM(v) do{ int ni=0; uint32_t vv=(v); if(!vv)num[ni++]='0'; \
            while(vv){num[ni++]='0'+vv%10; vv/=10;} while(ni)g_io[n++]=num[--ni]; }while(0)
        PUTNUM(g_users[u].uid); g_io[n++]=':';
        PUTNUM(g_users[u].gid); g_io[n++]=':';
        PUTNUM(g_users[u].iter); g_io[n++]=':';
        for (int i = 0; saltx[i]; i++) g_io[n++] = saltx[i]; g_io[n++]=':';
        for (int i = 0; hashx[i]; i++) g_io[n++] = hashx[i]; g_io[n++]='\n';
        #undef PUTNUM
    }
    fat32_mkdir("system");
    fat32_write("system/users", (const uint8_t *)g_io, n);
}

static void parse_users(const char *buf, uint32_t len) {
    g_nusers = 0;
    for (int u = 0; u < AUTH_MAX_USERS; u++) g_users[u].used = 0;
    uint32_t i = 0;
    while (i < len && g_nusers < AUTH_MAX_USERS) {
        /* leggi una riga in campi separati da ':' */
        char fields[6][80]; int nf = 0, fi = 0;
        while (i < len && buf[i] != '\n' && nf < 6) {
            char c = buf[i++];
            if (c == ':') { fields[nf][fi] = '\0'; nf++; fi = 0; }
            else if (fi < 79) fields[nf][fi++] = c;
        }
        if (nf < 6 && fi > 0) { fields[nf][fi] = '\0'; nf++; }
        while (i < len && buf[i] != '\n') i++;
        if (i < len) i++;
        if (nf < 6) continue;
        user_t *ut = &g_users[g_nusers];
        int k = 0; for (; fields[0][k] && k < AUTH_NAME_MAX-1; k++) ut->name[k] = fields[0][k];
        ut->name[k] = '\0';
        ut->uid = 0; for (int j = 0; fields[1][j]; j++) ut->uid = ut->uid*10 + (fields[1][j]-'0');
        ut->gid = 0; for (int j = 0; fields[2][j]; j++) ut->gid = ut->gid*10 + (fields[2][j]-'0');
        ut->iter = 0; for (int j = 0; fields[3][j]; j++) ut->iter = ut->iter*10 + (fields[3][j]-'0');
        if (!from_hex(fields[4], ut->salt, SALT_LEN)) continue;
        if (!from_hex(fields[5], ut->hash, HASH_LEN)) continue;
        ut->used = 1;
        g_nusers++;
    }
}

/* ── API ───────────────────────────────────────────────────────────────────── */
static user_t *find_user(const char *name) {
    for (int u = 0; u < AUTH_MAX_USERS; u++)
        if (g_users[u].used && a_streq(g_users[u].name, name)) return &g_users[u];
    return 0;
}

int auth_add_user(const char *name, const char *pass, uint32_t uid, uint32_t gid) {
    if (find_user(name)) return 0;
    int slot = -1;
    for (int u = 0; u < AUTH_MAX_USERS; u++) if (!g_users[u].used) { slot = u; break; }
    if (slot < 0) return 0;
    user_t *ut = &g_users[slot];
    int k = 0; for (; name[k] && k < AUTH_NAME_MAX-1; k++) ut->name[k] = name[k];
    ut->name[k] = '\0';
    ut->uid = uid; ut->gid = gid; ut->iter = PBKDF2_ITER;
    gen_salt(ut->salt);
    pbkdf2_sha256((const uint8_t *)pass, a_strlen(pass), ut->salt, SALT_LEN, ut->iter, ut->hash, HASH_LEN);
    ut->used = 1; g_nusers++;
    save_users();
    return 1;
}

int auth_set_password(const char *name, const char *pass) {
    user_t *ut = find_user(name);
    if (!ut) return 0;
    ut->iter = PBKDF2_ITER;
    gen_salt(ut->salt);
    pbkdf2_sha256((const uint8_t *)pass, a_strlen(pass), ut->salt, SALT_LEN, ut->iter, ut->hash, HASH_LEN);
    save_users();
    return 1;
}

int auth_verify(const char *name, const char *pass, uint32_t *uid, uint32_t *gid) {
    user_t *ut = find_user(name);
    if (!ut) return 0;
    uint8_t h[HASH_LEN];
    pbkdf2_sha256((const uint8_t *)pass, a_strlen(pass), ut->salt, SALT_LEN, ut->iter, h, HASH_LEN);
    uint8_t diff = 0;                       /* confronto a tempo costante */
    for (int i = 0; i < HASH_LEN; i++) diff |= h[i] ^ ut->hash[i];
    if (diff) return 0;
    if (uid) *uid = ut->uid;
    if (gid) *gid = ut->gid;
    return 1;
}

int auth_init(void) {
    if (fat32_ready()) {
        uint32_t sz = sizeof(g_io);
        if (fat32_read("system/users", (uint8_t *)g_io, &sz) && sz > 0)
            parse_users(g_io, sz);
    }
    if (g_nusers == 0) {
        /* Primo avvio: crea root con password di default "root". */
        auth_add_user("root", "root", 0, 0);
    }
    return 1;
}

int auth_user_count(void) { return g_nusers; }

const char *auth_user_name(int idx, uint32_t *uid_out) {
    int c = 0;
    for (int u = 0; u < AUTH_MAX_USERS; u++) {
        if (!g_users[u].used) continue;
        if (c == idx) { if (uid_out) *uid_out = g_users[u].uid; return g_users[u].name; }
        c++;
    }
    return 0;
}

const char *auth_name_for_uid(uint32_t uid) {
    for (int u = 0; u < AUTH_MAX_USERS; u++)
        if (g_users[u].used && g_users[u].uid == uid) return g_users[u].name;
    return 0;
}
