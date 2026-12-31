#include "bhv/virtio.hpp"
#include "bhv/serial.hpp"
#include <algorithm>
#include <atomic>

namespace bhv {

namespace {
struct VirtqDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};
constexpr uint16_t DESC_NEXT = 1, DESC_WRITE = 2, DESC_INDIRECT = 4;
constexpr uint64_t F_INDIRECT_DESC = 1ULL << 28;

void set_lo(uint64_t& r, uint64_t v) { r = (r & 0xFFFFFFFF00000000ULL) | (v & 0xFFFFFFFFULL); }
void set_hi(uint64_t& r, uint64_t v) { r = (r & 0x00000000FFFFFFFFULL) | (v << 32); }

size_t total(const std::vector<VirtqBuf>& v) {
    size_t n = 0;
    for (const auto& b : v) n += b.len;
    return n;
}

template <typename Copy>
size_t walk(const std::vector<VirtqBuf>& bufs, size_t offset, size_t len, Copy copy) {
    size_t done = 0;
    for (const auto& b : bufs) {
        if (done == len) break;
        if (offset >= b.len) { offset -= b.len; continue; }
        size_t n = std::min<size_t>(b.len - offset, len - done);
        copy(b.data + offset, done, n);
        done += n;
        offset = 0;
    }
    return done;
}
}

size_t VirtqChain::out_len() const { return total(out); }
size_t VirtqChain::in_len() const { return total(in); }

size_t VirtqChain::copy_out(size_t offset, void* dst, size_t len) const {
    return walk(out, offset, len, [&](uint8_t* p, size_t at, size_t n) {
        std::memcpy(static_cast<uint8_t*>(dst) + at, p, n);
    });
}

size_t VirtqChain::copy_in(size_t offset, const void* src, size_t len) const {
    return walk(in, offset, len, [&](uint8_t* p, size_t at, size_t n) {
        std::memcpy(p, static_cast<const uint8_t*>(src) + at, n);
    });
}

VirtioDevice::VirtioDevice(GuestMemory& mem, uint32_t device_id, uint32_t num_queues,
                           uint32_t queue_max, uint64_t features, IrqLine irq)
    : mem_(mem), device_id_(device_id), queue_max_(queue_max),
      features_(features | F_VERSION_1 | F_INDIRECT_DESC), irq_(std::move(irq)), queues_(num_queues) {}

void VirtioDevice::update_irq() {
    if (irq_) irq_(isr_ != 0);
}

void VirtioDevice::mark_broken() {
    // The driver handed us a malformed ring: stop touching it and say so.
    broken_ = true;
    status_ |= S_NEEDS_RESET;
    raise_config_irq();
}

void VirtioDevice::reset() {
    for (auto& q : queues_) q = Queue{};
    driver_features_ = 0;
    status_ = isr_ = 0;
    dev_feat_sel_ = drv_feat_sel_ = queue_sel_ = 0;
    broken_ = false;
    on_reset();
    update_irq();
}

uint64_t VirtioDevice::read(uint64_t offset, uint32_t size) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (offset >= 0x100) {
        uint64_t v = 0;
        for (uint32_t i = 0; i < size && i < 8; ++i)
            v |= static_cast<uint64_t>(config_read(static_cast<uint32_t>(offset - 0x100 + i))) << (8 * i);
        return v;
    }
    bool q_ok = queue_sel_ < queues_.size();
    switch (offset) {
        case 0x000: return 0x74726976;   // "virt"
        case 0x004: return 2;
        case 0x008: return device_id_;
        case 0x00C: return 0x42485600;   // "\0VHB"
        case 0x010:
            return dev_feat_sel_ == 0 ? features_ & 0xFFFFFFFFULL : dev_feat_sel_ == 1 ? features_ >> 32 : 0;
        case 0x034: return q_ok ? queue_max_ : 0;
        case 0x044: return q_ok ? queues_[queue_sel_].ready : 0;
        case 0x060: return isr_;
        case 0x070: return status_;
        case 0x0B0: case 0x0B4: case 0x0B8: case 0x0BC: return 0xFFFFFFFFULL;   // no shared memory
        case 0x0FC: return config_gen_;
        default: return 0;
    }
}

void VirtioDevice::write(uint64_t offset, uint64_t value, uint32_t size) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (offset >= 0x100) {
        for (uint32_t i = 0; i < size && i < 8; ++i)
            config_write(static_cast<uint32_t>(offset - 0x100 + i), static_cast<uint8_t>(value >> (8 * i)));
        return;
    }
    uint32_t v = static_cast<uint32_t>(value);
    Queue scratch;
    Queue& q = queue_sel_ < queues_.size() ? queues_[queue_sel_] : scratch;
    // Ring addresses are latched while the queue is live.
    bool locked = q.ready != 0;
    switch (offset) {
        case 0x014: dev_feat_sel_ = v; break;
        case 0x020:
            if (status_ & S_FEATURES_OK) break;
            if (drv_feat_sel_ == 0) set_lo(driver_features_, v);
            else if (drv_feat_sel_ == 1) set_hi(driver_features_, v);
            break;
        case 0x024: drv_feat_sel_ = v; break;
        case 0x030: queue_sel_ = v; break;
        case 0x038: if (!locked) q.num = v; break;
        case 0x044:
            if (v & 1) {
                bool sane = q.num && q.num <= queue_max_ && !(q.num & (q.num - 1)) &&
                            mem_.ptr(q.desc, 16ULL * q.num) && mem_.ptr(q.avail, 6 + 2ULL * q.num) &&
                            mem_.ptr(q.used, 6 + 8ULL * q.num) &&
                            !(q.desc & 15) && !(q.avail & 1) && !(q.used & 3);
                if (sane) {
                    q.ready = 1;
                    q.last_avail = q.used_idx = 0;
                }
            } else {
                q.ready = 0;
            }
            break;
        case 0x050:
            if (v < queues_.size() && queue_ready(v)) on_notify(v);
            break;
        case 0x064:
            isr_ &= ~v;
            update_irq();
            break;
        case 0x070:
            if (v == 0) { reset(); break; }
            if ((v & S_FEATURES_OK) && !(status_ & S_FEATURES_OK)) {
                // Refuse unknown features and pre-1.0 drivers.
                if ((driver_features_ & ~features_) || !(driver_features_ & F_VERSION_1)) v &= ~S_FEATURES_OK;
            }
            status_ = v | (status_ & S_NEEDS_RESET);
            break;
        case 0x080: if (!locked) set_lo(q.desc, value); break;
        case 0x084: if (!locked) set_hi(q.desc, value); break;
        case 0x090: if (!locked) set_lo(q.avail, value); break;
        case 0x094: if (!locked) set_hi(q.avail, value); break;
        case 0x0A0: if (!locked) set_lo(q.used, value); break;
        case 0x0A4: if (!locked) set_hi(q.used, value); break;
        default: break;
    }
}

bool VirtioDevice::has_avail(uint32_t qi) {
    if (!queue_ready(qi)) return false;
    Queue& q = queues_[qi];
    uint16_t idx = 0;
    mem_.read_val(q.avail + 2, idx);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (static_cast<uint16_t>(idx - q.last_avail) > q.num) {
        mark_broken();
        return false;
    }
    return idx != q.last_avail;
}

bool VirtioDevice::pop(uint32_t qi, VirtqChain& chain) {
    if (!has_avail(qi)) return false;
    Queue& q = queues_[qi];
    chain.out.clear();
    chain.in.clear();
    mem_.read_val(q.avail + 4 + 2ULL * (q.last_avail % q.num), chain.head);

    uint64_t table = q.desc;
    uint32_t count = q.num, index = chain.head;
    bool indirect = false;
    for (uint32_t steps = 0;; ++steps) {
        VirtqDesc d{};
        if (index >= count || steps >= count || !mem_.read_val(table + 16ULL * index, d)) {
            mark_broken();
            return false;
        }
        if (d.flags & DESC_INDIRECT) {
            if (indirect || (d.flags & DESC_NEXT) || d.len == 0 || d.len % 16 || d.len / 16 > 1024) {
                mark_broken();
                return false;
            }
            indirect = true;
            table = d.addr;
            count = d.len / 16;
            index = 0;
            steps = static_cast<uint32_t>(-1);
            continue;
        }
        uint8_t* p = mem_.ptr(d.addr, d.len);
        if (!p || (!(d.flags & DESC_WRITE) && !chain.in.empty())) {
            mark_broken();
            return false;
        }
        ((d.flags & DESC_WRITE) ? chain.in : chain.out).push_back({p, d.len});
        if (!(d.flags & DESC_NEXT)) break;
        index = d.next;
    }
    ++q.last_avail;
    return true;
}

void VirtioDevice::push(uint32_t qi, const VirtqChain& chain, uint32_t written) {
    Queue& q = queues_[qi];
    uint32_t elem[2] = {chain.head, written};
    mem_.write(q.used + 4 + 8ULL * (q.used_idx % q.num), elem, sizeof(elem));
    std::atomic_thread_fence(std::memory_order_release);
    mem_.write_val(q.used + 2, ++q.used_idx);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

void VirtioDevice::raise_queue_irq(uint32_t qi) {
    uint16_t flags = 0;
    mem_.read_val(queues_[qi].avail, flags);
    if (flags & 1) return;   // VIRTQ_AVAIL_F_NO_INTERRUPT
    isr_ |= 1;
    update_irq();
}

void VirtioDevice::raise_config_irq() {
    ++config_gen_;
    isr_ |= 2;
    update_irq();
}

void VirtioDevice::save(ByteWriter& w) const {
    std::lock_guard<std::mutex> lock(mtx_);
    w.put(device_id_);
    w.put<uint32_t>(static_cast<uint32_t>(queues_.size()));
    for (const auto& q : queues_) w.put(q);
    w.put(driver_features_);
    for (uint32_t v : {status_, dev_feat_sel_, drv_feat_sel_, queue_sel_, isr_, config_gen_}) w.put(v);
    w.put<uint8_t>(broken_);
    save_device(w);
}

void VirtioDevice::load(ByteReader& r) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (r.get<uint32_t>() != device_id_ || r.get<uint32_t>() != queues_.size())
        throw std::runtime_error("[BHV VirtIO] Snapshot device layout mismatch");
    for (auto& q : queues_) {
        q = r.get<Queue>();
        if (q.ready && (q.num == 0 || q.num > queue_max_ || (q.num & (q.num - 1))))
            throw std::runtime_error("[BHV VirtIO] Corrupt snapshot queue state");
    }
    driver_features_ = r.get<uint64_t>();
    for (uint32_t* v : {&status_, &dev_feat_sel_, &drv_feat_sel_, &queue_sel_, &isr_, &config_gen_})
        *v = r.get<uint32_t>();
    broken_ = r.get<uint8_t>() != 0;
    load_device(r);
    update_irq();
}

}
