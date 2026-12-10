ENTRY(_start)

MEMORY {
    RAM (rwx) : ORIGIN = 0x00000000, LENGTH = 0x00001000
}

SECTIONS {
    .text : {
        *(.text.start)
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > RAM
    /DISCARD/ : {
        *(.comment)
        *(.eh_frame*)
        *(.riscv.attributes)
    }
}
