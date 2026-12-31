#ifdef __APPLE__
#include "bhv/vcpu.hpp"
#include <stdexcept>

#if defined(__arm64__)
#include "arm64_exception.hpp"
#include "bhv/serial.hpp"
#include <Hypervisor/Hypervisor.h>
#include <algorithm>
#include <iterator>
#include <mach/mach_time.h>
#include <mutex>
#include <string>
#include <vector>

namespace bhv {

namespace {
constexpr uint64_t PSTATE_IF = 0xC0, PSTATE_SS = 1ULL << 21, MDSCR_SS = 1;
constexpr uint64_t RESET_PSTATE = 0x3C5;   // EL1h, DAIF masked

// EL1 state that makes up a vCPU, besides the general registers.
const hv_sys_reg_t kSysRegs[] = {
    HV_SYS_REG_SCTLR_EL1, HV_SYS_REG_CPACR_EL1, HV_SYS_REG_TTBR0_EL1, HV_SYS_REG_TTBR1_EL1,
    HV_SYS_REG_TCR_EL1, HV_SYS_REG_MAIR_EL1, HV_SYS_REG_AMAIR_EL1, HV_SYS_REG_VBAR_EL1,
    HV_SYS_REG_CONTEXTIDR_EL1, HV_SYS_REG_TPIDR_EL0, HV_SYS_REG_TPIDRRO_EL0, HV_SYS_REG_TPIDR_EL1,
    HV_SYS_REG_SPSR_EL1, HV_SYS_REG_ELR_EL1, HV_SYS_REG_SP_EL0, HV_SYS_REG_SP_EL1,
    HV_SYS_REG_AFSR0_EL1, HV_SYS_REG_AFSR1_EL1, HV_SYS_REG_ESR_EL1, HV_SYS_REG_FAR_EL1,
    HV_SYS_REG_PAR_EL1, HV_SYS_REG_CSSELR_EL1, HV_SYS_REG_CNTKCTL_EL1, HV_SYS_REG_MDSCR_EL1,
    HV_SYS_REG_APIAKEYLO_EL1, HV_SYS_REG_APIAKEYHI_EL1, HV_SYS_REG_APIBKEYLO_EL1, HV_SYS_REG_APIBKEYHI_EL1,
    HV_SYS_REG_APDAKEYLO_EL1, HV_SYS_REG_APDAKEYHI_EL1, HV_SYS_REG_APDBKEYLO_EL1, HV_SYS_REG_APDBKEYHI_EL1,
    HV_SYS_REG_APGAKEYLO_EL1, HV_SYS_REG_APGAKEYHI_EL1,
    HV_SYS_REG_CNTV_CVAL_EL0, HV_SYS_REG_CNTV_CTL_EL0,
};

void check(hv_return_t r, const char* what) {
    if (r == HV_SUCCESS) return;
    std::string msg = std::string("[BHV HVF] ") + what + " failed (error " + std::to_string(static_cast<uint32_t>(r)) + ")";
    if (r == HV_DENIED) msg += ": the binary lacks the com.apple.security.hypervisor entitlement; see README";
    throw std::runtime_error(msg);
}

class HvfBackend;

class HvfVCpu : public VCpu {
public:
    HvfVCpu(HvfBackend& vm, uint32_t id);
    ~HvfVCpu() override { hv_vcpu_destroy(vcpu_); }

    uint32_t id() const override { return id_; }
    void run(VmExit& out) override;
    void complete_mmio_read(uint64_t value) override;
    void set_gpr(uint32_t i, uint64_t v) override {
        if (i < 31) set(static_cast<hv_reg_t>(HV_REG_X0 + i), v);
    }
    void get_regs(RegState& r) override;
    void set_regs(const RegState& r) override;
    void get_mmu(MmuState& m) override {
        m.sctlr = get_sys(HV_SYS_REG_SCTLR_EL1);
        m.tcr = get_sys(HV_SYS_REG_TCR_EL1);
        m.ttbr0 = get_sys(HV_SYS_REG_TTBR0_EL1);
        m.ttbr1 = get_sys(HV_SYS_REG_TTBR1_EL1);
    }
    void reset() override { apply(initial_); }
    void set_irq_level(bool level) override {
        // Consumed by every run, so it is re-asserted each time round the loop.
        hv_vcpu_set_pending_interrupt(vcpu_, HV_INTERRUPT_TYPE_IRQ, level);
    }
    bool timer_irq_level() override;
    uint64_t ns_until_timer(uint64_t cap) override;
    void set_debug(bool enable, bool step) override;
    void reflect_debug(const VmExit& e) override {
        auto x = take_el1_sync(get(HV_REG_PC), get(HV_REG_CPSR), get_sys(HV_SYS_REG_VBAR_EL1), get_sys(HV_SYS_REG_SCTLR_EL1));
        set_sys(HV_SYS_REG_ESR_EL1, e.data);
        set_sys(HV_SYS_REG_ELR_EL1, x.elr);
        set_sys(HV_SYS_REG_SPSR_EL1, x.spsr);
        set(HV_REG_CPSR, x.pstate);
        set(HV_REG_PC, x.pc);
    }
    std::vector<uint8_t> save_state() override;
    void load_state(const std::vector<uint8_t>& blob) override;
    void kick() override { hv_vcpus_exit(&vcpu_, 1); }

private:
    uint64_t get(hv_reg_t r) const { uint64_t v = 0; hv_vcpu_get_reg(vcpu_, r, &v); return v; }
    void set(hv_reg_t r, uint64_t v) { hv_vcpu_set_reg(vcpu_, r, v); }
    uint64_t get_sys(hv_sys_reg_t r) const { uint64_t v = 0; hv_vcpu_get_sys_reg(vcpu_, r, &v); return v; }
    void set_sys(hv_sys_reg_t r, uint64_t v) { hv_vcpu_set_sys_reg(vcpu_, r, v); }
    void skip_insn() { set(HV_REG_PC, get(HV_REG_PC) + 4); }
    uint64_t guest_counter() const {
        uint64_t off = 0;
        hv_vcpu_get_vtimer_offset(vcpu_, &off);
        return mach_absolute_time() - off;
    }
    std::vector<uint64_t> sys_state() const {
        std::vector<uint64_t> v;
        for (hv_sys_reg_t r : kSysRegs) v.push_back(get_sys(r));
        return v;
    }
    void apply(const std::vector<uint64_t>& v) {
        for (size_t i = 0; i < std::size(kSysRegs); ++i) set_sys(kSysRegs[i], v[i]);
    }

    HvfBackend& vm_;
    uint32_t id_;
    hv_vcpu_t vcpu_{};
    hv_vcpu_exit_t* exit_ = nullptr;
    std::vector<uint64_t> initial_;
    // Load waiting for its MMIO result.
    uint32_t load_reg_ = 31, load_size_ = 0;
    bool load_signed_ = false, load_64_ = false;
    bool stepping_ = false;
    uint64_t step_unmask_ = 0;
};

class HvfBackend : public Backend {
public:
    HvfBackend(uint32_t cpus, IrqchipMode mode) {
        if (mode == IrqchipMode::Kernel)
            throw std::runtime_error("[BHV HVF] macOS always uses the software GIC (--irqchip soft)");
        uint32_t max = 0;
        hv_vm_get_max_vcpu_count(&max);
        if (max && cpus > max) throw std::runtime_error("[BHV HVF] This Mac supports at most " + std::to_string(max) + " vCPUs");
        check(hv_vm_create(nullptr), "hv_vm_create");
        offset_ = mach_absolute_time();   // guest time starts at zero
    }
    ~HvfBackend() override { hv_vm_destroy(); }

    const char* name() const override { return "Hypervisor.framework"; }
    void map_ram(uint64_t gpa, uint64_t size, void* hva) override {
        check(hv_vm_map(hva, gpa, size, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC), "hv_vm_map");
    }
    std::unique_ptr<VCpu> create_vcpu(uint32_t id) override { return std::make_unique<HvfVCpu>(*this, id); }

    uint64_t vtimer_offset() const { return offset_; }
    // All vCPUs must agree on the counter, so the first one restored decides.
    uint64_t restore_counter(uint64_t counter) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!restored_) {
            offset_ = mach_absolute_time() - counter;
            restored_ = true;
        }
        return offset_;
    }

private:
    std::mutex mtx_;
    uint64_t offset_ = 0;
    bool restored_ = false;
};

HvfVCpu::HvfVCpu(HvfBackend& vm, uint32_t id) : vm_(vm), id_(id) {
    check(hv_vcpu_create(&vcpu_, &exit_, nullptr), "hv_vcpu_create");
    set_sys(HV_SYS_REG_MPIDR_EL1, (1ULL << 31) | id);
    set(HV_REG_CPSR, RESET_PSTATE);
    // The boot code of small bare-metal guests may use FP before touching CPACR.
    set_sys(HV_SYS_REG_CPACR_EL1, 3ULL << 20);
    set_sys(HV_SYS_REG_CNTV_CTL_EL0, 0);
    check(hv_vcpu_set_vtimer_offset(vcpu_, vm.vtimer_offset()), "hv_vcpu_set_vtimer_offset");
    hv_vcpu_set_vtimer_mask(vcpu_, false);
    initial_ = sys_state();
}

bool HvfVCpu::timer_irq_level() {
    // ENABLE and ISTATUS set, IMASK clear.
    bool level = (get_sys(HV_SYS_REG_CNTV_CTL_EL0) & 7) == 5;
    // The framework masks the timer when it reports it; re-arm once the guest is done with it.
    if (!level) hv_vcpu_set_vtimer_mask(vcpu_, false);
    return level;
}

uint64_t HvfVCpu::ns_until_timer(uint64_t cap) {
    if ((get_sys(HV_SYS_REG_CNTV_CTL_EL0) & 3) != 1) return cap;   // off or masked
    uint64_t cval = get_sys(HV_SYS_REG_CNTV_CVAL_EL0), now = guest_counter();
    if (cval <= now) return 0;
    static const mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t t; mach_timebase_info(&t); return t; }();
    uint64_t ticks = cval - now;
    if (ticks > cap) return cap;   // a tick is never shorter than a nanosecond
    return std::min(cap, ticks * tb.numer / tb.denom);
}

void HvfVCpu::run(VmExit& out) {
    while (true) {
        out = VmExit{};
        check(hv_vcpu_run(vcpu_), "hv_vcpu_run");
        if (exit_->reason == HV_EXIT_REASON_CANCELED || exit_->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
            out.reason = ExitReason::Kicked;   // the loop samples the timer and any new state
            return;
        }
        if (exit_->reason != HV_EXIT_REASON_EXCEPTION) {
            out.data = exit_->reason;
            return;
        }

        uint64_t esr = exit_->exception.syndrome;
        switch ((esr >> 26) & 0x3F) {
            case 0x01:   // WFI / WFE
                skip_insn();
                out.reason = (esr & 1) ? ExitReason::Kicked : ExitReason::Wfi;
                return;
            case 0x17:   // SMC: unlike HVC, returns to the instruction itself
                skip_insn();
                [[fallthrough]];
            case 0x16:   // HVC
                out.reason = ExitReason::Hypercall;
                for (int i = 0; i < 4; ++i) out.args[i] = get(static_cast<hv_reg_t>(HV_REG_X0 + i));
                return;
            case 0x18: { // system registers nobody implements: read as zero, ignore writes
                uint32_t rt = (esr >> 5) & 31;
                if ((esr & 1) && rt < 31) set(static_cast<hv_reg_t>(HV_REG_X0 + rt), 0);
                skip_insn();
                continue;
            }
            case 0x24: { // data abort outside RAM
                out.address = exit_->exception.physical_address;
                if (esr & (1u << 8)) {          // cache maintenance on a device address
                    skip_insn();
                    continue;
                }
                if (!(esr & (1u << 24)))
                    throw std::runtime_error("[BHV HVF] The guest accessed a device with an instruction that cannot be "
                                             "emulated (load/store pair, SIMD or writeback form)");
                bool write = esr & (1u << 6);
                uint32_t reg = (esr >> 16) & 31;
                out.size = 1u << ((esr >> 22) & 3);
                if (write) {
                    out.reason = ExitReason::MmioWrite;
                    out.data = reg < 31 ? get(static_cast<hv_reg_t>(HV_REG_X0 + reg)) : 0;
                } else {
                    out.reason = ExitReason::MmioRead;
                    load_reg_ = reg;
                    load_size_ = out.size;
                    load_signed_ = esr & (1u << 21);
                    load_64_ = esr & (1u << 15);
                }
                skip_insn();
                return;
            }
            case 0x32:   // software step
            case 0x33:
                out.reason = ExitReason::Debug;
                set(HV_REG_CPSR, get(HV_REG_CPSR) & ~(PSTATE_SS | step_unmask_));
                step_unmask_ = 0;
                return;
            case 0x3C:   // BRK
                out.reason = ExitReason::Debug;
                out.breakpoint = true;
                out.data = esr;
                if (step_unmask_) set(HV_REG_CPSR, get(HV_REG_CPSR) & ~step_unmask_);
                step_unmask_ = 0;
                return;
            default:
                out.address = exit_->exception.physical_address;
                out.data = esr;
                return;
        }
    }
}

void HvfVCpu::complete_mmio_read(uint64_t v) {
    if (load_reg_ >= 31) return;
    if (load_signed_) {
        uint32_t sh = 64 - load_size_ * 8;
        v = static_cast<uint64_t>(static_cast<int64_t>(v << sh) >> sh);
        if (!load_64_) v &= 0xFFFFFFFF;
    }
    set(static_cast<hv_reg_t>(HV_REG_X0 + load_reg_), v);
}

void HvfVCpu::get_regs(RegState& r) {
    for (int i = 0; i < 31; ++i) r.gpr[i] = get(static_cast<hv_reg_t>(HV_REG_X0 + i));
    r.pc = get(HV_REG_PC);
    r.flags = get(HV_REG_CPSR);
    r.sp = get_sys((r.flags & 0xF) == 5 ? HV_SYS_REG_SP_EL1 : HV_SYS_REG_SP_EL0);
}

void HvfVCpu::set_regs(const RegState& r) {
    for (int i = 0; i < 31; ++i) set(static_cast<hv_reg_t>(HV_REG_X0 + i), r.gpr[i]);
    set(HV_REG_PC, r.pc);
    set(HV_REG_CPSR, r.flags);
    set_sys((r.flags & 0xF) == 5 ? HV_SYS_REG_SP_EL1 : HV_SYS_REG_SP_EL0, r.sp);
}

void HvfVCpu::set_debug(bool enable, bool step) {
    hv_vcpu_set_trap_debug_exceptions(vcpu_, enable);
    uint64_t mdscr = get_sys(HV_SYS_REG_MDSCR_EL1), cpsr = get(HV_REG_CPSR);
    if (step) {
        // Interrupts stay off for the stepped instruction, or a pending timer tick
        // would make every step land in the interrupt vector.
        step_unmask_ |= ~cpsr & PSTATE_IF;
        set(HV_REG_CPSR, cpsr | PSTATE_SS | PSTATE_IF);
        set_sys(HV_SYS_REG_MDSCR_EL1, mdscr | MDSCR_SS);
    } else if (stepping_) {
        set(HV_REG_CPSR, cpsr & ~PSTATE_SS);
        set_sys(HV_SYS_REG_MDSCR_EL1, mdscr & ~MDSCR_SS);
    }
    stepping_ = step;
}

std::vector<uint8_t> HvfVCpu::save_state() {
    ByteWriter w;
    RegState r;
    get_regs(r);
    w.put(r);
    for (uint64_t v : sys_state()) w.put(v);
    w.put(get(HV_REG_FPCR));
    w.put(get(HV_REG_FPSR));
    for (int i = 0; i < 32; ++i) {
        hv_simd_fp_uchar16_t q{};
        hv_vcpu_get_simd_fp_reg(vcpu_, static_cast<hv_simd_fp_reg_t>(HV_SIMD_FP_REG_Q0 + i), &q);
        w.put(q);
    }
    w.put(guest_counter());
    return w.take();
}

void HvfVCpu::load_state(const std::vector<uint8_t>& blob) {
    ByteReader rd(blob);
    auto regs = rd.get<RegState>();
    std::vector<uint64_t> sys(std::size(kSysRegs));
    for (auto& v : sys) v = rd.get<uint64_t>();
    apply(sys);
    set_regs(regs);
    set(HV_REG_FPCR, rd.get<uint64_t>());
    set(HV_REG_FPSR, rd.get<uint64_t>());
    for (int i = 0; i < 32; ++i)
        hv_vcpu_set_simd_fp_reg(vcpu_, static_cast<hv_simd_fp_reg_t>(HV_SIMD_FP_REG_Q0 + i), rd.get<hv_simd_fp_uchar16_t>());
    hv_vcpu_set_vtimer_offset(vcpu_, vm_.restore_counter(rd.get<uint64_t>()));
}
}

std::unique_ptr<Backend> create_platform_backend(uint32_t cpus, IrqchipMode mode) {
    return std::make_unique<HvfBackend>(cpus, mode);
}

}

#else

namespace bhv {
std::unique_ptr<Backend> create_platform_backend(uint32_t, IrqchipMode) {
    throw std::runtime_error("[BHV HVF] Only Apple Silicon Macs are supported");
}
}

#endif
#endif
