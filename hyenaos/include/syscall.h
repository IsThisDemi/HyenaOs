#pragma once
#include <stdint.h>

/* Syscall numbers (int 0x80 ABI) */
#define SYS_WRITE   1   /* write(fd, buf, len): fd=0 → VGA                 */
#define SYS_EXIT    2   /* exit(code): terminate current task               */
#define SYS_READ    3   /* read(fd, buf, len): fd=0 → keyboard, returns n  */
#define SYS_SLEEP   4   /* sleep(ticks): yield for N PIT ticks (100Hz)     */
#define SYS_GETPID  5   /* getpid(): return current task id                 */
#define SYS_OPEN    6   /* open(path): open file from VFS/ramfs, return fd  */
#define SYS_CLOSE   7   /* close(fd): release open file descriptor          */
#define SYS_WRITE_FILE 8 /* write_file(path,buf,len): create/replace ramfs file */
#define SYS_READDIR    9 /* readdir(idx,buf,buflen): get idx-th filename, 0=done */
#define SYS_STAT      10 /* stat(path,size_out): write file size to *size_out    */
#define SYS_REMOVE    11 /* remove(path): delete a ramfs file, -1 if not found  */
#define SYS_BRK       12 /* brk(n): map n bytes of heap, return old brk ptr     */
#define SYS_LSEEK     13 /* lseek(fd, offset, whence): seek within open file    */
#define SYS_MKDIR     14 /* mkdir(path): create directory; 0=ok, -1=err         */
#define SYS_CHDIR     15 /* chdir(path): change CWD; 0=ok, -1=err               */
#define SYS_GETCWD    16 /* getcwd(buf, len): copy CWD into buf; 0=ok, -1=err   */
#define SYS_GETDENTS  17 /* getdents(path,idx,buf): enum dir; 1=found,0=end,-1=err */
#define SYS_WAITPID   18 /* waitpid(id): block until task id exits; return exit_code */
#define SYS_CLIP_SET  19 /* clip_set(buf, len): copia buf nel clipboard globale      */
#define SYS_CLIP_GET  20 /* clip_get(buf, maxlen): legge clipboard in buf; ritorna n  */
#define SYS_FORK      21 /* fork(): clone address space; padre=child_id, figlio=0    */
#define SYS_EXEC      22 /* exec(path): replace current image with ELF at path       */
#define SYS_SYNC      23 /* sync(): barriera di durabilità, flush disco; ritorna 0   */

/* Flags for SYS_OPEN (a2) */
#define O_RDONLY  0
#define O_WRONLY  1
#define O_CREAT   0x40
#define O_TRUNC   0x200
#define O_APPEND  0x400

/* Whence values for SYS_LSEEK (a3) */
#define SEEK_SET  0
#define SEEK_CUR  1
#define SEEK_END  2

/* Called from int80_handler (isr_stubs.asm).
 * Args match the C SysV calling convention: rdi=nr, rsi=a1, rdx=a2, rcx=a3 */
uint64_t syscall_c_handler(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3);

/* Request a one-shot keyboard buffer flush on the next SYS_READ(fd=0) call.
 * Called by cmd_exec before launching a foreground ELF task so that any
 * '\n' that arrives after exec (e.g. QEMU duplicate key events on macOS)
 * is discarded before the new program starts reading from the keyboard.  */
void syscall_request_stdin_flush(void);
