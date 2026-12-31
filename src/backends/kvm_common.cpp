#ifdef __linux__
#include "kvm_common.hpp"
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <stdexcept>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace bhv::kvm {

void die(const std::string& what) {
    throw std::runtime_error("[BHV KVM] " + what + ": " + std::strerror(errno));
}

int xioctl(int fd, unsigned long req, unsigned long arg) {
    int r;
    do r = ::ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
    return r;
}
int xioctl(int fd, unsigned long req, const void* arg) {
    return xioctl(fd, req, reinterpret_cast<unsigned long>(arg));
}

Fd::~Fd() { if (fd_ >= 0) ::close(fd_); }
Fd& Fd::operator=(Fd&& o) noexcept {
    std::swap(fd_, o.fd_);
    return *this;
}

VmBase::VmBase() {
    kvm_ = Fd(::open("/dev/kvm", O_RDWR | O_CLOEXEC));
    if (kvm_ < 0) die("Cannot open /dev/kvm (is virtualization enabled, and are you in the kvm group?)");
    if (xioctl(kvm_, KVM_GET_API_VERSION) != KVM_API_VERSION) throw std::runtime_error("[BHV KVM] Unsupported KVM API version");
    if (check(KVM_CAP_IMMEDIATE_EXIT) <= 0) throw std::runtime_error("[BHV KVM] Host kernel is too old (needs Linux 4.12)");
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction sa{};
        sa.sa_handler = [](int) {};   // only there to interrupt KVM_RUN
        sigaction(KICK_SIGNAL, &sa, nullptr);
    });
}

int VmBase::check(long cap) const {
    return xioctl(vm_ >= 0 ? static_cast<int>(vm_) : static_cast<int>(kvm_), KVM_CHECK_EXTENSION, static_cast<unsigned long>(cap));
}

void VmBase::create_vm(unsigned long type) {
    vm_ = Fd(xioctl(kvm_, KVM_CREATE_VM, type));
    if (vm_ < 0) die("KVM_CREATE_VM failed");
}

void VmBase::map_ram(uint64_t gpa, uint64_t size, void* hva) {
    struct kvm_userspace_memory_region r{};
    r.guest_phys_addr = gpa;
    r.memory_size = size;
    r.userspace_addr = reinterpret_cast<uint64_t>(hva);
    if (xioctl(vm_, KVM_SET_USER_MEMORY_REGION, &r) < 0) die("KVM_SET_USER_MEMORY_REGION failed");
}

VCpuBase::VCpuBase(VmBase& vm, uint32_t id) : vm_(vm), id_(id), thread_(pthread_self()) {
    fd_ = Fd(xioctl(vm.vm_fd(), KVM_CREATE_VCPU, static_cast<unsigned long>(id)));
    if (fd_ < 0) die("KVM_CREATE_VCPU failed");
    int size = xioctl(vm.kvm_fd(), KVM_GET_VCPU_MMAP_SIZE);
    if (size < 0) die("KVM_GET_VCPU_MMAP_SIZE failed");
    run_size_ = static_cast<size_t>(size);
    void* p = mmap(nullptr, run_size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
    if (p == MAP_FAILED) die("Cannot map kvm_run");
    run_ = static_cast<struct kvm_run*>(p);
}

VCpuBase::~VCpuBase() {
    if (run_) munmap(run_, run_size_);
}

void VCpuBase::kick() {
    // immediate_exit covers the window before KVM_RUN, the signal the time inside it.
    __atomic_store_n(&run_->immediate_exit, 1, __ATOMIC_SEQ_CST);
    pthread_kill(thread_, KICK_SIGNAL);
}

void VCpuBase::sync() {
    __atomic_store_n(&run_->immediate_exit, 1, __ATOMIC_SEQ_CST);
    ::ioctl(fd_, KVM_RUN, 0);   // finishes pending I/O, then returns EINTR
    __atomic_store_n(&run_->immediate_exit, 0, __ATOMIC_SEQ_CST);
}

void VCpuBase::run(VmExit& out) {
    out = VmExit{};
    int r = ::ioctl(fd_, KVM_RUN, 0);
    int err = errno;
    __atomic_store_n(&run_->immediate_exit, 0, __ATOMIC_SEQ_CST);
    if (r < 0) {
        if (err == ENOSYS)   // ARM64: the hardware gave no syndrome for this MMIO access
            throw std::runtime_error("[BHV KVM] The guest accessed a device with an instruction that cannot be "
                                     "emulated (load/store pair, SIMD or writeback form)");
        out.reason = (err == EINTR || err == EAGAIN) ? ExitReason::Kicked : ExitReason::Error;
        out.data = static_cast<uint64_t>(err);
        return;
    }
    switch (run_->exit_reason) {
        case KVM_EXIT_MMIO:
            out.reason = run_->mmio.is_write ? ExitReason::MmioWrite : ExitReason::MmioRead;
            out.address = run_->mmio.phys_addr;
            out.size = run_->mmio.len;
            if (run_->mmio.is_write) std::memcpy(&out.data, run_->mmio.data, sizeof(out.data));
            return;
        case KVM_EXIT_IO:
            out.reason = run_->io.direction == KVM_EXIT_IO_OUT ? ExitReason::IoPortOut : ExitReason::IoPortIn;
            out.address = run_->io.port;
            out.size = run_->io.size;
            out.count = run_->io.count;
            out.io_data = reinterpret_cast<uint8_t*>(run_) + run_->io.data_offset;
            return;
        case KVM_EXIT_DEBUG: out.reason = ExitReason::Debug; return;
        case KVM_EXIT_HLT: out.reason = ExitReason::Halt; return;
        case KVM_EXIT_SHUTDOWN: out.reason = ExitReason::Reset; return;   // x86 triple fault
        case KVM_EXIT_INTR: out.reason = ExitReason::Kicked; return;
        case KVM_EXIT_SYSTEM_EVENT:
            out.reason = run_->system_event.type == KVM_SYSTEM_EVENT_SHUTDOWN ? ExitReason::Shutdown : ExitReason::Reset;
            return;
        default:
            if (arch_exit(out)) return;
            out.reason = ExitReason::Error;
            out.data = run_->exit_reason;
            return;
    }
}

void VCpuBase::complete_mmio_read(uint64_t value) {
    std::memcpy(run_->mmio.data, &value, sizeof(run_->mmio.data));
}

}
#endif
