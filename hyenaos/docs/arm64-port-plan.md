# HyenaOS — Piano di port ad ARM64 (AArch64)

## STATO (checkpoint) — fatto / prossimo

**FATTO** (tutto committato e verificato nativo su HVF, `kernel/arch/arm64/`):
- **Kernel core**: M-ARM.1 boot EL1+UART · M-ARM.2 MMU · M-ARM.3 eccezioni/GIC/timer ·
  M-ARM.4 multitasking preemptivo · M-ARM.5 userspace EL0+syscall svc+ELF loader.
- **Driver virtio** (transport virtio-mmio legacy v1): M-ARM.6 blk · M-ARM.7 net (ARP) ·
  M-ARM.8 gpu (framebuffer a schermo) · M-ARM.8b input (tastiera/mouse).
- **Sottosistemi C portati** (recompile + thin shim): M-ARM.9 **ext2.c** reale ·
  M-ARM.10 **fat32.c** reale (via `blk_shim.c` → virtio-blk).
- Smoke completo su HVF: MMU·TIMER·BLK·FS(ext2)·NET·GPU·input·USER tutti OK in un boot.

**Come si esegue**: `make arm64` poi `make run-arm64-hvf` (nativo) o `run-arm64-tcg`.
Serve `-m 2048` + i `-device virtio-{blk,net,gpu,keyboard}-device` (già nei target;
dischi di test `ext2.img`/`disk.img`). Il `main` dimostrativo è `arch/arm64/hello.c`.

**PROSSIMO — HAL refactor per net/wm/shell** (bloccante): a differenza dei filesystem
(interfaccia a blocchi già astratta via `ata_read`), `net.c`/`wm.c`/`shell.c` sono
**saldati all'hardware x86 nello stesso file** (`io.h` inb/outb, CMOS RTC, `v2p` DMA,
registri rtl8139/fb). Vanno portati con **`#ifdef` dual-arch** dentro quei file (o meglio
estraendo prima gli header arch-specifici in `arch/x86_64/` vs `arch/arm64/`), **verificando
sempre che il build x86 continui a compilare**. Confine NIC di `net.c`: sostituire
`rtl8139_tx`→`virtio_net_tx`, `net_poll`→loop `virtio_net_rx`+`dispatch_eth`,
`rtl8139_init`→`virtio_net_init`+MAC in `g_net_mac`; shim `timer_ticks`/`v2p`.
Poi: WM su virtio-gpu+input, shell, litehtml/BearSSL (userspace aarch64), infine
un `kmain` ARM che inizializza tutto e **rimozione di x86**.

## Perché
HyenaOS è x86-64. Sul Mac (Apple Silicon = ARM64) non esiste virtualizzazione hardware
per guest x86 → QEMU **emula** ogni istruzione (TCG) → ~10× lento. Portando HyenaOS ad
**ARM64**, l'architettura del guest combacia con quella del Mac → **HVF** fa girare le
istruzioni sui core reali → **quasi nativo**. In più HyenaOS diventa eseguibile su tutto
l'hardware ARM (Raspberry Pi, server ARM, Apple).

Fonti: [QEMU virt](https://qemu-project.gitlab.io/qemu/system/arm/virt.html),
[QEMU AArch64 Virt Bare Bones (OSDev)](https://wiki.osdev.org/QEMU_AArch64_Virt_Bare_Bones),
[AArch64 GIC & timer](https://lowenware.com/blog/aarch64-gic-and-timer-interrupt/),
[HVF su aarch64-darwin](https://mstone.info/posts/qemu-aarch64-hvf-20210831/),
[Apple VMApple/VZ](https://www.qemu.org/docs/master/system/arm/vmapple.html).

## Strategia
- **VM-first**, target di sviluppo: `qemu-system-aarch64 -M virt -accel hvf -cpu host -kernel hyenaos-arm64.elf`
  → HVF nativo sul Mac, boot ELF diretto (entry a EL1), senza la complessità UEFI. Apple
  Virtualization.framework "nativa" (via VZEFIBootLoader/UEFI) è un target successivo.
- **Device model = virtio** (net/blk/gpu/input) su **PCIe ECAM** — è ciò che offrono sia QEMU
  virt sia Apple VZ. Abbandoniamo i device legacy x86 (rtl8139, IDE, PS/2, 8259 PIC, 8253 PIT,
  CF8/CFC).
- **Approccio consigliato: HAL incrementale (dual-arch), NON un port "usa e getta".**
  Si introduce `kernel/arch/x86_64/` e `kernel/arch/arm64/` con un'interfaccia sottile
  (`arch_*`), si sposta il codice x86 dietro l'interfaccia **senza cambiare comportamento**
  (x86 resta verde a ogni passo), poi si aggiunge il backend arm64. Così l'OS **non si rompe
  mai** durante il port e alla fine supporta **entrambe** le architetture (come Linux).

---

## Cosa RESTA invariato (C portabile — la buona notizia)
Circa l'85% del kernel e il 100% dello userspace:
- Stack TCP/IP (`net.c` **meno** il driver NIC), DNS, socket layer (`linux_compat.c` logica alta)
- Filesystem: `ext2.c`, `fat32.c`, `vfs.c`
- Display server / window manager `wm.c` (pura logica su pixel), `fb.c` (logica di composizione)
- Scheduler `sched.c` (**meno** il context-switch asm), shell, editor, sysmon, auth, crypto
- Tutte le app userspace + BearSSL + litehtml → si **ricompilano** con toolchain `aarch64-linux-musl`

## Cosa si RISCRIVE (inventario reale dallo scan)
- **2 file asm** (`gdt_flush.asm`, `isr_stubs.asm`) → asm ARM64
- **117 usi di port I/O** (`inb/outb`) in 12 file → MMIO
- **MSR/CR/istruzioni x86** in 8 file → system register ARM64
- **Boot multiboot2** (`kmain(mbi)`) → entry ARM64 (DTB in x0)
- **Driver legacy** → virtio

---

## I pezzi, per layer

### Layer 0 — Toolchain & scaffolding
- Toolchain `aarch64-linux-musl-gcc/g++` (kernel freestanding + userspace).
- `linker-arm64.ld` (carico a 0x40000000, higher-half via TTBR1).
- Refactor in `arch/x86_64/` + `arch/arm64/` con interfaccia `arch.h`
  (`arch_init`, `mmu_*`, `irq_*`, `timer_*`, `ctx_switch`, `io_*`, `cpu_halt`…).
- Makefile: variabile `ARCH` (x86_64|arm64), selezione sorgenti/toolchain.

### Layer 1 — Core CPU (la parte difficile e fondativa)
| Pezzo | Da (x86) | A (ARM64) |
|-------|----------|-----------|
| **Boot/entry** `boot.S` | multiboot2, `kmain(mbi)` | entry a EL1 (drop da EL2 se serve), stack, azzera BSS, MMU iniziale, `kmain(dtb)` |
| **MMU/paging** `vmm.c` | PML4/PDPT, CR3, formato PTE x86 | translation table 4KB, TTBR0 (user)/TTBR1 (kernel), MAIR/TCR/SCTLR, `TLBI`, bit PTE ARM |
| **Eccezioni/IRQ** `idt.c`+`isr_stubs.asm` | IDT + stub `iretq` | tabella `VBAR_EL1` (16 entry sync/IRQ/FIQ/SError), decode `ESR_EL1`, `eret` |
| **GDT/TSS** `gdt.c`+`gdt_flush.asm` | segmentazione | **eliminati** (ARM64 non ha segmentazione) |
| **Context switch** `sched.c` | pushall/iretq | salva/ripristina x0-x30, sp, ELR, SPSR |
| **Syscall** `linux_compat.c` entry | `syscall`/LSTAR, rax=nr | `svc #0` → sync exception, ABI aarch64 (x8=nr, x0-x5), **tabella syscall aarch64** (numeri diversi!) |
| **Ops basse** `io.h` | inb/outb, rdmsr, cr*, sti/cli, hlt, cpuid | MMIO r/w, `MRS/MSR`, SCTLR/TTBR/TCR, `DAIF`, `wfi`, ID regs |

### Layer 2 — Interrupt controller & timer
- **GIC** (GICv2/v3: distributor + CPU interface) sostituisce l'8259 PIC.
- **ARM generic timer** (`CNTP_TVAL_EL0`/`CNTP_CTL_EL0`, IRQ 30) sostituisce il PIT (100 Hz per lo scheduler).

### Layer 3 — Driver (legacy x86 → virtio, MMIO)
| Driver | Oggi | Domani |
|--------|------|--------|
| PCI `pci.c` | CF8/CFC (port I/O) | **PCIe ECAM** (config MMIO) |
| Seriale `serial.c` | COM1 0x3F8 | **PL011 UART** @ 0x09000000 |
| Rete `net.c` (NIC) | rtl8139 | **virtio-net** (stack TCP/IP invariato) |
| Blocco `ata.c` | IDE PIO | **virtio-blk** (FS invariato) |
| GPU `virtgpu.c` | virtio-gpu (x86 transport) | **adattare** transport a ECAM/MMIO (grosso riuso) |
| Input `mouse.c`+kbd | PS/2 | **virtio-input** (mouse+tastiera) |
| audio/usb | port I/O | **rimandati** (non su virt) |

### Layer 4 — Userspace
- Ricompilare app + BearSSL + litehtml con `aarch64-linux-musl` (C/C++ portabile).
- `elf.c`: caricare ELF **EM_AARCH64** (rilocazioni/entry ARM64).
- Mappare i **numeri di syscall aarch64** nel dispatch del kernel.

---

## Milestone sequenziali (ognuna verificabile, x86 resta verde)
1. **M-ARM.0** — scaffolding HAL: `arch/x86_64` estratto, x86 ancora verde (nessun cambiamento funzionale).
2. **M-ARM.1** — *proof of life*: boot su `-M virt -accel hvf`, MMU on a EL1, "hello" su PL011 UART.
3. **M-ARM.2** — eccezioni/`VBAR_EL1` + GIC + generic timer → tick scheduler.
4. **M-ARM.3** — context switch + multitasking kernel.
5. **M-ARM.4** — syscall `svc` + ELF aarch64 + primo processo userspace (`hello`).
6. **M-ARM.5** — virtio-blk + FS → monta il disco dati.
7. **M-ARM.6** — virtio-gpu + input → desktop/WM a schermo.
8. **M-ARM.7** — virtio-net → stack TCP/IP, HTTPS.
9. **M-ARM.8** — parità funzionale: browser litehtml gira **veloce** (HVF nativo) sul Mac.

## Stima sforzo (single dev, VM-first)
- Layer 0-1 (core CPU/MMU/eccezioni/syscall): **3-6 settimane** — la parte "si brucia facile", bring-up delicato.
- Layer 2 (GIC/timer): **1-2 settimane**.
- Layer 3 (virtio + ECAM + PL011): **3-5 settimane**.
- Layer 4 (userspace/ELF/syscall map): **1-2 settimane**.
- **Totale ~2-4 mesi**, con x86 sempre funzionante grazie al HAL.

## Rischi & note
- Bring-up EL1/MMU è difficile da debuggare (niente output finché UART non parla) — mitigato da
  QEMU virt ben documentato + `-d int,mmu` e il fatto che partiamo con HVF disattivabile (TCG per debug).
- Il **valore unico del port** è "veloce **sul Mac**" + hardware ARM. Se serve solo velocità di test
  subito e a costo zero: **x86 + KVM su VM cloud** dà la stessa velocità senza scrivere codice.
- ARM64 richiederebbe poi emulazione per girare su **hardware x86** (problema speculare) — risolto a
  regime dal dual-arch (HAL) che qui è la scelta consigliata.

## Primo passo proposto
**M-ARM.0 + M-ARM.1**: estrarre l'HAL (x86 resta verde) e portare un kernel minimale che booti su
`qemu-system-aarch64 -M virt -accel hvf` fino a "hello" su UART con MMU attiva — la prova che il
percorso veloce sul Mac funziona. Da lì si sale milestone per milestone.
