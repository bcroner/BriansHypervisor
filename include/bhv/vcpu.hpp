#pragma once
#include <cstdint>
#include <memory>
#include <string>

namespace bhv {

enum class Arch {
    X86_64,
    ARM64,
    RISCV64
};

enum class ExitReason {
    Halt,
    IoPortIn,
    IoPortOut,
    MmioRead,
    MmioWrite,
    Hypercall,
    InterruptWindow,
    Shutdown,
    Unknown
};

struct VmExit {
    ExitReason reason = ExitReason::Unknown;
    uint64_t address = 0;
    uint64_t data = 0;
    uint64_t args[4] = {0};
    uint8_t size = 0;
    bool is_write = false;
};

struct RegState {
    uint64_t pc = 0;
    uint64_t sp = 0;
    uint64_t gpr[32] = {0};
    uint64_t flags = 0;
};

class VCpu {
public:
    virtual ~VCpu() = default;
    virtual uint32_t id() const = 0;
    virtual bool run(VmExit& out_exit) = 0;
    virtual void complete_mmio_read(uint64_t value) = 0;
    virtual void set_gpr(uint32_t index, uint64_t value) = 0;
    virtual bool get_regs(RegState& out_regs) const = 0;
    virtual bool set_regs(const RegState& regs) = 0;
    virtual void inject_irq(uint32_t irq_line) = 0;
    virtual void clear_irq() = 0;
};

std::unique_ptr<VCpu> create_platform_vcpu(uint32_t id);

}
