# HyenaOS — Master Plan (ARM64)

> Living document. Goal: turn HyenaOS into a **complete, modern desktop OS** for
> ARM64 (QEMU `virt` + HVF on Apple Silicon first), with a macOS-quality
> interface and the ability to run Linux and Windows programs.
>
> Rules of the road:
> - **ARM64 only.** The x86-64 tree is legacy and is not kept building.
> - **No shortcuts.** Each milestone is done properly (real data structures, real
>   error handling, no demo-only code paths) and verified before moving on.
> - **English** for code, identifiers, comments and docs.
> - **Headless testing only**: `tools/arm-vm.sh` (QEMU `-display none`, monitor/QMP
>   sockets, screendump). No window ever opens on the host.
> - Progress screenshots go to `~/Downloads/HyenaOS-progress/`.
> - Research established designs before implementing (Linux, Wayland, macOS HIG,
>   OSDev, papers), instead of inventing ad-hoc mechanisms.

---

## Where we are (Nov 2026)

Done on ARM64 (see `CHANGELOG.md`, M-ARM.1 … M-ARM.18):
- Boot at EL1, MMU (1 GB identity blocks), GICv2, virtual timer, preemptive
  round-robin scheduler with FP/SIMD context save.
- EL0 userspace, Linux aarch64 syscall subset, static musl ELF loader.
- virtio-mmio drivers: blk, net, gpu (2D), input.
- Ported C subsystems: ext2 (read-only), fat32, TCP/IP + DHCP + DNS, socket layer,
  BearSSL HTTPS, litehtml browser rendering real pages.
- Legacy window manager (`kernel/wm.c`) and kernel shell (`kernel/shell.c`).

Known structural limits (the reasons for Part 1):
- ~~One address space for everything~~ — fixed in M-ARM.25 (per-process TTBR0 +
  ASID, demand paging at 2 MB granularity; 4 KB pages, COW and fork remain).
- Static memory arenas instead of a real physical/virtual memory manager.
- Busy-waiting I/O, no wait queues, no blocking syscalls in the proper sense.
- `hello.c` is a demo-style boot sequence, not a real `kmain`.
- ext2 is read-only; no unified VFS for userspace; no `/proc`, `/dev`, `/tmp`.

Done since (CHANGELOG M-ARM.27 … M-ARM.30): upper-half kernel, 4 KB paging with
VMAs and demand paging (1.3), frame allocator + DTB memory (1.1/1.2), Unix process
model with fork/exec/wait/signals (1.5), unified file layer, pipes, tty, /proc and
root-mounted ext2 (1.6), ~90 Linux syscalls — Alpine's busybox runs unmodified.
Next: COW fork, threads (clone CLONE_VM + futex), signal delivery with handlers,
ext2 unlink/rename, AF_UNIX, dynamic linking (3.2).

Done since (CHANGELOG M-ARM.31 … M-ARM.34): threads + futex + real signal
frames (1.5), ext2 namespace operations (1.6), dynamic linking and an Alpine
minirootfs system disk with working `apk` (3.2), a Linux-like /proc with CPU
accounting, terminal keyboard/charset fidelity.  Python 3.12 and htop run.
Done since (M-ARM.35/36): epoll/eventfd/timerfd/signalfd, AF_UNIX with
descriptor passing, event-driven wake-ups, netd, copy-on-write fork.
Done since (M-ARM.37/38): shared memory (memfd, /dev/shm, MAP_SHARED), the
Wayland compositor bridge `hyena-wl`, pseudo-terminals.  foot runs.
Done since (M-ARM.39/40): GTK3 apps; `/dev/wm` v3 (frameless/popup/
translucent windows, interactive move/resize, window ops, client cursors),
menus as separate windows, a system clipboard shared with Wayland apps,
Terminal mouse selection; a page cache (inode-keyed, read-ahead, kept after
close) over an ext2 block cache, which made file I/O and exec 10–100× faster;
a kernel log ring (`dmesg`), a serial-console shell, faster test tooling.
Done since (M-ARM.41): Firefox runs and renders real sites — a new TCP stack
(kernel/tcp.c), per-socket UDP, targeted futex wake-ups, Linux epoll ET
semantics, MADV_DONTNEED, record locks, 1024 threads.
Next: the desktop session as a real user (uid 1000, a privilege prompt for
admin tasks: Firefox refuses root in a user's $HOME), real `mprotect` and
guard pages, file-backed MAP_SHARED (SQLite WAL across processes), TCP window
scaling (HTTPS downloads are capped near 0.5 MB/s by the 64 KB window),
seccomp/namespaces for Firefox's sandbox, SDL apps, then Wine (3.4).

Done in Phase A (see CHANGELOG M-ARM.19 … M-ARM.26):
- Desktop rewrite (Part 2.1–2.5), per-process address spaces (the core of 1.3,
  with 2 MB demand-allocated blocks), basic task states/sleep/yield (part of 1.4),
  DOOM and the browser running concurrently.

Earlier notes for Part 2.1/2.2:
- Interrupt-driven multi-device virtio-input (keyboard + absolute tablet), full
  key translation (Cmd shortcuts, arrows, modifiers), software cursor as a
  presenter overlay.
- Single presentation point (`fb_present`): damage-rect copy + partial
  virtio-gpu transfer (no more 8 MB uploads per change).
- `gfx` library: surfaces + clipping, AA rounded rects/circles/lines, analytic
  soft shadows, glass blur, UTF-8 text from Inter / JetBrains Mono atlases.

---

## Part 1 — Kernel foundations

Everything above the kernel (multiple apps, Linux compatibility, Wine) depends on
these. They are done in this order because each one builds on the previous.

### 1.1 Real boot path (`kmain`)
- Replace `hello.c` with `kernel/arch/arm64/kmain.c`: parse the **DTB** (memory
  size, virtio-mmio slots, GIC, timer, PL011, PL031 RTC) instead of hardcoding.
- Kernel log ring buffer (`klog`) mirrored to PL011; `dmesg`-style access.
- Panic handler with register dump + symbolized backtrace (frame pointers).
- Init order: CPU → memory → interrupts → timers → scheduler → drivers → VFS →
  init process.
- Verify: boots with 1/2/4 GB RAM and reports the right sizes; panic test prints
  a readable backtrace.

### 1.2 Physical memory
- Buddy allocator over all RAM reported by the DTB (reserve kernel image, DTB,
  framebuffer). Per-page metadata (`struct page`: refcount, flags).
- Kernel heap: slab/size-class allocator on top of the buddy allocator
  (replaces the 48 MB static arena and the fixed frame pool).
  Now (M-ARM.47): a first-fit heap with O(1) two-way coalescing and always-on
  corruption checks — header magic, 16-byte red zones, poisoned free memory
  (0x6B) checked when reused, double/invalid kfree detection — each report
  naming the last allocator/freer and a backtrace (the kernel is built with
  frame pointers).  The first-fit search is still O(n): size classes next.
- SMP: the kernel runs on one CPU (QEMU `-smp 1`); multi-core needs per-CPU
  run queues, spinlocks instead of IRQ masking, and TLB shootdowns.  Wine and
  Firefox are the workloads that would gain most.
- Verify: allocator stress test (random alloc/free, fragmentation, leak check).

### 1.3 Virtual memory
- 4 KB granule page tables, 48-bit VA. Kernel in the **upper half (TTBR1)**,
  user processes in the lower half (**TTBR0 per process, ASID-tagged**).
- Proper attributes: device vs normal memory, XN/PXN, AP bits, user/kernel split.
- `mm_struct` with VMAs: mmap (anon + file), munmap, mprotect, brk, MAP_FIXED,
  guard pages, demand paging, **copy-on-write** (for fork).
- Safe user memory access (`copy_from_user`/`copy_to_user` with fault fixups).
- Verify: two programs linked at the same address run concurrently; a user
  process touching kernel memory gets SIGSEGV instead of crashing the kernel.

### 1.4 Scheduler and synchronization
- Task struct with states, wait queues, sleep/wakeup, timeouts.
- Priority-based scheduling (CFS-like virtual runtime or simple MLFQ), idle task
  with WFI, voluntary `yield`, tickless-friendly timer interface.
- Spinlocks with IRQ save/restore, mutexes, semaphores; all subsystems converted
  from busy-waiting to blocking.
- (Later) SMP: secondary cores via PSCI, per-CPU run queues.
- Verify: an idle system uses ~0% CPU on the host; I/O-bound tasks don't starve
  the UI.

### 1.4b Limits — sized like Linux ✅ (M-ARM.46)
Values follow Linux's defaults instead of fixed small tables
([threads.h](https://code.woboq.org/linux/linux/include/linux/threads.h.html),
[Shadow's tuning guide](https://shadow.github.io/docs/guide/system_configuration.html)):

| Limit | HyenaOS | Linux |
|---|---|---|
| kernel stack | 32 KB (measured peak ~10 KB, `/proc/sys/kernel/hyena_stack_peak`) | 16 KB |
| threads-max | RAM / (8 × stack), ≤ 32768 (16384 with 4 GB) | RAM / (8 × stack) |
| pid_max | 4194304, wraps to 300 skipping ids in use | 32768 default, 4194304 max |
| RLIMIT_NOFILE | 1024 soft / 4096 hard, ≤ nr_open 1048576; tables grow on demand | same |
| RLIMIT_NPROC, SIGPENDING | threads-max / 2 | same |
| ASIDs | 16-bit when the CPU has them | same |
| ext2 directory | up to double-indirect blocks (~4 GB) | ext4: ~unlimited |

Next: free the kernel stacks of dead tasks under memory pressure; a guard page
below each stack; ASID roll-over for 8-bit hardware.

### 1.5 Process model (POSIX)
- `fork`/`clone`, `execve`, `wait4`, `exit_group`, process groups, sessions.
- File descriptor tables (dup/dup2/dup3, CLOEXEC), pipes, `poll`/`epoll`,
  `eventfd`, signals with proper delivery and `rt_sigreturn`.
- Threads: `clone(CLONE_VM|CLONE_THREAD…)`, futex, TLS (`TPIDR_EL0`).
- PTYs (`/dev/ptmx`, `/dev/pts/N`) so the terminal can run a real shell.
- Verify: busybox `sh` runs pipelines, job control and Ctrl+C; pthread tests pass.

### 1.6 VFS and filesystems
- Unified VFS: inodes, dentries, mount table, path walk with permissions,
  file operations table per filesystem.
- ext2 **read-write** (block allocation, directories, truncate), later ext4
  read support; tmpfs; devfs (`/dev/null`, `zero`, `random`, `tty`, `fb0`,
  `input/event*`, `wm`); procfs (`/proc/self`, `cpuinfo`, `meminfo`, `mounts`).
- Page cache ✅ (M-ARM.40): per-inode 4 KB pages, read-ahead of contiguous
  blocks, kept after close (LRU, a quarter of free memory, reclaimed when
  allocations fail), coherent with renames, links and name-based writers; an
  8-way block cache under ext2 for metadata.  Next: map cache pages directly
  into processes (shared text, MAP_SHARED files) instead of copying.
- Verify: create/edit/delete files survive reboot; `ls -l /proc/self/` works.

### 1.7 Block layer and drivers
- virtio-blk with interrupts and a request queue; multiple disks.  (Requests
  are still synchronous with IRQs masked, ~0.6 ms each: the caches above hide
  most of them.  A request is never abandoned while the device owns it — M-ARM.46
  fixed a desync that made completions arrive one request late under load.)
- Extended attributes (xattrs): not supported on our ext2 (EOPNOTSUPP), so
  file capabilities (`setcap`, e.g. gst-ptp-helper) are lost.
- virtio-net with interrupts (no polling loops).
- PL031 RTC for the wall clock (no more hardcoded date).
- virtio-sound (later), virtio-rng for entropy.

### 1.8 Networking for userspace
✅ (M-ARM.41) TCP rewritten in `kernel/tcp.c` (servers, retransmission,
windows, loopback, 256 connections), per-socket UDP with datagram queues.
Next: window scaling and SACK, IPv6, a loopback interface for UDP/TCP that
does not depend on the NIC being up.
- Socket layer as a proper VFS-backed file type: TCP/UDP, non-blocking sockets,
  `poll`, loopback interface, **AF_UNIX** sockets (needed by display protocols,
  D-Bus-like IPC, many programs).

---

## Part 2 — Graphics stack and desktop (UI/UX)

Target look & feel: macOS-class polish — translucent menu bar and dock, soft
shadows, rounded windows, smooth animations, crisp anti-aliased typography.

### 2.1 Display pipeline ✅ (foundation) → refine
- ✅ Damage tracking + single presentation point + partial GPU transfers.
- ✅ Cursor as overlay.
- Frame pacing: present at most 60 Hz, coalescing damage.
- Later: virtio-gpu hardware cursor plane, HiDPI scale factor (2×) end to end.

### 2.2 `gfx` 2D library ✅ (foundation) → refine
- ✅ Surfaces, clipping, AA shapes, shadows, glass blur, UTF-8 text, image blits.
- Kerning, icon mipmaps (area downscale), dashed/rounded strokes, gradients
  in any direction, text layout helpers (wrap, align, baseline).
- Same library compiled for userspace (`libhyenagfx`) so apps match the system.

### 2.3 Compositor / window manager (rewrite of `kernel/wm.c`)
- Every window owns a **surface** (its own pixel buffer); the compositor paints
  wallpaper → windows (shadow + rounded body) → shell chrome → overlays, only
  inside damaged regions.
- Window states: normal, minimized, maximized, snapped (left/right halves),
  full screen. Resize from all edges/corners, drag from the title bar.
- Focus model, z-order, keyboard shortcuts (Cmd+Tab, Cmd+W/Q/M/N, Cmd+Space,
  Cmd+←/→/↑/↓, F3 Mission Control, F4 Launchpad).
- Animations driven by a frame clock: window open/close (scale + fade),
  minimize to the dock, Launchpad/Mission Control transitions, dock bounce.
- Mission Control: live thumbnails of every window, click to focus.
- Architecture note: the compositor lives in the kernel for now (no process
  isolation yet). It is written against `gfx` surfaces and a narrow input/output
  interface so it can move to a userspace **window server** once Part 1.5 lands.

### 2.4 Desktop shell
- **Menu bar**: Hyena menu (About, System Settings, Lock, Restart, Shut Down),
  bold app name, app menus with dropdowns, status items (network, volume,
  Control Center, Spotlight), date and time.
- **Dock**: glass background, icons with magnification, tooltips, running
  indicators, launch bounce, separator + Trash, drag to reorder (later).
- **Launchpad**: blurred full-screen grid with search.
- **Spotlight**: centered search panel (apps, files, calculator, settings).
- **Control Center**: Wi-Fi/network, Bluetooth placeholder, Focus, display
  brightness, sound, dark-mode toggle.
- **Notifications**: banners top-right + Notification Center.
- Context menus, desktop with volume/file icons, boot splash, **lock/login
  screen** (blurred wallpaper, big clock, user avatar, password field).
- Built-in dialogs: About HyenaOS, alerts.

### 2.5 Theming and assets
- Light/dark appearance, accent colors, generated original wallpapers and icons
  (`tools/gen_assets.py`), fonts: Inter (UI) + JetBrains Mono (terminal), both OFL.

### 2.6 Display protocol v2 (`/dev/wm` → later a socket)
- Shared buffers with damage regions, window resize negotiation, titles, app
  identity (icon/name for the dock and menu bar), multiple windows per client,
  cursor shapes, clipboard, drag & drop, global menu export.
- Backward compatible with the current `hyenawm.h` client API during migration.

### 2.7 Native UI toolkit (`libhyenaui`)
- Widgets: button, toggle, slider, text field (with selection/clipboard), list,
  table, scroll view, tabs, split view, sidebar, toolbar, sheet/alert.
- Layout (stack/flex), theming (light/dark), accessibility-friendly sizes.

### 2.8 Apps ✅ (M-ARM.49): deepin's, plus an app registry
- Decision: the system apps are **deepin 25's** (official arm64 packages, GPL),
  not home-made ones: File Manager, Text Editor, Image Viewer, Album, Music,
  Movie, Document Viewer, Archive Manager, Draw, Calculator, System Monitor,
  Terminal.  They are glibc/Qt 6/DTK programs living next to Alpine's musl
  userland (Debian multiarch paths); `hyena-deb` installs them (dependency
  resolution, Release/SHA256 checks, never overwriting Alpine's files).
- ✅ Registry of applications in the window server (`kernel/wm/apps.c`):
  freedesktop desktop entries (system and user dirs, re-read when they change),
  icon themes (bloom → hicolor → Adwaita → pixmaps; SVG through nanosvg with
  `<use>` expansion), Launchpad (sorted, paged), Spotlight (ranked by name,
  id, keywords), Dock (pinned apps saved in ~/.config/hyenaos/dock + running
  ones; Open / Show All Windows / Keep in / Remove from Dock / Quit), windows
  matched to apps by Wayland app_id / X11 WM_CLASS / executable.
- ✅ DTK windows keep their own title bar; the WM adds shadow and blurs the
  backdrop of translucent parts (WMF_BLUR).
- Session services: D-Bus session bus at login (deepin's apps start through
  D-Bus activation), /etc/machine-id.
- ✅ (M-ARM.50) System Settings and App Store (Python + GTK 4/libadwaita,
  `userland/hyena-settings`, `userland/hyena-store`) over `hyena-admind`, a
  root service for privileged operations (SO_PEERCRED + the user's password,
  wheel group, 5-minute grace, no shell, strict package-name pattern).
  deepin's own dde-control-center is not used: it configures deepin's
  desktop through dde-daemon, which HyenaOS does not run — ours controls the
  HyenaOS desktop (~/.config/hyenaos/settings, applied by the window server).
  XPM icons; Dock drag-to-reorder and drag-out removal.
- ✅ CSPRNG (kernel/arch/arm64/random.c): BLAKE2s pool, ChaCha20 with fast
  key erasure, seeded from the DTB rng-seed, virtio-rng, RNDR and IRQ timing;
  random TCP ISNs and ephemeral ports.  ✅ inotify (inotify.c).
- ✅ (M-ARM.51) Traffic lights on every window: `hyena-dtk` (Qt generic
  plugin + Qt Quick part) restyles deepin's widget and QML apps; DTK windows
  are frameless (xdg-decoration dropped). hyena-wl input regions (Firefox's
  pointer input).
- ✅ (M-ARM.51) System D-Bus with `hyena-logind` (login1: sessions, seat,
  inhibitors, lock, power; timedate1 read-only); reboot(2).
- ✅ (M-ARM.52) UEFI boot loader, GPT disks, block devices, and an installer
  (installation medium + Install HyenaOS window + hyena-install). Tested in
  QEMU.
- ✅ (M-ARM.53) Towards physical machines: the UEFI framebuffer, ACPI
  (MADT/GTDT/SPCR/MCFG), GICv3, PCI Express, NVMe.
- ✅ (M-ARM.54) USB (xHCI: HID keyboards/mice/tablets, mass storage,
  hot-plug), a kernel that runs anywhere in RAM and from EL2, Intel
  e1000/e1000e. Runs and installs on QEMU's SBSA reference board.
- Next for real hardware: interrupts through the GIC ITS (MSI) instead of
  polling, USB hubs, more network cards (igb/i210, Realtek), AHCI, several
  CPU cores (PSCI), then a first physical SystemReady board.
- Next: localized desktop-entry names, app updates in the App Store, the
  kernel's own registry rescans driven by fsnotify instead of a 2 s stat;
  `/proc/<pid>/environ`; real permissions in `/proc/<pid>/maps`; an icon for
  Windows programs; udisks with real devices.

---

## Part 3 — Running programs of every kind

Realistic strategy: be an excellent **Linux aarch64 ABI** host, then stand on
proven open-source compatibility layers instead of rewriting them.

### 3.1 Linux aarch64, static (musl) — harden what exists
- Syscall coverage driven by real programs (strace-like syscall log in klog).

### 3.2 Linux aarch64, dynamic (musl and glibc) — musl part ✅ (M-ARM.33)
- ✅ `PT_INTERP` + dynamic loader, shared libraries, full auxv (AT_HWCAP, AT_BASE,
  AT_ENTRY, AT_SECURE…), vDSO for time.
- ✅ Root filesystem based on **Alpine Linux aarch64 minirootfs** (musl) → `apk`
  packages become installable: coreutils, bash, python, gcc, git… (python3 and
  htop verified; vDSO still missing)
- Then a glibc-based userland (Debian arm64 rootfs) for broader binary support.
- Target: ~250 syscalls implemented correctly; run Python, GCC, git, SQLite.

### 3.3 Linux GUI programs — Wayland bridge ✅ (M-ARM.38), GTK ✅ (M-ARM.39), Firefox ✅ (M-ARM.41)
- Implement a **Wayland** server subset (wl_compositor, wl_shm, xdg_shell,
  wl_seat, wl_output) bridged to the HyenaOS compositor → SDL2/GTK/Qt apps.
- X11 ✅ (M-ARM.46): Xwayland rootless started by hyena-wl, whose X window
  manager (`userland/hyena-wl/xwm.c`) makes X windows HyenaOS windows (titles,
  traffic lights, menus as popups, full screen, clipboard ↔ system).  Next:
  drag and drop between X and Wayland; install Xwayland in the system image.

### 3.4 Windows programs
- Path: run **Wine (arm64 build)** on the Linux ABI + Wayland/X11 layer. This is
  how Windows apps run on Linux/ARM in practice (Wine supports ARM64EC/ARM64).
  Status ✅ (M-ARM.47): Alpine's wine-staging 11.5 (aarch64) builds a prefix
  (`wineboot`, ~75 s) and runs Windows programs: Notepad opens as a native
  window (X11 driver through Xwayland) and takes input.  What it needed:
  MAP_PRIVATE of a memory object sharing its frames until written (Wine's
  server publishes window-class/desktop state in a session mapping that
  clients map read-only and private, relying on Linux's semantics), plus the
  reaping race below.  `.exe` files start directly (M-ARM.48): the kernel
  implements Linux's binfmt_misc (`/proc/sys/fs/binfmt_misc`, magic and
  extension entries, P flag, `/etc/binfmt.d` read at first use) and the system
  image maps `MZ` to `/usr/bin/wine`.  Next: Files opening a `.exe` (it only
  needs to exec it, once the Files app exists — Part 4); x86 Windows programs
  need a CPU translator (FEX's ARM64EC DLL or box64).
- Optional native fast path: a PE/COFF loader + a small Win32 subset for simple
  console programs (useful for tests, not a replacement for Wine).

### 3.5 x86-64 programs on ARM64
- User-mode binary translation via **FEX-Emu** or **box64** running on the Linux
  ABI (Linux x86-64 binaries), and **box64 + Wine** / Wine's ARM64EC for x86-64
  Windows programs.

### 3.6 Packaging
- `.app`-like bundles for native apps (icon, name, executable, metadata) shown
  in Launchpad/Dock automatically; Alpine `apk` for Linux software.

---

## Part 4 — System services

- `init` (PID 1) with service supervision; login with real accounts
  (PBKDF2 hashes, `/etc/passwd`, `/etc/shadow`), per-user home directories.
- Settings persistence (`/etc/hyena/*.conf`, per-user prefs).
- Power: PSCI shutdown/reboot; sleep later.
- Audio: virtio-sound driver + mixer + system sounds.
- Logging, crash reports for apps, Activity Monitor data from `/proc`.

## Part 5 — Beyond QEMU

- Apple **Virtualization.framework** (UEFI boot via VZEFIBootLoader, virtio-pci
  instead of virtio-mmio, PCIe ECAM enumeration).
- Raspberry Pi 4/5 and other ARM boards (device tree driven drivers).

## Part 6 — Testing and quality

- `tools/arm-vm.sh`: headless VM control (start, keys, text, mouse move/click/
  drag/scroll, screendump, serial log); `boot` waits for the desktop; `run`
  executes a command in the serial-console shell (focus-independent) and
  streams its output with a heartbeat, returning its exit code.
- Scripted UI scenarios (open apps, drag windows, Spotlight search) with saved
  screenshots per milestone.
- Kernel self-tests (allocators, VM, VFS) runnable at boot with a flag.
- Regression suite gate before each milestone commit.

---

## Execution order

| Phase | Content | Why first |
|------|---------|-----------|
| A | 2.1–2.5 desktop rewrite in the kernel compositor | The user-visible core; independent from process isolation |
| B | 1.1–1.4 boot, memory, VM, scheduler | Unblocks multiple concurrent apps |
| C | 1.5–1.8 processes, VFS, drivers, sockets | Unblocks real userland |
| D | 2.6–2.8 protocol v2, toolkit, native apps in userspace | Apps become real processes |
| E | 3.1–3.3 Linux userland + GUI | "Runs Linux programs" |
| F | 3.4–3.5 Wine / translation | "Runs Windows and x86 programs" |
| G | Parts 4–6 polish, services, hardware | Product quality |

Each phase ends with: headless scenario run, screenshots saved, CHANGELOG entry.
