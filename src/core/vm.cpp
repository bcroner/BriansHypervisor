#include "bhv/vm.hpp"
#include "bhv/fdt.hpp"
#include "bhv/loader.hpp"
#include "bhv/serial.hpp"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>

namespace bhv {

namespace {
constexpr bool kArm = kHostArch == Arch::ARM64;
constexpr uint64_t RAM_BASE = kArm ? 0x40000000 : 0;
constexpr uint64_t MIB = 1024 * 1024;
// On x86 the same device block sits in the hole below 4 GB instead of on top of RAM.
constexpr uint64_t DEVICE_OFFSET = kArm ? 0 : 0xD0000000;
constexpr uint64_t X86_MAX_RAM = 0xC0000000;
constexpr uint64_t DTB_RESERVE = 2 * MIB;
constexpr const char* DEFAULT_CMDLINE =
    kArm ? "console=ttyAMA0 earlycon=pl011,0x09000000" : "console=ttyS0 reboot=k pci=off";

uint64_t size_mask(uint32_t size) { return size >= 8 ? ~0ULL : (1ULL << (size * 8)) - 1; }

// Built-in guest: checks its device tree, prints a line and powers off.
const uint32_t kArmSelfTest[] = {
    0xB9400008, 0x52BDBFC9, 0x7281BA09, 0x6B09011F, 0x54000241,
    0xD2A12005,
    0xD28008C6, 0x390000A6, 0xD2800886, 0x390000A6,
    0xD2800A86, 0x390000A6, 0xD2800406, 0x390000A6,
    0xD28009E6, 0x390000A6, 0xD2800966, 0x390000A6,
    0xD2800426, 0x390000A6, 0xD2800146, 0x390000A6,
    0xD2800100, 0xF2B08000, 0xD4000002
};
// mov dx, COM1; print "BHV OK!\n"; reset through the keyboard controller; hlt loop
const uint8_t kX86SelfTest[] = {
    0x66, 0xBA, 0xF8, 0x03,
    0xB0, 'B', 0xEE, 0xB0, 'H', 0xEE, 0xB0, 'V', 0xEE, 0xB0, ' ', 0xEE,
    0xB0, 'O', 0xEE, 0xB0, 'K', 0xEE, 0xB0, '!', 0xEE, 0xB0, '\n', 0xEE,
    0xB0, 0xFE, 0xE6, 0x64, 0xF4, 0xEB, 0xFD
};

}

Vm::Vm(VmConfig cfg) : cfg_(std::move(cfg)) {
    if (cfg_.cpus == 0) cfg_.cpus = 1;
    if (cfg_.ram_mb < 16) throw std::runtime_error("[BHV] --ram must be at least 16 MB");
    if (!kArm && cfg_.ram_mb * MIB > X86_MAX_RAM) throw std::runtime_error("[BHV] --ram is limited to 3072 MB on x86");
    if (cfg_.gdb_port && !cfg_.load_state.empty())
        throw std::runtime_error("[BHV] --gdb cannot be combined with --load-state");
    if (cfg_.save_after_ms && cfg_.save_state.empty())
        throw std::runtime_error("[BHV] --save-after needs --save-state <file>");
    if (cfg_.cmdline.empty()) cfg_.cmdline = DEFAULT_CMDLINE;

    // ARM snapshots carry the software GIC, whose state is portable between hosts.
    if (kArm && cfg_.irqchip == IrqchipMode::Auto && (!cfg_.save_state.empty() || !cfg_.load_state.empty()))
        cfg_.irqchip = IrqchipMode::Soft;

    backend_ = create_platform_backend(cfg_.cpus, cfg_.irqchip);
    if (kArm && backend_->kernel_irqchip() && (!cfg_.save_state.empty() || !cfg_.load_state.empty()))
        throw std::runtime_error("[BHV] Snapshots on ARM64 need --irqchip soft");
    ram_ = std::make_unique<GuestMemory>(RAM_BASE, cfg_.ram_mb * MIB);
    backend_->map_ram(RAM_BASE, ram_->size(), ram_->host_ptr());

    cpus_ = std::vector<CpuSlot>(cfg_.cpus);
    if (!backend_->kernel_irqchip()) {
        gic_ = std::make_unique<GicV2>(cfg_.cpus);
        gic_->set_kick([this](uint32_t cpu) { wake_cpu(cpu); });
    }
    if (kArm && !backend_->psci_in_kernel()) psci_ = std::make_unique<PsciController>(cfg_.cpus);
    create_devices();

    if (!cfg_.load_state.empty()) {
        restore_ = std::make_unique<Snapshot>(SnapshotManager::load(cfg_.load_state, *ram_));
        if (restore_->arch != static_cast<uint32_t>(kHostArch) || restore_->num_cpus != cfg_.cpus)
            throw std::runtime_error("[BHV Snapshot] Snapshot was taken with --cpus " +
                                     std::to_string(restore_->num_cpus) + " or on another architecture");
    } else {
        boot_guest();
    }
    if (cfg_.gdb_port) {
        gdb_.reset(new GdbStub(cfg_.gdb_port, *ram_, *this));   // private base: only we may convert
        hold_debug_ = true;
        pause_flag_ = true;
    }
}

Vm::~Vm() = default;

IrqLine Vm::irq_line(uint32_t arm_spi, uint32_t x86_irq) {
    if (gic_) return [this, arm_spi](bool level) { gic_->set_spi(arm_spi, level); };
    uint32_t irq = kArm ? arm_spi : x86_irq;
    // The kernel call is only needed when the level actually changes.
    auto last = std::make_shared<int>(-1);
    return [this, irq, last](bool level) {
        if (*last == static_cast<int>(level)) return;
        *last = level;
        backend_->set_irq(irq, level);
    };
}

void Vm::create_devices() {
    console_ = std::make_unique<Console>(cfg_.tty);
    auto out = [this](uint8_t c) { console_->write(&c, 1); };
    if (kArm) {
        uart_ = std::make_unique<Pl011Uart>(out, irq_line(Pl011Uart::SPI, 0));
        bus_.attach("uart", Pl011Uart::MMIO_BASE, Pl011Uart::MMIO_SIZE, uart_.get());
    } else {
        uart_ = std::make_unique<Uart16550>(out, irq_line(0, Uart16550::IRQ));
    }

    std::string extra;
    auto attach = [&](const char* name, uint64_t base, uint32_t x86_irq, MmioDevice* dev) {
        bus_.attach(name, DEVICE_OFFSET + base, VirtioDevice::MMIO_SIZE, dev);
        if (!kArm) {   // no device tree on x86: announce devices on the command line
            char buf[64];
            std::snprintf(buf, sizeof(buf), " virtio_mmio.device=4K@0x%llx:%u",
                          static_cast<unsigned long long>(DEVICE_OFFSET + base), x86_irq);
            extra += buf;
        }
    };
    if (!cfg_.disk.empty()) {
        blk_ = std::make_unique<VirtioBlk>(cfg_.disk, *ram_, irq_line(VirtioBlk::SPI, 5));
        attach("blk", VirtioBlk::MMIO_BASE, 5, blk_.get());
        if (blk_->read_only()) std::cerr << "[BHV] Disk image is not writable; attached read-only.\n";
    }
    if (cfg_.gui || !cfg_.screenshot.empty()) {
        gpu_ = std::make_unique<VirtioGpu>(800, 600, *ram_, irq_line(VirtioGpu::SPI, 9));
        attach("gpu", VirtioGpu::MMIO_BASE, 9, gpu_.get());
        input_ = std::make_unique<VirtioInput>(*ram_, irq_line(VirtioInput::SPI, 11));
        attach("input", VirtioInput::MMIO_BASE, 11, input_.get());
    }
    if (cfg_.net) {
        net_ = std::make_unique<VirtioNet>(*ram_, irq_line(VirtioNet::SPI, 10), NetOptions{cfg_.net_host_loopback});
        attach("net", VirtioNet::MMIO_BASE, 10, net_.get());
    }
    cfg_.cmdline += extra;
}

std::vector<std::pair<std::string, MmioDevice*>> Vm::stateful_devices() {
    std::vector<std::pair<std::string, MmioDevice*>> v = {{"dev:uart", uart_.get()}};
    if (blk_) v.emplace_back("dev:blk", blk_.get());
    if (gpu_) v.emplace_back("dev:gpu", gpu_.get());
    if (net_) v.emplace_back("dev:net", net_.get());
    if (input_) v.emplace_back("dev:input", input_.get());
    return v;
}

// ------------------------------------------------------------------- boot

void Vm::boot_guest() {
    LoadedKernel kernel;
    if (cfg_.kernel.empty()) {
        const void* code = kArm ? static_cast<const void*>(kArmSelfTest) : kX86SelfTest;
        size_t len = kArm ? sizeof(kArmSelfTest) : sizeof(kX86SelfTest);
        uint64_t at = kArm ? RAM_BASE : 0x100000;
        ram_->write(at, code, len);
        kernel.entry_gpa = at;
        kernel.end_gpa = at + len;
    } else {
        kernel = KernelLoader::load(cfg_.kernel, *ram_, kArm ? RAM_BASE : 0x100000);
        std::cerr << "[BHV] Loaded " << to_string(kernel.format) << " (" << kernel.bytes_loaded << " bytes), entry 0x"
                  << std::hex << kernel.entry_gpa << std::dec << "\n";
    }

    uint64_t top = RAM_BASE + ram_->size() - (kArm ? DTB_RESERVE : 0);
    uint64_t initrd_start = 0, initrd_end = 0;
    if (!cfg_.initrd.empty()) {
        auto initrd = KernelLoader::read_file(cfg_.initrd);
        initrd_start = initrd.size() < top - RAM_BASE ? (top - initrd.size()) & ~0xFFFULL : 0;
        if (initrd_start < kernel.end_gpa)
            throw std::runtime_error("[BHV] Kernel and initrd do not fit in guest RAM (raise --ram)");
        ram_->write(initrd_start, initrd.data(), initrd.size());
        initrd_end = initrd_start + initrd.size();
    } else if (kernel.end_gpa > top) {
        throw std::runtime_error("[BHV] Kernel overlaps the device tree (raise --ram)");
    }

    if (kArm) {
        FdtConfig f;
        f.ram_base = RAM_BASE;
        f.ram_size = ram_->size();
        f.cpu_mpidrs.clear();
        for (uint32_t i = 0; i < cfg_.cpus; ++i) f.cpu_mpidrs.push_back(backend_->mpidr(i));
        f.gic_version = gic_ ? 2 : backend_->gic_version();
        f.has_virtio_blk = blk_ != nullptr;
        f.has_virtio_gpu = gpu_ != nullptr;
        f.has_virtio_net = net_ != nullptr;
        f.has_virtio_input = input_ != nullptr;
        f.initrd_start = initrd_start;
        f.initrd_end = initrd_end;
        f.bootargs = cfg_.cmdline;
        auto dtb = FdtBuilder::build(f);
        if (dtb.size() > DTB_RESERVE) throw std::runtime_error("[BHV] Device tree is too large");
        ram_->write(top, dtb.data(), dtb.size());
        if (!cfg_.dump_dtb.empty()) {
            std::ofstream out(cfg_.dump_dtb, std::ios::binary);
            out.write(reinterpret_cast<const char*>(dtb.data()), static_cast<std::streamsize>(dtb.size()));
            if (!out) throw std::runtime_error("[BHV] Failed to write " + cfg_.dump_dtb);
        }
        boot_regs_.pc = kernel.entry_gpa;
        boot_regs_.gpr[0] = top;
        boot_regs_.sp = initrd_start ? initrd_start : top;
        boot_regs_.flags = 0x3C5;   // EL1h, DAIF masked
    } else {
        boot_regs_ = setup_x86_boot(*ram_, kernel, cfg_.cmdline, initrd_start, initrd_end, cfg_.cpus, boot_tables_);
    }
    __builtin___clear_cache(reinterpret_cast<char*>(ram_->host_ptr()),
                            reinterpret_cast<char*>(ram_->ptr(kernel.end_gpa, 0)));
}

void Vm::restore_devices() {
    std::set<std::string> expected;
    for (auto& [name, dev] : stateful_devices()) {
        ByteReader r(restore_->section(name));
        dev->load(r);
        expected.insert(name);
    }
    for (const auto& [name, data] : restore_->sections)
        if (name.rfind("dev:", 0) == 0 && !expected.count(name))
            throw std::runtime_error("[BHV Snapshot] The snapshot has a '" + name.substr(4) +
                                     "' device; pass the same device options it was taken with");
    backend_->load_state(restore_->section("backend"));
    if (gic_) {
        ByteReader r(restore_->section("gic"));
        gic_->load(r);
    }
    if (psci_) {
        ByteReader r(restore_->section("psci"));
        for (uint32_t i = 0; i < cfg_.cpus; ++i) psci_->set_online(i, r.get<uint8_t>() != 0);
    }
}

// --------------------------------------------------------------- run state

bool Vm::may_run(uint32_t id) const {
    if (hold_snapshot_) return false;
    if (run_only_ >= 0) return static_cast<uint32_t>(run_only_) == id;
    return !hold_debug_;
}

void Vm::wake_cpu(uint32_t id) {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        cpus_[id].wake.notify_all();
    }
    if (cpus_[id].vcpu) cpus_[id].vcpu->kick();
}

void Vm::wait_parked() {
    for (uint32_t i = 0; i < cfg_.cpus; ++i) wake_cpu(i);
    std::unique_lock<std::mutex> lock(mtx_);
    state_cv_.wait(lock, [&] {
        for (uint32_t i = 0; i < cfg_.cpus; ++i)
            if (!cpus_[i].done && !cpus_[i].parked && !may_run(i)) return false;
        return true;
    });
}

void Vm::hold(bool& flag) {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        flag = true;
        if (&flag == &hold_debug_) run_only_ = -1;
        pause_flag_ = true;
    }
    wait_parked();
}

void Vm::release(bool& flag) {
    std::lock_guard<std::mutex> lock(mtx_);
    flag = false;
    pause_flag_ = hold_debug_ || hold_snapshot_;
    for (auto& c : cpus_) c.wake.notify_all();
}

void Vm::stop(const std::string& why, int code) {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (running_.exchange(false)) {
            stop_reason_ = why;
            exit_code_ = code;
        }
        for (auto& c : cpus_) {
            c.wake.notify_all();
            if (c.vcpu) c.vcpu->kick();
        }
        state_cv_.notify_all();
    }
}

void Vm::fail(const std::string& what) { stop(what, 1); }

void Vm::park(uint32_t id) {
    CpuSlot& c = cpus_[id];
    c.vcpu->sync();
    c.vcpu->get_regs(c.regs);
    c.vcpu->get_mmu(c.mmu);
    c.regs_dirty = false;

    std::unique_lock<std::mutex> lock(mtx_);
    if (want_state_) c.state = c.vcpu->save_state();
    c.parked = true;
    state_cv_.notify_all();
    c.wake.wait(lock, [&] { return may_run(id) || !running_.load(); });
    c.parked = false;
    bool step = run_only_ == static_cast<int>(id);
    lock.unlock();
    if (c.regs_dirty) c.vcpu->set_regs(c.regs);
    if (gdb_) c.vcpu->set_debug(true, step);
}

void Vm::wait_powered(uint32_t id) {
    SecondaryBootSpec spec;
    std::unique_lock<std::mutex> lock(mtx_);
    cpus_[id].wake.wait(lock, [&] {
        return !running_.load() || pause_flag_.load() || psci_->take_boot(id, spec);
    });
    lock.unlock();
    if (!psci_->online(id)) return;
    RegState r;
    r.pc = spec.entry_pc;
    r.gpr[0] = spec.context_id;
    r.flags = 0x3C5;
    cpus_[id].vcpu->reset();
    cpus_[id].vcpu->set_regs(r);
}

void Vm::wait_for_interrupt(uint32_t id) {
    if (!gic_) return;
    CpuSlot& c = cpus_[id];
    // Sleep until an interrupt, a pause, or the guest's own timer.
    uint64_t ns = c.vcpu->ns_until_timer(10'000'000);
    std::unique_lock<std::mutex> lock(mtx_);
    c.wake.wait_for(lock, std::chrono::nanoseconds(ns),
                    [&] { return !running_.load() || pause_flag_.load() || gic_->irq_output(id); });
}

// --------------------------------------------------------------- vCPU threads

void Vm::cpu_thread(uint32_t id) {
    CpuSlot& c = cpus_[id];
    try {
        auto vcpu = backend_->create_vcpu(id);
        {
            std::unique_lock<std::mutex> lock(mtx_);
            c.vcpu = std::move(vcpu);
            ++created_;
            state_cv_.notify_all();
            state_cv_.wait(lock, [&] { return started_ || !running_.load(); });
        }
        if (running_.load()) cpu_loop(id);
    } catch (const std::exception& e) {
        fail(e.what());
    }
    {
        std::lock_guard<std::mutex> lock(mtx_);
        c.done = true;
        state_cv_.notify_all();
        // Other threads may still be about to kick this vCPU, but the backend wants it
        // destroyed on its own thread: wait until everyone is out.
    }
    std::unique_lock<std::mutex> lock(mtx_);
    state_cv_.wait(lock, [&] { return teardown_; });
    lock.unlock();
    c.vcpu.reset();
}

void Vm::cpu_loop(uint32_t id) {
    VCpu& v = *cpus_[id].vcpu;
    if (restore_) {
        v.load_state(restore_->section("vcpu" + std::to_string(id)));
    } else if (id == 0) {
        if (!kArm) v.enter_long_mode(boot_tables_.cr3, boot_tables_.gdt);
        v.set_regs(boot_regs_);
    }
    VmExit e;
    while (running_.load()) {
        if (pause_flag_.load()) park(id);
        if (!running_.load()) break;
        if (psci_ && !psci_->online(id)) {
            wait_powered(id);
            continue;
        }
        if (gic_) {
            gic_->set_ppi(id, GicV2::VTIMER_PPI, v.timer_irq_level());
            v.set_irq_level(gic_->irq_output(id));
        }
        v.run(e);
        handle_exit(id, e);
    }
}

void Vm::handle_exit(uint32_t id, VmExit& e) {
    VCpu& v = *cpus_[id].vcpu;
    auto in = [&](uint64_t base, uint64_t size) { return gic_ && e.address >= base && e.address - base < size; };
    switch (e.reason) {
        case ExitReason::MmioWrite: {
            uint64_t val = e.data & size_mask(e.size);
            if (in(GicV2::GICD_BASE, GicV2::GICD_SIZE)) gic_->write_dist(id, e.address - GicV2::GICD_BASE, val, e.size);
            else if (in(GicV2::GICC_BASE, GicV2::GICC_SIZE)) gic_->write_cpu(id, e.address - GicV2::GICC_BASE, val);
            else bus_.write(e.address, val, e.size);
            break;
        }
        case ExitReason::MmioRead: {
            uint64_t val = 0;
            if (in(GicV2::GICD_BASE, GicV2::GICD_SIZE)) val = gic_->read_dist(id, e.address - GicV2::GICD_BASE, e.size);
            else if (in(GicV2::GICC_BASE, GicV2::GICC_SIZE)) val = gic_->read_cpu(id, e.address - GicV2::GICC_BASE);
            else bus_.read(e.address, e.size, val);
            v.complete_mmio_read(val & size_mask(e.size));
            break;
        }
        case ExitReason::IoPortIn:
        case ExitReason::IoPortOut:
            port_io(e);
            break;
        case ExitReason::Hypercall: {
            auto r = psci_->handle(id, e.args[0], e.args[1], e.args[2], e.args[3]);
            v.set_gpr(0, static_cast<uint64_t>(r.ret));
            if (r.cpu_on >= 0) wake_cpu(static_cast<uint32_t>(r.cpu_on));
            if (r.action == PsciController::Action::Suspend) wait_for_interrupt(id);
            if (r.action == PsciController::Action::SystemOff) stop("guest powered off");
            if (r.action == PsciController::Action::SystemReset) stop("guest requested a reset");
            break;
        }
        case ExitReason::Wfi: wait_for_interrupt(id); break;
        case ExitReason::Kicked: break;
        case ExitReason::Debug: {
            if (!gdb_) break;
            bool stepping;
            {
                std::lock_guard<std::mutex> lock(mtx_);
                stepping = run_only_ == static_cast<int>(id);
            }
            if (e.breakpoint) {
                RegState r;
                MmuState mmu;
                v.get_regs(r);
                v.get_mmu(mmu);
                auto gpa = translate_va(mmu, *ram_, r.pc);
                // Guests use breakpoint instructions themselves (BUG(), kprobes, self-tests).
                if (!gpa || !gdb_->owns_breakpoint(*gpa)) {
                    v.reflect_debug(e);
                    if (!stepping) break;
                }
            } else if (!stepping) {
                v.reflect_debug(e);
                break;
            }
            {
                std::lock_guard<std::mutex> lock(mtx_);
                run_only_ = -1;
                hold_debug_ = true;
                pause_flag_ = true;
            }
            gdb_->notify_stop(id);
            break;
        }
        case ExitReason::Halt:
        case ExitReason::Shutdown: stop("guest powered off"); break;
        case ExitReason::Reset: stop("guest requested a reset"); break;
        case ExitReason::Error: {
            RegState r;
            v.get_regs(r);
            char buf[160];
            std::snprintf(buf, sizeof(buf), "vCPU %u stopped on an unhandled exit (code 0x%llx, address 0x%llx, pc 0x%llx)",
                          id, static_cast<unsigned long long>(e.data), static_cast<unsigned long long>(e.address),
                          static_cast<unsigned long long>(r.pc));
            fail(buf);
            break;
        }
    }
}

void Vm::port_io(VmExit& e) {
    bool write = e.reason == ExitReason::IoPortOut;
    uint64_t port = e.address;
    for (uint32_t i = 0; i < e.count; ++i) {
        uint8_t* p = e.io_data + static_cast<size_t>(i) * e.size;
        uint32_t v = 0;
        if (write) std::memcpy(&v, p, e.size);
        if (port >= Uart16550::PORT_BASE && port < Uart16550::PORT_BASE + 8) {
            if (write) uart_->write(port - Uart16550::PORT_BASE, v & 0xFF, 1);
            else v = static_cast<uint32_t>(uart_->read(port - Uart16550::PORT_BASE, 1));
        } else if (port == 0x64) {
            if (write && (v & 0xFF) == 0xFE) stop("guest requested a reset");
            v = 0xFD;   // no keyboard controller, but never "input buffer full"
        } else if (port == 0x70 && write) {
            cmos_index_ = v & 0x7F;
        } else if (port == 0x71 && !write) {   // CMOS clock, BCD, 24-hour, UTC
            std::time_t now = std::time(nullptr);
            std::tm t{};
            gmtime_r(&now, &t);
            auto bcd = [](int n) { return static_cast<uint32_t>((n / 10) << 4 | n % 10); };
            switch (cmos_index_) {
                case 0x00: v = bcd(t.tm_sec); break;
                case 0x02: v = bcd(t.tm_min); break;
                case 0x04: v = bcd(t.tm_hour); break;
                case 0x06: v = bcd(t.tm_wday + 1); break;
                case 0x07: v = bcd(t.tm_mday); break;
                case 0x08: v = bcd(t.tm_mon + 1); break;
                case 0x09: v = bcd(t.tm_year % 100); break;
                case 0x32: v = bcd(19 + t.tm_year / 100); break;
                case 0x0A: v = 0x26; break;
                case 0x0B: v = 0x02; break;
                case 0x0D: v = 0x80; break;
                default: v = 0; break;
            }
        } else if (!write) {
            v = 0xFFFFFFFF;
        }
        if (!write) std::memcpy(p, &v, e.size);
    }
}

// ------------------------------------------------------- debugger & snapshots

void Vm::debug_resume(int step_cpu) {
    std::lock_guard<std::mutex> lock(mtx_);
    run_only_ = step_cpu;
    if (step_cpu < 0) hold_debug_ = false;
    pause_flag_ = hold_debug_ || hold_snapshot_;
    for (auto& c : cpus_) c.wake.notify_all();
}

RegState Vm::debug_regs(uint32_t cpu) { return cpus_[cpu].regs; }
MmuState Vm::debug_mmu(uint32_t cpu) { return cpus_[cpu].mmu; }

void Vm::debug_set_regs(uint32_t cpu, const RegState& regs) {
    cpus_[cpu].regs = regs;
    cpus_[cpu].regs_dirty = true;
}

void Vm::take_snapshot() {
    if (cfg_.save_state.empty()) {
        std::cerr << "\r\n[BHV] No snapshot file configured; start with --save-state <file>.\r\n";
        return;
    }
    if (gdb_) {
        std::cerr << "\r\n[BHV] Snapshots are unavailable while a debugger port is open.\r\n";
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mtx_);
        want_state_ = true;
    }
    hold(hold_snapshot_);
    if (running_.load()) {
        try {
            Snapshot snap;
            snap.arch = static_cast<uint32_t>(kHostArch);
            snap.num_cpus = cfg_.cpus;
            for (uint32_t i = 0; i < cfg_.cpus; ++i) snap.sections["vcpu" + std::to_string(i)] = cpus_[i].state;
            // The poll thread of the network device may still run; each save() takes the device lock.
            for (auto& [name, dev] : stateful_devices()) {
                ByteWriter w;
                dev->save(w);
                snap.sections[name] = w.take();
            }
            snap.sections["backend"] = backend_->save_state();
            if (gic_) {
                ByteWriter w;
                gic_->save(w);
                snap.sections["gic"] = w.take();
            }
            if (psci_) {
                ByteWriter w;
                for (uint32_t i = 0; i < cfg_.cpus; ++i) w.put<uint8_t>(psci_->online(i));
                snap.sections["psci"] = w.take();
            }
            SnapshotManager::save(cfg_.save_state, *ram_, snap);
            std::cerr << "\r\n[BHV] Saved VM snapshot to " << cfg_.save_state << "\r\n";
        } catch (const std::exception& e) {
            std::cerr << "\r\n" << e.what() << "\r\n";
            if (cfg_.save_after_ms) fail("snapshot failed");
        }
    }
    {
        std::lock_guard<std::mutex> lock(mtx_);
        want_state_ = false;
    }
    release(hold_snapshot_);
}

void Vm::control_loop() {
    auto start = std::chrono::steady_clock::now();
    while (running_.load()) {
        {
            std::unique_lock<std::mutex> lock(mtx_);
            state_cv_.wait_for(lock, std::chrono::milliseconds(20), [&] { return !running_.load(); });
        }
        if (quit_requested_.load()) stop("stopped by the user");
        if (snapshot_requested_.exchange(false) && running_.load()) take_snapshot();
        if (cfg_.save_after_ms && running_.load() &&
            std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(cfg_.save_after_ms)) {
            take_snapshot();
            stop("snapshot complete");
        }
    }
}

int Vm::run() {
    for (uint32_t i = 0; i < cfg_.cpus; ++i) cpus_[i].thread = std::thread([this, i] { cpu_thread(i); });
    {
        std::unique_lock<std::mutex> lock(mtx_);
        state_cv_.wait(lock, [&] { return created_ == cfg_.cpus || !running_.load(); });
    }
    std::thread control;
    if (running_.load()) {
        try {
            backend_->finalize();
            if (restore_) restore_devices();
            if (gdb_) {
                gdb_->wait_for_connection();
                gdb_->start();
            }
            if (!cfg_.kernel.empty() || restore_)
                console_->start([this](const uint8_t* p, size_t n) { uart_->receive(p, n); },
                                [this] { request_quit(); }, [this] { request_snapshot(); });
        } catch (const std::exception& e) {
            fail(e.what());
        }
        {
            std::lock_guard<std::mutex> lock(mtx_);
            started_ = true;
            state_cv_.notify_all();
        }
        control = std::thread([this] { control_loop(); });
        if (cfg_.gui && !run_gui_window(*gpu_, input_.get(), running_))
            std::cerr << "[BHV] No native display window on this platform; use --screenshot to capture the framebuffer.\n";
        else if (cfg_.gui)
            stop("display window closed");
    }
    if (control.joinable()) control.join();
    stop(stop_reason_, exit_code_);   // re-kick anything that raced with shutdown
    if (gdb_) gdb_.reset();
    {
        std::unique_lock<std::mutex> lock(mtx_);
        state_cv_.wait(lock, [&] {
            for (auto& c : cpus_)
                if (!c.done) return false;
            return true;
        });
    }
    // The console, network and GIC can all still raise interrupts; silence them
    // before the vCPUs they would kick go away.
    console_->stop();
    net_.reset();
    {
        std::lock_guard<std::mutex> lock(mtx_);
        teardown_ = true;
        state_cv_.notify_all();
    }
    for (auto& c : cpus_) c.thread.join();

    if (!cfg_.screenshot.empty()) {
        if (gpu_->write_ppm(cfg_.screenshot)) std::cerr << "[BHV] Wrote framebuffer to " << cfg_.screenshot << "\n";
        else std::cerr << "[BHV] Failed to write " << cfg_.screenshot << "\n";
    }
    std::cerr << "[BHV] VM stopped: " << stop_reason_ << "\n";
    return exit_code_;
}

}
