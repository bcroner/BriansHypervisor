#include "bhv/loader.hpp"
#include <fstream>
#include <vector>
#include <cstring>
#include <stdexcept>

namespace bhv {

namespace {
struct Arm64LinuxHeader {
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
    uint32_t cputype;
    uint32_t cpusubtype;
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
    uint32_t maxprot;
    uint32_t initprot;
    uint32_t nsects;
    uint32_t flags;
};
}

LoadedKernel KernelLoader::load(const std::string& path, GuestMemory& mem, uint64_t ram_base) {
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

    if (file_size >= sizeof(Elf64Ehdr) &&
        buf[0] == 0x7F && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F') {
        Elf64Ehdr ehdr{};
        std::memcpy(&ehdr, buf.data(), sizeof(ehdr));
        for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
            size_t off = ehdr.e_phoff + i * ehdr.e_phentsize;
            if (off + sizeof(Elf64Phdr) > file_size) continue;
            Elf64Phdr phdr{};
            std::memcpy(&phdr, buf.data() + off, sizeof(phdr));
            if (phdr.p_type == 1 && phdr.p_filesz > 0) {
                uint64_t target_gpa = (phdr.p_paddr >= ram_base) ? phdr.p_paddr : phdr.p_vaddr;
                if (target_gpa < ram_base) target_gpa = ram_base;
                mem.load_binary(target_gpa - ram_base, buf.data() + phdr.p_offset, phdr.p_filesz);
            }
        }
        uint64_t entry = (ehdr.e_entry >= ram_base) ? ehdr.e_entry : ram_base;
        return {BinaryFormat::Elf64, entry, file_size};
    }

    if (file_size >= sizeof(MachHeader64)) {
        uint32_t magic = 0;
        std::memcpy(&magic, buf.data(), sizeof(magic));
        if (magic == 0xFEEDFACF) {
            MachHeader64 mh{};
            std::memcpy(&mh, buf.data(), sizeof(mh));
            size_t cmd_off = sizeof(MachHeader64);
            uint64_t lowest_vm = UINT64_MAX;
            uint64_t entry_vm = 0;

            for (uint32_t i = 0; i < mh.ncmds && cmd_off + sizeof(LoadCommand) <= file_size; ++i) {
                LoadCommand lc{};
                std::memcpy(&lc, buf.data() + cmd_off, sizeof(lc));
                if (lc.cmd == 0x19 && cmd_off + sizeof(SegmentCommand64) <= file_size) {
                    SegmentCommand64 seg{};
                    std::memcpy(&seg, buf.data() + cmd_off, sizeof(seg));
                    if (std::strncmp(seg.segname, "__PAGEZERO", 10) != 0 && seg.vmsize > 0) {
                        if (seg.vmaddr < lowest_vm) lowest_vm = seg.vmaddr;
                        if (entry_vm == 0 && (seg.initprot & 4)) entry_vm = seg.vmaddr;
                    }
                }
                cmd_off += lc.cmdsize;
            }

            if (lowest_vm == UINT64_MAX) lowest_vm = 0;
            cmd_off = sizeof(MachHeader64);
            for (uint32_t i = 0; i < mh.ncmds && cmd_off + sizeof(LoadCommand) <= file_size; ++i) {
                LoadCommand lc{};
                std::memcpy(&lc, buf.data() + cmd_off, sizeof(lc));
                if (lc.cmd == 0x19 && cmd_off + sizeof(SegmentCommand64) <= file_size) {
                    SegmentCommand64 seg{};
                    std::memcpy(&seg, buf.data() + cmd_off, sizeof(seg));
                    if (std::strncmp(seg.segname, "__PAGEZERO", 10) != 0 && seg.filesize > 0) {
                        uint64_t gpa_offset = seg.vmaddr - lowest_vm;
                        mem.load_binary(gpa_offset, buf.data() + seg.fileoff, seg.filesize);
                    }
                }
                cmd_off += lc.cmdsize;
            }
            uint64_t entry = ram_base + (entry_vm - lowest_vm);
            return {BinaryFormat::MachO64, entry, file_size};
        }
    }

    if (file_size >= sizeof(Arm64LinuxHeader)) {
        Arm64LinuxHeader hdr{};
        std::memcpy(&hdr, buf.data(), sizeof(hdr));
        if (hdr.magic == 0x644D5241) {
            uint64_t load_offset = (hdr.text_offset > 0) ? hdr.text_offset : 0x200000ULL;
            mem.load_binary(load_offset, buf.data(), file_size);
            return {BinaryFormat::Arm64LinuxImage, ram_base + load_offset, file_size};
        }
    }

    mem.load_binary(0, buf.data(), file_size);
    return {static_cast<BinaryFormat>(0), ram_base, file_size};
}

}
