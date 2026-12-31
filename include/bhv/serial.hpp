#pragma once
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace bhv {

// Little append-only / bounds-checked binary (de)serialiser used by snapshots.
class ByteWriter {
public:
    template <typename T> void put(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        raw(&v, sizeof(T));
    }
    // Kept out of line: GCC 13 reports false array-bounds errors when it inlines this.
    __attribute__((noinline)) void raw(const void* p, size_t n) {
        size_t at = buf_.size();
        buf_.resize(at + n);
        if (n) std::memcpy(buf_.data() + at, p, n);
    }
    void blob(const std::vector<uint8_t>& v) {
        put<uint64_t>(v.size());
        raw(v.data(), v.size());
    }
    std::vector<uint8_t> take() { return std::move(buf_); }

private:
    std::vector<uint8_t> buf_;
};

class ByteReader {
public:
    ByteReader(const uint8_t* p, size_t n) : p_(p), left_(n) {}
    explicit ByteReader(const std::vector<uint8_t>& v) : ByteReader(v.data(), v.size()) {}

    template <typename T> T get() {
        static_assert(std::is_trivially_copyable_v<T>);
        T v{};
        raw(&v, sizeof(T));
        return v;
    }
    void raw(void* out, size_t n) {
        if (n > left_) throw std::runtime_error("[BHV Snapshot] Truncated or corrupt snapshot data");
        if (n) std::memcpy(out, p_, n);
        p_ += n;
        left_ -= n;
    }
    std::vector<uint8_t> blob() {
        uint64_t n = get<uint64_t>();
        if (n > left_) throw std::runtime_error("[BHV Snapshot] Truncated or corrupt snapshot data");
        std::vector<uint8_t> v(p_, p_ + n);
        p_ += n;
        left_ -= n;
        return v;
    }
    size_t remaining() const { return left_; }

private:
    const uint8_t* p_;
    size_t left_;
};

}
