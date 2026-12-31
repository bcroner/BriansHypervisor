#include "bhv/loader.hpp"
#include "bhv/vcpu.hpp"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace bhv {

namespace {
struct Elf64Ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct Elf64Phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

struct MachHeader64 {
    uint32_t magic;
    int32_t  cputype;
    int32_t  cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
};

struct LoadCommand {
    uint32_t cmd;
    uint32_t cmdsize;
};

struct SegmentCommand64 {
    uint32_t cmd;
    uint32_t cmdsize;
    char     segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    int32_t  maxprot;
    int32_t  initprot;
    uint32_t nsects;
    uint32_t flags;
};

struct Arm64ImageHeader {
    uint32_t code0;
    uint32_t code1;
    uint64_t text_offset;
    uint64_t image_size;
    uint64_t flags;
    uint64_t res2;
    uint64_t res3;
    uint64_t res4;
    uint32_t magic;
    uint32_t res5;
};

constexpr uint32_t ELF_MAGIC = 0x464C457F;
constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t MH_MAGIC_64 = 0xFEEDFACF;
constexpr uint32_t LC_SEGMENT_64 = 0x19;
constexpr uint32_t LC_UNIXTHREAD = 0x5;
constexpr uint32_t ARM64_IMAGE_MAGIC = 0x644D5241;

constexpr uint16_t EM_X86_64 = 62, EM_AARCH64 = 183;
constexpr uint32_t CPU_TYPE_ARM64 = 0x0100000C, CPU_TYPE_X86_64 = 0x01000007;

struct Segment {
    uint64_t vaddr, paddr, memsz, filesz;
    size_t offset;
};

[[noreturn]] void bad(const std::string& why) { throw std::runtime_error("[BHV Loader] " + why); }

// Copies segments into RAM. If the image is linked outside guest RAM (say, at a
// kernel virtual address) the whole image is moved, so segments keep their
// distances. Returns the guest-physical address of `entry`.
uint64_t place(const std::vector<uint8_t>& buf, std::vector<Segment>& segs, uint64_t entry,
               GuestMemory& mem, LoadedKernel& result) {
    if (segs.empty()) bad("Kernel has no loadable segments");
    bool fits = true;
    uint64_t lowest = ~0ULL;
    for (const auto& s : segs) {
        if (s.offset > buf.size() || s.filesz > buf.size() - s.offset || s.filesz > s.memsz)
            bad("Kernel segment lies outside the file");
        fits = fits && mem.ptr(s.paddr, s.memsz);
        lowest = std::min(lowest, s.paddr);
    }
    uint64_t bias = 0;
    if (!fits) {
        uint64_t page_off = lowest & 0x1FFFFF;   // keep 2 MB block alignment
        bias = mem.gpa_base() + page_off - lowest;
    }
    uint64_t entry_gpa = 0;
    bool have_entry = false;
    for (const auto& s : segs) {
        uint64_t gpa = s.paddr + bias;
        uint8_t* dst = mem.ptr(gpa, s.memsz);
        if (!dst) bad("Kernel does not fit in guest RAM (raise --ram)");
        std::memcpy(dst, buf.data() + s.offset, s.filesz);
        std::memset(dst + s.filesz, 0, s.memsz - s.filesz);
        result.bytes_loaded += s.filesz;
        result.end_gpa = std::max(result.end_gpa, gpa + s.memsz);
        // The entry point may be given as a virtual or a physical address.
        if (!have_entry && entry - s.vaddr < s.memsz) { entry_gpa = gpa + (entry - s.vaddr); have_entry = true; }
        if (!have_entry && entry - s.paddr < s.memsz) { entry_gpa = gpa + (entry - s.paddr); have_entry = true; }
    }
    if (!have_entry) bad("Kernel entry point is not inside any segment");
    return entry_gpa;
}

template <typename T> bool peek(const std::vector<uint8_t>& buf, size_t off, T& out) {
    if (off > buf.size() || buf.size() - off < sizeof(T)) return false;
    std::memcpy(&out, buf.data() + off, sizeof(T));
    return true;
}

LoadedKernel load_arm64_image(const std::vector<uint8_t>& buf, const Arm64ImageHeader& img, GuestMemory& mem) {
    LoadedKernel r;
    r.format = BinaryFormat::Arm64LinuxImage;
    // Before v3.17 image_size was zero and text_offset unreliable (0x80000).
    uint64_t offset = img.image_size ? img.text_offset : 0x80000;
    uint64_t span = std::max<uint64_t>(img.image_size, buf.size());
    if (!mem.ptr(mem.gpa_base() + offset, span)) bad("ARM64 Linux Image does not fit in guest RAM (raise --ram)");
    mem.load_binary(offset, buf.data(), buf.size());
    r.entry_gpa = mem.gpa_base() + offset;
    r.end_gpa = r.entry_gpa + span;
    r.bytes_loaded = buf.size();
    return r;
}

LoadedKernel load_bzimage(const std::vector<uint8_t>& buf, GuestMemory& mem) {
    LoadedKernel r;
    r.format = BinaryFormat::X86BzImage;
    uint16_t version = 0, xloadflags = 0;
    uint32_t init_size = 0;
    peek(buf, 0x206, version);
    peek(buf, 0x236, xloadflags);
    peek(buf, 0x260, init_size);
    if (version < 0x020C || !(xloadflags & 1)) bad("bzImage lacks a 64-bit entry point (needs boot protocol 2.12)");
    uint32_t setup = buf[0x1F1] ? buf[0x1F1] : 4;
    size_t payload = (setup + 1) * 512u;
    if (payload >= buf.size()) bad("Truncated bzImage");
    constexpr uint64_t LOAD = 0x100000;
    // The kernel decompresses itself at its preferred address and needs init_size there.
    uint64_t pref = 0;
    peek(buf, 0x258, pref);
    r.end_gpa = std::max<uint64_t>(LOAD + buf.size() - payload, std::max(pref, LOAD) + init_size);
    if (!mem.ptr(LOAD, r.end_gpa - LOAD)) bad("bzImage does not fit in guest RAM (raise --ram)");
    mem.load_binary(LOAD - mem.gpa_base(), buf.data() + payload, buf.size() - payload);
    r.entry_gpa = LOAD + 0x200;
    r.bytes_loaded = buf.size() - payload;
    r.setup_header.assign(buf.begin(), buf.begin() + 1024);
    return r;
}

LoadedKernel load_elf(const std::vector<uint8_t>& buf, const Elf64Ehdr& eh, GuestMemory& mem) {
    if (buf[4] != 2 || buf[5] != 1) bad("Only little-endian ELF64 kernels are supported");
    if (eh.e_machine != (kHostArch == Arch::ARM64 ? EM_AARCH64 : EM_X86_64))
        bad("ELF kernel was built for a different CPU architecture");
    if (eh.e_phentsize < sizeof(Elf64Phdr)) bad("Malformed ELF program headers");
    LoadedKernel r;
    r.format = BinaryFormat::Elf64;
    std::vector<Segment> segs;
    for (uint32_t i = 0; i < eh.e_phnum; ++i) {
        Elf64Phdr ph{};
        if (!peek(buf, eh.e_phoff + static_cast<uint64_t>(i) * eh.e_phentsize, ph)) bad("Truncated ELF file");
        if (ph.p_type == PT_LOAD && ph.p_memsz)
            segs.push_back({ph.p_vaddr, ph.p_paddr ? ph.p_paddr : ph.p_vaddr, ph.p_memsz, ph.p_filesz, ph.p_offset});
    }
    r.entry_gpa = place(buf, segs, eh.e_entry, mem, r);
    return r;
}

LoadedKernel load_macho(const std::vector<uint8_t>& buf, const MachHeader64& mh, GuestMemory& mem) {
    if (static_cast<uint32_t>(mh.cputype) != (kHostArch == Arch::ARM64 ? CPU_TYPE_ARM64 : CPU_TYPE_X86_64))
        bad("Mach-O kernel was built for a different CPU architecture");
    LoadedKernel r;
    r.format = BinaryFormat::MachO64;
    std::vector<Segment> segs;
    uint64_t entry = 0, text = 0;
    size_t off = sizeof(MachHeader64);
    // Program counter position inside LC_UNIXTHREAD: x32 on ARM64, r16 (rip) on x86-64.
    constexpr size_t PC_OFF = 16 + (kHostArch == Arch::ARM64 ? 32 : 16) * 8;
    for (uint32_t i = 0; i < mh.ncmds; ++i) {
        LoadCommand lc{};
        if (!peek(buf, off, lc) || lc.cmdsize < sizeof(lc) || lc.cmdsize > buf.size() - off) bad("Truncated Mach-O file");
        SegmentCommand64 sc{};
        if (lc.cmd == LC_SEGMENT_64 && lc.cmdsize >= sizeof(sc) && peek(buf, off, sc)) {
            if (std::strncmp(sc.segname, "__PAGEZERO", 16) != 0 && sc.vmsize)
                segs.push_back({sc.vmaddr, sc.vmaddr, sc.vmsize, sc.filesize, sc.fileoff});
            if (std::strncmp(sc.segname, "__TEXT", 16) == 0) text = sc.vmaddr;
        } else if (lc.cmd == LC_UNIXTHREAD && lc.cmdsize >= PC_OFF + 8) {
            peek(buf, off + PC_OFF, entry);
        }
        off += lc.cmdsize;
    }
    r.entry_gpa = place(buf, segs, entry ? entry : text, mem, r);
    return r;
}
}

const char* to_string(BinaryFormat f) {
    switch (f) {
        case BinaryFormat::Elf64: return "ELF64";
        case BinaryFormat::MachO64: return "Mach-O 64-bit";
        case BinaryFormat::Arm64LinuxImage: return "ARM64 Linux Image";
        case BinaryFormat::X86BzImage: return "x86 Linux bzImage";
        default: return "flat binary";
    }
}

std::vector<uint8_t> KernelLoader::read_file(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) bad("Cannot open file: " + path);
    auto size = file.tellg();
    if (size < 0) bad("Cannot read file: " + path);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    file.seekg(0);
    if (!buf.empty() && !file.read(reinterpret_cast<char*>(buf.data()), size)) bad("Failed to read file: " + path);
    return buf;
}

LoadedKernel KernelLoader::load(const std::string& path, GuestMemory& mem, uint64_t fallback_gpa) {
    return load(read_file(path), mem, fallback_gpa);
}

LoadedKernel KernelLoader::load(const std::vector<uint8_t>& buf, GuestMemory& mem, uint64_t fallback_gpa) {
    if (buf.empty()) bad("Kernel file is empty");
    if (buf.size() > 2 && buf[0] == 0x1F && buf[1] == 0x8B)
        bad("Kernel is gzip-compressed; decompress it first (gunzip)");

    Arm64ImageHeader img{};
    if (peek(buf, 0, img) && img.magic == ARM64_IMAGE_MAGIC) {
        if (kHostArch != Arch::ARM64) bad("ARM64 Linux Image on a non-ARM64 host");
        return load_arm64_image(buf, img, mem);
    }
    uint32_t hdrs = 0;
    if (peek(buf, 0x202, hdrs) && hdrs == 0x53726448 && buf[0x1FE] == 0x55 && buf[0x1FF] == 0xAA) {
        if (kHostArch != Arch::X86_64) bad("x86 bzImage on a non-x86 host");
        return load_bzimage(buf, mem);
    }
    uint32_t magic = 0;
    peek(buf, 0, magic);
    if (magic == ELF_MAGIC) {
        Elf64Ehdr eh{};
        if (!peek(buf, 0, eh)) bad("Truncated ELF file");
        return load_elf(buf, eh, mem);
    }
    if (magic == MH_MAGIC_64) {
        MachHeader64 mh{};
        if (!peek(buf, 0, mh)) bad("Truncated Mach-O file");
        return load_macho(buf, mh, mem);
    }

    LoadedKernel r;
    uint8_t* dst = mem.ptr(fallback_gpa, buf.size());
    if (!dst) bad("Flat binary does not fit in guest RAM (raise --ram)");
    std::memcpy(dst, buf.data(), buf.size());
    r.entry_gpa = fallback_gpa;
    r.end_gpa = fallback_gpa + buf.size();
    r.bytes_loaded = buf.size();
    return r;
}

}
