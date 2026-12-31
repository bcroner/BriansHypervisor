.section .text.boot, "ax"
.global _start
_start:
    ldr     x1, =__stack_top
    mov     sp, x1
    mov     x1, #(3 << 20)          // allow FP/SIMD: the compiler may use it
    msr     cpacr_el1, x1
    isb
    ldr     x1, =__bss_start
    ldr     x2, =__bss_end
1:  cmp     x1, x2
    b.hs    2f
    stp     xzr, xzr, [x1], #16
    b       1b
2:  bl      guest_main
    ldr     x0, =0x84000008         // PSCI SYSTEM_OFF
    hvc     #0
3:  wfe
    b       3b
