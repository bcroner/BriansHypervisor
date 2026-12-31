#include "bhv/snapshot.hpp"
#include "bhv/serial.hpp"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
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
        if (pos != end || out_pos != PAGE_SZ) return false;
    }
    return pos == src_len;
}

namespace {
constexpr uint64_t MAGIC = 0x50414E5348564842ULL;   // "BHVHSNAP"
constexpr uint32_t VERSION = 2;

struct FileHeader {
    uint64_t magic = MAGIC;
    uint32_t version = VERSION;
    uint32_t arch = 0;
    uint32_t num_cpus = 0;
    uint32_t reserved = 0;
    uint64_t ram_base = 0;
    uint64_t ram_size = 0;
};
}

const std::vector<uint8_t>& Snapshot::section(const std::string& name) const {
    auto it = sections.find(name);
    if (it == sections.end())
        throw std::runtime_error("[BHV Snapshot] Missing state for '" + name +
                                 "' (was the snapshot taken with different options?)");
    return it->second;
}

void SnapshotManager::save(const std::string& path, const GuestMemory& mem, const Snapshot& snap) {
    FileHeader hdr;
    hdr.arch = snap.arch;
    hdr.num_cpus = snap.num_cpus;
    hdr.ram_base = mem.gpa_base();
    hdr.ram_size = mem.size();

    ByteWriter w;
    w.put(hdr);
    w.put<uint32_t>(static_cast<uint32_t>(snap.sections.size()));
    for (const auto& [name, data] : snap.sections) {
        w.blob(std::vector<uint8_t>(name.begin(), name.end()));
        w.blob(data);
    }
    w.blob(compress_ram(mem.host_ptr(), mem.size()));
    std::vector<uint8_t> bytes = w.take();

    // Write next to the target and rename, so a failure never clobbers a good snapshot.
    std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) {
            std::remove(tmp.c_str());
            throw std::runtime_error("[BHV Snapshot] Failed to write " + path);
        }
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        throw std::runtime_error("[BHV Snapshot] Failed to write " + path);
    }
}

Snapshot SnapshotManager::load(const std::string& path, GuestMemory& mem) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("[BHV Snapshot] Cannot open " + path);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    ByteReader r(bytes);
    FileHeader hdr = r.get<FileHeader>();
    if (hdr.magic != MAGIC) throw std::runtime_error("[BHV Snapshot] Not a BriansHypervisor snapshot: " + path);
    if (hdr.version != VERSION)
        throw std::runtime_error("[BHV Snapshot] Unsupported snapshot version " + std::to_string(hdr.version));
    if (hdr.ram_size != mem.size() || hdr.ram_base != mem.gpa_base())
        throw std::runtime_error("[BHV Snapshot] Snapshot was taken with --ram " +
                                 std::to_string(hdr.ram_size >> 20));

    Snapshot snap;
    snap.arch = hdr.arch;
    snap.num_cpus = hdr.num_cpus;
    uint32_t count = r.get<uint32_t>();
    for (uint32_t i = 0; i < count; ++i) {
        auto name = r.blob();
        snap.sections[std::string(name.begin(), name.end())] = r.blob();
    }
    auto packed = r.blob();
    if (!decompress_ram(packed.data(), packed.size(), mem.host_ptr(), mem.size()))
        throw std::runtime_error("[BHV Snapshot] Corrupt RAM image in " + path);
    return snap;
}

}
