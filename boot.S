/* Multiboot 1 header, entry point, GDT and interrupt stubs.
 * GNU as (AT&T syntax), run through the C preprocessor by gcc. */

#define MB_MAGIC  0x1BADB002
#define MB_FLAGS  0x00000007      /* page-align | memory info | video mode */

/* ── Multiboot header ─────────────────────────────────────────────────────── */
    .section .multiboot, "a"
    .align 4
    .long MB_MAGIC
    .long MB_FLAGS
    .long -(MB_MAGIC + MB_FLAGS)
    .long 0, 0, 0, 0, 0           /* a.out address fields: unused for ELF */
    .long 0                       /* mode_type: 0 = linear framebuffer */
    .long 800                     /* preferred width  */
    .long 600                     /* preferred height */
    .long 32                      /* preferred depth  */

/* ── Stack ────────────────────────────────────────────────────────────────── */
    .section .bss
    .align 16
stack_bottom:
    .skip 16384
stack_top:

/* ── GDT ──────────────────────────────────────────────────────────────────── *
 * Multiboot leaves the bootloader's GDT in place but does not promise where
 * it lives or which selectors it uses (GRUB: code=0x10, QEMU -kernel:
 * code=0x08).  Interrupt gates need a known code selector, so install our
 * own flat GDT before anything else. */
    .section .data
    .align 8
gdt:
    .quad 0x0000000000000000      /* 0x00 null */
    .quad 0x00CF9A000000FFFF      /* 0x08 code: base 0, limit 4 GiB, 32-bit */
    .quad 0x00CF92000000FFFF      /* 0x10 data: base 0, limit 4 GiB, 32-bit */
gdt_end:
    .align 4
    .word 0
gdtr:
    .word gdt_end - gdt - 1
    .long gdt

/* ── Entry ────────────────────────────────────────────────────────────────── */
    .text
    .global _start
    .type _start, @function
_start:
    cli
    cld
    mov   $stack_top, %esp
    lgdt  gdtr
    ljmp  $0x08, $1f
1:  mov   $0x10, %cx
    mov   %cx, %ds
    mov   %cx, %es
    mov   %cx, %fs
    mov   %cx, %gs
    mov   %cx, %ss
    sub   $8, %esp                /* keep the stack 16-byte aligned at the call */
    push  %ebx                    /* arg 2: multiboot info pointer */
    push  %eax                    /* arg 1: multiboot magic */
    call  kernel_main
1:  cli
    hlt
    jmp   1b

/* ── Interrupt stubs ──────────────────────────────────────────────────────── *
 * Vectors 0-31 are CPU exceptions, 32-47 the remapped PIC IRQs.  Each stub
 * pushes a uniform frame (dummy error code where the CPU pushes none) and
 * jumps to the common path, which calls interrupt_dispatch(frame *). */
.macro ISR_NOERR n
isr\n:
    push  $0
    push  $\n
    jmp   isr_common
.endm

.macro ISR_ERR n
isr\n:
    push  $\n
    jmp   isr_common
.endm

ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_ERR   29
ISR_ERR   30
ISR_NOERR 31
ISR_NOERR 32
ISR_NOERR 33
ISR_NOERR 34
ISR_NOERR 35
ISR_NOERR 36
ISR_NOERR 37
ISR_NOERR 38
ISR_NOERR 39
ISR_NOERR 40
ISR_NOERR 41
ISR_NOERR 42
ISR_NOERR 43
ISR_NOERR 44
ISR_NOERR 45
ISR_NOERR 46
ISR_NOERR 47

isr_common:
    pusha
    cld
    push  %esp                    /* arg: pointer to the saved frame */
    call  interrupt_dispatch
    add   $4, %esp
    popa
    add   $8, %esp                /* drop vector + error code */
    iret

/* Any other vector (stray APIC interrupts etc.): just return. */
    .global isr_ignore
isr_ignore:
    iret

/* Table of the 48 stub addresses, used by C to fill the IDT. */
    .section .rodata
    .align 4
    .global isr_table
isr_table:
    .long isr0,  isr1,  isr2,  isr3,  isr4,  isr5,  isr6,  isr7
    .long isr8,  isr9,  isr10, isr11, isr12, isr13, isr14, isr15
    .long isr16, isr17, isr18, isr19, isr20, isr21, isr22, isr23
    .long isr24, isr25, isr26, isr27, isr28, isr29, isr30, isr31
    .long isr32, isr33, isr34, isr35, isr36, isr37, isr38, isr39
    .long isr40, isr41, isr42, isr43, isr44, isr45, isr46, isr47

    .section .note.GNU-stack, "", @progbits
