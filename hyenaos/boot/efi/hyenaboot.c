/* hyenaboot — HyenaOS's UEFI boot loader (BOOTAA64.EFI on the EFI system
 * partition).
 *
 * It reads \hyenaos\kernel.elf from the partition it was started from, loads
 * its segments at their physical addresses, puts the firmware's device tree
 * at the start of RAM (the kernel keeps everything below its own end) and a
 * boot-information record after it — the GUID of the partition we booted
 * from, so the kernel mounts the root file system of *this* disk — then
 * leaves the firmware (ExitBootServices) and enters the kernel the way QEMU's
 * -kernel does: MMU and caches off, x0 = device tree, x1 = boot information.
 *
 * No runtime services are used afterwards: the kernel may take all memory. */
#include "efi.h"

#define KERNEL_PATH u"\\hyenaos\\kernel.elf"
#define LINK_PA     0x40200000ull                     /* where the kernel is linked to run */
#define DTB_MAX     0x1f0000ull                       /* QEMU's tree is 1 MB, the firmware grows it */
#define BOOTINFO_OFF DTB_MAX                          /* the record after it, still below the kernel */

static const EFI_GUID LOADED_IMAGE_GUID = { 0x5B1B31A1, 0x9562, 0x11d2, { 0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } };
static const EFI_GUID SIMPLE_FS_GUID    = { 0x964e5b22, 0x6459, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static const EFI_GUID DEVICE_PATH_GUID  = { 0x09576e91, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static const EFI_GUID FILE_INFO_GUID    = { 0x09576e92, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
static const EFI_GUID DTB_GUID          = { 0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 } };
static const EFI_GUID ACPI20_GUID       = { 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } };
static const EFI_GUID GOP_GUID          = { 0x9042a9de, 0x23dc, 0x4a38, { 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a } };

/* What the kernel receives in x1 (shared with the kernel). */
#include "../../kernel/arch/arm64/bootinfo.h"

static EFI_SYSTEM_TABLE *ST;
static EFI_BOOT_SERVICES *BS;

static void say(const CHAR16 *s) { ST->ConOut->OutputString(ST->ConOut, s); }
static void say_hex(uint64_t v) {
    CHAR16 b[19]; b[0] = u'0'; b[1] = u'x';
    for (int i = 0; i < 16; i++) { int d = (int)((v >> (60 - 4 * i)) & 15); b[2 + i] = (CHAR16)(d < 10 ? u'0' + d : u'a' + d - 10); }
    b[18] = 0; say(b);
}
static int guid_eq(const EFI_GUID *a, const EFI_GUID *b) {
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    for (int i = 0; i < 16; i++) if (x[i] != y[i]) return 0;
    return 1;
}
static void copy(void *d, const void *s, uint64_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void zero(void *d, uint64_t n) { uint8_t *a = d; while (n--) *a++ = 0; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static EFI_STATUS fail(const CHAR16 *what, EFI_STATUS st) {
    say(u"\r\nhyenaboot: "); say(what); say(u" ("); say_hex(st); say(u")\r\n");
    BS->Stall(10 * 1000 * 1000);
    return st;
}

/* ELF64 headers (only what is needed). */
typedef struct { uint8_t ident[16]; uint16_t type, machine; uint32_t version; uint64_t entry, phoff, shoff;
                 uint32_t flags; uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } Elf64_Ehdr;
typedef struct { uint32_t type, flags; uint64_t offset, vaddr, paddr, filesz, memsz, align; } Elf64_Phdr;

/* The firmware's framebuffer, for machines without a GPU HyenaOS drives:
 * 1920×1080 when the firmware offers it, else its largest mode. */
static void find_framebuffer(hyena_bootinfo_t *bi) {
    EFI_GOP *gop;
    if (BS->LocateProtocol(&GOP_GUID, 0, (void **)&gop) || !gop || !gop->Mode) { say(u"display: no graphics output\r\n"); return; }
    uint32_t best = gop->Mode->Mode; uint64_t best_px = 0;
    for (uint32_t m = 0; m < gop->Mode->MaxMode; m++) {
        UINTN sz; EFI_GOP_MODE_INFO *info;
        if (gop->QueryMode(gop, m, &sz, &info) || info->PixelFormat > 1) continue;
        uint64_t px = (uint64_t)info->HorizontalResolution * info->VerticalResolution;
        if (info->HorizontalResolution == 1920 && info->VerticalResolution == 1080) { best = m; break; }
        if (px > best_px && info->HorizontalResolution <= 3840) { best = m; best_px = px; }
    }
    if (best != gop->Mode->Mode) gop->SetMode(gop, best);
    EFI_GOP_MODE_INFO *i = gop->Mode->Info;
    say(u"display: "); say_hex(i->HorizontalResolution); say(u" x "); say_hex(i->VerticalResolution);
    say(u", format "); say_hex(i->PixelFormat); say(u"\r\n");
    if (i->PixelFormat > 1) return;                   /* bit masks or no framebuffer at all */
    bi->fb_format = i->PixelFormat == 1 ? 1 : 2;
    bi->fb_base = gop->Mode->FrameBufferBase; bi->fb_size = gop->Mode->FrameBufferSize;
    bi->fb_width = i->HorizontalResolution; bi->fb_height = i->VerticalResolution;
    bi->fb_stride = i->PixelsPerScanLine;
}

/* The RAM the kernel may use once the firmware is gone: free memory, the
 * firmware's boot-time memory and ours (runtime services, ACPI tables and
 * reserved ranges stay out).  Adjacent ranges are merged. */
static void usable_memory(hyena_bootinfo_t *bi, EFI_MEMORY_DESCRIPTOR *map, UINTN msize, UINTN dsize) {
    bi->nmem = 0;
    for (UINTN o = 0; o + dsize <= msize; o += dsize) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((uint8_t *)map + o);
        if (!(d->Type == 1 || d->Type == 2 || d->Type == 3 || d->Type == 4 || d->Type == 7)) continue;
        uint64_t base = d->PhysicalStart, size = d->NumberOfPages << 12;
        if (bi->nmem && bi->mem[bi->nmem - 1].base + bi->mem[bi->nmem - 1].size == base) { bi->mem[bi->nmem - 1].size += size; continue; }
        if (bi->nmem == BOOTINFO_MEM_MAX) break;
        bi->mem[bi->nmem].base = base; bi->mem[bi->nmem].size = size; bi->nmem++;
    }
}

/* Where the kernel goes.  It maps itself with 1 GB blocks, so it must run at
 * a 1 GB boundary + 2 MB; the 2 MB below it hold the device tree and the boot
 * record.  The lowest such place in free RAM (QEMU virt: 0x4020_0000 or a GB
 * higher; sbsa-ref: just above 1 TB), as an arm64 Linux Image goes anywhere
 * in RAM.  Returns the start of the 2 MB, 0 if no RAM fits. */
static uint64_t place_kernel(uint64_t span) {
    UINTN msize = 0, key, dsize; uint32_t dver;
    BS->GetMemoryMap(&msize, 0, &key, &dsize, &dver);
    msize += 8 * dsize;
    EFI_MEMORY_DESCRIPTOR *map;
    if (BS->AllocatePool(EfiLoaderData, msize, (void **)&map)) return 0;
    if (BS->GetMemoryMap(&msize, map, &key, &dsize, &dver)) return 0;
    uint64_t tried = 0;
    for (int n = 0; n < 64; n++) {                        /* lowest candidate first, until one is granted */
        uint64_t want = ~0ull;
        for (UINTN o = 0; o + dsize <= msize; o += dsize) {
            EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)((uint8_t *)map + o);
            if (d->Type != 7) continue;                   /* conventional memory */
            uint64_t b = d->PhysicalStart, e = b + (d->NumberOfPages << 12);
            for (uint64_t a = (b + (1ull << 30) - 1) & ~((1ull << 30) - 1); a + span <= e; a += 1ull << 30)
                if (a >= (1ull << 30) && a > tried) { if (a < want) want = a; break; }
        }
        if (want == ~0ull) return 0;
        uint64_t at = want;
        if (!BS->AllocatePages(AllocateAddress, EfiLoaderData, span >> 12, &at)) return want;
        tried = want;
    }
    return 0;
}

/* The firmware's clock as seconds since 1970 (as the PL031 of QEMU gives it). */
static uint64_t firmware_time(void) {
    EFI_TIME t;
    if (!ST->RuntimeServices || ST->RuntimeServices->GetTime(&t, 0)) return 0;
    static const uint16_t before[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    if (t.Year < 1970 || t.Month < 1 || t.Month > 12) return 0;
    uint64_t y = t.Year, days = (y - 1970) * 365 + (y - 1969) / 4 - (y - 1901) / 100 + (y - 1601) / 400;
    days += before[t.Month - 1] + t.Day - 1;
    if (t.Month > 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) days++;
    return days * 86400 + t.Hour * 3600 + t.Minute * 60 + t.Second;
}

/* Leaves the MMU and the data cache off, cleaned, and jumps to the kernel. */
static void __attribute__((noreturn)) enter_kernel(uint64_t entry, uint64_t lo, uint64_t hi, uint64_t dtb, uint64_t info) {
    uint64_t ctr; __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t line = 4ull << ((ctr >> 16) & 15);
    for (uint64_t a = lo & ~(line - 1); a < hi; a += line) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
    /* the firmware may run at EL2 (machines with virtualization): its MMU then */
    uint64_t el; __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    uint64_t sctlr;
    if (el == (2 << 2)) __asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr));
    else                __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr &= ~((1ull << 0) | (1ull << 2) | (1ull << 12));          /* M, C, I off */
    register uint64_t x0 __asm__("x0") = dtb;
    register uint64_t x1 __asm__("x1") = info;
    register uint64_t x2 __asm__("x2") = entry;
    register uint64_t x3 __asm__("x3") = sctlr;
    /* identity-mapped code: the next instruction is fetched at the same address */
    if (el == (2 << 2))
        __asm__ volatile("msr sctlr_el2, x3\n\tisb\n\tic iallu\n\tdsb sy\n\tisb\n\tbr x2"
                         :: "r"(x0), "r"(x1), "r"(x2), "r"(x3) : "memory");
    __asm__ volatile("msr sctlr_el1, x3\n\tisb\n\tic iallu\n\tdsb sy\n\tisb\n\tbr x2"
                     :: "r"(x0), "r"(x1), "r"(x2), "r"(x3) : "memory");
    __builtin_unreachable();
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab) {
    ST = systab; BS = systab->BootServices;
    BS->SetWatchdogTimer(0, 0, 0, 0);
    say(u"HyenaOS boot loader\r\n");

    /* the partition we were started from, and its file system */
    EFI_LOADED_IMAGE *li; EFI_STATUS st;
    if ((st = BS->HandleProtocol(image, &LOADED_IMAGE_GUID, (void **)&li))) return fail(u"no loaded image", st);
    EFI_SIMPLE_FILE_SYSTEM *fs; EFI_FILE *root, *f;
    if ((st = BS->HandleProtocol(li->DeviceHandle, &SIMPLE_FS_GUID, (void **)&fs))) return fail(u"no file system", st);
    if ((st = fs->OpenVolume(fs, &root))) return fail(u"cannot open the volume", st);
    if ((st = root->Open(root, &f, KERNEL_PATH, EFI_FILE_MODE_READ, 0))) return fail(u"no \\hyenaos\\kernel.elf", st);

    /* read the whole kernel file */
    uint8_t infobuf[512]; UINTN isz = sizeof infobuf;
    if ((st = f->GetInfo(f, &FILE_INFO_GUID, &isz, infobuf))) return fail(u"cannot stat the kernel", st);
    UINTN ksize = ((EFI_FILE_INFO *)infobuf)->FileSize;
    uint8_t *kbuf;
    if ((st = BS->AllocatePool(EfiLoaderData, ksize, (void **)&kbuf))) return fail(u"out of memory", st);
    UINTN got = ksize;
    if ((st = f->Read(f, &got, kbuf)) || got != ksize) return fail(u"cannot read the kernel", st);
    f->Close(f);

    /* place its segments at their physical addresses */
    Elf64_Ehdr *eh = (Elf64_Ehdr *)kbuf;
    if (eh->ident[0] != 0x7f || eh->ident[1] != 'E' || eh->machine != 183) return fail(u"not an AArch64 ELF kernel", 0);
    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < eh->phnum; i++) {
        Elf64_Phdr *ph = (Elf64_Phdr *)(kbuf + eh->phoff + (uint64_t)i * eh->phentsize);
        if (ph->type != 1 || !ph->memsz) continue;                      /* PT_LOAD */
        uint64_t start = ph->paddr & ~0xfffull, end = (ph->paddr + ph->memsz + 0xfff) & ~0xfffull;
        if (start < lo) lo = start;
        if (end > hi) hi = end;
    }
    if (lo != LINK_PA) return fail(u"the kernel is not linked for 0x40200000", lo);
    uint64_t base = place_kernel(0x200000ull + (hi - lo));   /* the 2 MB below + the image */
    if (!base) return fail(u"no room in RAM for the kernel", hi - lo);
    uint64_t shift = base + 0x200000ull - lo;                 /* link address → load address */
    for (int i = 0; i < eh->phnum; i++) {
        Elf64_Phdr *ph = (Elf64_Phdr *)(kbuf + eh->phoff + (uint64_t)i * eh->phentsize);
        if (ph->type != 1 || !ph->memsz) continue;
        copy((void *)(ph->paddr + shift), kbuf + ph->offset, ph->filesz);
        zero((void *)(ph->paddr + shift + ph->filesz), ph->memsz - ph->filesz);
    }
    hi += shift;

    /* the device tree at the start of the 2 MB, the boot information after it */
    void *dtb = 0;
    for (UINTN i = 0; i < ST->NumberOfTableEntries; i++)
        if (guid_eq(&ST->ConfigurationTable[i].VendorGuid, &DTB_GUID)) dtb = ST->ConfigurationTable[i].VendorTable;
    /* ACPI: what real machines describe themselves with */
    void *rsdp = 0;
    for (UINTN i = 0; i < ST->NumberOfTableEntries; i++)
        if (guid_eq(&ST->ConfigurationTable[i].VendorGuid, &ACPI20_GUID)) rsdp = ST->ConfigurationTable[i].VendorTable;
    if (dtb && be32(dtb) != 0xd00dfeed) dtb = 0;
    if (!dtb && !rsdp) return fail(u"the firmware describes the machine neither with ACPI nor with a device tree", 0);
    uint32_t dtsize = dtb ? be32((uint8_t *)dtb + 4) : 0;
    if (dtsize > DTB_MAX) return fail(u"device tree too large", dtsize);
    if (dtb) {
        uint8_t *dtcopy;                                                /* the original may overlap */
        if ((st = BS->AllocatePool(EfiLoaderData, dtsize, (void **)&dtcopy))) return fail(u"out of memory", st);
        copy(dtcopy, dtb, dtsize);
        copy((void *)base, dtcopy, dtsize);
    }

    hyena_bootinfo_t *bi = (hyena_bootinfo_t *)(base + BOOTINFO_OFF);
    zero(bi, sizeof *bi);
    copy(bi->magic, "HYBOOT04", 8);
    bi->unix_time = firmware_time();
    bi->rsdp = (uint64_t)rsdp;
    find_framebuffer(bi);
    EFI_DEVICE_PATH *dp;
    if (!BS->HandleProtocol(li->DeviceHandle, &DEVICE_PATH_GUID, (void **)&dp))
        for (EFI_DEVICE_PATH *n = dp; !(n->Type == 0x7f && n->SubType == 0xff);
             n = (EFI_DEVICE_PATH *)((uint8_t *)n + (n->Length[0] | n->Length[1] << 8))) {
            if (n->Type == 4 && n->SubType == 1 && ((EFI_HARDDRIVE_DEVICE_PATH *)n)->SignatureType == 2)
                copy(bi->esp_guid, ((EFI_HARDDRIVE_DEVICE_PATH *)n)->Signature, 16);
            if ((n->Length[0] | n->Length[1] << 8) < 4) break;
        }

    say(u"Starting HyenaOS...\r\n");

    /* leave the firmware: the memory map key must be current, so the buffer is
     * allocated once (with room to spare) and the map only re-read */
    UINTN msize = 0, key, dsize; uint32_t dver;
    BS->GetMemoryMap(&msize, 0, &key, &dsize, &dver);
    UINTN cap = msize + 16 * dsize;
    EFI_MEMORY_DESCRIPTOR *map;
    if (BS->AllocatePool(EfiLoaderData, cap, (void **)&map)) return fail(u"out of memory", 0);
    for (int tries = 0; tries < 8; tries++) {
        msize = cap;
        if (BS->GetMemoryMap(&msize, map, &key, &dsize, &dver)) continue;
        usable_memory(bi, map, msize, dsize);                             /* no allocation: the key stays */
        if (BS->ExitBootServices(image, key) == EFI_SUCCESS)
            enter_kernel(eh->entry + shift, base, hi, dtb ? base : 0, base + BOOTINFO_OFF);
    }
    return fail(u"cannot leave the firmware", 0);
}
