#pragma once
#include "bhv/bus.hpp"
#include "bhv/memory.hpp"
#include <cstdint>
#include <mutex>
#include <vector>

namespace bhv {

struct VirtqBuf {
    uint8_t* data;
    uint32_t len;
};

// One request popped off a virtqueue. Buffers are validated host pointers.
struct VirtqChain {
    uint16_t head = 0;
    std::vector<VirtqBuf> out;   // device-readable
    std::vector<VirtqBuf> in;    // device-writable

    size_t out_len() const;
    size_t in_len() const;
    size_t copy_out(size_t offset, void* dst, size_t len) const;        // guest -> device
    size_t copy_in(size_t offset, const void* src, size_t len) const;   // device -> guest
};

// VirtIO-MMIO (v2 / "modern") transport shared by every device model.
class VirtioDevice : public MmioDevice {
public:
    static constexpr uint64_t MMIO_SIZE = 0x1000;

    uint64_t read(uint64_t offset, uint32_t size) final;
    void write(uint64_t offset, uint64_t value, uint32_t size) final;
    void save(ByteWriter& w) const final;
    void load(ByteReader& r) final;

protected:
    static constexpr uint64_t F_VERSION_1 = 1ULL << 32;
    static constexpr uint32_t S_DRIVER_OK = 4, S_FEATURES_OK = 8, S_NEEDS_RESET = 64;

    VirtioDevice(GuestMemory& mem, uint32_t device_id, uint32_t num_queues,
                 uint32_t queue_max, uint64_t features, IrqLine irq);

    // All hooks run with mtx_ held.
    virtual void on_notify(uint32_t queue) = 0;
    virtual void on_reset() {}
    virtual uint8_t config_read(uint32_t offset) { (void)offset; return 0; }
    virtual void config_write(uint32_t offset, uint8_t value) { (void)offset; (void)value; }
    virtual void save_device(ByteWriter&) const {}
    virtual void load_device(ByteReader&) {}

    bool queue_ready(uint32_t q) const { return queues_[q].ready && !broken_; }
    bool has_avail(uint32_t q);
    bool pop(uint32_t q, VirtqChain& chain);
    void push(uint32_t q, const VirtqChain& chain, uint32_t written);
    void raise_queue_irq(uint32_t q);
    void raise_config_irq();

    GuestMemory& mem_;
    mutable std::mutex mtx_;

private:
    struct Queue {
        uint32_t num = 0, ready = 0;
        uint64_t desc = 0, avail = 0, used = 0;
        uint16_t last_avail = 0, used_idx = 0;
    };
    void mark_broken();
    void reset();
    void update_irq();

    uint32_t device_id_, queue_max_;
    uint64_t features_;
    IrqLine irq_;
    std::vector<Queue> queues_;
    uint64_t driver_features_ = 0;
    uint32_t status_ = 0, dev_feat_sel_ = 0, drv_feat_sel_ = 0, queue_sel_ = 0;
    uint32_t isr_ = 0, config_gen_ = 0;
    bool broken_ = false;
};

}
