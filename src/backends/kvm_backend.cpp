#include "bhv/vcpu.hpp"
#include "bhv/memory.hpp"
#include <stdexcept>
#include <cstring>

#ifdef __linux__
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/kvm.h>

namespace bhv {

int g_kvm_fd = -1;
int g_vm_fd = -1;

void kvm_init_vm() {
    if (g_vm_fd >= 0) return;
    g_kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (g_kvm_fd < 0) {
        throw std::runtime_error("[BHV KVM] Failed to open /dev/kvm");
    }
    g_vm_fd = ioctl(g_kvm_fd, KVM_CREATE_VM, 0);
    if (g_vm_fd < 0) {
        throw std::runtime_error("[BHV KVM] KVM_CREATE_VM failed");
    }
}

void kvm_map_memory(uint32_t slot, uint64_t gpa, uint64_t size, void* hva) {
    kvm_init_vm();
    struct kvm_userspace_memory_region region{};
    region.slot = slot;
    region.guest_phys_addr = gpa;
    region.memory_size = size;
    region.userspace_addr = reinterpret_cast<uint64_t>(hva);
    if (ioctl(g_vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0) {
        throw std::runtime_error("[BHV KVM] KVM_SET_USER_MEMORY_REGION failed");
    }
}

class KvmVCpu : public VCpu {
public:
    explicit KvmVCpu(uint32_t id) : id_(id) {
        kvm_init_vm();
        vcpu_fd_ = ioctl(g_vm_fd, KVM_CREATE_VCPU, static_cast<unsigned long>(id));
        if (vcpu_fd_ < 0) {
            throw std::runtime_error("[BHV KVM] KVM_CREATE_VCPU failed");
        }
        int mmap_size = ioctl(g_kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
        run_ = static_cast<struct kvm_run*>(
            mmap(nullptr, mmap_size, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu_fd_, 0)
        );
        mmap_size_ = mmap_size;
    }

    ~KvmVCpu() override {
        if (run_ && run_ != MAP_FAILED) munmap(run_, mmap_size_);
        if (vcpu_fd_ >= 0) close(vcpu_fd_);
    }

    uint32_t id() const override { return id_; }

    bool run(VmExit& out_exit) override {
        if (ioctl(vcpu_fd_, KVM_RUN, 0) < 0) return false;
        out_exit = VmExit{};

        switch (run_->exit_reason) {
            case KVM_EXIT_HLT:
                out_exit.reason = ExitReason::Halt;
                return true;
            case KVM_EXIT_SHUTDOWN:
                out_exit.reason = ExitReason::Shutdown;
                return true;
            case KVM_EXIT_IO:
                out_exit.reason = (run_->io.direction == KVM_EXIT_IO_OUT)
                                      ? ExitReason::IoPortOut
                                      : ExitReason::IoPortIn;
                out_exit.address = run_->io.port;
                out_exit.size = run_->io.size;
                out_exit.is_write = (run_->io.direction == KVM_EXIT_IO_OUT);
                if (out_exit.is_write) {
                    uint8_t* ptr = reinterpret_cast<uint8_t*>(run_) + run_->io.data_offset;
                    std::memcpy(&out_exit.data, ptr, run_->io.size);
                }
                return true;
            case KVM_EXIT_MMIO:
                out_exit.reason = run_->mmio.is_write ? ExitReason::MmioWrite : ExitReason::MmioRead;
                out_exit.address = run_->mmio.phys_addr;
                out_exit.size = run_->mmio.len;
                out_exit.is_write = run_->mmio.is_write;
                if (out_exit.is_write) {
                    std::memcpy(&out_exit.data, run_->mmio.data, run_->mmio.len);
                }
                return true;
            default:
                out_exit.reason = ExitReason::Unknown;
                return true;
        }
    }

    void complete_mmio_read(uint64_t value) override {
        if (run_->exit_reason == KVM_EXIT_MMIO && !run_->mmio.is_write) {
            std::memcpy(run_->mmio.data, &value, run_->mmio.len);
        }
    }

    bool get_regs(RegState& out_regs) const override {
#if defined(__x86_64__)
        struct kvm_regs regs{};
        if (ioctl(vcpu_fd_, KVM_GET_REGS, &regs) < 0) return false;
        out_regs.pc = regs.rip;
        out_regs.sp = regs.rsp;
        out_regs.flags = regs.rflags;
        out_regs.gpr[0] = regs.rax;
        out_regs.gpr[1] = regs.rbx;
        out_regs.gpr[2] = regs.rcx;
        out_regs.gpr[3] = regs.rdx;
#endif
        return true;
    }

    bool set_regs(const RegState& regs) override {
#if defined(__x86_64__)
        struct kvm_sregs sregs{};
        ioctl(vcpu_fd_, KVM_GET_SREGS, &sregs);
        sregs.cs.base = 0;
        sregs.cs.selector = 0;
        ioctl(vcpu_fd_, KVM_SET_SREGS, &sregs);

        struct kvm_regs kregs{};
        kregs.rip = regs.pc;
        kregs.rsp = regs.sp;
        kregs.rflags = 0x2;
        kregs.rax = regs.gpr[0];
        kregs.rbx = regs.gpr[1];
        kregs.rcx = regs.gpr[2];
        kregs.rdx = regs.gpr[3];
        return ioctl(vcpu_fd_, KVM_SET_REGS, &kregs) >= 0;
#else
        return true;
#endif
    }

    void inject_irq(uint32_t irq_line) override {
        struct kvm_irq_level irq{};
        irq.irq = irq_line;
        irq.level = 1;
        ioctl(g_vm_fd, KVM_IRQ_LINE, &irq);
    }

private:
    uint32_t id_;
    int vcpu_fd_ = -1;
    struct kvm_run* run_ = nullptr;
    int mmap_size_ = 0;
};

std::unique_ptr<VCpu> create_platform_vcpu(uint32_t id) {
    return std::make_unique<KvmVCpu>(id);
}

}
#endif
