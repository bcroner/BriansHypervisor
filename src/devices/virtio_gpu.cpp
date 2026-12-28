#include "bhv/gpu.hpp"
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

struct VirtioGpuCtrlHdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
};

constexpr uint32_t VIRTIO_GPU_CMD_GET_DISPLAY_INFO        = 0x0100;
constexpr uint32_t VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      = 0x0101;
constexpr uint32_t VIRTIO_GPU_CMD_RESOURCE_UNREF          = 0x0102;
constexpr uint32_t VIRTIO_GPU_CMD_SET_SCANOUT             = 0x0103;
constexpr uint32_t VIRTIO_GPU_CMD_RESOURCE_FLUSH          = 0x0104;
constexpr uint32_t VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     = 0x0105;
constexpr uint32_t VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING = 0x0106;

constexpr uint32_t VIRTIO_GPU_RESP_OK_NODATA              = 0x1100;
constexpr uint32_t VIRTIO_GPU_RESP_OK_DISPLAY_INFO        = 0x1101;
}

VirtioGpu::VirtioGpu(uint32_t width, uint32_t height, GuestMemory& mem)
    : width_(width), height_(height), mem_(mem), framebuffer_(width * height, 0xFF101820) {
    for (uint32_t y = 0; y < height_; ++y) {
        for (uint32_t x = 0; x < width_; ++x) {
            uint8_t r = static_cast<uint8_t>((x * 48) / width_);
            uint8_t g = static_cast<uint8_t>((y * 96) / height_);
            uint8_t b = 0x45;
            framebuffer_[y * width_ + x] = 0xFF000000U | (r << 16) | (g << 8) | b;
        }
    }
}

void VirtioGpu::copy_framebuffer(std::vector<uint32_t>& out_pixels) {
    std::lock_guard<std::mutex> lock(fb_mtx_);
    out_pixels = framebuffer_;
}

uint64_t VirtioGpu::read(uint64_t offset) {
    switch (offset) {
        case 0x000: return 0x74726976;
        case 0x004: return 2;
        case 0x008: return 16;
        case 0x00C: return 0x42485600;
        case 0x010: return 0;
        case 0x034: return 64;
        case 0x044: return queue_ready_;
        case 0x060: return interrupt_status_;
        case 0x070: return status_;
        case 0x100: return 0;
        case 0x108: return 1;
        default: return 0;
    }
}

void VirtioGpu::write(uint64_t offset, uint64_t value) {
    switch (offset) {
        case 0x020: driver_features_ = static_cast<uint32_t>(value); break;
        case 0x030: queue_sel_ = static_cast<uint32_t>(value); break;
        case 0x038: queue_num_ = static_cast<uint32_t>(value); break;
        case 0x044: queue_ready_ = static_cast<uint32_t>(value); break;
        case 0x050: process_controlq(); break;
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

void VirtioGpu::process_controlq() {
    if (!queue_ready_ || desc_addr_ < mem_.gpa_base()) return;

    uint8_t* ram = mem_.host_ptr();
    uint64_t base = mem_.gpa_base();

    uint16_t avail_idx = 0;
    std::memcpy(&avail_idx, ram + (avail_addr_ - base) + 2, sizeof(uint16_t));

    while (last_avail_idx_ != avail_idx) {
        uint16_t slot = last_avail_idx_ % queue_num_;
        uint16_t head = 0;
        std::memcpy(&head, ram + (avail_addr_ - base) + 4 + slot * 2, sizeof(uint16_t));

        VirtqDesc d_req{}, d_resp{};
        std::memcpy(&d_req, ram + (desc_addr_ - base) + head * sizeof(VirtqDesc), sizeof(VirtqDesc));
        if (d_req.flags & 1) {
            std::memcpy(&d_resp, ram + (desc_addr_ - base) + d_req.next * sizeof(VirtqDesc), sizeof(VirtqDesc));
        }

        VirtioGpuCtrlHdr hdr{};
        std::memcpy(&hdr, ram + (d_req.addr - base), sizeof(hdr));

        VirtioGpuCtrlHdr resp_hdr{};
        resp_hdr.type = VIRTIO_GPU_RESP_OK_NODATA;
        resp_hdr.fence_id = hdr.fence_id;
        uint32_t resp_len = sizeof(VirtioGpuCtrlHdr);

        if (hdr.type == VIRTIO_GPU_CMD_GET_DISPLAY_INFO && d_resp.len >= 48) {
            resp_hdr.type = VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
            uint32_t disp[6] = {0, 0, width_, height_, 1, 0};
            std::memcpy(ram + (d_resp.addr - base) + sizeof(VirtioGpuCtrlHdr), disp, sizeof(disp));
            resp_len = sizeof(VirtioGpuCtrlHdr) + sizeof(disp);
        } else if (hdr.type == VIRTIO_GPU_CMD_RESOURCE_CREATE_2D && d_req.len >= 40) {
            uint32_t args[4] = {0};
            std::memcpy(args, ram + (d_req.addr - base) + 24, sizeof(args));
            GpuResource2D res{};
            res.format = args[1];
            res.width = args[2];
            res.height = args[3];
            resources_[args[0]] = res;
        } else if (hdr.type == VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING && d_req.len >= 48) {
            uint32_t res_id = 0;
            uint64_t addr = 0;
            uint32_t len = 0;
            std::memcpy(&res_id, ram + (d_req.addr - base) + 24, 4);
            std::memcpy(&addr, ram + (d_req.addr - base) + 32, 8);
            std::memcpy(&len, ram + (d_req.addr - base) + 40, 4);
            resources_[res_id].backing_gpa = addr;
            resources_[res_id].backing_len = len;
        } else if (hdr.type == VIRTIO_GPU_CMD_SET_SCANOUT && d_req.len >= 48) {
            uint32_t res_id = 0;
            std::memcpy(&res_id, ram + (d_req.addr - base) + 44, 4);
            active_scanout_res_ = res_id;
        } else if (hdr.type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D || hdr.type == VIRTIO_GPU_CMD_RESOURCE_FLUSH) {
            auto it = resources_.find(active_scanout_res_);
            if (it != resources_.end() && it->second.backing_gpa >= base) {
                std::lock_guard<std::mutex> lock(fb_mtx_);
                size_t copy_bytes = std::min<size_t>(
                    framebuffer_.size() * 4,
                    it->second.backing_len
                );
                std::memcpy(framebuffer_.data(), ram + (it->second.backing_gpa - base), copy_bytes);
            }
        }

        if (d_resp.addr >= base && d_resp.len >= sizeof(VirtioGpuCtrlHdr)) {
            std::memcpy(ram + (d_resp.addr - base), &resp_hdr, sizeof(VirtioGpuCtrlHdr));
        }

        uint16_t used_idx = 0;
        std::memcpy(&used_idx, ram + (used_addr_ - base) + 2, sizeof(uint16_t));
        uint16_t used_slot = used_idx % queue_num_;
        uint32_t elem_id = head;
        std::memcpy(ram + (used_addr_ - base) + 4 + used_slot * 8, &elem_id, 4);
        std::memcpy(ram + (used_addr_ - base) + 4 + used_slot * 8 + 4, &resp_len, 4);
        used_idx++;
        std::memcpy(ram + (used_addr_ - base) + 2, &used_idx, 2);

        last_avail_idx_++;
    }
    interrupt_status_ |= 1;
}

#ifndef __APPLE__
void run_gui_window(VirtioGpu& gpu, std::atomic<bool>& vm_running) {
    (void)gpu;
    (void)vm_running;
}
#endif

}
