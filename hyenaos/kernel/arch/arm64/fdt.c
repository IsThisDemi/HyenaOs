/* fdt.c — minimal flattened device tree (DTB) reader.
 *
 * QEMU places the DTB at the start of RAM for bare-metal ELF kernels (and
 * passes its address in x0 for Linux-style boots).  We only need the memory
 * node for now: "memory@…" → "reg" = <base size> with 2 address/size cells.
 * Device discovery from the DTB (virtio-mmio, GIC, UART, RTC) is the next step
 * of docs/PLAN.md 1.1. */
#include <stdint.h>
#include "arm64.h"

#define FDT_MAGIC      0xd00dfeed
#define FDT_BEGIN_NODE 1
#define FDT_END_NODE   2
#define FDT_PROP       3
#define FDT_NOP        4
#define FDT_END        9

static uint32_t be32(const void *p) {
    const uint8_t *b = p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}
static uint64_t be64(const void *p) { return ((uint64_t)be32(p) << 32) | be32((const uint8_t *)p + 4); }
static int starts(const char *s, const char *p) { while (*p) if (*s++ != *p++) return 0; return 1; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

/* Returns 1 and fills base/size if a memory node was found. */
int fdt_memory(uint64_t dtb_pa, uint64_t *base, uint64_t *size) {
    const uint8_t *fdt = P2V(dtb_pa);
    if (be32(fdt) != FDT_MAGIC) return 0;
    uint32_t off_struct = be32(fdt + 8), off_strings = be32(fdt + 12);
    const uint8_t *p = fdt + off_struct;
    const char *strings = (const char *)fdt + off_strings;
    int depth = 0, in_mem = -1;
    for (int guard = 0; guard < 100000; guard++) {
        uint32_t tok = be32(p); p += 4;
        if (tok == FDT_BEGIN_NODE) {
            const char *name = (const char *)p;
            int n = 0; while (name[n]) n++;
            p += (n + 4) & ~3;
            depth++;
            if (depth == 2 && starts(name, "memory")) in_mem = depth;
        } else if (tok == FDT_END_NODE) {
            if (in_mem == depth) in_mem = -1;
            depth--;
        } else if (tok == FDT_PROP) {
            uint32_t len = be32(p), nameoff = be32(p + 4);
            const uint8_t *val = p + 8;
            p += 8 + ((len + 3) & ~3u);
            if (in_mem == depth && streq(strings + nameoff, "reg") && len >= 16) {
                *base = be64(val); *size = be64(val + 8);
                return 1;
            }
        } else if (tok == FDT_NOP) {
            continue;
        } else break;                   /* FDT_END or corruption */
    }
    return 0;
}

/* Copies property `name` of /chosen (e.g. "rng-seed") into out; its length, or 0. */
int fdt_chosen_prop(uint64_t dtb_pa, const char *name, uint8_t *out, int max) {
    const uint8_t *fdt = P2V(dtb_pa);
    if (be32(fdt) != FDT_MAGIC) return 0;
    uint32_t off_struct = be32(fdt + 8), off_strings = be32(fdt + 12);
    const uint8_t *p = fdt + off_struct;
    const char *strings = (const char *)fdt + off_strings;
    int depth = 0, in_chosen = 0;
    for (int guard = 0; guard < 100000; guard++) {
        uint32_t tok = be32(p); p += 4;
        if (tok == FDT_BEGIN_NODE) {
            const char *nm = (const char *)p;
            int n = 0; while (nm[n]) n++;
            p += (n + 4) & ~3;
            depth++;
            if (depth == 2 && streq(nm, "chosen")) in_chosen = 1;
        } else if (tok == FDT_END_NODE) {
            if (depth == 2) in_chosen = 0;
            depth--;
        } else if (tok == FDT_PROP) {
            uint32_t len = be32(p), nameoff = be32(p + 4);
            const uint8_t *val = p + 8;
            p += 8 + ((len + 3) & ~3u);
            if (in_chosen && depth == 2 && streq(strings + nameoff, name)) {
                int k = (int)len < max ? (int)len : max;
                for (int i = 0; i < k; i++) out[i] = val[i];
                return k;
            }
        } else if (tok == FDT_NOP) continue;
        else break;
    }
    return 0;
}

/* The first node whose "compatible" list holds `compat`: its "reg" cells as
 * 64-bit values (address/size pairs, 2+2 cells as on QEMU's virt board) in
 * out[]; returns how many values, 0 if there is no such node. */
static int has_compat(const uint8_t *val, uint32_t len, const char *compat) {
    uint32_t i = 0;
    while (i < len) {
        const char *s = (const char *)val + i;
        if (streq(s, compat)) return 1;
        while (i < len && val[i]) i++;
        i++;
    }
    return 0;
}
int fdt_find_compatible(uint64_t dtb_pa, const char *compat, uint64_t *out, int max) {
    const uint8_t *fdt = P2V(dtb_pa);
    if (be32(fdt) != FDT_MAGIC) return 0;
    uint32_t off_struct = be32(fdt + 8), off_strings = be32(fdt + 12);
    const uint8_t *p = fdt + off_struct;
    const char *strings = (const char *)fdt + off_strings;
    enum { DEPTH = 16 };
    const uint8_t *reg[DEPTH] = { 0 }; uint32_t reglen[DEPTH] = { 0 }; int match[DEPTH] = { 0 };
    int depth = 0;
    for (int guard = 0; guard < 200000; guard++) {
        uint32_t tok = be32(p); p += 4;
        if (tok == FDT_BEGIN_NODE) {
            const char *nm = (const char *)p;
            int n = 0; while (nm[n]) n++;
            p += (n + 4) & ~3;
            depth++;
            if (depth < DEPTH) { reg[depth] = 0; reglen[depth] = 0; match[depth] = 0; }
        } else if (tok == FDT_END_NODE) {
            if (depth < DEPTH && match[depth] && reg[depth]) {
                int k = 0;
                for (uint32_t o = 0; o + 8 <= reglen[depth] && k < max; o += 8) out[k++] = be64(reg[depth] + o);
                return k;
            }
            depth--;
            if (depth < 0) break;
        } else if (tok == FDT_PROP) {
            uint32_t len = be32(p), nameoff = be32(p + 4);
            const uint8_t *val = p + 8;
            p += 8 + ((len + 3) & ~3u);
            if (depth < DEPTH) {
                if (streq(strings + nameoff, "reg")) { reg[depth] = val; reglen[depth] = len; }
                else if (streq(strings + nameoff, "compatible") && has_compat(val, len, compat)) match[depth] = 1;
            }
        } else if (tok == FDT_NOP) continue;
        else break;
    }
    return 0;
}
