#include "bhv/net_input.hpp"
#include <cstring>
#include <algorithm>
#include <chrono>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

namespace bhv {

namespace {
struct VirtqDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct VirtioNetHdr {
    uint8_t flags;
    uint8_t gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
    uint16_t num_buffers;
};

constexpr uint8_t GW_MAC[6]     = {0x52, 0x54, 0x00, 0x12, 0x34, 0x02};
constexpr uint32_t GUEST_IP     = 0x0A00020F;
constexpr uint32_t GW_IP        = 0x0A000202;
constexpr uint32_t DNS_IP       = 0x0A000203;
constexpr uint32_t UPSTREAM_DNS = 0x01010101;

uint16_t read_be16(const uint8_t* p) {
    return (static_cast<uint16_t>(p[0]) << 8) | p[1];
}

uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

void write_be16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

void write_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

uint16_t inet_checksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2) {
        sum += read_be16(data + i);
    }
    if (len & 1) {
        sum += static_cast<uint16_t>(data[len - 1]) << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
}

uint16_t transport_checksum(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                            const uint8_t* seg, size_t seg_len) {
    uint32_t sum = 0;
    sum += (src_ip >> 16) & 0xFFFF;
    sum += src_ip & 0xFFFF;
    sum += (dst_ip >> 16) & 0xFFFF;
    sum += dst_ip & 0xFFFF;
    sum += proto;
    sum += static_cast<uint16_t>(seg_len);

    for (size_t i = 0; i + 1 < seg_len; i += 2) {
        sum += read_be16(seg + i);
    }
    if (seg_len & 1) {
        sum += static_cast<uint16_t>(seg[seg_len - 1]) << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
}
}

VirtioNet::VirtioNet(GuestMemory& mem) : mem_(mem) {
    poller_thread_ = std::thread([this]() {
        while (poller_running_.load()) {
            poll_host_sockets();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
}

VirtioNet::~VirtioNet() {
    poller_running_.store(false);
    if (poller_thread_.joinable()) poller_thread_.join();
    std::lock_guard<std::mutex> lock(net_mtx_);
    for (auto& kv : nat_table_) {
        if (kv.second.sock_fd >= 0) close(kv.second.sock_fd);
    }
}

uint64_t VirtioNet::read(uint64_t offset) {
    switch (offset) {
        case 0x000: return 0x74726976;
        case 0x004: return 2;
        case 0x008: return 1;
        case 0x00C: return 0x42485600;
        case 0x010: return (1 << 5);
        case 0x034: return 128;
        case 0x044: return (queue_sel_ < 2) ? queue_ready_[queue_sel_] : 0;
        case 0x060: return interrupt_status_;
        case 0x070: return status_;
        case 0x100: return mac_[0] | (mac_[1] << 8) | (mac_[2] << 16) | (mac_[3] << 24);
        case 0x104: return mac_[4] | (mac_[5] << 8) | (1 << 16);
        default: return 0;
    }
}

void VirtioNet::write(uint64_t offset, uint64_t value) {
    uint32_t q = (queue_sel_ < 2) ? queue_sel_ : 0;
    switch (offset) {
        case 0x020: driver_features_ = static_cast<uint32_t>(value); break;
        case 0x030: queue_sel_ = static_cast<uint32_t>(value); break;
        case 0x038: queue_num_ = static_cast<uint32_t>(value); break;
        case 0x044:
            queue_ready_[q] = static_cast<uint32_t>(value);
            if (q == 0 && queue_ready_[0]) {
                std::lock_guard<std::mutex> lock(net_mtx_);
                process_rx_queue();
            }
            break;
        case 0x050:
            if (value == 0) {
                std::lock_guard<std::mutex> lock(net_mtx_);
                process_rx_queue();
            } else if (value == 1) {
                process_tx_queue();
            }
            break;
        case 0x064: interrupt_status_ &= ~static_cast<uint32_t>(value); break;
        case 0x070:
            status_ = static_cast<uint32_t>(value);
            if (status_ == 0) {
                last_avail_idx_[0] = last_avail_idx_[1] = 0;
                queue_ready_[0] = queue_ready_[1] = 0;
            }
            break;
        case 0x080: desc_addr_[q] = (desc_addr_[q] & 0xFFFFFFFF00000000ULL) | (value & 0xFFFFFFFFULL); break;
        case 0x084: desc_addr_[q] = (desc_addr_[q] & 0x00000000FFFFFFFFULL) | (value << 32); break;
        case 0x090: avail_addr_[q] = (avail_addr_[q] & 0xFFFFFFFF00000000ULL) | (value & 0xFFFFFFFFULL); break;
        case 0x094: avail_addr_[q] = (avail_addr_[q] & 0x00000000FFFFFFFFULL) | (value << 32); break;
        case 0x0A0: used_addr_[q] = (used_addr_[q] & 0xFFFFFFFF00000000ULL) | (value & 0xFFFFFFFFULL); break;
        case 0x0A4: used_addr_[q] = (used_addr_[q] & 0x00000000FFFFFFFFULL) | (value << 32); break;
        default: break;
    }
}

void VirtioNet::process_tx_queue() {
    if (!queue_ready_[1] || desc_addr_[1] < mem_.gpa_base()) return;

    uint8_t* ram = mem_.host_ptr();
    uint64_t base = mem_.gpa_base();

    uint16_t avail_idx = 0;
    std::memcpy(&avail_idx, ram + (avail_addr_[1] - base) + 2, sizeof(uint16_t));

    while (last_avail_idx_[1] != avail_idx) {
        uint16_t slot = last_avail_idx_[1] % queue_num_;
        uint16_t head = 0;
        std::memcpy(&head, ram + (avail_addr_[1] - base) + 4 + slot * 2, sizeof(uint16_t));

        std::vector<uint8_t> frame;
        uint16_t curr = head;
        while (true) {
            VirtqDesc d{};
            std::memcpy(&d, ram + (desc_addr_[1] - base) + curr * sizeof(VirtqDesc), sizeof(VirtqDesc));
            if (d.addr >= base) {
                frame.insert(frame.end(), ram + (d.addr - base), ram + (d.addr - base) + d.len);
            }
            if (!(d.flags & 1)) break;
            curr = d.next;
        }

        if (frame.size() > sizeof(VirtioNetHdr)) {
            handle_guest_frame(frame.data() + sizeof(VirtioNetHdr), frame.size() - sizeof(VirtioNetHdr));
        }

        uint16_t used_idx = 0;
        std::memcpy(&used_idx, ram + (used_addr_[1] - base) + 2, sizeof(uint16_t));
        uint16_t used_slot = used_idx % queue_num_;
        uint32_t elem_id = head;
        uint32_t zero = 0;
        std::memcpy(ram + (used_addr_[1] - base) + 4 + used_slot * 8, &elem_id, 4);
        std::memcpy(ram + (used_addr_[1] - base) + 4 + used_slot * 8 + 4, &zero, 4);
        used_idx++;
        std::memcpy(ram + (used_addr_[1] - base) + 2, &used_idx, 2);

        last_avail_idx_[1]++;
    }
    interrupt_status_ |= 1;
    std::lock_guard<std::mutex> lock(net_mtx_);
    process_rx_queue();
}

void VirtioNet::handle_guest_frame(const uint8_t* eth, size_t len) {
    if (len < 14) return;
    uint16_t ethertype = read_be16(eth + 12);

    if (ethertype == 0x0806 && len >= 42) {
        if (read_be16(eth + 20) == 1) {
            std::vector<uint8_t> reply(42, 0);
            std::memcpy(reply.data(), eth + 6, 6);
            std::memcpy(reply.data() + 6, GW_MAC, 6);
            write_be16(reply.data() + 12, 0x0806);
            write_be16(reply.data() + 14, 1);
            write_be16(reply.data() + 16, 0x0800);
            reply[18] = 6; reply[19] = 4;
            write_be16(reply.data() + 20, 2);
            std::memcpy(reply.data() + 22, GW_MAC, 6);
            std::memcpy(reply.data() + 28, eth + 38, 4);
            std::memcpy(reply.data() + 32, eth + 22, 6);
            std::memcpy(reply.data() + 38, eth + 28, 4);

            std::lock_guard<std::mutex> lock(net_mtx_);
            rx_packets_.push_back(std::move(reply));
        }
        return;
    }

    if (ethertype == 0x0800 && len >= 34) {
        uint8_t ihl = (eth[14] & 0x0F) * 4;
        if (ihl < 20 || len < static_cast<size_t>(14 + ihl)) return;
        uint8_t proto = eth[23];

        if (proto == 1 && len >= static_cast<size_t>(14 + ihl + 8) && eth[14 + ihl] == 8) {
            std::vector<uint8_t> pong(eth, eth + len);
            std::memcpy(pong.data(), eth + 6, 6);
            std::memcpy(pong.data() + 6, GW_MAC, 6);
            std::memcpy(pong.data() + 26, eth + 30, 4);
            std::memcpy(pong.data() + 30, eth + 26, 4);
            pong[24] = 0; pong[25] = 0;
            write_be16(pong.data() + 24, inet_checksum(pong.data() + 14, ihl));

            size_t icmp_off = 14 + ihl;
            pong[icmp_off] = 0;
            pong[icmp_off + 2] = 0; pong[icmp_off + 3] = 0;
            write_be16(pong.data() + icmp_off + 2, inet_checksum(pong.data() + icmp_off, len - icmp_off));

            std::lock_guard<std::mutex> lock(net_mtx_);
            rx_packets_.push_back(std::move(pong));
        } else if (proto == 17) {
            handle_udp_nat(eth, len, ihl);
        } else if (proto == 6) {
            handle_tcp_nat(eth, len, ihl);
        }
    }
}

void VirtioNet::handle_dhcp(const uint8_t* eth, size_t len, uint8_t ihl) {
    size_t bootp_off = 14 + ihl + 8;
    if (len < bootp_off + 240) return;

    const uint8_t* bootp = eth + bootp_off;
    uint8_t msg_type = 0;
    size_t opt_idx = 240;
    while (bootp_off + opt_idx < len) {
        uint8_t code = bootp[opt_idx++];
        if (code == 255) break;
        if (code == 0) continue;
        if (bootp_off + opt_idx >= len) break;
        uint8_t olen = bootp[opt_idx++];
        if (code == 53 && olen >= 1 && bootp_off + opt_idx < len) {
            msg_type = bootp[opt_idx];
        }
        opt_idx += olen;
    }

    uint8_t reply_type = (msg_type == 1) ? 2 : (msg_type == 3 ? 5 : 0);
    if (reply_type == 0) return;

    std::vector<uint8_t> dhcp(300, 0);
    dhcp[0] = 2;
    dhcp[1] = 1;
    dhcp[2] = 6;
    std::memcpy(dhcp.data() + 4, bootp + 4, 4);
    write_be32(dhcp.data() + 16, GUEST_IP);
    write_be32(dhcp.data() + 20, GW_IP);
    std::memcpy(dhcp.data() + 28, bootp + 28, 16);
    write_be32(dhcp.data() + 236, 0x63825363);

    size_t p = 240;
    dhcp[p++] = 53; dhcp[p++] = 1; dhcp[p++] = reply_type;
    dhcp[p++] = 54; dhcp[p++] = 4; write_be32(dhcp.data() + p, GW_IP); p += 4;
    dhcp[p++] = 51; dhcp[p++] = 4; write_be32(dhcp.data() + p, 86400); p += 4;
    dhcp[p++] = 1;  dhcp[p++] = 4; write_be32(dhcp.data() + p, 0xFFFFFF00); p += 4;
    dhcp[p++] = 3;  dhcp[p++] = 4; write_be32(dhcp.data() + p, GW_IP); p += 4;
    dhcp[p++] = 6;  dhcp[p++] = 4; write_be32(dhcp.data() + p, DNS_IP); p += 4;
    dhcp[p++] = 255;

    std::lock_guard<std::mutex> lock(net_mtx_);
    enqueue_ipv4_udp(eth + 6, GW_IP, 67, GUEST_IP, 68, dhcp.data(), p);
}

void VirtioNet::handle_udp_nat(const uint8_t* eth, size_t len, uint8_t ihl) {
    size_t udp_off = 14 + ihl;
    if (len < udp_off + 8) return;

    uint32_t src_ip = read_be32(eth + 26);
    uint32_t dst_ip = read_be32(eth + 30);
    uint16_t src_port = read_be16(eth + udp_off);
    uint16_t dst_port = read_be16(eth + udp_off + 2);

    if (dst_port == 67) {
        handle_dhcp(eth, len, ihl);
        return;
    }

    const uint8_t* payload = eth + udp_off + 8;
    size_t payload_len = len - (udp_off + 8);

    NatFlowKey key{17, src_ip, src_port, dst_ip, dst_port};
    int fd = -1;
    {
        std::lock_guard<std::mutex> lock(net_mtx_);
        auto& sess = nat_table_[key];
        if (sess.sock_fd < 0) {
            sess.sock_fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (sess.sock_fd < 0) return;
            int flags = fcntl(sess.sock_fd, F_GETFL, 0);
            fcntl(sess.sock_fd, F_SETFL, flags | O_NONBLOCK);
            std::memcpy(sess.guest_mac, eth + 6, 6);
        }
        fd = sess.sock_fd;
    }

    uint32_t real_dst_ip = (dst_ip == DNS_IP) ? UPSTREAM_DNS : dst_ip;
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = htonl(real_dst_ip);
    dest.sin_port = htons(dst_port);
    ssize_t sent = ::sendto(fd, payload, payload_len, 0,
                            reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
    (void)sent;
}

void VirtioNet::handle_tcp_nat(const uint8_t* eth, size_t len, uint8_t ihl) {
    size_t tcp_off = 14 + ihl;
    if (len < tcp_off + 20) return;

    uint32_t src_ip = read_be32(eth + 26);
    uint32_t dst_ip = read_be32(eth + 30);
    uint16_t src_port = read_be16(eth + tcp_off);
    uint16_t dst_port = read_be16(eth + tcp_off + 2);
    uint32_t seq = read_be32(eth + tcp_off + 4);
    uint8_t data_off = ((eth[tcp_off + 12] >> 4) & 0x0F) * 4;
    uint8_t flags = eth[tcp_off + 13];

    if (len < tcp_off + data_off) return;
    const uint8_t* payload = eth + tcp_off + data_off;
    size_t payload_len = len - (tcp_off + data_off);

    NatFlowKey key{6, src_ip, src_port, dst_ip, dst_port};
    std::lock_guard<std::mutex> lock(net_mtx_);

    if (flags & 0x04) {
        auto it = nat_table_.find(key);
        if (it != nat_table_.end()) {
            if (it->second.sock_fd >= 0) close(it->second.sock_fd);
            nat_table_.erase(it);
        }
        return;
    }

    if (flags & 0x02) {
        auto& sess = nat_table_[key];
        if (sess.sock_fd >= 0) close(sess.sock_fd);
        sess.sock_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (sess.sock_fd < 0) return;

        int sflags = fcntl(sess.sock_fd, F_GETFL, 0);
        fcntl(sess.sock_fd, F_SETFL, sflags | O_NONBLOCK);
        std::memcpy(sess.guest_mac, eth + 6, 6);
        sess.guest_seq = seq + 1;
        sess.host_seq = 0x20000000;
        sess.tcp_connected = false;
        sess.fin_sent = false;

        sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_addr.s_addr = htonl(dst_ip);
        dest.sin_port = htons(dst_port);
        int rc = ::connect(sess.sock_fd, reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
        if (rc == 0 || errno == EINPROGRESS) {
            sess.tcp_connected = true;
            enqueue_ipv4_tcp(sess.guest_mac, dst_ip, dst_port, src_ip, src_port,
                             sess.host_seq, sess.guest_seq, 0x12, nullptr, 0);
            sess.host_seq++;
        } else {
            enqueue_ipv4_tcp(sess.guest_mac, dst_ip, dst_port, src_ip, src_port,
                             0, seq + 1, 0x14, nullptr, 0);
            close(sess.sock_fd);
            nat_table_.erase(key);
        }
        return;
    }

    auto it = nat_table_.find(key);
    if (it == nat_table_.end()) return;
    NatSession& sess = it->second;

    if (payload_len > 0 && sess.sock_fd >= 0) {
        ssize_t n = ::send(sess.sock_fd, payload, payload_len, 0);
        if (n > 0) {
            sess.guest_seq += static_cast<uint32_t>(n);
            enqueue_ipv4_tcp(sess.guest_mac, dst_ip, dst_port, src_ip, src_port,
                             sess.host_seq, sess.guest_seq, 0x10, nullptr, 0);
        }
    }

    if (flags & 0x01) {
        sess.guest_seq++;
        enqueue_ipv4_tcp(sess.guest_mac, dst_ip, dst_port, src_ip, src_port,
                         sess.host_seq, sess.guest_seq, 0x11, nullptr, 0);
        sess.host_seq++;
        if (sess.sock_fd >= 0) close(sess.sock_fd);
        nat_table_.erase(it);
    }
}

void VirtioNet::poll_host_sockets() {
    std::lock_guard<std::mutex> lock(net_mtx_);
    uint8_t buf[1460];
    bool queued_any = false;

    for (auto it = nat_table_.begin(); it != nat_table_.end();) {
        const NatFlowKey& key = it->first;
        NatSession& sess = it->second;
        if (sess.sock_fd < 0) {
            it = nat_table_.erase(it);
            continue;
        }

        if (key.proto == 17) {
            ssize_t n = ::recv(sess.sock_fd, buf, sizeof(buf), 0);
            if (n > 0) {
                enqueue_ipv4_udp(sess.guest_mac, key.dst_ip, key.dst_port,
                                 key.src_ip, key.src_port, buf, static_cast<size_t>(n));
                queued_any = true;
            }
            ++it;
        } else if (key.proto == 6) {
            ssize_t n = ::recv(sess.sock_fd, buf, sizeof(buf), 0);
            if (n > 0) {
                enqueue_ipv4_tcp(sess.guest_mac, key.dst_ip, key.dst_port,
                                 key.src_ip, key.src_port, sess.host_seq, sess.guest_seq,
                                 0x18, buf, static_cast<size_t>(n));
                sess.host_seq += static_cast<uint32_t>(n);
                queued_any = true;
                ++it;
            } else if (n == 0 && !sess.fin_sent) {
                enqueue_ipv4_tcp(sess.guest_mac, key.dst_ip, key.dst_port,
                                 key.src_ip, key.src_port, sess.host_seq, sess.guest_seq,
                                 0x11, nullptr, 0);
                sess.host_seq++;
                sess.fin_sent = true;
                close(sess.sock_fd);
                it = nat_table_.erase(it);
                queued_any = true;
            } else {
                ++it;
            }
        } else {
            ++it;
        }
    }

    if (queued_any) {
        process_rx_queue();
    }
}

void VirtioNet::enqueue_ipv4_udp(const uint8_t dst_mac[6], uint32_t src_ip, uint16_t src_port,
                                 uint32_t dst_ip, uint16_t dst_port,
                                 const uint8_t* payload, size_t payload_len) {
    uint16_t udp_len = static_cast<uint16_t>(8 + payload_len);
    uint16_t ip_len = static_cast<uint16_t>(20 + udp_len);
    std::vector<uint8_t> pkt(14 + ip_len, 0);

    std::memcpy(pkt.data(), dst_mac, 6);
    std::memcpy(pkt.data() + 6, GW_MAC, 6);
    write_be16(pkt.data() + 12, 0x0800);

    uint8_t* ip = pkt.data() + 14;
    ip[0] = 0x45;
    write_be16(ip + 2, ip_len);
    ip[8] = 64;
    ip[9] = 17;
    write_be32(ip + 12, src_ip);
    write_be32(ip + 16, dst_ip);
    write_be16(ip + 10, inet_checksum(ip, 20));

    uint8_t* udp = ip + 20;
    write_be16(udp, src_port);
    write_be16(udp + 2, dst_port);
    write_be16(udp + 4, udp_len);
    if (payload_len > 0) std::memcpy(udp + 8, payload, payload_len);
    write_be16(udp + 6, transport_checksum(src_ip, dst_ip, 17, udp, udp_len));

    rx_packets_.push_back(std::move(pkt));
}

void VirtioNet::enqueue_ipv4_tcp(const uint8_t dst_mac[6], uint32_t src_ip, uint16_t src_port,
                                 uint32_t dst_ip, uint16_t dst_port, uint32_t seq, uint32_t ack,
                                 uint8_t flags, const uint8_t* payload, size_t payload_len) {
    uint16_t tcp_len = static_cast<uint16_t>(20 + payload_len);
    uint16_t ip_len = static_cast<uint16_t>(20 + tcp_len);
    std::vector<uint8_t> pkt(14 + ip_len, 0);

    std::memcpy(pkt.data(), dst_mac, 6);
    std::memcpy(pkt.data() + 6, GW_MAC, 6);
    write_be16(pkt.data() + 12, 0x0800);

    uint8_t* ip = pkt.data() + 14;
    ip[0] = 0x45;
    write_be16(ip + 2, ip_len);
    ip[8] = 64;
    ip[9] = 6;
    write_be32(ip + 12, src_ip);
    write_be32(ip + 16, dst_ip);
    write_be16(ip + 10, inet_checksum(ip, 20));

    uint8_t* tcp = ip + 20;
    write_be16(tcp, src_port);
    write_be16(tcp + 2, dst_port);
    write_be32(tcp + 4, seq);
    write_be32(tcp + 8, ack);
    tcp[12] = (5 << 4);
    tcp[13] = flags;
    write_be16(tcp + 14, 65535);
    if (payload_len > 0) std::memcpy(tcp + 20, payload, payload_len);
    write_be16(tcp + 16, transport_checksum(src_ip, dst_ip, 6, tcp, tcp_len));

    rx_packets_.push_back(std::move(pkt));
}

void VirtioNet::process_rx_queue() {
    if (!queue_ready_[0] || desc_addr_[0] < mem_.gpa_base() || rx_packets_.empty()) return;

    uint8_t* ram = mem_.host_ptr();
    uint64_t base = mem_.gpa_base();

    uint16_t avail_idx = 0;
    std::memcpy(&avail_idx, ram + (avail_addr_[0] - base) + 2, sizeof(uint16_t));

    while (!rx_packets_.empty() && last_avail_idx_[0] != avail_idx) {
        uint16_t slot = last_avail_idx_[0] % queue_num_;
        uint16_t head = 0;
        std::memcpy(&head, ram + (avail_addr_[0] - base) + 4 + slot * 2, sizeof(uint16_t));

        VirtqDesc d{};
        std::memcpy(&d, ram + (desc_addr_[0] - base) + head * sizeof(VirtqDesc), sizeof(VirtqDesc));

        auto pkt = std::move(rx_packets_.front());
        rx_packets_.pop_front();

        VirtioNetHdr nhdr{};
        nhdr.num_buffers = 1;
        size_t total_len = sizeof(VirtioNetHdr) + pkt.size();
        if (d.addr >= base && d.len >= total_len) {
            std::memcpy(ram + (d.addr - base), &nhdr, sizeof(VirtioNetHdr));
            std::memcpy(ram + (d.addr - base) + sizeof(VirtioNetHdr), pkt.data(), pkt.size());

            uint16_t used_idx = 0;
            std::memcpy(&used_idx, ram + (used_addr_[0] - base) + 2, sizeof(uint16_t));
            uint16_t used_slot = used_idx % queue_num_;
            uint32_t elem_id = head;
            uint32_t written = static_cast<uint32_t>(total_len);
            std::memcpy(ram + (used_addr_[0] - base) + 4 + used_slot * 8, &elem_id, 4);
            std::memcpy(ram + (used_addr_[0] - base) + 4 + used_slot * 8 + 4, &written, 4);
            used_idx++;
            std::memcpy(ram + (used_addr_[0] - base) + 2, &used_idx, 2);
            interrupt_status_ |= 1;
        }
        last_avail_idx_[0]++;
    }
}

}
