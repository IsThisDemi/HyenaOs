# HyenaOS — features

A tour of what HyenaOS does today. For the plan ahead see
[`hyenaos/docs/PLAN.md`](../hyenaos/docs/PLAN.md); for every change, the
[changelog](../hyenaos/CHANGELOG.md); to build it, [BUILDING.md](BUILDING.md).

## The desktop

- Menu bar with real menus and the focused app's name, Dock (magnification,
  pinned and running apps, drag to reorder, drag out to remove, right-click
  menu), Launchpad (every installed app, paged and searchable), Spotlight
  (apps by name and keywords, inline calculator), Control Center,
  notifications, ⌘Tab switcher, Mission Control, lock screen.
- Light and dark appearance, eight accent colours, wallpapers — set in
  System Settings and applied to the desktop and to the apps at once.
- macOS-style windows for every kind of app: native ones, GTK 3/4 and
  libadwaita, deepin's DTK apps, Firefox, X11 programs, Windows programs —
  traffic lights on the left, shadows, open/close/minimise animations, tiling,
  full screen (⌃⌘F).
- Translucent sidebars blur what is behind them; the Dock and menu bar are
  frosted glass.
- A Terminal with 256/true colour, scrollback, mouse selection and clipboard.

### Keyboard shortcuts

| Shortcut | Action |
|---|---|
| ⌘ Space | Spotlight |
| ⌘ Tab | App switcher |
| F3 / ⌃↑ | Mission Control |
| F4 | Launchpad |
| ⌃⌘F | Full screen |
| ⌘W · ⌘Q · ⌘M | Close · Quit · Minimize |
| ⌘← · ⌘→ · ⌘↑ · ⌘↓ | Tile left · Tile right · Zoom · Restore |

## Applications

- **System apps from deepin 25** (official arm64 builds, unmodified): File
  Manager, Text Editor, Image Viewer, Album, Music, Movie, Document Viewer,
  Archive Manager, Draw, Calculator, System Monitor, Terminal, Font Manager…
  They are glibc programs living next to the Alpine (musl) userland, installed
  by `hyena-deb` (dependency resolution, SHA256-checked packages, never
  overwriting Alpine's files). A small Qt plugin (`hyenadtk`) gives them
  HyenaOS's appearance, accent colour and traffic lights.
- **System Settings**: appearance, accent, wallpaper, Dock, clock, network,
  time zone, password, About.
- **App Store**: a curated catalogue plus search over every package of deepin
  and Alpine; install and remove with the administrator password
  (`hyena-admind`, a small root service: SO_PEERCRED + the user's password).
- Anything installed appears in Launchpad, Spotlight and the Dock by itself:
  the desktop reads freedesktop desktop entries and icon themes (SVG, PNG, XPM).
- A system message bus with `hyena-logind`: the parts of systemd-logind
  (sessions, seat, inhibitor locks, lock/unlock, power off and restart) and of
  timedated that desktop programs expect.

## Linux and Windows software

- The kernel speaks the Linux AArch64 system-call ABI: Alpine Linux's `apk`
  works unmodified, and so do Python, htop, GTK 3/4, Qt 6, SDL 2 and OpenGL
  (Mesa llvmpipe) games, and **Firefox** — multi-process, with its full
  sandbox (seccomp-bpf, namespaces, chroot).
- **Wayland** apps through `hyena-wl`, a compositor that maps every Wayland
  window onto a native window (menus, popovers, cursors, one clipboard).
- **X11** apps through Xwayland and an X window manager built into `hyena-wl`.
- **Windows programs** through Wine (ARM64): `.exe` files start directly
  (`binfmt_misc`), also by double-clicking them in the File Manager.
- DOOM, of course.

## Installing

- Boots through UEFI with its own boot loader (`hyenaboot`), from a GPT disk:
  an EFI system partition and a root partition.
- An installation medium (a USB stick, or any disk) that opens **Install
  HyenaOS**: choose a disk (NVMe, USB, virtio), confirm, and the system is
  copied and its file system grown to fill it. Tested in QEMU, up to its SBSA
  reference board; see [BUILDING.md](BUILDING.md) for what it runs on.

## The kernel (AArch64, written from scratch)

- Upper-half kernel; per-process address spaces with 4 KB pages, ASIDs,
  demand paging, copy-on-write fork, file-backed and shared mappings, real
  `mprotect`.
- Unix processes and threads, futexes, Linux signal frames, ~200 Linux
  system calls, Linux-sized limits.
- epoll, eventfd, timerfd, signalfd, inotify, AF_UNIX (descriptor passing,
  credentials), netlink, pseudo-terminals, System V shared memory, memfd;
  `/proc` and `/sys` (CPUs, network interfaces and their counters) as Linux
  programs read them.
- Security: users and permissions, setuid, capabilities, seccomp-bpf,
  user/pid/net namespaces, chroot; a ChaCha20 CRNG seeded from virtio-rng,
  RNDR, the boot loader and interrupt timing; randomised TCP sequence numbers and ports.
- ext2 (read-write; marked clean only on an orderly shutdown) and FAT32 with
  a block cache and a page cache; TCP/IP
  with window scaling, UDP, DHCP, DNS.
- Runs on UEFI machines described by ACPI (MADT, GTDT, SPCR, MCFG) or a
  device tree, anywhere in RAM (even above 512 GB), entered at EL1 or EL2;
  GICv2 and GICv3; the firmware's framebuffer and clock.
- Drivers: PCI Express; NVMe; USB through xHCI (keyboards, mice and tablets
  read through their HID report descriptors, USB sticks through bulk-only
  SCSI, hot-plugging); Intel e1000/e1000e network cards; virtio block,
  network, GPU, input and RNG. Disks have Linux's names (`nvme0n1p2`, `sda1`,
  `vda2`) and are block devices for e2fsprogs and partitioning tools.
- A self-checking kernel heap, a `/proc` that htop understands, a kernel log,
  a serial console.

## Graphics

- `gfx`: anti-aliased shapes, analytic shadows, frosted-glass blur, bilinear
  scaling, UTF-8 text with Inter and JetBrains Mono.
- A damage-tracked compositor: only changed rectangles are recomposed and
  uploaded to the GPU.
- Original artwork (wallpapers, icons) generated by `hyenaos/tools/gen_assets.py`.
