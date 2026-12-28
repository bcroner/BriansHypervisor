#pragma once
#include "bhv/memory.hpp"
#include <cstdint>
#include <vector>
#include <deque>
#include <mutex>
#include <array>

namespace bhv {

struct VirtioInputEvent {
    uint16_t type;
    uint16_t code;
    uint32_t value;
};

class VirtioInput {
public:
    static constexpr uint64_t MMIO_BASE = 0x0D000000;
    static constexpr uint64_t MMIO_SIZE = 0x1000;

    explicit VirtioInput(GuestMemory& mem);

    uint64_t read(uint64_t offset);
    void write(uint64_t offset, uint64_t value);

    void push_key(uint16_t linux_keycode, bool pressed);
    void push_pointer(uint32_t abs_x, uint32_t abs_y, uint16_t btn_code, int32_t btn_val);
    bool has_irq() const { return (interrupt_status_ & 1) != 0; }

private:
    void flush_events_to_guest();

    GuestMemory& mem_;
    uint32_t status_ = 0;
    uint32_t driver_features_ = 0;
    uint32_t queue_sel_ = 0;
    uint32_t queue_num_ = 64;
    uint32_t queue_ready_[2] = {0, 0};
    uint64_t desc_addr_[2] = {0, 0};
    uint64_t avail_addr_[2] = {0, 0};
    uint64_t used_addr_[2] = {0, 0};
    uint16_t last_avail_idx_[2] = {0, 0};
    uint32_t interrupt_status_ = 0;

    uint8_t cfg_select_ = 0;
    uint8_t cfg_subsel_ = 0;

    std::mutex ev_mtx_;
    std::deque<VirtioInputEvent> pending_events_;
};

class VirtioNet {
public:
    static constexpr uint64_t MMIO_BASE = 0x0C000000;
    static constexpr uint64_t MMIO_SIZE = 0x1000;

    explicit VirtioNet(GuestMemory& mem);

    uint64_t read(uint64_t offset);
    void write(uint64_t offset, uint64_t value);
    bool has_irq() const { return (interrupt_status_ & 1) != 0; }

private:
    void process_tx_queue();
    void process_rx_queue();
    void handle_guest_frame(const uint8_t* eth_frame, size_t len);

    GuestMemory& mem_;
    std::array<uint8_t, 6> mac_ = {0x52, 0x54, 0x00, 0x42, 0x48, 0x56};
    uint32_t status_ = 0;
    uint32_t driver_features_ = 0;
    uint32_t queue_sel_ = 0;
    uint32_t queue_num_ = 128;
    uint32_t queue_ready_[2] = {0, 0};
    uint64_t desc_addr_[2] = {0, 0};
    uint64_t avail_addr_[2] = {0, 0};
    uint64_t used_addr_[2] = {0, 0};
    uint16_t last_avail_idx_[2] = {0, 0};
    uint32_t interrupt_status_ = 0;

    std::mutex net_mtx_;
    std::deque<std::vector<uint8_t>> rx_packets_;
};

}
