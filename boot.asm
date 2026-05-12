; Multiboot header constants (Multiboot 1)
MBOOT_MAGIC     equ 0x1BADB002
MBOOT_ALIGN     equ 1 << 0
MBOOT_MEMINFO   equ 1 << 1
MBOOT_FLAGS     equ MBOOT_ALIGN | MBOOT_MEMINFO
MBOOT_CHECKSUM  equ -(MBOOT_MAGIC + MBOOT_FLAGS)

section .multiboot
align 4
    dd MBOOT_MAGIC
    dd MBOOT_FLAGS
    dd MBOOT_CHECKSUM

; 16 KiB stack in BSS
section .bss
align 16
stack_bottom:
    resb 16384
stack_top:

; Mark stack as non-executable to suppress linker warning
section .note.GNU-stack noalloc noexec nowrite progbits

section .text
global _start
global irq0_stub
global irq5_stub
global irq_default_stub
extern kernel_main
extern irq0_handler
extern sb16_irq_handler

_start:
    mov esp, stack_top
    push ebx        ; arg 2: multiboot info pointer (physical address)
    push eax        ; arg 1: multiboot magic number
    call kernel_main
    ; kernel_main should never return, but halt just in case
.hang:
    cli
    hlt
    jmp .hang

; Default stub for all unhandled vectors — sends EOI (safe) and returns
irq_default_stub:
    push eax
    mov al, 0x20
    out 0x20, al
    pop eax
    iret

; IRQ 0 stub (PIT timer) — calls C handler which prints diagnostic
irq0_stub:
    pusha
    call irq0_handler
    popa
    iret

; IRQ 5 stub (Sound Blaster 16)
irq5_stub:
    pusha
    call sb16_irq_handler
    popa
    iret
