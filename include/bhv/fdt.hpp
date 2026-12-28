#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace bhv {

struct FdtConfig {
    uint64_t ram_base = 0x40000000;
    uint64_t ram_size = 64 * 1024 * 1024;
    uint32_t num_cpus = 4;
    bool has_virtio_blk = false;
    bool has_virtio_gpu = false;
    bool has_virtio_net = false;
    bool has_virtio_input = false;
    uint64_t initrd_start = 0;
    uint64_t initrd_end = 0;
    std::string bootargs = "console=ttyAMA0 earlycon=pl011,0x09000000";
};

class FdtBuilder {
public:
    static std::vector<uint8_t> build(const FdtConfig& cfg);

private:
    void begin_node(const std::string& name);
    void end_node();
    void prop_empty(const std::string& name);
    void prop_u32(const std::string& name, uint32_t val);
    void prop_u64(const std::string& name, uint64_t val);
    void prop_u32_array(const std::string& name, const std::vector<uint32_t>& vals);
    void prop_string(const std::string& name, const std::string& str);
    void prop_stringlist(const std::string& name, const std::vector<std::string>& strs);

    uint32_t add_string(const std::string& str);
    void emit_be32(uint32_t val);
    void align4();

    std::vector<uint8_t> struct_block_;
    std::vector<uint8_t> strings_block_;
};

}
