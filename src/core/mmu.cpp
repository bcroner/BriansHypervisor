#include "bhv/vcpu.hpp"

namespace bhv {

// Walks the EL1&0 stage-1 tables (4K/16K/64K granules).
std::optional<uint64_t> translate_arm64(const MmuState& m, const GuestMemory& mem, uint64_t va) {
    if (!(m.sctlr & 1)) return va;

    bool high = (va >> 55) & 1;
    uint32_t tsz = high ? (m.tcr >> 16) & 0x3F : m.tcr & 0x3F;
    uint32_t tg = high ? (m.tcr >> 30) & 3 : (m.tcr >> 14) & 3;
    uint32_t page_shift;
    if (high) page_shift = (tg == 1) ? 14 : (tg == 3) ? 16 : 12;
    else      page_shift = (tg == 2) ? 14 : (tg == 1) ? 16 : 12;
    if (m.tcr & (1ULL << (high ? 23 : 7))) return std::nullopt;   // EPD: walks disabled

    uint32_t va_bits = 64 - tsz;
    if (va_bits <= page_shift || va_bits > 52) return std::nullopt;
    bool tbi = (m.tcr >> (high ? 38 : 37)) & 1;
    uint32_t top_bits = tbi ? 55 : 63;
    for (uint32_t b = va_bits; b <= top_bits; ++b)
        if (((va >> b) & 1) != (high ? 1u : 0u)) return std::nullopt;

    uint32_t stride = page_shift - 3;
    uint32_t levels = (va_bits - page_shift + stride - 1) / stride;
    uint64_t out_mask = ((1ULL << 48) - 1) & ~((1ULL << page_shift) - 1);
    uint64_t table = (high ? m.ttbr1 : m.ttbr0) & 0x0000FFFFFFFFFFFEULL;

    for (uint32_t remaining = levels; remaining > 0; --remaining) {
        uint32_t shift = page_shift + (remaining - 1) * stride;
        uint32_t bits = (remaining == levels) ? va_bits - shift : stride;
        uint64_t index = (va >> shift) & ((1ULL << bits) - 1);
        uint64_t desc = 0;
        if (!mem.read_val(table + index * 8, desc) || !(desc & 1)) return std::nullopt;
        bool table_or_page = desc & 2;
        if (remaining == 1) {
            if (!table_or_page) return std::nullopt;
            return (desc & out_mask) | (va & ((1ULL << page_shift) - 1));
        }
        if (!table_or_page) {
            uint64_t block = (1ULL << shift) - 1;
            return (desc & out_mask & ~block) | (va & block);
        }
        table = desc & out_mask;
    }
    return std::nullopt;
}

std::optional<uint64_t> translate_x86(const MmuState& m, const GuestMemory& mem, uint64_t va) {
    constexpr uint64_t ADDR = 0x000FFFFFFFFFF000ULL;
    if (!(m.cr0 & (1ULL << 31))) return va;
    if (!(m.efer & (1ULL << 10))) return std::nullopt;   // only long mode is walked

    uint64_t table = m.cr3 & ADDR;
    for (int level = (m.cr4 & (1 << 12)) ? 5 : 4; level > 0; --level) {
        uint32_t shift = 12 + 9 * (level - 1);
        uint64_t entry = 0;
        if (!mem.read_val(table + ((va >> shift) & 511) * 8, entry) || !(entry & 1)) return std::nullopt;
        bool large = level <= 3 && level > 1 && (entry & (1 << 7));
        if (level == 1 || large) {
            uint64_t mask = (1ULL << shift) - 1;
            return (entry & ADDR & ~mask) | (va & mask);
        }
        table = entry & ADDR;
    }
    return std::nullopt;
}

std::optional<uint64_t> translate_va(const MmuState& mmu, const GuestMemory& mem, uint64_t va) {
    return kHostArch == Arch::ARM64 ? translate_arm64(mmu, mem, va) : translate_x86(mmu, mem, va);
}

}
