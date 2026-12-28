#pragma once
#include "bhv/memory.hpp"
#include <cstdint>
#include <vector>
#include <deque>
#include <mutex>
#include <array>
#include <unordered_map>
#include <thread>
#include <atomic>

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

    void push_key(uint16_t keycode, bool pressed, uint8_t ascii = 0);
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

struct NatFlowKey {
    uint8_t proto;
    uint32_t src_ip;
    uint16_t src_port;
    uint32_t dst_ip;
    uint16_t dst_port;

    bool operator==(const NatFlowKey& o) const {
        return proto == o.proto && src_ip == o.src_ip && src_port == o.src_port &&
               dst_ip == o.dst_ip && dst_port == o.dst_port;
    }
};

struct NatFlowKeyHash {
    size_t operator()(const NatFlowKey& k) const {
        return (static_cast<size_t>(k.src_ip) << 16) ^ k.dst_ip ^
               (static_cast<size_t>(k.src_port) << 8) ^ k.dst_port ^ k.proto;
    }
};

struct NatSession {
    int sock_fd = -1;
    uint8_t guest_mac[6] = {0};
    uint32_t guest_seq = 0;
    uint32_t host_seq = 0x10000000;
    bool tcp_connected = false;
    bool fin_sent = false;
};

class VirtioNet {
public:
    static constexpr uint64_t MMIO_BASE = 0x0C000000;
    static constexpr uint64_t MMIO_SIZE = 0x1000;

    explicit VirtioNet(GuestMemory& mem);
    ~VirtioNet();

    uint64_t read(uint64_t offset);
    void write(uint64_t offset, uint64_t value);
    bool has_irq() const { return (interrupt_status_ & 1) != 0; }

private:
    void process_tx_queue();
    void process_rx_queue();
    void handle_guest_frame(const uint8_t* eth_frame, size_t len);
    void handle_dhcp(const uint8_t* eth, size_t len, uint8_t ihl);
    void handle_udp_nat(const uint8_t* eth, size_t len, uint8_t ihl);
    void handle_tcp_nat(const uint8_t* eth, size_t len, uint8_t ihl);
    void enqueue_ipv4_udp(const uint8_t dst_mac[6], uint32_t src_ip, uint16_t src_port,
                          uint32_t dst_ip, uint16_t dst_port, const uint8_t* payload, size_t payload_len);
    void enqueue_ipv4_tcp(const uint8_t dst_mac[6], uint32_t src_ip, uint16_t src_port,
                          uint32_t dst_ip, uint16_t dst_port, uint32_t seq, uint32_t ack,
                          uint8_t flags, const uint8_t* payload, size_t payload_len);
    void poll_host_sockets();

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
    std::unordered_map<NatFlowKey, NatSession, NatFlowKeyHash> nat_table_;
    std::atomic<bool> poller_running_{true};
    std::thread poller_thread_;
};

}
