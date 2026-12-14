CC      = x86_64-elf-gcc
HOSTCC ?= cc
AS      = nasm
LD      = x86_64-elf-ld

CFLAGS  = -ffreestanding -O2 -Wall -Wextra -m64 -std=c11 \
          -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mcmodel=kernel
ASFLAGS = -f elf64
LDFLAGS = -T linker.ld -nostdlib -z max-page-size=0x1000

OBJ     = boot/boot.o \
          kernel/kernel.o kernel/vga.o kernel/serial.o \
          kernel/gdt.o kernel/gdt_flush.o \
          kernel/idt.o kernel/isr_stubs.o \
          kernel/pmm.o kernel/sched.o \
          kernel/vfs.o kernel/syscall.o \
          kernel/keyboard.o kernel/shell.o \
          kernel/kmalloc.o kernel/tasks.o kernel/ramfs.o \
          kernel/vmm.o kernel/elf.o \
          kernel/fb.o kernel/wm.o kernel/mouse.o \
          kernel/pci.o kernel/net.o \
          kernel/ata.o kernel/fat32.o kernel/ext2.o kernel/vfs2.o \
          kernel/editor.o kernel/usb.o kernel/audio.o kernel/virtgpu.o \
          kernel/linux_compat.o kernel/pe_loader.o \
          kernel/config.o \
          kernel/crypto.o \
          kernel/auth.o \
          kernel/stb_image_impl.o kernel/stb_mem.o \
          kernel/font_atlas.o kernel/font_ui_atlas.o kernel/font_aa.o

# i686-elf-grub has i386-pc BIOS modules — required for VGA text mode boot
GRUB_MKRESCUE = i686-elf-grub-mkrescue

.PHONY: all run clean

all: hyenaos.iso

boot/boot.o: boot/boot.asm
	$(AS) $(ASFLAGS) -o $@ $<

kernel/%.o: kernel/%.asm
	$(AS) $(ASFLAGS) -o $@ $<

# stb_image: use stb_stubs/ to provide stdlib.h etc. in freestanding env.
# -w suppresses the many sign/cast warnings in stb_image itself.
kernel/stb_image_impl.o: kernel/stb_image_impl.c kernel/stb_image.h
	$(CC) $(CFLAGS) -I kernel/stb_stubs -w -c -o $@ $<

# Font atlas: pre-rasterizzati sull'host da tools/gen_font_atlas (stb_truetype).
# Il kernel non contiene stb_truetype né float: solo blit interi.
#  • font_atlas   = DejaVu Sans Mono @26px (terminale, testo a griglia)
#  • font_ui      = DejaVu Sans @22px (titoli/UI, proporzionale)
kernel/font_atlas.c: tools/gen_font_atlas assets/DejaVuSansMono.ttf
	./tools/gen_font_atlas assets/DejaVuSansMono.ttf 26 font_atlas > $@
kernel/font_ui_atlas.c: tools/gen_font_atlas assets/DejaVuSans.ttf
	./tools/gen_font_atlas assets/DejaVuSans.ttf 22 font_ui > $@
tools/gen_font_atlas: tools/gen_font_atlas.c kernel/stb_truetype.h
	$(HOSTCC) -O2 -o $@ $<
kernel/font_atlas.o: kernel/font_atlas.c
	$(CC) $(CFLAGS) -w -c -o $@ $<
kernel/font_ui_atlas.o: kernel/font_ui_atlas.c
	$(CC) $(CFLAGS) -w -c -o $@ $<

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

hyenaos.elf: $(OBJ)
	$(LD) $(LDFLAGS) -o $@ $^

# ── User-space programs ────────────────────────────────────────────────────
# Il codice utente è linkato a 512 GB (VMM_USER_ELF_BASE, PML4[1]) per stare
# fuori dal direct map del kernel → richiede il code model "large" (gli
# indirizzi non stanno in 32 bit → altrimenti "relocation truncated to fit").
USER_LDFLAGS = -T user/user.ld -nostdlib -z max-page-size=0x1000

# Il codice utente sta nella metà bassa (< 2 GB) → code model "small" di
# default.  Si toglie solo -mcmodel=kernel (usato dal kernel higher-half).
user/%.o: CFLAGS := $(filter-out -mcmodel=kernel,$(CFLAGS))

# Pattern rule: link di ogni programma user/NAME.
user/%: user/%.o user/user.ld
	$(LD) $(USER_LDFLAGS) -o $@ $<

# ── initrd ────────────────────────────────────────────────────────────────
# Build a minimal USTAR tar archive that GRUB loads as a Multiboot2 module.
initrd.tar: user/hello user/echo user/counter user/cat user/tee user/wc user/ls user/cp user/rm user/grep user/sort user/head user/tail user/uniq user/seq user/sleep user/tr user/cut user/sed user/fstest test/realtest test/busybox test/ld-musl-x86_64.so.1
	mkdir -p initrd
	printf 'Hello from HyenaOS initrd!\n' > initrd/hello.txt
	printf 'HyenaOS M6 - USTAR filesystem over Multiboot2 module\n' > initrd/readme.txt
	cp user/hello    initrd/hello
	cp user/echo     initrd/echo
	cp user/counter  initrd/counter
	cp user/cat      initrd/cat
	cp user/tee      initrd/tee
	cp user/wc       initrd/wc
	cp user/ls       initrd/ls
	cp user/cp       initrd/cp
	cp user/rm       initrd/rm
	cp user/grep     initrd/grep
	cp user/sort     initrd/sort
	cp user/head     initrd/head
	cp user/tail     initrd/tail
	cp user/uniq     initrd/uniq
	cp user/seq      initrd/seq
	cp user/sleep    initrd/sleep
	cp user/tr       initrd/tr
	cp user/cut      initrd/cut
	cp user/sed      initrd/sed
	cp user/fstest  initrd/fstest
	cp test/realtest initrd/realtest
	cp test/busybox  initrd/busybox
	cp test/ld-musl-x86_64.so.1 initrd/ld-musl-x86_64.so.1
	tar --format=ustar -cf $@ -C initrd hello.txt readme.txt hello echo counter cat tee wc ls cp rm grep sort head tail uniq seq sleep tr cut sed fstest realtest busybox ld-musl-x86_64.so.1

# ── ISO ───────────────────────────────────────────────────────────────────
iso/boot/grub/grub.cfg: hyenaos.elf initrd.tar
	mkdir -p iso/boot/grub
	cp hyenaos.elf iso/boot/
	cp initrd.tar  iso/boot/
	printf 'set timeout=0\nset default=0\n\ninsmod all_video\ninsmod gfxterm\nset gfxmode=1920x1080x32,1280x720x32,1024x768x32,1024x768x24,800x600x32\nterminal_output gfxterm\nset gfxpayload=keep\n\nmenuentry "HyenaOS" {\n    multiboot2 /boot/hyenaos.elf\n    module2 /boot/initrd.tar\n    boot\n}\n' > $@

hyenaos.iso: iso/boot/grub/grub.cfg
	$(GRUB_MKRESCUE) -o hyenaos.iso iso/

# ── Test binaries (Linux ELF + Windows PE64) ──────────────────────────────────
test/hello_linux: test/hello_linux.asm
	nasm -f elf64 test/hello_linux.asm -o test/hello_linux.o
	x86_64-elf-ld -static -m elf_x86_64 test/hello_linux.o -o test/hello_linux

# Vero programma C con libc musl → ELF Linux statico (dimostra "software reale").
# Richiede il cross-compiler musl:
#   brew tap messense/macos-cross-toolchains && brew install x86_64-unknown-linux-musl
MUSL_CC = x86_64-linux-musl-gcc
test/realtest: test/realtest.c
	$(MUSL_CC) -static -O2 -o $@ $<

# Stesso programma ma DINAMICO (dynamic linking via ld-musl) — prova printf/
# malloc/float/stringhe attraverso la libc condivisa.
test/dynhello: test/realtest.c
	$(MUSL_CC) -O2 -o $@ $<

test/pthreadtest: test/pthreadtest.c
	$(MUSL_CC) -static -O2 -o $@ $< -lpthread

test/cowtest: test/cowtest.c
	$(MUSL_CC) -static -O2 -o $@ $<

test/sigtest: test/sigtest.c
	$(MUSL_CC) -static -O2 -o $@ $<

test/mmaptest: test/mmaptest.c
	$(MUSL_CC) -static -O2 -o $@ $<

test/fbtest: test/fbtest.c
	$(MUSL_CC) -static -O2 -o $@ $<

test/wmdemo: test/wmdemo.c
	$(MUSL_CC) -static -O2 -o $@ $<
test/nettest: test/nettest.c
	$(MUSL_CC) -static -O2 -o $@ $<
test/dnstest: test/dnstest.c
	$(MUSL_CC) -static -O2 -o $@ $<
test/mconntest: test/mconntest.c
	$(MUSL_CC) -static -O2 -o $@ $<
test/bigfetch: test/bigfetch.c test/trust_anchors.c vendor/libbearssl.a
	$(MUSL_CC) -static -O2 -I vendor/bearssl/inc -o $@ test/bigfetch.c vendor/libbearssl.a
test/armtest: test/armtest.c
	aarch64-linux-musl-gcc -static -O2 -Wl,-Ttext-segment=0x80000000 -o $@ $<
test/httpbig: test/httpbig.c
	$(MUSL_CC) -static -O2 -o $@ $<
test/cpptest: test/cpptest.cpp
	x86_64-linux-musl-g++ -static -O2 -o $@ $<

# BearSSL (libreria TLS, MIT) — scaricata da bearssl.org e compilata con musl se
# assente (artefatto, non in git; vedi .gitignore).  Fornisce l'HTTPS ai client.
vendor/libbearssl.a:
	@if [ ! -d vendor/bearssl ]; then \
	  mkdir -p vendor; \
	  curl -fsSL -o vendor/bearssl.tar.gz https://bearssl.org/bearssl-0.6.tar.gz; \
	  tar xzf vendor/bearssl.tar.gz -C vendor && mv vendor/bearssl-0.6 vendor/bearssl && rm vendor/bearssl.tar.gz; \
	fi
	@mkdir -p vendor/bearobj
	@for f in $$(find vendor/bearssl/src -name '*.c'); do \
	  $(MUSL_CC) -Os -fno-stack-protector -I vendor/bearssl/inc -I vendor/bearssl/src \
	    -c "$$f" -o vendor/bearobj/`echo $$f | tr '/' '_' | sed 's/\.c$$/.o/'`; \
	done
	x86_64-linux-musl-ar rcs $@ vendor/bearobj/*.o

# Client HTTPS di test (BearSSL + trust anchor Mozilla in test/trust_anchors.c).
test/httpstest: test/httpstest.c test/trust_anchors.c vendor/libbearssl.a
	$(MUSL_CC) -static -O2 -I vendor/bearssl/inc -o $@ test/httpstest.c vendor/libbearssl.a

test/calc: test/calc.c test/hyenawm.c test/hyenawm.h
	$(MUSL_CC) -static -O2 -o $@ test/calc.c test/hyenawm.c

test/clock: test/clock.c test/hyenawm.c test/hyenawm.h
	$(MUSL_CC) -static -O2 -o $@ test/clock.c test/hyenawm.c
test/files: test/files.c test/hyenawm.c test/hyenawm.h
	$(MUSL_CC) -static -O2 -o $@ test/files.c test/hyenawm.c
test/edit: test/edit.c test/hyenawm.c test/hyenawm.h
	$(MUSL_CC) -static -O2 -o $@ test/edit.c test/hyenawm.c
test/settings: test/settings.c test/hyenawm.c test/hyenawm.h
	$(MUSL_CC) -static -O2 -o $@ test/settings.c test/hyenawm.c
test/image: test/image.c test/hyenawm.c test/hyenawm.h kernel/stb_image.h
	$(MUSL_CC) -static -O2 -Ikernel -w -o $@ test/image.c test/hyenawm.c

test/pipetest: test/pipetest.c
	$(MUSL_CC) -static -O2 -o $@ $<

test/libfoo.so: test/libfoo.c
	$(MUSL_CC) -shared -fPIC -O2 -o $@ $<

test/multitest: test/multitest.c test/libfoo.so
	$(MUSL_CC) -O2 -o $@ $< -Ltest -lfoo

# Dynamic linker musl (ld-musl-x86_64.so.1 = libc.so): copiato dal sysroot.
test/ld-musl-x86_64.so.1:
	cp "$$(x86_64-linux-musl-gcc -print-sysroot)/lib/ld-musl-x86_64.so.1" $@

# busybox statico ufficiale (x86_64, musl) — decine di comandi Unix reali.
# Scaricato se assente (artefatto, non in git).
test/busybox:
	curl -fsSL -o $@ https://busybox.net/downloads/binaries/1.35.0-x86_64-linux-musl/busybox
	chmod +x $@

test/hello_win.exe: test/hello_win.asm
	nasm -f bin test/hello_win.asm -o test/hello_win.exe

# ── Immagine ext2 (filesystem con permessi Unix, disco slave) ─────────────────
# Popolata da uno staging con permessi noti via `mke2fs -d` (e2fsprogs).
#   brew install e2fsprogs
MKE2FS ?= $(shell command -v mke2fs 2>/dev/null || echo /opt/homebrew/opt/e2fsprogs/sbin/mke2fs)
ext2.img: test/armtest test/armhttps test/armwm test/armbrowser test/realtest test/busybox test/dynhello test/pthreadtest test/libfoo.so test/multitest test/cowtest test/sigtest test/mmaptest test/pipetest test/fbtest test/wmdemo test/nettest test/dnstest test/httpstest test/bigfetch test/httpbig test/cpptest test/mconntest test/calc test/clock test/files test/edit test/settings test/image test/browser_lh
	rm -rf /tmp/e2stage && mkdir -p /tmp/e2stage/bin /tmp/e2stage/etc
	cp test/realtest /tmp/e2stage/bin/realtest
	cp test/armtest  /tmp/e2stage/bin/armtest
	cp test/armhttps /tmp/e2stage/bin/armhttps
	cp test/armwm    /tmp/e2stage/bin/armwm
	cp test/armbrowser /tmp/e2stage/bin/armbrowser
	cp test/busybox  /tmp/e2stage/bin/busybox
	cp test/dynhello /tmp/e2stage/bin/dynhello
	cp test/pthreadtest /tmp/e2stage/bin/pthreadtest
	mkdir -p /tmp/e2stage/lib
	cp test/libfoo.so /tmp/e2stage/lib/libfoo.so
	cp test/multitest /tmp/e2stage/bin/multitest
	cp test/cowtest /tmp/e2stage/bin/cowtest
	cp test/sigtest /tmp/e2stage/bin/sigtest
	cp test/mmaptest /tmp/e2stage/bin/mmaptest
	cp test/pipetest /tmp/e2stage/bin/pipetest
	cp test/fbtest /tmp/e2stage/bin/fbtest
	cp test/doom /tmp/e2stage/bin/doom
	cp test/wmdemo /tmp/e2stage/bin/wmdemo
	cp test/nettest /tmp/e2stage/bin/nettest
	cp test/dnstest /tmp/e2stage/bin/dnstest
	cp test/httpstest /tmp/e2stage/bin/httpstest
	cp test/bigfetch /tmp/e2stage/bin/bigfetch
	cp test/httpbig /tmp/e2stage/bin/httpbig
	cp test/cpptest /tmp/e2stage/bin/cpptest
	cp test/mconntest /tmp/e2stage/bin/mconntest
	cp test/calc /tmp/e2stage/bin/calc
	cp test/clock /tmp/e2stage/bin/clock
	cp test/files /tmp/e2stage/bin/files
	cp test/edit /tmp/e2stage/bin/edit
	cp test/settings /tmp/e2stage/bin/settings
	cp test/image /tmp/e2stage/bin/image
	cp test/browser_lh /tmp/e2stage/bin/browser_lh
	mkdir -p /tmp/e2stage/fonts
	cp assets/DejaVuSans.ttf /tmp/e2stage/fonts/DejaVuSans.ttf
	cp test/doom1.wad /tmp/e2stage/doom1.wad
	@# Icone app del dock (.ico PNG-embedded, Twemoji) → /data/icons/
	mkdir -p /tmp/e2stage/icons
	cp assets/icons/*.ico /tmp/e2stage/icons/
	cp assets/icons/*.png /tmp/e2stage/icons/
	@# busybox --install style: un symlink per applet → busybox (PATH=/data/bin)
	for a in ls cat grep wc echo head tail sort uniq cut tr sed sh env true false \
	         pwd basename dirname expr sha256sum md5sum date sleep mkdir rmdir rm cp \
	         mv touch find xargs seq yes clear id whoami uname; do \
	    ln -sf busybox /tmp/e2stage/bin/$$a; done
	printf 'Questo file vive su un vero filesystem ext2 con permessi Unix!\n' > /tmp/e2stage/readme.txt
	printf 'contenuto segreto - mode 600\n' > /tmp/e2stage/secret.txt
	printf '#!/bin/sh\necho ciao da ext2\n' > /tmp/e2stage/bin/hello.sh
	printf 'root:x:0:0:root:/root:/bin/sh\nalice:x:1001:1001:alice:/home/alice:/bin/sh\n' > /tmp/e2stage/etc/passwd
	chmod 644 /tmp/e2stage/readme.txt /tmp/e2stage/etc/passwd
	chmod 600 /tmp/e2stage/secret.txt
	chmod 755 /tmp/e2stage/bin/hello.sh /tmp/e2stage/bin /tmp/e2stage/etc
	$(MKE2FS) -F -q -t ext2 -b 1024 -r 1 -d /tmp/e2stage $@ 65536
	@echo "ext2.img: 16 MB ext2 con permessi Unix creato"

# ── Disk image (FAT32, 64 MB) ─────────────────────────────────────────────────
disk.img:
	dd if=/dev/zero of=$@ bs=1M count=64 status=none
	@# macOS: use hdiutil + newfs_msdos (no extra tools needed)
	@DEV=$$(hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount $@ \
	         | awk '{print $$1}'); \
	 newfs_msdos -F 32 -v HYENAOS "$$DEV" >/dev/null 2>&1; \
	 hdiutil detach "$$DEV" >/dev/null 2>&1
	@echo "disk.img: 64 MB FAT32 disk created"

# ── Disk image with test binaries pre-loaded (uses mtools, no root needed) ────
disk-test.img: test/hello_linux test/hello_win.exe
	dd if=/dev/zero of=$@ bs=1M count=64 status=none
	@DEV=$$(hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount $@ \
	         | awk '{print $$1}'); \
	 newfs_msdos -F 32 -v HYENAOS "$$DEV" >/dev/null 2>&1; \
	 hdiutil detach "$$DEV" >/dev/null 2>&1
	MTOOLS_SKIP_CHECK=1 mcopy -i $@ test/hello_linux ::hello_linux
	MTOOLS_SKIP_CHECK=1 mcopy -i $@ test/hello_win.exe ::hello_win.exe
	MTOOLS_SKIP_CHECK=1 mcopy -i $@ test/hello_linux ::lxtest
	MTOOLS_SKIP_CHECK=1 mcopy -i $@ test/hello_win.exe ::wintest.exe
	@echo "disk-test.img: FAT32 disk with hello_linux + hello_win.exe (+ lxtest + wintest.exe)"

# ── Appliance: ISO immutabile + volume dati persistente (qcow2, FAT32) ────────
# Modello "immagine OS immutabile + stato mutabile su volume dedicato".
# data.qcow2 è creato UNA VOLTA e sopravvive tra i riavvii (make lo considera
# up-to-date se esiste); NON è toccato da `make clean`.  Contiene tutto lo stato
# persistente: /mnt/system/config, /mnt/home, /mnt/bin.
data.qcow2:
	dd if=/dev/zero of=/tmp/hyena_data_raw.img bs=1M count=256 status=none
	@DEV=$$(hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount /tmp/hyena_data_raw.img \
	         | awk '{print $$1}'); \
	 newfs_msdos -F 32 -v HYENADATA "$$DEV" >/dev/null 2>&1; \
	 hdiutil detach "$$DEV" >/dev/null 2>&1
	qemu-img convert -f raw -O qcow2 /tmp/hyena_data_raw.img data.qcow2
	rm -f /tmp/hyena_data_raw.img
	@echo "data.qcow2: volume dati persistente (256 MB FAT32) creato"

# Avvio come appliance — GUI + volume dati qcow2 persistente.
run-appliance: hyenaos.iso data.qcow2
	qemu-system-x86_64 \
	  -m 2048 \
	  -cdrom hyenaos.iso \
	  -drive file=data.qcow2,format=qcow2,if=ide,index=0,media=disk \
	  -boot d \
	  -vga none \
	  -device virtio-gpu-pci,xres=1920,yres=1080 \
	  -display cocoa,zoom-to-fit=on \
	  -serial stdio \
	  -netdev user,id=net0 \
	  -device rtl8139,netdev=net0 \
	  -no-reboot -no-shutdown

# Legacy BIOS boot — VGA window + serial mirrored to stdio
# Disco master = FAT32 (/mnt persistente); disco slave = ext2 (permessi Unix).
run: hyenaos.iso disk.img ext2.img
	qemu-system-x86_64 \
	  -m 2048 \
	  -cdrom hyenaos.iso \
	  -drive file=disk.img,format=raw,if=ide,index=0,media=disk \
	  -drive file=ext2.img,format=raw,if=ide,index=1,media=disk \
	  -boot d \
	  -vga none \
	  -device virtio-gpu-pci,xres=1920,yres=1080 \
	  -display cocoa,zoom-to-fit=on \
	  -serial stdio \
	  -netdev user,id=net0 \
	  -device rtl8139,netdev=net0 \
	  -no-reboot -no-shutdown

# Run with test disk (hello_linux + hello_win.exe pre-loaded)
# Monitor on port 44444 (55555 is permanently busy on dev machine).
run-test: hyenaos.iso disk-test.img
	qemu-system-x86_64 \
	  -cdrom hyenaos.iso \
	  -drive file=disk-test.img,format=raw,if=ide,index=0,media=disk \
	  -boot d \
	  -vga none \
	  -device virtio-gpu-pci,xres=1920,yres=1080 \
	  -display none \
	  -vnc 127.0.0.1:10 \
	  -chardev socket,id=mon,host=127.0.0.1,port=44444,server=on,wait=off \
	  -mon chardev=mon,mode=readline \
	  -serial stdio \
	  -netdev user,id=net0 \
	  -device rtl8139,netdev=net0 \
	  -no-reboot -no-shutdown

# Headless GUI — virtio-gpu 1920×1080 via VNC on localhost:5910.
# QEMU monitor exposed on TCP 127.0.0.1:55555 for scripted screendump + input.
# Usage:  make run-vnc   (then use the Python test harness)
run-vnc: hyenaos.iso disk.img
	qemu-system-x86_64 \
	  -cdrom hyenaos.iso \
	  -drive file=disk.img,format=raw,if=ide,index=0,media=disk \
	  -boot d \
	  -vga none \
	  -device virtio-gpu-pci,xres=1920,yres=1080 \
	  -display none \
	  -vnc 127.0.0.1:10 \
	  -monitor tcp:127.0.0.1:55555,server,nowait \
	  -netdev user,id=net0 \
	  -device rtl8139,netdev=net0 \
	  -no-reboot -no-shutdown

# Headless boot — no window, COM1 mapped to stdin/stdout.
# Useful for scripted testing:  printf 'dhcp\r\nntp\r\n' | make run-serial
# Exit: Ctrl+C (or let stdin close after a timeout)
# Virtio GPU — risoluzione dinamica via QEMU virtio-vga / virtio-gpu-pci.
# Con -device virtio-vga QEMU espone sia VBE sia virtio GPU (PCI 0x1AF4).
run-virtgpu: hyenaos.iso disk.img
	qemu-system-x86_64 \
	  -cdrom hyenaos.iso \
	  -drive file=disk.img,format=raw,if=ide,index=0,media=disk \
	  -boot d \
	  -vga none \
	  -device virtio-gpu-pci,xres=1920,yres=1080 \
	  -display cocoa,zoom-to-fit=on \
	  -serial stdio \
	  -netdev user,id=net0 \
	  -device rtl8139,netdev=net0 \
	  -no-reboot -no-shutdown

run-serial: hyenaos.iso disk.img
	qemu-system-x86_64 \
	  -cdrom hyenaos.iso \
	  -drive file=disk.img,format=raw,if=ide,index=0,media=disk \
	  -boot d \
	  -display none \
	  -serial stdio \
	  -netdev user,id=net0 \
	  -device rtl8139,netdev=net0 \
	  -no-reboot -no-shutdown

# USB keyboard test — attacca una tastiera HID USB via UHCI.
# QEMU aggiunge un controller UHCI automaticamente con -usb.
run-usb: hyenaos.iso disk.img
	qemu-system-x86_64 \
	  -cdrom hyenaos.iso \
	  -drive file=disk.img,format=raw,if=ide,index=0,media=disk \
	  -boot d \
	  -vga vmware \
	  -display cocoa,zoom-to-fit=off \
	  -serial stdio \
	  -netdev user,id=net0 \
	  -device rtl8139,netdev=net0 \
	  -usb -device usb-kbd -device usb-mouse \
	  -device AC97 \
	  -no-reboot -no-shutdown

# Test audio AC97 con tastiera/mouse USB.
run-audio: hyenaos.iso disk.img
	qemu-system-x86_64 \
	  -cdrom hyenaos.iso \
	  -drive file=disk.img,format=raw,if=ide,index=0,media=disk \
	  -boot d \
	  -vga vmware \
	  -display none \
	  -vnc 127.0.0.1:10 \
	  -monitor tcp:127.0.0.1:55555,server,nowait \
	  -serial stdio \
	  -netdev user,id=net0 \
	  -device rtl8139,netdev=net0 \
	  -device AC97 -audiodev pa,id=snd0 -device AC97,audiodev=snd0 \
	  -no-reboot -no-shutdown

clean:
	rm -rf iso hyenaos.elf hyenaos.iso disk.img $(OBJ) initrd initrd.tar \
	    user/hello.o user/hello user/echo.o user/echo \
	    user/counter.o user/counter user/cat.o user/cat \
	    user/tee.o user/tee user/wc.o user/wc user/ls.o user/ls \
	    user/cp.o user/cp user/rm.o user/rm \
	    user/grep.o user/grep \
	    user/sort.o user/sort \
	    user/head.o user/head \
	    user/tail.o user/tail \
	    user/uniq.o user/uniq \
	    user/seq.o   user/seq \
	    user/sleep.o user/sleep \
	    user/tr.o    user/tr \
	    user/cut.o   user/cut \
	    user/sed.o   user/sed \
	    user/fstest.o user/fstest

# Browser con motore litehtml (C++). Richiede liblitehtml.a (vendored).
vendor/liblitehtml.a:
	@if [ ! -d vendor/litehtml ]; then git clone --depth 1 https://github.com/litehtml/litehtml.git vendor/litehtml; fi
	@mkdir -p vendor/lhobj
	@for f in vendor/litehtml/src/gumbo/*.c; do $(MUSL_CC) -O2 -DNDEBUG -w -I vendor/litehtml/src/gumbo/include -I vendor/litehtml/src/gumbo/include/gumbo -c "$$f" -o vendor/lhobj/g_`basename $$f .c`.o; done
	@for f in vendor/litehtml/src/*.cpp; do x86_64-linux-musl-g++ -std=c++17 -O2 -DNDEBUG -w -I vendor/litehtml/include -I vendor/litehtml/include/litehtml -I vendor/litehtml/src/gumbo/include -c "$$f" -o vendor/lhobj/l_`basename $$f .cpp`.o; done
	x86_64-linux-musl-ar rcs $@ vendor/lhobj/*.o

test/browser_lh: test/browser_lh.cpp test/hyenawm.c test/trust_anchors.c kernel/stb_image.h kernel/stb_truetype.h vendor/liblitehtml.a vendor/libbearssl.a
	$(MUSL_CC) -O2 -c test/hyenawm.c -o /tmp/hyenawm_lh.o
	x86_64-linux-musl-g++ -std=c++17 -static -O2 -DNDEBUG -w -I vendor/litehtml/include -I vendor/litehtml/include/litehtml -I vendor/bearssl/inc -Ikernel -o $@ test/browser_lh.cpp /tmp/hyenawm_lh.o vendor/liblitehtml.a vendor/libbearssl.a

# ══════════════════════════════════════════════════════════════════════════
# ARM64 (AArch64) — the only maintained target.  Plan: docs/PLAN.md
# Development VM: qemu-system-aarch64 -M virt + HVF (native on Apple Silicon).
# Headless control and screenshots: tools/arm-vm.sh
# ══════════════════════════════════════════════════════════════════════════
ARM64_CC   := aarch64-elf-gcc
ARM64_LD   := aarch64-elf-ld
ARM64_DIR  := kernel/arch/arm64
ARM64_OUT  := build/arm64
ARM64_ELF  := $(ARM64_DIR)/hyenaos-arm64.elf
ARM64_BASE := -ffreestanding -nostdlib -Wall -Wextra -O2 -fno-omit-frame-pointer -MMD -MP
# Core kernel code: integer only (no FP/SIMD registers in hot paths).
ARM64_CFLAGS := $(ARM64_BASE) -mgeneral-regs-only
# Graphics and window server: FP/SIMD allowed (exception frames save q0-q31).
ARM64_FPFLAGS := $(ARM64_BASE) -fno-math-errno
# Legacy dual-arch sources shared with the old x86 tree.
ARM64_LEGACY := $(ARM64_CFLAGS) -DHYENA_ARM64 -w

ARM64_ASM    := boot.S vectors.S
ARM64_CORE   := hello.c mmu.c irq.c sched_arm.c elf_arm.c virtio_blk.c virtio_net.c \
                virtio_gpu.c virtio_input.c arm64_input.c arm64_mem.c arm64_stubs.c \
                arm64_shell_stubs.c blk_shim.c blkdev.c disk.c platform.c pci.c nvme.c xhci.c e1000.c netdev.c proc.c fdt.c file.c tty.c syscall.c exec.c procfs.c evfd.c sock.c shm.c pty.c clip.c serial.c klog.c flock.c cred.c seccomp.c ns.c netlink.c binfmt.c random.c inotify.c
ARM64_LEG    := ext2.c fat32.c net.c tcp.c fb.c font_aa.c font_atlas.c font_ui_atlas.c \
                vfs.c vfs2.c ramfs.c vga.c shell.c
ARM64_FP     := kernel/gfx.c kernel/gfx_fonts.c kernel/wm/wm.c kernel/wm/term.c \
                kernel/wm/shell_ui.c kernel/wm/assets.c kernel/wm/builtin.c kernel/wm/apps.c kernel/wm/settings.c kernel/wm/installer.c

ARM64_OBJS := $(addprefix $(ARM64_OUT)/,$(ARM64_ASM:.S=.o) $(ARM64_CORE:.c=.o) libc_min.o \
              $(addprefix leg_,$(ARM64_LEG:.c=.o)) $(addprefix fp_,$(notdir $(ARM64_FP:.c=.o))) stb_image.o svg.o)

$(ARM64_OUT)/%.o: $(ARM64_DIR)/%.S | $(ARM64_OUT)
	$(ARM64_CC) $(ARM64_CFLAGS) -c $< -o $@
$(ARM64_OUT)/%.o: $(ARM64_DIR)/%.c | $(ARM64_OUT)
	$(ARM64_CC) $(ARM64_CFLAGS) -c $< -o $@
$(ARM64_OUT)/libc_min.o: $(ARM64_DIR)/libc_min.c | $(ARM64_OUT)
	$(ARM64_CC) $(ARM64_CFLAGS) -fno-builtin -c $< -o $@
$(ARM64_OUT)/leg_%.o: kernel/%.c | $(ARM64_OUT)
	$(ARM64_CC) $(ARM64_LEGACY) -c $< -o $@
$(ARM64_OUT)/fp_%.o: kernel/%.c | $(ARM64_OUT)
	$(ARM64_CC) $(ARM64_FPFLAGS) -c $< -o $@
$(ARM64_OUT)/fp_%.o: kernel/wm/%.c kernel/wm/wm_internal.h | $(ARM64_OUT)
	$(ARM64_CC) $(ARM64_FPFLAGS) -c $< -o $@
$(ARM64_OUT)/stb_image.o: kernel/stb_image_impl.c | $(ARM64_OUT)
	$(ARM64_CC) $(ARM64_FPFLAGS) -w -I kernel/stb_stubs -c $< -o $@
# nanosvg (vendor/nanosvg, zlib licence): app icons in SVG; libc bits in kernel/svg_stubs
NANOSVG_REV := 239e102ec2c691f2902e20ace2ed36ee4a35cfe6
vendor/nanosvg/nanosvg.h vendor/nanosvg/nanosvgrast.h:
	mkdir -p vendor/nanosvg
	curl -sfL -o $@ https://raw.githubusercontent.com/memononen/nanosvg/$(NANOSVG_REV)/src/$(notdir $@)
$(ARM64_OUT)/svg.o: kernel/svg_impl.c vendor/nanosvg/nanosvg.h vendor/nanosvg/nanosvgrast.h | $(ARM64_OUT)
	$(ARM64_CC) $(ARM64_FPFLAGS) -w -I kernel/svg_stubs -c $< -o $@
$(ARM64_OUT):
	mkdir -p $@

kernel/gfx_fonts.c: tools/gen_fonts.py
	python3 tools/gen_fonts.py >/dev/null

$(ARM64_ELF): $(ARM64_OBJS) $(ARM64_DIR)/linker.ld
	$(ARM64_LD) -T $(ARM64_DIR)/linker.ld $(ARM64_OBJS) -o $@

-include $(ARM64_OBJS:.o=.d)

# ── ARM64 userland ─────────────────────────────────────────────────────────
ARM64_UCC := aarch64-linux-musl-gcc
ARM64_ULD := -static -Wl,-Ttext-segment=0x80000000
DOOM_DIR  := vendor/doomgeneric-src/doomgeneric
DOOM_SRC  := $(addprefix $(DOOM_DIR)/,dummy.c am_map.c doomdef.c doomstat.c dstrings.c d_event.c d_items.c \
  d_iwad.c d_loop.c d_main.c d_mode.c d_net.c f_finale.c f_wipe.c g_game.c hu_lib.c hu_stuff.c info.c \
  i_cdmus.c i_endoom.c i_joystick.c i_scale.c i_sound.c i_system.c i_timer.c memio.c m_argv.c m_bbox.c \
  m_cheat.c m_config.c m_controls.c m_fixed.c m_menu.c m_misc.c m_random.c p_ceilng.c p_doors.c p_enemy.c \
  p_floor.c p_inter.c p_lights.c p_map.c p_maputl.c p_mobj.c p_plats.c p_pspr.c p_saveg.c p_setup.c \
  p_sight.c p_spec.c p_switch.c p_telept.c p_tick.c p_user.c r_bsp.c r_data.c r_draw.c r_main.c \
  r_plane.c r_segs.c r_sky.c r_things.c sha1.c sounds.c statdump.c st_lib.c st_stuff.c s_sound.c tables.c \
  v_video.c wi_stuff.c w_checksum.c w_file.c w_main.c w_wad.c z_zone.c w_file_stdc.c i_input.c i_video.c \
  doomgeneric.c)

vendor/doomgeneric-src:
	git clone --depth 1 https://github.com/ozkl/doomgeneric.git $@

test/armdoom: test/doom_hyena.c test/hyenawm.c test/hyenawm.h | vendor/doomgeneric-src  ## DOOM (GPLv2) for ARM64
	$(ARM64_UCC) $(ARM64_ULD) -O2 -w -DNORMALUNIX -DLINUX -I $(DOOM_DIR) -I test -o $@ \
	  $(DOOM_SRC) test/doom_hyena.c test/hyenawm.c

test/threadtest: test/threadtest.c   ## threads & signals conformance test (ARM64)
	$(ARM64_UCC) -static -O2 -pthread -o $@ $<
test/cowfork: test/cowfork.c   ## copy-on-write fork test (ARM64)
	$(ARM64_UCC) -static -O2 -o $@ $<
# Wayland compositor bridge (static: libwayland-server built by tools/build-wayland.sh)
WL_DIR := vendor/wl-arm64
vendor/wl-arm64/libwayland-server.a:
	tools/build-wayland.sh
XCB_LIBS := $(addprefix prebuilt/alpine/sysroot/usr/lib/,libxcb-composite.a libxcb-render.a libxcb-xfixes.a libxcb.a)
userland/hyena-wl/hyena-wl: userland/hyena-wl/hyena-wl.c userland/hyena-wl/xwm.c userland/hyena-wl/xau_stub.c vendor/wl-arm64/libwayland-server.a   ## Wayland compositor + X window manager (ARM64)
	$(ARM64_UCC) -static -O2 -Wall -Wextra -Wno-unused-parameter -I$(WL_DIR)/proto -Ivendor/wayland-1.23.1/src \
	  -Iprebuilt/alpine/sysroot/usr/include -o $@ $< userland/hyena-wl/xau_stub.c $(WL_DIR)/proto/xdg-shell-protocol.c \
	  $(WL_DIR)/proto/xdg-decoration-unstable-v1-protocol.c $(WL_DIR)/proto/server-decoration-protocol.c \
	  $(WL_DIR)/libwayland-server.a $(XCB_LIBS) prebuilt/alpine/sysroot/usr/lib/libffi.a
test/shmtest: test/shmtest.c   ## shared memory (memfd, MAP_SHARED, /dev/shm) test (ARM64)
	$(ARM64_UCC) -static -O2 -o $@ $<
test/sysvshmtest: test/sysvshmtest.c   ## System V shared memory test (ARM64)
	$(ARM64_UCC) -static -O2 -o $@ $<
test/mapprivtest: test/mapprivtest.c   ## MAP_PRIVATE of a memory object follows it until written (ARM64)
	$(ARM64_UCC) -static -O2 -o $@ $<
test/binfmttest: test/binfmttest.c   ## binfmt_misc test (ARM64, run as root)
	$(ARM64_UCC) -static -O2 -o $@ $<
test/randtest: test/randtest.c   ## random number generator test (ARM64)
	$(ARM64_UCC) -static -O2 -o $@ $<
test/inotifytest: test/inotifytest.c   ## inotify test (ARM64)
	$(ARM64_UCC) -static -O2 -o $@ $<
test/mmthreadtest: test/mmthreadtest.c   ## threads changing one address space at once (ARM64)
	$(ARM64_UCC) -static -O2 -pthread -o $@ $<
test/mprottest: test/mprottest.c   ## memory protection and file mapping test (ARM64)
	$(ARM64_UCC) -static -O1 -o $@ $<
test/seccomptest: test/seccomptest.c   ## seccomp-bpf and prctl test (ARM64)
	$(ARM64_UCC) -static -O2 -pthread -o $@ $<
test/nstest: test/nstest.c   ## namespaces, capabilities, chroot test (ARM64, run as a user)
	$(ARM64_UCC) -static -O2 -o $@ $<
test/futextest: test/futextest.c   ## futex semantics and wake-up reliability test (ARM64)
	$(ARM64_UCC) -static -O2 -pthread -o $@ $<
test/evtest: test/evtest.c   ## epoll/eventfd/timerfd/signalfd/AF_UNIX conformance test (ARM64)
	$(ARM64_UCC) -static -O2 -o $@ $<

test/armbrowser: test/browser_lh.cpp test/hyenawm.c test/trust_anchors.c vendor/liblitehtml-arm64.a vendor/libbearssl-arm64.a  ## litehtml browser for ARM64
	$(ARM64_UCC) -O2 -c test/hyenawm.c -o $(ARM64_OUT)/hyenawm_user.o
	aarch64-linux-musl-g++ -std=c++17 $(ARM64_ULD) -O2 -DNDEBUG -w -I vendor/litehtml/include \
	  -I vendor/litehtml/include/litehtml -I vendor/bearssl/inc -Ikernel -o $@ test/browser_lh.cpp \
	  $(ARM64_OUT)/hyenawm_user.o vendor/liblitehtml-arm64.a vendor/libbearssl-arm64.a

# Alpine Linux userland (unmodified static aarch64 binaries, GPLv2).
ALPINE_MIRROR := https://dl-cdn.alpinelinux.org/alpine/v3.22/main/aarch64
BUSYBOX_APK   := busybox-static-1.37.0-r20.apk
prebuilt/alpine/busybox:
	mkdir -p prebuilt/alpine/tmp
	curl -fsSL -o prebuilt/alpine/tmp/bb.apk $(ALPINE_MIRROR)/$(BUSYBOX_APK)
	tar xzf prebuilt/alpine/tmp/bb.apk -C prebuilt/alpine/tmp 2>/dev/null; true
	cp prebuilt/alpine/tmp/bin/busybox.static $@ && chmod 755 $@ && rm -rf prebuilt/alpine/tmp

# doas (ISC licence): privilege elevation for the desktop user (setuid root).
DOAS_APK := doas-6.8.2-r8.apk
prebuilt/alpine/$(DOAS_APK):
	mkdir -p prebuilt/alpine
	curl -fsSL -o $@ $(ALPINE_MIRROR)/$(DOAS_APK)

.PHONY: arm64 arm64-rootfs arm64-clean
arm64: $(ARM64_ELF)                       ## build the ARM64 kernel
# Alpine Linux minirootfs: base of the system disk (musl, busybox, apk).
MINIROOTFS     := alpine-minirootfs-3.22.8-aarch64.tar.gz
MINIROOTFS_SHA := 36091efacd083c1cf5a8c837272530bff4fc72db1fbfdef559f52de0d890bca4
prebuilt/alpine/minirootfs.tar.gz:
	mkdir -p prebuilt/alpine
	curl -fsSL -o $@.part https://dl-cdn.alpinelinux.org/alpine/v3.22/releases/aarch64/$(MINIROOTFS)
	echo "$(MINIROOTFS_SHA)  $@.part" | shasum -a 256 -c - >/dev/null && mv $@.part $@

arm64-rootfs: prebuilt/alpine/busybox prebuilt/alpine/minirootfs.tar.gz prebuilt/alpine/$(DOAS_APK) build/hyena-install   ## build build/rootfs.img (system disk)
	tools/mkrootfs.sh

# ── Booting like a real machine: UEFI ──────────────────────────────────────
# hyenaboot (boot/efi) is a PE/COFF EFI application: clang + lld-link (LLVM).
LLVM_BIN ?= $(firstword $(wildcard /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin /usr/lib/llvm-19/bin /usr/bin))
LLD_LINK ?= $(firstword $(wildcard /opt/homebrew/bin/lld-link /opt/homebrew/opt/lld/bin/lld-link $(LLVM_BIN)/lld-link) lld-link)
build/BOOTAA64.EFI: boot/efi/hyenaboot.c boot/efi/efi.h   ## the UEFI boot loader
	@mkdir -p build
	$(LLVM_BIN)/clang -target aarch64-unknown-windows -ffreestanding -fno-stack-protector -fshort-wchar \
	  -mgeneral-regs-only -O2 -Wall -c boot/efi/hyenaboot.c -o build/hyenaboot.obj
	$(LLD_LINK) /subsystem:efi_application /entry:efi_main /nodefaultlib /out:$@ build/hyenaboot.obj
build/hyena-install: userland/hyena-install/hyena-install.c   ## the installer's disk worker
	@mkdir -p build
	$(ARM64_UCC) -static -O2 -Wall -o $@ $<

.PHONY: arm64-disk arm64-installer
arm64-disk: $(ARM64_ELF) build/BOOTAA64.EFI   ## build/hyenaos.img: an installed system (UEFI, GPT)
	python3 tools/mkdisk.py system build/hyenaos.img --root build/rootfs.img --size 8G
arm64-installer: $(ARM64_ELF) build/BOOTAA64.EFI   ## build/hyenaos-installer.img: the installation medium
	python3 tools/mkdisk.py installer build/hyenaos-installer.img --root build/rootfs.img
arm64-clean:
	rm -rf $(ARM64_OUT) $(ARM64_ELF)
