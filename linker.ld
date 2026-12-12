ENTRY(_start)

SECTIONS {
    /* Load the kernel at 1 MiB, standard for multiboot kernels */
    . = 1M;

    .text BLOCK(4K) : ALIGN(4K) {
        KEEP(*(.multiboot))   /* multiboot header must be in the first 8 KiB */
        *(.text .text.*)
    }

    .rodata BLOCK(4K) : ALIGN(4K) {
        *(.rodata .rodata.*)
    }

    .data BLOCK(4K) : ALIGN(4K) {
        *(.data .data.*)
    }

    .bss BLOCK(4K) : ALIGN(4K) {
        *(COMMON)
        *(.bss .bss.*)
    }

    . = ALIGN(4K);
    _kernel_end = .;

    /DISCARD/ : {
        *(.comment) *(.note .note.*) *(.eh_frame .eh_frame_hdr)
    }
}
