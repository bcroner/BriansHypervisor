#pragma once
// Helpers shared by the bare-metal targets. Freestanding: no libc, no heap.
#include <stddef.h>
#include <stdint.h>

extern "C" inline void* memcpy(void* d, const void* s, size_t n) {
    auto* a = static_cast<uint8_t*>(d);
    auto* b = static_cast<const uint8_t*>(s);
    while (n--) *a++ = *b++;
    return d;
}
extern "C" inline void* memset(void* d, int v, size_t n) {
    auto* a = static_cast<uint8_t*>(d);
    while (n--) *a++ = static_cast<uint8_t>(v);
    return d;
}

namespace bhv {

inline uint32_t be32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 |
           static_cast<uint32_t>(p[2]) << 8 | p[3];
}
inline void put_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

inline bool fdt_valid(const uint8_t* fdt) { return fdt && be32(fdt) == 0xD00DFEED; }

// Adds a memory reservation to a device tree, in place, so the guest keeps its
// hands off [base, base + size). May write 16 bytes past the original end.
// Returns the tree's total size, or 0 if it is not usable.
inline uint32_t fdt_add_reservation(uint8_t* fdt, uint64_t base, uint64_t size) {
    if (!fdt_valid(fdt)) return 0;
    uint32_t total = be32(fdt + 4), st = be32(fdt + 8), str = be32(fdt + 12), rsv = be32(fdt + 16);
    uint32_t end_st = st + be32(fdt + 36), end_str = str + be32(fdt + 32);
    uint32_t end = end_st > end_str ? end_st : end_str;   // boot loaders pad generously after this
    if (total < 40 || end > total || rsv < 40 || rsv >= st || rsv >= str) return 0;
    for (uint32_t i = end; i-- > rsv;) fdt[i + 16] = fdt[i];
    uint8_t* p = fdt + rsv;
    put_be32(p, static_cast<uint32_t>(base >> 32));
    put_be32(p + 4, static_cast<uint32_t>(base));
    put_be32(p + 8, static_cast<uint32_t>(size >> 32));
    put_be32(p + 12, static_cast<uint32_t>(size));
    if (total < end + 16) total = end + 16;
    put_be32(fdt + 4, total);
    put_be32(fdt + 8, st + 16);
    put_be32(fdt + 12, str + 16);
    return total;
}

}
