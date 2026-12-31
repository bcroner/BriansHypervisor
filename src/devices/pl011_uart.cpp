#include "bhv/devices.hpp"
#include "bhv/serial.hpp"

namespace bhv {

namespace {
constexpr uint32_t INT_RX = 1u << 4, INT_TX = 1u << 5, INT_RT = 1u << 6;
constexpr size_t MAX_BACKLOG = 1 << 16;
}

uint32_t Pl011Uart::raw_status() const {
    return tx_ris_ | (rx_.empty() ? 0 : INT_RX | INT_RT);
}

void Pl011Uart::update_irq() {
    if (irq_) irq_((raw_status() & imsc_) != 0);
}

void Pl011Uart::receive(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mtx_);
    for (size_t i = 0; i < len && rx_.size() < MAX_BACKLOG; ++i) rx_.push_back(data[i]);
    update_irq();
}

uint64_t Pl011Uart::read(uint64_t offset, uint32_t) {
    std::lock_guard<std::mutex> lock(mtx_);
    switch (offset) {
        case 0x000: {
            if (rx_.empty()) return 0;
            uint8_t c = rx_.front();
            rx_.pop_front();
            update_irq();
            return c;
        }
        case 0x018: return (1u << 7) | (rx_.empty() ? 1u << 4 : 0) | 1u;   // TXFE | RXFE | CTS
        case 0x024: return ibrd_;
        case 0x028: return fbrd_;
        case 0x02C: return lcr_;
        case 0x030: return cr_;
        case 0x034: return ifls_;
        case 0x038: return imsc_;
        case 0x03C: return raw_status();
        case 0x040: return raw_status() & imsc_;
        case 0x048: return dmacr_;
        // PrimeCell identification: PL011 r1p4, then the B105F00D component ID.
        case 0xFE0: return 0x11;
        case 0xFE4: return 0x10;
        case 0xFE8: return 0x14;
        case 0xFEC: return 0x00;
        case 0xFF0: return 0x0D;
        case 0xFF4: return 0xF0;
        case 0xFF8: return 0x05;
        case 0xFFC: return 0xB1;
        default: return 0;
    }
}

void Pl011Uart::write(uint64_t offset, uint64_t value, uint32_t) {
    std::lock_guard<std::mutex> lock(mtx_);
    uint32_t v = static_cast<uint32_t>(value);
    switch (offset) {
        case 0x000:
            out_(static_cast<uint8_t>(v));
            tx_ris_ = INT_TX;   // the transmit FIFO drains instantly
            break;
        case 0x024: ibrd_ = v & 0xFFFF; break;
        case 0x028: fbrd_ = v & 0x3F; break;
        case 0x02C: lcr_ = v & 0xFF; break;
        case 0x030: cr_ = v & 0xFFFF; break;
        case 0x034: ifls_ = v & 0x3F; break;
        case 0x038: imsc_ = v & 0x7FF; break;
        case 0x044: if (v & INT_TX) tx_ris_ = 0; break;
        case 0x048: dmacr_ = v & 7; break;
        default: break;
    }
    update_irq();
}

void Pl011Uart::save(ByteWriter& w) const {
    std::lock_guard<std::mutex> lock(mtx_);
    for (uint32_t v : {cr_, imsc_, ibrd_, fbrd_, lcr_, ifls_, dmacr_, tx_ris_}) w.put(v);
    w.blob(std::vector<uint8_t>(rx_.begin(), rx_.end()));
}

void Pl011Uart::load(ByteReader& r) {
    std::lock_guard<std::mutex> lock(mtx_);
    for (uint32_t* v : {&cr_, &imsc_, &ibrd_, &fbrd_, &lcr_, &ifls_, &dmacr_, &tx_ris_}) *v = r.get<uint32_t>();
    auto rx = r.blob();
    rx_.assign(rx.begin(), rx.end());
    update_irq();
}

}
