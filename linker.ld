ENTRY(_start)

SECTIONS {
    /* Load the kernel at 1 MiB, standard for multiboot kernels */
    . = 1M;

    .text BLOCK(4K) : ALIGN(4K) {
        *(.multiboot)   /* multiboot header must come first */
        *(.text)
    }

    .rodata BLOCK(4K) : ALIGN(4K) {
        *(.rodata)
    }

    .data BLOCK(4K) : ALIGN(4K) {
        *(.data)
    }

    .bss BLOCK(4K) : ALIGN(4K) {
        *(COMMON)
        *(.bss)
    }
}
