#if defined(__linux__) && defined(__x86_64__)
#include "bhv/serial.hpp"
#include "kvm_common.hpp"
#include <cerrno>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace bhv {

using namespace kvm;

namespace {
constexpr uint32_t MAX_CPUID = 256;

template <typename T> T query(int fd, unsigned long req, const char* what) {
    T v{};
    if (xioctl(fd, req, &v) < 0) die(what);
    return v;
}
template <typename T> void apply(int fd, unsigned long req, const T& v, const char* what) {
    if (xioctl(fd, req, &v) < 0) die(what);
}

class KvmX86Vm : public VmBase {
public:
    KvmX86Vm(uint32_t cpus, IrqchipMode mode) {
        if (mode == IrqchipMode::Soft) throw std::runtime_error("[BHV KVM] x86 always uses the in-kernel interrupt controllers");
        if (cpus > 254) throw std::runtime_error("[BHV KVM] At most 254 vCPUs are supported on x86");
        create_vm(0);
        // Scratch pages Intel hosts need, placed just below the BIOS area.
        uint64_t ident = 0xFFFBC000;
        apply(vm_, KVM_SET_IDENTITY_MAP_ADDR, ident, "KVM_SET_IDENTITY_MAP_ADDR failed");
        if (xioctl(vm_, KVM_SET_TSS_ADDR, 0xFFFBD000UL) < 0) die("KVM_SET_TSS_ADDR failed");
        if (xioctl(vm_, KVM_CREATE_IRQCHIP) < 0) die("KVM_CREATE_IRQCHIP failed");
        struct kvm_pit_config pit{};
        pit.flags = KVM_PIT_SPEAKER_DUMMY;
        apply(vm_, KVM_CREATE_PIT2, pit, "KVM_CREATE_PIT2 failed");

        // Fixed list of MSRs worth saving.
        struct kvm_msr_list probe{};
        if (xioctl(kvm_, KVM_GET_MSR_INDEX_LIST, &probe) < 0 && errno != E2BIG) die("KVM_GET_MSR_INDEX_LIST failed");
        std::vector<uint32_t> buf(1 + probe.nmsrs);
        buf[0] = probe.nmsrs;
        if (xioctl(kvm_, KVM_GET_MSR_INDEX_LIST, buf.data()) < 0) die("KVM_GET_MSR_INDEX_LIST failed");
        msrs_.assign(buf.begin() + 1, buf.begin() + 1 + buf[0]);
    }

    const char* name() const override { return "KVM x86-64"; }
    std::unique_ptr<VCpu> create_vcpu(uint32_t id) override;
    bool kernel_irqchip() const override { return true; }
    const std::vector<uint32_t>& msrs() const { return msrs_; }

    void set_irq(uint32_t irq, bool level) override {
        struct kvm_irq_level l{};
        l.irq = irq;
        l.level = level;
        xioctl(vm_, KVM_IRQ_LINE, &l);
    }

    std::vector<uint8_t> save_state() override {
        ByteWriter w;
        for (uint32_t chip = 0; chip < 3; ++chip) {
            struct kvm_irqchip c{};
            c.chip_id = chip;
            if (xioctl(vm_, KVM_GET_IRQCHIP, &c) < 0) die("KVM_GET_IRQCHIP failed");
            w.put(c);
        }
        w.put(query<struct kvm_pit_state2>(vm_, KVM_GET_PIT2, "KVM_GET_PIT2 failed"));
        w.put(query<struct kvm_clock_data>(vm_, KVM_GET_CLOCK, "KVM_GET_CLOCK failed"));
        return w.take();
    }

    void load_state(const std::vector<uint8_t>& blob) override {
        ByteReader r(blob);
        for (int i = 0; i < 3; ++i) apply(vm_, KVM_SET_IRQCHIP, r.get<struct kvm_irqchip>(), "KVM_SET_IRQCHIP failed");
        apply(vm_, KVM_SET_PIT2, r.get<struct kvm_pit_state2>(), "KVM_SET_PIT2 failed");
        auto clock = r.get<struct kvm_clock_data>();
        clock.flags = 0;   // resume from the saved value, do not jump by the time spent on disk
        apply(vm_, KVM_SET_CLOCK, clock, "KVM_SET_CLOCK failed");
    }

private:
    std::vector<uint32_t> msrs_;
};

class KvmX86VCpu : public VCpuBase {
public:
    KvmX86VCpu(KvmX86Vm& vm, uint32_t id) : VCpuBase(vm, id), x86_(vm) {
        std::vector<uint8_t> buf(sizeof(struct kvm_cpuid2) + MAX_CPUID * sizeof(struct kvm_cpuid_entry2));
        auto* cpuid = reinterpret_cast<struct kvm_cpuid2*>(buf.data());
        cpuid->nent = MAX_CPUID;
        if (xioctl(vm.kvm_fd(), KVM_GET_SUPPORTED_CPUID, cpuid) < 0) die("KVM_GET_SUPPORTED_CPUID failed");
        for (uint32_t i = 0; i < cpuid->nent; ++i) {
            auto& e = cpuid->entries[i];
            if (e.function == 1) {
                e.ebx = (e.ebx & 0x0000FFFF) | (id << 24) | (1u << 16);   // initial APIC ID, one thread per package
                e.ecx |= 1u << 31;                                       // running under a hypervisor
                if (vm.check(KVM_CAP_TSC_DEADLINE_TIMER) > 0) e.ecx |= 1u << 24;
                e.edx &= ~(1u << 28);
            } else if (e.function == 0xB || e.function == 0x1F) {
                e.eax = e.ebx = 0;
                e.ecx = e.index;
                e.edx = id;
            }
        }
        if (xioctl(fd_, KVM_SET_CPUID2, cpuid) < 0) die("KVM_SET_CPUID2 failed");

        // Fast string operations on, and LINT0/LINT1 wired as the MP table says.
        set_msr(0x1A0, 1);
        auto lapic = query<struct kvm_lapic_state>(fd_, KVM_GET_LAPIC, "KVM_GET_LAPIC failed");
        auto lvt = [&](size_t off, uint32_t mode) {
            uint32_t v;
            std::memcpy(&v, lapic.regs + off, 4);
            v = (v & ~0x700u) | (mode << 8);
            std::memcpy(lapic.regs + off, &v, 4);
        };
        lvt(0x350, 7);   // ExtINT
        lvt(0x360, 4);   // NMI
        apply(fd_, KVM_SET_LAPIC, lapic, "KVM_SET_LAPIC failed");
    }

    void enter_long_mode(uint64_t cr3, uint64_t gdt) override {
        auto s = query<struct kvm_sregs>(fd_, KVM_GET_SREGS, "KVM_GET_SREGS failed");
        struct kvm_segment code{};
        code.limit = 0xFFFFFFFF;
        code.selector = 0x10;
        code.type = 11;
        code.present = code.s = code.l = code.g = 1;
        struct kvm_segment data = code;
        data.selector = 0x18;
        data.type = 3;
        data.l = 0;
        data.db = 1;
        s.cs = code;
        s.ds = s.es = s.fs = s.gs = s.ss = data;
        s.gdt.base = gdt;
        s.gdt.limit = 31;
        s.idt.limit = 0;
        s.cr0 = 0x80050033;   // PG | AM | WP | NE | ET | MP | PE
        s.cr3 = cr3;
        s.cr4 = 0x620;        // PAE | OSFXSR | OSXMMEXCPT
        s.efer = 0x500;       // LME | LMA
        apply(fd_, KVM_SET_SREGS, s, "KVM_SET_SREGS failed");
    }

    void set_gpr(uint32_t i, uint64_t v) override {
        RegState r;
        get_regs(r);
        r.gpr[i] = v;
        set_regs(r);
    }

    void get_regs(RegState& r) override {
        auto k = query<struct kvm_regs>(fd_, KVM_GET_REGS, "KVM_GET_REGS failed");
        const __u64 g[16] = {k.rax, k.rbx, k.rcx, k.rdx, k.rsi, k.rdi, k.rbp, k.rsp,
                             k.r8, k.r9, k.r10, k.r11, k.r12, k.r13, k.r14, k.r15};
        for (int i = 0; i < 16; ++i) r.gpr[i] = g[i];
        r.pc = k.rip;
        r.sp = k.rsp;
        r.flags = k.rflags;
        auto s = query<struct kvm_sregs>(fd_, KVM_GET_SREGS, "KVM_GET_SREGS failed");
        const uint32_t segs[6] = {s.cs.selector, s.ss.selector, s.ds.selector, s.es.selector, s.fs.selector, s.gs.selector};
        std::memcpy(r.segs, segs, sizeof(segs));
    }

    void set_regs(const RegState& r) override {
        struct kvm_regs k{};
        __u64* g[16] = {&k.rax, &k.rbx, &k.rcx, &k.rdx, &k.rsi, &k.rdi, &k.rbp, &k.rsp,
                        &k.r8, &k.r9, &k.r10, &k.r11, &k.r12, &k.r13, &k.r14, &k.r15};
        for (int i = 0; i < 16; ++i) *g[i] = r.gpr[i];
        k.rip = r.pc;
        k.rflags = r.flags | 2;
        apply(fd_, KVM_SET_REGS, k, "KVM_SET_REGS failed");
    }

    void get_mmu(MmuState& m) override {
        auto s = query<struct kvm_sregs>(fd_, KVM_GET_SREGS, "KVM_GET_SREGS failed");
        m.cr0 = s.cr0;
        m.cr3 = s.cr3;
        m.cr4 = s.cr4;
        m.efer = s.efer;
    }

    void set_debug(bool enable, bool step) override {
        struct kvm_guest_debug d{};
        if (enable) d.control = KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_USE_SW_BP | (step ? KVM_GUESTDBG_SINGLESTEP : 0);
        // Do not let a pending interrupt divert the step into its handler.
        int flags = vm_.check(KVM_CAP_SET_GUEST_DEBUG2);
        if (step && flags > 0 && (flags & KVM_GUESTDBG_BLOCKIRQ)) d.control |= KVM_GUESTDBG_BLOCKIRQ;
        apply(fd_, KVM_SET_GUEST_DEBUG, d, "KVM_SET_GUEST_DEBUG failed");
    }

    void run(VmExit& out) override {
        VCpuBase::run(out);
        if (out.reason == ExitReason::Debug) out.breakpoint = run_->debug.arch.exception == 3;
    }

    void reflect_debug(const VmExit& e) override {
        struct kvm_guest_debug d{};
        d.control = KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_USE_SW_BP |
                    (e.breakpoint ? KVM_GUESTDBG_INJECT_BP : KVM_GUESTDBG_INJECT_DB);
        apply(fd_, KVM_SET_GUEST_DEBUG, d, "KVM_SET_GUEST_DEBUG failed");
    }

    std::vector<uint8_t> save_state() override {
        ByteWriter w;
        w.put(query<struct kvm_mp_state>(fd_, KVM_GET_MP_STATE, "KVM_GET_MP_STATE failed"));
        w.put(query<struct kvm_regs>(fd_, KVM_GET_REGS, "KVM_GET_REGS failed"));
        w.put(query<struct kvm_sregs>(fd_, KVM_GET_SREGS, "KVM_GET_SREGS failed"));
        std::vector<uint8_t> xsave(xsave_size());
        if (xioctl(fd_, xsave.size() > 4096 ? KVM_GET_XSAVE2 : KVM_GET_XSAVE, xsave.data()) < 0) die("KVM_GET_XSAVE failed");
        w.blob(xsave);
        w.put(query<struct kvm_xcrs>(fd_, KVM_GET_XCRS, "KVM_GET_XCRS failed"));
        w.put(query<struct kvm_debugregs>(fd_, KVM_GET_DEBUGREGS, "KVM_GET_DEBUGREGS failed"));
        w.put(query<struct kvm_lapic_state>(fd_, KVM_GET_LAPIC, "KVM_GET_LAPIC failed"));
        w.put(query<struct kvm_vcpu_events>(fd_, KVM_GET_VCPU_EVENTS, "KVM_GET_VCPU_EVENTS failed"));
        std::vector<struct kvm_msr_entry> found;
        for (uint32_t index : x86_.msrs()) {   // one at a time: unsupported ones just drop out
            uint64_t v = 0;
            if (get_msr(index, v)) found.push_back({index, 0, v});
        }
        w.put<uint32_t>(static_cast<uint32_t>(found.size()));
        for (const auto& m : found) w.put(m);
        return w.take();
    }

    void load_state(const std::vector<uint8_t>& blob) override {
        ByteReader r(blob);
        auto mp = r.get<struct kvm_mp_state>();
        auto regs = r.get<struct kvm_regs>();
        auto sregs = r.get<struct kvm_sregs>();
        auto xsave = r.blob();
        auto xcrs = r.get<struct kvm_xcrs>();
        auto dbg = r.get<struct kvm_debugregs>();
        auto lapic = r.get<struct kvm_lapic_state>();
        auto events = r.get<struct kvm_vcpu_events>();
        if (xsave.size() != xsave_size()) throw std::runtime_error("[BHV KVM] Snapshot is from a CPU with a different FPU layout");

        apply(fd_, KVM_SET_SREGS, sregs, "KVM_SET_SREGS failed");
        apply(fd_, KVM_SET_LAPIC, lapic, "KVM_SET_LAPIC failed");
        // After the LAPIC, because the TSC-deadline MSR arms its timer.
        uint32_t n = r.get<uint32_t>();
        for (uint32_t i = 0; i < n; ++i) {
            auto m = r.get<struct kvm_msr_entry>();
            set_msr(m.index, m.data);   // read-only MSRs refuse, which is harmless
        }
        apply(fd_, KVM_SET_XCRS, xcrs, "KVM_SET_XCRS failed");
        if (xioctl(fd_, KVM_SET_XSAVE, xsave.data()) < 0) die("KVM_SET_XSAVE failed");
        apply(fd_, KVM_SET_REGS, regs, "KVM_SET_REGS failed");
        apply(fd_, KVM_SET_DEBUGREGS, dbg, "KVM_SET_DEBUGREGS failed");
        apply(fd_, KVM_SET_VCPU_EVENTS, events, "KVM_SET_VCPU_EVENTS failed");
        apply(fd_, KVM_SET_MP_STATE, mp, "KVM_SET_MP_STATE failed");
    }

private:
    struct OneMsr { struct kvm_msrs hdr; struct kvm_msr_entry entry; };
    bool get_msr(uint32_t index, uint64_t& v) {
        OneMsr m{};
        m.hdr.nmsrs = 1;
        m.entry.index = index;
        bool ok = xioctl(fd_, KVM_GET_MSRS, &m) == 1;
        v = m.entry.data;
        return ok;
    }
    bool set_msr(uint32_t index, uint64_t v) {
        OneMsr m{};
        m.hdr.nmsrs = 1;
        m.entry.index = index;
        m.entry.data = v;
        return xioctl(fd_, KVM_SET_MSRS, &m) == 1;
    }
    size_t xsave_size() const {
        int n = vm_.check(KVM_CAP_XSAVE2);
        return n > 4096 ? static_cast<size_t>(n) : 4096;
    }
    KvmX86Vm& x86_;
};

std::unique_ptr<VCpu> KvmX86Vm::create_vcpu(uint32_t id) { return std::make_unique<KvmX86VCpu>(*this, id); }
}

std::unique_ptr<Backend> create_platform_backend(uint32_t cpus, IrqchipMode mode) {
    return std::make_unique<KvmX86Vm>(cpus, mode);
}

}
#endif
