#pragma once
#include "bhv/vcpu.hpp"
#include "bhv/memory.hpp"
#include "bhv/smp.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace bhv {

struct SnapshotHeader {
    uint64_t magic = 0x50414E5348564842ULL; // "BHVHSNAP"
    uint32_t version = 1;
    uint32_t num_cpus = 0;
    uint64_t ram_base = 0;
    uint64_t ram_size = 0;
    uint64_t compressed_ram_bytes = 0;
};

class SnapshotManager {
public:
    static void save(const std::string& path,
                     const GuestMemory& mem,
                     const GicV2& gic,
                     const std::vector<RegState>& vcpu_regs);

    static bool load(const std::string& path,
                     GuestMemory& mem,
                     GicV2& gic,
                     std::vector<RegState>& out_vcpu_regs);

private:
    static std::vector<uint8_t> compress_ram(const uint8_t* data, size_t size);
    static bool decompress_ram(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_size);
};

}
