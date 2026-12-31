// BriansHypervisor Type-1, ARM64 EL2: entry points, vectors and world switch.

#define STACK_SHIFT 14          // 16 KB per CPU
#define MAX_CPUS    8

.section .text.boot, "ax"
.global _el2_start
_el2_start:
    // ARM64 Linux Image header: makes the raw binary bootable like a kernel.
    b       primary_entry
    .word   0
    .quad   0x8000000           // offset from the start of RAM (= __hyp_base)
    .quad   0x200000            // image size, BSS and stacks included
    .quad   0x2                 // little endian, 4K pages, 2 MB aligned
    .quad   0, 0, 0
    .ascii  "ARM\x64"
    .word   0

primary_entry:
    mov     x20, x0             // device tree from the boot loader
    mrs     x0, CurrentEL
    cmp     x0, #(2 << 2)
    b.ne    not_el2
    msr     daifset, #0xf
    adrp    x1, __bss_start
    add     x1, x1, :lo12:__bss_start
    adrp    x2, __bss_end
    add     x2, x2, :lo12:__bss_end
1:  cmp     x1, x2
    b.hs    2f
    stp     xzr, xzr, [x1], #16
    b       1b
2:  bl      cpu_init
    mov     x0, x20
    bl      el2_hypervisor_main
    b       hang

// PSCI CPU_ON lands here, still at EL2. x0 = struct boot_spec *
.global secondary_entry
secondary_entry:
    mov     x20, x0
    msr     daifset, #0xf
    bl      cpu_init
    mov     x0, x20
    bl      el2_secondary_main
    b       hang

// Not started at EL2: say so on the QEMU "virt" UART instead of dying silently.
not_el2:
    adrp    x1, msg_not_el2
    add     x1, x1, :lo12:msg_not_el2
    mov     x2, #0x09000000
1:  ldrb    w0, [x1], #1
    cbz     w0, hang
    str     w0, [x2]
    b       1b
.global hang
hang:
    wfe
    b       hang

// Per-CPU setup: stack (by MPIDR.Aff0), vectors, traps and timers.
cpu_init:
    mrs     x1, mpidr_el1
    and     x1, x1, #(MAX_CPUS - 1)
    adrp    x2, __stacks
    add     x2, x2, :lo12:__stacks
    add     x1, x1, #1
    add     x2, x2, x1, lsl #STACK_SHIFT
    mov     sp, x2
    adrp    x1, el2_vectors
    add     x1, x1, :lo12:el2_vectors
    msr     vbar_el2, x1
    mov     x1, #0x22ff         // RES1 bits only: FP, SVE and SME are not trapped
    msr     cptr_el2, x1
    isb
    mrs     x1, id_aa64pfr0_el1
    ubfx    x1, x1, #32, #4
    cbz     x1, 1f
    mov     x1, #0xf            // SVE: any vector length the CPU has
    msr     S3_4_C1_C2_0, x1    // ZCR_EL2
1:  mrs     x1, id_aa64pfr1_el1
    ubfx    x1, x1, #24, #4
    cbz     x1, 1f
    mov     x1, #0xf            // SME: any length, full instruction set
    movk    x1, #0xc000, lsl #16
    msr     S3_4_C1_C2_6, x1    // SMCR_EL2
    msr     S3_4_C1_C2_5, xzr   // SMPRIMAP_EL2
    mov     x1, #(3 << 54)      // nTPIDR2_EL0 | nSMPRI_EL1 in the fine-grained trap registers
    msr     S3_4_C1_C1_4, x1    // HFGRTR_EL2
    msr     S3_4_C1_C1_5, x1    // HFGWTR_EL2
1:  mrs     x1, id_aa64mmfr1_el1
    ubfx    x1, x1, #40, #4
    cbz     x1, 1f
    mov     x1, #0x820          // MSCEn | SMPME: memcpy instructions and streaming priorities
    msr     S3_4_C1_C2_2, x1    // HCRX_EL2
1:
    mrs     x1, mdcr_el2        // expose all PMU counters, trap nothing
    mrs     x2, id_aa64dfr0_el1
    ubfx    x2, x2, #8, #4
    cbz     x2, 1f              // no PMU
    mrs     x2, pmcr_el0
    ubfx    x1, x2, #11, #5
1:  msr     mdcr_el2, x1
    mov     x1, #3              // EL1 may use the physical counter and timer
    msr     cnthctl_el2, x1
    msr     cntvoff_el2, xzr
    mrs     x1, midr_el1
    msr     vpidr_el2, x1
    mrs     x1, mpidr_el1
    msr     vmpidr_el2, x1
    // GICv3: let EL1 use the system-register CPU interface.
    mrs     x1, id_aa64pfr0_el1
    ubfx    x1, x1, #24, #4
    cbz     x1, 2f
    mrs     x1, S3_4_C12_C9_5   // ICC_SRE_EL2
    mov     x2, #9              // SRE | Enable
    orr     x1, x1, x2
    msr     S3_4_C12_C9_5, x1
    isb
    msr     S3_4_C12_C11_0, xzr // ICH_HCR_EL2
2:  isb
    ret

.global el2_enable_stage2       // x0 = VTTBR, x1 = VTCR, x2 = HCR
el2_enable_stage2:
    msr     vtcr_el2, x1
    msr     vttbr_el2, x0
    msr     hcr_el2, x2
    isb
    tlbi    vmalls12e1is
    dsb     ish
    isb
    ret

.global el2_tlb_flush
el2_tlb_flush:
    dsb     ishst
    tlbi    vmalls12e1is
    dsb     ish
    isb
    ret

.global enter_el1_guest         // x0 = entry, x1 = guest x0
enter_el1_guest:
    msr     elr_el2, x0
    mov     x2, #0x3c5          // EL1h, DAIF masked
    msr     spsr_el2, x2
    ldr     x2, =0x30d00800     // SCTLR_EL1: MMU and caches off, RES1 bits set
    msr     sctlr_el1, x2
    msr     cntkctl_el1, xzr
    // Reclaim the whole stack: the next exit starts from its top.
    mrs     x2, mpidr_el1
    and     x2, x2, #(MAX_CPUS - 1)
    adrp    x3, __stacks
    add     x3, x3, :lo12:__stacks
    add     x2, x2, #1
    add     x3, x3, x2, lsl #STACK_SHIFT
    mov     sp, x3
    mov     x0, x1
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    isb
    eret

.global smc_call
smc_call:
    smc     #0
    ret

// struct guest_frame { u64 x[31]; u64 elr; u64 spsr; u64 pad; }
.macro SAVE_FRAME
    sub     sp, sp, #272
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    mrs     x0, elr_el2
    mrs     x1, spsr_el2
    stp     x30, x0, [sp, #240]
    str     x1, [sp, #256]
.endm

.macro VECTOR label
    .align 7
    b       \label
.endm

.section .text
.align 11
el2_vectors:
    VECTOR  el2_fault           // current EL, SP_EL0
    VECTOR  el2_fault
    VECTOR  el2_fault
    VECTOR  el2_fault
    VECTOR  el2_fault           // current EL, SP_EL2: hypervisor bug
    VECTOR  el2_fault
    VECTOR  el2_fault
    VECTOR  el2_fault
    VECTOR  guest_sync          // guest, AArch64
    VECTOR  el2_fault           // interrupts are not routed to EL2
    VECTOR  el2_fault
    VECTOR  el2_fault
    VECTOR  el2_fault           // guest, AArch32: not supported
    VECTOR  el2_fault
    VECTOR  el2_fault
    VECTOR  el2_fault

el2_fault:
    SAVE_FRAME
    mov     x0, sp
    bl      el2_unexpected
    b       hang

guest_sync:
    SAVE_FRAME
    mov     x0, sp
    bl      handle_el2_vmexit
    ldp     x30, x0, [sp, #240]
    ldr     x1, [sp, #256]
    msr     elr_el2, x0
    msr     spsr_el2, x1
    ldp     x0, x1, [sp, #0]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    add     sp, sp, #272
    eret

.section .rodata
msg_not_el2:
    .asciz "[BHV EL2] Not started at EL2 (QEMU needs -M virt,virtualization=on)\n"

// Built-in EL1 guest, used when no kernel is supplied. It proves the four things
// a Type-1 hypervisor must do: run at EL1, take hypercalls, emulate MMIO, and
// keep the guest out of hypervisor memory. Position independent; copied to RAM.
.global builtin_guest
.global builtin_guest_end
.align 4
builtin_guest:
    mrs     x0, CurrentEL
    cmp     x0, #(1 << 2)
    b.ne    3f
    adr     x1, 10f             // line 1: through the trapped UART
    mov     x2, #0x09000000
1:  ldrb    w3, [x1], #1
    cbz     w3, 2f
    str     w3, [x2]
    b       1b
2:  ldr     x0, =0xC6000001     // hypervisor version call
    hvc     #0
    ldr     x1, =0x42485601     // "BHV", 1
    cmp     x0, x1
    b.ne    3f
    adr     x1, 11f
    bl      9f
    ldr     x1, =__hyp_base     // read hypervisor memory: must come back as zero
    ldr     x0, [x1]
    cbnz    x0, 3f
    adr     x1, 12f
    bl      9f
3:  ldr     x0, =0x84000008     // PSCI SYSTEM_OFF
    smc     #0
    b       .
9:  ldrb    w3, [x1], #1        // puts(x1)
    cbz     w3, 4f
    str     w3, [x2]
    b       9b
4:  ret
10: .asciz "[EL1 guest] running at EL1, UART writes are trapped and emulated\n"
11: .asciz "[EL1 guest] hypercall answered\n"
12: .asciz "[EL1 guest] hypervisor memory is isolated\n[EL1 guest] PASS\n"
    .align 3
    .ltorg
builtin_guest_end:
