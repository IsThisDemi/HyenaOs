#!/usr/bin/env python3
"""mkdisk.py — HyenaOS disk images that boot through UEFI.

    tools/mkdisk.py system  OUT.img --root ROOT.ext2 [--size 8G]
        an installed system: EFI system partition + HyenaOS root

    tools/mkdisk.py installer OUT.img --root ROOT.ext2
        the installation medium (what goes on a USB stick): EFI system
        partition, a live system that opens the installer, and the system
        image the installer copies to the chosen disk

The disks use GPT.  The EFI system partition (FAT32, made with mtools) holds
EFI/BOOT/BOOTAA64.EFI (boot/efi/hyenaboot.c) and hyenaos/kernel.elf.  The
root partition has the Discoverable Partitions type for an AArch64 root;
the installer's system image has HyenaOS's own type, so it is never mounted.
"""
import argparse, os, shutil, struct, subprocess, sys, tempfile, uuid, zlib

SECTOR = 512
MiB = 1 << 20
ESP_TYPE = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
ROOT_TYPE = uuid.UUID("B921B045-1DF0-41C3-AF44-4C6F280D3FAE")      # Linux root (AArch64), DPS
IMAGE_TYPE = uuid.UUID("8F6C0D5E-3B1A-4E7C-9D2F-6879656E614F")     # HyenaOS system image (installer)
ESP_SIZE = 64 * MiB

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
DEBUGFS = shutil.which("debugfs") or "/opt/homebrew/opt/e2fsprogs/sbin/debugfs"

def size_arg(s):
    mult = {"K": 1 << 10, "M": MiB, "G": 1 << 30}
    return int(float(s[:-1]) * mult[s[-1].upper()]) if s[-1].upper() in mult else int(s)

def make_esp(path, kernel, loader):
    """FAT32 with the boot loader at the removable-media path and the kernel."""
    with open(path, "wb") as f: f.truncate(ESP_SIZE)
    run = lambda *a: subprocess.run(a, check=True, stdout=subprocess.DEVNULL)
    run("mformat", "-i", path, "-F", "-v", "HYENAOS", "::")
    for d in ("::/EFI", "::/EFI/BOOT", "::/hyenaos"): run("mmd", "-i", path, d)
    run("mcopy", "-i", path, loader, "::/EFI/BOOT/BOOTAA64.EFI")
    run("mcopy", "-i", path, kernel, "::/hyenaos/kernel.elf")

def gpt(out, total, parts):
    """Writes a protective MBR, the GPT and its backup; parts = [(type, name, first_lba, sectors)]."""
    nsec = total // SECTOR
    entries = bytearray(128 * 128)
    for i, (ptype, name, first, count) in enumerate(parts):
        e = struct.pack("<16s16sQQQ72s", ptype.bytes_le, uuid.uuid4().bytes_le, first, first + count - 1, 0,
                        name.encode("utf-16-le")[:72])
        entries[i * 128:(i + 1) * 128] = e
    ecrc = zlib.crc32(entries) & 0xffffffff
    disk_guid = uuid.uuid4().bytes_le
    def header(my, alt, entries_lba):
        h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0, my, alt, 34, nsec - 34,
                        disk_guid, entries_lba, 128, 128, ecrc)
        crc = zlib.crc32(h) & 0xffffffff
        return h[:16] + struct.pack("<I", crc) + h[20:]
    mbr = bytearray(512)
    mbr[446:462] = struct.pack("<BBBBBBBBII", 0, 0, 2, 0, 0xEE, 0xFF, 0xFF, 0xFF, 1, min(nsec - 1, 0xffffffff))
    mbr[510:512] = b"\x55\xaa"
    out.seek(0); out.write(mbr)
    out.seek(SECTOR); out.write(header(1, nsec - 1, 2))
    out.seek(2 * SECTOR); out.write(entries)
    out.seek((nsec - 33) * SECTOR); out.write(entries)
    out.seek((nsec - 1) * SECTOR); out.write(header(nsec - 1, 1, nsec - 33))

def copy_into(out, src, lba):
    out.seek(lba * SECTOR)
    with open(src, "rb") as f:
        while True:
            b = f.read(8 * MiB)
            if not b: break
            if b.count(0) == len(b): out.seek(len(b), 1)   # keep the image sparse
            else: out.write(b)

def mark_live(root_img, work):
    """The live system on the installer: /etc/hyenaos/live tells the desktop
    to open the installer."""
    live = os.path.join(work, "live")
    with open(live, "w") as f: f.write("installer\n")
    cmds = os.path.join(work, "live.cmds")
    with open(cmds, "w") as f:
        f.write("mkdir /etc/hyenaos\nrm /etc/hyenaos/live\nwrite %s /etc/hyenaos/live\n" % live)
    subprocess.run([DEBUGFS, "-w", "-f", cmds, root_img], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("kind", choices=["system", "installer"])
    ap.add_argument("out")
    ap.add_argument("--root", required=True, help="ext2 image of the system")
    ap.add_argument("--kernel", default=os.path.join(ROOT, "kernel/arch/arm64/hyenaos-arm64.elf"))
    ap.add_argument("--loader", default=os.path.join(ROOT, "build/BOOTAA64.EFI"))
    ap.add_argument("--size", type=size_arg, default=0, help="disk size (system disks; default: just enough)")
    a = ap.parse_args()

    root_size = os.path.getsize(a.root)
    with tempfile.TemporaryDirectory() as work:
        esp = os.path.join(work, "esp.img")
        make_esp(esp, a.kernel, a.loader)
        first = 1 * MiB // SECTOR                               # 1 MiB alignment
        parts = [(ESP_TYPE, "EFI system partition", first, ESP_SIZE // SECTOR)]
        nxt = first + ESP_SIZE // SECTOR
        if a.kind == "system":
            room = max(a.size - (nxt * SECTOR) - 2 * MiB, root_size) if a.size else root_size
            parts.append((ROOT_TYPE, "HyenaOS", nxt, room // SECTOR)); images = [esp, a.root]
        else:
            live = os.path.join(work, "live.ext2")
            shutil.copyfile(a.root, live); mark_live(live, work)
            parts.append((ROOT_TYPE, "HyenaOS Installer", nxt, root_size // SECTOR)); nxt += root_size // SECTOR
            parts.append((IMAGE_TYPE, "HyenaOS system image", nxt, root_size // SECTOR))
            images = [esp, live, a.root]
        end = parts[-1][2] + parts[-1][3]
        total = (end + 34 + 2048) * SECTOR
        with open(a.out, "wb") as out:
            out.truncate(total)
            for (ptype, name, lba, count), img in zip(parts, images): copy_into(out, img, lba)
            gpt(out, total, parts)
    print("%s: %s disk, %.1f GB" % (a.out, a.kind, total / (1 << 30)))

if __name__ == "__main__":
    main()
