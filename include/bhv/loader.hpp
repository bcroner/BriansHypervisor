#pragma once
#include "bhv/memory.hpp"
#include <cstdint>
#include <string>

namespace bhv {

enum class BinaryFormat {
    RawFlat,
    Elf64,
    MachO64,
    Arm64LinuxImage
};

struct LoadedKernel {
    BinaryFormat format = BinaryFormat::RawFlat;
    uint64_t entry_gpa = 0;
    size_t bytes_loaded = 0;
};

class KernelLoader {
public:
    static LoadedKernel load(const std::string& path, GuestMemory& mem, uint64_t fallback_gpa);
};

}
