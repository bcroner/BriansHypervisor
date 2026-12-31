#pragma once
#include "bhv/memory.hpp"
#include "bhv/net_input.hpp"
#include "bhv/virtio.hpp"
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace bhv {

class VirtioGpu : public VirtioDevice {
public:
    static constexpr uint64_t MMIO_BASE = 0x0B000000;
    static constexpr uint32_t SPI = 17;

    VirtioGpu(uint32_t width, uint32_t height, GuestMemory& mem, IrqLine irq);

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    // Current scanout as 0xAARRGGBB, with the hardware cursor composited in.
    void copy_framebuffer(std::vector<uint32_t>& out_pixels);
    bool write_ppm(const std::string& path);

protected:
    void on_notify(uint32_t queue) override;
    void on_reset() override;
    uint8_t config_read(uint32_t offset) override;
    void save_device(ByteWriter& w) const override;
    void load_device(ByteReader& r) override;

private:
    struct Resource {
        uint32_t width = 0, height = 0, format = 0;
        std::vector<uint32_t> pixels;
        struct Seg { uint64_t gpa; uint32_t len; };
        std::vector<Seg> backing;
    };
    struct Rect { uint32_t x, y, w, h; };

    uint32_t execute(const VirtqChain& c, uint32_t type, std::vector<uint8_t>& resp);
    uint32_t transfer(Resource& r, const Rect& rc, uint64_t offset);
    void flush(uint32_t res_id, const Rect& rc);
    void clear_framebuffer();
    static uint32_t to_argb(uint32_t px, uint32_t format);

    uint32_t width_, height_;
    std::unordered_map<uint32_t, Resource> resources_;
    uint64_t resource_bytes_ = 0;
    uint32_t scanout_res_ = 0;
    Rect scanout_{0, 0, 0, 0};
    std::vector<uint32_t> framebuffer_;
    uint32_t cursor_res_ = 0, cursor_x_ = 0, cursor_y_ = 0, cursor_hot_x_ = 0, cursor_hot_y_ = 0;
};

// Blocks on the main thread until the VM stops or the window is closed.
// Returns false where no native window is available.
bool run_gui_window(VirtioGpu& gpu, VirtioInput* input, std::atomic<bool>& vm_running);

}
