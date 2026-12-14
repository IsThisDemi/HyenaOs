/* user/syscall.h — syscall wrappers for HyenaOS ring-3 programs.
 *
 * int $0x80 ABI:
 *   rax = syscall number
 *   rdi = arg1, rsi = arg2, rdx = arg3
 *
 * IMPORTANT: int80_handler remaps the arguments into the SysV calling
 * convention for syscall_c_handler, which clobbers rdi, rsi, rdx, rcx.
 * All input register variables are marked "+r" (read-write) so GCC
 * knows they are modified by the syscall and reloads them correctly
 * before each subsequent int $0x80 call.
 */
#pragma once

static inline void sys_write(const char *buf, long len) {
    register long        _nr  __asm__("rax") = 1;
    register long        _fd  __asm__("rdi") = 0;
    register const char *_buf __asm__("rsi") = buf;
    register long        _len __asm__("rdx") = len;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_fd), "+r"(_buf), "+r"(_len)
        :: "memory", "rcx");
}

static inline long sys_read(char *buf, long len) {
    register long  _nr  __asm__("rax") = 3;
    register long  _fd  __asm__("rdi") = 0;
    register char *_buf __asm__("rsi") = buf;
    register long  _len __asm__("rdx") = len;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_fd), "+r"(_buf), "+r"(_len)
        :: "memory", "rcx");
    return _nr;
}

static inline void sys_sleep(long ticks) {
    register long _nr  __asm__("rax") = 4;
    register long _arg __asm__("rsi") = ticks;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_arg)
        :: "memory", "rcx", "rdi", "rdx");
}

static inline long sys_getpid(void) {
    register long _nr __asm__("rax") = 5;
    __asm__ volatile("int $0x80"
        : "+r"(_nr)
        :: "memory", "rcx", "rdi", "rsi", "rdx");
    return _nr;
}

/* Barriera di durabilità: forza la scrittura dei dati su disco (SYS_SYNC=23). */
static inline void sys_sync(void) {
    register long _nr __asm__("rax") = 23;
    __asm__ volatile("int $0x80"
        : "+r"(_nr)
        :: "memory", "rcx", "rdi", "rsi", "rdx");
}

/* Open flags (a2 to sys_open_flags) */
#define O_RDONLY  0
#define O_WRONLY  1
#define O_CREAT   0x40
#define O_TRUNC   0x200
#define O_APPEND  0x400

/* Whence values for sys_lseek */
#define SEEK_SET  0
#define SEEK_CUR  1
#define SEEK_END  2

/* Open a file read-only. Returns fd (>=1) on success, -1 on error. */
static inline int sys_open(const char *path) {
    register long        _nr    __asm__("rax") = 6;
    register const char *_path  __asm__("rdi") = path;
    register long        _flags __asm__("rsi") = 0;   /* O_RDONLY */
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_path), "+r"(_flags)
        :: "memory", "rcx", "rdx");
    return (int)_nr;
}

/* Open a file with explicit flags (O_RDONLY, O_WRONLY|O_CREAT, O_APPEND…). */
static inline int sys_open_flags(const char *path, long flags) {
    register long        _nr    __asm__("rax") = 6;
    register const char *_path  __asm__("rdi") = path;
    register long        _flags __asm__("rsi") = flags;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_path), "+r"(_flags)
        :: "memory", "rcx", "rdx");
    return (int)_nr;
}

/* Write len bytes from buf to open file descriptor fd (>0).
 * Returns bytes written, or -1 on error. */
static inline long sys_write_fd(int fd, const char *buf, long len) {
    register long        _nr  __asm__("rax") = 1;
    register long        _fd  __asm__("rdi") = fd;
    register const char *_buf __asm__("rsi") = buf;
    register long        _len __asm__("rdx") = len;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_fd), "+r"(_buf), "+r"(_len)
        :: "memory", "rcx");
    return _nr;
}

/* Seek within an open file. whence: SEEK_SET=0, SEEK_CUR=1, SEEK_END=2.
 * Returns new position, or -1 on error. */
static inline long sys_lseek(int fd, long offset, int whence) {
    register long _nr     __asm__("rax") = 13;
    register long _fd     __asm__("rdi") = fd;
    register long _offset __asm__("rsi") = offset;
    register long _whence __asm__("rdx") = whence;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_fd), "+r"(_offset), "+r"(_whence)
        :: "memory", "rcx");
    return _nr;
}

/* Close an open file descriptor. */
static inline void sys_close(int fd) {
    register long _nr __asm__("rax") = 7;
    register long _fd __asm__("rdi") = fd;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_fd)
        :: "memory", "rcx", "rsi", "rdx");
}

/* Read from fd (0=keyboard, >0=file). Returns bytes read, 0 on EOF. */
static inline long sys_read_fd(int fd, char *buf, long len) {
    register long  _nr  __asm__("rax") = 3;
    register long  _fd  __asm__("rdi") = fd;
    register char *_buf __asm__("rsi") = buf;
    register long  _len __asm__("rdx") = len;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_fd), "+r"(_buf), "+r"(_len)
        :: "memory", "rcx");
    return _nr;
}

/* Enumerate files: copy idx-th filename into buf (buflen bytes incl. '\0').
 * Returns name length on success, 0 when no more entries.
 * Iterates initrd first, then ramfs. */
static inline long sys_readdir(long idx, char *buf, long buflen) {
    register long  _nr  __asm__("rax") = 9;
    register long  _idx __asm__("rdi") = idx;
    register char *_buf __asm__("rsi") = buf;
    register long  _len __asm__("rdx") = buflen;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_idx), "+r"(_buf), "+r"(_len)
        :: "memory", "rcx");
    return _nr;
}

/* Get file size.  Writes size (uint64_t) to *size_out.
 * Returns 0 on success, -1 if not found. */
static inline long sys_stat(const char *path, unsigned long *size_out) {
    register long        _nr      __asm__("rax") = 10;
    register const char *_path    __asm__("rdi") = path;
    register unsigned long *_size __asm__("rsi") = size_out;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_path), "+r"(_size)
        :: "memory", "rcx", "rdx");
    return _nr;
}

/* Create or overwrite a ramfs file.  Returns bytes written, or -1 on error. */
static inline long sys_write_file(const char *path, const char *buf, long len) {
    register long        _nr   __asm__("rax") = 8;
    register const char *_path __asm__("rdi") = path;
    register const char *_buf  __asm__("rsi") = buf;
    register long        _len  __asm__("rdx") = len;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_path), "+r"(_buf), "+r"(_len)
        :: "memory", "rcx");
    return _nr;
}

/* Allocate n bytes of user heap. Returns pointer to allocated region,
 * or (long)-1 on OOM.  brk(0) returns the current heap break. */
static inline long sys_brk(long n) {
    register long _nr __asm__("rax") = 12;
    register long _n  __asm__("rdi") = n;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_n)
        :: "memory", "rcx", "rsi", "rdx");
    return _nr;
}

/* Remove a ramfs file by name. Returns 0 on success, -1 if not found. */
static inline long sys_remove(const char *path) {
    register long        _nr   __asm__("rax") = 11;
    register const char *_path __asm__("rdi") = path;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_path)
        :: "memory", "rcx", "rsi", "rdx");
    return _nr;
}

/* Change current working directory. Returns 0 on success, -1 on error. */
static inline long sys_chdir(const char *path) {
    register long        _nr   __asm__("rax") = 15;
    register const char *_path __asm__("rdi") = path;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_path)
        :: "memory", "rcx", "rsi", "rdx");
    return _nr;
}

/* Copy CWD into buf (len bytes incl. NUL). Returns 0 on success. */
static inline long sys_getcwd(char *buf, long len) {
    register long  _nr  __asm__("rax") = 16;
    register char *_buf __asm__("rdi") = buf;
    register long  _len __asm__("rsi") = len;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_buf), "+r"(_len)
        :: "memory", "rcx", "rdx");
    return _nr;
}

/* Create a directory (FAT32: /mnt/...). Returns 0 on success, -1 on error. */
static inline long sys_mkdir(const char *path) {
    register long        _nr   __asm__("rax") = 14;
    register const char *_path __asm__("rdi") = path;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_path)
        :: "memory", "rcx", "rsi", "rdx");
    return _nr;
}

/* Enumerate a FAT32 directory by index.  buf must be >= 263 bytes.
 * Directory entries are returned with a trailing '/' appended.
 * Returns 1 if an entry was found (name in buf), 0 at end, -1 on error.
 * Iterate with idx = 0, 1, 2, ... until return value is 0.              */
static inline long sys_getdents(const char *path, long idx, char *buf) {
    register long        _nr   __asm__("rax") = 17;
    register const char *_path __asm__("rdi") = path;
    register long        _idx  __asm__("rsi") = idx;
    register char       *_buf  __asm__("rdx") = buf;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_path), "+r"(_idx), "+r"(_buf)
        :: "memory", "rcx");
    return _nr;
}

/* ── Clipboard ───────────────────────────────────────────────────────────── */
static inline long sys_clip_set(const char *buf, long len) {
    register long        _nr  __asm__("rax") = 19;
    register const char *_buf __asm__("rdi") = buf;
    register long        _len __asm__("rsi") = len;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_buf), "+r"(_len)
        :: "memory", "rdx", "rcx");
    return _nr;
}

static inline long sys_clip_get(char *buf, long maxlen) {
    register long  _nr     __asm__("rax") = 20;
    register char *_buf    __asm__("rdi") = buf;
    register long  _maxlen __asm__("rsi") = maxlen;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_buf), "+r"(_maxlen)
        :: "memory", "rdx", "rcx");
    return _nr;
}

static inline long sys_waitpid(long id) {
    register long _nr __asm__("rax") = 18;
    register long _id __asm__("rdi") = id;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_id)
        :: "memory", "rsi", "rdx", "rcx");
    return _nr;
}

/* ── fork / exec ─────────────────────────────────────────────────────────── */

/* fork() — clona il processo corrente.
 * Ritorna il task-id del figlio al padre, 0 al figlio, -1 su errore. */
static inline long sys_fork(void) {
    register long _nr __asm__("rax") = 21;
    __asm__ volatile("int $0x80"
        : "+r"(_nr)
        :: "memory", "rcx", "rdi", "rsi", "rdx");
    return _nr;
}

/* exec(path) — sostituisce l'immagine corrente con il binario ELF a path.
 * Non ritorna in caso di successo; ritorna -1 su errore. */
static inline long sys_exec(const char *path) {
    register long        _nr   __asm__("rax") = 22;
    register const char *_path __asm__("rdi") = path;
    __asm__ volatile("int $0x80"
        : "+r"(_nr), "+r"(_path)
        :: "memory", "rcx", "rsi", "rdx");
    return _nr;
}

static inline void __attribute__((noreturn)) sys_exit(void) {
    register long _nr __asm__("rax") = 2;
    register long _a1 __asm__("rdi") = 0;   /* exit code 0 = success */
    __asm__ volatile("int $0x80" :: "r"(_nr), "r"(_a1));
    __builtin_unreachable();
}

static inline void __attribute__((noreturn)) sys_exit_code(long code) {
    register long _nr __asm__("rax") = 2;
    register long _a1 __asm__("rdi") = code;
    __asm__ volatile("int $0x80" :: "r"(_nr), "r"(_a1));
    __builtin_unreachable();
}
