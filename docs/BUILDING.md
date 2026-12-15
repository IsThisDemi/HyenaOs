# Building and running HyenaOS

HyenaOS is developed on an Apple Silicon Mac and runs in QEMU's `virt`
machine with the Hypervisor framework, so the guest uses the real CPU cores.

## Requirements (macOS, Apple Silicon)

- `qemu`, `e2fsprogs` (Homebrew)
- `aarch64-elf-gcc` (kernel) and `aarch64-linux-musl-gcc` (static test programs)
- `llvm` and `lld` (the UEFI boot loader), `mtools` (its FAT partition)
- Python 3 with Pillow and NumPy (artwork generation)

## Build

```sh
cd hyenaos
make arm64              # kernel → kernel/arch/arm64/hyenaos-arm64.elf
make arm64-rootfs       # system disk → build/rootfs.img (Alpine base, artwork, apps)
```

The system disk starts from Alpine's minirootfs; the desktop's own services
(System Settings, the App Store, the system message bus with `hyena-logind`)
need a few Alpine packages, installed once on the running system:

```sh
doas apk add python3 py3-gobject3 gtk4.0 libadwaita mesa-gles adwaita-icon-theme dbus bash
doas hyena-deb update && doas hyena-deb install deepin-icon-theme   # app icons
```

GTK 4 aborts at start without `mesa-gles` (libGLESv2); without the icon themes
the Dock and the apps show placeholder icons.  The images in the GitHub releases
come with all of this installed.

`HYENA_DEEPIN=1 make arm64-rootfs` also preinstalls deepin's apps on the
system disk (about 700 MB to download; needs a case-sensitive build volume).
On a running system the same is done with:

```sh
doas hyena-deb update
doas hyena-deb install dde-file-manager deepin-editor deepin-image-viewer
```

or from the App Store.  `hyena-deb verify` lists installed files that no
longer match their package (from the packages' md5sums), `hyena-deb
reinstall PKG` unpacks a package again.

## Run

`tools/arm-vm.sh` drives QEMU completely headless — monitor, QMP and serial
sockets, no window is ever opened:

```sh
tools/arm-vm.sh boot              # start, wait for the desktop, unlock
tools/arm-vm.sh shot desk.png     # screenshot of the framebuffer
tools/arm-vm.sh run 'uname -a'    # a command in the guest's serial shell (output + exit code)
tools/arm-vm.sh type 'hello'      # keyboard; also key, move, click, drag, scroll
tools/arm-vm.sh stop

HYENA_PERSIST=1 tools/arm-vm.sh boot          # keep what the guest writes (apk add…)
HYENA_DISK=build/work.img tools/arm-vm.sh boot # another system disk
HYENA_KERNEL=other.elf tools/arm-vm.sh boot    # another kernel image
```

`stop` shuts the guest down cleanly (`poweroff`: the page cache is written and
the disk marked clean) and only kills QEMU if it does not answer. A disk the
guest writes to (`HYENA_PERSIST=1`) is checked with `e2fsck` before booting
whenever the last run did not end with a clean shutdown.

The default user is `hyena` with the password `hyena` (set another one with
`HYENA_PASSWORD` at build time, or in System Settings ▸ Users).

## Install it

HyenaOS boots through UEFI like any operating system: `boot/efi/hyenaboot.c`
is its boot loader (`EFI/BOOT/BOOTAA64.EFI` on the EFI system partition),
`tools/mkdisk.py` builds GPT disk images, and the system disk has an
installer:

```sh
make arm64-rootfs arm64-installer         # build/hyenaos-installer.img
truncate -s 8G build/target.img           # an empty disk to install on
HYENA_UEFI=1 HYENA_DISK=build/hyenaos-installer.img HYENA_DISK2=build/target.img tools/arm-vm.sh boot
```

The installation medium starts into the desktop with **Install HyenaOS**
open: choose a disk, confirm that it will be erased, and the system image is
copied to it and its file system grown to the whole disk. Then start from the
installed disk alone:

```sh
tools/arm-vm.sh stop
HYENA_UEFI=1 HYENA_DISK=build/target.img HYENA_PERSIST=1 tools/arm-vm.sh boot
```

`make arm64-disk` builds an already-installed disk (`build/hyenaos.img`).

What it runs on today: ARM64 machines with UEFI firmware that describe
themselves with ACPI or a device tree. The kernel loads anywhere in RAM and
may be entered at EL1 or EL2. It supports:

- a GICv2 or GICv3 interrupt controller;
- NVMe, virtio or USB disks;
- USB keyboards, mice and tablets;
- Intel e1000/e1000e or virtio network cards;
- the firmware's framebuffer (or a virtio GPU).

The most demanding test is QEMU's SBSA reference board, a server-class ARM
machine. It runs Linaro's TF-A + edk2 firmware, has RAM at 1 TB and nothing
virtio. Its firmware is fetched once (SHA-256 checked) and the machine is
fully emulated, so it is slow:

```sh
tools/sbsa-firmware.sh
HYENA_MACHINE=sbsa HYENA_USB=1 HYENA_DISK=build/hyenaos.img tools/arm-vm.sh boot
# install from a USB stick onto an NVMe drive, as on a real machine:
HYENA_MACHINE=sbsa HYENA_USB=1 HYENA_DISK_IF=usb HYENA_DISK=build/hyenaos-installer.img \
  HYENA_DISK2=build/target.img HYENA_DISK2_IF=nvme tools/arm-vm.sh start
```

On QEMU's virt board (fast, with HVF), each piece can be switched on alone:

| Option | Effect |
|---|---|
| `HYENA_UEFI=1` | Boots through UEFI firmware. |
| `HYENA_ACPI=1` | Describes the machine with ACPI only (needs `HYENA_UEFI=1`). |
| `HYENA_GIC=3` | Uses a GICv3 interrupt controller. |
| `HYENA_GPU=ramfb` | Uses no virtio GPU, only the firmware's framebuffer. |
| `HYENA_DISK_IF=nvme` or `HYENA_DISK_IF=usb` | Attaches the disk as NVMe or as a USB stick. |
| `HYENA_USB=1` | Puts the keyboard and tablet on USB. |
| `HYENA_NIC=e1000e` or `HYENA_NIC=e1000` | Uses an Intel network card. |

Not yet supported:

- Real GPUs beyond the firmware's framebuffer: no acceleration, no mode
  changes.
- Wi-Fi, and network cards other than Intel's e1000 family.
- USB hubs.
- Several CPU cores.
- Booting from the firmware's own disk controllers that ACPI describes only in
  AML (SATA/AHCI on sbsa-ref).
- Apple Silicon Macs: they have no UEFI or ACPI. That would be a project like
  Asahi Linux.

No physical machine has been tried yet.

## Tests

Static test programs live in `hyenaos/test/` (`make test/<name>`), shell and
Python checks in `hyenaos/tests/`. On the running system, for example:

```sh
tools/arm-vm.sh run 'inotifytest; randtest; mapprivtest; binfmttest; mmthreadtest'
tools/arm-vm.sh run 'sh /usr/local/share/hyena-tests/perm_check.sh'
```

## The deepin integration plugin

`hyenaos/userland/hyena-dtk` is a Qt generic plugin (plus a Qt Quick part for
deepin's QML apps) built with the deepin runtime's own (glibc) toolchain, on
HyenaOS itself:

```sh
doas hyena-deb install g++ qt6-base-dev qt6-base-dev-tools qt6-declarative-dev libdtk6gui-dev
doas sh hyenaos/userland/hyena-dtk/build.sh
```

It gives deepin's apps the HyenaOS appearance and accent colour, replaces
their window buttons with traffic lights and tells the window server that
they draw their own title bar.
