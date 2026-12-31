#include "bhv/memory.hpp"
#include <stdexcept>
#include <sys/mman.h>

namespace bhv {

GuestMemory::GuestMemory(uint64_t gpa_base, size_t size) : gpa_base_(gpa_base), size_(size) {
    void* p = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) throw std::runtime_error("[BHV] Failed to allocate guest physical memory");
    host_mem_ = static_cast<uint8_t*>(p);
}

GuestMemory::~GuestMemory() {
    munmap(host_mem_, size_);
}

bool GuestMemory::load_binary(uint64_t offset, const void* data, size_t len) {
    if (offset > size_ || len > size_ - offset) return false;
    std::memcpy(host_mem_ + offset, data, len);
    return true;
}

}
