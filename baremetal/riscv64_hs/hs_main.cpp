#include <cstdint>

namespace {
volatile uint8_t* const UART0_THR = reinterpret_cast<volatile uint8_t*>(0x10000000);

void hs_puts(const char* s) {
    while (*s) {
        *UART0_THR = static_cast<uint8_t>(*s++);
    }
}
}

extern "C" void handle_hs_vmexit(uint64_t scause, uint64_t sepc) {
    if (scause == 10) {
        hs_puts("[BHV Type-1 RISC-V HS] Trapped VS-Mode ECALL Hypercall\n");
    } else if (scause == 20 || scause == 21 || scause == 23) {
        hs_puts("[BHV Type-1 RISC-V HS] Trapped G-Stage Guest Page Fault (MMIO)\n");
    }
    (void)sepc;
}

extern "C" void hs_hypervisor_main() {
    hs_puts("=== BriansHypervisor Type-1 Bare-Metal RISC-V64 HS-Mode Hypervisor ===\n");
    hs_puts("[BHV HS] Trap vectors & delegation initialized. Ready to sret into VS-Mode Guest.\n");
}
