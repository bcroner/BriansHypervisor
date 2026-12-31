#if defined(__linux__) && defined(__aarch64__)
#include "bhv/serial.hpp"
#include "bhv/smp.hpp"
#include "arm64_exception.hpp"
#include "kvm_common.hpp"
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace bhv {

using namespace kvm;

namespace {
constexpr uint64_t VGIC_DIST = GicV2::GICD_BASE, VGIC_CPU = GicV2::GICC_BASE, VGIC_REDIST = 0x080A0000;

constexpr uint64_t core_reg(size_t offset) {
    return KVM_REG_ARM64 | KVM_REG_SIZE_U64 | KVM_REG_ARM_CORE | (offset / sizeof(uint32_t));
}
constexpr uint64_t REG_X0 = core_reg(offsetof(struct kvm_regs, regs.regs));
constexpr uint64_t REG_SP_EL0 = core_reg(offsetof(struct kvm_regs, regs.sp));
constexpr uint64_t REG_PC = core_reg(offsetof(struct kvm_regs, regs.pc));
constexpr uint64_t REG_PSTATE = core_reg(offsetof(struct kvm_regs, regs.pstate));
constexpr uint64_t REG_SP_EL1 = core_reg(offsetof(struct kvm_regs, sp_el1));
constexpr uint64_t VBAR_EL1 = ARM64_SYS_REG(3, 0, 12, 0, 0), ESR_EL1 = ARM64_SYS_REG(3, 0, 5, 2, 0);
constexpr uint64_t REG_ELR_EL1 = core_reg(offsetof(struct kvm_regs, elr_el1));
constexpr uint64_t REG_SPSR_EL1 = core_reg(offsetof(struct kvm_regs, spsr));
constexpr uint64_t PSTATE_IF = 0xC0;
constexpr uint64_t SCTLR_EL1 = ARM64_SYS_REG(3, 0, 1, 0, 0), TCR_EL1 = ARM64_SYS_REG(3, 0, 2, 0, 2);
constexpr uint64_t TTBR0_EL1 = ARM64_SYS_REG(3, 0, 2, 0, 0), TTBR1_EL1 = ARM64_SYS_REG(3, 0, 2, 0, 1);

class KvmArmVm;

class KvmArmVCpu : public VCpuBase {
public:
    KvmArmVCpu(KvmArmVm& vm, uint32_t id, bool soft_gic);
    ~KvmArmVCpu() override;

    void set_gpr(uint32_t i, uint64_t v) override { set(REG_X0 + 2 * i, v); }
    void get_regs(RegState& r) override;
    void set_regs(const RegState& r) override;
    void get_mmu(MmuState& m) override {
        m.sctlr = get(SCTLR_EL1);
        m.tcr = get(TCR_EL1);
        m.ttbr0 = get(TTBR0_EL1);
        m.ttbr1 = get(TTBR1_EL1);
    }
    void set_irq_level(bool level) override;
    bool timer_irq_level() override { return run_->s.regs.device_irq_level & KVM_ARM_DEV_EL1_VTIMER; }
    void set_debug(bool enable, bool step) override;
    void run(VmExit& out) override;
    void reflect_debug(const VmExit& e) override;
    std::vector<uint8_t> save_state() override;
    void load_state(const std::vector<uint8_t>& blob) override;

private:
    uint64_t get(uint64_t id) const {
        uint64_t v = 0;
        struct kvm_one_reg r{id, reinterpret_cast<uint64_t>(&v)};
        if (xioctl(fd_, KVM_GET_ONE_REG, &r) < 0) die("KVM_GET_ONE_REG failed");
        return v;
    }
    void set(uint64_t id, uint64_t v) {
        struct kvm_one_reg r{id, reinterpret_cast<uint64_t>(&v)};
        if (xioctl(fd_, KVM_SET_ONE_REG, &r) < 0) die("KVM_SET_ONE_REG failed");
    }
    static uint64_t sp_reg(uint64_t pstate) { return (pstate & 0xF) == 5 ? REG_SP_EL1 : REG_SP_EL0; }
    int irq_level_ = -1;
    timer_t wfi_timer_{};
    bool have_timer_ = false;
    uint64_t step_unmask_ = 0;   // PSTATE.I/F bits to clear again after a single step
};

class KvmArmVm : public VmBase {
public:
    KvmArmVm(uint32_t cpus, IrqchipMode mode) : cpus_(cpus) {
        // Hosts with fewer than 40 physical address bits need an explicit size.
        int ipa = check(KVM_CAP_ARM_VM_IPA_SIZE);
        create_vm(ipa > 0 && ipa < 40 ? KVM_VM_TYPE_ARM_IPA_SIZE(static_cast<unsigned long>(ipa)) : 0);
        if (mode != IrqchipMode::Soft) {
            if (cpus <= 8 && device_supported(KVM_DEV_TYPE_ARM_VGIC_V2)) gic_ = 2;
            else if (cpus <= 123 && device_supported(KVM_DEV_TYPE_ARM_VGIC_V3)) gic_ = 3;
            else if (mode == IrqchipMode::Kernel)
                throw std::runtime_error("[BHV KVM] No in-kernel GIC supports this configuration");
        }
        if (!gic_ && check(KVM_CAP_ARM_USER_IRQ) <= 0)
            throw std::runtime_error("[BHV KVM] Host kernel supports neither an in-kernel GIC nor userspace interrupts");
        if (xioctl(vm_, KVM_ARM_PREFERRED_TARGET, &init_) < 0) die("KVM_ARM_PREFERRED_TARGET failed");
    }

    const char* name() const override { return "KVM ARM64"; }
    std::unique_ptr<VCpu> create_vcpu(uint32_t id) override { return std::make_unique<KvmArmVCpu>(*this, id, !gic_); }
    bool kernel_irqchip() const override { return gic_ != 0; }
    bool psci_in_kernel() const override { return true; }
    uint32_t gic_version() const override { return gic_ ? gic_ : 2; }
    uint64_t mpidr(uint32_t cpu) const override { return (cpu & 0xF) | ((cpu >> 4) & 0xFF) << 8; }
    const struct kvm_vcpu_init& init() const { return init_; }

    void finalize() override {
        if (!gic_) return;
        struct kvm_create_device d{};
        d.type = gic_ == 2 ? KVM_DEV_TYPE_ARM_VGIC_V2 : KVM_DEV_TYPE_ARM_VGIC_V3;
        if (xioctl(vm_, KVM_CREATE_DEVICE, &d) < 0) die("Cannot create the in-kernel GIC");
        gic_fd_ = Fd(static_cast<int>(d.fd));
        uint32_t irqs = GicV2::NUM_IRQS;
        attr(KVM_DEV_ARM_VGIC_GRP_NR_IRQS, 0, &irqs);
        uint64_t dist = VGIC_DIST, second = gic_ == 2 ? VGIC_CPU : VGIC_REDIST;
        attr(KVM_DEV_ARM_VGIC_GRP_ADDR, gic_ == 2 ? KVM_VGIC_V2_ADDR_TYPE_DIST : KVM_VGIC_V3_ADDR_TYPE_DIST, &dist);
        attr(KVM_DEV_ARM_VGIC_GRP_ADDR, gic_ == 2 ? KVM_VGIC_V2_ADDR_TYPE_CPU : KVM_VGIC_V3_ADDR_TYPE_REDIST, &second);
        attr(KVM_DEV_ARM_VGIC_GRP_CTRL, KVM_DEV_ARM_VGIC_CTRL_INIT, nullptr);
    }

    void set_irq(uint32_t spi, bool level) override {
        struct kvm_irq_level l{};
        l.irq = (KVM_ARM_IRQ_TYPE_SPI << KVM_ARM_IRQ_TYPE_SHIFT) | (32 + spi);
        l.level = level;
        xioctl(vm_, KVM_IRQ_LINE, &l);
    }

private:
    bool device_supported(uint32_t type) {
        struct kvm_create_device d{type, 0, KVM_CREATE_DEVICE_TEST};
        return xioctl(vm_, KVM_CREATE_DEVICE, &d) == 0;
    }
    void attr(uint32_t group, uint64_t id, void* data) {
        struct kvm_device_attr a{0, group, id, reinterpret_cast<uint64_t>(data)};
        if (xioctl(gic_fd_, KVM_SET_DEVICE_ATTR, &a) < 0) die("Cannot configure the in-kernel GIC");
    }
    uint32_t cpus_, gic_ = 0;
    Fd gic_fd_;
    struct kvm_vcpu_init init_{};
};

KvmArmVCpu::KvmArmVCpu(KvmArmVm& vm, uint32_t id, bool soft_gic) : VCpuBase(vm, id) {
    struct kvm_vcpu_init init = vm.init();
    init.features[0] |= 1u << KVM_ARM_VCPU_PSCI_0_2;
    if (id > 0) init.features[0] |= 1u << KVM_ARM_VCPU_POWER_OFF;
    if (xioctl(fd_, KVM_ARM_VCPU_INIT, &init) < 0) die("KVM_ARM_VCPU_INIT failed");

    if (soft_gic) {
        // With a userspace GIC, current kernels leave a vCPU that is halted in WFI
        // asleep even after its virtual timer has expired. A periodic signal gets it
        // back out to userspace, which then sees the timer line and injects it.
        struct sigevent ev{};
        ev.sigev_notify = SIGEV_THREAD_ID;
        ev.sigev_signo = KICK_SIGNAL;
        ev._sigev_un._tid = static_cast<int>(::syscall(SYS_gettid));
        if (timer_create(CLOCK_MONOTONIC, &ev, &wfi_timer_) != 0) die("timer_create failed");
        have_timer_ = true;
        struct itimerspec period{{0, 4'000'000}, {0, 4'000'000}};
        timer_settime(wfi_timer_, 0, &period, nullptr);
    }
}

KvmArmVCpu::~KvmArmVCpu() {
    if (have_timer_) timer_delete(wfi_timer_);
}

void KvmArmVCpu::get_regs(RegState& r) {
    for (uint32_t i = 0; i < 31; ++i) r.gpr[i] = get(REG_X0 + 2 * i);
    r.pc = get(REG_PC);
    r.flags = get(REG_PSTATE);
    r.sp = get(sp_reg(r.flags));
}

void KvmArmVCpu::set_regs(const RegState& r) {
    for (uint32_t i = 0; i < 31; ++i) set(REG_X0 + 2 * i, r.gpr[i]);
    set(REG_PC, r.pc);
    set(REG_PSTATE, r.flags);
    set(sp_reg(r.flags), r.sp);
}

void KvmArmVCpu::set_irq_level(bool level) {
    if (irq_level_ == static_cast<int>(level)) return;
    irq_level_ = level;
    struct kvm_irq_level l{};
    l.irq = (KVM_ARM_IRQ_TYPE_CPU << KVM_ARM_IRQ_TYPE_SHIFT) | (id_ << KVM_ARM_IRQ_VCPU_SHIFT) | KVM_ARM_IRQ_CPU_IRQ;
    l.level = level;
    if (xioctl(vm_.vm_fd(), KVM_IRQ_LINE, &l) < 0) die("KVM_IRQ_LINE failed");
}

void KvmArmVCpu::set_debug(bool enable, bool step) {
    struct kvm_guest_debug d{};
    if (enable) d.control = KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_USE_SW_BP | (step ? KVM_GUESTDBG_SINGLESTEP : 0);
    if (xioctl(fd_, KVM_SET_GUEST_DEBUG, &d) < 0) die("KVM_SET_GUEST_DEBUG failed");
    // Hold interrupts off for the stepped instruction, or a pending timer tick
    // would make every step land in the interrupt vector.
    if (step) {
        uint64_t pstate = get(REG_PSTATE);
        step_unmask_ |= ~pstate & PSTATE_IF;
        set(REG_PSTATE, pstate | PSTATE_IF);
    }
}

void KvmArmVCpu::run(VmExit& out) {
    VCpuBase::run(out);
    if (out.reason != ExitReason::Debug) return;
    out.data = run_->debug.arch.hsr;
    out.breakpoint = ((out.data >> 26) & 0x3F) == 0x3C;
    if (step_unmask_) {
        set(REG_PSTATE, get(REG_PSTATE) & ~step_unmask_);
        step_unmask_ = 0;
    }
}

void KvmArmVCpu::reflect_debug(const VmExit& e) {
    auto x = take_el1_sync(get(REG_PC), get(REG_PSTATE), get(VBAR_EL1), get(SCTLR_EL1));
    set(ESR_EL1, e.data);
    set(REG_ELR_EL1, x.elr);
    set(REG_SPSR_EL1, x.spsr);
    set(REG_PSTATE, x.pstate);
    set(REG_PC, x.pc);
}

std::vector<uint8_t> KvmArmVCpu::save_state() {
    struct kvm_reg_list probe{};
    if (xioctl(fd_, KVM_GET_REG_LIST, &probe) < 0 && errno != E2BIG) die("KVM_GET_REG_LIST failed");
    std::vector<uint64_t> buf(1 + probe.n);
    buf[0] = probe.n;
    if (xioctl(fd_, KVM_GET_REG_LIST, buf.data()) < 0) die("KVM_GET_REG_LIST failed");

    ByteWriter w;
    w.put<uint64_t>(buf[0]);
    for (uint64_t i = 1; i <= buf[0]; ++i) {
        std::vector<uint8_t> v(size_t{1} << ((buf[i] & KVM_REG_SIZE_MASK) >> KVM_REG_SIZE_SHIFT));
        struct kvm_one_reg r{buf[i], reinterpret_cast<uint64_t>(v.data())};
        if (xioctl(fd_, KVM_GET_ONE_REG, &r) < 0) die("KVM_GET_ONE_REG failed");
        w.put(buf[i]);
        w.blob(v);
    }
    struct kvm_mp_state mp{};
    if (xioctl(fd_, KVM_GET_MP_STATE, &mp) < 0) die("KVM_GET_MP_STATE failed");
    w.put(mp);
    struct kvm_vcpu_events ev{};
    bool have_events = vm_.check(KVM_CAP_VCPU_EVENTS) > 0 && xioctl(fd_, KVM_GET_VCPU_EVENTS, &ev) == 0;
    w.put<uint8_t>(have_events);
    w.put(ev);
    return w.take();
}

void KvmArmVCpu::load_state(const std::vector<uint8_t>& blob) {
    ByteReader rd(blob);
    uint64_t n = rd.get<uint64_t>();
    for (uint64_t i = 0; i < n; ++i) {
        uint64_t id = rd.get<uint64_t>();
        auto v = rd.blob();
        if (v.size() != size_t{1} << ((id & KVM_REG_SIZE_MASK) >> KVM_REG_SIZE_SHIFT))
            throw std::runtime_error("[BHV KVM] Corrupt snapshot register list");
        std::vector<uint8_t> cur(v.size());
        struct kvm_one_reg g{id, reinterpret_cast<uint64_t>(cur.data())};
        // Identification registers are often read-only; that is fine if they already match.
        if (xioctl(fd_, KVM_GET_ONE_REG, &g) == 0 && cur == v) continue;
        struct kvm_one_reg r{id, reinterpret_cast<uint64_t>(v.data())};
        if (xioctl(fd_, KVM_SET_ONE_REG, &r) < 0) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "Cannot restore register 0x%llx (different host CPU or kernel?)",
                          static_cast<unsigned long long>(id));
            die(buf);
        }
    }
    auto mp = rd.get<struct kvm_mp_state>();
    if (xioctl(fd_, KVM_SET_MP_STATE, &mp) < 0) die("KVM_SET_MP_STATE failed");
    bool have_events = rd.get<uint8_t>() != 0;
    auto ev = rd.get<struct kvm_vcpu_events>();
    if (have_events && xioctl(fd_, KVM_SET_VCPU_EVENTS, &ev) < 0) die("KVM_SET_VCPU_EVENTS failed");
}
}

std::unique_ptr<Backend> create_platform_backend(uint32_t cpus, IrqchipMode mode) {
    return std::make_unique<KvmArmVm>(cpus, mode);
}

}
#endif
