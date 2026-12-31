#include "bhv/devices.hpp"
#include "bhv/serial.hpp"

namespace bhv {

namespace {
constexpr uint8_t IER_RDI = 1, IER_THRI = 2;
constexpr uint8_t MCR_OUT2 = 8, MCR_LOOP = 16;
constexpr size_t MAX_BACKLOG = 1 << 16;
}

uint8_t Uart16550::iir() const {
    uint8_t fifo = (fcr_ & 1) ? 0xC0 : 0;
    if ((ier_ & IER_RDI) && !rx_.empty()) return fifo | 0x04;
    if ((ier_ & IER_THRI) && thre_pending_) return fifo | 0x02;
    return fifo | 0x01;
}

void Uart16550::update_irq() {
    if (irq_) irq_(!(iir() & 1) && (mcr_ & MCR_OUT2) && !(mcr_ & MCR_LOOP));
}

void Uart16550::receive(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mtx_);
    for (size_t i = 0; i < len && rx_.size() < MAX_BACKLOG; ++i) rx_.push_back(data[i]);
    update_irq();
}

uint64_t Uart16550::read(uint64_t offset, uint32_t) {
    std::lock_guard<std::mutex> lock(mtx_);
    bool dlab = lcr_ & 0x80;
    uint8_t v = 0;
    switch (offset) {
        case 0:
            if (dlab) return dll_;
            if (!rx_.empty()) {
                v = rx_.front();
                rx_.pop_front();
            }
            break;
        case 1: return dlab ? dlm_ : ier_;
        case 2:
            v = iir();
            if ((v & 0x0F) == 0x02) thre_pending_ = false;   // reading IIR acks THRE
            break;
        case 3: return lcr_;
        case 4: return mcr_;
        case 5: return 0x60 | (rx_.empty() ? 0 : 1);
        case 6:
            if (mcr_ & MCR_LOOP) {   // modem lines loop back
                if (mcr_ & 1) v |= 0x20;
                if (mcr_ & 2) v |= 0x10;
                if (mcr_ & 4) v |= 0x40;
                if (mcr_ & 8) v |= 0x80;
                return v;
            }
            return 0xB0;   // CTS | DSR | DCD
        case 7: return scr_;
        default: return 0xFF;
    }
    update_irq();
    return v;
}

void Uart16550::write(uint64_t offset, uint64_t value, uint32_t) {
    std::lock_guard<std::mutex> lock(mtx_);
    uint8_t v = static_cast<uint8_t>(value);
    bool dlab = lcr_ & 0x80;
    switch (offset) {
        case 0:
            if (dlab) { dll_ = v; break; }
            if (mcr_ & MCR_LOOP) {
                if (rx_.size() < MAX_BACKLOG) rx_.push_back(v);
            } else {
                out_(v);
            }
            thre_pending_ = true;
            // Drop the line first so the edge-triggered PIC sees a new interrupt.
            if (irq_) irq_(false);
            break;
        case 1:
            if (dlab) { dlm_ = v; break; }
            if ((v & IER_THRI) && !(ier_ & IER_THRI)) thre_pending_ = true;
            ier_ = v & 0x0F;
            break;
        case 2:
            fcr_ = v;
            if (v & 2) rx_.clear();
            break;
        case 3: lcr_ = v; break;
        case 4: mcr_ = v & 0x1F; break;
        case 7: scr_ = v; break;
        default: break;
    }
    update_irq();
}

void Uart16550::save(ByteWriter& w) const {
    std::lock_guard<std::mutex> lock(mtx_);
    for (uint8_t v : {ier_, fcr_, lcr_, mcr_, scr_, dll_, dlm_, static_cast<uint8_t>(thre_pending_)}) w.put(v);
    w.blob(std::vector<uint8_t>(rx_.begin(), rx_.end()));
}

void Uart16550::load(ByteReader& r) {
    std::lock_guard<std::mutex> lock(mtx_);
    for (uint8_t* v : {&ier_, &fcr_, &lcr_, &mcr_, &scr_, &dll_, &dlm_}) *v = r.get<uint8_t>();
    thre_pending_ = r.get<uint8_t>() != 0;
    auto rx = r.blob();
    rx_.assign(rx.begin(), rx.end());
    update_irq();
}

}
