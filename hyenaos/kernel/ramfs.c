#include "../include/ramfs.h"
#include "../include/kmalloc.h"
#include <stdint.h>
#include <stddef.h>

/* ── Node layout ──────────────────────────────────────────────────────────── */
#define NAME_MAX 32

typedef struct node {
    char         name[NAME_MAX];
    char        *data;
    uint64_t     size;
    struct node *next;
} node_t;

static node_t *head = NULL;

/* ── Helpers ──────────────────────────────────────────────────────────────── */
static int rfs_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void rfs_copy(char *dst, const char *src, uint64_t max) {
    uint64_t i = 0;
    while (i + 1 < max && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

/* ── ramfs_write ──────────────────────────────────────────────────────────── */
/* Creates or overwrites a file.  Returns 0 on success, -1 on OOM.          */
int ramfs_write(const char *name, const char *data, uint64_t len) {
    /* Allocate new data buffer */
    char *buf = (char *)kmalloc(len + 1);
    if (!buf) return -1;
    for (uint64_t i = 0; i < len; i++) buf[i] = data[i];
    buf[len] = '\0';

    /* Update existing node if the name matches */
    for (node_t *n = head; n; n = n->next) {
        if (rfs_eq(n->name, name)) {
            kfree(n->data);
            n->data = buf;
            n->size = len;
            return 0;
        }
    }

    /* Create a new node */
    node_t *n = (node_t *)kmalloc(sizeof(node_t));
    if (!n) { kfree(buf); return -1; }
    rfs_copy(n->name, name, NAME_MAX);
    n->data = buf;
    n->size = len;
    n->next = head;
    head    = n;
    return 0;
}

/* ── ramfs_read ───────────────────────────────────────────────────────────── */
const char *ramfs_read(const char *name, uint64_t *size_out) {
    for (node_t *n = head; n; n = n->next) {
        if (rfs_eq(n->name, name)) {
            if (size_out) *size_out = n->size;
            return n->data;
        }
    }
    return NULL;
}

/* ── ramfs_ls ─────────────────────────────────────────────────────────────── */
void ramfs_ls(void (*cb)(const char *name)) {
    for (node_t *n = head; n; n = n->next)
        cb(n->name);
}

/* ── ramfs_remove ─────────────────────────────────────────────────────────── */
int ramfs_remove(const char *name) {
    node_t **pp = &head;
    while (*pp) {
        if (rfs_eq((*pp)->name, name)) {
            node_t *del = *pp;
            *pp = del->next;
            kfree(del->data);
            kfree(del);
            return 0;
        }
        pp = &(*pp)->next;
    }
    return -1;   /* not found */
}

/* ── ramfs_append ─────────────────────────────────────────────────────────── */
/* Appends data to an existing file, or creates it if absent.               */
int ramfs_append(const char *name, const char *data, uint64_t len) {
    for (node_t *n = head; n; n = n->next) {
        if (rfs_eq(n->name, name)) {
            char *buf = (char *)kmalloc(n->size + len + 1);
            if (!buf) return -1;
            for (uint64_t i = 0; i < n->size; i++) buf[i] = n->data[i];
            for (uint64_t i = 0; i < len;    i++) buf[n->size + i] = data[i];
            buf[n->size + len] = '\0';
            kfree(n->data);
            n->data  = buf;
            n->size += len;
            return 0;
        }
    }
    return ramfs_write(name, data, len);
}

/* ── ramfs_readdir ────────────────────────────────────────────────────────── */
uint32_t ramfs_readdir(uint32_t idx, char *buf, uint64_t buflen) {
    if (!buf || buflen == 0) return 0;
    uint32_t count = 0;
    for (node_t *n = head; n; n = n->next) {
        if (count == idx) {
            uint64_t i = 0;
            while (n->name[i] && i + 1 < buflen) { buf[i] = n->name[i]; i++; }
            buf[i] = '\0';
            return (uint32_t)i;
        }
        count++;
    }
    return 0;
}
