ENTRY(_hs_start)

SECTIONS {
    . = 0x80200000;
    .text : {
        *(.text.boot)
        *(.text*)
    }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss : ALIGN(16) {
        *(.bss*)
        *(COMMON)
    }
    . = ALIGN(4096);
    __hs_stack_top = . + 0x10000;
}
