#include "bhv/devices.hpp"
#include <iostream>
#include <unistd.h>
#include <fcntl.h>

namespace bhv {

Pl011Uart::Pl011Uart() = default;

Pl011Uart::~Pl011Uart() {
    restore_stdin();
}

void Pl011Uart::enable_raw_stdin() {
    if (!isatty(STDIN_FILENO) || raw_enabled_) return;
    tcgetattr(STDIN_FILENO, &orig_termios_);
    struct termios raw = orig_termios_;
    raw.c_lflag &= ~(ICANON | ECHO);
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);
    raw_enabled_ = true;
}

void Pl011Uart::restore_stdin() {
    if (!raw_enabled_) return;
    tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios_);
    raw_enabled_ = false;
}

void Pl011Uart::poll_stdin() {
    uint8_t ch = 0;
    while (::read(STDIN_FILENO, &ch, 1) == 1) {
        if (ch == 0x03) { // Ctrl+C exits cleanly
            restore_stdin();
            std::cout << "\n[BHV] Ctrl+C received on UART console. Exiting.\n";
            std::_Exit(0);
        }
        rx_fifo_.push_back(ch);
    }
}

uint64_t Pl011Uart::read(uint64_t offset) {
    poll_stdin();
    switch (offset) {
        case 0x00: { // UARTDR
            if (rx_fifo_.empty()) return 0;
            uint8_t val = rx_fifo_.front();
            rx_fifo_.pop_front();
            return val;
        }
        case 0x18: { // UARTFR (Flag Register: bit 4 = RXFE)
            return rx_fifo_.empty() ? (1 << 4) : 0;
        }
        case 0x30: // UARTCR
            return control_;
        case 0x38: // UARTIMSC
            return imsc_;
        case 0xFE0: return 0x11; // PL011 Peripheral ID0
        case 0xFE4: return 0x10;
        case 0xFE8: return 0x14;
        case 0xFEC: return 0x00;
        default:
            return 0;
    }
}

void Pl011Uart::write(uint64_t offset, uint64_t value) {
    if (offset == 0x00) {
        std::cout << static_cast<char>(value & 0xFF) << std::flush;
    } else if (offset == 0x30) {
        control_ = static_cast<uint32_t>(value);
    } else if (offset == 0x38) {
        imsc_ = static_cast<uint32_t>(value);
    }
}

} // namespace bhv
