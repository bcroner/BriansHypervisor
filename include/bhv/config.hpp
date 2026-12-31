#pragma once
#include "bhv/vcpu.hpp"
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
    std::string cmdline;          // empty: architecture default
    std::string dump_dtb;
    std::string tty;
    std::string save_state;
    std::string load_state;
    uint32_t save_after_ms = 0;   // take the snapshot this long after start, then exit
    std::string screenshot;       // write the final framebuffer here as a PPM
    uint16_t gdb_port = 0;
    bool gui = false;
    bool net = false;
    bool net_host_loopback = false;
    IrqchipMode irqchip = IrqchipMode::Auto;

    static VmConfig load_from_json(const std::string& path);
    static VmConfig parse_json(const std::string& text);
};

IrqchipMode parse_irqchip(const std::string& s);

}
