#include "bhv/devices.hpp"
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <unistd.h>

namespace bhv {

Console::Console(const std::string& tty_path) {
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
    if (!tty_path.empty()) {
        int fd = ::open(tty_path.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (fd < 0) throw std::runtime_error("[BHV Console] Cannot open tty: " + tty_path);
        in_fd_ = out_fd_ = fd;
        owns_fds_ = true;
    }
}

Console::~Console() {
    stop();
    if (owns_fds_) ::close(in_fd_);
}

void Console::start(std::function<void(const uint8_t*, size_t)> on_input,
                    std::function<void()> on_quit, std::function<void()> on_snapshot) {
    on_input_ = std::move(on_input);
    on_quit_ = std::move(on_quit);
    on_snapshot_ = std::move(on_snapshot);
    if (isatty(in_fd_) && tcgetattr(in_fd_, &orig_) == 0) {
        struct termios raw = orig_;
        raw.c_iflag &= ~(IXON | ICRNL | INLCR | IGNCR | ISTRIP);
        raw.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        raw_ = tcsetattr(in_fd_, TCSANOW, &raw) == 0;
        if (raw_) {
            const char hint[] = "[BHV] Console attached. Ctrl-A x: quit   Ctrl-A s: snapshot\n";
            write(reinterpret_cast<const uint8_t*>(hint), sizeof(hint) - 1);
        }
    }
    if (pipe(wake_) != 0) throw std::runtime_error("[BHV Console] pipe() failed");
    thread_ = std::thread([this] { reader(); });
}

void Console::stop() {
    if (thread_.joinable()) {
        ssize_t n = ::write(wake_[1], "x", 1);
        (void)n;
        thread_.join();
        ::close(wake_[0]);
        ::close(wake_[1]);
    }
    if (raw_) {
        tcsetattr(in_fd_, TCSANOW, &orig_);
        raw_ = false;
    }
}

void Console::write(const uint8_t* data, size_t len) {
    while (len > 0) {
        ssize_t n = ::write(out_fd_, data, len);
        if (n > 0) {
            data += n;
            len -= static_cast<size_t>(n);
        } else if (n < 0 && errno == EAGAIN) {
            struct pollfd p{out_fd_, POLLOUT, 0};
            poll(&p, 1, 100);
        } else if (!(n < 0 && errno == EINTR)) {
            return;   // console went away; the guest keeps running
        }
    }
}

void Console::reader() {
    bool escape = false;
    while (true) {
        struct pollfd p[2] = {{in_fd_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (p[1].revents) return;
        uint8_t buf[256];
        ssize_t n = ::read(in_fd_, buf, sizeof(buf));
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) return;   // EOF: the guest simply gets no more input

        uint8_t out[256];
        size_t len = 0;
        for (ssize_t i = 0; i < n; ++i) {
            uint8_t c = buf[i];
            if (escape) {
                escape = false;
                if (c == 'x') { on_quit_(); return; }
                if (c == 's') { on_snapshot_(); continue; }
                out[len++] = c;   // Ctrl-A Ctrl-A, or an unknown command
            } else if (c == 0x01) {
                escape = true;
            } else {
                out[len++] = c;
            }
        }
        if (len) on_input_(out, len);
    }
}

}
