#include "bhv/vcpu.hpp"
#include "bhv/memory.hpp"
#include "bhv/loader.hpp"
#include "bhv/devices.hpp"
#include "bhv/smp.hpp"
#include "bhv/fdt.hpp"
#include "bhv/gpu.hpp"
#include "bhv/net_input.hpp"
#include "bhv/snapshot.hpp"
#include "bhv/gdb_stub.hpp"
#include "bhv/config.hpp"
#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <memory>
#include <thread>
#include <atomic>
#include <mutex>

#ifdef __APPLE__
#include <Hypervisor/Hypervisor.h>
#endif

int main(int argc, char** argv) {
    bhv::VmConfig cfg{};

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) {
            cfg = bhv::VmConfig::load_from_json(argv[++i]);
        }
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--config" && i + 1 < argc) { ++i; }
        else if (arg == "--kernel" && i + 1 < argc) cfg.kernel = argv[++i];
        else if (arg == "--initrd" && i + 1 < argc) cfg.initrd = argv[++i];
        else if (arg == "--disk" && i + 1 < argc) cfg.disk = argv[++i];
        else if (arg == "--ram" && i + 1 < argc) cfg.ram_mb = std::stoull(argv[++i]);
        else if (arg == "--cpus" && i + 1 < argc) cfg.cpus = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (arg == "--cmdline" && i + 1 < argc) cfg.cmdline = argv[++i];
        else if (arg == "--dump-dtb" && i + 1 < argc) cfg.dump_dtb = argv[++i];
        else if (arg == "--tty" && i + 1 < argc) cfg.tty = argv[++i];
        else if (arg == "--save-state" && i + 1 < argc) cfg.save_state = argv[++i];
        else if (arg == "--load-state" && i + 1 < argc) cfg.load_state = argv[++i];
        else if (arg == "--gdb" && i + 1 < argc) cfg.gdb_port = static_cast<uint16_t>(std::stoul(argv[++i]));
        else if (arg == "--gui") cfg.gui = true;
        else if (arg == "--net") cfg.net = true;
        else if (arg == "--help") {
            std::cout << "Usage: bhv [--config <vm.json>] [--cpus <N>] [--kernel <Image|elf|macho>] "
                      << "[--initrd <cpio.gz>] [--disk <img>] [--ram <MB>] [--net] [--gui] "
                      << "[--gdb <port>] [--save-state <file>] [--load-state <file>]\n";
            return 0;
        }
    }

    if (cfg.cpus == 0) cfg.cpus = 1;
    std::cout << "=== BriansHypervisor v1.0.1 [" << cfg.name << "] ("
              << cfg.cpus << " vCPUs, GNU AGPL-3.0-or-later) ===\n";

#ifdef __APPLE__
    if (hv_vm_create(nullptr) != HV_SUCCESS) {
        std::cerr << "[BHV] Failed to initialize macOS Hypervisor.framework VM.\n";
        return 1;
    }
#endif

    try {
        constexpr uint64_t RAM_BASE = 0x40000000;
        size_t ram_size = cfg.ram_mb * 1024 * 1024;
        bhv::GuestMemory ram(RAM_BASE, ram_size);

        bhv::Pl011Uart uart(cfg.tty);
        bhv::GicV2 gic(cfg.cpus);
        bhv::PsciController psci(cfg.cpus);

        std::unique_ptr<bhv::GdbStub> gdb;
        if (cfg.gdb_port > 0) {
            gdb = std::make_unique<bhv::GdbStub>(cfg.gdb_port, ram);
            gdb->wait_for_connection();
        }

        std::unique_ptr<bhv::VirtioBlk> blk;
        if (!cfg.disk.empty()) blk = std::make_unique<bhv::VirtioBlk>(cfg.disk, ram);

        std::unique_ptr<bhv::VirtioNet> net;
        if (cfg.net) net = std::make_unique<bhv::VirtioNet>(ram);

        std::unique_ptr<bhv::VirtioGpu> gpu;
        std::unique_ptr<bhv::VirtioInput> input;
        if (cfg.gui) {
            gpu = std::make_unique<bhv::VirtioGpu>(800, 600, ram);
            input = std::make_unique<bhv::VirtioInput>(ram);
        }

        std::vector<bhv::RegState> restored_regs;
        bool is_restored = false;

        uint64_t dtb_offset = ram_size - 0x200000;
        uint64_t dtb_gpa = RAM_BASE + dtb_offset;
        uint64_t initrd_start = 0;
        uint64_t initrd_end = 0;
        uint64_t entry_gpa = RAM_BASE;

        if (!cfg.load_state.empty()) {
            if (!bhv::SnapshotManager::load(cfg.load_state, ram, gic, restored_regs)) {
                throw std::runtime_error("[BHV] Failed to load VM snapshot: " + cfg.load_state);
            }
            is_restored = true;
            psci.mark_all_online();
            if (!cfg.kernel.empty()) uart.enable_raw_stdin();
        } else {
            if (!cfg.initrd.empty()) {
                std::ifstream initrd_file(cfg.initrd, std::ios::binary | std::ios::ate);
                if (!initrd_file) throw std::runtime_error("[BHV] Failed to open initrd: " + cfg.initrd);
                size_t initrd_size = static_cast<size_t>(initrd_file.tellg());
                initrd_file.seekg(0, std::ios::beg);
                std::vector<uint8_t> initrd_buf(initrd_size);
                initrd_file.read(reinterpret_cast<char*>(initrd_buf.data()), initrd_size);

                uint64_t initrd_offset = (dtb_offset - initrd_size) & ~0xFFFULL;
                ram.load_binary(initrd_offset, initrd_buf.data(), initrd_size);
                initrd_start = RAM_BASE + initrd_offset;
                initrd_end = initrd_start + initrd_size;
            }

            bhv::FdtConfig fdt_cfg{};
            fdt_cfg.ram_base = RAM_BASE;
            fdt_cfg.ram_size = ram_size;
            fdt_cfg.num_cpus = cfg.cpus;
            fdt_cfg.has_virtio_blk = (blk != nullptr);
            fdt_cfg.has_virtio_gpu = (gpu != nullptr);
            fdt_cfg.has_virtio_net = (net != nullptr);
            fdt_cfg.has_virtio_input = (input != nullptr);
            fdt_cfg.initrd_start = initrd_start;
            fdt_cfg.initrd_end = initrd_end;
            fdt_cfg.bootargs = cfg.cmdline;

            std::vector<uint8_t> dtb = bhv::FdtBuilder::build(fdt_cfg);
            ram.load_binary(dtb_offset, dtb.data(), dtb.size());

            if (!cfg.dump_dtb.empty()) {
                std::ofstream out_dtb(cfg.dump_dtb, std::ios::binary);
                out_dtb.write(reinterpret_cast<const char*>(dtb.data()), dtb.size());
            }

            if (!cfg.kernel.empty()) {
                auto loaded = bhv::KernelLoader::load(cfg.kernel, ram, RAM_BASE);
                entry_gpa = loaded.entry_gpa;
                uart.enable_raw_stdin();
            } else {
                const uint32_t demo[] = {
                    0xB9400008, 0x52A1BFC9, 0x7281BA09, 0x6B09011F, 0x54000241,
                    0xD2A12005,
                    0xD28008C6, 0x390000A6, 0xD2800886, 0x390000A6,
                    0xD2800A86, 0x390000A6, 0xD2800406, 0x390000A6,
                    0xD28009E6, 0x390000A6, 0xD2800966, 0x390000A6,
                    0xD2800426, 0x390000A6, 0xD2800146, 0x390000A6,
                    0xD2800100, 0xF2B08000, 0xD4000002
                };
                ram.load_binary(0, demo, sizeof(demo));
            }
        }
        std::atomic<bool> vm_running{true};
        std::mutex io_mtx;
        std::vector<bhv::RegState> final_regs(cfg.cpus);
        std::vector<std::thread> threads;

        for (uint32_t cpu_id = 0; cpu_id < cfg.cpus; ++cpu_id) {
            threads.emplace_back([&, cpu_id]() {
                auto vcpu = bhv::create_platform_vcpu(cpu_id);
                bhv::RegState regs{};
                regs.sp = (initrd_start ? initrd_start : dtb_gpa) - (cpu_id + 1) * 0x4000;
                regs.flags = 0x3c5;

                if (is_restored && cpu_id < restored_regs.size()) {
                    regs = restored_regs[cpu_id];
                } else if (cpu_id == 0) {
                    regs.pc = entry_gpa;
                    regs.gpr[0] = dtb_gpa;
                } else {
                    auto spec = psci.wait_for_cpu_on(cpu_id, vm_running);
                    if (!vm_running.load() || !spec.start_requested) return;
                    regs.pc = spec.entry_pc;
                    regs.gpr[0] = spec.context_id;
                }
                vcpu->set_regs(regs);

                if (cpu_id == 0 && gdb && gdb->should_break(regs.pc)) {
                    gdb->handle_stop(*vcpu, vm_running);
                }

                bhv::VmExit exit_info{};
                while (vm_running.load() && vcpu->run(exit_info)) {
                    if (cpu_id == 0) {
                        if (net && net->has_irq()) gic.assert_irq(18, 0);
                        if (input && input->has_irq()) gic.assert_irq(19, 0);
                    }
                    if (gic.has_pending_irq(cpu_id)) vcpu->inject_irq(0);
                    else vcpu->clear_irq();

                    if (exit_info.reason == bhv::ExitReason::MmioWrite) {
                        std::lock_guard<std::mutex> lock(io_mtx);
                        uint64_t a = exit_info.address;
                        if (a >= bhv::Pl011Uart::MMIO_BASE && a < bhv::Pl011Uart::MMIO_BASE + bhv::Pl011Uart::MMIO_SIZE)
                            uart.write(a - bhv::Pl011Uart::MMIO_BASE, exit_info.data);
                        else if (blk && a >= bhv::VirtioBlk::MMIO_BASE && a < bhv::VirtioBlk::MMIO_BASE + bhv::VirtioBlk::MMIO_SIZE)
                            blk->write(a - bhv::VirtioBlk::MMIO_BASE, exit_info.data);
                        else if (gpu && a >= bhv::VirtioGpu::MMIO_BASE && a < bhv::VirtioGpu::MMIO_BASE + bhv::VirtioGpu::MMIO_SIZE)
                            gpu->write(a - bhv::VirtioGpu::MMIO_BASE, exit_info.data);
                        else if (net && a >= bhv::VirtioNet::MMIO_BASE && a < bhv::VirtioNet::MMIO_BASE + bhv::VirtioNet::MMIO_SIZE)
                            net->write(a - bhv::VirtioNet::MMIO_BASE, exit_info.data);
                        else if (input && a >= bhv::VirtioInput::MMIO_BASE && a < bhv::VirtioInput::MMIO_BASE + bhv::VirtioInput::MMIO_SIZE)
                            input->write(a - bhv::VirtioInput::MMIO_BASE, exit_info.data);
                        else if (a >= bhv::GicV2::GICD_BASE && a < bhv::GicV2::GICD_BASE + bhv::GicV2::GICD_SIZE)
                            gic.write_dist(a - bhv::GicV2::GICD_BASE, exit_info.data);
                        else if (a >= bhv::GicV2::GICC_BASE && a < bhv::GicV2::GICC_BASE + bhv::GicV2::GICC_SIZE)
                            gic.write_cpu(cpu_id, a - bhv::GicV2::GICC_BASE, exit_info.data);
                    } else if (exit_info.reason == bhv::ExitReason::MmioRead) {
                        std::lock_guard<std::mutex> lock(io_mtx);
                        uint64_t a = exit_info.address;
                        uint64_t val = 0;
                        if (a >= bhv::Pl011Uart::MMIO_BASE && a < bhv::Pl011Uart::MMIO_BASE + bhv::Pl011Uart::MMIO_SIZE)
                            val = uart.read(a - bhv::Pl011Uart::MMIO_BASE);
                        else if (blk && a >= bhv::VirtioBlk::MMIO_BASE && a < bhv::VirtioBlk::MMIO_BASE + bhv::VirtioBlk::MMIO_SIZE)
                            val = blk->read(a - bhv::VirtioBlk::MMIO_BASE);
                        else if (gpu && a >= bhv::VirtioGpu::MMIO_BASE && a < bhv::VirtioGpu::MMIO_BASE + bhv::VirtioGpu::MMIO_SIZE)
                            val = gpu->read(a - bhv::VirtioGpu::MMIO_BASE);
                        else if (net && a >= bhv::VirtioNet::MMIO_BASE && a < bhv::VirtioNet::MMIO_BASE + bhv::VirtioNet::MMIO_SIZE)
                            val = net->read(a - bhv::VirtioNet::MMIO_BASE);
                        else if (input && a >= bhv::VirtioInput::MMIO_BASE && a < bhv::VirtioInput::MMIO_BASE + bhv::VirtioInput::MMIO_SIZE)
                            val = input->read(a - bhv::VirtioInput::MMIO_BASE);
                        else if (a >= bhv::GicV2::GICD_BASE && a < bhv::GicV2::GICD_BASE + bhv::GicV2::GICD_SIZE)
                            val = gic.read_dist(a - bhv::GicV2::GICD_BASE);
                        else if (a >= bhv::GicV2::GICC_BASE && a < bhv::GicV2::GICC_BASE + bhv::GicV2::GICC_SIZE)
                            val = gic.read_cpu(cpu_id, a - bhv::GicV2::GICC_BASE);
                        vcpu->complete_mmio_read(val);
                    } else if (exit_info.reason == bhv::ExitReason::Hypercall) {
                        int64_t psci_ret = psci.handle_hvc(
                            cpu_id, exit_info.args[0], exit_info.args[1],
                            exit_info.args[2], exit_info.args[3], vm_running
                        );
                        vcpu->set_gpr(0, static_cast<uint64_t>(psci_ret));
                        if (static_cast<uint32_t>(exit_info.args[0]) == bhv::PsciController::CPU_OFF) break;
                    } else if (exit_info.reason == bhv::ExitReason::InterruptWindow) {
                        gic.assert_irq(27, cpu_id);
                    } else if (exit_info.reason == bhv::ExitReason::Halt || exit_info.reason == bhv::ExitReason::Shutdown) {
                        vm_running.store(false);
                        break;
                    }

                    if (cpu_id == 0 && gdb) {
                        bhv::RegState cur{};
                        vcpu->get_regs(cur);
                        if (gdb->should_break(cur.pc)) {
                            gdb->handle_stop(*vcpu, vm_running);
                        }
                    }
                }
                vcpu->get_regs(final_regs[cpu_id]);
            });
        }

        if (gpu) {
            bhv::run_gui_window(*gpu, input.get(), vm_running);
        }

        for (auto& t : threads) {
            if (t.joinable()) t.join();
        }
        uart.restore_stdin();

        if (!cfg.save_state.empty()) {
            bhv::SnapshotManager::save(cfg.save_state, ram, gic, final_regs);
            std::cout << "[BHV] Saved compressed VM snapshot to " << cfg.save_state << "\n";
        }
        std::cout << "[BHV] All " << cfg.cpus << " vCPUs halted cleanly.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
    }

#ifdef __APPLE__
    hv_vm_destroy();
#endif
    return 0;
}
