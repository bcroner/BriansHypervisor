#include "bhv/smp.hpp"
#include <algorithm>

namespace bhv {

GicV2::GicV2(uint32_t num_cpus)
    : num_cpus_(num_cpus),
      gicc_ctlr_(num_cpus, 0),
      gicc_pmr_(num_cpus, 0xFF),
      pending_irqs_(num_cpus) {
    irq_enabled_[0] = 0xFFFF0000U;
}

uint64_t GicV2::read_dist(uint64_t offset) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (offset == 0x000) return gicd_ctlr_;
    if (offset == 0x004) return 0x00000004 | ((num_cpus_ - 1) << 5);
    if (offset == 0x008) return 0x0101043B;
    if (offset >= 0x100 && offset < 0x180) {
        size_t idx = (offset - 0x100) / 4;
        return (idx < 32) ? irq_enabled_[idx] : 0;
    }
    return 0;
}

void GicV2::write_dist(uint64_t offset, uint64_t value) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (offset == 0x000) {
        gicd_ctlr_ = static_cast<uint32_t>(value);
    } else if (offset >= 0x100 && offset < 0x180) {
        size_t idx = (offset - 0x100) / 4;
        if (idx < 32) irq_enabled_[idx] |= static_cast<uint32_t>(value);
    } else if (offset >= 0x180 && offset < 0x200) {
        size_t idx = (offset - 0x180) / 4;
        if (idx < 32) irq_enabled_[idx] &= ~static_cast<uint32_t>(value);
    } else if (offset == 0xF00) {
        // GICD_SGIR: Software Generated Interrupt (IPI for Linux SMP)
        uint32_t sgi_id = static_cast<uint32_t>(value & 0x0F);
        uint32_t target_list = static_cast<uint32_t>((value >> 16) & 0xFF);
        uint32_t filter = static_cast<uint32_t>((value >> 24) & 0x03);
        for (uint32_t cpu = 0; cpu < num_cpus_; ++cpu) {
            bool match = (filter == 1) || (filter == 0 && (target_list & (1U << cpu)));
            if (match && (gicd_ctlr_ & 1) && (gicc_ctlr_[cpu] & 1)) {
                auto& q = pending_irqs_[cpu];
                if (std::find(q.begin(), q.end(), sgi_id) == q.end()) {
                    q.push_back(sgi_id);
                }
            }
        }
    }
}

uint64_t GicV2::read_cpu(uint32_t cpu_id, uint64_t offset) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu_id >= num_cpus_) return 0;
    if (offset == 0x000) return gicc_ctlr_[cpu_id];
    if (offset == 0x004) return gicc_pmr_[cpu_id];
    if (offset == 0x00C) {
        if (pending_irqs_[cpu_id].empty()) return 1023;
        uint32_t irq = pending_irqs_[cpu_id].front();
        pending_irqs_[cpu_id].pop_front();
        return irq;
    }
    return 0;
}

void GicV2::write_cpu(uint32_t cpu_id, uint64_t offset, uint64_t value) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu_id >= num_cpus_) return;
    if (offset == 0x000) gicc_ctlr_[cpu_id] = static_cast<uint32_t>(value);
    else if (offset == 0x004) gicc_pmr_[cpu_id] = static_cast<uint32_t>(value);
    (void)value;
}

void GicV2::assert_irq(uint32_t irq_id, uint32_t target_cpu) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (target_cpu >= num_cpus_) target_cpu = 0;
    if ((gicd_ctlr_ & 1) && (gicc_ctlr_[target_cpu] & 1)) {
        auto& q = pending_irqs_[target_cpu];
        if (std::find(q.begin(), q.end(), irq_id) == q.end()) {
            q.push_back(irq_id);
        }
    }
}

bool GicV2::has_pending_irq(uint32_t cpu_id) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu_id >= num_cpus_) return false;
    return !pending_irqs_[cpu_id].empty();
}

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

PsciController::PsciController(uint32_t num_cpus)
    : num_cpus_(num_cpus),
      cpu_online_(num_cpus, false),
      boot_specs_(num_cpus) {
    if (num_cpus > 0) cpu_online_[0] = true;
}

int64_t PsciController::handle_hvc(uint32_t caller_cpu, uint64_t func_id, uint64_t target_cpu,
                                   uint64_t entry_pc, uint64_t context_id, std::atomic<bool>& vm_running) {
    uint32_t fid = static_cast<uint32_t>(func_id);
    switch (fid) {
        case PSCI_VERSION:
            return 0x00010001;
        case CPU_ON_32:
        case CPU_ON_64: {
            std::lock_guard<std::mutex> lock(mtx_);
            uint32_t target = static_cast<uint32_t>(target_cpu & 0xFF);
            if (target >= num_cpus_) return RET_INVALID_PARAMS;
            if (cpu_online_[target]) return RET_ALREADY_ON;
            cpu_online_[target] = true;
            boot_specs_[target] = {true, entry_pc, context_id};
            cv_.notify_all();
            return RET_SUCCESS;
        }
        case CPU_OFF: {
            mark_cpu_off(caller_cpu);
            return RET_SUCCESS;
        }
        case SYSTEM_OFF:
        case SYSTEM_RESET: {
            vm_running.store(false);
            cv_.notify_all();
            return RET_SUCCESS;
        }
        default:
            return RET_NOT_SUPPORTED;
    }
}

SecondaryBootSpec PsciController::wait_for_cpu_on(uint32_t cpu_id, std::atomic<bool>& vm_running) {
    std::unique_lock<std::mutex> lock(mtx_);
    cv_.wait(lock, [&]() {
        return !vm_running.load() || (cpu_id < num_cpus_ && boot_specs_[cpu_id].start_requested);
    });
    if (!vm_running.load() || cpu_id >= num_cpus_) return {};
    return boot_specs_[cpu_id];
}

void PsciController::mark_cpu_off(uint32_t cpu_id) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu_id < num_cpus_) {
        cpu_online_[cpu_id] = false;
        boot_specs_[cpu_id].start_requested = false;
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
