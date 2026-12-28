#include <cstdint>

namespace {
volatile uint32_t* const PL011_DR = reinterpret_cast<volatile uint32_t*>(0x09000000);

void el2_puts(const char* s) {
    while (*s) {
        *PL011_DR = static_cast<uint32_t>(*s++);
    }
}
}

extern "C" void enter_el1_guest(uint64_t entry_pc, uint64_t guest_sp, uint64_t dtb_gpa);

extern "C" void handle_el2_vmexit(uint64_t esr, uint64_t elr, uint64_t far) {
    uint32_t ec = (esr >> 26) & 0x3F;
    if (ec == 0x16) {
        el2_puts("[BHV Type-1 EL2] Trapped Guest HVC Hypercall\n");
    } else if (ec == 0x24) {
        el2_puts("[BHV Type-1 EL2] Trapped Stage-2 Data Abort (MMIO)\n");
    }
    (void)elr;
    (void)far;
}

extern "C" void el2_hypervisor_main() {
    el2_puts("=== BriansHypervisor Type-1 Bare-Metal ARM64 EL2 Hypervisor ===\n");
    el2_puts("[BHV EL2] VBAR_EL2 & HCR_EL2 initialized. Ready to eret into EL1 Guest.\n");
}
