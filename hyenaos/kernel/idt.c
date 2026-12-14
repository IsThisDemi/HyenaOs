#include "../include/idt.h"
#include "../include/io.h"
#include "../include/vga.h"
#include "../include/keyboard.h"
#include "../include/vmm.h"
#include "../include/sched.h"
#include <stdint.h>

/* ── IDT entry (gate descriptor, 16 bytes in 64-bit) ─────────────────────── */
typedef struct {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed)) idt_entry_t;

#define IDT_INTERRUPT_GATE  0x8E
#define IDT_TRAP_GATE       0x8F

typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) idtr_t;

#define IDT_SIZE 256
static idt_entry_t idt[IDT_SIZE] __attribute__((aligned(16)));

/* ── ISR stubs (kernel/isr_stubs.asm) ────────────────────────────────────── */
/* Stub eccezioni CPU 0..31 → dispatcher unico isr_exception_handler(). */
extern void isr0(void);  extern void isr1(void);  extern void isr2(void);
extern void isr3(void);  extern void isr4(void);  extern void isr5(void);
extern void isr6(void);  extern void isr7(void);  extern void isr8(void);
extern void isr9(void);  extern void isr10(void); extern void isr11(void);
extern void isr12(void); extern void isr13(void); extern void isr14(void);
extern void isr15(void); extern void isr16(void); extern void isr17(void);
extern void isr18(void); extern void isr19(void); extern void isr20(void);
extern void isr21(void); extern void isr22(void); extern void isr23(void);
extern void isr24(void); extern void isr25(void); extern void isr26(void);
extern void isr27(void); extern void isr28(void); extern void isr29(void);
extern void isr30(void); extern void isr31(void);
extern void irq0_handler(void);
extern void irq1_handler(void);
extern void irq12_handler(void);
extern void int80_handler(void);
extern int  lx_process_has_handler(uint64_t cr3, int signo);   /* segnali (linux_compat.c) */
extern int  lx_demand_fault(uint64_t vaddr);                   /* demand paging (linux_compat.c) */

/* ── PIC 8259 ─────────────────────────────────────────────────────────────── */
#define PIC1_CMD   0x20
#define PIC1_DATA  0x21
#define PIC2_CMD   0xA0
#define PIC2_DATA  0xA1

static void pic_remap(void) {
    uint8_t m1 = inb(PIC1_DATA);
    uint8_t m2 = inb(PIC2_DATA);

    outb(PIC1_CMD,  0x11); io_wait();
    outb(PIC2_CMD,  0x11); io_wait();
    outb(PIC1_DATA, 0x20); io_wait();   /* IRQ0 → INT 32 */
    outb(PIC2_DATA, 0x28); io_wait();   /* IRQ8 → INT 40 */
    outb(PIC1_DATA, 0x04); io_wait();
    outb(PIC2_DATA, 0x02); io_wait();
    outb(PIC1_DATA, 0x01); io_wait();
    outb(PIC2_DATA, 0x01); io_wait();

    outb(PIC1_DATA, m1);
    outb(PIC2_DATA, m2);
}

/* ── PIT 8253 — reprogram channel 0 to hz ────────────────────────────────── */
static void pit_init(uint32_t hz) {
    uint32_t divisor = 1193182 / hz;
    outb(0x43, 0x36);                           /* ch0, lo/hi, mode 3 */
    outb(0x40, (uint8_t)(divisor & 0xFF));
    outb(0x40, (uint8_t)(divisor >> 8));
}

/* ── Helpers ──────────────────────────────────────────────────────────────── */
static void idt_set(int n, void (*handler)(void), uint8_t type_attr) {
    uint64_t addr = (uint64_t)handler;
    idt[n].offset_low  = (uint16_t)(addr & 0xFFFF);
    idt[n].selector    = 0x08;
    idt[n].ist         = 0;
    idt[n].type_attr   = type_attr;
    idt[n].offset_mid  = (uint16_t)((addr >> 16) & 0xFFFF);
    idt[n].offset_high = (uint32_t)((addr >> 32) & 0xFFFFFFFF);
    idt[n].zero        = 0;
}

extern void idt_flush(idtr_t *idtr);

/* ── Exception handling ─────────────────────────────────────────────────────
 * Tutti i vettori CPU 0..31 entrano da isr_stubs.asm con un frame uniforme
 * (exc_frame_t).  Il dispatcher stampa una diagnostica completa su VGA/GUI +
 * seriale (vga_print fa già il mirror su COM1) e, se il fault è avvenuto in un
 * task non-idle, lo termina invece di fermare l'intero kernel.  Double fault
 * (#8) e machine check (#18) sono sempre fatali: lo stato è troppo compromesso
 * per proseguire in sicurezza.                                                */
typedef struct {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss;
} exc_frame_t;

static const char *exc_name(uint64_t v) {
    switch (v) {
        case 0:  return "Divide-by-zero";
        case 1:  return "Debug";
        case 2:  return "NMI";
        case 3:  return "Breakpoint";
        case 4:  return "Overflow";
        case 5:  return "BOUND range exceeded";
        case 6:  return "Invalid opcode";
        case 7:  return "Device not available";
        case 8:  return "Double fault";
        case 10: return "Invalid TSS";
        case 11: return "Segment not present";
        case 12: return "Stack-segment fault";
        case 13: return "General protection fault";
        case 14: return "Page fault";
        case 16: return "x87 FP exception";
        case 17: return "Alignment check";
        case 18: return "Machine check";
        case 19: return "SIMD FP exception";
        case 21: return "Control-protection";
        default: return "Reserved/Unknown";
    }
}

static void exc_dump(exc_frame_t *f, uint64_t cr2) {
    vga_print("\n[EXCEPTION] #");
    vga_print_dec64(f->vector);
    vga_print(" ");
    vga_print(exc_name(f->vector));
    vga_print("  err=");   vga_print_hex64(f->error_code);
    vga_print("\n  RIP=");    vga_print_hex64(f->rip);
    vga_print(" CS=");        vga_print_hex64(f->cs);
    vga_print(" RFLAGS=");    vga_print_hex64(f->rflags);
    vga_print("\n  RSP=");    vga_print_hex64(f->rsp);
    vga_print(" SS=");        vga_print_hex64(f->ss);
    if (f->vector == 14) { vga_print(" CR2="); vga_print_hex64(cr2); }
    vga_print("\n  RAX=");    vga_print_hex64(f->rax);
    vga_print(" RBX=");       vga_print_hex64(f->rbx);
    vga_print(" RCX=");       vga_print_hex64(f->rcx);
    vga_print(" RDX=");       vga_print_hex64(f->rdx);
    vga_print("\n  RSI=");    vga_print_hex64(f->rsi);
    vga_print(" RDI=");       vga_print_hex64(f->rdi);
    vga_print(" RBP=");       vga_print_hex64(f->rbp);
    vga_print("\n");
}

void isr_exception_handler(exc_frame_t *f) {
    uint64_t cr2 = 0;
    if (f->vector == 14)
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    /* Copy-on-write: #PF di scrittura (err bit0=present, bit1=write) su una
     * pagina presente → prova a risolverla come CoW prima di terminare. */
    if (f->vector == 14 && (f->error_code & 0x3) == 0x3 && vmm_cow_fault(cr2))
        return;   /* pagina copiata/privatizzata: ripeti l'istruzione */

    /* Demand paging: #PF non-present (err bit0=0) su una pagina mmap anonima
     * riservata lazy → alloca la pagina e ripeti. */
    if (f->vector == 14 && !(f->error_code & 0x1) && lx_demand_fault(cr2))
        return;

    uint8_t saved = vga_get_color();
    vga_set_color(VGA_COLOR_YELLOW_ON_BLACK);
    exc_dump(f, cr2);

    int fatal = (f->vector == 8 || f->vector == 18);
    if (!fatal && task_current_id() > 0) {
        /* Fault in un task non-idle: termina solo quel task e prosegui. */
        vga_print("  -> task ");
        vga_print_dec64(task_current_id());
        vga_print(" terminato\n");
        vga_set_color(saved);
        task_exit();   /* non ritorna: context switch al prossimo task */
    }

    /* Fault nel contesto idle/kernel (o eccezione fatale): panic. */
    vga_print("  -> [PANIC] contesto kernel, halt\n");
    vga_set_color(saved);
    for (;;) __asm__ volatile("cli; hlt");
}

/* ── IRQ1 — tastiera ──────────────────────────────────────────────────────── */

/* ── Layout US (default) ───────────────────────────────────────────────── */
static const char sc_us[] = {
    0,   0,  '1','2','3','4','5','6','7','8','9','0','-','=', '\b',
    '\t','q','w','e','r','t','y','u','i','o','p','[',']','\n',
    0,   'a','s','d','f','g','h','j','k','l',';','\'','`',
    0,  '\\','z','x','c','v','b','n','m',',','.','/', 0,
    '*', 0, ' '
};
static const char sc_us_sh[] = {
    0,   0,  '!','@','#','$','%','^','&','*','(',')','_','+', '\b',
    '\t','Q','W','E','R','T','Y','U','I','O','P','{','}','\n',
    0,   'A','S','D','F','G','H','J','K','L',':','"', '~',
    0,  '|', 'Z','X','C','V','B','N','M','<','>','?',  0,
    '*', 0, ' '
};
/* US: nessun tasto AltGr definito */
static const char sc_us_ag[58]    = {0};
static const char sc_us_ag_sh[58] = {0};

/* ── Layout IT (italiano) ──────────────────────────────────────────────── */
/*
 * Differenze principali dalla tastiera IT vs US (scan set 1):
 *   SC 0x0C: ' (apostrofo)    vs -
 *   SC 0x0D: ì (→ 0)         vs =
 *   SC 0x1A: è (→ 0)         vs [
 *   SC 0x1B: +                vs ]
 *   SC 0x27: ò (→ 0)         vs ;
 *   SC 0x28: à (→ 0)         vs '
 *   SC 0x29: \                vs `
 *   SC 0x2B: ù (→ 0)         vs backslash
 *   SC 0x35: - (CRITICO)     vs /
 * Shift:
 *   SC 0x08: / (CRITICO)     vs &   (Shift+7 = /)
 *   SC 0x09: (               vs *   (Shift+8 = ()
 *   SC 0x0A: )               vs (   (Shift+9 = ))
 *   SC 0x0B: =               vs )   (Shift+0 = =)
 *   SC 0x35: _               vs ?
 * AltGr:
 *   SC 0x1A: [               (AltGr+è)
 *   SC 0x1B: ]               (AltGr++)
 *   SC 0x27: @               (AltGr+ò)
 *   SC 0x28: #               (AltGr+à)
 *   SC 0x2B: ~               (AltGr+ù)
 * AltGr+Shift:
 *   SC 0x1A: {
 *   SC 0x1B: }
 */
static const char sc_it[] = {
    0,   0,  '1','2','3','4','5','6','7','8','9','0','\'', 0,  '\b',
    '\t','q','w','e','r','t','y','u','i','o','p', 0,  '+','\n',
    0,   'a','s','d','f','g','h','j','k','l', 0,   0,  '\\',
    0,   0,  'z','x','c','v','b','n','m',',','.', '-', 0,
    '*', 0, ' '
};
static const char sc_it_sh[] = {
    0,   0,  '!','"','#','$','%','&','/','(',')','=','?', '^','\b',
    '\t','Q','W','E','R','T','Y','U','I','O','P', 0,  '*','\n',
    0,   'A','S','D','F','G','H','J','K','L', 0,   0,  '|',
    0,   0,  'Z','X','C','V','B','N','M',';',':','_', 0,
    '*', 0, ' '
};
static const char sc_it_ag[58] = {
    /* 0x00-0x0E */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    /* 0x0F-0x1C */ 0,0,0,0,0,0,0,0,0,0,0,'[',']',0,
    /* 0x1D-0x29 */ 0,0,0,0,0,0,0,0,0,0,'@','#',0,
    /* 0x2A-0x36 */ 0,'~',0,0,0,0,0,0,0,0,0,0,0,
    /* 0x37-0x39 */ 0,0,0
};
static const char sc_it_ag_sh[58] = {
    /* 0x00-0x0E */ 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    /* 0x0F-0x1C */ 0,0,0,0,0,0,0,0,0,0,0,'{','}',0,
    /* 0x1D-0x29 */ 0,0,0,0,0,0,0,0,0,0, 0,  0, 0,
    /* 0x2A-0x36 */ 0,0, 0,0,0,0,0,0,0,0,0,0,0,
    /* 0x37-0x39 */ 0,0,0
};

/* ── Selezione layout attivo ───────────────────────────────────────────── */
static volatile int kb_layout = KB_LAYOUT_IT;  /* default: italiano */

void kb_set_layout(int layout) {
    if (layout == KB_LAYOUT_US || layout == KB_LAYOUT_IT)
        kb_layout = layout;
}

const char *kb_get_layout_name(void) {
    return (kb_layout == KB_LAYOUT_IT) ? "it" : "us";
}

/* ── Modificatori ──────────────────────────────────────────────────────── */
static volatile uint8_t shift_held  = 0;
static volatile uint8_t ctrl_held   = 0;
static volatile uint8_t altgr_held  = 0;  /* Right Alt = AltGr */
static volatile uint8_t alt_held     = 0;  /* Left Alt */
static volatile uint8_t alt_tab_mode = 0;  /* Alt+Tab attivo: emetti commit su Alt-release */
static volatile uint8_t super_held   = 0;  /* Super/Win key (Cmd su Mac) */
static volatile uint8_t super_combo  = 0;  /* ha eseguito un combo mentre Super era tenuto */
static volatile uint8_t super_tab_md = 0;  /* Super+Tab switcher attivo */
static volatile uint8_t extended     = 0;

#define KEY_UP    '\x11'
#define KEY_DOWN  '\x12'
#define KEY_LEFT  '\x1C'
#define KEY_RIGHT '\x1D'

/* ── Coda eventi tastiera RAW (per programmi grafici come DOOM) ─────────────
 * Ogni evento: bit0-7 scancode (senza bit di release), bit8 = pressed,
 * bit9 = tasto esteso (prefisso E0, es. le frecce).  I programmi la leggono
 * via la syscall HyenaOS getkey e mappano lo scancode ai propri tasti.       */
static volatile uint16_t kb_raw[64];
static volatile int kb_raw_head = 0, kb_raw_tail = 0;
static void kb_raw_push(uint16_t ev) {
    int nh = (kb_raw_head + 1) & 63;
    if (nh != kb_raw_tail) { kb_raw[kb_raw_head] = ev; kb_raw_head = nh; }
}
int kb_get_rawevent(void) {          /* ritorna l'evento (u16) o -1 se vuota */
    if (kb_raw_tail == kb_raw_head) return -1;
    uint16_t ev = kb_raw[kb_raw_tail];
    kb_raw_tail = (kb_raw_tail + 1) & 63;
    return (int)ev;
}

void irq1_c_handler(void) {
    uint8_t sc = inb(0x60);

    /* Cattura l'evento raw (per DOOM & co.) prima di ogni altra logica. */
    {
        static int raw_ext = 0;
        if (sc == 0xE0) raw_ext = 1;
        else {
            kb_raw_push((uint16_t)((sc & 0x7F)
                        | (!(sc & 0x80) ? 0x100 : 0)
                        | (raw_ext ? 0x200 : 0)));
            raw_ext = 0;
        }
    }

    /* ── Extended key prefix ──────────────────────────────────────────── */
    if (sc == 0xE0) {
        extended = 1;
        outb(PIC1_CMD, 0x20);
        return;
    }
    if (extended) {
        extended = 0;
        if (sc == 0x38) { altgr_held = 1; outb(PIC1_CMD,0x20); return; } /* AltGr press  */
        if (sc == 0xB8) { altgr_held = 0; outb(PIC1_CMD,0x20); return; } /* AltGr release*/
        /* Super/Win key (Cmd) — press */
        if (sc == 0x5B || sc == 0x5C) {
            super_held = 1; super_combo = 0;
            outb(PIC1_CMD, 0x20); return;
        }
        /* Super/Win key — release */
        if (sc == 0xDB || sc == 0xDC) {
            if (super_tab_md) { kb_putchar('\x15'); super_tab_md = 0; } /* commit switcher */
            else if (!super_combo) kb_putchar('\x1F');  /* Super solo → drawer */
            super_held = 0; super_combo = 0;
            outb(PIC1_CMD, 0x20); return;
        }
        if (!(sc & 0x80)) {
            /* Super+frecce → window snap */
            if (super_held) {
                super_combo = 1;
                if (sc == 0x4Bu) { kb_putchar('\x89'); outb(PIC1_CMD,0x20); return; }
                if (sc == 0x4Du) { kb_putchar('\x8A'); outb(PIC1_CMD,0x20); return; }
                if (sc == 0x48)  { kb_putchar('\x8B'); outb(PIC1_CMD,0x20); return; }
                if (sc == 0x50)  { kb_putchar('\x8C'); outb(PIC1_CMD,0x20); return; }
            }
            /* Ctrl+Su → Mission Control */
            if (ctrl_held && sc == 0x48) { kb_putchar('\x8D'); outb(PIC1_CMD,0x20); return; }
            if (sc == 0x48) kb_putchar(KEY_UP);
            if (sc == 0x50) kb_putchar(KEY_DOWN);
            if (sc == 0x4Bu) kb_putchar(KEY_LEFT);
            if (sc == 0x4Du) kb_putchar(KEY_RIGHT);
            if (sc == 0x53) kb_putchar('\x7F');   /* Delete */
        }
        outb(PIC1_CMD, 0x20);
        return;
    }

    if      (sc == 0x2A || sc == 0x36) shift_held = 1;
    else if (sc == 0xAA || sc == 0xB6) shift_held = 0;
    else if (sc == 0x1D)               ctrl_held  = 1;
    else if (sc == 0x9D)               ctrl_held  = 0;
    else if (sc == 0x38)               alt_held   = 1;   /* Left Alt press  */
    else if (sc == 0xB8) {                               /* Left Alt release */
        if (alt_tab_mode) { kb_putchar('\x15'); alt_tab_mode = 0; } /* commit Alt+Tab */
        alt_held = 0;
    }
    else if (!(sc & 0x80)) {
        /* ── Super/Cmd combos (stile macOS) ────────────────────────────── */
        if (super_held) {
            super_combo = 1;
            /* Super+Tab  → Cmd+Tab: app switcher */
            if (sc == 0x0Fu) { super_tab_md=1; kb_putchar('\x14'); goto eoi; }
            /* Super+Q    → Cmd+Q: chiudi app */
            if (sc == 0x10u) { kb_putchar('\x1E'); goto eoi; }
            /* Super+W    → Cmd+W: chiudi finestra */
            if (sc == 0x11u) { kb_putchar('\x1E'); goto eoi; }
            /* Super+M    → Cmd+M: minimizza */
            if (sc == 0x32u) { kb_putchar('\x87'); goto eoi; }
            /* Super+H    → Cmd+H: nascondi (=minimizza) */
            if (sc == 0x23u) { kb_putchar('\x87'); goto eoi; }
            /* Super+Space → Spotlight (Cmd+Space) */
            if (sc == 0x39u) { kb_putchar('\x8E'); goto eoi; }
            /* Super+,    → Cmd+,: apri Settings */
            if (sc == 0x33u) { kb_putchar('\x88'); goto eoi; }
            /* Super+N    → Cmd+N: nuovo terminale */
            if (sc == 0x31u) { kb_putchar('\x0E'); goto eoi; }
            /* Qualsiasi altro tasto con Super: non emettere carattere */
            goto eoi;
        }
        /* ── Alt+Tab (stile Windows, tenuto per compatibilità) ─────────── */
        if (alt_held && sc == 0x0Fu) {
            alt_tab_mode = 1; kb_putchar('\x14'); goto eoi;
        }
        /* Alt+F4: chiudi finestra */
        if (alt_held && sc == 0x3Eu) { kb_putchar('\x1E'); goto eoi; }
        /* Ctrl+L: clear terminal */
        if (ctrl_held && sc == 0x26u) { kb_putchar('\x0C'); goto eoi; }
        /* F2: rename (file manager) */
        if (!ctrl_held && !alt_held && !super_held && sc == 0x3Cu) { kb_putchar('\x1A'); goto eoi; }
        /* Ctrl+C */
        if (ctrl_held && sc == 0x2Eu) {
            int32_t tid = kb_get_foreground();
            if (tid >= 0) {
                vga_print("^C\n");
                /* Se il processo ha installato un handler SIGINT (segnale 2),
                 * consegnalo; altrimenti termina il task (comportamento di default). */
                if (lx_process_has_handler(task_cr3_of((uint32_t)tid), 2)) {
                    task_raise_signal((uint32_t)tid, 2);
                } else {
                    sched_kill_async((uint32_t)tid);
                    kb_set_foreground(-1);
                }
            }
        /* Ctrl+S → \x13 (save in editor) */
        } else if (ctrl_held && sc == 0x1Fu) {
            kb_putchar('\x13');
        /* Ctrl+X → \x18 (quit in editor) */
        } else if (ctrl_held && sc == 0x2Du) {
            kb_putchar('\x18');
        /* Ctrl+K → \x0B (kill line in editor) */
        } else if (ctrl_held && sc == 0x25u) {
            kb_putchar('\x0B');
        } else if (sc < 58) {
            /* Scegli le tabelle in base al layout attivo */
            const char *map, *map_sh, *map_ag, *map_ag_sh;
            if (kb_layout == KB_LAYOUT_IT) {
                map = sc_it; map_sh = sc_it_sh;
                map_ag = sc_it_ag; map_ag_sh = sc_it_ag_sh;
            } else {
                map = sc_us; map_sh = sc_us_sh;
                map_ag = sc_us_ag; map_ag_sh = sc_us_ag_sh;
            }
            char c = 0;
            if (altgr_held)
                c = shift_held ? map_ag_sh[sc] : map_ag[sc];
            if (!c)
                c = shift_held ? map_sh[sc] : map[sc];
            /* Fallback alla tabella US per scancodes non definiti nel layout
             * corrente.  QEMU emette sempre scancodes PS/2 US indipendente-
             * mente dalla tastiera host, quindi simboli come ':' '/' '?'
             * arrivano come posizioni US che nel layout IT valgono 0.        */
            if (!c && kb_layout != KB_LAYOUT_US)
                c = shift_held ? sc_us_sh[sc] : sc_us[sc];
            if (c) kb_putchar(c);
        }
    }
eoi:
    outb(PIC1_CMD, 0x20);
}

/* ── idt_init ─────────────────────────────────────────────────────────────── */
void idt_init(void) {
    /* Eccezioni CPU 0..31 — tutte instradate al dispatcher unico. */
    static void (*const exc_stub[32])(void) = {
        isr0,  isr1,  isr2,  isr3,  isr4,  isr5,  isr6,  isr7,
        isr8,  isr9,  isr10, isr11, isr12, isr13, isr14, isr15,
        isr16, isr17, isr18, isr19, isr20, isr21, isr22, isr23,
        isr24, isr25, isr26, isr27, isr28, isr29, isr30, isr31,
    };
    for (int i = 0; i < 32; i++)
        idt_set(i, exc_stub[i], IDT_INTERRUPT_GATE);

    idt_set(32,   irq0_handler,           IDT_INTERRUPT_GATE);
    idt_set(33,   irq1_handler,           IDT_INTERRUPT_GATE);
    idt_set(44,   irq12_handler,          IDT_INTERRUPT_GATE);  /* IRQ12 mouse */
    /* int 0x80: trap gate DPL=3.
     * 0xEF = P=1 DPL=3 type=0xF (trap gate).
     * Trap gate keeps IF=1 so keyboard and timer interrupts remain active
     * inside syscall handlers (needed for kb_getchar's hlt loop).        */
    idt_set(0x80, int80_handler,          0xEF);

    idtr_t idtr = {
        .limit = (uint16_t)(sizeof(idt) - 1),
        .base  = (uint64_t)idt,
    };
    idt_flush(&idtr);

    pic_remap();
    pit_init(100);  /* 100 Hz → 10ms per quantum */

    outb(PIC1_DATA, 0xFC);  /* unmask IRQ0 + IRQ1 */
    outb(PIC2_DATA, 0xFF);
    /* sti: moved to kernel.c, AFTER sched_init() */
}
