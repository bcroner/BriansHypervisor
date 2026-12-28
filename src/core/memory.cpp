#include "bhv/memory.hpp"
#include <sys/mman.h>
#include <cstring>
#include <stdexcept>

#ifdef __APPLE__
#include <Hypervisor/Hypervisor.h>
#elif defined(__linux__)
namespace bhv {
void kvm_map_memory(uint32_t slot, uint64_t gpa, uint64_t size, void* hva);
}
#endif

namespace bhv {

GuestMemory::GuestMemory(uint64_t gpa_base, size_t size)
    : gpa_base_(gpa_base), size_(size) {
    host_mem_ = static_cast<uint8_t*>(
        mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
    );
    if (host_mem_ == MAP_FAILED) {
        throw std::runtime_error("[BHV] Failed to allocate guest physical memory");
    }

#ifdef __APPLE__
    hv_return_t ret = hv_vm_map(host_mem_, gpa_base_, size_, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC);
    if (ret != HV_SUCCESS) {
        munmap(host_mem_, size_);
        throw std::runtime_error("[BHV] hv_vm_map failed");
    }
#elif defined(__linux__)
    kvm_map_memory(0, gpa_base_, size_, host_mem_);
#endif
}

GuestMemory::~GuestMemory() {
    if (host_mem_ && host_mem_ != MAP_FAILED) {
#ifdef __APPLE__
        hv_vm_unmap(gpa_base_, size_);
#endif
        munmap(host_mem_, size_);
    }
}

bool GuestMemory::load_binary(uint64_t offset, const void* data, size_t len) {
    if (offset + len > size_) return false;
    std::memcpy(host_mem_ + offset, data, len);
    return true;
}

}
