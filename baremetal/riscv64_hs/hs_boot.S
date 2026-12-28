.section .text.boot
.global _hs_start
.extern hs_hypervisor_main
.extern __hs_stack_top

_hs_start:
    la sp, __hs_stack_top

    // Install HS-mode trap vector
    la t0, hs_trap_vector
    csrw stvec, t0

    // Delegate standard VS-mode traps to VS-mode (medeleg / hedeleg)
    li t0, 0xB109
    csrw hedeleg, t0

    call hs_hypervisor_main

.Lhs_hang:
    wfi
    j .Lhs_hang

.align 4
.global hs_trap_vector
hs_trap_vector:
    addi sp, sp, -32
    sd a0, 0(sp)
    sd a1, 8(sp)
    csrr a0, scause
    csrr a1, sepc
    call handle_hs_vmexit
    csrr t0, sepc
    addi t0, t0, 4
    csrw sepc, t0
    ld a0, 0(sp)
    ld a1, 8(sp)
    addi sp, sp, 32
    sret

.global enter_vs_guest
enter_vs_guest:
    // a0 = guest entry PC, a1 = hartid, a2 = DTB GPA
    csrw sepc, a0
    // Set hstatus.SPV = 1 (virtualization mode on sret)
    li t0, (1 << 7)
    csrs hstatus, t0
    // Set sstatus.SPP = 1 (Supervisor / VS-mode)
    li t0, (1 << 8)
    csrs sstatus, t0
    mv a0, a1
    mv a1, a2
    sret
