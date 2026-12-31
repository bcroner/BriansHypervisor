#include "bhv/config.hpp"
#include "bhv/vm.hpp"
#include <atomic>
#include <csignal>
#include <iostream>
#include <string>
#include <vector>

#ifndef BHV_VERSION
#define BHV_VERSION "dev"
#endif

namespace {

std::atomic<bhv::Vm*> g_vm{nullptr};

void on_signal(int sig) {
    if (bhv::Vm* vm = g_vm.load()) sig == SIGUSR1 ? vm->request_snapshot() : vm->request_quit();
}

void usage(std::ostream& os) {
    os << "BriansHypervisor " BHV_VERSION " (GNU AGPL-3.0-or-later)\n"
          "Usage: bhv [options]\n\n"
          "Guest:\n"
          "  --config <vm.json>       Load settings from a JSON file; later options override it\n"
          "  --kernel <file>          Linux Image/bzImage, ELF64, Mach-O or flat binary\n"
          "                           (default: a built-in self-test guest)\n"
          "  --initrd <file>          Initial ramdisk\n"
          "  --cmdline <string>       Kernel command line\n"
          "  --cpus <N>               Virtual CPUs (default 4)\n"
          "  --ram <MB>               Guest memory (default 256)\n"
          "Devices:\n"
          "  --disk <image>           VirtIO block device\n"
          "  --net                    VirtIO network with built-in DHCP and NAT\n"
          "  --net-host-loopback      Let the guest reach host 127.0.0.1 services at 10.0.2.2\n"
          "  --gui                    VirtIO display and input in a native window (macOS)\n"
          "  --screenshot <file.ppm>  Attach the display and save its final contents\n"
          "  --tty <device>           Use this terminal for the serial console\n"
          "  --irqchip <mode>         auto, kernel or soft (software GICv2)\n"
          "Snapshots and debugging:\n"
          "  --save-state <file>      Snapshot target for Ctrl-A s, SIGUSR1 or --save-after\n"
          "  --save-after <ms>        Snapshot after this long, then exit\n"
          "  --load-state <file>      Resume a snapshot\n"
          "  --gdb <port>             Wait for GDB/LLDB on 127.0.0.1:<port>\n"
          "  --dump-dtb <file>        Write the generated device tree\n\n"
          "  --version, --help\n";
}

uint64_t to_number(const std::string& opt, const std::string& v, uint64_t max) {
    size_t used = 0;
    uint64_t n = 0;
    try {
        if (!v.empty() && v[0] >= '0' && v[0] <= '9') n = std::stoull(v, &used);
    } catch (const std::exception&) {
        used = 0;
    }
    if (!used || used != v.size() || n > max) throw std::runtime_error("[BHV] Invalid value for " + opt + ": " + v);
    return n;
}

bhv::VmConfig parse_args(const std::vector<std::string>& args) {
    bhv::VmConfig cfg;
    for (size_t i = 0; i + 1 < args.size(); ++i)
        if (args[i] == "--config") cfg = bhv::VmConfig::load_from_json(args[i + 1]);

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto value = [&]() -> const std::string& {
            if (i + 1 >= args.size()) throw std::runtime_error("[BHV] Missing value for " + a);
            return args[++i];
        };
        if (a == "--config") value();
        else if (a == "--kernel") cfg.kernel = value();
        else if (a == "--initrd") cfg.initrd = value();
        else if (a == "--disk") cfg.disk = value();
        else if (a == "--cmdline") cfg.cmdline = value();
        else if (a == "--ram") cfg.ram_mb = to_number(a, value(), 1u << 24);
        else if (a == "--cpus") cfg.cpus = static_cast<uint32_t>(to_number(a, value(), 255));
        else if (a == "--dump-dtb") cfg.dump_dtb = value();
        else if (a == "--tty") cfg.tty = value();
        else if (a == "--save-state") cfg.save_state = value();
        else if (a == "--save-after") cfg.save_after_ms = static_cast<uint32_t>(to_number(a, value(), 0xFFFFFFFF));
        else if (a == "--load-state") cfg.load_state = value();
        else if (a == "--screenshot") cfg.screenshot = value();
        else if (a == "--gdb") cfg.gdb_port = static_cast<uint16_t>(to_number(a, value(), 65535));
        else if (a == "--irqchip") cfg.irqchip = bhv::parse_irqchip(value());
        else if (a == "--gui") cfg.gui = true;
        else if (a == "--net") cfg.net = true;
        else if (a == "--net-host-loopback") cfg.net = cfg.net_host_loopback = true;
        else throw std::runtime_error("[BHV] Unknown option: " + a + " (see --help)");
    }
    return cfg;
}
}

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    for (const auto& a : args) {
        if (a == "--help" || a == "-h") { usage(std::cout); return 0; }
        if (a == "--version") { std::cout << "bhv " BHV_VERSION "\n"; return 0; }
    }
    try {
        bhv::VmConfig cfg = parse_args(args);
        std::cerr << "=== BriansHypervisor v" BHV_VERSION " [" << cfg.name << "] (" << cfg.cpus << " vCPUs, "
                  << cfg.ram_mb << " MB, GNU AGPL-3.0-or-later) ===\n";
        bhv::Vm vm(std::move(cfg));
        g_vm.store(&vm);
        struct sigaction sa{};
        sa.sa_handler = on_signal;
        sa.sa_flags = SA_RESTART;
        for (int s : {SIGINT, SIGTERM, SIGHUP, SIGUSR1}) sigaction(s, &sa, nullptr);
        signal(SIGPIPE, SIG_IGN);
        int code = vm.run();
        g_vm.store(nullptr);
        return code;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
