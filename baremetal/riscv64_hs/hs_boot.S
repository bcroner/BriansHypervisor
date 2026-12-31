# BriansHypervisor Type-1, RISC-V HS-mode: entry points, trap vector, world switch.
# CSRs are given by number so that any RV64 assembler accepts them.

#define CSR_HSTATUS 0x600
#define STACK_SHIFT 14
#define MAX_HARTS   8

.section .text.boot, "ax"
.global _hs_start
_hs_start:                      # a0 = hart id, a1 = device tree
    csrw    sie, zero
    la      t0, __bss_start
    la      t1, __bss_end
1:  bgeu    t0, t1, 2f
    sd      zero, 0(t0)
    addi    t0, t0, 8
    j       1b
2:  call    hart_init
    call    hs_hypervisor_main
    j       hang

# SBI hart_start lands here. a0 = hart id, a1 = struct boot_spec *
.global secondary_entry
secondary_entry:
    csrw    sie, zero
    call    hart_init
    call    hs_secondary_main
.global hang
hang:
    wfi
    j       hang

# Per-hart stack and trap vector; keeps a0 and a1.
hart_init:
    li      t0, MAX_HARTS
    bgeu    a0, t0, hang
    la      t1, __stacks
    addi    t0, a0, 1
    slli    t0, t0, STACK_SHIFT
    add     sp, t1, t0
    la      t0, hs_trap_vector
    csrw    stvec, t0
    csrw    sscratch, zero      # zero means "running in the hypervisor"
    ret

# struct guest_frame { u64 x[32]; }, x[2] = guest sp
.align 2
hs_trap_vector:
    csrrw   sp, sscratch, sp
    beqz    sp, 1f
    addi    sp, sp, -256
    sd      ra, 8(sp)
    sd      gp, 24(sp)
    sd      tp, 32(sp)
    sd      t0, 40(sp)
    sd      t1, 48(sp)
    sd      t2, 56(sp)
    sd      s0, 64(sp)
    sd      s1, 72(sp)
    sd      a0, 80(sp)
    sd      a1, 88(sp)
    sd      a2, 96(sp)
    sd      a3, 104(sp)
    sd      a4, 112(sp)
    sd      a5, 120(sp)
    sd      a6, 128(sp)
    sd      a7, 136(sp)
    sd      s2, 144(sp)
    sd      s3, 152(sp)
    sd      s4, 160(sp)
    sd      s5, 168(sp)
    sd      s6, 176(sp)
    sd      s7, 184(sp)
    sd      s8, 192(sp)
    sd      s9, 200(sp)
    sd      s10, 208(sp)
    sd      s11, 216(sp)
    sd      t3, 224(sp)
    sd      t4, 232(sp)
    sd      t5, 240(sp)
    sd      t6, 248(sp)
    csrrw   t0, sscratch, zero
    sd      t0, 16(sp)
    mv      a0, sp
    call    handle_hs_vmexit
    ld      t0, 16(sp)
    ld      ra, 8(sp)
    ld      gp, 24(sp)
    ld      tp, 32(sp)
    ld      t1, 48(sp)
    ld      t2, 56(sp)
    ld      s0, 64(sp)
    ld      s1, 72(sp)
    ld      a0, 80(sp)
    ld      a1, 88(sp)
    ld      a2, 96(sp)
    ld      a3, 104(sp)
    ld      a4, 112(sp)
    ld      a5, 120(sp)
    ld      a6, 128(sp)
    ld      a7, 136(sp)
    ld      s2, 144(sp)
    ld      s3, 152(sp)
    ld      s4, 160(sp)
    ld      s5, 168(sp)
    ld      s6, 176(sp)
    ld      s7, 184(sp)
    ld      s8, 192(sp)
    ld      s9, 200(sp)
    ld      s10, 208(sp)
    ld      s11, 216(sp)
    ld      t3, 224(sp)
    ld      t4, 232(sp)
    ld      t5, 240(sp)
    ld      t6, 248(sp)
    csrw    sscratch, t0        # guest sp, swapped in below
    ld      t0, 40(sp)
    addi    sp, sp, 256
    csrrw   sp, sscratch, sp
    sret
1:  csrrw   sp, sscratch, sp    # fault inside the hypervisor
    call    hs_unexpected
    j       hang

.global enter_vs_guest          # a0 = entry, a1 = hart id, a2 = guest a1
enter_vs_guest:
    csrw    sepc, a0
    li      t0, (1 << 7) | (1 << 8)     # hstatus.SPV | SPVP: return to VS-mode
    csrs    CSR_HSTATUS, t0
    li      t0, (1 << 8)                # sstatus.SPP = S
    csrs    sstatus, t0
    # The next trap starts from the top of this hart's stack.
    la      t1, __stacks
    addi    t0, a1, 1
    slli    t0, t0, STACK_SHIFT
    add     t1, t1, t0
    csrw    sscratch, t1
    mv      a0, a1
    mv      a1, a2
    li      sp, 0
    li      a2, 0
    sret

# Built-in VS-mode guest, used when no kernel is supplied. Position independent.
.section .rodata
.global builtin_guest
.global builtin_guest_end
.align 4
builtin_guest:
    li      s1, 0x10000000
    lla     a1, 10f
    jal     ra, 9f
    li      a7, 0x0A485642      # hypervisor version call
    li      a6, 0
    ecall
    bnez    a0, 3f
    li      t0, 0x42485601      # "BHV", 1
    bne     a1, t0, 3f
    lla     a1, 11f
    jal     ra, 9f
    li      t0, 0x80200000      # read hypervisor memory: must come back as zero
    ld      t1, 0(t0)
    bnez    t1, 3f
    lla     a1, 12f
    jal     ra, 9f
    li      t0, 0x0C201000      # PLIC hart 0 S-context threshold, trapped and emulated
    li      t1, 3
    sw      t1, 0(t0)
    lw      t2, 0(t0)
    sw      zero, 0(t0)
    bne     t1, t2, 3f
    lla     a1, 13f
    jal     ra, 9f
3:  li      a7, 0x53525354      # SBI SRST shutdown
    li      a6, 0
    li      a0, 0
    li      a1, 0
    ecall
4:  j       4b
9:  lbu     t0, 0(a1)           # puts(a1)
    beqz    t0, 5f
    sb      t0, 0(s1)
    addi    a1, a1, 1
    j       9b
5:  ret
10: .asciz "[VS guest] running in VS-mode\n"
11: .asciz "[VS guest] hypercall answered\n"
12: .asciz "[VS guest] hypervisor memory is isolated\n"
13: .asciz "[VS guest] interrupt controller access is trapped and emulated\n[VS guest] PASS\n"
    .align 3
builtin_guest_end:
