/* nvme.c — NVM Express disks: the storage of today's real machines.
 *
 * One admin queue pair and one I/O queue pair, polled (like virtio-blk here:
 * requests complete in microseconds and the caller waits); namespace 1 of
 * each controller becomes a disk "nvme<N>n1" in blkdev.c.  Transfers use PRP
 * entries (a list page when a request spans more than two pages).
 * Specification: NVM Express Base 2.0 — registers §3.1, admin commands §5. */
#include <stdint.h>
#include "arm64.h"
#include "pci.h"
#include "blkdev.h"

extern void *pmm_alloc_frames(uint32_t n);
static void up(const char *s) { while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void ud(uint64_t v) { char t[24]; int k = 0; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) klog_putc((uint32_t)t[--k]); }

#define QDEPTH 64
typedef struct { uint32_t cdw0, nsid, cdw2, cdw3; uint64_t mptr, prp1, prp2; uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15; } sqe_t;
typedef struct { uint32_t dw0, dw1; uint16_t sqhd, sqid, cid, status; } cqe_t;
typedef struct { sqe_t *sq; volatile cqe_t *cq; uint16_t tail, head, phase, qid; } nq_t;

typedef struct {
    volatile uint8_t *regs;
    uint32_t dstrd;                      /* doorbell stride, bytes */
    nq_t adm, io;
    uint16_t cid;
    uint64_t *prp_list;                  /* one page of PRP entries */
    uint8_t *scratch;                    /* one page for identify data */
    uint32_t lba_shift;                  /* namespace block size (512 B supported) */
    uint64_t blocks;
    uint32_t max_sectors;                /* largest transfer, 512-byte sectors */
} nvme_t;
static nvme_t g_nvme[4];
static int g_nnvme;

#define R32(n, off)    mmio_r32((n)->regs + (off))
#define W32(n, off, v) mmio_w32((n)->regs + (off), (v))
#define R64(n, off)    mmio_r64((n)->regs + (off))
#define W64(n, off, v) mmio_w64((n)->regs + (off), (v))

static int wait_ready(nvme_t *n, int ready) {
    for (int i = 0; i < 20000000; i++) { if (((R32(n, 0x1c) & 1) != 0) == ready) return 1; if (R32(n, 0x1c) & 2) return 0; }   /* CSTS.RDY, CFS */
    return 0;
}

/* Submits one command and polls for its completion; returns the status (0 = ok). */
static int run(nvme_t *n, nq_t *q, sqe_t *cmd) {
    uint16_t cid = ++n->cid;
    cmd->cdw0 = (cmd->cdw0 & 0xffff) | ((uint32_t)cid << 16);
    q->sq[q->tail] = *cmd;
    __asm__ volatile("dsb sy" ::: "memory");
    q->tail = (uint16_t)((q->tail + 1) % QDEPTH);
    W32(n, 0x1000 + (2 * q->qid) * n->dstrd, q->tail);                 /* SQ tail doorbell */
    for (uint64_t spin = 0; spin < 2000000000ull; spin++) {
        volatile cqe_t *e = &q->cq[q->head];
        if ((e->status & 1) == q->phase) {
            __asm__ volatile("dsb sy" ::: "memory");
            uint16_t st = (uint16_t)(e->status >> 1);
            q->head = (uint16_t)((q->head + 1) % QDEPTH);
            if (!q->head) q->phase ^= 1;
            W32(n, 0x1000 + (2 * q->qid + 1) * n->dstrd, q->head);     /* CQ head doorbell */
            return st;
        }
    }
    up("nvme: command timed out\n");
    return -1;
}

static void zero(void *p, uint64_t len) { uint8_t *b = p; while (len--) *b++ = 0; }

/* PRP entries for a buffer (physically contiguous kernel memory). */
static void set_prps(nvme_t *n, sqe_t *c, void *buf, uint64_t len) {
    uint64_t pa = V2P(buf), first = 4096 - (pa & 4095);
    c->prp1 = pa;
    if (len <= first) { c->prp2 = 0; return; }
    uint64_t rest = len - first, next = (pa + first);
    if (rest <= 4096) { c->prp2 = next; return; }
    int k = 0;
    for (uint64_t a = next; a < pa + len && k < 512; a += 4096) n->prp_list[k++] = a;
    c->prp2 = V2P(n->prp_list);
}

static int io(void *ctx, int write, uint64_t sector, uint32_t count, void *buf) {
    nvme_t *n = ctx;
    uint8_t *p = buf;
    while (count) {
        uint32_t k = count > n->max_sectors ? n->max_sectors : count;
        sqe_t c; zero(&c, sizeof c);
        c.cdw0 = write ? 0x01 : 0x02; c.nsid = 1;
        set_prps(n, &c, p, (uint64_t)k * 512);
        c.cdw10 = (uint32_t)sector; c.cdw11 = (uint32_t)(sector >> 32);
        c.cdw12 = k - 1;                                                 /* blocks, zero-based */
        uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory");   /* one request at a time */
        int st = run(n, &n->io, &c);
        __asm__ volatile("msr daif, %0" :: "r"(d) : "memory");
        if (st) { up("nvme: I/O error, status "); ud((uint64_t)st); up("\n"); return -1; }
        sector += k; count -= k; p += (uint64_t)k * 512;
    }
    return 0;
}

static int queue(nq_t *q, uint16_t qid) {
    q->sq = pmm_alloc_frames(1); q->cq = pmm_alloc_frames(1);
    if (!q->sq || !q->cq) return 0;
    zero(q->sq, 4096); zero((void *)q->cq, 4096);
    q->tail = q->head = 0; q->phase = 1; q->qid = qid;
    return 1;
}

void nvme_probe(pci_dev_t *d) {
    if (g_nnvme == 4) return;
    nvme_t *n = &g_nvme[g_nnvme];
    pci_enable(d);
    n->regs = pci_map_bar(d, 0);
    if (!n->regs) { up("nvme: registers out of reach\n"); return; }
    uint64_t cap = R64(n, 0x00);
    n->dstrd = 4u << ((cap >> 32) & 0xf);
    if (((cap >> 48) & 0xf) > 0) { up("nvme: needs pages larger than 4 KB\n"); return; }

    W32(n, 0x14, 0);                                                     /* CC.EN = 0: reset */
    if (!wait_ready(n, 0)) { up("nvme: controller did not stop\n"); return; }
    if (!queue(&n->adm, 0) || !queue(&n->io, 1)) return;
    n->prp_list = pmm_alloc_frames(1); n->scratch = pmm_alloc_frames(1);
    if (!n->prp_list || !n->scratch) return;
    W32(n, 0x24, (QDEPTH - 1) << 16 | (QDEPTH - 1));                     /* AQA */
    W64(n, 0x28, V2P(n->adm.sq)); W64(n, 0x30, V2P((void *)n->adm.cq));  /* ASQ, ACQ */
    W32(n, 0x14, (4u << 20) | (6u << 16) | 1u);                          /* CQ entries 16 B, SQ 64 B, 4 KB pages, enable */
    if (!wait_ready(n, 1)) { up("nvme: controller did not start\n"); return; }

    sqe_t c; zero(&c, sizeof c);
    c.cdw0 = 0x06; c.prp1 = V2P(n->scratch); c.cdw10 = 1;               /* Identify controller */
    if (run(n, &n->adm, &c)) { up("nvme: identify failed\n"); return; }
    uint8_t mdts = n->scratch[77];
    char model[41]; for (int i = 0; i < 40; i++) model[i] = (char)n->scratch[24 + i];
    model[40] = 0; for (int i = 39; i >= 0 && model[i] == ' '; i--) model[i] = 0;
    n->max_sectors = 128;                                                /* 64 KB, what the PRP list page covers easily */
    if (mdts && (4096u << mdts) / 512 < n->max_sectors) n->max_sectors = (4096u << mdts) / 512;

    zero(&c, sizeof c);
    c.cdw0 = 0x06; c.nsid = 1; c.prp1 = V2P(n->scratch); c.cdw10 = 0;   /* Identify namespace 1 */
    if (run(n, &n->adm, &c)) { up("nvme: no namespace 1\n"); return; }
    n->blocks = *(uint64_t *)n->scratch;
    uint8_t flbas = n->scratch[26] & 0xf;
    n->lba_shift = n->scratch[128 + 4 * flbas + 2];
    if (n->lba_shift != 9) { up("nvme: namespace blocks are not 512 bytes (not supported yet)\n"); return; }

    zero(&c, sizeof c);                                                  /* I/O completion queue 1, polled */
    c.cdw0 = 0x05; c.prp1 = V2P((void *)n->io.cq); c.cdw10 = (QDEPTH - 1) << 16 | 1; c.cdw11 = 1;   /* physically contiguous */
    if (run(n, &n->adm, &c)) { up("nvme: cannot create the completion queue\n"); return; }
    zero(&c, sizeof c);                                                  /* I/O submission queue 1 → CQ 1 */
    c.cdw0 = 0x01; c.prp1 = V2P(n->io.sq); c.cdw10 = (QDEPTH - 1) << 16 | 1; c.cdw11 = 1u << 16 | 1;
    if (run(n, &n->adm, &c)) { up("nvme: cannot create the submission queue\n"); return; }

    char name[16] = "nvme0n1"; name[4] = (char)('0' + g_nnvme);
    g_nnvme++;
    blkdev_register(name, io, n, n->blocks, 259);
    up("nvme: "); up(name); up(" \""); up(model); up("\", "); ud(n->blocks / 2048); up(" MB\n");
}
