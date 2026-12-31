ENTRY(_hs_start)

/* OpenSBI jumps to 0x80200000; the guest is loaded in the next 2 MB block. */
__hyp_base = 0x80200000;

SECTIONS {
    . = __hyp_base;
    .text : {
        *(.text.boot)
        *(.text*)
    }
    .rodata : ALIGN(16) { *(.rodata*) *(.srodata*) }
    .data : ALIGN(16) { *(.data*) *(.sdata*) }
    . = ALIGN(4096);
    .bss (NOLOAD) : ALIGN(4096) {
        __bss_start = .;
        *(.bss*)
        *(.sbss*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }
    . = ALIGN(4096);
    __stacks = .;
    . += 8 * 0x4000;
    ASSERT(. <= __hyp_base + 0x200000, "hypervisor image exceeds its 2 MB block")
    /DISCARD/ : { *(.note*) *(.comment*) *(.eh_frame*) *(.riscv.attributes) }
}
