#pragma once
#include <cstdint>
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <atomic>

namespace bhv {

struct GicSnapshot {
    uint32_t gicd_ctlr = 0;
    uint32_t irq_enabled[32] = {0};
    std::vector<uint32_t> gicc_ctlr;
    std::vector<uint32_t> gicc_pmr;
};

class GicV2 {
public:
    static constexpr uint64_t GICD_BASE = 0x08000000;
    static constexpr uint64_t GICD_SIZE = 0x10000;
    static constexpr uint64_t GICC_BASE = 0x08010000;
    static constexpr uint64_t GICC_SIZE = 0x10000;

    explicit GicV2(uint32_t num_cpus);

    uint64_t read_dist(uint64_t offset);
    void write_dist(uint64_t offset, uint64_t value);

    uint64_t read_cpu(uint32_t cpu_id, uint64_t offset);
    void write_cpu(uint32_t cpu_id, uint64_t offset, uint64_t value);

    void assert_irq(uint32_t irq_id, uint32_t target_cpu = 0);
    bool has_pending_irq(uint32_t cpu_id);

    GicSnapshot save_state() const;
    void load_state(const GicSnapshot& snap);

private:
    uint32_t num_cpus_;
    mutable std::mutex mtx_;
    uint32_t gicd_ctlr_ = 0;
    uint32_t irq_enabled_[32] = {0};
    std::vector<uint32_t> gicc_ctlr_;
    std::vector<uint32_t> gicc_pmr_;
    std::vector<std::deque<uint32_t>> pending_irqs_;
};

struct SecondaryBootSpec {
    bool start_requested = false;
    uint64_t entry_pc = 0;
    uint64_t context_id = 0;
};

class PsciController {
public:
    static constexpr uint32_t PSCI_VERSION      = 0x84000000;
    static constexpr uint32_t CPU_OFF           = 0x84000002;
    static constexpr uint32_t CPU_ON_32         = 0x84000003;
    static constexpr uint32_t SYSTEM_OFF        = 0x84000008;
    static constexpr uint32_t SYSTEM_RESET      = 0x84000009;
    static constexpr uint32_t CPU_ON_64         = 0xC4000003;

    static constexpr int64_t RET_SUCCESS        = 0;
    static constexpr int64_t RET_NOT_SUPPORTED  = -1;
    static constexpr int64_t RET_INVALID_PARAMS = -2;
    static constexpr int64_t RET_ALREADY_ON     = -4;

    explicit PsciController(uint32_t num_cpus);

    int64_t handle_hvc(uint32_t caller_cpu, uint64_t func_id, uint64_t target_cpu,
                       uint64_t entry_pc, uint64_t context_id, std::atomic<bool>& vm_running);

    SecondaryBootSpec wait_for_cpu_on(uint32_t cpu_id, std::atomic<bool>& vm_running);
    void mark_cpu_off(uint32_t cpu_id);
    void mark_all_online();

private:
    uint32_t num_cpus_;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<bool> cpu_online_;
    std::vector<SecondaryBootSpec> boot_specs_;
};

}
