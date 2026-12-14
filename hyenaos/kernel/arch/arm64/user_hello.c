/* user_hello.c — primo programma USERSPACE (gira a EL0).
 * Freestanding, nessuna libc: fa le syscall direttamente con `svc #0`,
 * usando i numeri della ABI Linux aarch64 (write=64, exit=93) così in futuro
 * gireranno i veri binari musl statici senza cambiare il kernel. */

static long sys(long n, long a0, long a1, long a2) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2)
                     : "memory");
    return x0;
}

static unsigned slen(const char *s) { unsigned n = 0; while (s[n]) n++; return n; }

void _start(void) {
    const char *msg = "Ciao dallo USERSPACE (EL0)! Questa e' una syscall svc.\n";
    sys(64, 1, (long)msg, slen(msg));   /* write(1, msg, len) */
    const char *m2 = "Il programma utente ora chiama exit().\n";
    sys(64, 1, (long)m2, slen(m2));
    sys(93, 7, 0, 0);                   /* exit(7) */
    for (;;) { }                        /* non deve mai arrivare qui */
}
