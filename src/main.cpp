#include "bhv/vcpu.hpp"
#include "bhv/memory.hpp"
#include "bhv/loader.hpp"
#include "bhv/devices.hpp"
#include <iostream>
#include <vector>
#include <string>
#include <memory>

#ifdef __APPLE__
#include <Hypervisor/Hypervisor.h>
#endif

int main(int argc, char** argv) {
    std::string kernel_path;
    std::string disk_path;
    size_t ram_mb = 64;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--kernel" && i + 1 < argc) {
            kernel_path = argv[++i];
        } else if (arg == "--disk" && i + 1 < argc) {
            disk_path = argv[++i];
        } else if (arg == "--ram" && i + 1 < argc) {
            ram_mb = std::stoull(argv[++i]);
        } else if (arg == "--help") {
            std::cout << "Usage: bhv [--kernel <elf|macho|bin>] [--disk <img|iso>] [--ram <MB>]\n";
            return 0;
        }
    }

    std::cout << "=== BriansHypervisor v0.2.0 (GNU AGPL-3.0-or-later) ===\n";

#ifdef __APPLE__
    if (hv_vm_create(nullptr) != HV_SUCCESS) {
        std::cerr << "[BHV] Failed to initialize macOS Hypervisor.framework VM.\n";
        std::cerr << "      Run: codesign --entitlements entitlements.plist --force -s - ./build/bhv\n";
        return 1;
    }
#endif

    try {
        constexpr uint64_t RAM_BASE = 0x40000000;
        size_t ram_size = ram_mb * 1024 * 1024;
        bhv::GuestMemory ram(RAM_BASE, ram_size);

        bhv::Pl011Uart uart;
        std::unique_ptr<bhv::VirtioBlk> blk;
        if (!disk_path.empty()) {
            blk = std::make_unique<bhv::VirtioBlk>(disk_path, ram);
            std::cout << "[BHV] Attached VirtIO-blk image: " << disk_path << "\n";
        }

        uint64_t entry_gpa = RAM_BASE;
        if (!kernel_path.empty()) {
            auto loaded = bhv::KernelLoader::load(kernel_path, ram, RAM_BASE);
            entry_gpa = loaded.entry_gpa;
            const char* fmt = (loaded.format == bhv::BinaryFormat::Elf64) ? "ELF64" :
                              (loaded.format == bhv::BinaryFormat::MachO64) ? "Mach-O 64" : "Raw Binary";
            std::cout << "[BHV] Loaded " << fmt << " (" << loaded.bytes_loaded
                      << " bytes), entry GPA: 0x" << std::hex << entry_gpa << std::dec << "\n";
            uart.enable_raw_stdin();
        } else {
            const uint32_t demo_code[] = {
                0xD2A12001,
                0xD2800840, 0x39000020,
                0xD2800900, 0x39000020,
                0xD2800AC0, 0x39000020,
                0xD2800400, 0x39000020,
                0xD2800EC0, 0x39000020,
                0xD2800600, 0x39000020,
                0xD28005C0, 0x39000020,
                0xD2800640, 0x39000020,
                0xD2800420, 0x39000020,
                0xD2800140, 0x39000020,
                0xD2800000, 0xD4000002
            };
            ram.load_binary(0, demo_code, sizeof(demo_code));
        }

        auto vcpu = bhv::create_platform_vcpu(0);
        bhv::RegState regs{};
        regs.pc = entry_gpa;
        regs.sp = RAM_BASE + ram_size - 0x1000;
        regs.flags = 0x3c5;
        vcpu->set_regs(regs);

        std::cout << "[BHV] Booting Guest vCPU 0 (Ctrl+C to exit interactive console)...\n";

        bhv::VmExit exit_info{};
        while (vcpu->run(exit_info)) {
            if (exit_info.reason == bhv::ExitReason::MmioWrite) {
                if (exit_info.address >= bhv::Pl011Uart::MMIO_BASE &&
                    exit_info.address < bhv::Pl011Uart::MMIO_BASE + bhv::Pl011Uart::MMIO_SIZE) {
                    uart.write(exit_info.address - bhv::Pl011Uart::MMIO_BASE, exit_info.data);
                } else if (blk && exit_info.address >= bhv::VirtioBlk::MMIO_BASE &&
                           exit_info.address < bhv::VirtioBlk::MMIO_BASE + bhv::VirtioBlk::MMIO_SIZE) {
                    blk->write(exit_info.address - bhv::VirtioBlk::MMIO_BASE, exit_info.data);
                }
            } else if (exit_info.reason == bhv::ExitReason::MmioRead) {
                uint64_t val = 0;
                if (exit_info.address >= bhv::Pl011Uart::MMIO_BASE &&
                    exit_info.address < bhv::Pl011Uart::MMIO_BASE + bhv::Pl011Uart::MMIO_SIZE) {
                    val = uart.read(exit_info.address - bhv::Pl011Uart::MMIO_BASE);
                } else if (blk && exit_info.address >= bhv::VirtioBlk::MMIO_BASE &&
                           exit_info.address < bhv::VirtioBlk::MMIO_BASE + bhv::VirtioBlk::MMIO_SIZE) {
                    val = blk->read(exit_info.address - bhv::VirtioBlk::MMIO_BASE);
                }
                vcpu->complete_mmio_read(val);
            } else if (exit_info.reason == bhv::ExitReason::IoPortOut && exit_info.address == 0x3F8) {
                std::cout << static_cast<char>(exit_info.data & 0xFF) << std::flush;
            } else if (exit_info.reason == bhv::ExitReason::Hypercall ||
                       exit_info.reason == bhv::ExitReason::Halt ||
                       exit_info.reason == bhv::ExitReason::Shutdown) {
                uart.restore_stdin();
                std::cout << "[BHV] Guest cleanly halted.\n";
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
