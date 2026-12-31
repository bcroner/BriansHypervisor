#include "bhv/smp.hpp"
#include "bhv/serial.hpp"
#include <algorithm>
#include <stdexcept>

namespace bhv {

// ---------------------------------------------------------------- GICv2

GicV2::GicV2(uint32_t num_cpus) : num_cpus_(num_cpus), banked_(num_cpus), cpu_(num_cpus) {
    if (num_cpus == 0 || num_cpus > MAX_CPUS)
        throw std::runtime_error("[BHV GIC] The software GICv2 supports 1 to 8 vCPUs");
    for (auto& bank : banked_)
        for (uint32_t i = 0; i < 16; ++i) bank[i].enabled = bank[i].edge = 1;   // SGIs
}

uint8_t GicV2::running_priority(uint32_t cpu) const {
    const CpuIf& c = cpu_[cpu];
    uint8_t p = 0xFF;
    for (uint32_t i = 0; i < c.depth; ++i) p = std::min(p, c.act_prio[i]);
    return p;
}

uint32_t GicV2::best_pending(uint32_t cpu) const {
    const CpuIf& c = cpu_[cpu];
    if (!(ctlr_ & 1) || !(c.ctlr & 1)) return SPURIOUS;
    uint32_t best = SPURIOUS;
    uint32_t best_prio = 0x100;
    for (uint32_t n = 0; n < NUM_IRQS; ++n) {
        const Irq& i = irq(cpu, n);
        if (!i.enabled || i.active || !pending(i)) continue;
        if (n >= 32 && !(i.targets & (1u << cpu))) continue;
        if (i.priority < best_prio) {
            best_prio = i.priority;
            best = n;
        }
    }
    if (best == SPURIOUS || best_prio >= c.pmr) return SPURIOUS;
    uint8_t running = running_priority(cpu);
    if (running != 0xFF) {
        uint32_t mask = ~((2u << (c.bpr & 7)) - 1) & 0xFF;   // group priority bits
        if ((best_prio & mask) >= (running & mask)) return SPURIOUS;
    }
    return best;
}

uint32_t GicV2::refresh() {
    uint32_t now = 0;
    for (uint32_t c = 0; c < num_cpus_; ++c)
        if (best_pending(c) != SPURIOUS) now |= 1u << c;
    uint32_t rose = now & ~outputs_;
    outputs_ = now;
    return rose;
}

void GicV2::fire(uint32_t mask) {
    if (!kick_) return;
    for (uint32_t c = 0; c < num_cpus_; ++c)
        if (mask & (1u << c)) kick_(c);
}

void GicV2::set_line(uint32_t cpu, uint32_t n, bool level) {
    uint32_t rose;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (n >= NUM_IRQS || cpu >= num_cpus_) return;
        Irq& i = irq(cpu, n);
        if (i.line == static_cast<uint8_t>(level)) return;
        if (level && i.edge) i.latched = 1;
        i.line = level;
        rose = refresh();
    }
    // PPIs are only ever driven by their own vCPU thread, which is already awake.
    fire(n < 32 ? rose & ~(1u << cpu) : rose);
}

bool GicV2::irq_output(uint32_t cpu) {
    std::lock_guard<std::mutex> lock(mtx_);
    return (outputs_ >> cpu) & 1;
}

uint8_t GicV2::read_byte(uint32_t cpu, uint32_t off) const {
    auto bits = [&](uint32_t base, auto pred) {
        uint32_t first = (off - base) * 8;
        uint8_t v = 0;
        for (uint32_t b = 0; b < 8 && first + b < NUM_IRQS; ++b)
            if (pred(irq(cpu, first + b))) v |= 1u << b;
        return v;
    };
    if (off < 0x004) return static_cast<uint8_t>(ctlr_ >> (8 * off));
    if (off < 0x008) {
        uint32_t typer = (NUM_IRQS / 32 - 1) | ((num_cpus_ - 1) << 5);
        return static_cast<uint8_t>(typer >> (8 * (off - 4)));
    }
    if (off < 0x00C) return static_cast<uint8_t>(0x0200043BU >> (8 * (off - 8)));
    if (off >= 0x100 && off < 0x180) return bits(0x100, [](const Irq& i) { return i.enabled != 0; });
    if (off >= 0x180 && off < 0x200) return bits(0x180, [](const Irq& i) { return i.enabled != 0; });
    if (off >= 0x200 && off < 0x280) return bits(0x200, [](const Irq& i) { return pending(i); });
    if (off >= 0x280 && off < 0x300) return bits(0x280, [](const Irq& i) { return pending(i); });
    if (off >= 0x300 && off < 0x380) return bits(0x300, [](const Irq& i) { return i.active != 0; });
    if (off >= 0x380 && off < 0x400) return bits(0x380, [](const Irq& i) { return i.active != 0; });
    if (off >= 0x400 && off < 0x400 + NUM_IRQS) return irq(cpu, off - 0x400).priority;
    if (off >= 0x800 && off < 0x820) return num_cpus_ > 1 ? 1u << cpu : 0;
    if (off >= 0x820 && off < 0x800 + NUM_IRQS) return irq(cpu, off - 0x800).targets;
    if (off >= 0xC00 && off < 0xC00 + NUM_IRQS / 4) {
        uint32_t first = (off - 0xC00) * 4;
        uint8_t v = 0;
        for (uint32_t b = 0; b < 4; ++b)
            if (irq(cpu, first + b).edge) v |= 2u << (2 * b);
        return v;
    }
    if (off >= 0xF10 && off < 0xF30) return irq(cpu, (off & 0xF)).sgi_src;
    if (off == 0xFE8) return 0x2B;   // ICPIDR2: GICv2
    return 0;
}

void GicV2::write_byte(uint32_t cpu, uint32_t off, uint8_t v) {
    auto each = [&](uint32_t base, uint32_t from, auto fn) {
        uint32_t first = (off - base) * 8;
        for (uint32_t b = 0; b < 8; ++b)
            if ((v & (1u << b)) && first + b >= from && first + b < NUM_IRQS) fn(irq(cpu, first + b));
    };
    if (off == 0x000) ctlr_ = v & 3;
    else if (off >= 0x100 && off < 0x180) each(0x100, 16, [](Irq& i) { i.enabled = 1; });
    else if (off >= 0x180 && off < 0x200) each(0x180, 16, [](Irq& i) { i.enabled = 0; });
    else if (off >= 0x200 && off < 0x280) each(0x200, 16, [](Irq& i) { i.latched = 1; });
    else if (off >= 0x280 && off < 0x300) each(0x280, 16, [](Irq& i) { i.latched = 0; });
    else if (off >= 0x300 && off < 0x380) each(0x300, 0, [](Irq& i) { i.active = 1; });
    else if (off >= 0x380 && off < 0x400) each(0x380, 0, [](Irq& i) { i.active = 0; });
    else if (off >= 0x400 && off < 0x400 + NUM_IRQS) irq(cpu, off - 0x400).priority = v;
    else if (off >= 0x820 && off < 0x800 + NUM_IRQS)
        irq(cpu, off - 0x800).targets = v & ((1u << num_cpus_) - 1);
    else if (off >= 0xC04 && off < 0xC00 + NUM_IRQS / 4) {
        uint32_t first = (off - 0xC00) * 4;
        for (uint32_t b = 0; b < 4; ++b) irq(cpu, first + b).edge = (v >> (2 * b + 1)) & 1;
    }
    else if (off >= 0xF10 && off < 0xF20) irq(cpu, off - 0xF10).sgi_src &= ~v;
    else if (off >= 0xF20 && off < 0xF30) irq(cpu, off - 0xF20).sgi_src |= v;
}

uint64_t GicV2::read_dist(uint32_t cpu, uint64_t offset, uint32_t size) {
    std::lock_guard<std::mutex> lock(mtx_);
    uint64_t v = 0;
    if (cpu >= num_cpus_) return 0;
    for (uint32_t i = 0; i < size && i < 8 && offset + i < 0x1000; ++i)
        v |= static_cast<uint64_t>(read_byte(cpu, static_cast<uint32_t>(offset + i))) << (8 * i);
    return v;
}

void GicV2::write_dist(uint32_t cpu, uint64_t offset, uint64_t value, uint32_t size) {
    uint32_t rose;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (cpu >= num_cpus_) return;
        if (offset == 0xF00) {   // GICD_SGIR
            uint32_t id = value & 0xF;
            uint32_t targets = (value >> 16) & 0xFF;
            uint32_t filter = (value >> 24) & 3;
            if (filter == 1) targets = ~(1u << cpu);
            else if (filter == 2) targets = 1u << cpu;
            for (uint32_t c = 0; c < num_cpus_; ++c)
                if (targets & (1u << c)) irq(c, id).sgi_src |= 1u << cpu;
        } else {
            for (uint32_t i = 0; i < size && i < 8 && offset + i < 0x1000; ++i)
                write_byte(cpu, static_cast<uint32_t>(offset + i), static_cast<uint8_t>(value >> (8 * i)));
        }
        rose = refresh();
    }
    fire(rose);
}

uint64_t GicV2::read_cpu(uint32_t cpu, uint64_t offset) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu >= num_cpus_) return 0;
    CpuIf& c = cpu_[cpu];
    switch (offset) {
        case 0x00: return c.ctlr;
        case 0x04: return c.pmr;
        case 0x08: return c.bpr;
        case 0x0C: {   // GICC_IAR
            uint32_t n = best_pending(cpu);
            if (n == SPURIOUS || c.depth == c.act_irq.size()) return SPURIOUS;
            Irq& i = irq(cpu, n);
            uint32_t src = 0;
            if (n < 16) {
                src = static_cast<uint32_t>(__builtin_ctz(i.sgi_src));
                i.sgi_src &= i.sgi_src - 1;
            }
            i.latched = 0;
            i.active = 1;
            c.act_irq[c.depth] = static_cast<uint16_t>(n);
            c.act_prio[c.depth++] = i.priority;
            refresh();   // can only lower outputs
            return n | (src << 10);
        }
        case 0x14: return running_priority(cpu);
        case 0x18: return best_pending(cpu);
        case 0xFC: return 0x0202143B;   // GICC_IIDR
        default: return 0;
    }
}

void GicV2::write_cpu(uint32_t cpu, uint64_t offset, uint64_t value) {
    uint32_t rose;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (cpu >= num_cpus_) return;
        CpuIf& c = cpu_[cpu];
        uint32_t id = value & 0x3FF;
        switch (offset) {
            case 0x00: c.ctlr = static_cast<uint32_t>(value); break;
            case 0x04: c.pmr = value & 0xFF; break;
            case 0x08: c.bpr = value & 7; break;
            case 0x10: {   // GICC_EOIR
                if (id >= NUM_IRQS) break;
                for (uint32_t i = c.depth; i-- > 0;) {
                    if (c.act_irq[i] != id) continue;
                    for (uint32_t j = i + 1; j < c.depth; ++j) {
                        c.act_irq[j - 1] = c.act_irq[j];
                        c.act_prio[j - 1] = c.act_prio[j];
                    }
                    --c.depth;
                    break;
                }
                if (!(c.ctlr & (1u << 9))) irq(cpu, id).active = 0;   // EOImode 0
                break;
            }
            case 0x1000:   // GICC_DIR
                if (id < NUM_IRQS) irq(cpu, id).active = 0;
                break;
            default: break;
        }
        rose = refresh();
    }
    // The writer is in userspace right now and re-samples its own output before
    // it runs again, so only other CPUs need waking.
    fire(rose & ~(1u << cpu));
}

void GicV2::save(ByteWriter& w) const {
    std::lock_guard<std::mutex> lock(mtx_);
    w.put(num_cpus_);
    w.put(ctlr_);
    for (const auto& b : banked_) w.put(b);
    w.put(shared_);
    for (const auto& c : cpu_) w.put(c);
}

void GicV2::load(ByteReader& r) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (r.get<uint32_t>() != num_cpus_) throw std::runtime_error("[BHV GIC] Snapshot vCPU count mismatch");
    ctlr_ = r.get<uint32_t>();
    for (auto& b : banked_) b = r.get<std::array<Irq, 32>>();
    shared_ = r.get<decltype(shared_)>();
    for (auto& c : cpu_) {
        c = r.get<CpuIf>();
        if (c.depth > c.act_irq.size()) throw std::runtime_error("[BHV GIC] Corrupt snapshot");
    }
    outputs_ = 0;
    refresh();
}

// ---------------------------------------------------------------- PSCI

PsciController::PsciController(uint32_t num_cpus)
    : num_cpus_(num_cpus), state_(num_cpus, State::Off), boot_(num_cpus) {
    if (num_cpus) state_[0] = State::On;
}

PsciController::Result PsciController::handle(uint32_t caller, uint64_t func, uint64_t a1,
                                              uint64_t a2, uint64_t a3) {
    std::lock_guard<std::mutex> lock(mtx_);
    Result r;
    switch (static_cast<uint32_t>(func)) {
        case PSCI_VERSION: r.ret = 0x00010001; break;
        case PSCI_FEATURES:
            switch (static_cast<uint32_t>(a1)) {
                case PSCI_VERSION: case CPU_SUSPEND_32: case CPU_SUSPEND_64: case CPU_OFF:
                case CPU_ON_32: case CPU_ON_64: case AFFINITY_INFO_32: case AFFINITY_INFO_64:
                case MIGRATE_INFO_TYPE: case SYSTEM_OFF: case SYSTEM_RESET: case PSCI_FEATURES:
                    r.ret = RET_SUCCESS; break;
                default: break;
            }
            break;
        case MIGRATE_INFO_TYPE: r.ret = 2; break;   // no trusted OS
        case CPU_SUSPEND_32:
        case CPU_SUSPEND_64:                        // treated as standby (WFI)
            r.ret = RET_SUCCESS;
            r.action = Action::Suspend;
            break;
        case CPU_ON_32:
        case CPU_ON_64: {
            uint64_t cpu = a1 & 0xFF00FFFFFFULL;
            if (cpu >= num_cpus_) { r.ret = RET_INVALID_PARAMS; break; }
            if (state_[cpu] == State::On) { r.ret = RET_ALREADY_ON; break; }
            if (state_[cpu] == State::Pending) { r.ret = RET_ON_PENDING; break; }
            state_[cpu] = State::Pending;
            boot_[cpu] = {a2, a3};
            r.ret = RET_SUCCESS;
            r.cpu_on = static_cast<int32_t>(cpu);
            break;
        }
        case AFFINITY_INFO_32:
        case AFFINITY_INFO_64: {
            uint64_t cpu = a1 & 0xFF00FFFFFFULL;
            if (cpu >= num_cpus_ || a2 != 0) { r.ret = RET_INVALID_PARAMS; break; }
            r.ret = state_[cpu] == State::On ? 0 : state_[cpu] == State::Off ? 1 : 2;
            break;
        }
        case CPU_OFF:
            state_[caller] = State::Off;
            r.ret = RET_SUCCESS;
            r.action = Action::CpuOff;
            break;
        case SYSTEM_OFF: r.ret = RET_SUCCESS; r.action = Action::SystemOff; break;
        case SYSTEM_RESET: r.ret = RET_SUCCESS; r.action = Action::SystemReset; break;
        default: break;
    }
    return r;
}

bool PsciController::take_boot(uint32_t cpu, SecondaryBootSpec& out) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu >= num_cpus_ || state_[cpu] != State::Pending) return false;
    state_[cpu] = State::On;
    out = boot_[cpu];
    return true;
}

bool PsciController::online(uint32_t cpu) const {
    std::lock_guard<std::mutex> lock(mtx_);
    return cpu < num_cpus_ && state_[cpu] == State::On;
}

void PsciController::set_online(uint32_t cpu, bool on) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cpu < num_cpus_) state_[cpu] = on ? State::On : State::Off;
}

}
