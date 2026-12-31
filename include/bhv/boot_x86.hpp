#pragma once
#include "bhv/loader.hpp"
#include "bhv/memory.hpp"
#include "bhv/vcpu.hpp"
#include <cstdint>
#include <string>

namespace bhv {

struct X86BootTables {
    uint64_t cr3 = 0;
    uint64_t gdt = 0;
};

// Lays out everything a 64-bit Linux (or bare ELF64) kernel expects at entry:
// identity page tables, GDT, boot_params with an e820 map, the command line and
// an MP table describing the CPUs. Returns the boot CPU's registers.
RegState setup_x86_boot(GuestMemory& mem, const LoadedKernel& kernel, const std::string& cmdline,
                        uint64_t initrd_start, uint64_t initrd_end, uint32_t num_cpus,
                        X86BootTables& tables);

}
