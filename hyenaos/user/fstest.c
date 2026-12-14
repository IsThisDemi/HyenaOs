/* user/fstest.c — M72–M76 syscall test: FAT32 I/O + usnprintf/ufprintf/mkdir/chdir/large write/getdents */
#include "syscall.h"
#include "ulib.h"

#define PASS "[ OK ] "
#define FAIL "[FAIL] "

static void check(const char *name, int ok) {
    if (ok) { uputs(PASS); uputs(name); uputs("\n"); }
    else     { uputs(FAIL); uputs(name); uputs("\n"); }
}

void _start(long argc, const char **argv) {
    (void)argc; (void)argv;

    uputs("=== M72 fstest ===\n");

    /* ── Test 1: write a new file to FAT32 ─────────────────────────────── */
    {
        int fd = sys_open_flags("/mnt/fstest.txt", O_WRONLY | O_CREAT);
        check("open O_WRONLY|O_CREAT", fd > 0);
        if (fd > 0) {
            long n = sys_write_fd(fd, "Hello M72!\n", 11);
            check("write_fd 11 bytes", n == 11);
            sys_close(fd);
        }
    }

    /* ── Test 2: stat the written file ──────────────────────────────────── */
    {
        unsigned long sz = 0;
        long r = sys_stat("/mnt/fstest.txt", &sz);
        check("stat after write", r == 0);
        check("stat size == 11",  sz == 11);
    }

    /* ── Test 3: read back the file ─────────────────────────────────────── */
    {
        int fd = sys_open("/mnt/fstest.txt");
        check("open O_RDONLY", fd > 0);
        if (fd > 0) {
            char buf[32];
            long n = sys_read_fd(fd, buf, 31);
            buf[n > 0 ? n : 0] = '\0';
            check("read_fd 11 bytes", n == 11);
            /* verify content */
            int ok = (n == 11 &&
                      buf[0]=='H' && buf[1]=='e' && buf[2]=='l' &&
                      buf[5]==' ' && buf[6]=='M' && buf[10]=='\n');
            check("content correct", ok);
            sys_close(fd);
        }
    }

    /* ── Test 4: lseek SEEK_SET then read ───────────────────────────────── */
    {
        int fd = sys_open("/mnt/fstest.txt");
        check("open for lseek", fd > 0);
        if (fd > 0) {
            long pos = sys_lseek(fd, 6, SEEK_SET);
            check("lseek SEEK_SET 6", pos == 6);
            char buf[8];
            long n = sys_read_fd(fd, buf, 3);
            buf[n > 0 ? n : 0] = '\0';
            /* expect "M72" */
            int ok = (n == 3 && buf[0]=='M' && buf[1]=='7' && buf[2]=='2');
            check("read after lseek == M72", ok);

            /* lseek SEEK_CUR -3 → back to 6 */
            pos = sys_lseek(fd, -3, SEEK_CUR);
            check("lseek SEEK_CUR -3", pos == 6);

            /* lseek SEEK_END 0 → EOF == 11 */
            pos = sys_lseek(fd, 0, SEEK_END);
            check("lseek SEEK_END 0 == 11", pos == 11);

            sys_close(fd);
        }
    }

    /* ── Test 5: O_APPEND ───────────────────────────────────────────────── */
    {
        int fd = sys_open_flags("/mnt/fstest.txt", O_WRONLY | O_APPEND);
        check("open O_APPEND", fd > 0);
        if (fd > 0) {
            sys_write_fd(fd, "APPEND\n", 7);
            sys_close(fd);
        }
        /* stat: should now be 18 */
        unsigned long sz = 0;
        sys_stat("/mnt/fstest.txt", &sz);
        check("size after append == 18", sz == 18);
    }

    /* ── Test 6: remove ─────────────────────────────────────────────────── */
    {
        long r = sys_remove("/mnt/fstest.txt");
        check("remove file", r == 0);
        /* open should fail now */
        int fd = sys_open("/mnt/fstest.txt");
        check("open after remove fails", fd < 0);
    }

    /* ── Test 7: sys_mkdir ──────────────────────────────────────────────── */
    {
        long r = sys_mkdir("/mnt/testdir");
        check("mkdir /mnt/testdir", r == 0);

        /* write a file inside the new directory */
        int fd = sys_open_flags("/mnt/testdir/inner.txt", O_WRONLY | O_CREAT);
        check("open file in new dir", fd > 0);
        if (fd > 0) {
            sys_write_fd(fd, "inner\n", 6);
            sys_close(fd);
        }
        unsigned long sz = 0;
        sys_stat("/mnt/testdir/inner.txt", &sz);
        check("stat inner.txt == 6", sz == 6);
    }

    /* ── Test 8a: usnprintf into buffer, then sys_write_fd ─────────────── */
    {
        char tmp[32];
        int nc = usnprintf(tmp, (int)sizeof(tmp), "val=%d hex=%x\n", 42, 0xAB);
        /* "val=42 hex=ab\n" = 14 chars */
        check("usnprintf returns 14", nc == 14);

        int fd = sys_open_flags("/mnt/fmttest.txt", O_WRONLY | O_CREAT);
        check("open fmttest.txt (8a)", fd > 0);
        if (fd > 0) {
            long nw = sys_write_fd(fd, tmp, nc);
            check("write_fd usnprintf buf", nw == 14);
            sys_close(fd);
        }
        unsigned long sz = 0;
        sys_stat("/mnt/fmttest.txt", &sz);
        check("usnprintf+write_fd size == 14", sz == 14);
        sys_remove("/mnt/fmttest.txt");
    }

    /* ── Test 8b: ufprintf (format directly to fd) ──────────────────────── */
    {
        int fd = sys_open_flags("/mnt/fmttest.txt", O_WRONLY | O_CREAT);
        check("open fmttest.txt (8b)", fd > 0);
        if (fd > 0) {
            ufprintf(fd, "val=%d hex=%x str=%s\n", 42, 0xAB, "hi");
            sys_close(fd);
        }
        unsigned long sz = 0;
        sys_stat("/mnt/fmttest.txt", &sz);
        /* "val=42 hex=ab str=hi\n" = 21 chars */
        check("ufprintf size == 21", sz == 21);

        /* read back and verify first chars */
        int fd2 = sys_open("/mnt/fmttest.txt");
        if (fd2 > 0) {
            char buf[32];
            long n = sys_read_fd(fd2, buf, 31);
            buf[n > 0 ? n : 0] = '\0';
            check("ufprintf content ok", n == 21 && buf[0]=='v' && buf[4]=='4' && buf[5]=='2');
            sys_close(fd2);
        }
        sys_remove("/mnt/fmttest.txt");
    }

    /* ── Test 9: usnprintf ──────────────────────────────────────────────── */
    {
        char buf[64];
        int n = usnprintf(buf, (int)sizeof buf, "pid=%ld x=%x", 99L, 255U);
        /* "pid=99 x=ff" = 11 chars */
        check("usnprintf returns 11", n == 11);
        check("usnprintf content ok", buf[0]=='p' && buf[4]=='9' && buf[5]=='9' && buf[9]=='f');
    }

    /* ── Test 10: SYS_CHDIR + SYS_GETCWD + relative paths ─────────────────── */
    {
        uputs("=== M74 chdir/getcwd ===\n");

        /* getcwd should return /mnt (default) */
        char cwd[128];
        long r = sys_getcwd(cwd, (long)sizeof cwd);
        check("getcwd ok", r == 0);
        check("getcwd default /mnt",
              cwd[0]=='/' && cwd[1]=='m' && cwd[2]=='n' && cwd[3]=='t' && cwd[4]=='\0');

        /* chdir into testdir (created in Test 7) */
        r = sys_chdir("/mnt/testdir");
        check("chdir /mnt/testdir", r == 0);
        r = sys_getcwd(cwd, (long)sizeof cwd);
        check("getcwd /mnt/testdir",
              cwd[0]=='/' && cwd[3]=='t' && cwd[4]=='/' &&
              cwd[5]=='t' && cwd[9]=='d' && cwd[12]=='\0');

        /* relative open: "inner.txt" should resolve to /mnt/testdir/inner.txt */
        int fd = sys_open("inner.txt");
        check("open relative inner.txt", fd > 0);
        if (fd > 0) {
            char buf[16]; long n = sys_read_fd(fd, buf, 15);
            buf[n > 0 ? n : 0] = '\0';
            check("relative read = inner\\n",
                  n == 6 && buf[0]=='i' && buf[4]=='r' && buf[5]=='\n');
            sys_close(fd);
        }

        /* chdir back to /mnt via relative .. */
        r = sys_chdir("..");
        check("chdir ..", r == 0);
        r = sys_getcwd(cwd, (long)sizeof cwd);
        check("getcwd back to /mnt",
              cwd[0]=='/' && cwd[1]=='m' && cwd[2]=='n' && cwd[3]=='t' && cwd[4]=='\0');

        /* chdir to non-existent dir should fail */
        r = sys_chdir("/mnt/doesnotexist");
        check("chdir nonexistent fails", r == (long)-1);
    }

    /* ── Test 11: large file write (>4 KB, tests multi-frame buffer) ────────── */
    {
        uputs("=== M75 large write ===\n");

        /* Write 6 KB: 6144 bytes = 'A'*4096 + 'B'*2048 */
        int fd = sys_open_flags("/mnt/large.bin", O_WRONLY | O_CREAT);
        check("open large.bin", fd > 0);
        if (fd > 0) {
            /* Block 1: 4096 bytes of 'A' */
            char blk[128];
            for (int i = 0; i < 128; i++) blk[i] = 'A';
            long written = 0;
            for (int chunk = 0; chunk < 32; chunk++) {   /* 32*128 = 4096 */
                long n = sys_write_fd(fd, blk, 128);
                if (n == 128) written += n;
            }
            check("write 4096 bytes of 'A'", written == 4096);

            /* Block 2: 2048 bytes of 'B' */
            for (int i = 0; i < 128; i++) blk[i] = 'B';
            long written2 = 0;
            for (int chunk = 0; chunk < 16; chunk++) {   /* 16*128 = 2048 */
                long n = sys_write_fd(fd, blk, 128);
                if (n == 128) written2 += n;
            }
            check("write 2048 bytes of 'B'", written2 == 2048);
            sys_close(fd);
        }

        /* Stat: file should be 6144 bytes */
        unsigned long sz = 0;
        sys_stat("/mnt/large.bin", &sz);
        check("stat large.bin == 6144", sz == 6144);

        /* Read back and verify first byte = 'A', byte 4095 = 'A',
           byte 4096 = 'B', last byte = 'B' */
        fd = sys_open("/mnt/large.bin");
        check("open large.bin read", fd > 0);
        if (fd > 0) {
            /* read first 4096 bytes */
            char rbuf[128]; int all_A = 1;
            for (int chunk = 0; chunk < 32; chunk++) {
                long n = sys_read_fd(fd, rbuf, 128);
                if (n != 128) { all_A = 0; break; }
                for (int i = 0; i < 128; i++)
                    if (rbuf[i] != 'A') { all_A = 0; }
            }
            check("first 4096 bytes == 'A'", all_A);

            /* read next 2048 bytes */
            int all_B = 1;
            for (int chunk = 0; chunk < 16; chunk++) {
                long n = sys_read_fd(fd, rbuf, 128);
                if (n != 128) { all_B = 0; break; }
                for (int i = 0; i < 128; i++)
                    if (rbuf[i] != 'B') { all_B = 0; }
            }
            check("next 2048 bytes == 'B'", all_B);
            sys_close(fd);
        }
        sys_remove("/mnt/large.bin");
    }

    /* ── Test 12: SYS_GETDENTS — enumerate FAT32 directory ─────────────────── */
    {
        uputs("=== M76 getdents ===\n");

        /* Create a test dir with two files */
        sys_mkdir("/mnt/lsdir");
        int fd = sys_open_flags("/mnt/lsdir/aaa.txt", O_WRONLY | O_CREAT);
        if (fd > 0) { sys_write_fd(fd, "aaa", 3); sys_close(fd); }
        fd = sys_open_flags("/mnt/lsdir/bbb.txt", O_WRONLY | O_CREAT);
        if (fd > 0) { sys_write_fd(fd, "bb", 2); sys_close(fd); }

        /* Count entries */
        char name[264]; int count = 0;
        while (sys_getdents("/mnt/lsdir", count, name) > 0) count++;
        check("getdents finds 2 entries", count == 2);

        /* idx 0 returns a non-empty name */
        long r = sys_getdents("/mnt/lsdir", 0, name);
        check("getdents idx 0 ok", r == 1 && name[0] != '\0');

        /* idx past end returns 0 */
        r = sys_getdents("/mnt/lsdir", 1000, name);
        check("getdents past end == 0", r == 0);

        /* invalid path returns -1 */
        r = sys_getdents("/mnt/nosuchdir", 0, name);
        check("getdents bad path == -1", r == (long)-1);

        /* /mnt root is also listable */
        r = sys_getdents("/mnt", 0, name);
        check("getdents /mnt idx 0 ok", r == 1 && name[0] != '\0');

        /* Cleanup */
        sys_remove("/mnt/lsdir/aaa.txt");
        sys_remove("/mnt/lsdir/bbb.txt");
    }

    uputs("=== done ===\n");
    sys_exit();
}
