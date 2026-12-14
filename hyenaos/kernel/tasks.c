#include "../include/tasks.h"
#include "../include/vga.h"
#include "../include/sched.h"
#include "../include/syscall.h"
#include <stdint.h>

/* ── Ring-0 background task ───────────────────────────────────────────────
 * Prints "[r0]" in cyan every ~3 seconds, then yields via hlt.           */
void builtin_r0_task(void) {
    uint32_t last = 0;
    for (;;) {
        if (timer_ticks - last >= 300) {
            uint8_t saved = vga_get_color();
            vga_set_color(VGA_COLOR_CYAN_ON_BLACK);
            vga_print("[r0]");
            vga_set_color(saved);
            last = timer_ticks;
        }
        __asm__ volatile("hlt");
    }
}

/* ── Ring-3 background task ───────────────────────────────────────────────
 * Uses int 0x80 SYS_WRITE to print "[r3]" every ~3 seconds.
 * Uses the "+" read-write constraint fix so GCC reloads registers each
 * iteration (see M7 bugfix notes).                                        */
static const char r3_msg[] = "[r3]";

void builtin_r3_task(void) {
    uint32_t last = 0;
    for (;;) {
        /* Busy-wait approximation: check ticks via SYS_UPTIME would require
         * a new syscall; instead spin until timer_ticks changes 300 times.
         * Since this is ring-3, we read timer_ticks via the identity map.  */
        volatile uint32_t *ticks = (volatile uint32_t *)&timer_ticks;
        if (*ticks - last >= 300) {
            uint64_t _nr  = SYS_WRITE;
            uint64_t _fd  = 0;
            uint64_t _buf = (uint64_t)r3_msg;
            uint64_t _len = 4;
            __asm__ volatile("int $0x80"
                : "+a"(_nr), "+D"(_fd), "+S"(_buf), "+d"(_len)
                :
                : "memory", "rcx", "r8", "r9", "r10", "r11");
            last = *ticks;
        }
        /* yield: tight spin wastes CPU; a tiny delay is enough */
        for (volatile int i = 0; i < 50000; i++);
    }
}
