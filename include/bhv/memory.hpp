#pragma once
#include <cstdint>
#include <cstddef>

namespace bhv {

class GuestMemory {
public:
    GuestMemory(uint64_t gpa_base, size_t size);
    ~GuestMemory();

    uint8_t* host_ptr() const { return host_mem_; }
    uint64_t gpa_base() const { return gpa_base_; }
    size_t size() const { return size_; }

    bool load_binary(uint64_t offset, const void* data, size_t len);

private:
    uint64_t gpa_base_;
    size_t size_;
    uint8_t* host_mem_ = nullptr;
};

} // namespace bhv
