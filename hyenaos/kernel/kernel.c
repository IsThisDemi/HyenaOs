#include "../include/vga.h"
#include "../include/serial.h"
#include "../include/gdt.h"
#include "../include/idt.h"
#include "../include/pmm.h"
#include "../include/vmm.h"
#include "../include/vfs.h"
#include "../include/sched.h"
#include "../include/shell.h"
#include "../include/multiboot2.h"
#include "../include/fb.h"
#include "../include/wm.h"
#include "../include/mouse.h"
#include "../include/net.h"
#include "../include/ata.h"
#include "../include/fat32.h"
#include "../include/ext2.h"
#include "../include/vfs2.h"
#include "../include/usb.h"
#include "../include/audio.h"
#include "../include/virtgpu.h"
#include "../include/io.h"
#include "../include/linux_compat.h"
#include "../include/pe_loader.h"
#include "../include/config.h"
#include "../include/auth.h"

extern char kernel_phys_start[];
extern char kernel_phys_end[];

/* ── Cerca il tag framebuffer nel MBI ─────────────────────────────────── */
static mb2_framebuffer_tag_t *find_fb_tag(void *mbi) {
    uint8_t *p   = (uint8_t *)mbi + 8;
    uint8_t *end = (uint8_t *)mbi + ((mb2_info_t *)mbi)->total_size;
    while (p < end) {
        mb2_tag_t *tag = (mb2_tag_t *)p;
        if (tag->type == MB2_TAG_END)       break;
        if (tag->type == MB2_TAG_FRAMEBUFFER)
            return (mb2_framebuffer_tag_t *)tag;
        p += (tag->size + 7) & ~7u;
    }
    return (void *)0;
}

/* ── kmain ────────────────────────────────────────────────────────────── */
void kmain(void *mbi) {
    serial_init();
    gdt_init();
    idt_init();
    pmm_init(mbi);
    /* Estende il direct map kernel a TUTTA la RAM rilevata (oltre il bootstrap
     * di 1 GB di boot.asm), così il kernel può usare la memoria della macchina
     * qualunque sia (8, 16, 32 GB…), non un tetto fisso.  Vedi vmm.c.          */
    vmm_extend_identity_map(pmm_max_phys());
    linux_compat_init();   /* set up MSR_LSTAR for Linux syscall ABI */
    pe_compat_init();      /* register Win32 stubs (no-op, IAT-based) */
    vfs_init(mbi);

    /* ── GUI: prova prima virtio GPU, poi VBE come fallback ───────────── */
    int gui_ok = virtgpu_init();   /* tenta virtio-gpu PCI */

    if (!gui_ok) {
        /* Fallback VBE: leggi tag framebuffer da Multiboot2 */
        mb2_framebuffer_tag_t *fb_tag = find_fb_tag(mbi);
        uint8_t fbbpp = fb_tag ? fb_tag->framebuffer_bpp : 0;
        if (fb_tag && fb_tag->framebuffer_type == 1 &&
            (fbbpp == 16 || fbbpp == 24 || fbbpp == 32)) {
            fb_init(fb_tag->framebuffer_addr,
                    fb_tag->framebuffer_width,
                    fb_tag->framebuffer_height,
                    fb_tag->framebuffer_pitch,
                    fb_tag->framebuffer_bpp,
                    fb_tag->red_field_position,   fb_tag->red_mask_size,
                    fb_tag->green_field_position, fb_tag->green_mask_size,
                    fb_tag->blue_field_position,  fb_tag->blue_mask_size);
        }
    }

    if (fb_ready()) {
        wm_init();
        vga_set_gui_cb(wm_terminal_putchar);
        mouse_init();
    }

    /* ── Boot splash ──────────────────────────────────────────────────── */
    vga_clear();
    vga_print("Welcome to HyenaOS\n");

    uint64_t free_mb  = pmm_get_free()  * PMM_FRAME_SIZE / (1024*1024);
    uint64_t total_mb = pmm_get_total() * PMM_FRAME_SIZE / (1024*1024);
    vga_print("GDT | IDT | PMM  RAM: ");
    vga_print_dec64(free_mb);
    vga_print(" / ");
    vga_print_dec64(total_mb);
    vga_print(" MB");
    if (fb_ready()) {
        vga_print("  |  FB: ");
        vga_print_dec64(fb_width());
        vga_print("x");
        vga_print_dec64(fb_height());
        vga_print(virtgpu_ready() ? " px [virtio-gpu]" : " px [VBE]");
    }
    vga_print("\n");

    vga_print("VFS: [");
    vfs_ls(vga_print);
    vga_print("]\n");

    /* Disk, networking, USB, audio */
    ata_init();
    fat32_init();
    /* VFS: monta FAT32 su /mnt (volume dati persistente). */
    if (fat32_ready()) vfs2_mount("/mnt", VFS_FAT32);
    /* Volume ext2 sul disco slave (drive 1): filesystem con permessi Unix. */
    if (ata_init_slave() && ext2_mount()) {
        vfs2_mount("/data", VFS_EXT2);   /* montato su /data                    */
        vga_print("ext2: volume montato su /data (");
        vga_print_dec64(ext2_blocks_count() * (ext2_block_size() / 1024));
        vga_print(" KB, block ");
        vga_print_dec64(ext2_block_size());
        vga_print(")\n");
    }
    /* Volume dati persistente: /mnt è auto-montato qui (fat32_init imposta lo
     * stato letto da tutte le operazioni FS).  Riporta lo stato nel boot log. */
    if (fat32_ready()) {
        vga_print("Data disk: /mnt mounted  ");
        vga_print_dec64(fat32_free_kb());
        vga_print(" / ");
        vga_print_dec64(fat32_total_kb());
        vga_print(" KB free\n");
        fs_layout_init();   /* crea /mnt/{system,home,bin} al primo avvio */
        config_load();      /* carica e applica le impostazioni persistenti */
        auth_init();        /* carica il database utenti (crea root al 1° avvio) */
    } else {
        vga_print("Data disk: none (stato NON persistente)\n");
    }
    wm_try_wallpaper();  /* M93: carica wallpaper.bmp dalla root FAT32 */
    net_init();
    usb_init();
    audio_init();

    /* Scheduler + shell */
    sched_init();
    uint32_t shell_id = task_create(shell_task);

    vga_print("Scheduler ON | shell ready\n");
    vga_print("---\n");

    __asm__ volatile("sti");
    net_up();   /* DHCP 4-way — acquisisce IP, gateway, DNS (≤1 s) */

    /* Idle loop:
     * • hlt svegliato da ogni IRQ (PIT 100 Hz, mouse, tastiera, …)
     * • USB poll ogni ~100 ms
     * • wm_cursor_tick ogni ~250 ms (4 Hz)
     * • fb_flush_pending → unico blit VRAM per iterazione
     * • virtgpu_flush_pending → push mem → display (solo virtio GPU) */
    uint32_t blink_cnt = 0;
    uint32_t usb_cnt   = 0;
    for (;;) {
        __asm__ volatile("hlt");

        /* ── init: reap dei task morti + supervisione della shell ────────── */
        sched_reap();                       /* libera risorse dei task ZOMBIE */
        if (!sched_alive(shell_id)) {        /* shell crashata/uscita → riavvia */
            vga_print("\n[init] shell terminata — riavvio\n");
            shell_id = task_create(shell_task);
        }

        usb_cnt++;
        if (usb_cnt >= 10) { usb_cnt = 0; usb_kbd_poll(); }
        if (fb_ready()) {
            blink_cnt++;
            if (blink_cnt >= 25) {
                blink_cnt = 0;
                wm_cursor_tick();
            }
            /* Flush dirty rects al PMM framebuffer; se c'erano regioni sporche
             * e il driver virtio è attivo, spinge subito PMM → display GPU.
             * Questo elimina il ritardo di 250 ms che causava lo schermo a scatti. */
            if (fb_user_mapped()) {
                /* Un programma disegna direttamente su /dev/fb0 (g_fb).  Se
                 * gestisce il present da sé (ioctl FBIO_PRESENT, regione dirty)
                 * l'idle loop non fa nulla; altrimenti fa da fallback col
                 * full-screen flush rate-limitato. */
                if (!fb_app_present()) {
                    static uint32_t last_present = 0;
                    if ((uint32_t)(timer_ticks - last_present) >= 1) {
                        last_present = timer_ticks;
                        virtgpu_flush_pending();
                    }
                }
            } else {
                /* Desktop: presenta al host SOLO la regione sporca (non tutto
                 * lo schermo) → aggiornamenti piccoli (cursore, testo, una
                 * finestra) costano pochissimo anche sotto emulazione. */
                uint32_t r[4];
                if (fb_flush_pending_rect(r))
                    virtgpu_flush_rect(r[0], r[1], r[2], r[3]);
            }
        }
    }
}
