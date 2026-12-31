#include "bhv/net_input.hpp"
#include <cstring>

namespace bhv {

namespace {
constexpr uint16_t EV_SYN = 0x00, EV_KEY = 0x01, EV_ABS = 0x03;
constexpr uint8_t CFG_ID_NAME = 0x01, CFG_ID_SERIAL = 0x02, CFG_ID_DEVIDS = 0x03;
constexpr uint8_t CFG_EV_BITS = 0x11, CFG_ABS_INFO = 0x12;
constexpr size_t MAX_BACKLOG = 4096;
}

VirtioInput::VirtioInput(GuestMemory& mem, IrqLine irq)
    : VirtioDevice(mem, 18, 2, 64, 0, std::move(irq)) {}

void VirtioInput::push_events(std::initializer_list<VirtioInputEvent> events) {
    std::lock_guard<std::mutex> lock(mtx_);
    // Without a listening driver, or with one that is far behind, drop whole reports.
    if (!queue_ready(0) || pending_.size() > MAX_BACKLOG) return;
    pending_.insert(pending_.end(), events);
    flush_events();
}

void VirtioInput::push_key(uint16_t code, bool pressed) {
    push_events({{EV_KEY, code, pressed ? 1u : 0u}, {EV_SYN, 0, 0}});
}

void VirtioInput::push_pointer(uint32_t x, uint32_t y, uint16_t btn, bool down) {
    if (btn)
        push_events({{EV_ABS, 0, x}, {EV_ABS, 1, y}, {EV_KEY, btn, down ? 1u : 0u}, {EV_SYN, 0, 0}});
    else
        push_events({{EV_ABS, 0, x}, {EV_ABS, 1, y}, {EV_SYN, 0, 0}});
}

void VirtioInput::flush_events() {
    VirtqChain c;
    bool any = false;
    while (!pending_.empty() && pop(0, c)) {
        uint32_t written = 0;
        if (c.in_len() >= sizeof(VirtioInputEvent)) {
            written = static_cast<uint32_t>(c.copy_in(0, &pending_.front(), sizeof(VirtioInputEvent)));
            pending_.pop_front();
        }
        push(0, c, written);
        any = true;
    }
    if (any) raise_queue_irq(0);
}

void VirtioInput::on_notify(uint32_t queue) {
    if (queue == 0) {
        flush_events();
        return;
    }
    VirtqChain c;   // status queue (LEDs): acknowledge and ignore
    bool any = false;
    while (pop(queue, c)) {
        push(queue, c, 0);
        any = true;
    }
    if (any) raise_queue_irq(queue);
}

void VirtioInput::on_reset() {
    pending_.clear();
    cfg_select_ = cfg_subsel_ = 0;
}

std::vector<uint8_t> VirtioInput::config_payload() const {
    std::vector<uint8_t> v;
    auto str = [&](const char* s) { v.assign(s, s + std::strlen(s)); };
    auto bit = [&](uint32_t n) {
        if (v.size() <= n / 8) v.resize(n / 8 + 1);
        v[n / 8] |= 1u << (n % 8);
    };
    switch (cfg_select_) {
        case CFG_ID_NAME: str("BriansHypervisor Keyboard and Tablet"); break;
        case CFG_ID_SERIAL: str("bhv0"); break;
        case CFG_ID_DEVIDS: v = {0x06, 0, 0x56, 0x48, 0x01, 0, 0x01, 0}; break;   // BUS_VIRTUAL
        case CFG_EV_BITS:
            if (cfg_subsel_ == EV_KEY) {
                for (uint32_t k = 1; k < 128; ++k) bit(k);
                for (uint32_t b = 0x110; b <= 0x112; ++b) bit(b);   // left, right, middle
            } else if (cfg_subsel_ == EV_ABS) {
                bit(0);
                bit(1);
            }
            break;
        case CFG_ABS_INFO:
            if (cfg_subsel_ <= 1) {
                uint32_t info[5] = {0, ABS_MAX_VALUE, 0, 0, 0};
                v.resize(sizeof(info));
                std::memcpy(v.data(), info, sizeof(info));
            }
            break;
        default: break;
    }
    return v;
}

uint8_t VirtioInput::config_read(uint32_t offset) {
    if (offset == 0) return cfg_select_;
    if (offset == 1) return cfg_subsel_;
    auto v = config_payload();
    if (offset == 2) return static_cast<uint8_t>(v.size());
    if (offset >= 8 && offset - 8 < v.size()) return v[offset - 8];
    return 0;
}

void VirtioInput::config_write(uint32_t offset, uint8_t value) {
    if (offset == 0) cfg_select_ = value;
    else if (offset == 1) cfg_subsel_ = value;
}

}
