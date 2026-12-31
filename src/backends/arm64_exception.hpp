#pragma once
#include <cstdint>

namespace bhv {

// EL1 state after the CPU takes a synchronous exception, computed the way the
// hardware would. Used to hand a trapped BRK back to the guest that executed it.
struct Arm64Exception {
    uint64_t pc, pstate, elr, spsr;
};

inline Arm64Exception take_el1_sync(uint64_t pc, uint64_t pstate, uint64_t vbar, uint64_t sctlr) {
    uint64_t mode = pstate & 0x1F;
    uint64_t offset = mode == 5 ? 0x200 : mode == 4 ? 0x000 : (pstate & 0x10) ? 0x600 : 0x400;
    uint64_t next = 0x3C5;                                     // EL1h, DAIF masked
    next |= pstate & (1ULL << 24);                             // DIT is kept
    next |= pstate & (1ULL << 22);                             // PAN is kept, or
    if (!(sctlr & (1ULL << 23))) next |= 1ULL << 22;           // set when SCTLR.SPAN is clear
    if (sctlr & (1ULL << 44)) next |= 1ULL << 12;              // SSBS from SCTLR.DSSBS
    return {vbar + offset, next, pc, pstate};
}

}
