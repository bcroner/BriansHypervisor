#pragma once
#include "bhv/memory.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace bhv {

enum class BinaryFormat { RawFlat, Elf64, MachO64, Arm64LinuxImage, X86BzImage };

const char* to_string(BinaryFormat f);

struct LoadedKernel {
    BinaryFormat format = BinaryFormat::RawFlat;
    uint64_t entry_gpa = 0;
    uint64_t end_gpa = 0;                 // first byte after the kernel, BSS included
    size_t bytes_loaded = 0;
    std::vector<uint8_t> setup_header;    // bzImage: first two sectors (boot_params source)
};

class KernelLoader {
public:
    static std::vector<uint8_t> read_file(const std::string& path);
    static LoadedKernel load(const std::string& path, GuestMemory& mem, uint64_t fallback_gpa);
    static LoadedKernel load(const std::vector<uint8_t>& image, GuestMemory& mem, uint64_t fallback_gpa);
};

}
