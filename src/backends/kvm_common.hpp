#pragma once
#ifdef __linux__
#include "bhv/vcpu.hpp"
#include <csignal>
#include <linux/kvm.h>
#include <pthread.h>
#include <string>

namespace bhv::kvm {

inline constexpr int KICK_SIGNAL = SIGUSR2;   // interrupts KVM_RUN

[[noreturn]] void die(const std::string& what);          // throws, with errno text
int xioctl(int fd, unsigned long req, const void* arg);  // retries EINTR
int xioctl(int fd, unsigned long req, unsigned long arg = 0);

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd();
    Fd(Fd&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }
    Fd& operator=(Fd&& o) noexcept;
    operator int() const { return fd_; }

private:
    int fd_;
};

// Everything about a KVM virtual machine that does not depend on the CPU.
class VmBase : public Backend {
public:
    void map_ram(uint64_t gpa, uint64_t size, void* hva) override;
    int kvm_fd() const { return kvm_; }
    int vm_fd() const { return vm_; }
    int check(long cap) const;

protected:
    VmBase();
    void create_vm(unsigned long type);
    Fd kvm_, vm_;
};

class VCpuBase : public VCpu {
public:
    ~VCpuBase() override;
    uint32_t id() const override { return id_; }
    void run(VmExit& out) override;
    void complete_mmio_read(uint64_t value) override;
    void sync() override;
    void kick() override;

protected:
    VCpuBase(VmBase& vm, uint32_t id);
    virtual bool arch_exit(VmExit& out) { (void)out; return false; }

    VmBase& vm_;
    uint32_t id_;
    Fd fd_;
    struct kvm_run* run_ = nullptr;
    size_t run_size_ = 0;
    pthread_t thread_;
};

}
#endif
