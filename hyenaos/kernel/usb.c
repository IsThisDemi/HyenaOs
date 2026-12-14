/* kernel/usb.c — UHCI USB controller + HID boot keyboard driver
 *
 * Supporta:
 *  - Ricerca del controller UHCI tramite scan PCI class 0x0C/0x03/0x00
 *  - Inizializzazione UHCI (reset, frame list, avvio scheduler)
 *  - Rilevamento dispositivo sulla porta, reset, enable
 *  - Enumerazione USB: SET_ADDRESS, SET_CONFIGURATION, HID SET_PROTOCOL boot
 *  - Polling interrupt-IN da 8 byte (HID boot keyboard report)
 *  - Conversione keycode HID → ASCII e invio a kb_putchar()
 *
 * Limitazioni (sufficienti per tastiera QEMU):
 *  - Solo un controller UHCI, solo porta 1
 *  - Nessun supporto hub
 *  - Solo boot protocol (nessun descriptor parsing)
 */

#include "../include/usb.h"
#include "../include/pci.h"
#include "../include/keyboard.h"
#include "../include/mouse.h"
#include "../include/pmm.h"
#include "../include/io.h"
#include <stdint.h>
#include <stddef.h>

/* ── UHCI I/O register offsets ──────────────────────────────────────────── */
#define UHCI_CMD    0x00u   /* 2 byte: command                              */
#define UHCI_STS    0x02u   /* 2 byte: status                               */
#define UHCI_INTR   0x04u   /* 2 byte: interrupt enable                     */
#define UHCI_FRNUM  0x06u   /* 2 byte: frame number                         */
#define UHCI_FLBASE 0x08u   /* 4 byte: frame list base address              */
#define UHCI_SOFMOD 0x0Cu   /* 1 byte: start-of-frame modifier              */
#define UHCI_PORTSC1 0x10u  /* 2 byte: port 1 status/control                */
#define UHCI_PORTSC2 0x12u  /* 2 byte: port 2 status/control                */

/* USBCMD bits */
#define CMD_RS      0x0001u  /* Run/Stop                                     */
#define CMD_HCRESET 0x0002u  /* Host Controller Reset                        */
#define CMD_GRESET  0x0004u  /* Global Reset                                 */

/* PORTSC bits */
#define PORT_CONNECT  0x0001u  /* Current Connect Status                     */
#define PORT_CSCHG    0x0002u  /* Connect Status Change                      */
#define PORT_ENABLE   0x0004u  /* Port Enabled                               */
#define PORT_ENCHG    0x0008u  /* Port Enable/Disable Change                 */
#define PORT_RESET    0x0200u  /* Port Reset                                 */
#define PORT_LOSPD    0x0100u  /* Low Speed Device Attached                  */

/* ── TD / QH structures ─────────────────────────────────────────────────── */
/* Ogni TD è 32 byte, allineato a 16 byte (UHCI richiede allineamento a 16).
 * Usiamo padding a 32 per semplicità.                                       */
typedef struct __attribute__((packed)) {
    uint32_t link;      /* link ptr: next TD/QH; bit0=terminate,bit1=QH     */
    uint32_t ctrl_sts;  /* control & status                                  */
    uint32_t token;     /* PID | addr | endpt | maxlen | ...                 */
    uint32_t buf;       /* physical address of data buffer                   */
    uint32_t _pad[4];   /* pad to 32 bytes                                   */
} uhci_td_t;

/* Ogni QH è 8 byte, allineato a 16 byte.                                   */
typedef struct __attribute__((packed)) {
    uint32_t hlink;     /* horizontal link (next QH/TD)                      */
    uint32_t elink;     /* vertical (element) link (first TD)                */
    uint32_t _pad[2];   /* pad to 16 bytes                                   */
} uhci_qh_t;

/* TD ctrl_sts bits */
#define TD_STS_ACTIVE  (1u << 23)   /* TD is active (to be processed)       */
#define TD_STS_STALL   (1u << 22)
#define TD_STS_DBUFERR (1u << 21)
#define TD_STS_BABBLE  (1u << 20)
#define TD_STS_NAK     (1u << 19)
#define TD_STS_CRCERR  (1u << 18)
#define TD_STS_ERROR   (1u << 16)   /* 2-bit error counter field             */
#define TD_STS_SPD     (1u << 29)   /* Short Packet Detect                   */
#define TD_STS_LS      (1u << 26)   /* Low Speed Device                      */
#define TD_STS_ISO     (1u << 25)   /* Isochronous TD                        */
#define TD_STS_IOC     (1u << 24)   /* Interrupt on Complete                 */
/* actual_length = ctrl_sts[10:0] */

/* TD token helpers */
#define TD_TOKEN(pid,addr,endpt,toggle,maxlen) \
    ((uint32_t)(pid) | ((uint32_t)(addr) << 8) | ((uint32_t)(endpt) << 15) | \
     ((uint32_t)(toggle) << 19) | (((uint32_t)(maxlen) - 1u) << 21))

#define PID_SETUP 0x2Du
#define PID_IN    0x69u
#define PID_OUT   0xE1u

/* Link pointer terminate bit */
#define LP_TERM  1u
#define LP_QH    2u   /* set if pointing to a QH */

/* ── Global driver state ────────────────────────────────────────────────── */
static uint16_t  g_iobase  = 0;    /* UHCI I/O base port                    */
static int       g_ready   = 0;    /* 1 once keyboard is enumerated         */
static uint8_t   g_devaddr = 0;    /* USB device address assigned           */
static int       g_ls      = 0;    /* 1 = low-speed device                  */
static uint8_t   g_toggle  = 0;    /* data toggle for keyboard endpoint     */

/* USB mouse state */
static int       g_mouse_ready  = 0;  /* 1 se mouse USB trovato             */
static uint8_t   g_mouse_addr   = 0;  /* USB address del mouse              */
static int       g_mouse_ls     = 0;  /* low-speed mouse                    */
static uint8_t   g_mouse_toggle = 0;  /* data toggle per interrupt endpoint */

/* DMA-accessible memory (identity-mapped): frame list + TDs + QH + buffers */
static uint32_t  *g_framelist = 0; /* 1024-entry frame list (4 KB)          */
static uhci_qh_t *g_intr_qh   = 0; /* QH per keyboard (frame list entry)   */
static uhci_td_t *g_intr_td   = 0; /* interrupt IN TD per keyboard          */
static uint8_t   *g_intr_buf  = 0; /* 8-byte HID report buffer keyboard     */
static uhci_qh_t *g_mouse_qh  = 0; /* QH per mouse                         */
static uhci_td_t *g_mouse_td  = 0; /* interrupt IN TD per mouse             */
static uint8_t   *g_mouse_buf = 0; /* 4-byte HID report buffer mouse        */

/* Control transfer staging (reused for all control transfers)               */
static uint8_t   *g_setup_pkt = 0; /* 8-byte setup packet buffer            */
static uhci_td_t *g_ctrl_tds  = 0; /* pool di 4 TDs per control            */
static uint8_t   *g_ctrl_buf  = 0; /* up to 64 bytes data buffer            */

/* ── I/O helpers ─────────────────────────────────────────────────────────── */
static inline void uhci_out8(uint16_t port, uint8_t v) { outb(port, v); }
static inline uint16_t uhci_in16(uint16_t reg) {
    return inw((uint16_t)(g_iobase + reg));
}
static inline void uhci_out16(uint16_t reg, uint16_t v) {
    outw((uint16_t)(g_iobase + reg), v);
}
static inline uint32_t uhci_in32(uint16_t reg) {
    return inl((uint16_t)(g_iobase + reg));
}
static inline void uhci_out32(uint16_t reg, uint32_t v) {
    outl((uint16_t)(g_iobase + reg), v);
}

/* ── Busy-wait delay in microseconds (approssimato) ─────────────────────── */
static void udelay(uint32_t us) {
    /* 1 out per ~0.5µs su hardware moderno; usiamo un loop conservativo.
     * Su QEMU è irrilevante — tutto è simulato.                             */
    for (uint32_t i = 0; i < us * 2u; i++)
        outb(0x80u, 0u);   /* port 0x80 = POST diagnostic, safe no-op      */
}

/* ── PCI: trova UHCI per class/subclass/progif ──────────────────────────── */
static int pci_find_uhci(uint8_t *bus_o, uint8_t *dev_o, uint8_t *func_o) {
    for (uint8_t bus = 0; bus < 32; bus++) {
        for (uint8_t d = 0; d < 32; d++) {
            uint32_t id0 = pci_read32(bus, d, 0, 0);
            if ((id0 & 0xFFFFu) == 0xFFFFu) continue;
            uint8_t nfunc = (pci_read32(bus, d, 0, 0x0Cu) >> 16) & 0x80u ? 8u : 1u;
            for (uint8_t f = 0; f < nfunc; f++) {
                uint32_t cc = pci_read32(bus, d, f, 0x08u);
                /* class=0x0C, subclass=0x03, progif=0x00 → UHCI */
                if ((cc >> 8) == 0x0C0300u) {
                    *bus_o = bus; *dev_o = d; *func_o = f;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* ── Alloca una pagina fisica (identity mapped) ──────────────────────────── */
static void *alloc_dma_page(void) {
    return (void *)pmm_alloc_frame();
}

/* ── UHCI controller reset e init ────────────────────────────────────────── */
static void uhci_reset(void) {
    /* Global reset: hold for 10 ms */
    uhci_out16(UHCI_CMD, CMD_GRESET);
    udelay(10000u);
    uhci_out16(UHCI_CMD, 0);
    udelay(10000u);

    /* Host controller reset */
    uhci_out16(UHCI_CMD, CMD_HCRESET);
    for (int i = 0; i < 1000; i++) {
        if (!(uhci_in16(UHCI_CMD) & CMD_HCRESET)) break;
        udelay(100u);
    }

    uhci_out16(UHCI_INTR,  0);          /* disable all interrupts            */
    uhci_out16(UHCI_FRNUM, 0);          /* start at frame 0                  */
    uhci_out16(UHCI_STS,   0x003Fu);    /* clear all status bits             */
    uhci_out8((uint16_t)(g_iobase + UHCI_SOFMOD), 0x40u); /* default SOF 1ms */
}

/* ── Port reset e enable ─────────────────────────────────────────────────── */
static int port_reset_enable(uint16_t portsc_reg, int *ls_out) {
    /* Reset the port for 50 ms */
    uint16_t v = uhci_in16(portsc_reg);
    uhci_out16(portsc_reg, (uint16_t)(v | PORT_RESET));
    udelay(50000u);
    uhci_out16(portsc_reg, (uint16_t)(v & ~PORT_RESET));
    udelay(10000u);

    /* Enable port and clear change bits */
    v = uhci_in16(portsc_reg);
    uhci_out16(portsc_reg, (uint16_t)(v | PORT_ENABLE | PORT_CSCHG | PORT_ENCHG));
    udelay(10000u);

    v = uhci_in16(portsc_reg);
    if (!(v & PORT_ENABLE)) return 0;

    *ls_out = (v & PORT_LOSPD) ? 1 : 0;
    return 1;
}

/* ── Build a setup-stage TD ──────────────────────────────────────────────── */
static void td_setup(uhci_td_t *td, uint32_t next_phys, int ls,
                     uint8_t addr, uint32_t setup_phys) {
    td->link     = next_phys | 4u;  /* depth-first */
    td->ctrl_sts = TD_STS_ACTIVE | (3u << 27) /* 3 errors */
                 | (ls ? TD_STS_LS : 0u);
    td->token    = TD_TOKEN(PID_SETUP, addr, 0, 0, 8);
    td->buf      = setup_phys;
}

/* ── Build a data-IN TD ──────────────────────────────────────────────────── */
static void td_in(uhci_td_t *td, uint32_t next_phys, int ls,
                  uint8_t addr, uint8_t endpt, uint8_t toggle,
                  uint16_t maxlen, uint32_t buf_phys) {
    td->link     = next_phys | 4u;
    td->ctrl_sts = TD_STS_ACTIVE | (3u << 27) | (ls ? TD_STS_LS : 0u);
    td->token    = TD_TOKEN(PID_IN, addr, endpt, toggle, maxlen);
    td->buf      = buf_phys;
}

/* ── Build a zero-length status-OUT (ACK) TD ─────────────────────────────── */
static void td_status_out(uhci_td_t *td, int ls, uint8_t addr) {
    td->link     = LP_TERM;
    td->ctrl_sts = TD_STS_ACTIVE | (3u << 27) | (ls ? TD_STS_LS : 0u)
                 | TD_STS_IOC;
    td->token    = TD_TOKEN(PID_OUT, addr, 0, 1, 1); /* maxlen=1 means 0 bytes */
    td->buf      = 0;
}

/* ── Build a zero-length status-IN (ACK) TD ─────────────────────────────── */
static void td_status_in(uhci_td_t *td, int ls, uint8_t addr) {
    td->link     = LP_TERM;
    td->ctrl_sts = TD_STS_ACTIVE | (3u << 27) | (ls ? TD_STS_LS : 0u)
                 | TD_STS_IOC;
    td->token    = TD_TOKEN(PID_IN, addr, 0, 1, 1);
    td->buf      = 0;
}

/* ── Esegue un control transfer (polling, bloccante) ─────────────────────── */
/* Restituisce 1 se OK, 0 su errore. */
static int ctrl_transfer(uint8_t bmRT, uint8_t bReq, uint16_t wVal,
                         uint16_t wIdx, uint16_t wLen,
                         void *data_out, uint32_t data_buf_phys) {
    /* Riempie setup packet */
    g_setup_pkt[0] = bmRT;
    g_setup_pkt[1] = bReq;
    g_setup_pkt[2] = (uint8_t)(wVal & 0xFFu);
    g_setup_pkt[3] = (uint8_t)(wVal >> 8);
    g_setup_pkt[4] = (uint8_t)(wIdx & 0xFFu);
    g_setup_pkt[5] = (uint8_t)(wIdx >> 8);
    g_setup_pkt[6] = (uint8_t)(wLen & 0xFFu);
    g_setup_pkt[7] = (uint8_t)(wLen >> 8);

    uint32_t setup_phys = (uint32_t)(uint64_t)g_setup_pkt;
    int ls = g_ls;
    uint8_t addr = g_devaddr;

    /* TD chain: SETUP → (DATA IN)* → STATUS OUT */
    int ntd = 0;
    uhci_td_t *tds = g_ctrl_tds;

    if (wLen > 0 && (bmRT & 0x80u)) {
        /* IN data: SETUP TD */
        td_setup(&tds[ntd], (uint32_t)(uint64_t)&tds[ntd + 1], ls, addr, setup_phys);
        ntd++;
        /* DATA IN TD */
        td_in(&tds[ntd], (uint32_t)(uint64_t)&tds[ntd + 1], ls, addr, 0, 1,
              (uint16_t)(wLen > 64u ? 64u : wLen), data_buf_phys);
        ntd++;
        /* STATUS OUT */
        td_status_out(&tds[ntd], ls, addr);
        ntd++;
    } else {
        /* OUT/no data: SETUP TD */
        td_setup(&tds[ntd], (uint32_t)(uint64_t)&tds[ntd + 1], ls, addr, setup_phys);
        ntd++;
        /* STATUS IN */
        td_status_in(&tds[ntd], ls, addr);
        ntd++;
    }

    /* Inserisce il primo TD nella frame list (frame 0) */
    g_framelist[0] = (uint32_t)(uint64_t)&tds[0];

    /* Avvia scheduler se fermo */
    uhci_out16(UHCI_FRNUM, 0);
    if (!(uhci_in16(UHCI_CMD) & CMD_RS))
        uhci_out16(UHCI_CMD, CMD_RS);

    /* Aspetta completamento (polling status, max 100 ms) */
    for (int i = 0; i < 10000; i++) {
        udelay(10u);
        /* Controlla l'ultimo TD */
        if (!(tds[ntd - 1].ctrl_sts & TD_STS_ACTIVE)) break;
    }

    /* Controlla errori */
    uint32_t last = tds[ntd - 1].ctrl_sts;
    if (last & (TD_STS_STALL | TD_STS_DBUFERR | TD_STS_BABBLE)) return 0;
    if (last & TD_STS_ACTIVE) return 0; /* timeout */

    /* Copia dati se richiesto */
    if (data_out && wLen > 0 && (bmRT & 0x80u)) {
        uint8_t *src = g_ctrl_buf;
        uint8_t *dst = (uint8_t *)data_out;
        for (uint16_t i = 0; i < wLen && i < 64u; i++) dst[i] = src[i];
    }

    /* Rimuovi TD dalla frame list */
    g_framelist[0] = LP_TERM;
    return 1;
}

/* ── Enumerazione USB per HID keyboard ──────────────────────────────────── */
static int usb_enumerate(void) {
    uint32_t buf_phys = (uint32_t)(uint64_t)g_ctrl_buf;

    /* 1. GET_DESCRIPTOR device (solo 8 byte per ora — bMaxPacketSize0) */
    if (!ctrl_transfer(0x80u, 6u, 0x0100u, 0, 8, NULL, buf_phys)) return 0;

    /* 2. SET_ADDRESS = 1 */
    g_devaddr = 0;
    if (!ctrl_transfer(0x00u, 5u, 1u, 0, 0, NULL, 0)) return 0;
    g_devaddr = 1;
    udelay(5000u);

    /* 3. GET_DESCRIPTOR config (sufficiente ottenere i primi 64 byte) */
    if (!ctrl_transfer(0x80u, 6u, 0x0200u, 0, 64u, NULL, buf_phys)) return 0;

    /* 4. SET_CONFIGURATION = 1 */
    if (!ctrl_transfer(0x00u, 9u, 1u, 0, 0, NULL, 0)) return 0;

    /* 5. HID SET_PROTOCOL = boot (0): bmRT=0x21, bReq=0x0B, wVal=0, wIdx=iface=0 */
    if (!ctrl_transfer(0x21u, 0x0Bu, 0u, 0, 0, NULL, 0)) return 0;

    /* 6. HID SET_IDLE = 0 (non inviare report se non cambia): bReq=0x0A, wVal=0 */
    ctrl_transfer(0x21u, 0x0Au, 0u, 0, 0, NULL, 0);  /* ignorare errore */

    return 1;
}

/* ── Setup interrupt-IN TD per keyboard polling ─────────────────────────── */
static void setup_intr_td(void) {
    uint32_t buf_phys = (uint32_t)(uint64_t)g_intr_buf;
    uint32_t td_phys  = (uint32_t)(uint64_t)g_intr_td;
    uint32_t qh_phys  = (uint32_t)(uint64_t)g_intr_qh;

    /* Keyboard TD: interrupt IN, endpoint 1, 8 bytes */
    g_intr_td->link     = LP_TERM;
    g_intr_td->ctrl_sts = TD_STS_ACTIVE | (3u << 27)
                        | (g_ls ? TD_STS_LS : 0u);
    g_intr_td->token    = TD_TOKEN(PID_IN, g_devaddr, 1, g_toggle, 8);
    g_intr_td->buf      = buf_phys;

    /* Keyboard QH: element = keyboard TD; hlink = terminate (aggiornato da
     * setup_mouse_td se il mouse viene aggiunto) */
    g_intr_qh->hlink = LP_TERM;
    g_intr_qh->elink = td_phys;

    /* Inserisce la keyboard QH in ogni frame della frame list */
    uint32_t qh_ptr = qh_phys | LP_QH;
    for (int i = 0; i < 1024; i++)
        g_framelist[i] = qh_ptr;
}

static void setup_mouse_td(void) {
    uint32_t buf_phys = (uint32_t)(uint64_t)g_mouse_buf;
    uint32_t td_phys  = (uint32_t)(uint64_t)g_mouse_td;
    uint32_t qh_phys  = (uint32_t)(uint64_t)g_mouse_qh;

    /* Mouse TD: interrupt IN, endpoint 1, 4 bytes (HID boot mouse report) */
    g_mouse_td->link     = LP_TERM;
    g_mouse_td->ctrl_sts = TD_STS_ACTIVE | (3u << 27)
                         | (g_mouse_ls ? TD_STS_LS : 0u);
    g_mouse_td->token    = TD_TOKEN(PID_IN, g_mouse_addr, 1, g_mouse_toggle, 4);
    g_mouse_td->buf      = buf_phys;

    /* Mouse QH: element = mouse TD; horizontal terminate */
    g_mouse_qh->hlink = LP_TERM;
    g_mouse_qh->elink = td_phys;

    /* Collega la keyboard QH → mouse QH (catena orizzontale) */
    g_intr_qh->hlink = qh_phys | LP_QH;
}

/* ── Mappa HID keycode → ASCII ──────────────────────────────────────────── */
/* Tabella: indice = keycode HID, valore = ASCII base (senza shift)          */
static const uint8_t hid_to_ascii[128] = {
    /* 0x00 */ 0, 0, 0, 0,
    /* 0x04 */ 'a','b','c','d','e','f','g','h','i','j','k','l','m',
               'n','o','p','q','r','s','t','u','v','w','x','y','z',
    /* 0x1E */ '1','2','3','4','5','6','7','8','9','0',
    /* 0x28 */ '\n', 27, '\b', '\t', ' ',
    /* 0x2D */ '-', '=', '[', ']', '\\', 0, ';', '\'', '`', ',', '.', '/',
    /* 0x39 */ 0,   /* Caps Lock */
    /* 0x3A-0x44 */ 0,0,0,0,0,0,0,0,0,0,0,   /* F1-F11 */
    /* 0x45 */ 0,   /* F12 */
    /* 0x46-0x4E */ 0,0,0,0,0,0,0,0,0,   /* PrintScr … PageUp */
    /* 0x4F */ '\x1D',  /* Right Arrow */
    /* 0x50 */ '\x1C',  /* Left Arrow  */
    /* 0x51 */ '\x12',  /* Down Arrow  */
    /* 0x52 */ '\x11',  /* Up Arrow    */
};

static const uint8_t hid_to_ascii_shift[128] = {
    /* 0x00 */ 0, 0, 0, 0,
    /* 0x04 */ 'A','B','C','D','E','F','G','H','I','J','K','L','M',
               'N','O','P','Q','R','S','T','U','V','W','X','Y','Z',
    /* 0x1E */ '!','@','#','$','%','^','&','*','(',')',
    /* 0x28 */ '\n', 27, '\b', '\t', ' ',
    /* 0x2D */ '_', '+', '{', '}', '|', 0, ':', '"', '~', '<', '>', '?',
    /* 0x39 */ 0,
    /* 0x3A-0x44 */ 0,0,0,0,0,0,0,0,0,0,0,
    /* 0x45 */ 0,
    /* 0x46-0x4E */ 0,0,0,0,0,0,0,0,0,
    /* 0x4F */ '\x1D',
    /* 0x50 */ '\x1C',
    /* 0x51 */ '\x12',
    /* 0x52 */ '\x11',
};

/* Stato precedente per rilevare key-down (non auto-repeat nel boot protocol) */
static uint8_t g_prev_report[8];

/* ── usb_kbd_poll ────────────────────────────────────────────────────────── */
void usb_kbd_poll(void) {
    if (!g_ready || !g_intr_td) return;

    /* TD ancora in elaborazione dal controller → niente da fare */
    if (g_intr_td->ctrl_sts & TD_STS_ACTIVE) return;

    /* Controlla errori e ripristina il TD */
    uint32_t sts = g_intr_td->ctrl_sts;
    if (sts & (TD_STS_STALL | TD_STS_DBUFERR | TD_STS_BABBLE)) {
        /* Errore: reset TD */
        g_intr_td->ctrl_sts = TD_STS_ACTIVE | (3u << 27)
                            | (g_ls ? TD_STS_LS : 0u);
        return;
    }

    /* Leggi il report (8 byte) */
    uint8_t *r = g_intr_buf;
    uint8_t modifier = r[0];
    int shift = (modifier & 0x22u) ? 1 : 0;   /* Shift L/R */
    int ctrl  = (modifier & 0x11u) ? 1 : 0;   /* Ctrl L/R  */

    /* Confronta con il report precedente per trovare nuovi tasti */
    for (int ki = 2; ki < 8; ki++) {
        uint8_t kc = r[ki];
        if (kc == 0 || kc == 1) continue;   /* nessun tasto / errore overflow */

        /* Verifica se era già premuto */
        int already = 0;
        for (int pi = 2; pi < 8; pi++)
            if (g_prev_report[pi] == kc) { already = 1; break; }
        if (already) continue;

        /* Nuovo tasto: traduzione */
        char ascii = 0;
        if (kc < 128u) {
            if (ctrl) {
                /* Ctrl combo: usa la posizione della lettera */
                if (kc >= 0x04u && kc <= 0x1Du) {
                    /* a=0x04→Ctrl+A=0x01, ..., z=0x1D→Ctrl+Z=0x1A */
                    ascii = (char)(kc - 0x04u + 1u);
                }
            } else {
                ascii = (char)(shift ? hid_to_ascii_shift[kc] : hid_to_ascii[kc]);
            }
        }
        if (ascii) kb_putchar(ascii);
    }

    /* Salva il report corrente */
    for (int i = 0; i < 8; i++) g_prev_report[i] = r[i];

    /* Aggiorna toggle e riattiva il TD */
    g_toggle ^= 1u;
    g_intr_td->token = TD_TOKEN(PID_IN, g_devaddr, 1, g_toggle, 8);
    g_intr_td->ctrl_sts = TD_STS_ACTIVE | (3u << 27)
                        | (g_ls ? TD_STS_LS : 0u);

    /* Poll anche il mouse USB se presente */
    if (g_mouse_ready && g_mouse_td) {
        if (!(g_mouse_td->ctrl_sts & TD_STS_ACTIVE)) {
            uint32_t ms = g_mouse_td->ctrl_sts;
            if (!(ms & (TD_STS_STALL | TD_STS_DBUFERR | TD_STS_BABBLE))) {
                uint8_t *mr = g_mouse_buf;
                int32_t dx = (int32_t)(int8_t)mr[1];
                int32_t dy = (int32_t)(int8_t)mr[2];
                uint8_t mb = mr[0] & 0x07u;
                if (dx || dy || mb != mouse_get_buttons())
                    mouse_feed(dx, dy, mb);
            }
            /* Riattiva il mouse TD */
            g_mouse_toggle ^= 1u;
            g_mouse_td->token = TD_TOKEN(PID_IN, g_mouse_addr, 1,
                                         g_mouse_toggle, 4);
            g_mouse_td->ctrl_sts = TD_STS_ACTIVE | (3u << 27)
                                 | (g_mouse_ls ? TD_STS_LS : 0u);
        }
    }
}

/* ── usb_init ────────────────────────────────────────────────────────────── */
int usb_init(void) {
    /* 1. Trova il controller UHCI su PCI */
    uint8_t bus, dev, func;
    if (!pci_find_uhci(&bus, &dev, &func)) return 0;

    /* 2. Abilita Bus Master + I/O Space */
    pci_enable_busmaster(bus, dev, func);

    /* 3. Leggi BAR4 (I/O base per UHCI) */
    uint32_t bar4 = pci_bar(bus, dev, func, 4);
    if (!(bar4 & 1u)) return 0;   /* deve essere I/O space */
    g_iobase = (uint16_t)(bar4 & 0xFFE0u);

    /* 4. Alloca pagine DMA */
    g_framelist = (uint32_t *)alloc_dma_page();          /* 4 KB frame list  */
    if (!g_framelist) return 0;

    uint8_t *page2 = (uint8_t *)alloc_dma_page();        /* TDs + QH + bufs  */
    if (!page2) return 0;

    /* Layout nella seconda pagina (4096 byte):
     *   0x000 – 0x07F: 4 × uhci_td_t  (control TDs, 32 byte ciascuno)
     *   0x080 – 0x08F: 1 × uhci_qh_t  (keyboard QH, 16 byte)
     *   0x090 – 0x0BF: 1 × uhci_td_t  (keyboard interrupt TD, 32 byte)
     *   0x0C0 – 0x0C7: 8 byte keyboard intr buf
     *   0x0C8 – 0x0CF: 8 byte setup pkt
     *   0x0D0 – 0x10F: 64 byte ctrl data buf
     *   0x110 – 0x11F: 1 × uhci_qh_t  (mouse QH, 16 byte)
     *   0x120 – 0x14F: 1 × uhci_td_t  (mouse interrupt TD, 32 byte)
     *   0x150 – 0x153: 4 byte mouse intr buf
     */
    g_ctrl_tds  = (uhci_td_t *)(page2 + 0x000);
    g_intr_qh   = (uhci_qh_t *)(page2 + 0x080);
    g_intr_td   = (uhci_td_t *)(page2 + 0x090);
    g_intr_buf  = page2 + 0x0C0;
    g_setup_pkt = page2 + 0x0C8;
    g_ctrl_buf  = page2 + 0x0D0;
    g_mouse_qh  = (uhci_qh_t *)(page2 + 0x110);
    g_mouse_td  = (uhci_td_t *)(page2 + 0x120);
    g_mouse_buf = page2 + 0x150;

    /* Inizializza la frame list con LP_TERM */
    for (int i = 0; i < 1024; i++) g_framelist[i] = LP_TERM;

    /* 5. Reset controller */
    uhci_reset();

    /* 6. Imposta frame list base */
    uhci_out32(UHCI_FLBASE, (uint32_t)(uint64_t)g_framelist);
    uhci_out16(UHCI_FRNUM, 0);

    /* 7. Avvia lo scheduler */
    uhci_out16(UHCI_CMD, CMD_RS);

    /* 8. Cerca dispositivi sulle due porte: prima tastiera, poi mouse */
    uint16_t portregs[2] = { UHCI_PORTSC1, UHCI_PORTSC2 };

    /* Prova a trovare la tastiera su qualsiasi porta */
    int kbd_port = -1;
    for (int p = 0; p < 2; p++) {
        if (uhci_in16(portregs[p]) & PORT_CONNECT) { kbd_port = p; break; }
    }
    if (kbd_port < 0) return 0;

    /* 9. Reset e abilita la porta tastiera */
    if (!port_reset_enable(portregs[kbd_port], &g_ls)) return 0;

    /* 10. Enumerazione tastiera (addr=1) */
    if (!usb_enumerate()) return 0;

    /* 11. Setup keyboard interrupt-IN TD */
    g_toggle = 0;
    setup_intr_td();
    g_ready = 1;

    /* 12. Prova mouse sulla porta rimanente */
    int mouse_port = kbd_port ^ 1;  /* l'altra porta */
    if (uhci_in16(portregs[mouse_port]) & PORT_CONNECT) {
        if (port_reset_enable(portregs[mouse_port], &g_mouse_ls)) {
            /* Salva addr tastiera, enumera mouse con addr=2 */
            uint8_t saved_addr = g_devaddr;
            int     saved_ls   = g_ls;
            g_devaddr = 1;   /* il mouse è ancora a addr 0 → assegna 2 */
            g_ls      = g_mouse_ls;
            /* SET_ADDRESS = 2 */
            if (ctrl_transfer(0x00u, 5u, 2u, 0, 0, NULL, 0)) {
                g_devaddr = 2;
                udelay(5000u);
                /* SET_CONFIGURATION = 1 */
                ctrl_transfer(0x00u, 9u, 1u, 0, 0, NULL, 0);
                /* HID SET_PROTOCOL boot */
                ctrl_transfer(0x21u, 0x0Bu, 0u, 0, 0, NULL, 0);
                /* SET_IDLE */
                ctrl_transfer(0x21u, 0x0Au, 0u, 0, 0, NULL, 0);
                g_mouse_addr   = 2;
                g_mouse_toggle = 0;
                setup_mouse_td();
                g_mouse_ready = 1;
            }
            /* Ripristina stato tastiera */
            g_devaddr = saved_addr;
            g_ls      = saved_ls;
        }
    }

    return 1;
}
