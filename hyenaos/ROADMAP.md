# HyenaOS — Roadmap verso un OS moderno completo

> Documento operativo. Obiettivo dichiarato: trasformare HyenaOS da OS hobby a
> **prodotto commerciale**. Strategia: **VM-first** (QEMU/virtio ora, bare-metal
> dopo). Ogni pilastro è chiuso come milestone (M-number) nel `CHANGELOG.md` e
> verificato con `tools/regress.sh`. Principio di lavoro: **cercare online le
> best practice moderne e i design comprovati prima di implementare**, non
> limitarsi all'architettura esistente né a patch ad-hoc.

## Premessa onesta
La parità *piena* con un OS moderno è un lavoro da centinaia di anni-uomo. Ma ci
sono **soglie di prodotto credibile** molto prima: appliance/server → desktop.
Questa roadmap punta a raggiungere quelle soglie in ordine di dipendenza.

## Stato attuale (fondamenta già costruite)
- Kernel **higher-half** + direct map della RAM (M102); heap kernel **contiguo** (M106).
- **Software reale**: esegue binari Linux **musl statici** (M103); exec file grandi da FAT32 (M105).
- **Robustezza/init**: self-healing (respawn shell), reaper risorse / no memory leak (M104).
- **Sicurezza & multiutente** (M107): auth PBKDF2, account, login, uid/gid, root vs utenti, `/mnt/system` solo-root.
- Sottosistemi: PMM/VMM, FAT32 su IDE, virtio-gpu/VBE, rtl8139 + DHCP/TCP/DNS, WM/GUI, shell ricca, ELF/PE loader, ~40 syscall.

## I pilastri (in ordine di dipendenza)

### A — Modello di processo e concorrenza reale *(cuore del kernel)*  ← **IN CORSO**
- ✅ **A.1 (M117+M118)** — **thread POSIX funzionanti**: kstack Linux per-task, **user RSP per-task** (era global → clobberato dalla preemption futex, causa del fault), mmap per-processo, `clone(CLONE_VM)`+`futex`+`task_create_thread`, fs_base ripristinato in task_exit/kill. `pthreadtest` (4 thread + mutex + join) → counter=4000. Regressione 44/44.
- Thread kernel+utente, **pthreads/futex**, TLS.
- ✅ **A.3 (M121)** — `fork` **copy-on-write**: frame condivisi al fork, copia lazy su write-fault (`vmm_cow_fault`, refcount, PTE bit 9/10, `CR0.WP=1`). `cowtest` isola padre/figlio. fork+exec quasi gratis. Regressione 47/47.
- ✅ **A.4 (M122)** — **segnali POSIX** reali: `rt_sigaction`/delivery (rt_sigframe su stack utente)/`rt_sigreturn`, `sig_pending` per-task, Ctrl+C→SIGINT all'handler. `sigtest` verde. Regressione 48/48.
- `exec`/`wait` completi; signal: mask/SA_SIGINFO/default-actions da rifinire.
- **SMP** multi-core (APIC, per-CPU, locking).
- ✅ **A.7 (M126)** — **coda di attesa (TASK_BLOCKED)**: `task_block`/`task_wake` sostituiscono il polling `sti;hlt` in futex e pipe (niente tick sprecati). Regressione 50/50.
- Scheduler con priorità/fairness (CFS-like), preemption robusta.
- ✅ **A.2 (M119+M120)** — **`mmap` file-backed** (con MAP_FIXED) + LD_LIBRARY_PATH + **fix invalidazione TLB** (`invlpg` mancava in tutto il kernel): **dynamic linking multi-libreria affidabile** (`multitest`→`libfoo.so`, 5/5). Regressione 45/45.
- Demand paging, **page cache**, swap.
- ✅ **A.6 (M124+M125)** — **tabelle fd per-processo + pipe/dup2 + `wait4(-1)`**: modello I/O Unix (pool OFD refcount, tabella fd per-cr3), `pipe`/`dup`/`dup2`, pipe bloccanti, wait di figlio qualsiasi con semantica zombie. **Pipeline reali `cmd1|cmd2`** funzionanti (`echo|cat` 5/5). Regressione 50/50.
- IPC: unix socket, shared memory, message queue.
- *Sblocca:* software multi-thread reale, performance, isolamento. VM-compatibile.

### B — Storage e filesystem moderni  ← **PROSSIMO**
- **VFS** multi-FS + mount point (astrazione vnode/inode).
- Un vero FS con **permessi/owner/metadata** + **journaling** (ext2 → ext4-like).
- Block layer, partizioni **GPT**, driver **AHCI/SATA + NVMe**.
- Async I/O, integrazione page cache.
- *Sblocca:* **permessi file per-file** (metà mancante della sicurezza M107), integrità, dischi veri.

### C — Piattaforma userspace / ABI  ← **IN CORSO**
- ✅ **C.1 (M112)** — **busybox statico** gira: +`getdents64`/`getgroups`, syscall FS via VFS, fix argv completo (era ≤2 arg!). Decine di comandi Unix reali (echo/grep/wc/ls -la/cat/sha256sum/…) su FAT32+ext2.
- ✅ **C.4 (M116)** — **dynamic linking**: carica ELF dinamici via `ld-musl` (PT_INTERP, auxv AT_BASE/AT_PHDR, interprete ET_DYN a base). Software non-statico gira. Regressione 42/42.
- ⏳ superficie syscall ampia (~300+); più librerie `.so` (serve mmap file-backed per lib aggiuntive oltre libc).
- ✅ **C.2 (M113/M114)** — **`busybox sh`** interattiva + **`fork`/`execve`/`wait4`**: vero modello di processo Unix, la shell lancia comandi esterni come processi figli.
- ✅ **C.3 (M115)** — **PATH + symlink**: symlink ext2 (follow), `busybox --install` (symlink applet→busybox in /data/bin), PATH via envp. Si digita `ls`/`grep` senza path assoluto. Regressione 40/40.
- ⏳ **Init system** (servizi, dipendenze, logging); package manager + **repository**.
- *Sblocca:* ecosistema software, app di terzi. VM-compatibile.

### D — Rete completa
- TCP robusto (congestione, ritrasmissione, finestre), UDP/ICMP/**IPv6**, **socket BSD**, **TLS**, firewall.
- *Sblocca:* app di rete reali e sicure.

### E — Bare-metal e hardware moderno *(il pilastro più grande)*
- **UEFI** boot, **ACPI** (power/thermal/enumerazione), secure boot.
- Driver: **GPU accelerato** (KMS, GL/Vulkan), **USB** completo, audio, **wifi**, **power management** (suspend/resume), driver model/hotplug.
- *Sblocca:* gira su PC veri, non solo VM.

### F — Grafica e desktop
- Display server **compositing** (Wayland-like) + accelerazione GPU.
- Toolkit widget, **font/Unicode/HiDPI**, DE completo.
- App: browser, file manager, media, office.
- *Sblocca:* esperienza desktop per utente finale.

### G — Sicurezza avanzata
- Permessi/**ACL/capabilities**, **sandboxing** (namespaces/cgroups → container).
- MAC (SELinux-like), **disk encryption**, ASLR/W^X/KASLR, keyring.

### H — Gestione & affidabilità
- Logging (journald-like), **aggiornamenti OS con rollback**, snapshot/backup, crash handling/kdump, monitoring.

### I — i18n, accessibilità, ecosistema dev
- Unicode/locale/IME, accessibilità; **toolchain self-hosted**, debugging (ptrace/gdb), SDK/docs.

## Soglie di prodotto
| Traguardo | Pilastri | Ordine di grandezza |
|---|---|---|
| Appliance/server headless | A(parz.) + B + C(parz.) + D | mesi → ~1 anno |
| Desktop usabile | + E + F | anni |
| Parità piena desktop | tutti, a fondo | non realistico a breve |

## Sequenza di esecuzione
1. ✅ **B — VFS + FS con permessi (ext2)** — COMPLETO (M108–M111). Chiude la sicurezza multiutente di M107.
2. **A — modello processi reale** (thread, CoW, `mmap`, più syscall).
3. **C — dynamic linking + libc + init/servizi** (target busybox dinamica).
4. **D — rete solida**; poi **E/F** (bare-metal + desktop) uscendo dalla fase VM-first.
5. **G/H/I** come hardening in parallelo.

## Pilastro B — piano di dettaglio (milestone)
- **B.1** — ✅ **FATTO (M108)** — Driver **ext2 read-only** (`kernel/ext2.c`): mount da disco IDE slave, superblock/inode/directory/file (diretti+indiretti), metadata (mode/uid/gid/size). Comandi `ext2ls`/`ext2cat`; `make ext2.img`. Regressione 23/23.
- **B.3** — ✅ **FATTO (M109)** — ext2 **write**: alloc blocchi/inode (bitmap), create file/dir, dir entry, `ext2write`/`ext2mkdir`. Validato con `e2fsck` (CLEAN). Limite: blocchi diretti (≤12).
- **B.4** — ✅ **FATTO (M110)** — **Enforcement permessi**: `perm_ok` (owner/group/other, root bypass) su read/ls/write; `ext2_chmod`/`ext2_chown` + comandi. Regressione 28/28.
- **B.2** — ✅ **FATTO (M111)** — VFS unificato: mount table + dispatch (`kernel/vfs2.c`); FAT32 su `/mnt`, ext2 su `/data`; `ls`/`cat`/`cd` trasparenti su entrambi. Regressione 31/31. **→ Pilastro B completo.**
- **B.5** — (stretch) journaling/crash-consistency o driver **AHCI/NVMe**; blocchi indiretti in scrittura.
