#include "bhv/loader.hpp"
#include <fstream>
#include <vector>
#include <cstring>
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

uint64_t normalize_gpa(uint64_t addr, const GuestMemory& mem) {
    uint64_t masked = addr & 0x0000FFFFFFFFFFFFULL;
    if (masked >= mem.gpa_base() && masked < mem.gpa_base() + mem.size()) {
        return masked;
    }
    return mem.gpa_base() + (masked & (mem.size() - 1));
}
}

LoadedKernel KernelLoader::load(const std::string& path, GuestMemory& mem, uint64_t fallback_gpa) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        throw std::runtime_error("[BHV Loader] Cannot open kernel file: " + path);
    }

    size_t file_size = static_cast<size_t>(file.tellg());
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(file_size);
    if (!file.read(reinterpret_cast<char*>(buf.data()), file_size)) {
        throw std::runtime_error("[BHV Loader] Failed to read kernel file: " + path);
    }

    LoadedKernel result{};
    if (file_size >= sizeof(Arm64ImageHeader)) {
        Arm64ImageHeader img{};
        std::memcpy(&img, buf.data(), sizeof(img));
        if (img.magic == ARM64_IMAGE_MAGIC) {
            result.format = BinaryFormat::Arm64LinuxImage;
            uint64_t offset = (img.text_offset > 0) ? img.text_offset : 0x80000;
            if (!mem.load_binary(offset, buf.data(), buf.size())) {
                throw std::runtime_error("[BHV Loader] ARM64 Linux Image exceeds guest RAM size");
            }
            result.entry_gpa = mem.gpa_base() + offset;
            result.bytes_loaded = buf.size();
            return result;
        }
    }

    if (file_size >= sizeof(Elf64Ehdr)) {
        uint32_t magic = 0;
        std::memcpy(&magic, buf.data(), sizeof(magic));

        if (magic == ELF_MAGIC && buf[4] == 2) {
            result.format = BinaryFormat::Elf64;
            Elf64Ehdr ehdr{};
            std::memcpy(&ehdr, buf.data(), sizeof(ehdr));
            result.entry_gpa = normalize_gpa(ehdr.e_entry, mem);

            for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
                size_t ph_off = ehdr.e_phoff + i * ehdr.e_phentsize;
                if (ph_off + sizeof(Elf64Phdr) > file_size) break;
                Elf64Phdr phdr{};
                std::memcpy(&phdr, buf.data() + ph_off, sizeof(phdr));

                if (phdr.p_type == PT_LOAD && phdr.p_memsz > 0) {
                    uint64_t target_gpa = normalize_gpa(phdr.p_paddr ? phdr.p_paddr : phdr.p_vaddr, mem);
                    uint64_t offset = target_gpa - mem.gpa_base();
                    if (phdr.p_filesz > 0 && phdr.p_offset + phdr.p_filesz <= file_size) {
                        mem.load_binary(offset, buf.data() + phdr.p_offset, phdr.p_filesz);
                        result.bytes_loaded += phdr.p_filesz;
                    }
                    if (phdr.p_memsz > phdr.p_filesz && offset + phdr.p_memsz <= mem.size()) {
                        std::memset(mem.host_ptr() + offset + phdr.p_filesz, 0, phdr.p_memsz - phdr.p_filesz);
                    }
                }
            }
            return result;
        }

        if (magic == MH_MAGIC_64 && file_size >= sizeof(MachHeader64)) {
            result.format = BinaryFormat::MachO64;
            MachHeader64 mhdr{};
            std::memcpy(&mhdr, buf.data(), sizeof(mhdr));
            result.entry_gpa = fallback_gpa;

            size_t cmd_off = sizeof(MachHeader64);
            for (uint32_t i = 0; i < mhdr.ncmds; ++i) {
                if (cmd_off + sizeof(LoadCommand) > file_size) break;
                LoadCommand lc{};
                std::memcpy(&lc, buf.data() + cmd_off, sizeof(lc));
                if (lc.cmdsize == 0 || cmd_off + lc.cmdsize > file_size) break;

                if (lc.cmd == LC_SEGMENT_64 && lc.cmdsize >= sizeof(SegmentCommand64)) {
                    SegmentCommand64 seg{};
                    std::memcpy(&seg, buf.data() + cmd_off, sizeof(seg));
                    if (std::strncmp(seg.segname, "__PAGEZERO", 10) != 0 && seg.vmsize > 0) {
                        uint64_t target_gpa = normalize_gpa(seg.vmaddr, mem);
                        uint64_t offset = target_gpa - mem.gpa_base();
                        if (seg.filesize > 0 && seg.fileoff + seg.filesize <= file_size) {
                            mem.load_binary(offset, buf.data() + seg.fileoff, seg.filesize);
                            result.bytes_loaded += seg.filesize;
                            if (std::strncmp(seg.segname, "__TEXT", 6) == 0 && result.entry_gpa == fallback_gpa) {
                                result.entry_gpa = target_gpa;
                            }
                        }
                    }
                } else if (lc.cmd == LC_UNIXTHREAD && lc.cmdsize >= 16 + 33 * 8) {
                    uint64_t pc_val = 0;
                    std::memcpy(&pc_val, buf.data() + cmd_off + 16 + 32 * 8, sizeof(pc_val));
                    if (pc_val != 0) result.entry_gpa = normalize_gpa(pc_val, mem);
                }
                cmd_off += lc.cmdsize;
            }
            return result;
        }
    }

    result.format = BinaryFormat::RawFlat;
    result.entry_gpa = fallback_gpa;
    uint64_t offset = fallback_gpa - mem.gpa_base();
    if (!mem.load_binary(offset, buf.data(), buf.size())) {
        throw std::runtime_error("[BHV Loader] Flat binary exceeds guest RAM size");
    }
    result.bytes_loaded = buf.size();
    return result;
}

}
