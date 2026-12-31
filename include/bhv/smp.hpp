#pragma once
#include "bhv/bus.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace bhv {

// Software GICv2 (distributor + CPU interfaces), used when the backend has no
// in-kernel interrupt controller. Supports 16 SGIs, 16 PPIs and 128 SPIs with
// priorities, active state, level/edge configuration and EOImode.
class GicV2 {
public:
    static constexpr uint64_t GICD_BASE = 0x08000000;
    static constexpr uint64_t GICD_SIZE = 0x10000;
    static constexpr uint64_t GICC_BASE = 0x08010000;
    static constexpr uint64_t GICC_SIZE = 0x10000;
    static constexpr uint32_t MAX_CPUS = 8;
    static constexpr uint32_t NUM_IRQS = 160;
    static constexpr uint32_t VTIMER_PPI = 27;
    static constexpr uint32_t SPURIOUS = 1023;

    explicit GicV2(uint32_t num_cpus);

    // Called (without the GIC lock held) when a CPU's IRQ output goes high.
    void set_kick(std::function<void(uint32_t)> kick) { kick_ = std::move(kick); }

    uint64_t read_dist(uint32_t cpu, uint64_t offset, uint32_t size);
    void write_dist(uint32_t cpu, uint64_t offset, uint64_t value, uint32_t size);
    uint64_t read_cpu(uint32_t cpu, uint64_t offset);
    void write_cpu(uint32_t cpu, uint64_t offset, uint64_t value);

    void set_spi(uint32_t spi, bool level) { set_line(0, 32 + spi, level); }
    void set_ppi(uint32_t cpu, uint32_t irq, bool level) { set_line(cpu, irq, level); }
    bool irq_output(uint32_t cpu);

    void save(ByteWriter& w) const;
    void load(ByteReader& r);

private:
    struct Irq {
        uint8_t enabled = 0, latched = 0, line = 0, active = 0, edge = 0;
        uint8_t priority = 0, targets = 0;
        uint8_t sgi_src = 0;   // SGIs: bitmap of CPUs with a pending request
    };
    struct CpuIf {
        uint32_t ctlr = 0, pmr = 0, bpr = 0;
        uint32_t depth = 0;
        std::array<uint16_t, 64> act_irq{};
        std::array<uint8_t, 64> act_prio{};
    };

    Irq& irq(uint32_t cpu, uint32_t n) { return n < 32 ? banked_[cpu][n] : shared_[n - 32]; }
    const Irq& irq(uint32_t cpu, uint32_t n) const { return n < 32 ? banked_[cpu][n] : shared_[n - 32]; }
    static bool pending(const Irq& i) { return i.latched || i.sgi_src || (!i.edge && i.line); }
    uint8_t running_priority(uint32_t cpu) const;
    uint32_t best_pending(uint32_t cpu) const;
    uint32_t refresh();              // recompute outputs; returns CPUs that went high
    void fire(uint32_t mask);
    void set_line(uint32_t cpu, uint32_t n, bool level);
    uint8_t read_byte(uint32_t cpu, uint32_t off) const;
    void write_byte(uint32_t cpu, uint32_t off, uint8_t v);

    uint32_t num_cpus_;
    mutable std::mutex mtx_;
    uint32_t ctlr_ = 0;
    std::vector<std::array<Irq, 32>> banked_;
    std::array<Irq, NUM_IRQS - 32> shared_{};
    std::vector<CpuIf> cpu_;
    uint32_t outputs_ = 0;
    std::function<void(uint32_t)> kick_;
};

struct SecondaryBootSpec {
    uint64_t entry_pc = 0;
    uint64_t context_id = 0;
};

// PSCI v1.1 for backends whose kernel does not implement it (HVF).
class PsciController {
public:
    static constexpr uint32_t PSCI_VERSION       = 0x84000000;
    static constexpr uint32_t CPU_SUSPEND_32     = 0x84000001;
    static constexpr uint32_t CPU_OFF            = 0x84000002;
    static constexpr uint32_t CPU_ON_32          = 0x84000003;
    static constexpr uint32_t AFFINITY_INFO_32   = 0x84000004;
    static constexpr uint32_t MIGRATE_INFO_TYPE  = 0x84000006;
    static constexpr uint32_t SYSTEM_OFF         = 0x84000008;
    static constexpr uint32_t SYSTEM_RESET       = 0x84000009;
    static constexpr uint32_t PSCI_FEATURES      = 0x8400000A;
    static constexpr uint32_t CPU_SUSPEND_64     = 0xC4000001;
    static constexpr uint32_t CPU_ON_64          = 0xC4000003;
    static constexpr uint32_t AFFINITY_INFO_64   = 0xC4000004;

    static constexpr int64_t RET_SUCCESS        = 0;
    static constexpr int64_t RET_NOT_SUPPORTED  = -1;
    static constexpr int64_t RET_INVALID_PARAMS = -2;
    static constexpr int64_t RET_ALREADY_ON     = -4;
    static constexpr int64_t RET_ON_PENDING     = -5;

    enum class Action { None, CpuOff, Suspend, SystemOff, SystemReset };
    struct Result {
        int64_t ret = RET_NOT_SUPPORTED;
        Action action = Action::None;
        int32_t cpu_on = -1;         // vCPU that should be started, or -1
    };

    explicit PsciController(uint32_t num_cpus);
    Result handle(uint32_t caller_cpu, uint64_t func, uint64_t a1, uint64_t a2, uint64_t a3);
    // Consumes a pending CPU_ON for this CPU, if there is one.
    bool take_boot(uint32_t cpu, SecondaryBootSpec& out);
    bool online(uint32_t cpu) const;
    void set_online(uint32_t cpu, bool on);

private:
    enum class State : uint8_t { Off, Pending, On };
    uint32_t num_cpus_;
    mutable std::mutex mtx_;
    std::vector<State> state_;
    std::vector<SecondaryBootSpec> boot_;
};

}
