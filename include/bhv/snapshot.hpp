#pragma once
#include "bhv/memory.hpp"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace bhv {

// A snapshot file is a header, a set of named state sections (vCPUs, interrupt
// controller, devices) and the RAM image with zero pages dropped and the rest RLE packed.
struct Snapshot {
    uint32_t arch = 0;
    uint32_t num_cpus = 0;
    std::map<std::string, std::vector<uint8_t>> sections;

    const std::vector<uint8_t>& section(const std::string& name) const;
};

class SnapshotManager {
public:
    static void save(const std::string& path, const GuestMemory& mem, const Snapshot& snap);
    // Restores RAM into `mem` and returns everything else. Throws on any mismatch.
    static Snapshot load(const std::string& path, GuestMemory& mem);

    static std::vector<uint8_t> compress_ram(const uint8_t* data, size_t size);
    static bool decompress_ram(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_size);
};

}
