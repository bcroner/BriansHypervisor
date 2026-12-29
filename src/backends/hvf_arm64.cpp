#include "bhv/vcpu.hpp"
#include <iostream>
#include <stdexcept>

#ifdef __APPLE__
#include <Hypervisor/Hypervisor.h>

namespace bhv {

class HvfArm64VCpu : public VCpu {
public:
    explicit HvfArm64VCpu(uint32_t id) : id_(id) {
        hv_return_t ret = hv_vcpu_create(&vcpu_, &exit_info_, nullptr);
        if (ret != HV_SUCCESS) {
            throw std::runtime_error("[BHV] hv_vcpu_create failed (check entitlements)");
        }
        hv_vcpu_set_reg(vcpu_, HV_REG_CPSR, 0x3c5);
        uint64_t mpidr = (1ULL << 31) | (id & 0xFF);
        hv_vcpu_set_sys_reg(vcpu_, HV_SYS_REG_MPIDR_EL1, mpidr);
        hv_vcpu_set_sys_reg(vcpu_, HV_SYS_REG_CPACR_EL1, 3ULL << 20);
        hv_vcpu_set_vtimer_mask(vcpu_, false);
    }

    ~HvfArm64VCpu() override {
        hv_vcpu_destroy(vcpu_);
    }

    uint32_t id() const override { return id_; }

    bool run(VmExit& out_exit) override {
        while (true) {
            uint64_t cntv_ctl = 0;
            hv_vcpu_get_sys_reg(vcpu_, HV_SYS_REG_CNTV_CTL_EL0, &cntv_ctl);
            if ((cntv_ctl & 1) && !(cntv_ctl & 2) && !(cntv_ctl & 4)) {
                hv_vcpu_set_vtimer_mask(vcpu_, false);
            }

            hv_return_t ret = hv_vcpu_run(vcpu_);
            if (ret != HV_SUCCESS) return false;

            out_exit = VmExit{};
            if (exit_info_->reason == HV_EXIT_REASON_EXCEPTION) {
                uint64_t syndrome = exit_info_->exception.syndrome;
                uint32_t ec = (syndrome >> 26) & 0x3F;

                if (ec == 0x18) {
                    bool is_read = (syndrome & 1) != 0;
                    uint32_t rt = (syndrome >> 5) & 0x1F;
                    if (is_read && rt < 31) {
                        hv_vcpu_set_reg(vcpu_, static_cast<hv_reg_t>(HV_REG_X0 + rt), 0);
                    }
                    uint64_t pc = 0;
                    hv_vcpu_get_reg(vcpu_, HV_REG_PC, &pc);
                    hv_vcpu_set_reg(vcpu_, HV_REG_PC, pc + 4);
                    continue;
                } else if (ec == 0x01) {
                    uint64_t pc = 0;
                    hv_vcpu_get_reg(vcpu_, HV_REG_PC, &pc);
                    hv_vcpu_set_reg(vcpu_, HV_REG_PC, pc + 4);
                    continue;
                } else if (ec == 0x18) {
                    // Trapped MSR/MRS system register access
                    bool is_read = (syndrome & 1) != 0;
                    uint32_t rt = (syndrome >> 5) & 0x1F;
                    if (is_read && rt < 31) {
                        hv_vcpu_set_reg(vcpu_, static_cast<hv_reg_t>(HV_REG_X0 + rt), 0);
                    }
                    uint64_t pc = 0;
                    hv_vcpu_get_reg(vcpu_, HV_REG_PC, &pc);
                    hv_vcpu_set_reg(vcpu_, HV_REG_PC, pc + 4);
                    continue;
                } else if (ec == 0x24 || ec == 0x25) {
                    bool is_write = (syndrome >> 6) & 1;
                    uint32_t srt = (syndrome >> 16) & 0x1F;
                    uint32_t sas = (syndrome >> 22) & 0x3;

                    pending_srt_ = srt;
                    out_exit.reason = is_write ? ExitReason::MmioWrite : ExitReason::MmioRead;
                    out_exit.address = exit_info_->exception.physical_address;
                    out_exit.size = 1 << sas;
                    out_exit.is_write = is_write;

                    if (is_write && srt < 31) {
                        uint64_t val = 0;
                        hv_vcpu_get_reg(vcpu_, static_cast<hv_reg_t>(HV_REG_X0 + srt), &val);
                        out_exit.data = val;
                    }
                    uint64_t pc = 0;
                    hv_vcpu_get_reg(vcpu_, HV_REG_PC, &pc);
                    hv_vcpu_set_reg(vcpu_, HV_REG_PC, pc + 4);
                    return true;
                } else if (ec == 0x16) {
                    out_exit.reason = ExitReason::Hypercall;
                    for (int i = 0; i < 4; ++i) {
                        hv_vcpu_get_reg(vcpu_, static_cast<hv_reg_t>(HV_REG_X0 + i), &out_exit.args[i]);
                    }
                    out_exit.data = out_exit.args[0];
                    return true;
                }
            } else if (exit_info_->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
                out_exit.reason = ExitReason::InterruptWindow;
                return true;
            } else if (exit_info_->reason == HV_EXIT_REASON_CANCELED) {
                continue;
            }

            std::cerr << "[BHV HVF] Exit reason=" << exit_info_->reason
                      << " syndrome=0x" << std::hex << exit_info_->exception.syndrome
                      << " far=0x" << exit_info_->exception.physical_address << std::dec << "\n";
            out_exit.reason = ExitReason::Shutdown;
            return true;
        }
    }

    void complete_mmio_read(uint64_t value) override {
        if (pending_srt_ < 31) {
            hv_vcpu_set_reg(vcpu_, static_cast<hv_reg_t>(HV_REG_X0 + pending_srt_), value);
        }
    }

    void set_gpr(uint32_t index, uint64_t value) override {
        if (index < 31) {
            hv_vcpu_set_reg(vcpu_, static_cast<hv_reg_t>(HV_REG_X0 + index), value);
        }
    }

    bool get_regs(RegState& out_regs) const override {
        hv_vcpu_get_reg(vcpu_, HV_REG_PC, &out_regs.pc);
        hv_vcpu_get_sys_reg(vcpu_, HV_SYS_REG_SP_EL1, &out_regs.sp);
        hv_vcpu_get_reg(vcpu_, HV_REG_CPSR, &out_regs.flags);
        for (int i = 0; i < 31; ++i) {
            hv_vcpu_get_reg(vcpu_, static_cast<hv_reg_t>(HV_REG_X0 + i), &out_regs.gpr[i]);
        }
        return true;
    }

    bool set_regs(const RegState& regs) override {
        hv_vcpu_set_reg(vcpu_, HV_REG_PC, regs.pc);
        if (regs.sp != 0) hv_vcpu_set_sys_reg(vcpu_, HV_SYS_REG_SP_EL1, regs.sp);
        if (regs.flags != 0) hv_vcpu_set_reg(vcpu_, HV_REG_CPSR, regs.flags);
        for (int i = 0; i < 31; ++i) {
            hv_vcpu_set_reg(vcpu_, static_cast<hv_reg_t>(HV_REG_X0 + i), regs.gpr[i]);
        }
        return true;
    }

    void inject_irq(uint32_t irq_line) override {
        (void)irq_line;
        hv_vcpu_set_pending_interrupt(vcpu_, HV_INTERRUPT_TYPE_IRQ, true);
    }

    void clear_irq() override {
        hv_vcpu_set_pending_interrupt(vcpu_, HV_INTERRUPT_TYPE_IRQ, false);
    }

private:
    uint32_t id_;
    uint32_t pending_srt_ = 31;
    hv_vcpu_t vcpu_{};
    hv_vcpu_exit_t* exit_info_ = nullptr;
};

std::unique_ptr<VCpu> create_platform_vcpu(uint32_t id) {
    return std::make_unique<HvfArm64VCpu>(id);
}

}
#endif
