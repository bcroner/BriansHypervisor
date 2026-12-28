.section .text.boot
.global _el2_start
.extern el2_hypervisor_main
.extern __el2_stack_top

_el2_start:
    mrs x0, CurrentEL
    lsr x0, x0, #2
    cmp x0, #2
    b.ne .Lhang

    // Setup EL2 stack
    ldr x0, =__el2_stack_top
    mov sp, x0

    // Install EL2 Exception Vector Table
    ldr x0, =el2_vectors
    msr vbar_el2, x0

    // Configure HCR_EL2: RW=1 (AArch64 EL1), IMO=1, FMO=1, TVM=0
    mov x0, #(1 << 31)
    orr x0, x0, #(1 << 4)
    orr x0, x0, #(1 << 3)
    msr hcr_el2, x0

    // Allow EL1 access to physical timer & counters (CNTHCTL_EL2)
    mov x0, #3
    msr cnthctl_el2, x0
    msr cntvoff_el2, xzr
    isb

    bl el2_hypervisor_main

.Lhang:
    wfe
    b .Lhang

.align 11
.global el2_vectors
el2_vectors:
    // Current EL with SP0
    .align 7
    b el2_sync_handler
    .align 7
    b el2_irq_handler
    .align 7
    b .Lhang
    .align 7
    b .Lhang
    // Current EL with SPx
    .align 7
    b el2_sync_handler
    .align 7
    b el2_irq_handler
    .align 7
    b .Lhang
    .align 7
    b .Lhang
    // Lower EL using AArch64 (Guest EL1 Traps -> EL2!)
    .align 7
    b el2_guest_exit_sync
    .align 7
    b el2_irq_handler
    .align 7
    b .Lhang
    .align 7
    b .Lhang
    // Lower EL using AArch32
    .align 7
    b .Lhang
    .align 7
    b .Lhang
    .align 7
    b .Lhang
    .align 7
    b .Lhang

el2_sync_handler:
el2_irq_handler:
    eret

el2_guest_exit_sync:
    stp x0, x1, [sp, #-16]!
    stp x2, x3, [sp, #-16]!
    mrs x0, esr_el2
    mrs x1, elr_el2
    mrs x2, far_el2
    bl handle_el2_vmexit
    // Advance ELR_EL2 past trapped 4-byte instruction
    mrs x0, elr_el2
    add x0, x0, #4
    msr elr_el2, x0
    ldp x2, x3, [sp], #16
    ldp x0, x1, [sp], #16
    eret

.global enter_el1_guest
enter_el1_guest:
    // x0 = guest entry PC, x1 = guest SP, x2 = DTB GPA
    msr elr_el2, x0
    msr sp_el1, x1
    mov x3, #0x3c5          // EL1h, DAIF masked
    msr spsr_el2, x3
    mov x0, x2              // Pass DTB GPA in X0 to guest kernel
    eret
