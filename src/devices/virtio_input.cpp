#include "bhv/net_input.hpp"
#include <cstring>

namespace bhv {

namespace {
struct VirtqDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

constexpr uint16_t EV_SYN = 0x00;
constexpr uint16_t EV_KEY = 0x01;
constexpr uint16_t EV_ABS = 0x03;
constexpr uint16_t SYN_REPORT = 0x00;
constexpr uint16_t ABS_X = 0x00;
constexpr uint16_t ABS_Y = 0x01;
}

VirtioInput::VirtioInput(GuestMemory& mem) : mem_(mem) {}

void VirtioInput::push_key(uint16_t linux_keycode, bool pressed, uint8_t ascii) {
    std::lock_guard<std::mutex> lock(ev_mtx_);
    uint32_t val = (pressed ? 1U : 0U) | (static_cast<uint32_t>(ascii) << 16);
    pending_events_.push_back({EV_KEY, linux_keycode, val});
    pending_events_.push_back({EV_SYN, SYN_REPORT, 0});
    flush_events_to_guest();
}

void VirtioInput::push_pointer(uint32_t abs_x, uint32_t abs_y, uint16_t btn_code, int32_t btn_val) {
    std::lock_guard<std::mutex> lock(ev_mtx_);
    pending_events_.push_back({EV_ABS, ABS_X, abs_x});
    pending_events_.push_back({EV_ABS, ABS_Y, abs_y});
    if (btn_code != 0) {
        pending_events_.push_back({EV_KEY, btn_code, static_cast<uint32_t>(btn_val)});
    }
    pending_events_.push_back({EV_SYN, SYN_REPORT, 0});
    flush_events_to_guest();
}

uint64_t VirtioInput::read(uint64_t offset) {
    switch (offset) {
        case 0x000: return 0x74726976;
        case 0x004: return 2;
        case 0x008: return 18; // VirtIO Device ID 18 = Input
        case 0x00C: return 0x42485600;
        case 0x010: return 0;
        case 0x034: return 64;
        case 0x044: return (queue_sel_ < 2) ? queue_ready_[queue_sel_] : 0;
        case 0x060: return interrupt_status_;
        case 0x070: return status_;
        case 0x100: return cfg_select_ | (static_cast<uint32_t>(cfg_subsel_) << 8);
        case 0x108: {
            if (cfg_select_ == 0x01) { // VIRTIO_INPUT_CFG_ID_NAME
                const char name[] = "BHV HID";
                uint32_t v = 0;
                std::memcpy(&v, name, 4);
                return v;
            }
            if (cfg_select_ == 0x11 && (cfg_subsel_ == EV_KEY || cfg_subsel_ == EV_ABS)) {
                return 0xFFFFFFFFU;
            }
            return 0;
        }
        default: return 0;
    }
}

void VirtioInput::write(uint64_t offset, uint64_t value) {
    uint32_t q = (queue_sel_ < 2) ? queue_sel_ : 0;
    switch (offset) {
        case 0x020: driver_features_ = static_cast<uint32_t>(value); break;
        case 0x030: queue_sel_ = static_cast<uint32_t>(value); break;
        case 0x038: queue_num_ = static_cast<uint32_t>(value); break;
        case 0x044:
            queue_ready_[q] = static_cast<uint32_t>(value);
            if (q == 0 && queue_ready_[0]) {
                std::lock_guard<std::mutex> lock(ev_mtx_);
                flush_events_to_guest();
            }
            break;
        case 0x050:
            if (value == 0) {
                std::lock_guard<std::mutex> lock(ev_mtx_);
                flush_events_to_guest();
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
        case 0x100:
            cfg_select_ = static_cast<uint8_t>(value & 0xFF);
            cfg_subsel_ = static_cast<uint8_t>((value >> 8) & 0xFF);
            break;
        default: break;
    }
}

void VirtioInput::flush_events_to_guest() {
    if (!queue_ready_[0] || desc_addr_[0] < mem_.gpa_base() || pending_events_.empty()) return;

    uint8_t* ram = mem_.host_ptr();
    uint64_t base = mem_.gpa_base();

    uint16_t avail_idx = 0;
    std::memcpy(&avail_idx, ram + (avail_addr_[0] - base) + 2, sizeof(uint16_t));

    bool injected = false;
    while (!pending_events_.empty() && last_avail_idx_[0] != avail_idx) {
        uint16_t slot = last_avail_idx_[0] % queue_num_;
        uint16_t head = 0;
        std::memcpy(&head, ram + (avail_addr_[0] - base) + 4 + slot * 2, sizeof(uint16_t));

        VirtqDesc d{};
        std::memcpy(&d, ram + (desc_addr_[0] - base) + head * sizeof(VirtqDesc), sizeof(VirtqDesc));

        if (d.addr >= base && d.len >= sizeof(VirtioInputEvent)) {
            VirtioInputEvent ev = pending_events_.front();
            pending_events_.pop_front();
            std::memcpy(ram + (d.addr - base), &ev, sizeof(VirtioInputEvent));

            uint16_t used_idx = 0;
            std::memcpy(&used_idx, ram + (used_addr_[0] - base) + 2, sizeof(uint16_t));
            uint16_t used_slot = used_idx % queue_num_;
            uint32_t elem_id = head;
            uint32_t written = sizeof(VirtioInputEvent);
            std::memcpy(ram + (used_addr_[0] - base) + 4 + used_slot * 8, &elem_id, 4);
            std::memcpy(ram + (used_addr_[0] - base) + 4 + used_slot * 8 + 4, &written, 4);
            used_idx++;
            std::memcpy(ram + (used_addr_[0] - base) + 2, &used_idx, 2);
            injected = true;
        }
        last_avail_idx_[0]++;
    }
    if (injected) {
        interrupt_status_ |= 1;
    }
}

}
