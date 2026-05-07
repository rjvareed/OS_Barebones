CC      := gcc
ASM     := nasm
LD      := ld

# -m32            : target i386 (32-bit)
# -ffreestanding  : no hosted stdlib assumptions
# -nostdlib       : don't link against libc/libgcc automatically
# -fno-builtin    : don't replace calls with compiler builtins
CFLAGS  := -m32 -ffreestanding -nostdlib -fno-builtin \
            -O2 -Wall -Wextra -fno-exceptions -fno-stack-protector

ASMFLAGS := -f elf32
LDFLAGS  := -m elf_i386 -T linker.ld --oformat=elf32-i386 -z noexecstack

OBJS    := boot.o kernel.o
KERNEL  := kernel.bin
ISO     := os.iso
ISODIR  := isodir

.PHONY: all iso run clean

all: $(KERNEL)

boot.o: boot.asm
	$(ASM) $(ASMFLAGS) -o $@ $<

kernel.o: kernel.c
	$(CC) $(CFLAGS) -c -o $@ $<

$(KERNEL): $(OBJS) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS)

# Path to GRUB's i386-pc stage files (grub-pc-bin package on Debian/Ubuntu)
GRUB_I386 := /usr/lib/grub/i386-pc

# ── ISO ──────────────────────────────────────────────────────────────────────
# Uses grub-mkimage + xorriso instead of grub-mkrescue to avoid the
# mtools/mformat dependency that grub-mkrescue requires for its EFI image.
# grub-mkimage builds a small core that loads remaining modules from the ISO.
iso: $(KERNEL)
	rm -rf $(ISODIR)
	mkdir -p $(ISODIR)/boot/grub/i386-pc
	cp $(KERNEL) $(ISODIR)/boot/
	cp grub.cfg  $(ISODIR)/boot/grub/
	cp $(GRUB_I386)/*.mod $(ISODIR)/boot/grub/i386-pc/
	cp $(GRUB_I386)/*.lst $(ISODIR)/boot/grub/i386-pc/ 2>/dev/null || true
	grub-mkimage \
		--format=i386-pc \
		--prefix=/boot/grub \
		--output=$(ISODIR)/boot/grub/core.img \
		biosdisk iso9660 multiboot normal configfile
	cat $(GRUB_I386)/cdboot.img $(ISODIR)/boot/grub/core.img \
		> $(ISODIR)/boot/grub/bios.img
	xorriso -as mkisofs \
		-iso-level 3 \
		-full-iso9660-filenames \
		-b boot/grub/bios.img \
		-no-emul-boot \
		-boot-load-size 4 \
		-boot-info-table \
		-o $(ISO) \
		$(ISODIR)
	@echo "ISO ready: $(ISO)"

# ── QEMU ─────────────────────────────────────────────────────────────────────
run: iso
	qemu-system-i386 -cdrom $(ISO) -no-reboot -no-shutdown

# ── Clean ────────────────────────────────────────────────────────────────────
clean:
	rm -f $(OBJS) $(KERNEL) $(ISO)
	rm -rf $(ISODIR)
