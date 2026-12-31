#include "bhv/gpu.hpp"
#include "bhv/serial.hpp"
#include <algorithm>
#include <cstring>
#include <fstream>

namespace bhv {

namespace {
struct CtrlHdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
};

enum : uint32_t {
    CMD_GET_DISPLAY_INFO = 0x0100, CMD_RESOURCE_CREATE_2D, CMD_RESOURCE_UNREF, CMD_SET_SCANOUT,
    CMD_RESOURCE_FLUSH, CMD_TRANSFER_TO_HOST_2D, CMD_RESOURCE_ATTACH_BACKING, CMD_RESOURCE_DETACH_BACKING,
    CMD_UPDATE_CURSOR = 0x0300, CMD_MOVE_CURSOR,
    RESP_OK_NODATA = 0x1100, RESP_OK_DISPLAY_INFO,
    RESP_ERR_UNSPEC = 0x1200, RESP_ERR_OUT_OF_MEMORY, RESP_ERR_INVALID_SCANOUT_ID,
    RESP_ERR_INVALID_RESOURCE_ID, RESP_ERR_INVALID_CONTEXT_ID, RESP_ERR_INVALID_PARAMETER
};
constexpr uint32_t FLAG_FENCE = 1;
constexpr uint32_t MAX_DIM = 8192;
constexpr uint64_t MAX_RESOURCE_BYTES = 256ULL << 20;
}

VirtioGpu::VirtioGpu(uint32_t width, uint32_t height, GuestMemory& mem, IrqLine irq)
    : VirtioDevice(mem, 16, 2, 64, 0, std::move(irq)), width_(width), height_(height) {
    clear_framebuffer();
}

void VirtioGpu::clear_framebuffer() {
    framebuffer_.assign(static_cast<size_t>(width_) * height_, 0xFF101820U);
}

uint8_t VirtioGpu::config_read(uint32_t offset) {
    return offset == 8 ? 1 : 0;   // num_scanouts = 1, no events pending
}

void VirtioGpu::on_reset() {
    resources_.clear();
    resource_bytes_ = 0;
    scanout_res_ = cursor_res_ = 0;   // the last frame stays visible, as on a frozen display
}

uint32_t VirtioGpu::to_argb(uint32_t px, uint32_t format) {
    uint32_t b0 = px & 0xFF, b1 = (px >> 8) & 0xFF, b2 = (px >> 16) & 0xFF, b3 = px >> 24;
    auto argb = [](uint32_t a, uint32_t r, uint32_t g, uint32_t b) { return (a << 24) | (r << 16) | (g << 8) | b; };
    switch (format) {
        case 1:   return px;                       // B8G8R8A8
        case 2:   return px | 0xFF000000U;         // B8G8R8X8
        case 3:   return argb(b0, b1, b2, b3);     // A8R8G8B8
        case 4:   return argb(0xFF, b1, b2, b3);   // X8R8G8B8
        case 67:  return argb(b3, b0, b1, b2);     // R8G8B8A8
        case 68:  return argb(0xFF, b3, b2, b1);   // X8B8G8R8
        case 121: return argb(b0, b3, b2, b1);     // A8B8G8R8
        default:  return argb(0xFF, b0, b1, b2);   // 134: R8G8B8X8
    }
}

uint32_t VirtioGpu::transfer(Resource& r, const Rect& rc, uint64_t offset) {
    if (rc.x > r.width || rc.y > r.height || rc.w > r.width - rc.x || rc.h > r.height - rc.y)
        return RESP_ERR_INVALID_PARAMETER;
    for (uint32_t row = 0; row < rc.h; ++row) {
        auto* dst = reinterpret_cast<uint8_t*>(&r.pixels[static_cast<size_t>(rc.y + row) * r.width + rc.x]);
        uint64_t src = offset + static_cast<uint64_t>(row) * r.width * 4;
        uint64_t left = static_cast<uint64_t>(rc.w) * 4;
        for (const auto& s : r.backing) {
            if (left == 0) break;
            if (src >= s.len) { src -= s.len; continue; }
            uint64_t n = std::min<uint64_t>(s.len - src, left);
            if (!mem_.read(s.gpa + src, dst, n)) return RESP_ERR_UNSPEC;
            dst += n;
            left -= n;
            src = 0;
        }
        if (left) return RESP_ERR_UNSPEC;
    }
    return RESP_OK_NODATA;
}

void VirtioGpu::flush(uint32_t res_id, const Rect& rc) {
    auto it = resources_.find(res_id);
    if (it == resources_.end() || res_id != scanout_res_) return;
    const Resource& r = it->second;
    // Intersect the flushed rectangle with the scanned-out part of the resource.
    uint32_t x0 = std::max(rc.x, scanout_.x), y0 = std::max(rc.y, scanout_.y);
    uint64_t x1 = std::min({static_cast<uint64_t>(rc.x) + rc.w, static_cast<uint64_t>(scanout_.x) + scanout_.w,
                            static_cast<uint64_t>(r.width), static_cast<uint64_t>(scanout_.x) + width_});
    uint64_t y1 = std::min({static_cast<uint64_t>(rc.y) + rc.h, static_cast<uint64_t>(scanout_.y) + scanout_.h,
                            static_cast<uint64_t>(r.height), static_cast<uint64_t>(scanout_.y) + height_});
    for (uint64_t y = y0; y < y1; ++y)
        for (uint64_t x = x0; x < x1; ++x)
            framebuffer_[(y - scanout_.y) * width_ + (x - scanout_.x)] =
                to_argb(r.pixels[y * r.width + x], r.format) | 0xFF000000U;
}

uint32_t VirtioGpu::execute(const VirtqChain& c, uint32_t type, std::vector<uint8_t>& resp) {
    uint32_t a[12] = {0};   // command body as 32-bit words
    size_t body = c.copy_out(sizeof(CtrlHdr), a, sizeof(a));
    auto need = [&](size_t words) { return body >= words * 4; };
    auto find = [&](uint32_t id) { return resources_.find(id); };

    switch (type) {
        case CMD_GET_DISPLAY_INFO: {
            uint32_t modes[16 * 6] = {0};
            modes[2] = width_;
            modes[3] = height_;
            modes[4] = 1;
            resp.resize(sizeof(modes));
            std::memcpy(resp.data(), modes, sizeof(modes));
            return RESP_OK_DISPLAY_INFO;
        }
        case CMD_RESOURCE_CREATE_2D: {   // id, format, width, height
            if (!need(4) || a[2] == 0 || a[3] == 0 || a[2] > MAX_DIM || a[3] > MAX_DIM)
                return RESP_ERR_INVALID_PARAMETER;
            if (a[0] == 0 || find(a[0]) != resources_.end()) return RESP_ERR_INVALID_RESOURCE_ID;
            uint64_t bytes = static_cast<uint64_t>(a[2]) * a[3] * 4;
            if (resource_bytes_ + bytes > MAX_RESOURCE_BYTES) return RESP_ERR_OUT_OF_MEMORY;
            Resource r;
            r.format = a[1];
            r.width = a[2];
            r.height = a[3];
            r.pixels.resize(bytes / 4);
            resource_bytes_ += bytes;
            resources_.emplace(a[0], std::move(r));
            return RESP_OK_NODATA;
        }
        case CMD_RESOURCE_UNREF: {
            auto it = find(a[0]);
            if (!need(1) || it == resources_.end()) return RESP_ERR_INVALID_RESOURCE_ID;
            resource_bytes_ -= it->second.pixels.size() * 4;
            resources_.erase(it);
            if (scanout_res_ == a[0]) scanout_res_ = 0;
            if (cursor_res_ == a[0]) cursor_res_ = 0;
            return RESP_OK_NODATA;
        }
        case CMD_SET_SCANOUT: {   // rect, scanout id, resource id
            if (!need(6)) return RESP_ERR_INVALID_PARAMETER;
            if (a[4] != 0) return RESP_ERR_INVALID_SCANOUT_ID;
            if (a[5] == 0) {   // display off: keep showing the last frame
                scanout_res_ = 0;
                return RESP_OK_NODATA;
            }
            auto it = find(a[5]);
            if (it == resources_.end()) return RESP_ERR_INVALID_RESOURCE_ID;
            Rect rc{a[0], a[1], a[2], a[3]};
            if (rc.x > it->second.width || rc.y > it->second.height ||
                rc.w > it->second.width - rc.x || rc.h > it->second.height - rc.y)
                return RESP_ERR_INVALID_PARAMETER;
            scanout_res_ = a[5];
            scanout_ = rc;
            return RESP_OK_NODATA;
        }
        case CMD_RESOURCE_FLUSH:   // rect, resource id
            if (!need(5) || find(a[4]) == resources_.end()) return RESP_ERR_INVALID_RESOURCE_ID;
            flush(a[4], {a[0], a[1], a[2], a[3]});
            return RESP_OK_NODATA;
        case CMD_TRANSFER_TO_HOST_2D: {   // rect, offset (u64), resource id
            auto it = find(a[6]);
            if (!need(7) || it == resources_.end()) return RESP_ERR_INVALID_RESOURCE_ID;
            return transfer(it->second, {a[0], a[1], a[2], a[3]}, a[4] | (static_cast<uint64_t>(a[5]) << 32));
        }
        case CMD_RESOURCE_ATTACH_BACKING: {   // id, entry count, then {addr, len, pad}
            auto it = find(a[0]);
            if (!need(2) || it == resources_.end()) return RESP_ERR_INVALID_RESOURCE_ID;
            struct Entry { uint64_t addr; uint32_t len, pad; };
            size_t at = sizeof(CtrlHdr) + 8;
            if (a[1] > (c.out_len() - at) / sizeof(Entry)) return RESP_ERR_INVALID_PARAMETER;
            std::vector<Resource::Seg> segs;
            for (uint32_t i = 0; i < a[1]; ++i) {
                Entry e{};
                c.copy_out(at + i * sizeof(Entry), &e, sizeof(e));
                if (!mem_.ptr(e.addr, e.len)) return RESP_ERR_INVALID_PARAMETER;
                segs.push_back({e.addr, e.len});
            }
            it->second.backing = std::move(segs);
            return RESP_OK_NODATA;
        }
        case CMD_RESOURCE_DETACH_BACKING: {
            auto it = find(a[0]);
            if (!need(1) || it == resources_.end()) return RESP_ERR_INVALID_RESOURCE_ID;
            it->second.backing.clear();
            return RESP_OK_NODATA;
        }
        case CMD_UPDATE_CURSOR:   // {scanout, x, y, pad}, resource, hot_x, hot_y
            cursor_res_ = a[4];
            cursor_hot_x_ = a[5];
            cursor_hot_y_ = a[6];
            [[fallthrough]];
        case CMD_MOVE_CURSOR:
            cursor_x_ = a[1];
            cursor_y_ = a[2];
            return RESP_OK_NODATA;
        default:
            return RESP_ERR_UNSPEC;
    }
}

void VirtioGpu::on_notify(uint32_t queue) {
    VirtqChain c;
    bool any = false;
    while (pop(queue, c)) {
        any = true;
        CtrlHdr hdr{}, resp{};
        std::vector<uint8_t> payload;
        resp.type = c.copy_out(0, &hdr, sizeof(hdr)) == sizeof(hdr) ? execute(c, hdr.type, payload)
                                                                   : static_cast<uint32_t>(RESP_ERR_UNSPEC);
        if (hdr.flags & FLAG_FENCE) {
            resp.flags = FLAG_FENCE;
            resp.fence_id = hdr.fence_id;
            resp.ctx_id = hdr.ctx_id;
        }
        size_t n = c.copy_in(0, &resp, sizeof(resp));
        n += c.copy_in(sizeof(resp), payload.data(), payload.size());
        push(queue, c, static_cast<uint32_t>(n));
    }
    if (any) raise_queue_irq(queue);
}

void VirtioGpu::copy_framebuffer(std::vector<uint32_t>& out) {
    std::lock_guard<std::mutex> lock(mtx_);
    out = framebuffer_;
    auto it = resources_.find(cursor_res_);
    if (cursor_res_ == 0 || it == resources_.end()) return;
    const Resource& r = it->second;
    // The driver reports the cursor's top-left corner, hotspot already applied.
    for (uint32_t y = 0; y < r.height; ++y) {
        for (uint32_t x = 0; x < r.width; ++x) {
            uint32_t dx = cursor_x_ + x, dy = cursor_y_ + y;   // off-screen left/top wraps past the edge
            if (dx >= width_ || dy >= height_) continue;
            uint32_t s = to_argb(r.pixels[static_cast<size_t>(y) * r.width + x], r.format);
            uint32_t& d = out[static_cast<size_t>(dy) * width_ + dx];
            uint32_t a = s >> 24, res = 0xFF000000U;
            for (int sh = 0; sh < 24; sh += 8) {   // premultiplied alpha
                uint32_t v = ((s >> sh) & 0xFF) + ((d >> sh) & 0xFF) * (255 - a) / 255;
                res |= std::min(v, 255u) << sh;
            }
            d = res;
        }
    }
}

bool VirtioGpu::write_ppm(const std::string& path) {
    std::vector<uint32_t> px;
    copy_framebuffer(px);
    std::ofstream out(path, std::ios::binary);
    out << "P6\n" << width_ << " " << height_ << "\n255\n";
    for (uint32_t p : px) {
        char rgb[3] = {static_cast<char>(p >> 16), static_cast<char>(p >> 8), static_cast<char>(p)};
        out.write(rgb, 3);
    }
    return static_cast<bool>(out);
}

void VirtioGpu::save_device(ByteWriter& w) const {
    w.put(width_);
    w.put(height_);
    w.put<uint32_t>(static_cast<uint32_t>(resources_.size()));
    for (const auto& [id, r] : resources_) {
        for (uint32_t v : {id, r.width, r.height, r.format}) w.put(v);
        w.raw(r.pixels.data(), r.pixels.size() * 4);
        w.put<uint32_t>(static_cast<uint32_t>(r.backing.size()));
        for (const auto& s : r.backing) { w.put(s.gpa); w.put(s.len); }
    }
    w.put(scanout_);
    for (uint32_t v : {scanout_res_, cursor_res_, cursor_x_, cursor_y_, cursor_hot_x_, cursor_hot_y_}) w.put(v);
    w.raw(framebuffer_.data(), framebuffer_.size() * 4);
}

void VirtioGpu::load_device(ByteReader& rd) {
    if (rd.get<uint32_t>() != width_ || rd.get<uint32_t>() != height_)
        throw std::runtime_error("[BHV VirtIO-gpu] Snapshot display size mismatch");
    resources_.clear();
    resource_bytes_ = 0;
    uint32_t count = rd.get<uint32_t>();
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t id = rd.get<uint32_t>();
        Resource r;
        r.width = rd.get<uint32_t>();
        r.height = rd.get<uint32_t>();
        r.format = rd.get<uint32_t>();
        uint64_t bytes = static_cast<uint64_t>(r.width) * r.height * 4;
        if (r.width > MAX_DIM || r.height > MAX_DIM || bytes > rd.remaining())
            throw std::runtime_error("[BHV VirtIO-gpu] Corrupt snapshot");
        r.pixels.resize(bytes / 4);
        rd.raw(r.pixels.data(), bytes);
        uint32_t segs = rd.get<uint32_t>();
        for (uint32_t s = 0; s < segs; ++s) {
            uint64_t gpa = rd.get<uint64_t>();
            r.backing.push_back({gpa, rd.get<uint32_t>()});
        }
        resource_bytes_ += bytes;
        resources_.emplace(id, std::move(r));
    }
    scanout_ = rd.get<Rect>();
    for (uint32_t* v : {&scanout_res_, &cursor_res_, &cursor_x_, &cursor_y_, &cursor_hot_x_, &cursor_hot_y_})
        *v = rd.get<uint32_t>();
    rd.raw(framebuffer_.data(), framebuffer_.size() * 4);
}

#ifndef __APPLE__
bool run_gui_window(VirtioGpu&, VirtioInput*, std::atomic<bool>&) {
    return false;
}
#endif

}
