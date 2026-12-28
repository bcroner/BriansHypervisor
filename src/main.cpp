#include "bhv/vcpu.hpp"
#include "bhv/memory.hpp"
#include <iostream>
#include <vector>
#include <cstring>

#ifdef __APPLE__
#include <Hypervisor/Hypervisor.h>
#endif

int main(int argc, char** argv) {
    std::cout << "=== BriansHypervisor v0.1.0 (GNU AGPL-3.0-or-later) ===\n";

#ifdef __APPLE__
    if (hv_vm_create(nullptr) != HV_SUCCESS) {
        std::cerr << "[BHV] Failed to initialize macOS Hypervisor.framework VM.\n";
        std::cerr << "      Make sure binary is codesigned with entitlements.plist!\n";
        return 1;
    }
#endif

    try {
        constexpr uint64_t RAM_BASE = 0x40000000;
        constexpr size_t RAM_SIZE = 16 * 1024 * 1024;
        bhv::GuestMemory ram(RAM_BASE, RAM_SIZE);

        const uint32_t guest_code[] = {
            0xD2A12001, // mov x1, #0x09000000 (PL011 UART MMIO base)
            0xD2800840, // mov x0, #'B'
            0x39000020, // strb w0, [x1]
            0xD2800900, // mov x0, #'H'
            0x39000020, // strb w0, [x1]
            0xD2800AC0, // mov x0, #'V'
            0x39000020, // strb w0, [x1]
            0xD2800420, // mov x0, #'!'
            0x39000020, // strb w0, [x1]
            0xD2800140, // mov x0, #'\n'
            0x39000020, // strb w0, [x1]
            0xD2800000, // mov x0, #0
            0xD4000002  // hvc #0
        };

        ram.load_binary(0, guest_code, sizeof(guest_code));

        auto vcpu = bhv::create_platform_vcpu(0);
        bhv::RegState regs{};
        regs.pc = RAM_BASE;
        regs.flags = 0x3c5;
        vcpu->set_regs(regs);

        std::cout << "[BHV] Booting ARM64 Guest vCPU 0 at GPA 0x40000000...\n";
        std::cout << "[Guest UART] ";

        bhv::VmExit exit_info{};
        while (vcpu->run(exit_info)) {
            if (exit_info.reason == bhv::ExitReason::MmioWrite && exit_info.address == 0x09000000) {
                std::cout << static_cast<char>(exit_info.data & 0xFF) << std::flush;
            } else if (exit_info.reason == bhv::ExitReason::Hypercall) {
                std::cout << "[BHV] Guest invoked HVC #0 (Clean Shutdown).\n";
                break;
            } else {
                std::cerr << "\n[BHV] Unexpected VMExit: " << static_cast<int>(exit_info.reason) << "\n";
                break;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
    }

#ifdef __APPLE__
    hv_vm_destroy();
#endif
    return 0;
}
