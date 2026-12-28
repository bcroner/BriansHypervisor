#include "bhv/smp.hpp"
#include <algorithm>

namespace bhv {

GicV2::GicV2(uint32_t num_cpus)
    : num_cpus_(num_cpus),
      gicc_ctlr_(num_cpus, 0),
      gicc_pmr_(num_cpus, 0xF0),
      pending_irqs_(num_cpus) {
    irq_enabled_[0] = 0x0000FFFF; // SGIs 0-15 enabled by default
}

uint64_t GicV2::read_dist(uint64_t offset) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (offset == 0x000) return gicd_ctlr_;
    if (offset == 0x004) {
        uint32_t cpu_bits = ((num_cpus_ - 1) & 0x7) << 5;
        return cpu_bits | 0x03; // 128 IRQs supported
    }
    if (offset >= 0x100 && offset < 0x180) {
        uint32_t idx = (offset - 0x100) / 4;
        if (idx < 32) return irq_enabled_[idx];
    }
    return 0;
}

void GicV2::write_dist(uint64_t offset, uint64_t value) {
    std::lock_guard<std::mutex> lock(mtx_);
    uint32_t val = static_cast<uint32_t>(value);
    if (offset == 0x000) {
        gicd_ctlr_ = val & 0x3;
    } else if (offset >= 0x100 && offset < 0x180) {
        uint32_t idx = (offset - 0x100) / 4;
        if (idx < 32) irq_enabled_[idx] |= val;
    } else if (offset >= 0x180 && offset < 0x200) {
        uint32_t idx = (offset - 0x180) / 4;
        if (idx < 32) irq_enabled_[idx] &= ~val;
    } else if (offset == 0xF00) {
        // GICD_SGIR: Software Generated Interrupt (IPI)
        uint32_t sgi_id = val & 0xF;
        uint32_t target_list = (val >> 16) & 0xFF;
        uint32_t filter = (val >> 24) & 0x3;

        for (uint32_t cpu = 0; cpu < num_cpus_; ++cpu) {
            bool send = false;
            if (filter == 0 && (target_list & (1u << cpu))) send = true;
            else if (filter == 1) send = true;
            if (send) {
                pending_irqs_[cpu].push_back(sgi_id);
            }
        }
    }
}

uint64_t GicV2::read_cpu(uint32_t cpu_id, uint64_t offset) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu_id >= num_cpus_) return 1023;

    if (offset == 0x000) return gicc_ctlr_[cpu_id];
    if (offset == 0x004) return gicc_pmr_[cpu_id];
    if (offset == 0x00C) {
        // GICC_IAR: Acknowledge highest-priority pending IRQ
        if (pending_irqs_[cpu_id].empty()) return 1023; // Spurious IRQ
        uint32_t irq = pending_irqs_[cpu_id].front();
        pending_irqs_[cpu_id].pop_front();
        return irq;
    }
    return 0;
}

void GicV2::write_cpu(uint32_t cpu_id, uint64_t offset, uint64_t value) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu_id >= num_cpus_) return;

    uint32_t val = static_cast<uint32_t>(value);
    if (offset == 0x000) gicc_ctlr_[cpu_id] = val & 0x3;
    else if (offset == 0x004) gicc_pmr_[cpu_id] = val & 0xFF;
}

void GicV2::assert_irq(uint32_t irq_id, uint32_t target_cpu) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (target_cpu >= num_cpus_) return;
    uint32_t bank = irq_id / 32;
    uint32_t bit = irq_id % 32;
    if (bank < 32 && (irq_enabled_[bank] & (1u << bit))) {
        pending_irqs_[target_cpu].push_back(irq_id);
    }
}

bool GicV2::has_pending_irq(uint32_t cpu_id) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu_id >= num_cpus_) return false;
    return !pending_irqs_[cpu_id].empty() && (gicc_ctlr_[cpu_id] & 1);
}

PsciController::PsciController(uint32_t num_cpus)
    : num_cpus_(num_cpus),
      cpu_online_(num_cpus, false),
      boot_specs_(num_cpus) {
    if (num_cpus_ > 0) {
        cpu_online_[0] = true; // BSP (CPU 0) starts online
    }
}

int64_t PsciController::handle_hvc(uint32_t caller_cpu, uint64_t func_id, uint64_t target_cpu,
                                   uint64_t entry_pc, uint64_t context_id, std::atomic<bool>& vm_running) {
    uint32_t fid = static_cast<uint32_t>(func_id);
    if (fid == PSCI_VERSION) {
        return 0x00010001; // PSCI v1.1
    }
    if (fid == SYSTEM_OFF || fid == SYSTEM_RESET) {
        vm_running.store(false);
        cv_.notify_all();
        return RET_SUCCESS;
    }
    if (fid == CPU_OFF) {
        mark_cpu_off(caller_cpu);
        return RET_SUCCESS;
    }
    if (fid == CPU_ON_32 || fid == CPU_ON_64) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (target_cpu >= num_cpus_) return RET_INVALID_PARAMS;
        if (cpu_online_[target_cpu]) return RET_ALREADY_ON;

        cpu_online_[target_cpu] = true;
        boot_specs_[target_cpu].start_requested = true;
        boot_specs_[target_cpu].entry_pc = entry_pc;
        boot_specs_[target_cpu].context_id = context_id;
        cv_.notify_all();
        return RET_SUCCESS;
    }
    return RET_NOT_SUPPORTED;
}

SecondaryBootSpec PsciController::wait_for_cpu_on(uint32_t cpu_id, std::atomic<bool>& vm_running) {
    std::unique_lock<std::mutex> lock(mtx_);
    cv_.wait(lock, [&]() {
        return !vm_running.load() || boot_specs_[cpu_id].start_requested;
    });
    SecondaryBootSpec spec = boot_specs_[cpu_id];
    boot_specs_[cpu_id].start_requested = false;
    return spec;
}

void PsciController::mark_cpu_off(uint32_t cpu_id) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu_id < num_cpus_) {
        cpu_online_[cpu_id] = false;
    }
}

}

namespace bhv {

GicSnapshot GicV2::save_state() const {
    std::lock_guard<std::mutex> lock(mtx_);
    GicSnapshot snap{};
    snap.gicd_ctlr = gicd_ctlr_;
    for (int i = 0; i < 32; ++i) snap.irq_enabled[i] = irq_enabled_[i];
    snap.gicc_ctlr = gicc_ctlr_;
    snap.gicc_pmr = gicc_pmr_;
    return snap;
}

void GicV2::load_state(const GicSnapshot& snap) {
    std::lock_guard<std::mutex> lock(mtx_);
    gicd_ctlr_ = snap.gicd_ctlr;
    for (int i = 0; i < 32; ++i) irq_enabled_[i] = snap.irq_enabled[i];
    size_t n = std::min(gicc_ctlr_.size(), snap.gicc_ctlr.size());
    for (size_t i = 0; i < n; ++i) {
        gicc_ctlr_[i] = snap.gicc_ctlr[i];
        gicc_pmr_[i] = snap.gicc_pmr[i];
    }
}

void PsciController::mark_all_online() {
    std::lock_guard<std::mutex> lock(mtx_);
    for (uint32_t i = 0; i < num_cpus_; ++i) {
        cpu_online_[i] = true;
        boot_specs_[i].start_requested = true;
    }
    cv_.notify_all();
}

}
