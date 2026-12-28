#pragma once
#include "bhv/memory.hpp"
#include "bhv/net_input.hpp"
#include <cstdint>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <atomic>

namespace bhv {

struct GpuResource2D {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    uint64_t backing_gpa = 0;
    uint32_t backing_len = 0;
};

class VirtioGpu {
public:
    static constexpr uint64_t MMIO_BASE = 0x0B000000;
    static constexpr uint64_t MMIO_SIZE = 0x1000;

    VirtioGpu(uint32_t width, uint32_t height, GuestMemory& mem);

    uint64_t read(uint64_t offset);
    void write(uint64_t offset, uint64_t value);

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    void copy_framebuffer(std::vector<uint32_t>& out_pixels);

private:
    void process_controlq();

    uint32_t width_;
    uint32_t height_;
    GuestMemory& mem_;

    uint32_t status_ = 0;
    uint32_t driver_features_ = 0;
    uint32_t queue_sel_ = 0;
    uint32_t queue_num_ = 64;
    uint32_t queue_ready_ = 0;
    uint64_t desc_addr_ = 0;
    uint64_t avail_addr_ = 0;
    uint64_t used_addr_ = 0;
    uint16_t last_avail_idx_ = 0;
    uint32_t interrupt_status_ = 0;

    uint32_t active_scanout_res_ = 0;
    std::unordered_map<uint32_t, GpuResource2D> resources_;
    std::mutex fb_mtx_;
    std::vector<uint32_t> framebuffer_;
};

void run_gui_window(VirtioGpu& gpu, VirtioInput* input, std::atomic<bool>& vm_running);

}
