#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace bhv {

// Guest physical RAM. Every guest-supplied address must go through ptr() (or
// one of the helpers built on it), which rejects anything outside RAM.
class GuestMemory {
public:
    GuestMemory(uint64_t gpa_base, size_t size);
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    uint8_t* host_ptr() const { return host_mem_; }
    uint64_t gpa_base() const { return gpa_base_; }
    size_t size() const { return size_; }

    // nullptr unless [gpa, gpa + len) lies entirely inside RAM.
    uint8_t* ptr(uint64_t gpa, uint64_t len) const {
        if (gpa < gpa_base_) return nullptr;
        uint64_t off = gpa - gpa_base_;
        if (off > size_ || len > size_ - off) return nullptr;
        return host_mem_ + off;
    }
    bool read(uint64_t gpa, void* out, size_t len) const {
        const uint8_t* p = ptr(gpa, len);
        if (p) std::memcpy(out, p, len);
        return p != nullptr;
    }
    bool write(uint64_t gpa, const void* in, size_t len) const {
        uint8_t* p = ptr(gpa, len);
        if (p) std::memcpy(p, in, len);
        return p != nullptr;
    }
    template <typename T> bool read_val(uint64_t gpa, T& v) const { return read(gpa, &v, sizeof(T)); }
    template <typename T> bool write_val(uint64_t gpa, const T& v) const { return write(gpa, &v, sizeof(T)); }

    bool load_binary(uint64_t offset, const void* data, size_t len);

private:
    uint64_t gpa_base_;
    size_t size_;
    uint8_t* host_mem_ = nullptr;
};

} // namespace bhv
