/* hello.c — proof-of-life ARM64: scrive sulla UART PL011 di QEMU virt.
 * PL011 @ 0x09000000; scrivere un byte sul Data Register (offset 0) lo emette.
 * Legge anche gli ID register della CPU per dimostrare che giriamo su ARM64. */
#include <stdint.h>
#include "arm64.h"
#include "bootinfo.h"
#include "platform.h"

#define UART0_DR   UART0_DR_REG
#define UART_FR_TXFF (1u << 5)                          /* TX FIFO full */

static void uart_putc(char c) {
    /* Niente polling del Flag Register: la read MMIO su FR fa scattare
     * un'assertion in QEMU/HVF (sindrome non valida).  La TX FIFO di QEMU non
     * si riempie mai in pratica, quindi scriviamo direttamente il DR. */
    klog_putc((uint32_t)(unsigned char)c);
}
static void uart_puts(const char *s) {
    while (*s) { if (*s == '\n') uart_putc('\r'); uart_putc(*s++); }
}
static void uart_hex(uint64_t v) {
    uart_puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        int d = (int)((v >> i) & 0xf);
        uart_putc((char)(d < 10 ? '0' + d : 'a' + d - 10));
    }
}

/* Legge un registro di sistema: livello di eccezione corrente (CurrentEL[3:2]). */
static uint64_t read_currentel(void) {
    uint64_t v; __asm__ volatile("mrs %0, CurrentEL" : "=r"(v));
    return v >> 2;
}
static uint64_t read_midr(void) {
    uint64_t v; __asm__ volatile("mrs %0, midr_el1" : "=r"(v));
    return v;
}

/* Task di test per M-ARM.4: ognuno stampa la sua lettera e "lavora" (delay),
 * venendo preemptato dal timer → l'output alternato prova il multitasking. */
static void busy(volatile uint64_t n) { while (n--) __asm__ volatile("nop"); }
__attribute__((unused)) static void task_a(void) { for (;;) { uart_putc('A'); busy(8000000); } }
__attribute__((unused)) static void task_b(void) { for (;;) { uart_putc('B'); busy(8000000); } }
__attribute__((unused)) static void task_c(void) { for (;;) { uart_putc('C'); busy(8000000); } }

/* Callback per elencare una directory ext2 (M-ARM.9). */
static void fs_ls_cb(const char *name, unsigned short mode, unsigned short uid,
                     unsigned short gid, unsigned size) {
    (void)mode; (void)uid; (void)gid; (void)size;
    uart_puts("  "); uart_puts(name); uart_puts("\n");
}
static void fat_ls_cb(const char *name, unsigned size, int is_dir) {
    (void)size; uart_puts("  "); uart_puts(name); uart_puts(is_dir ? "/\n" : "\n");
}
static void uart_dec(unsigned v) {
    char b[12]; int i = 0;
    if (!v) { uart_putc('0'); return; }
    while (v) { b[i++] = (char)('0' + v % 10); v /= 10; }
    while (i) uart_putc(b[--i]);
}
static void uart_ip(unsigned ip) {   /* ip4_t in network order → a.b.c.d */
    uart_dec((ip >> 24) & 0xff); uart_putc('.'); uart_dec((ip >> 16) & 0xff); uart_putc('.');
    uart_dec((ip >> 8) & 0xff); uart_putc('.'); uart_dec(ip & 0xff);
}

void arm64_main(uint64_t dtb_pa, uint64_t bootinfo_pa) {
    /* the UEFI loader puts its record in the 2 MB below the kernel; QEMU
     * -kernel leaves x1 undefined */
    if (bootinfo_pa < kernel_pa() - 0x200000ull || bootinfo_pa >= kernel_pa() - 64) bootinfo_pa = 0;
    uart_puts("\n==============================================\n");
    uart_puts("  HyenaOS ARM64 — kernel in the upper half\n");
    uart_puts("==============================================\n");
    uart_puts("Kernel at physical "); uart_hex(kernel_pa()); uart_puts("\n");
    uart_puts("Exception level: EL"); uart_putc((char)('0' + (int)read_currentel()));
    uart_puts("   MIDR_EL1: "); uart_hex(read_midr()); uart_puts("\n");

    /* Memory: RAM size from the device tree (QEMU passes it in x0 or puts it at
     * the start of RAM), then the frame allocator and the kernel heap. */
    extern int  fdt_memory(uint64_t, uint64_t *, uint64_t *);
    extern void pmm_init(uint64_t, uint64_t);
    extern void heap_init(uint64_t);
    extern uint64_t pmm_get_free(void);
    const hyena_bootinfo_t *bi = bootinfo_pa ? (const hyena_bootinfo_t *)P2V(bootinfo_pa) : 0;
    int biv = bootinfo_version(bi);
    /* the machine: GIC, timer, serial port, PCIe (platform.c) */
    platform_init(dtb_pa, biv >= 3 ? bi->rsdp : 0);
    uint64_t ram_base = kernel_pa() - 0x200000ull, ram_size = 0;
    uint64_t reach = kernel_pa() - 0x40200000ull;     /* the lowest RAM the linear map reaches */
    if (biv >= 3 && bi->nmem) {                       /* the UEFI memory map: holes stay reserved */
        uint64_t lo = ~0ull, hi = 0;
        for (uint32_t i = 0; i < bi->nmem; i++) {
            uint64_t b = bi->mem[i].base, e = b + bi->mem[i].size;
            if (e <= reach) continue;
            if (b < reach) b = reach;
            if (b < lo) lo = b;
            if (e > hi) hi = e;
            mmu_map_ram(b, e - b);
        }
        ram_base = lo; ram_size = hi - lo;
    } else if (!(dtb_pa && fdt_memory(dtb_pa, &ram_base, &ram_size)) &&
        !(g_pv_off == KOFF && fdt_memory(0x40000000ull, &ram_base, &ram_size))) {
        uart_puts("no device tree: assuming 2 GB of RAM\n");
        ram_base = kernel_pa() - 0x200000ull; ram_size = 2ull << 30;
    } else mmu_map_ram(ram_base, ram_size);
    pmm_init(ram_base, ram_size);
    if (biv >= 3 && bi->nmem) {
        extern void pmm_reserve(uint64_t pa, uint64_t len);
        uint64_t at = ram_base;                       /* what the map does not list as usable */
        for (uint32_t i = 0; i < bi->nmem; i++) {
            if (bi->mem[i].base > at) pmm_reserve(at, bi->mem[i].base - at);
            if (bi->mem[i].base + bi->mem[i].size > at) at = bi->mem[i].base + bi->mem[i].size;
        }
    }
    uint64_t heap = ram_size / 4; if (heap > (512ull << 20)) heap = 512ull << 20;
    heap_init(heap);
    { extern void random_init(uint64_t); random_init(dtb_pa); }   /* before anything wants randomness */
    uart_puts("RAM: "); uart_dec((unsigned)(ram_size >> 20)); uart_puts(" MB, heap ");
    uart_dec((unsigned)(heap >> 20)); uart_puts(" MB, free frames ");
    uart_dec((unsigned)pmm_get_free()); uart_puts("\n");

    /* M-ARM.3: eccezioni (VBAR_EL1) + GIC + generic timer → tick. */
    uart_puts("--- installo vettori + GIC + timer virtuale (100 Hz) ---\n");
    extern void arm64_traps_init(void);
    extern void arm64_timer_init(unsigned);
    extern void arm64_irq_enable(void);
    extern volatile uint64_t g_ticks;
    arm64_traps_init();
    arm64_timer_init(100);
    arm64_irq_enable();
    uart_puts("IRQ abilitati; attendo 2 tick di conferma...\n");
    while (g_ticks < 2) __asm__ volatile("wfi");
    uart_puts("TIMER-OK.\n");

    /* M-ARM.4: multitasking preemptivo. Tre task che stampano A/B/C; il timer
     * li alterna (l'output misto prova il context switch). */
    /* M-ARM.6: virtio-blk — legge il settore 0 del disco. */
    uart_puts("--- M-ARM.6: virtio-blk (lettura settore 0) ---\n");
    extern int virtio_blk_init(void);
    extern int virtio_blk_read(unsigned long, void *);
    static unsigned char sec[512];
    extern void disk_init(uint64_t);
    extern int blk_count(void);
    extern void pci_init(void);
    virtio_blk_init();                                /* virtio disks (QEMU's board) */
    pci_init();                                       /* PCI Express: NVMe disks … */
    if (blk_count()) disk_init(bootinfo_pa);          /* GPT partitions, the root file system */
    if (virtio_blk_init() == 0 && virtio_blk_read(0, sec) == 0) {
        uart_puts("settore 0 (testo): \"");
        for (int i = 0; i < 40 && sec[i] >= 32 && sec[i] < 127; i++) uart_putc((char)sec[i]);
        uart_puts("\"\nBLK-OK\n");
    } else {
        uart_puts("BLK-FAIL\n");
    }

    /* M-ARM.9: monta il filesystem ext2 REALE (kernel/ext2.c ricompilato per
     * ARM64) sul virtio-blk — primo sottosistema C portato verso la parità x86. */
    uart_puts("--- M-ARM.9: ext2 (kernel/ext2.c) su virtio-blk ---\n");
    extern int ext2_mount(void);
    extern int ext2_ls(const char *, void (*)(const char *, unsigned short,
                       unsigned short, unsigned short, unsigned), unsigned, unsigned);
    if (ext2_mount()) {
        uart_puts("ext2 montato; contenuto di /:\n");
        ext2_ls("/", fs_ls_cb, 0, 0);
        extern int ext2_read(const char *, unsigned char *, unsigned *, unsigned, unsigned);
        static unsigned char fbuf[256]; unsigned flen = sizeof fbuf;
        if (ext2_read("/readme.txt", fbuf, &flen, 0, 0)) {
            uart_puts("readme.txt: \"");
            for (unsigned i = 0; i < flen && i < 120; i++) {
                char c = (char)fbuf[i];
                if (c == '\n') uart_puts(" ");
                else if (c >= 32 && c < 127) uart_putc(c);
            }
            uart_puts("\"\n");
        }
        uart_puts("FS-OK\n");
    } else uart_puts("FS-FAIL (disco non ext2)\n");

    /* M-ARM.10: fat32 REALE (kernel/fat32.c ricompilato) sullo stesso virtio-blk. */
    uart_puts("--- M-ARM.10: fat32 (kernel/fat32.c) su virtio-blk ---\n");
    extern int fat32_init(void);
    extern int fat32_ls(const char *, void (*)(const char *, unsigned, int));
    if (fat32_init()) {
        uart_puts("fat32 montato; contenuto di /:\n");
        fat32_ls("/", fat_ls_cb);
        uart_puts("FAT-OK\n");
    } else uart_puts("FAT: disco non FAT32 (ok)\n");

    /* M-ARM.11: stack TCP/IP REALE (kernel/net.c ricompilato) su virtio-net.
     * net_init→NIC virtio, net_up→DHCP, poi risoluzione DNS: prova l'intero
     * stack (ARP+IP+UDP+DHCP+DNS) portato sul core ARM. */
    uart_puts("--- M-ARM.11: stack TCP/IP (kernel/net.c) su virtio-net ---\n");
    extern void net_init(void);
    extern int  net_up(void);
    extern int  net_dns_resolve(const char *, unsigned *);
    extern unsigned g_net_ip, g_net_dns;
    net_init();
    if (net_up()) {
        uart_puts("DHCP ok! IP="); uart_ip(g_net_ip);
        uart_puts("  DNS="); uart_ip(g_net_dns); uart_puts("\n");
        unsigned rip = 0;
        if (net_dns_resolve("example.com", &rip)) {
            uart_puts("DNS example.com = "); uart_ip(rip); uart_puts("\n");
        } else uart_puts("(DNS non risolto)\n");
        uart_puts("NET-OK\n");
    } else uart_puts("NET-FAIL (DHCP)\n");

    /* M-ARM.8 virtio-gpu + M-ARM.12: le primitive di disegno di kernel/fb.c
     * (testo anti-aliased, forme) girano su ARM disegnando nel backbuffer, che
     * il flush spinge sul framebuffer virtio-gpu → schermo. */
    /* ── Desktop ───────────────────────────────────────────────────────── */
    uart_puts("--- desktop: virtio-gpu + window server ---\n");
    extern int virtio_gpu_init(void);
    extern int virtio_gpu_present(void);
    extern unsigned int *virtio_gpu_fb(void);
    extern void fb_init(unsigned long, unsigned, unsigned, unsigned, unsigned char,
                        unsigned char, unsigned char, unsigned char, unsigned char,
                        unsigned char, unsigned char);
    /* the screen: a virtio GPU, else the framebuffer the UEFI firmware set up
     * (boot information v2, boot/efi/hyenaboot.c) — any UEFI machine has one */
    int screen = 0;
    if (virtio_gpu_init() == 0 && virtio_gpu_present() == 0) {
        fb_init((unsigned long)virtio_gpu_fb(), 1920, 1080, 7680, 32, 0,0,0,0,0,0);
        screen = 1;
    } else if (biv >= 2 && bi->fb_format && bi->fb_base) {
        uart_puts("display: the firmware's framebuffer, "); uart_dec(bi->fb_width); uart_putc('x'); uart_dec(bi->fb_height);
        uart_puts(bi->fb_format == 1 ? " BGRX\n" : " RGBX\n");
        unsigned long fb = (unsigned long)kmap_framebuffer(bi->fb_base, bi->fb_size ? bi->fb_size : (uint64_t)bi->fb_stride * 4 * bi->fb_height);
        if (fb) {
            if (bi->fb_format == 1) fb_init(fb, bi->fb_width, bi->fb_height, bi->fb_stride * 4, 32, 16, 8, 8, 8, 0, 8);
            else                    fb_init(fb, bi->fb_width, bi->fb_height, bi->fb_stride * 4, 32, 0, 8, 8, 8, 16, 8);
            screen = 1;
        }
    }
    if (screen) {
        uart_puts("GPU-OK FB-OK\n");

        /* Wall clock: a PL031 RTC (QEMU virt @ 0x0901_0000, seconds since the
         * epoch; the VM is started with -rtc base=localtime), else the time the
         * UEFI firmware gave the boot loader (boot information v4). */
        extern volatile unsigned long g_wall_time;
        extern volatile unsigned g_wall_tick, timer_ticks;
        uint32_t rtc = 0;
        if (g_plat.rtc) { volatile uint8_t *r = kmap_device(g_plat.rtc, 0x1000); if (r) rtc = mmio_r32(r); }
        if (rtc < 1600000000u && biv >= 4 && bi->unix_time > 1600000000ull) rtc = (uint32_t)bi->unix_time;
        g_wall_time = rtc > 1600000000u ? (unsigned long)rtc : 1783512000UL;
        g_wall_tick = timer_ticks;

        extern int  vfs2_mount(const char *, int);
        extern void wm_init(void);
        extern void wm_try_wallpaper(void);
        extern void wm_terminal_putchar(char);
        extern void vga_set_gui_cb(void (*)(char));
        vfs2_mount("/", 2 /* VFS_EXT2: system disk = root filesystem */);
        vfs2_mount("/data", 2 /* legacy alias used by the kernel shell */);
        wm_init();                                 /* window server state + terminal  */
        vga_set_gui_cb(wm_terminal_putchar);       /* kernel console → Terminal window */

        extern void shell_task(void);
        extern void netd_task(void);
        extern int  task_create_named(void (*)(void), const char *);
        extern void arm64_sched_start(void);
        extern int  virtio_input_init(void);
        virtio_input_init();                       /* keyboard + tablet via IRQ (GIC SPI) */
        wm_try_wallpaper();                        /* artwork + starts the compositor task */
        task_create_named(shell_task, "shell");
        task_create_named(netd_task, "netd");      /* feeds the TCP/IP stack */
        extern void serial_console_start(void);
        serial_console_start();                    /* a login shell on the UART */
        uart_puts("WM-OK — scheduler start\n");
        arm64_sched_start();                       /* never returns */
    } else uart_puts("GPU-FAIL\n");

    uart_puts("No GPU: no desktop.\n");
    for (;;) __asm__ volatile("wfe");
}

/* Network receive task: without it frames are only processed while some
 * program sits in a blocking socket read, and poll()/epoll() on sockets
 * would never see data arrive. */
void netd_task(void) {
    extern void net_poll(void);
    extern void task_sleep_ticks(uint64_t);
    extern void sched_reap(void);
    for (;;) { net_poll(); sched_reap(); task_sleep_ticks(1); }
}
