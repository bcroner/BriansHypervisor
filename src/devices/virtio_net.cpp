#include "bhv/net_input.hpp"
#include "bhv/serial.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <random>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

// Usermode NAT: the guest sees 10.0.2.0/24 with a gateway (.2), a DNS relay
// (.3) and itself (.15 via DHCP). TCP is terminated here and carried over
// ordinary host sockets, so no host privileges are needed.

namespace bhv {

namespace {
constexpr size_t VNET_HDR = 12;
constexpr std::array<uint8_t, 6> GW_MAC = {0x52, 0x54, 0x00, 0x12, 0x34, 0x02};
constexpr uint32_t NET_MASK = 0xFFFFFF00, NET_ADDR = 0x0A000200;
constexpr uint32_t GUEST_IP = 0x0A00020F, GW_IP = 0x0A000202, DNS_IP = 0x0A000203;
constexpr uint32_t FALLBACK_DNS = 0x01010101;
constexpr uint64_t F_MAC = 1u << 5, F_STATUS = 1u << 16;

constexpr uint8_t FIN = 0x01, SYN = 0x02, RST = 0x04, PSH = 0x08, ACK = 0x10;
constexpr uint8_t PROTO_ICMP = 1, PROTO_TCP = 6, PROTO_UDP = 17;
constexpr size_t MTU = 1500;
constexpr size_t TCP_BUFFER = 256 * 1024;   // per direction, per connection
constexpr uint8_t OUR_WSCALE = 7;
constexpr size_t MAX_SESSIONS = 1024, MAX_RX_FRAMES = 1024;

using std::chrono::milliseconds;
using std::chrono::seconds;

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
void put16(uint8_t* p, uint16_t v) { p[0] = static_cast<uint8_t>(v >> 8); p[1] = static_cast<uint8_t>(v); }
void put32(uint8_t* p, uint32_t v) { put16(p, static_cast<uint16_t>(v >> 16)); put16(p + 2, static_cast<uint16_t>(v)); }

uint32_t sum16(const uint8_t* d, size_t len, uint32_t sum = 0) {
    for (size_t i = 0; i + 1 < len; i += 2) sum += be16(d + i);
    if (len & 1) sum += static_cast<uint32_t>(d[len - 1]) << 8;
    return sum;
}
uint16_t fold(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}
uint16_t l4_checksum(uint32_t src, uint32_t dst, uint8_t proto, const std::vector<uint8_t>& seg) {
    uint32_t s = (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + proto + static_cast<uint32_t>(seg.size());
    return fold(sum16(seg.data(), seg.size(), s));
}
// Signed distance a - b in sequence space.
int32_t seq_diff(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b); }

uint32_t find_upstream_dns() {
    std::ifstream in("/etc/resolv.conf");
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        std::string key, addr;
        in_addr a{};
        if (ss >> key >> addr && key == "nameserver" && inet_pton(AF_INET, addr.c_str(), &a) == 1)
            return ntohl(a.s_addr);
    }
    return FALLBACK_DNS;
}

int open_socket(int type) {
    int fd = ::socket(AF_INET, type, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return fd;
}
#ifdef MSG_NOSIGNAL
constexpr int SEND_FLAGS = MSG_NOSIGNAL;
#else
constexpr int SEND_FLAGS = 0;
#endif

sockaddr_in to_sockaddr(uint32_t ip, uint16_t port) {
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(ip);
    sa.sin_port = htons(port);
    return sa;
}
}

VirtioNet::VirtioNet(GuestMemory& mem, IrqLine irq, NetOptions opts)
    : VirtioDevice(mem, 1, 2, 256, F_MAC | F_STATUS, std::move(irq)), opts_(opts),
      upstream_dns_(find_upstream_dns()) {
    if (pipe(wake_fd_) != 0) throw std::runtime_error("[BHV VirtIO-net] pipe() failed");
    for (int fd : wake_fd_) fcntl(fd, F_SETFL, O_NONBLOCK);
    poller_ = std::thread([this] { poll_loop(); });
}

VirtioNet::~VirtioNet() {
    running_.store(false);
    wake();
    poller_.join();
    drop_all();
    for (int fd : wake_fd_) ::close(fd);
}

void VirtioNet::wake() {
    ssize_t n = ::write(wake_fd_[1], "x", 1);
    (void)n;   // a full pipe already guarantees a wakeup
}

void VirtioNet::drop_all() {
    for (auto& [key, s] : nat_)
        if (s.fd >= 0) ::close(s.fd);
    nat_.clear();
    rx_.clear();
}

void VirtioNet::on_reset() { drop_all(); }
void VirtioNet::load_device(ByteReader&) { drop_all(); }   // host connections cannot be restored

uint8_t VirtioNet::config_read(uint32_t offset) {
    if (offset < 6) return MAC[offset];
    return offset == 6 ? 1 : 0;   // VIRTIO_NET_S_LINK_UP
}

void VirtioNet::on_notify(uint32_t queue) {
    if (queue == 1) {
        VirtqChain c;
        bool any = false;
        while (pop(1, c)) {
            any = true;
            size_t len = c.out_len();
            if (len > VNET_HDR && len <= VNET_HDR + 65550) {
                Frame f(len - VNET_HDR);
                c.copy_out(VNET_HDR, f.data(), f.size());
                handle_frame(f.data(), f.size());
            }
            push(1, c, 0);
        }
        if (any) raise_queue_irq(1);
    }
    deliver();
    if (!nat_.empty()) wake();   // buffers or window may have opened up
}

void VirtioNet::deliver() {
    if (!queue_ready(0)) return;
    bool any = false;
    VirtqChain c;
    while (!rx_.empty() && pop(0, c)) {
        const Frame& f = rx_.front();
        uint8_t hdr[VNET_HDR] = {0};
        hdr[10] = 1;   // num_buffers
        uint32_t written = 0;
        if (c.in_len() >= VNET_HDR + f.size()) {
            c.copy_in(0, hdr, VNET_HDR);
            c.copy_in(VNET_HDR, f.data(), f.size());
            written = static_cast<uint32_t>(VNET_HDR + f.size());
        }
        rx_.pop_front();
        push(0, c, written);
        any = true;
    }
    if (any) raise_queue_irq(0);
}

// ------------------------------------------------------- frames from the guest

void VirtioNet::handle_frame(const uint8_t* eth, size_t len) {
    if (len < 14) return;
    uint16_t type = be16(eth + 12);
    if (type == 0x0806) {
        handle_arp(eth, len);
        return;
    }
    if (type != 0x0800 || len < 34) return;
    const uint8_t* ip = eth + 14;
    size_t ihl = (ip[0] & 0x0F) * 4u;
    size_t ip_len = be16(ip + 2);   // excludes Ethernet padding
    if ((ip[0] >> 4) != 4 || ihl < 20 || ip_len < ihl || ip_len > len - 14) return;
    if (be16(ip + 6) & 0x3FFF) return;   // fragments are not reassembled
    switch (ip[9]) {
        case PROTO_ICMP: handle_icmp(eth, ip_len, ihl); break;
        case PROTO_UDP: handle_udp(eth, ip_len, ihl); break;
        case PROTO_TCP: handle_tcp(eth, ip_len, ihl); break;
        default: break;
    }
}

void VirtioNet::handle_arp(const uint8_t* eth, size_t len) {
    if (len < 42 || be16(eth + 20) != 1) return;
    uint32_t target = be32(eth + 38);
    // Only answer for addresses that exist, or duplicate-address probes fail.
    if (target != GW_IP && target != DNS_IP) return;
    Frame r(42, 0);
    std::memcpy(&r[0], eth + 6, 6);
    std::memcpy(&r[6], GW_MAC.data(), 6);
    put16(&r[12], 0x0806);
    put16(&r[14], 1);
    put16(&r[16], 0x0800);
    r[18] = 6;
    r[19] = 4;
    put16(&r[20], 2);
    std::memcpy(&r[22], GW_MAC.data(), 6);
    put32(&r[28], target);
    std::memcpy(&r[32], eth + 22, 10);
    rx_.push_back(std::move(r));
}

void VirtioNet::handle_icmp(const uint8_t* eth, size_t ip_len, size_t ihl) {
    const uint8_t* ip = eth + 14;
    uint32_t dst = be32(ip + 16);
    if (dst != GW_IP && dst != DNS_IP) return;   // raw ICMP to the outside needs privileges
    if (ip_len < ihl + 8 || ip[ihl] != 8) return;
    std::vector<uint8_t> echo(ip + ihl, ip + ip_len);
    echo[0] = 0;
    echo[2] = echo[3] = 0;
    put16(&echo[2], fold(sum16(echo.data(), echo.size())));
    std::array<uint8_t, 6> mac;
    std::memcpy(mac.data(), eth + 6, 6);
    send_ipv4(mac, PROTO_ICMP, dst, be32(ip + 12), std::move(echo));
}

void VirtioNet::handle_dhcp(const uint8_t* eth, const uint8_t* bootp, size_t len) {
    if (len < 240 || bootp[0] != 1 || be32(bootp + 236) != 0x63825363) return;
    uint8_t msg = 0;
    for (size_t i = 240; i < len && bootp[i] != 255;) {
        if (bootp[i] == 0) { ++i; continue; }
        if (i + 1 >= len || i + 2 + bootp[i + 1] > len) break;
        if (bootp[i] == 53 && bootp[i + 1] >= 1) msg = bootp[i + 2];
        i += 2u + bootp[i + 1];
    }
    uint8_t reply = msg == 1 ? 2 : msg == 3 ? 5 : 0;   // DISCOVER->OFFER, REQUEST->ACK
    if (!reply) return;

    std::vector<uint8_t> d(300, 0);
    d[0] = 2;
    d[1] = 1;
    d[2] = 6;
    std::memcpy(&d[4], bootp + 4, 4);     // xid
    std::memcpy(&d[10], bootp + 10, 2);   // flags
    put32(&d[16], GUEST_IP);
    put32(&d[20], GW_IP);
    std::memcpy(&d[28], bootp + 28, 16);
    put32(&d[236], 0x63825363);
    size_t p = 240;
    auto opt32 = [&](uint8_t code, uint32_t v) {
        d[p++] = code;
        d[p++] = 4;
        put32(&d[p], v);
        p += 4;
    };
    d[p++] = 53;
    d[p++] = 1;
    d[p++] = reply;
    opt32(54, GW_IP);
    opt32(51, 86400);
    opt32(1, NET_MASK);
    opt32(3, GW_IP);
    opt32(6, DNS_IP);
    d[p] = 255;
    std::array<uint8_t, 6> mac;
    std::memcpy(mac.data(), eth + 6, 6);
    bool broadcast = bootp[10] & 0x80;
    send_udp(mac, GW_IP, 67, broadcast ? 0xFFFFFFFF : GUEST_IP, 68, d.data(), d.size());
}

bool VirtioNet::host_address(uint32_t dst, uint32_t& real) const {
    if (dst == DNS_IP) { real = upstream_dns_; return true; }
    if (dst == GW_IP) { real = INADDR_LOOPBACK; return opts_.host_loopback; }
    real = dst;
    uint8_t top = static_cast<uint8_t>(dst >> 24);
    return (dst & NET_MASK) != NET_ADDR && top != 0 && top != 127 && top < 224;
}

void VirtioNet::handle_udp(const uint8_t* eth, size_t ip_len, size_t ihl) {
    const uint8_t* ip = eth + 14;
    const uint8_t* udp = ip + ihl;
    if (ip_len < ihl + 8) return;
    size_t udp_len = be16(udp + 4);
    if (udp_len < 8 || udp_len > ip_len - ihl) return;
    uint16_t sport = be16(udp), dport = be16(udp + 2);
    if (dport == 67) {
        handle_dhcp(eth, udp + 8, udp_len - 8);
        return;
    }
    uint32_t dst = be32(ip + 16), real = 0;
    if (!host_address(dst, real) || (dst == DNS_IP && dport != 53)) return;

    NatFlowKey key{PROTO_UDP, be32(ip + 12), sport, dst, dport};
    auto it = nat_.find(key);
    if (it == nat_.end()) {
        if (nat_.size() >= MAX_SESSIONS) return;
        NatSession s;
        s.fd = open_socket(SOCK_DGRAM);
        if (s.fd < 0) return;
        sockaddr_in sa = to_sockaddr(real, dport);
        if (::connect(s.fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
            ::close(s.fd);
            return;
        }
        std::memcpy(s.guest_mac.data(), eth + 6, 6);
        it = nat_.emplace(key, std::move(s)).first;
    }
    it->second.last_used = NatSession::Clock::now();
    ssize_t n = ::send(it->second.fd, udp + 8, udp_len - 8, SEND_FLAGS);
    (void)n;   // UDP is lossy by contract
}

void VirtioNet::handle_tcp(const uint8_t* eth, size_t ip_len, size_t ihl) {
    const uint8_t* ip = eth + 14;
    const uint8_t* tcp = ip + ihl;
    size_t seg = ip_len - ihl;
    if (seg < 20) return;
    size_t hdr = (tcp[12] >> 4) * 4u;
    if (hdr < 20 || hdr > seg) return;
    const uint8_t* data = tcp + hdr;
    size_t len = seg - hdr;
    uint32_t seq = be32(tcp + 4), ack = be32(tcp + 8);
    uint8_t flags = tcp[13];
    uint16_t window = be16(tcp + 14);
    auto now = NatSession::Clock::now();

    NatFlowKey key{PROTO_TCP, be32(ip + 12), be16(tcp), be32(ip + 16), be16(tcp + 2)};
    auto it = nat_.find(key);

    if (flags & RST) {
        if (it != nat_.end()) {
            ::close(it->second.fd);
            nat_.erase(it);
        }
        return;
    }

    if (flags & SYN) {
        if (it != nat_.end()) {
            NatSession& s = it->second;
            if (s.rcv_nxt == seq + 1) {   // retransmitted SYN
                if (s.state == NatSession::State::Established && s.unacked.empty())
                    send_tcp(key, s, s.snd_una - 1, SYN | ACK);
                return;
            }
            ::close(s.fd);
            nat_.erase(it);
        }
        uint32_t real = 0;
        NatSession s;
        bool ok = host_address(key.dst_ip, real) && nat_.size() < MAX_SESSIONS &&
                  (s.fd = open_socket(SOCK_STREAM)) >= 0;
        if (ok) {
            int one = 1;
            setsockopt(s.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            sockaddr_in sa = to_sockaddr(real, key.dst_port);
            if (::connect(s.fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0 && errno != EINPROGRESS) {
                ::close(s.fd);
                ok = false;
            }
        }
        if (!ok) {
            send_reset(key, eth + 6, 0, seq + 1, RST | ACK);
            return;
        }
        std::memcpy(s.guest_mac.data(), eth + 6, 6);
        for (size_t i = 20; i < hdr && tcp[i] != 0;) {   // SYN options
            if (tcp[i] == 1) { ++i; continue; }
            if (i + 1 >= hdr || tcp[i + 1] < 2 || i + tcp[i + 1] > hdr) break;
            if (tcp[i] == 2 && tcp[i + 1] == 4) s.mss = be16(tcp + i + 2);
            if (tcp[i] == 3 && tcp[i + 1] == 3) {
                s.guest_wscale = std::min<uint8_t>(tcp[i + 2], 14);
                s.wscale_ok = true;
            }
            i += tcp[i + 1];
        }
        s.mss = std::clamp<uint16_t>(s.mss, 64, MTU - 40);
        static thread_local std::mt19937 rng{std::random_device{}()};
        s.rcv_nxt = seq + 1;
        s.snd_una = s.snd_nxt = rng();
        s.guest_window = window;   // never scaled on a SYN
        s.last_used = s.last_progress = now;
        nat_.emplace(key, std::move(s));
        wake();   // SYN-ACK follows once the host connection is up
        return;
    }

    if (it == nat_.end()) {
        if (flags & ACK) send_reset(key, eth + 6, ack, 0, RST);
        return;
    }
    NatSession& s = it->second;
    if (s.state != NatSession::State::Established || !(flags & ACK)) return;
    s.last_used = now;

    // Acknowledgement and window update.
    if (seq_diff(ack, s.snd_una) >= 0 && seq_diff(ack, s.snd_nxt) <= 0) {
        uint32_t advance = ack - s.snd_una;
        if (advance) {
            size_t bytes = std::min<size_t>(advance, s.unacked.size());
            s.unacked.erase(s.unacked.begin(), s.unacked.begin() + static_cast<ptrdiff_t>(bytes));
            s.snd_una = ack;
            s.last_progress = now;
        }
        s.guest_window = static_cast<uint32_t>(window) << s.guest_wscale;
    }

    // In-order data only; anything else is answered with a duplicate ACK.
    bool reply = len > 0 || (flags & FIN);
    int32_t skip = seq_diff(s.rcv_nxt, seq);
    if (reply && skip >= 0 && !s.guest_fin) {
        size_t old = static_cast<size_t>(skip);
        size_t fresh = len > old ? len - old : 0;
        size_t take = std::min<size_t>(fresh, receive_window(s));
        if (take) {
            s.to_host.insert(s.to_host.end(), data + old, data + old + take);
            s.rcv_nxt += static_cast<uint32_t>(take);
        }
        if ((flags & FIN) && s.rcv_nxt == seq + len) {
            s.rcv_nxt++;
            s.guest_fin = true;
        }
    } else if (len == 0 && seq_diff(seq, s.rcv_nxt) < 0) {
        reply = true;   // keepalive probe
    }
    if (!flush_to_host(key, s)) {
        ::close(s.fd);
        nat_.erase(it);
        return;
    }
    if (reply) send_tcp(key, s, s.snd_nxt, ACK);
    if (s.guest_fin && s.host_fin && s.snd_una == s.snd_nxt && s.to_host.empty()) {
        ::close(s.fd);
        nat_.erase(it);
    }
}

// ------------------------------------------------------------ frames to the guest

void VirtioNet::send_ipv4(const std::array<uint8_t, 6>& mac, uint8_t proto, uint32_t src, uint32_t dst,
                          std::vector<uint8_t> l4) {
    uint16_t id = ip_id_++;
    constexpr size_t CHUNK = (MTU - 20) & ~size_t{7};
    size_t off = 0;
    do {   // UDP datagrams above the MTU are fragmented
        size_t n = std::min(l4.size() - off, l4.size() <= MTU - 20 ? l4.size() : CHUNK);
        bool more = off + n < l4.size();
        Frame f(34 + n, 0);
        std::memcpy(&f[0], mac.data(), 6);
        std::memcpy(&f[6], GW_MAC.data(), 6);
        put16(&f[12], 0x0800);
        uint8_t* ip = &f[14];
        ip[0] = 0x45;
        put16(ip + 2, static_cast<uint16_t>(20 + n));
        put16(ip + 4, id);
        put16(ip + 6, static_cast<uint16_t>((more ? 0x2000 : 0) | (off / 8)));
        ip[8] = 64;
        ip[9] = proto;
        put32(ip + 12, src);
        put32(ip + 16, dst);
        put16(ip + 10, fold(sum16(ip, 20)));
        if (n) std::memcpy(ip + 20, l4.data() + off, n);
        rx_.push_back(std::move(f));
        off += n;
    } while (off < l4.size());
}

void VirtioNet::send_udp(const std::array<uint8_t, 6>& mac, uint32_t src_ip, uint16_t src_port,
                         uint32_t dst_ip, uint16_t dst_port, const uint8_t* data, size_t len) {
    std::vector<uint8_t> u(8 + len, 0);
    put16(&u[0], src_port);
    put16(&u[2], dst_port);
    put16(&u[4], static_cast<uint16_t>(u.size()));
    if (len) std::memcpy(&u[8], data, len);
    uint16_t csum = l4_checksum(src_ip, dst_ip, PROTO_UDP, u);
    put16(&u[6], csum ? csum : 0xFFFF);
    send_ipv4(mac, PROTO_UDP, src_ip, dst_ip, std::move(u));
}

uint32_t VirtioNet::receive_window(const NatSession& s) const {
    uint32_t room = static_cast<uint32_t>(TCP_BUFFER - std::min(TCP_BUFFER, s.to_host.size()));
    return s.wscale_ok ? room & ~((1u << OUR_WSCALE) - 1) : std::min<uint32_t>(room, 65535);
}

void VirtioNet::send_tcp(const NatFlowKey& key, NatSession& s, uint32_t seq, uint8_t flags,
                         const uint8_t* data, size_t len) {
    bool syn = flags & SYN;
    size_t opts = syn ? 8 : 0;
    std::vector<uint8_t> t(20 + opts + len, 0);
    put16(&t[0], key.dst_port);
    put16(&t[2], key.src_port);
    put32(&t[4], seq);
    put32(&t[8], s.rcv_nxt);
    t[12] = static_cast<uint8_t>(((20 + opts) / 4) << 4);
    t[13] = flags;
    uint32_t win = receive_window(s);
    s.window_closed = win == 0;
    put16(&t[14], static_cast<uint16_t>(syn ? std::min<uint32_t>(win, 65535)
                                            : s.wscale_ok ? win >> OUR_WSCALE : win));
    if (syn) {
        t[20] = 2;
        t[21] = 4;
        put16(&t[22], MTU - 40);
        if (s.wscale_ok) {
            t[24] = 3;
            t[25] = 3;
            t[26] = OUR_WSCALE;
        }
    }
    if (len) std::memcpy(&t[20 + opts], data, len);
    put16(&t[16], l4_checksum(key.dst_ip, key.src_ip, PROTO_TCP, t));
    send_ipv4(s.guest_mac, PROTO_TCP, key.dst_ip, key.src_ip, std::move(t));
}

void VirtioNet::send_reset(const NatFlowKey& key, const uint8_t* mac, uint32_t seq, uint32_t ack, uint8_t flags) {
    NatSession s;
    std::memcpy(s.guest_mac.data(), mac, 6);
    s.rcv_nxt = ack;
    send_tcp(key, s, seq, flags);
}

// Writes buffered guest data to the host socket. Returns false on a dead connection.
bool VirtioNet::flush_to_host(const NatFlowKey& key, NatSession& s) {
    size_t done = 0;
    while (done < s.to_host.size()) {
        ssize_t n = ::send(s.fd, s.to_host.data() + done, s.to_host.size() - done, SEND_FLAGS);
        if (n > 0) { done += static_cast<size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        send_reset(key, s.guest_mac.data(), s.snd_nxt, s.rcv_nxt, RST | ACK);
        return false;
    }
    s.to_host.erase(s.to_host.begin(), s.to_host.begin() + static_cast<ptrdiff_t>(done));
    if (s.guest_fin && s.to_host.empty() && !s.shutdown_done) {
        ::shutdown(s.fd, SHUT_WR);
        s.shutdown_done = true;
    }
    return true;
}

bool VirtioNet::pump_tcp(const NatFlowKey& key, NatSession& s, short revents) {
    auto now = NatSession::Clock::now();
    if (s.state == NatSession::State::Connecting) {
        if (!(revents & (POLLOUT | POLLERR | POLLHUP))) {
            if (now - s.last_used < seconds(30)) return true;
            send_reset(key, s.guest_mac.data(), 0, s.rcv_nxt, RST | ACK);
            return false;
        }
        int err = 0;
        socklen_t el = sizeof(err);
        getsockopt(s.fd, SOL_SOCKET, SO_ERROR, &err, &el);
        if (err) {
            send_reset(key, s.guest_mac.data(), 0, s.rcv_nxt, RST | ACK);
            return false;
        }
        s.state = NatSession::State::Established;
        send_tcp(key, s, s.snd_nxt, SYN | ACK);
        s.snd_una = ++s.snd_nxt;
        s.last_used = s.last_progress = now;
        return true;
    }

    if ((revents & POLLOUT) && !flush_to_host(key, s)) return false;
    if (s.window_closed && receive_window(s) > 0) send_tcp(key, s, s.snd_nxt, ACK);   // window update

    if (!s.host_fin && (revents & (POLLIN | POLLHUP | POLLERR))) {
        uint8_t buf[MTU];
        while (rx_.size() < MAX_RX_FRAMES) {
            uint32_t in_flight = s.snd_nxt - s.snd_una;
            uint32_t limit = std::min<uint32_t>(s.guest_window, TCP_BUFFER);
            if (in_flight >= limit) break;
            ssize_t n = ::recv(s.fd, buf, std::min<size_t>(s.mss, limit - in_flight), 0);
            if (n > 0) {
                if (s.unacked.empty()) s.last_progress = now;
                send_tcp(key, s, s.snd_nxt, ACK | PSH, buf, static_cast<size_t>(n));
                s.unacked.insert(s.unacked.end(), buf, buf + n);
                s.snd_nxt += static_cast<uint32_t>(n);
                s.last_used = now;
            } else if (n == 0) {
                send_tcp(key, s, s.snd_nxt++, FIN | ACK);
                s.host_fin = true;
                s.last_progress = now;
                break;
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            } else {
                send_reset(key, s.guest_mac.data(), s.snd_nxt, s.rcv_nxt, RST | ACK);
                return false;
            }
        }
    }

    // Retransmit the oldest segment if the guest has gone quiet.
    if (s.snd_una != s.snd_nxt && now - s.last_progress > milliseconds(1000)) {
        s.last_progress = now;
        if (!s.unacked.empty())
            send_tcp(key, s, s.snd_una, ACK | PSH, s.unacked.data(), std::min<size_t>(s.mss, s.unacked.size()));
        else if (s.host_fin)
            send_tcp(key, s, s.snd_una, FIN | ACK);
    }
    bool half_closed = s.host_fin || s.guest_fin;
    return !(half_closed && now - s.last_used > seconds(120));
}

void VirtioNet::poll_loop() {
    std::vector<struct pollfd> fds;
    std::vector<NatFlowKey> keys;
    while (running_.load()) {
        fds.assign(1, {wake_fd_[0], POLLIN, 0});
        keys.clear();
        {
            std::lock_guard<std::mutex> lock(mtx_);
            bool backlog = rx_.size() >= MAX_RX_FRAMES;
            for (const auto& [key, s] : nat_) {
                short ev = 0;
                if (key.proto == PROTO_UDP) {
                    if (!backlog) ev = POLLIN;
                } else if (s.state == NatSession::State::Connecting) {
                    ev = POLLOUT;
                } else {
                    if (!s.host_fin && !backlog && s.snd_nxt - s.snd_una < std::min<uint32_t>(s.guest_window, TCP_BUFFER))
                        ev |= POLLIN;
                    if (!s.to_host.empty()) ev |= POLLOUT;
                }
                // fd -1 is skipped by poll(), which avoids spinning on POLLHUP.
                fds.push_back({ev ? s.fd : -1, ev, 0});
                keys.push_back(key);
            }
        }
        ::poll(fds.data(), static_cast<nfds_t>(fds.size()), keys.empty() ? 1000 : 200);
        char drain[64];
        while (::read(wake_fd_[0], drain, sizeof(drain)) > 0) {}
        if (!running_.load()) break;

        std::lock_guard<std::mutex> lock(mtx_);
        auto now = NatSession::Clock::now();
        for (size_t i = 0; i < keys.size(); ++i) {
            auto it = nat_.find(keys[i]);
            if (it == nat_.end()) continue;
            NatSession& s = it->second;
            if (fds[i + 1].fd >= 0 && fds[i + 1].fd != s.fd) continue;   // replaced meanwhile
            short re = fds[i + 1].revents;
            bool keep = true;
            if (keys[i].proto == PROTO_UDP) {
                uint8_t buf[65536];
                ssize_t n;
                while (re && rx_.size() < MAX_RX_FRAMES && (n = ::recv(s.fd, buf, sizeof(buf), 0)) >= 0) {
                    send_udp(s.guest_mac, keys[i].dst_ip, keys[i].dst_port, keys[i].src_ip, keys[i].src_port,
                             buf, static_cast<size_t>(n));
                    s.last_used = now;
                }
                keep = now - s.last_used < seconds(60);
            } else {
                keep = pump_tcp(keys[i], s, re);
            }
            if (!keep) {
                ::close(s.fd);
                nat_.erase(it);
            }
        }
        deliver();
    }
}

}
