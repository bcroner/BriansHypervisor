#pragma once
#include "bhv/memory.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace bhv {

enum class Arch { X86_64, ARM64 };

#if defined(__x86_64__)
inline constexpr Arch kHostArch = Arch::X86_64;
#else
inline constexpr Arch kHostArch = Arch::ARM64;
#endif

enum class ExitReason {
    Halt,        // guest stopped for good
    IoPortIn,
    IoPortOut,
    MmioRead,
    MmioWrite,
    Hypercall,   // HVC/SMC handled in userspace (PSCI)
    Wfi,         // guest is idle; wait for an interrupt
    Kicked,      // interrupted from another thread, or timer line changed
    Debug,       // breakpoint or single step
    Shutdown,
    Reset,
    Error
};

struct VmExit {
    ExitReason reason = ExitReason::Error;
    uint64_t address = 0;
    uint64_t data = 0;
    uint64_t args[4] = {0};
    bool breakpoint = false;  // Debug: a breakpoint instruction rather than a completed step
    uint32_t size = 0;
    uint32_t count = 1;       // string I/O repeat count (x86 ports)
    uint8_t* io_data = nullptr;
};

// Register file as the debugger and the boot code see it.
//   ARM64: gpr = X0..X30, sp = current SP, flags = CPSR
//   x86:   gpr = RAX RBX RCX RDX RSI RDI RBP RSP R8..R15, flags = RFLAGS
struct RegState {
    uint64_t pc = 0;
    uint64_t sp = 0;
    uint64_t gpr[32] = {0};
    uint64_t flags = 0;
    uint32_t segs[6] = {0};   // x86 CS SS DS ES FS GS
};

// Just enough MMU state to walk the guest's own page tables.
struct MmuState {
    uint64_t sctlr = 0, tcr = 0, ttbr0 = 0, ttbr1 = 0;  // ARM64
    uint64_t cr0 = 0, cr3 = 0, cr4 = 0, efer = 0;       // x86
};

std::optional<uint64_t> translate_arm64(const MmuState& mmu, const GuestMemory& mem, uint64_t va);
std::optional<uint64_t> translate_x86(const MmuState& mmu, const GuestMemory& mem, uint64_t va);
std::optional<uint64_t> translate_va(const MmuState& mmu, const GuestMemory& mem, uint64_t va);

class VCpu {
public:
    virtual ~VCpu() = default;
    virtual uint32_t id() const = 0;

    // Everything except kick() must be called on the thread that created the vCPU.
    virtual void run(VmExit& out_exit) = 0;
    virtual void complete_mmio_read(uint64_t value) = 0;
    // Retire a half-finished MMIO/PIO instruction so registers are consistent.
    virtual void sync() {}
    virtual void set_gpr(uint32_t index, uint64_t value) = 0;
    virtual void get_regs(RegState& out) = 0;
    virtual void set_regs(const RegState& regs) = 0;
    virtual void get_mmu(MmuState& out) = 0;
    // Back to architectural reset state (PSCI CPU_ON after CPU_OFF).
    virtual void reset() {}
    // x86 only: flat 64-bit mode with the given page tables and GDT.
    virtual void enter_long_mode(uint64_t cr3, uint64_t gdt_base) { (void)cr3; (void)gdt_base; }

    // Userspace-irqchip hooks (unused when the backend has an in-kernel one).
    virtual void set_irq_level(bool level) { (void)level; }
    virtual bool timer_irq_level() { return false; }
    // Nanoseconds until the virtual timer fires, capped at `cap`.
    virtual uint64_t ns_until_timer(uint64_t cap) { return cap; }

    virtual void set_debug(bool enable, bool single_step) = 0;
    // The last Debug exit was the guest's own doing: deliver it as the exception it is.
    virtual void reflect_debug(const VmExit& exit) = 0;
    virtual std::vector<uint8_t> save_state() = 0;
    virtual void load_state(const std::vector<uint8_t>& blob) = 0;

    // Force run() to return soon. Safe from any thread, and sticky: if the vCPU
    // is not inside run(), the next run() returns immediately.
    virtual void kick() = 0;
};

enum class IrqchipMode { Auto, Kernel, Soft };

class Backend {
public:
    virtual ~Backend() = default;
    virtual const char* name() const = 0;
    virtual void map_ram(uint64_t gpa, uint64_t size, void* hva) = 0;
    virtual std::unique_ptr<VCpu> create_vcpu(uint32_t id) = 0;
    // Called once, after every vCPU exists and before any of them runs.
    virtual void finalize() {}
    virtual bool kernel_irqchip() const { return false; }
    virtual bool psci_in_kernel() const { return false; }
    virtual uint32_t gic_version() const { return 2; }
    virtual uint64_t mpidr(uint32_t cpu) const { return cpu; }
    virtual void set_irq(uint32_t irq, bool level) { (void)irq; (void)level; }
    virtual std::vector<uint8_t> save_state() { return {}; }
    virtual void load_state(const std::vector<uint8_t>& blob) { (void)blob; }
};

std::unique_ptr<Backend> create_platform_backend(uint32_t num_cpus, IrqchipMode irqchip);

}
