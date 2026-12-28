#include "bhv/net_input.hpp"
#include <cstring>
#include <algorithm>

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

uint16_t inet_checksum(const uint8_t* data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2) {
        sum += (static_cast<uint16_t>(data[i]) << 8) | data[i + 1];
    }
    if (len & 1) {
        sum += static_cast<uint16_t>(data[len - 1]) << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum);
}
}

VirtioNet::VirtioNet(GuestMemory& mem) : mem_(mem) {}

uint64_t VirtioNet::read(uint64_t offset) {
    switch (offset) {
        case 0x000: return 0x74726976;
        case 0x004: return 2;
        case 0x008: return 1; // VirtIO Device ID 1 = Network Card
        case 0x00C: return 0x42485600;
        case 0x010: return (1 << 5); // VIRTIO_NET_F_MAC
        case 0x034: return 128;
        case 0x044: return (queue_sel_ < 2) ? queue_ready_[queue_sel_] : 0;
        case 0x060: return interrupt_status_;
        case 0x070: return status_;
        case 0x100: return mac_[0] | (mac_[1] << 8) | (mac_[2] << 16) | (mac_[3] << 24);
        case 0x104: return mac_[4] | (mac_[5] << 8) | (1 << 16); // MAC + Link Up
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
            if (q == 0 && queue_ready_[0]) process_rx_queue();
            break;
        case 0x050:
            if (value == 0) process_rx_queue();
            else if (value == 1) process_tx_queue();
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
    process_rx_queue();
}

void VirtioNet::handle_guest_frame(const uint8_t* eth, size_t len) {
    if (len < 14) return;
    uint16_t ethertype = (static_cast<uint16_t>(eth[12]) << 8) | eth[13];
    const uint8_t gw_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x02};

    if (ethertype == 0x0806 && len >= 42) { // ARP Request -> Reply as Virtual Gateway
        uint16_t oper = (static_cast<uint16_t>(eth[20]) << 8) | eth[21];
        if (oper == 1) {
            std::vector<uint8_t> reply(42, 0);
            std::memcpy(reply.data(), eth + 6, 6);
            std::memcpy(reply.data() + 6, gw_mac, 6);
            reply[12] = 0x08; reply[13] = 0x06;
            reply[14] = 0x00; reply[15] = 0x01;
            reply[16] = 0x08; reply[17] = 0x00;
            reply[18] = 6; reply[19] = 4;
            reply[20] = 0x00; reply[21] = 0x02; // ARP Reply
            std::memcpy(reply.data() + 22, gw_mac, 6);
            std::memcpy(reply.data() + 28, eth + 38, 4);
            std::memcpy(reply.data() + 32, eth + 22, 6);
            std::memcpy(reply.data() + 38, eth + 28, 4);

            std::lock_guard<std::mutex> lock(net_mtx_);
            rx_packets_.push_back(std::move(reply));
        }
    } else if (ethertype == 0x0800 && len >= 42) { // IPv4 ICMP Echo Request -> Echo Reply
        uint8_t proto = eth[23];
        uint8_t ihl = (eth[14] & 0x0F) * 4;
        if (proto == 1 && len >= static_cast<size_t>(14 + ihl + 8) && eth[14 + ihl] == 8) {
            std::vector<uint8_t> pong(eth, eth + len);
            std::memcpy(pong.data(), eth + 6, 6);
            std::memcpy(pong.data() + 6, gw_mac, 6);
            std::memcpy(pong.data() + 26, eth + 30, 4);
            std::memcpy(pong.data() + 30, eth + 26, 4);
            pong[24] = 0; pong[25] = 0;
            uint16_t ip_csum = inet_checksum(pong.data() + 14, ihl);
            pong[24] = ip_csum >> 8; pong[25] = ip_csum & 0xFF;

            size_t icmp_off = 14 + ihl;
            pong[icmp_off] = 0; // Echo Reply
            pong[icmp_off + 2] = 0; pong[icmp_off + 3] = 0;
            uint16_t icmp_csum = inet_checksum(pong.data() + icmp_off, len - icmp_off);
            pong[icmp_off + 2] = icmp_csum >> 8;
            pong[icmp_off + 3] = icmp_csum & 0xFF;

            std::lock_guard<std::mutex> lock(net_mtx_);
            rx_packets_.push_back(std::move(pong));
        }
    }
}

void VirtioNet::process_rx_queue() {
    std::lock_guard<std::mutex> lock(net_mtx_);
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
