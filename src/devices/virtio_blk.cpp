#include "bhv/devices.hpp"
#include <cstring>
#include <stdexcept>

namespace bhv {

namespace {
struct VirtqDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct VirtioBlkReqHeader {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};
} // namespace

VirtioBlk::VirtioBlk(const std::string& image_path, GuestMemory& mem) : mem_(mem) {
    disk_.open(image_path, std::ios::in | std::ios::out | std::ios::binary | std::ios::ate);
    if (!disk_) {
        throw std::runtime_error("[BHV VirtIO-blk] Failed to open disk image: " + image_path);
    }
    uint64_t bytes = static_cast<uint64_t>(disk_.tellg());
    capacity_sectors_ = bytes / 512;
    disk_.seekg(0, std::ios::beg);
}

VirtioBlk::~VirtioBlk() {
    if (disk_.is_open()) disk_.close();
}

uint64_t VirtioBlk::read(uint64_t offset) {
    switch (offset) {
        case 0x000: return 0x74726976; // Magic "virt"
        case 0x004: return 2;          // VirtIO MMIO v2
        case 0x008: return 2;          // Device ID 2 = Block device
        case 0x00C: return 0x42485600; // Vendor ID ("BHV\0")
        case 0x010: return 0;          // Device features
        case 0x034: return 128;        // QueueNumMax
        case 0x044: return queue_ready_;
        case 0x060: return interrupt_status_;
        case 0x070: return status_;
        case 0x100: return capacity_sectors_ & 0xFFFFFFFFULL;
        case 0x104: return (capacity_sectors_ >> 32) & 0xFFFFFFFFULL;
        default: return 0;
    }
}

void VirtioBlk::write(uint64_t offset, uint64_t value) {
    switch (offset) {
        case 0x020: driver_features_ = static_cast<uint32_t>(value); break;
        case 0x030: queue_sel_ = static_cast<uint32_t>(value); break;
        case 0x038: queue_num_ = static_cast<uint32_t>(value); break;
        case 0x044: queue_ready_ = static_cast<uint32_t>(value); break;
        case 0x050: process_queue(); break; // QueueNotify
        case 0x064: interrupt_status_ &= ~static_cast<uint32_t>(value); break;
        case 0x070:
            status_ = static_cast<uint32_t>(value);
            if (status_ == 0) { last_avail_idx_ = 0; queue_ready_ = 0; }
            break;
        case 0x080: desc_addr_ = (desc_addr_ & 0xFFFFFFFF00000000ULL) | (value & 0xFFFFFFFFULL); break;
        case 0x084: desc_addr_ = (desc_addr_ & 0x00000000FFFFFFFFULL) | (value << 32); break;
        case 0x090: avail_addr_ = (avail_addr_ & 0xFFFFFFFF00000000ULL) | (value & 0xFFFFFFFFULL); break;
        case 0x094: avail_addr_ = (avail_addr_ & 0x00000000FFFFFFFFULL) | (value << 32); break;
        case 0x0A0: used_addr_ = (used_addr_ & 0xFFFFFFFF00000000ULL) | (value & 0xFFFFFFFFULL); break;
        case 0x0A4: used_addr_ = (used_addr_ & 0x00000000FFFFFFFFULL) | (value << 32); break;
        default: break;
    }
}

void VirtioBlk::process_queue() {
    if (!queue_ready_ || desc_addr_ < mem_.gpa_base() || avail_addr_ < mem_.gpa_base() || used_addr_ < mem_.gpa_base()) {
        return;
    }

    uint8_t* ram = mem_.host_ptr();
    uint64_t base = mem_.gpa_base();

    uint16_t avail_idx = 0;
    std::memcpy(&avail_idx, ram + (avail_addr_ - base) + 2, sizeof(uint16_t));

    while (last_avail_idx_ != avail_idx) {
        uint16_t ring_slot = last_avail_idx_ % queue_num_;
        uint16_t head_desc = 0;
        std::memcpy(&head_desc, ram + (avail_addr_ - base) + 4 + ring_slot * 2, sizeof(uint16_t));

        VirtqDesc d0{}, d1{}, d2{};
        std::memcpy(&d0, ram + (desc_addr_ - base) + head_desc * sizeof(VirtqDesc), sizeof(VirtqDesc));
        std::memcpy(&d1, ram + (desc_addr_ - base) + d0.next * sizeof(VirtqDesc), sizeof(VirtqDesc));
        std::memcpy(&d2, ram + (desc_addr_ - base) + d1.next * sizeof(VirtqDesc), sizeof(VirtqDesc));

        VirtioBlkReqHeader req{};
        std::memcpy(&req, ram + (d0.addr - base), sizeof(req));

        uint8_t status_byte = 0; // VIRTIO_BLK_S_OK
        uint32_t total_written = 1;

        if (req.type == 0) { // VIRTIO_BLK_T_IN (Read from disk to guest RAM)
            disk_.seekg(req.sector * 512, std::ios::beg);
            disk_.read(reinterpret_cast<char*>(ram + (d1.addr - base)), d1.len);
            total_written += d1.len;
        } else if (req.type == 1) { // VIRTIO_BLK_T_OUT (Write from guest RAM to disk)
            disk_.seekp(req.sector * 512, std::ios::beg);
            disk_.write(reinterpret_cast<const char*>(ram + (d1.addr - base)), d1.len);
            disk_.flush();
        } else {
            status_byte = 2; // UNSUPP
        }

        ram[d2.addr - base] = status_byte;

        uint16_t used_idx = 0;
        std::memcpy(&used_idx, ram + (used_addr_ - base) + 2, sizeof(uint16_t));
        uint16_t used_slot = used_idx % queue_num_;
        uint32_t elem_id = head_desc;
        std::memcpy(ram + (used_addr_ - base) + 4 + used_slot * 8, &elem_id, sizeof(uint32_t));
        std::memcpy(ram + (used_addr_ - base) + 4 + used_slot * 8 + 4, &total_written, sizeof(uint32_t));
        used_idx++;
        std::memcpy(ram + (used_addr_ - base) + 2, &used_idx, sizeof(uint16_t));

        last_avail_idx_++;
    }
    interrupt_status_ |= 1;
}

} // namespace bhv
