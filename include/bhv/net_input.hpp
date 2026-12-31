#pragma once
#include "bhv/memory.hpp"
#include "bhv/virtio.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bhv {

struct VirtioInputEvent {
    uint16_t type;
    uint16_t code;
    uint32_t value;
};

// Keyboard + absolute pointer. Key codes are Linux evdev codes.
class VirtioInput : public VirtioDevice {
public:
    static constexpr uint64_t MMIO_BASE = 0x0D000000;
    static constexpr uint32_t SPI = 19;
    static constexpr uint32_t ABS_MAX_VALUE = 32767;

    VirtioInput(GuestMemory& mem, IrqLine irq);
    void push_key(uint16_t linux_keycode, bool pressed);
    void push_pointer(uint32_t abs_x, uint32_t abs_y, uint16_t btn_code, bool btn_down);

protected:
    void on_notify(uint32_t queue) override;
    void on_reset() override;
    uint8_t config_read(uint32_t offset) override;
    void config_write(uint32_t offset, uint8_t value) override;

private:
    void push_events(std::initializer_list<VirtioInputEvent> events);
    void flush_events();
    std::vector<uint8_t> config_payload() const;

    uint8_t cfg_select_ = 0, cfg_subsel_ = 0;
    std::deque<VirtioInputEvent> pending_;
};

struct NatFlowKey {
    uint8_t proto;
    uint32_t src_ip;
    uint16_t src_port;
    uint32_t dst_ip;
    uint16_t dst_port;
    bool operator==(const NatFlowKey&) const = default;
};

struct NatFlowKeyHash {
    size_t operator()(const NatFlowKey& k) const {
        uint64_t h = (static_cast<uint64_t>(k.src_ip) << 32) ^ k.dst_ip;
        h ^= (static_cast<uint64_t>(k.src_port) << 24) ^ (static_cast<uint64_t>(k.dst_port) << 8) ^ k.proto;
        return static_cast<size_t>(h * 0x9E3779B97F4A7C15ULL);
    }
};

struct NatSession {
    using Clock = std::chrono::steady_clock;
    enum class State { Connecting, Established };

    int fd = -1;
    std::array<uint8_t, 6> guest_mac{};
    Clock::time_point last_used{};
    // TCP only
    State state = State::Connecting;
    uint32_t rcv_nxt = 0;             // next sequence number expected from the guest
    uint32_t snd_nxt = 0;             // next sequence number we send
    uint32_t snd_una = 0;             // oldest byte the guest has not acknowledged
    uint32_t guest_window = 0;
    uint8_t guest_wscale = 0;
    bool wscale_ok = false;
    uint16_t mss = 536;
    std::vector<uint8_t> to_host;     // accepted from the guest, not yet written
    std::vector<uint8_t> unacked;     // sent to the guest, kept for retransmission
    Clock::time_point last_progress{};
    bool window_closed = false;
    bool guest_fin = false, host_fin = false, shutdown_done = false;
};

struct NetOptions {
    // Let the guest reach services on the host's loopback through 10.0.2.2.
    bool host_loopback = false;
};

class VirtioNet : public VirtioDevice {
public:
    static constexpr uint64_t MMIO_BASE = 0x0C000000;
    static constexpr uint32_t SPI = 18;

    VirtioNet(GuestMemory& mem, IrqLine irq, NetOptions opts = {});
    ~VirtioNet() override;

protected:
    void on_notify(uint32_t queue) override;
    void on_reset() override;
    uint8_t config_read(uint32_t offset) override;
    void load_device(ByteReader& r) override;

private:
    using Frame = std::vector<uint8_t>;
    using Table = std::unordered_map<NatFlowKey, NatSession, NatFlowKeyHash>;

    void handle_frame(const uint8_t* eth, size_t len);
    void handle_arp(const uint8_t* eth, size_t len);
    void handle_icmp(const uint8_t* eth, size_t ip_len, size_t ihl);
    void handle_udp(const uint8_t* eth, size_t ip_len, size_t ihl);
    void handle_dhcp(const uint8_t* eth, const uint8_t* bootp, size_t len);
    void handle_tcp(const uint8_t* eth, size_t ip_len, size_t ihl);
    void send_udp(const std::array<uint8_t, 6>& mac, uint32_t src_ip, uint16_t src_port,
                  uint32_t dst_ip, uint16_t dst_port, const uint8_t* data, size_t len);
    void send_tcp(const NatFlowKey& key, NatSession& s, uint32_t seq, uint8_t flags,
                  const uint8_t* data = nullptr, size_t len = 0);
    void send_reset(const NatFlowKey& key, const uint8_t* mac, uint32_t seq, uint32_t ack, uint8_t flags);
    void send_ipv4(const std::array<uint8_t, 6>& mac, uint8_t proto, uint32_t src_ip, uint32_t dst_ip,
                   std::vector<uint8_t> l4);
    bool host_address(uint32_t guest_dst, uint32_t& real) const;
    bool pump_tcp(const NatFlowKey& key, NatSession& s, short revents);   // false: drop session
    bool flush_to_host(const NatFlowKey& key, NatSession& s);
    uint32_t receive_window(const NatSession& s) const;
    void poll_loop();
    void wake();
    void drop_all();
    void deliver();

    static constexpr std::array<uint8_t, 6> MAC = {0x52, 0x54, 0x00, 0x42, 0x48, 0x56};
    NetOptions opts_;
    uint32_t upstream_dns_;
    uint16_t ip_id_ = 1;
    std::deque<Frame> rx_;
    Table nat_;
    int wake_fd_[2] = {-1, -1};
    std::atomic<bool> running_{true};
    std::thread poller_;
};

}
