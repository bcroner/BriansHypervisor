#include "bhv/boot_x86.hpp"
#include <cstring>
#include <stdexcept>

namespace bhv {

namespace {
constexpr uint64_t GDT_ADDR = 0x1000, ZERO_PAGE = 0x7000, STACK_TOP = 0x8000;
constexpr uint64_t PML4 = 0x9000, PDPT = 0xA000, PD = 0xB000;   // PD: 4 pages, 4 GB
constexpr uint64_t CMDLINE = 0x20000, CMDLINE_MAX = 0x10000;
constexpr uint64_t EBDA = 0x9FC00, MP_TABLE = 0xF0000;

struct __attribute__((packed)) E820 { uint64_t addr, size; uint32_t type; };

template <typename T> void put(std::vector<uint8_t>& v, const T& x) {
    const auto* p = reinterpret_cast<const uint8_t*>(&x);
    v.insert(v.end(), p, p + sizeof(T));
}

uint8_t checksum(const std::vector<uint8_t>& v) {
    uint8_t sum = 0;
    for (uint8_t b : v) sum = static_cast<uint8_t>(sum + b);
    return static_cast<uint8_t>(-sum);
}

// Intel MultiProcessor Specification 1.4 tables.
void write_mp_table(GuestMemory& mem, uint32_t num_cpus) {
    std::vector<uint8_t> t;
    uint16_t entries = 0;
    const uint8_t ioapic_id = static_cast<uint8_t>(num_cpus);
    t.insert(t.end(), {'P', 'C', 'M', 'P', 0, 0, 4, 0});
    for (const char* s = "BHV     BRIANSHYPERV"; *s; ++s) t.push_back(static_cast<uint8_t>(*s));
    put<uint32_t>(t, 0);
    put<uint16_t>(t, 0);
    put<uint16_t>(t, 0);   // entry count, patched below
    put<uint32_t>(t, 0xFEE00000);
    put<uint32_t>(t, 0);
    for (uint32_t i = 0; i < num_cpus; ++i, ++entries) {
        t.insert(t.end(), {0, static_cast<uint8_t>(i), 0x14, static_cast<uint8_t>(i == 0 ? 3 : 1)});
        put<uint32_t>(t, 0x600);
        put<uint32_t>(t, 0x201);   // FPU | APIC
        put<uint64_t>(t, 0);
    }
    t.insert(t.end(), {1, 0, 'I', 'S', 'A', ' ', ' ', ' '});
    ++entries;
    t.insert(t.end(), {2, ioapic_id, 0x11, 1});
    put<uint32_t>(t, 0xFEC00000);
    ++entries;
    for (uint8_t irq = 0; irq < 16; ++irq) {
        if (irq == 2) continue;
        // VirtIO lines (5, 9, 10, 11) are level/active-high, everything else is plain ISA.
        bool level = irq == 5 || (irq >= 9 && irq <= 11);
        t.insert(t.end(), {3, 0, static_cast<uint8_t>(level ? 0x0D : 0x00), 0, 0, irq, ioapic_id,
                           static_cast<uint8_t>(irq == 0 ? 2 : irq)});
        ++entries;
    }
    t.insert(t.end(), {4, 3, 0, 0, 0, 0, 0xFF, 0});   // ExtINT on LINT0
    t.insert(t.end(), {4, 1, 0, 0, 0, 0, 0xFF, 1});   // NMI on LINT1
    entries += 2;
    uint16_t len = static_cast<uint16_t>(t.size());
    std::memcpy(&t[4], &len, 2);
    std::memcpy(&t[34], &entries, 2);
    t[7] = checksum(t);

    std::vector<uint8_t> fp = {'_', 'M', 'P', '_'};
    put<uint32_t>(fp, static_cast<uint32_t>(MP_TABLE + 16));
    fp.insert(fp.end(), {1, 4, 0, 0, 0, 0, 0, 0});
    fp[10] = checksum(fp);
    mem.write(MP_TABLE, fp.data(), fp.size());
    mem.write(MP_TABLE + 16, t.data(), t.size());
}
}

RegState setup_x86_boot(GuestMemory& mem, const LoadedKernel& kernel, const std::string& cmdline,
                        uint64_t initrd_start, uint64_t initrd_end, uint32_t num_cpus,
                        X86BootTables& tables) {
    if (cmdline.size() + 1 > CMDLINE_MAX) throw std::runtime_error("[BHV] Kernel command line is too long");

    // 0x10: 64-bit code, 0x18: data - the selectors the Linux boot protocol wants.
    const uint64_t gdt[4] = {0, 0, 0x00AF9B000000FFFFULL, 0x00CF93000000FFFFULL};
    mem.write(GDT_ADDR, gdt, sizeof(gdt));

    mem.write_val<uint64_t>(PML4, PDPT | 3);
    for (uint64_t g = 0; g < 4; ++g) {
        mem.write_val<uint64_t>(PDPT + g * 8, (PD + g * 0x1000) | 3);
        for (uint64_t i = 0; i < 512; ++i)
            mem.write_val<uint64_t>(PD + g * 0x1000 + i * 8, (g << 30) | (i << 21) | 0x83);
    }

    std::vector<uint8_t> zp(4096, 0);
    auto set = [&](size_t off, auto v) { std::memcpy(&zp[off], &v, sizeof(v)); };
    if (!kernel.setup_header.empty()) {
        size_t end = std::min<size_t>(0x202 + kernel.setup_header[0x201], 0x290);
        std::memcpy(&zp[0x1F1], &kernel.setup_header[0x1F1], end - 0x1F1);
    } else {
        set(0x1FE, uint16_t{0xAA55});
        set(0x202, uint32_t{0x53726448});
        set(0x206, uint16_t{0x020C});
    }
    zp[0x210] = 0xFF;              // unknown boot loader
    zp[0x211] |= 0x01;             // LOADED_HIGH
    set(0x228, static_cast<uint32_t>(CMDLINE));
    if (initrd_end > initrd_start) {
        set(0x218, static_cast<uint32_t>(initrd_start));
        set(0x21C, static_cast<uint32_t>(initrd_end - initrd_start));
    }
    const E820 map[] = {
        {0, EBDA, 1},
        {EBDA, 0x100000 - EBDA, 2},
        {0x100000, mem.size() - 0x100000, 1},
    };
    zp[0x1E8] = sizeof(map) / sizeof(map[0]);
    std::memcpy(&zp[0x2D0], map, sizeof(map));
    mem.write(ZERO_PAGE, zp.data(), zp.size());
    mem.write(CMDLINE, cmdline.c_str(), cmdline.size() + 1);
    write_mp_table(mem, num_cpus);

    tables.cr3 = PML4;
    tables.gdt = GDT_ADDR;
    RegState r;
    r.pc = kernel.entry_gpa;
    r.sp = r.gpr[7] = STACK_TOP;
    r.gpr[4] = ZERO_PAGE;          // RSI
    r.flags = 2;
    return r;
}

}
