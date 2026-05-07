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
extern kernel_main

_start:
    mov esp, stack_top
    call kernel_main
    ; kernel_main should never return, but halt just in case
.hang:
    cli
    hlt
    jmp .hang
