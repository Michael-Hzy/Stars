ENTRY(_start)
SECTIONS {
    . = 0x7E00;

    .text : {
        *(.text._start)
        *(.text)
    }

    .rodata : { *(.rodata*) }
    .data   : { *(.data*) }

    /* The 0xE0000..0xFFFFF window is BIOS ROM on PC/QEMU and ignores writes;
     * place BSS above 1 MiB so large font/frame caches stay in real RAM. */
    . = 0x00100000;
    .bss : {
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        __bss_end = .;
    }

    /DISCARD/ : {
        *(.note*)
        *(.comment)
        *(.eh_frame*)
    }
}