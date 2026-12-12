CC := gcc
LD := ld

# -m32 -march=i686     : plain 32-bit code
# -ffreestanding       : no hosted libc assumptions
# -fno-pie -fno-pic    : fixed link address (distro gcc defaults to PIE)
# -mgeneral-regs-only  : no x87/MMX/SSE - nothing has enabled them
CFLAGS := -m32 -march=i686 -ffreestanding -fno-builtin -fno-pie -fno-pic \
          -fno-stack-protector -fno-asynchronous-unwind-tables -fcf-protection=none \
          -mgeneral-regs-only -O2 -Wall -Wextra
LDFLAGS := -m elf_i386 -T linker.ld -z noexecstack -z max-page-size=0x1000 --build-id=none

OBJS   := boot.o kernel.o console.o video.o sound.o image_bmp.o audio_wav.o
HDRS   := io.h kernel.h sound.h
KERNEL := kernel.bin
ISO    := os.iso
ISODIR := isodir
EFIDIR := efi

# Embedded binaries land in .rodata instead of objcopy's default .data
EMBED := objcopy -I binary -O elf32-i386 -B i386 \
         --rename-section .data=.rodata,alloc,load,readonly,data,contents

# ── QEMU settings ────────────────────────────────────────────────────────────
# Audio backend: pipewire, pa, alsa, sdl ... (qemu-system-i386 -audiodev help)
QEMU_AUDIO ?= pipewire
# Add e.g. QEMU_EXTRA="-accel kvm" for hardware virtualisation
QEMU_EXTRA ?=
# make run APPEND=debug  shows the boot log on screen
APPEND ?=
QEMU_COMMON = -m 256 -vga std \
              -audiodev $(QEMU_AUDIO),id=snd0 \
              -device intel-hda -device hda-duplex,audiodev=snd0 \
              -serial stdio -no-reboot $(QEMU_EXTRA)
OVMF ?= /usr/share/ovmf/OVMF.fd

.PHONY: all iso efi run run-iso run-iso-efi run-efi clean

all: $(KERNEL)

boot.o: boot.S
	$(CC) $(CFLAGS) -c -o $@ $<

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $<

audio_wav.o: audio.wav
	$(EMBED) $< $@

image_bmp.o: image.bmp
	$(EMBED) $< $@

$(KERNEL): $(OBJS) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS)
	grub-file --is-x86-multiboot $@

# ── Bootable image for real machines, VirtualBox and QEMU ────────────────────
# grub-mkrescue builds a hybrid image: it boots as a CD/DVD and, written raw
# to a USB stick (dd / Etcher / Rufus in DD mode), as a disk - on legacy BIOS
# and on UEFI, for whichever GRUB platforms are installed:
#   BIOS: grub-pc-bin          UEFI: grub-efi-amd64-bin + mtools
iso: $(KERNEL) grub.cfg
	@[ -d /usr/lib/grub/i386-pc ] || \
		echo "warning: grub-pc-bin not installed - image will not boot on legacy BIOS (or VirtualBox/QEMU defaults)"
	@[ -d /usr/lib/grub/x86_64-efi ] || \
		echo "warning: grub-efi-amd64-bin not installed - image will not boot on UEFI"
	@command -v mformat >/dev/null || [ ! -d /usr/lib/grub/x86_64-efi ] || \
		{ echo "error: mtools is required to build the UEFI part of the image"; exit 1; }
	rm -rf $(ISODIR)
	mkdir -p $(ISODIR)/boot/grub
	cp $(KERNEL) $(ISODIR)/boot/
	cp grub.cfg  $(ISODIR)/boot/grub/
	grub-mkrescue -o $(ISO) $(ISODIR)
	@echo "Image ready: $(ISO)"

# ── Standalone UEFI loader ───────────────────────────────────────────────────
# One self-contained file (GRUB + config + kernel).  Copy the efi/ tree to a
# FAT32 USB stick and it boots on 64-bit UEFI machines; needs no mtools.
efi: $(EFIDIR)/EFI/BOOT/BOOTX64.EFI

$(EFIDIR)/EFI/BOOT/BOOTX64.EFI: $(KERNEL) grub.cfg
	mkdir -p $(dir $@)
	grub-mkstandalone -O x86_64-efi -o $@ \
		--modules="multiboot normal all_video" --locales= --fonts= --themes= \
		boot/grub/grub.cfg=grub.cfg boot/kernel.bin=$(KERNEL)

# ── QEMU ─────────────────────────────────────────────────────────────────────
# Direct kernel boot: no bootloader, QEMU's built-in multiboot loader.
run: $(KERNEL)
	qemu-system-i386 $(QEMU_COMMON) -kernel $(KERNEL) -append "$(APPEND)"

# Boot the image the way a real BIOS machine would.
run-iso: iso
	qemu-system-i386 $(QEMU_COMMON) -cdrom $(ISO)

# Boot the image under UEFI firmware.
run-iso-efi: iso
	qemu-system-x86_64 $(QEMU_COMMON) -bios $(OVMF) -cdrom $(ISO)

# Boot the standalone UEFI loader from a virtual FAT drive.
run-efi: efi
	qemu-system-x86_64 $(QEMU_COMMON) -bios $(OVMF) \
		-drive file=fat:rw:$(EFIDIR),format=raw

# ── Clean ────────────────────────────────────────────────────────────────────
clean:
	rm -f $(OBJS) $(KERNEL) $(ISO)
	rm -rf $(ISODIR) $(EFIDIR)
