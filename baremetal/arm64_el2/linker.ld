ENTRY(_el2_start)

/* Linked at 128 MB into RAM on QEMU "virt" so that a guest Linux can take the
 * start of memory. The image carries an ARM64 Linux header, so any boot loader
 * that can start a kernel can start the hypervisor. */
__hyp_base = 0x48000000;

SECTIONS {
    . = __hyp_base;
    .text : {
        *(.text.boot)
        *(.text*)
    }
    .rodata : ALIGN(16) { *(.rodata*) }
    .data : ALIGN(16) { *(.data*) }
    . = ALIGN(4096);
    __image_end = .;
    .bss (NOLOAD) : ALIGN(4096) {
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }
    . = ALIGN(4096);
    __stacks = .;
    . += 8 * 0x4000;
    __stacks_end = .;

    /* The whole 2 MB block belongs to the hypervisor and is hidden from the guest. */
    ASSERT(. <= __hyp_base + 0x200000, "hypervisor image exceeds its 2 MB block")
    /DISCARD/ : { *(.note*) *(.comment*) *(.eh_frame*) }
}
