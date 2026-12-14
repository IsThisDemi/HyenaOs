/* kernel/pe_loader.c — Windows PE32+ (AMD64) loader + Win32 API stubs
 *
 * Loads static PE64 console executables (no dynamic linker, no DLL loader).
 * Win32 API calls are satisfied by patching the Import Address Table (IAT)
 * with pointers to HyenaOS kernel stubs that are mapped into the process's
 * address space.
 *
 * Supported subset of Win32 (enough for simple console programs):
 *   Kernel32:  ExitProcess, GetStdHandle, WriteFile, ReadFile,
 *              GetCommandLineA, GetCommandLineW,
 *              HeapAlloc, HeapFree, HeapCreate, HeapReAlloc, GetProcessHeap,
 *              VirtualAlloc, VirtualFree,
 *              GetLastError, SetLastError,
 *              WaitForSingleObject, CloseHandle,
 *              CreateFileA, SetFilePointer, ReadFile, WriteFile,
 *              MultiByteToWideChar, WideCharToMultiByte
 *   MSVCRT:    printf, puts, malloc, free, realloc, calloc,
 *              exit, _exit, _cexit, _CRT_INIT,
 *              __getmainargs, __wgetmainargs
 */

#include "../include/pe_loader.h"
#include "../include/vmm.h"
#include "../include/pmm.h"
#include "../include/mm.h"
#include "../include/sched.h"
#include "../include/kmalloc.h"
#include "../include/vga.h"
#include "../include/keyboard.h"
#include "../include/fat32.h"
#include <stdint.h>
#include <stddef.h>

/* All Win32 stubs are compiled with the Windows x64 calling convention so the
 * PE binary can call them directly through the IAT without a trampoline.
 * Windows x64: args in RCX, RDX, R8, R9 (vs SysV: RDI, RSI, RDX, RCX).      */
#define WIN_ABI __attribute__((ms_abi))

/* ── Minimal libc helpers ─────────────────────────────────────────────────── */
static void pe_memset(void *s, uint8_t v, uint64_t n) {
    uint8_t *p = (uint8_t *)s;
    for (uint64_t i = 0; i < n; i++) p[i] = v;
}
static void pe_memcpy(void *d, const void *s, uint64_t n) {
    uint8_t       *dd = (uint8_t *)d;
    const uint8_t *ss = (const uint8_t *)s;
    for (uint64_t i = 0; i < n; i++) dd[i] = ss[i];
}
static uint64_t pe_strlen(const char *s) {
    uint64_t n = 0; while (s[n]) n++; return n;
}
__attribute__((unused))
static int pe_strncasecmp(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) {
        char ca = a[i]; char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (!ca && !cb) return 0;
        if (ca != cb) return (uint8_t)ca - (uint8_t)cb;
    }
    return 0;
}
static int pe_strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (uint8_t)*a - (uint8_t)*b;
}

/* ── PE / COFF structures ─────────────────────────────────────────────────── */
#define PE_DOS_MAGIC      0x5A4D
#define PE_SIGNATURE      0x00004550UL
#define PE_MACHINE_AMD64  0x8664
#define PE_OPT_PE32PLUS   0x020B

#define IMAGE_DIRECTORY_ENTRY_EXPORT   0
#define IMAGE_DIRECTORY_ENTRY_IMPORT   1
#define IMAGE_DIRECTORY_ENTRY_BASERELOC 5
#define IMAGE_NUMBEROF_DIRECTORY_ENTRIES 16

typedef struct { uint16_t e_magic; uint8_t e_pad[58]; int32_t e_lfanew; } pe_dos_t;

typedef struct {
    uint32_t Signature;
    uint16_t Machine;
    uint16_t NumberOfSections;
    uint32_t TimeDateStamp;
    uint32_t PointerToSymbolTable;
    uint32_t NumberOfSymbols;
    uint16_t SizeOfOptionalHeader;
    uint16_t Characteristics;
} pe_file_hdr_t;

typedef struct {
    uint32_t VirtualAddress;
    uint32_t Size;
} pe_data_dir_t;

typedef struct {
    uint16_t      Magic;
    uint8_t       MajorLinkerVersion;
    uint8_t       MinorLinkerVersion;
    uint32_t      SizeOfCode;
    uint32_t      SizeOfInitializedData;
    uint32_t      SizeOfUninitializedData;
    uint32_t      AddressOfEntryPoint;
    uint32_t      BaseOfCode;
    uint64_t      ImageBase;
    uint32_t      SectionAlignment;
    uint32_t      FileAlignment;
    uint16_t      MajorOSVersion;
    uint16_t      MinorOSVersion;
    uint16_t      MajorImageVersion;
    uint16_t      MinorImageVersion;
    uint16_t      MajorSubsystemVersion;
    uint16_t      MinorSubsystemVersion;
    uint32_t      Win32VersionValue;
    uint32_t      SizeOfImage;
    uint32_t      SizeOfHeaders;
    uint32_t      CheckSum;
    uint16_t      Subsystem;
    uint16_t      DllCharacteristics;
    uint64_t      SizeOfStackReserve;
    uint64_t      SizeOfStackCommit;
    uint64_t      SizeOfHeapReserve;
    uint64_t      SizeOfHeapCommit;
    uint32_t      LoaderFlags;
    uint32_t      NumberOfRvaAndSizes;
    pe_data_dir_t DataDirectory[IMAGE_NUMBEROF_DIRECTORY_ENTRIES];
} pe_opt64_t;

typedef struct {
    uint8_t  Name[8];
    uint32_t VirtualSize;
    uint32_t VirtualAddress;
    uint32_t SizeOfRawData;
    uint32_t PointerToRawData;
    uint32_t PointerToRelocations;
    uint32_t PointerToLinenumbers;
    uint16_t NumberOfRelocations;
    uint16_t NumberOfLinenumbers;
    uint32_t Characteristics;
} pe_section_t;

typedef struct {
    uint32_t OriginalFirstThunk;  /* RVA of INT (import name table) */
    uint32_t TimeDateStamp;
    uint32_t ForwarderChain;
    uint32_t Name;                /* RVA of DLL name string         */
    uint32_t FirstThunk;          /* RVA of IAT                     */
} pe_import_desc_t;

#define BASE_RELOC_ABSOLUTE  0
#define BASE_RELOC_DIR64    10

typedef struct {
    uint32_t VirtualAddress;
    uint32_t SizeOfBlock;
} pe_base_reloc_t;

/* ── Win32 stub table ─────────────────────────────────────────────────────── */

/* Global last-error per-process (single task for now) */
static uint32_t g_last_error = 0;

/* Heap: route through krealloc_malloc / krealloc_free */
static WIN_ABI uint64_t pe_stub_GetProcessHeap(void) { return 0x1234CAFE1234CAFELL; }

static WIN_ABI uint64_t pe_stub_HeapAlloc(uint64_t heap, uint32_t flags, uint64_t bytes) {
    (void)heap; (void)flags;
    void *p = krealloc_malloc(bytes);
    return (uint64_t)p;
}
static WIN_ABI uint64_t pe_stub_HeapReAlloc(uint64_t heap, uint32_t flags, uint64_t ptr, uint64_t bytes) {
    (void)heap; (void)flags;
    return (uint64_t)krealloc((void *)ptr, bytes);
}
static WIN_ABI void pe_stub_HeapFree(uint64_t heap, uint32_t flags, uint64_t ptr) {
    (void)heap; (void)flags;
    krealloc_free((void *)ptr);
}
static WIN_ABI uint64_t pe_stub_HeapCreate(uint32_t opt, uint64_t init, uint64_t max) {
    (void)opt; (void)init; (void)max;
    return pe_stub_GetProcessHeap();
}

/* VirtualAlloc: align to 4 KB and use pmm/vmm */
static WIN_ABI uint64_t pe_stub_VirtualAlloc(uint64_t lpAddr, uint64_t dwSize,
                                              uint32_t flType, uint32_t flProtect) {
    (void)lpAddr; (void)flType; (void)flProtect;
    uint64_t sz = (dwSize + 4095u) & ~4095ULL;
    void *p = krealloc_malloc(sz);
    return (uint64_t)p;
}
static WIN_ABI uint32_t pe_stub_VirtualFree(uint64_t lpAddr, uint64_t dwSize, uint32_t dwType) {
    (void)dwSize; (void)dwType;
    krealloc_free((void *)lpAddr);
    return 1;
}

/* MSVCRT malloc/free */
static WIN_ABI uint64_t pe_stub_malloc(uint64_t sz)   { return (uint64_t)krealloc_malloc(sz); }
static WIN_ABI void     pe_stub_free(uint64_t p)       { krealloc_free((void *)p); }
static WIN_ABI uint64_t pe_stub_realloc(uint64_t p, uint64_t sz) { return (uint64_t)krealloc((void*)p, sz); }
static WIN_ABI uint64_t pe_stub_calloc(uint64_t n, uint64_t sz) {
    uint64_t total = n * sz;
    void *p = krealloc_malloc(total);
    if (p) pe_memset(p, 0, total);
    return (uint64_t)p;
}

/* Standard handles */
#define WIN_STDIN_HANDLE   0xFFFFFFFFFFFFFFF6ULL
#define WIN_STDOUT_HANDLE  0xFFFFFFFFFFFFFFF5ULL
#define WIN_STDERR_HANDLE  0xFFFFFFFFFFFFFFF4ULL

static WIN_ABI uint64_t pe_stub_GetStdHandle(uint32_t n) {
    if (n == 0xFFFFFFF6u) return WIN_STDIN_HANDLE;
    if (n == 0xFFFFFFF5u) return WIN_STDOUT_HANDLE;
    if (n == 0xFFFFFFF4u) return WIN_STDERR_HANDLE;
    return (uint64_t)-1LL;
}

/* WriteFile: write to VGA if stdout/stderr, else ignore */
static WIN_ABI uint32_t pe_stub_WriteFile(uint64_t hFile, uint64_t lpBuffer,
                                  uint32_t nBytesToWrite, uint64_t lpBytesWritten,
                                  uint64_t lpOverlapped) {
    (void)lpOverlapped;
    if (hFile == WIN_STDOUT_HANDLE || hFile == WIN_STDERR_HANDLE) {
        const char *buf = (const char *)lpBuffer;
        for (uint32_t i = 0; i < nBytesToWrite; i++) vga_putchar(buf[i]);
        if (lpBytesWritten) *(uint32_t *)lpBytesWritten = nBytesToWrite;
        return 1;
    }
    if (lpBytesWritten) *(uint32_t *)lpBytesWritten = 0;
    return 0;
}

/* ReadFile: blocking keyboard read from stdin */
static WIN_ABI uint32_t pe_stub_ReadFile(uint64_t hFile, uint64_t lpBuffer,
                                 uint32_t nBytesToRead, uint64_t lpBytesRead,
                                 uint64_t lpOverlapped) {
    (void)lpOverlapped;
    if (hFile == WIN_STDIN_HANDLE && nBytesToRead > 0) {
        char *buf = (char *)lpBuffer;
        char c = kb_getchar();
        buf[0] = c;
        if (lpBytesRead) *(uint32_t *)lpBytesRead = 1;
        return 1;
    }
    if (lpBytesRead) *(uint32_t *)lpBytesRead = 0;
    return 0;
}

/* CloseHandle: no-op for pseudo handles */
static WIN_ABI uint32_t pe_stub_CloseHandle(uint64_t h) { (void)h; return 1; }

/* ExitProcess — use syscall (sys_exit=60) to enter ring-0 for task_exit().
 * Direct call to task_exit() would #GP because cli is privileged in ring-3. */
static WIN_ABI void pe_stub_ExitProcess(uint32_t code) {
    /* sys_exit(code): rax=60, rdi=exit_code (Linux ABI via MSR_LSTAR) */
    __asm__ volatile(
        "mov %0, %%rdi\n"
        "mov $60, %%rax\n"
        "syscall"
        :: "r"((uint64_t)code)
        : "rax", "rdi", "rcx", "r11", "memory"
    );
    __builtin_unreachable();
}

/* GetLastError / SetLastError */
static WIN_ABI uint32_t pe_stub_GetLastError(void)            { return g_last_error; }
static WIN_ABI void     pe_stub_SetLastError(uint32_t e)      { g_last_error = e; }

/* WaitForSingleObject: infinite wait (not supported, just return WAIT_TIMEOUT) */
static WIN_ABI uint32_t pe_stub_WaitForSingleObject(uint64_t h, uint32_t ms) {
    (void)h; (void)ms; return 0x00000102u; /* WAIT_TIMEOUT */
}

/* GetCommandLineA: return pointer to static command string */
static char g_pe_cmdline[512];
static WIN_ABI uint64_t pe_stub_GetCommandLineA(void) { return (uint64_t)g_pe_cmdline; }
static WIN_ABI uint64_t pe_stub_GetCommandLineW(void) { return (uint64_t)g_pe_cmdline; } /* ascii only */

/* printf / puts — route to VGA */
static void pe_vga_puts_n(const char *s, uint32_t n) {
    for (uint32_t i = 0; i < n && s[i]; i++) vga_putchar(s[i]);
}
static WIN_ABI int pe_stub_puts(uint64_t str) {
    const char *s = (const char *)str;
    pe_vga_puts_n(s, 65535u);
    vga_putchar('\n');
    return 0;
}
/* Minimal printf — only %s, %d, %u, %c, %%  */
static WIN_ABI int pe_stub_printf(uint64_t fmt, uint64_t a1, uint64_t a2, uint64_t a3) {
    const char *f = (const char *)fmt;
    int count = 0;
    while (*f) {
        if (*f != '%') { vga_putchar(*f++); count++; continue; }
        f++;
        if (*f == '%') { vga_putchar('%'); f++; count++; continue; }
        /* Pick the right arg (first three positional only) */
        uint64_t arg = (count == 0) ? a1 : (count == 1) ? a2 : a3;
        if (*f == 'd' || *f == 'i') {
            int64_t v = (int64_t)arg;
            char buf[24]; int i = 0;
            if (v < 0) { vga_putchar('-'); v = -v; }
            if (v == 0) { vga_putchar('0'); } else {
                while (v) { buf[i++] = (char)('0' + v % 10); v /= 10; }
                while (i > 0) vga_putchar(buf[--i]);
            }
        } else if (*f == 'u') {
            uint64_t v = arg; char buf[24]; int i = 0;
            if (!v) vga_putchar('0'); else {
                while (v) { buf[i++] = (char)('0' + v % 10); v /= 10; }
                while (i > 0) vga_putchar(buf[--i]);
            }
        } else if (*f == 's') {
            const char *s = (const char *)arg;
            if (s) while (*s) vga_putchar(*s++);
            else { vga_putchar('('); vga_putchar('n'); vga_putchar('u'); vga_putchar('l'); vga_putchar('l'); vga_putchar(')'); }
        } else if (*f == 'c') {
            vga_putchar((char)arg);
        } else if (*f == 'x' || *f == 'X') {
            uint64_t v = arg; char buf[20]; int i = 0;
            if (!v) vga_putchar('0'); else {
                while (v) { int d = (int)(v & 0xF); buf[i++] = (char)(d < 10 ? '0'+d : 'a'+d-10); v >>= 4; }
                while (i > 0) vga_putchar(buf[--i]);
            }
        }
        f++; count++;
    }
    return count;
}

/* exit/_exit */
static WIN_ABI void pe_stub_exit(int code) {
    task_set_exit_code((uint32_t)code);
    task_exit();
}

/* __getmainargs stub (MSVCRT CRT init) */
static int g_pe_argc = 1;
static char *g_pe_argv_ptrs[32];
static char *g_pe_envp = NULL;
static WIN_ABI uint32_t pe_stub___getmainargs(uint64_t pargc, uint64_t pargv, uint64_t penv,
                                      int expand, uint64_t startinfo) {
    (void)expand; (void)startinfo;
    if (pargc) *(int *)pargc = g_pe_argc;
    if (pargv) *(char ***)pargv = g_pe_argv_ptrs;
    if (penv)  *(char ***)penv  = &g_pe_envp;
    return 0;
}
static WIN_ABI uint32_t pe_stub__CRT_INIT(uint64_t hInst, uint32_t reason, uint64_t res) {
    (void)hInst; (void)reason; (void)res;
    return 1;
}

/* MultiByteToWideChar / WideCharToMultiByte — ASCII passthrough */
static WIN_ABI int pe_stub_MultiByteToWideChar(uint32_t cp, uint32_t flags,
                                       uint64_t lpMB, int cbMB,
                                       uint64_t lpWC, int cchWC) {
    (void)cp; (void)flags;
    if (!lpWC || cchWC == 0) return cbMB > 0 ? cbMB : (int)pe_strlen((const char *)lpMB) + 1;
    const char *s = (const char *)lpMB;
    uint16_t   *d = (uint16_t *)lpWC;
    int n = 0;
    while (*s && (cbMB < 0 || n < cbMB) && n < cchWC - 1) { d[n] = (uint16_t)(uint8_t)*s++; n++; }
    d[n] = 0;
    return n + 1;
}
static WIN_ABI int pe_stub_WideCharToMultiByte(uint32_t cp, uint32_t flags,
                                       uint64_t lpWC, int cchWC,
                                       uint64_t lpMB, int cbMB,
                                       uint64_t lpDef, uint64_t lpUsedDef) {
    (void)cp; (void)flags; (void)lpDef; (void)lpUsedDef;
    if (!lpMB || cbMB == 0) return cchWC > 0 ? cchWC : 1;
    const uint16_t *s = (const uint16_t *)lpWC;
    char *d = (char *)lpMB;
    int n = 0;
    while (*s && (cchWC < 0 || n < cchWC) && n < cbMB - 1) { d[n] = (char)(uint8_t)*s++; n++; }
    d[n] = '\0';
    return n + 1;
}

/* ── Stub resolution table ────────────────────────────────────────────────── */
typedef struct { const char *name; uint64_t fn; } pe_stub_entry_t;

#define STUB(fn) { #fn, (uint64_t)pe_stub_##fn }

static const pe_stub_entry_t g_stubs[] = {
    /* Kernel32 */
    STUB(ExitProcess),
    STUB(GetStdHandle),
    STUB(WriteFile),
    STUB(ReadFile),
    STUB(CloseHandle),
    STUB(GetCommandLineA),
    STUB(GetCommandLineW),
    STUB(GetLastError),
    STUB(SetLastError),
    STUB(WaitForSingleObject),
    STUB(GetProcessHeap),
    STUB(HeapAlloc),
    STUB(HeapFree),
    STUB(HeapReAlloc),
    STUB(HeapCreate),
    STUB(VirtualAlloc),
    STUB(VirtualFree),
    STUB(MultiByteToWideChar),
    STUB(WideCharToMultiByte),
    /* MSVCRT */
    { "printf",         (uint64_t)pe_stub_printf },
    { "puts",           (uint64_t)pe_stub_puts },
    { "malloc",         (uint64_t)pe_stub_malloc },
    { "free",           (uint64_t)pe_stub_free },
    { "realloc",        (uint64_t)pe_stub_realloc },
    { "calloc",         (uint64_t)pe_stub_calloc },
    { "exit",           (uint64_t)pe_stub_exit },
    { "_exit",          (uint64_t)pe_stub_exit },
    { "_cexit",         (uint64_t)pe_stub_exit },
    { "_CRT_INIT",      (uint64_t)pe_stub__CRT_INIT },
    { "__getmainargs",  (uint64_t)pe_stub___getmainargs },
    { "__wgetmainargs", (uint64_t)pe_stub___getmainargs },
    /* Sentinel */
    { NULL, 0 }
};

static uint64_t pe_resolve_stub(const char *name) {
    for (int i = 0; g_stubs[i].name; i++)
        if (pe_strcmp(g_stubs[i].name, name) == 0)
            return g_stubs[i].fn;
    /* Unknown function: return pointer to a no-op that returns 0 */
    static const uint8_t noop[] = {
        0x31, 0xC0,       /* xor eax, eax */
        0xC3              /* ret           */
    };
    return (uint64_t)noop;
}

/* ── PE detection ─────────────────────────────────────────────────────────── */
int pe_is_win64(const uint8_t *data, uint64_t size) {
    if (!data || size < 64u) return 0;
    const pe_dos_t *dos = (const pe_dos_t *)data;
    if (dos->e_magic != PE_DOS_MAGIC) return 0;
    int32_t off = dos->e_lfanew;
    if (off < 0 || (uint64_t)off + sizeof(pe_file_hdr_t) + 4 > size) return 0;
    const pe_file_hdr_t *fh = (const pe_file_hdr_t *)(data + off);
    if (fh->Signature != PE_SIGNATURE) return 0;
    if (fh->Machine != PE_MACHINE_AMD64) return 0;
    if (fh->SizeOfOptionalHeader < sizeof(pe_opt64_t)) return 0;
    const pe_opt64_t *oh = (const pe_opt64_t *)((const uint8_t *)fh + sizeof(pe_file_hdr_t));
    if (oh->Magic != PE_OPT_PE32PLUS) return 0;
    return 1;
}

/* ── PE loading ───────────────────────────────────────────────────────────── */
uint64_t pe_load(const uint8_t *data, uint64_t size,
                 uint64_t **pml4_out,
                 int argc, const char * const *argv,
                 uint64_t *initial_rsp_out,
                 uint64_t *heap_brk_out) {

    if (!pe_is_win64(data, size)) return 0;

    const pe_dos_t     *dos = (const pe_dos_t *)data;
    const pe_file_hdr_t *fh = (const pe_file_hdr_t *)(data + dos->e_lfanew);
    const pe_opt64_t   *oh  = (const pe_opt64_t *)((const uint8_t *)fh + sizeof(pe_file_hdr_t));
    const pe_section_t *secs = (const pe_section_t *)((const uint8_t *)oh + fh->SizeOfOptionalHeader);

    uint64_t image_base  = oh->ImageBase;
    uint64_t image_size  = (oh->SizeOfImage + 4095u) & ~4095ULL;
    uint32_t num_secs    = fh->NumberOfSections;

    /* ── Allocate physical memory for the entire image ────────────────────── */
    uint32_t nframes = (uint32_t)(image_size / 4096u);
    uint8_t *img_phys = (uint8_t *)pmm_alloc_frames(nframes);
    if (!img_phys) return 0;
    pe_memset(img_phys, 0, image_size);

    /* Copy headers */
    uint64_t hdr_sz = oh->SizeOfHeaders < (uint64_t)size ? oh->SizeOfHeaders : (uint64_t)size;
    pe_memcpy(img_phys, data, hdr_sz);

    /* Copy sections */
    for (uint32_t i = 0; i < num_secs; i++) {
        const pe_section_t *s = &secs[i];
        if (s->SizeOfRawData == 0) continue;
        uint64_t file_off = s->PointerToRawData;
        uint64_t va_off   = s->VirtualAddress;
        uint64_t copy_n   = s->SizeOfRawData;
        if (file_off + copy_n > size) copy_n = size - file_off;
        if (va_off + copy_n > image_size) copy_n = image_size - va_off;
        pe_memcpy(img_phys + va_off, data + file_off, copy_n);
    }

    /* ── Create address space ─────────────────────────────────────────────── */
    uint64_t *pml4 = vmm_alloc_pml4();
    if (!pml4) { pmm_free_frames(img_phys, nframes); return 0; }

    /* Map image pages */
    for (uint32_t p = 0; p < nframes; p++) {
        uint64_t va   = image_base + (uint64_t)p * 4096u;
        uint64_t phys = v2p(img_phys) + (uint64_t)p * 4096u;
        if (vmm_map_page_linux(pml4, va, phys, 0x7) < 0)
            vmm_map_page(pml4, va, phys, 0x7);
    }

    /* ── Base relocation (if image loaded at different VA than ImageBase) ─── */
    /* For now we always load at ImageBase so delta = 0; skip relocs. */
    /* int64_t delta = (int64_t)(image_base - oh->ImageBase);  */
    /* TODO: apply IMAGE_DIRECTORY_ENTRY_BASERELOC if delta != 0 */

    /* ── Import Address Table (IAT) patching ──────────────────────────────── */
    pe_data_dir_t imp_dir = oh->DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress && imp_dir.Size) {
        const pe_import_desc_t *imp =
            (const pe_import_desc_t *)(img_phys + imp_dir.VirtualAddress);
        while (imp->Name || imp->FirstThunk) {
            if (!imp->Name && !imp->FirstThunk) break;
            const char *dll_name = (const char *)(img_phys + imp->Name);
            (void)dll_name; /* We don't load real DLLs, just resolve stubs */

            /* Walk INT (OriginalFirstThunk) to get function names,
               write resolved addresses into IAT (FirstThunk). */
            uint64_t int_rva = imp->OriginalFirstThunk
                               ? imp->OriginalFirstThunk : imp->FirstThunk;
            uint64_t iat_rva = imp->FirstThunk;
            const uint64_t *nt = (const uint64_t *)(img_phys + int_rva);
            uint64_t       *at = (uint64_t *)(img_phys + iat_rva);

            for (; *nt; nt++, at++) {
                uint64_t thunk = *nt;
                if (thunk & (1ULL << 63)) {
                    /* Import by ordinal — not supported, skip */
                    *at = pe_resolve_stub("__unknown_ordinal");
                } else {
                    /* Import by name: thunk points to IMAGE_IMPORT_BY_NAME */
                    const char *fn_name = (const char *)(img_phys + thunk + 2);
                    *at = pe_resolve_stub(fn_name);
                }
            }
            imp++;
        }
    }

    /* ── Build command line string ────────────────────────────────────────── */
    {
        int ci = 0;
        for (int i = 0; i < argc && i < 31; i++) {
            if (i > 0) g_pe_cmdline[ci++] = ' ';
            const char *a = argv[i];
            while (*a && ci < 510) g_pe_cmdline[ci++] = *a++;
            g_pe_argv_ptrs[i] = (char *)argv[i]; /* kernel pointers OK */
        }
        g_pe_cmdline[ci] = '\0';
        g_pe_argc = argc;
    }

    /* ── Allocate user stack ──────────────────────────────────────────────── */
    /* Stack at 0x7FFFFF000 (below 2TB, above PE image) */
    #define PE_STACK_VIRT  0x7FFFFF000ULL
    #define PE_STACK_PAGES 4
    uint8_t *stack_phys = (uint8_t *)pmm_alloc_frames(PE_STACK_PAGES);
    if (!stack_phys) { pmm_free_frames(img_phys, nframes); return 0; }
    pe_memset(stack_phys, 0, PE_STACK_PAGES * 4096u);
    for (int p = 0; p < PE_STACK_PAGES; p++) {
        uint64_t va   = PE_STACK_VIRT + (uint64_t)p * 4096u;
        uint64_t phys = v2p(stack_phys) + (uint64_t)p * 4096u;
        vmm_map_page_linux(pml4, va, phys, 0x7);
    }

    /* ── Stack layout for Windows x64 ABI ────────────────────────────────── */
    /* RSP must be 16-byte aligned before CALL (so 8-byte misaligned at entry)
     * Windows entry: RCX=hInst RDX=hPrevInst R8=cmdline R9=nCmdShow         */
    uint64_t rsp = PE_STACK_VIRT + PE_STACK_PAGES * 4096u - 8u;
    /* Align to 16, then subtract 8 for the "return address" slot */
    rsp &= ~15ULL;
    rsp -= 8u;           /* fake return address slot (value 0) */
    rsp -= 32u;          /* shadow space for Win64 callee */

    /* Map stack physical memory into a known virtual address for HyenaOS kernel access
     * (we already mapped it at PE_STACK_VIRT; rsp is in that range) */

    /* ── Entry point ─────────────────────────────────────────────────────── */
    uint64_t entry = image_base + oh->AddressOfEntryPoint;

    /* ── Heap break ──────────────────────────────────────────────────────── */
    uint64_t heap_brk = image_base + image_size;
    heap_brk = (heap_brk + 0xFFFFu) & ~0xFFFFULL; /* 64 KB align */

    *pml4_out       = pml4;
    *initial_rsp_out = rsp;
    *heap_brk_out    = heap_brk;

    return entry;
}

/* ── pe_compat_init ──────────────────────────────────────────────────────── */
void pe_compat_init(void) {
    /* Nothing to do: Win32 calls are handled via IAT, not MSRs */
}
