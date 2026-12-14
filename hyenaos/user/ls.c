/* user/ls.c — list directory contents.
 * Usage: ls [path]
 *   No argument → lists current working directory (typically /mnt).
 *   /mnt or /mnt/subdir → FAT32 directory listing via SYS_GETDENTS.
 *   Other paths → initrd/ramfs listing via SYS_READDIR.
 */
#include "syscall.h"
#include "ulib.h"

static void list_fat32(const char *path) {
    uprintf("  %8s  %s\n", "size", "name");
    uprintf("  %8s  %s\n", "--------", "----");

    char name[264];
    long idx = 0, total_files = 0;
    unsigned long total_bytes = 0;

    for (;;) {
        long r = sys_getdents(path, idx, name);
        if (r < 0) { uputs("ls: not a directory\n"); return; }
        if (r == 0) break;

        /* Detect directory (trailing '/') */
        int nlen = 0;
        while (name[nlen]) nlen++;
        int is_dir = (nlen > 0 && name[nlen - 1] == '/');

        unsigned long sz = 0;
        if (!is_dir) {
            /* Build full path for stat */
            char full[272]; int pi = 0;
            for (int i = 0; path[i] && pi < 267; i++) full[pi++] = path[i];
            if (pi > 0 && full[pi - 1] != '/') full[pi++] = '/';
            for (int i = 0; name[i] && pi < 271; i++) full[pi++] = name[i];
            full[pi] = '\0';
            sys_stat(full, &sz);
        }

        uprintf("  %8lu  %s\n", sz, name);
        total_files++; total_bytes += sz;
        idx++;
    }

    uprintf("  %8s\n", "--------");
    uprintf("  %ld entr%s, %lu bytes\n",
            total_files, total_files == 1 ? "y" : "ies", total_bytes);
}

static void list_ramfs(void) {
    uprintf("  %8s  %s\n", "size", "name");
    uprintf("  %8s  %s\n", "--------", "----");

    char name[64];
    long total_files = 0;
    unsigned long total_bytes = 0;

    for (long idx = 0; ; idx++) {
        long nlen = sys_readdir(idx, name, 64);
        if (nlen <= 0) break;
        unsigned long sz = 0;
        sys_stat(name, &sz);
        uprintf("  %8lu  %s\n", sz, name);
        total_files++; total_bytes += sz;
    }

    uprintf("  %8s\n", "--------");
    uprintf("  %ld file(s), %lu bytes total\n", total_files, total_bytes);
}

void _start(long argc, const char **argv) {
    /* Resolve path: default to CWD */
    char cwd[128];
    sys_getcwd(cwd, (long)sizeof cwd);

    const char *path;
    if (argc > 1) {
        if (argv[1][0] == '.' && argv[1][1] == '\0') path = cwd;
        else path = argv[1];
    } else {
        path = cwd;
    }

    /* Determine if the target is under /mnt */
    int is_mnt = (path[0] == '/' && path[1] == 'm' && path[2] == 'n' &&
                  path[3] == 't' && (path[4] == '\0' || path[4] == '/'));

    if (is_mnt) list_fat32(path);
    else        list_ramfs();

    sys_exit();
}
