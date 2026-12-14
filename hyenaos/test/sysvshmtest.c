/* sysvshmtest.c — System V shared memory (shmget/shmat/shmdt/shmctl).
 * Build: aarch64-linux-musl-gcc -static -O2 -o test/sysvshmtest test/sysvshmtest.c */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-50s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)

static long nattch(int id) { struct shmid_ds ds; return shmctl(id, IPC_STAT, &ds) == 0 ? (long)ds.shm_nattch : -1; }

int main(void) {
    printf("HyenaOS System V shared memory test\n");
    int id = shmget(IPC_PRIVATE, 100000, IPC_CREAT | 0600);
    CHECK("shmget(IPC_PRIVATE)", id >= 0);
    char *p = shmat(id, 0, 0);
    CHECK("shmat maps the segment", p != (void *)-1);
    struct shmid_ds ds;
    CHECK("IPC_STAT: size, mode, owner, nattch 1", shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_segsz == 100000 &&
          (ds.shm_perm.mode & 0777) == 0600 && ds.shm_perm.uid == getuid() && ds.shm_nattch == 1 && ds.shm_cpid == getpid());
    strcpy(p, "parent"); strcpy(p + 99000, "far");

    int pp[2]; pipe(pp);
    pid_t c = fork();
    if (c == 0) {                                   /* the child shares the attachment and attaches again */
        char *q = shmat(id, 0, SHM_RDONLY);
        int ok = q != (void *)-1 && !strcmp(q, "parent") && !strcmp(q + 99000, "far") && nattch(id) == 3;
        strcpy(p, "child");                         /* through the inherited attachment */
        shmdt(q);
        write(pp[1], &ok, sizeof ok);
        _exit(0);
    }
    int ok = 0; read(pp[0], &ok, sizeof ok); int st; waitpid(c, &st, 0);
    CHECK("fork shares it; a second shmat sees the data", ok);
    CHECK("writes from the child are visible", !strcmp(p, "child"));
    CHECK("nattch back to 1 after the child exits", nattch(id) == 1);

    char *r = shmat(id, 0, SHM_RDONLY);
    CHECK("an SHM_RDONLY attachment", r != (void *)-1 && r != p && !strcmp(r, "child"));
    CHECK("shmdt detaches it", shmdt(r) == 0 && nattch(id) == 1);
    CHECK("shmdt of a non-attachment: EINVAL", shmdt(p + 4096) == -1 && errno == EINVAL);

    CHECK("IPC_RMID while attached keeps the memory", shmctl(id, IPC_RMID, 0) == 0 && !strcmp(p, "child"));
    CHECK("a removed segment shows SHM_DEST", shmctl(id, IPC_STAT, &ds) == 0 && (ds.shm_perm.mode & SHM_DEST));
    char *again = shmat(id, 0, 0);                  /* Linux: still attachable until the last detach */
    CHECK("shmat of a removed, attached segment (Linux)", again != (void *)-1 && !strcmp(again, "child"));
    shmdt(again); shmdt(p);
    CHECK("after the last detach the id is gone", shmctl(id, IPC_STAT, &ds) == -1 && errno == EINVAL);

    key_t key = 0x48594e41;                         /* "HYNA" */
    int k1 = shmget(key, 8192, IPC_CREAT | 0640);
    int k2 = shmget(key, 4096, 0);
    CHECK("shmget by key finds the same segment", k1 >= 0 && k1 == k2);
    CHECK("IPC_CREAT|IPC_EXCL on an existing key: EEXIST", shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600) == -1 && errno == EEXIST);
    CHECK("a larger size than the segment: EINVAL", shmget(key, 1 << 20, 0) == -1 && errno == EINVAL);
    CHECK("an unknown key without IPC_CREAT: ENOENT", shmget(0x1234, 4096, 0) == -1 && errno == ENOENT);

    c = fork();
    if (c == 0) {                                   /* another user: 0640, not in the group */
        setgid(65534); setuid(65534);
        int denied = shmat(k1, 0, 0) == (void *)-1 && errno == EACCES;
        int rmid = shmctl(k1, IPC_RMID, 0) == -1 && errno == EPERM;
        _exit(denied && rmid ? 0 : 1);
    }
    waitpid(c, &st, 0);
    CHECK("permissions: EACCES / EPERM for other users", WIFEXITED(st) && WEXITSTATUS(st) == 0);
    shmctl(k1, IPC_RMID, 0);
    CHECK("an unattached segment goes at IPC_RMID", shmget(key, 4096, 0) == -1 && errno == ENOENT);

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
