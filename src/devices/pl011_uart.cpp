#include "bhv/devices.hpp"
#include <iostream>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>

namespace bhv {

Pl011Uart::Pl011Uart(const std::string& tty_path) {
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    if (!tty_path.empty()) {
        int fd = ::open(tty_path.c_str(), O_RDWR | O_NOCTTY);
        if (fd >= 0) {
            in_fd_ = fd;
            out_fd_ = fd;
            owns_fds_ = true;
        }
    }
}

Pl011Uart::~Pl011Uart() {
    restore_stdin();
    if (owns_fds_ && in_fd_ >= 0) {
        ::close(in_fd_);
    }
}

void Pl011Uart::enable_raw_stdin() {
    if (!isatty(in_fd_) || raw_enabled_) return;
    tcgetattr(in_fd_, &orig_termios_);
    struct termios raw = orig_termios_;
    raw.c_lflag &= ~(ICANON | ECHO);
    tcsetattr(in_fd_, TCSANOW, &raw);
    int flags = fcntl(in_fd_, F_GETFL, 0);
    fcntl(in_fd_, F_SETFL, flags | O_NONBLOCK);
    raw_enabled_ = true;
}

void Pl011Uart::restore_stdin() {
    if (!raw_enabled_) return;
    tcsetattr(in_fd_, TCSANOW, &orig_termios_);
    raw_enabled_ = false;
}

void Pl011Uart::poll_stdin() {
    uint8_t ch = 0;
    while (::read(in_fd_, &ch, 1) == 1) {
        if (ch == 0x03) {
            restore_stdin();
            const char msg[] = "\n[BHV] Ctrl+C received on UART console. Exiting.\n";
            ssize_t w = ::write(out_fd_, msg, sizeof(msg) - 1);
            (void)w;
            std::_Exit(0);
        }
        rx_fifo_.push_back(ch);
    }
}

uint64_t Pl011Uart::read(uint64_t offset) {
    poll_stdin();
    switch (offset) {
        case 0x00: {
            if (rx_fifo_.empty()) return 0;
            uint8_t val = rx_fifo_.front();
            rx_fifo_.pop_front();
            return val;
        }
        case 0x18:
            return rx_fifo_.empty() ? (1 << 4) : 0;
        case 0x30:
            return control_;
        case 0x38:
            return imsc_;
        case 0xFE0: return 0x11;
        case 0xFE4: return 0x10;
        case 0xFE8: return 0x14;
        case 0xFEC: return 0x00;
        default:
            return 0;
    }
}

void Pl011Uart::write(uint64_t offset, uint64_t value) {
    if (offset == 0x00) {
        char c = static_cast<char>(value & 0xFF);
        ssize_t w = ::write(out_fd_, &c, 1);
        (void)w;
    } else if (offset == 0x30) {
        control_ = static_cast<uint32_t>(value);
    } else if (offset == 0x38) {
        imsc_ = static_cast<uint32_t>(value);
    }
}

}
