#pragma once
#include <cstdint>
#include <cstddef>
#include <string>

namespace bhv {

struct VmConfig {
    std::string name = "BriansHypervisor-VM";
    uint32_t cpus = 4;
    size_t ram_mb = 256;
    std::string kernel;
    std::string initrd;
    std::string disk;
    std::string cmdline = "console=ttyAMA0 earlycon=pl011,0x09000000";
    std::string dump_dtb;
    std::string tty;
    std::string save_state;
    std::string load_state;
    uint16_t gdb_port = 0;
    bool gui = false;
    bool net = false;

    static VmConfig load_from_json(const std::string& path);
};

}
