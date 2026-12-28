#include "bhv/snapshot.hpp"
#include <fstream>
#include <cstring>
#include <stdexcept>

namespace bhv {

namespace {
constexpr size_t PAGE_SZ = 4096;

bool is_zero_page(const uint8_t* page) {
    const uint64_t* p64 = reinterpret_cast<const uint64_t*>(page);
    for (size_t i = 0; i < PAGE_SZ / 8; ++i) {
        if (p64[i] != 0) return false;
    }
    return true;
}
}

std::vector<uint8_t> SnapshotManager::compress_ram(const uint8_t* data, size_t size) {
    std::vector<uint8_t> out;
    out.reserve(size / 8);

    uint32_t num_pages = static_cast<uint32_t>(size / PAGE_SZ);
    for (uint32_t p = 0; p < num_pages; ++p) {
        const uint8_t* page = data + p * PAGE_SZ;
        if (is_zero_page(page)) continue;

        // Pack non-zero page index (uint32_t) + PackBits-style RLE stream
        out.insert(out.end(), reinterpret_cast<const uint8_t*>(&p), reinterpret_cast<const uint8_t*>(&p) + 4);
        size_t len_pos = out.size();
        uint16_t comp_len = 0;
        out.push_back(0);
        out.push_back(0);

        size_t i = 0;
        while (i < PAGE_SZ) {
            size_t run = 1;
            while (i + run < PAGE_SZ && run < 128 && page[i + run] == page[i]) {
                run++;
            }
            if (run >= 3) {
                out.push_back(static_cast<uint8_t>(0x80 | (run - 1)));
                out.push_back(page[i]);
                i += run;
            } else {
                size_t lit_start = i;
                size_t lit_len = 0;
                while (i < PAGE_SZ && lit_len < 128) {
                    if (i + 2 < PAGE_SZ && page[i] == page[i + 1] && page[i] == page[i + 2]) break;
                    i++;
                    lit_len++;
                }
                out.push_back(static_cast<uint8_t>(lit_len - 1));
                out.insert(out.end(), page + lit_start, page + lit_start + lit_len);
            }
        }
        comp_len = static_cast<uint16_t>(out.size() - (len_pos + 2));
        std::memcpy(out.data() + len_pos, &comp_len, sizeof(uint16_t));
    }
    return out;
}

bool SnapshotManager::decompress_ram(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_size) {
    std::memset(dst, 0, dst_size);
    size_t pos = 0;
    while (pos + 6 <= src_len) {
        uint32_t page_idx = 0;
        uint16_t comp_len = 0;
        std::memcpy(&page_idx, src + pos, 4);
        std::memcpy(&comp_len, src + pos + 4, 2);
        pos += 6;

        if (pos + comp_len > src_len) return false;
        size_t page_offset = static_cast<size_t>(page_idx) * PAGE_SZ;
        if (page_offset + PAGE_SZ > dst_size) return false;

        uint8_t* out_page = dst + page_offset;
        size_t end = pos + comp_len;
        size_t out_pos = 0;

        while (pos < end && out_pos < PAGE_SZ) {
            uint8_t ctrl = src[pos++];
            if (ctrl & 0x80) {
                size_t run = (ctrl & 0x7F) + 1;
                if (pos >= end || out_pos + run > PAGE_SZ) return false;
                uint8_t val = src[pos++];
                std::memset(out_page + out_pos, val, run);
                out_pos += run;
            } else {
                size_t lit = (ctrl & 0x7F) + 1;
                if (pos + lit > end || out_pos + lit > PAGE_SZ) return false;
                std::memcpy(out_page + out_pos, src + pos, lit);
                pos += lit;
                out_pos += lit;
            }
        }
    }
    return true;
}

void SnapshotManager::save(const std::string& path,
                           const GuestMemory& mem,
                           const GicV2& gic,
                           const std::vector<RegState>& vcpu_regs) {
    std::vector<uint8_t> comp_ram = compress_ram(mem.host_ptr(), mem.size());
    GicSnapshot gic_snap = gic.save_state();

    SnapshotHeader hdr{};
    hdr.num_cpus = static_cast<uint32_t>(vcpu_regs.size());
    hdr.ram_base = mem.gpa_base();
    hdr.ram_size = mem.size();
    hdr.compressed_ram_bytes = comp_ram.size();

    std::ofstream out(path, std::ios::binary);
    if (!out) {
        throw std::runtime_error("[BHV Snapshot] Failed to open output file: " + path);
    }

    out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char*>(vcpu_regs.data()), vcpu_regs.size() * sizeof(RegState));
    out.write(reinterpret_cast<const char*>(&gic_snap.gicd_ctlr), sizeof(uint32_t));
    out.write(reinterpret_cast<const char*>(gic_snap.irq_enabled), sizeof(gic_snap.irq_enabled));
    out.write(reinterpret_cast<const char*>(gic_snap.gicc_ctlr.data()), hdr.num_cpus * sizeof(uint32_t));
    out.write(reinterpret_cast<const char*>(gic_snap.gicc_pmr.data()), hdr.num_cpus * sizeof(uint32_t));
    out.write(reinterpret_cast<const char*>(comp_ram.data()), comp_ram.size());
}

bool SnapshotManager::load(const std::string& path,
                           GuestMemory& mem,
                           GicV2& gic,
                           std::vector<RegState>& out_vcpu_regs) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;

    SnapshotHeader hdr{};
    if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) return false;
    if (hdr.magic != 0x50414E5348564842ULL || hdr.version != 1) return false;
    if (hdr.ram_size != mem.size()) {
        throw std::runtime_error("[BHV Snapshot] Snapshot RAM size does not match --ram configuration");
    }

    out_vcpu_regs.resize(hdr.num_cpus);
    in.read(reinterpret_cast<char*>(out_vcpu_regs.data()), hdr.num_cpus * sizeof(RegState));

    GicSnapshot gic_snap{};
    gic_snap.gicc_ctlr.resize(hdr.num_cpus);
    gic_snap.gicc_pmr.resize(hdr.num_cpus);
    in.read(reinterpret_cast<char*>(&gic_snap.gicd_ctlr), sizeof(uint32_t));
    in.read(reinterpret_cast<char*>(gic_snap.irq_enabled), sizeof(gic_snap.irq_enabled));
    in.read(reinterpret_cast<char*>(gic_snap.gicc_ctlr.data()), hdr.num_cpus * sizeof(uint32_t));
    in.read(reinterpret_cast<char*>(gic_snap.gicc_pmr.data()), hdr.num_cpus * sizeof(uint32_t));
    gic.load_state(gic_snap);

    std::vector<uint8_t> comp_ram(hdr.compressed_ram_bytes);
    if (!in.read(reinterpret_cast<char*>(comp_ram.data()), hdr.compressed_ram_bytes)) return false;

    return decompress_ram(comp_ram.data(), comp_ram.size(), mem.host_ptr(), mem.size());
}

}
