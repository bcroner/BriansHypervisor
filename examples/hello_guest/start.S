.section .text.boot
.global _start
.extern guest_main
.extern secondary_main

_start:
    // Save X0 (DTB GPA passed by BriansHypervisor)
    mov x19, x0
    movz x1, #0x0000
    movk x1, #0x43F0, lsl #16
    mov sp, x1
    mov x2, #(3 << 20)
    msr cpacr_el1, x2
    isb

    // Zero BSS
    ldr x1, =__bss_start
    ldr x2, =__bss_end
.Lbss_loop:
    cmp x1, x2
    b.ge .Lbss_done
    str xzr, [x1], #8
    b .Lbss_loop
.Lbss_done:

    mov x0, x19
    bl guest_main

.Lhalt:
    movz x0, #0x0008
    movk x0, #0x8400, lsl #16   // PSCI SYSTEM_OFF
    hvc #0
    b .Lhalt

.global secondary_entry
secondary_entry:
    mov x2, #(3 << 20)
    msr cpacr_el1, x2
    isb
    // Setup per-CPU stack at 0x43F00000 - cpu_id * 0x4000
    mrs x1, mpidr_el1
    and x1, x1, #0xFF
    mov x2, #0x4000
    mul x2, x1, x2
    movz x3, #0x0000
    movk x3, #0x43F0, lsl #16
    sub sp, x3, x2

    mov x0, x1
    bl secondary_main

    movz x0, #0x0002
    movk x0, #0x8400, lsl #16   // PSCI CPU_OFF
    hvc #0
1:  wfe
    b 1b

.global psci_call
psci_call:
    hvc #0
    ret
