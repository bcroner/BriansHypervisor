#include "bhv/gdb_stub.hpp"
#include <iostream>
#include <sstream>
#include <iomanip>
#include <cstring>
#include <stdexcept>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>

namespace bhv {

namespace {
uint8_t hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

uint8_t parse_hex_byte(const char* p) {
    return (hex_nibble(p[0]) << 4) | hex_nibble(p[1]);
}

std::string to_hex_le64(uint64_t val) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (int i = 0; i < 8; ++i) {
        oss << std::setw(2) << static_cast<unsigned int>((val >> (i * 8)) & 0xFF);
    }
    return oss.str();
}

uint64_t from_hex_le64(const std::string& hex, size_t offset) {
    uint64_t val = 0;
    for (int i = 0; i < 8 && offset + i * 2 + 1 < hex.size(); ++i) {
        val |= static_cast<uint64_t>(parse_hex_byte(&hex[offset + i * 2])) << (i * 8);
    }
    return val;
}
}

GdbStub::GdbStub(uint16_t port, GuestMemory& mem) : port_(port), mem_(mem) {
    server_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd_ < 0) {
        throw std::runtime_error("[BHV GDB] Failed to create TCP socket");
    }
    int opt = 1;
    setsockopt(server_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port_);

    if (bind(server_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(server_fd_);
        throw std::runtime_error("[BHV GDB] Failed to bind port " + std::to_string(port_));
    }
    listen(server_fd_, 1);
}

GdbStub::~GdbStub() {
    if (client_fd_ >= 0) close(client_fd_);
    if (server_fd_ >= 0) close(server_fd_);
}

void GdbStub::wait_for_connection() {
    std::cout << "[BHV GDB] Listening on 127.0.0.1:" << port_
              << " (attach via: lldb -o 'gdb-remote " << port_ << "')...\n";
    client_fd_ = accept(server_fd_, nullptr, nullptr);
    if (client_fd_ < 0) {
        throw std::runtime_error("[BHV GDB] accept() failed");
    }
    std::cout << "[BHV GDB] Debugger attached.\n";
    single_step_.store(true); // Break immediately at entry point
}

void GdbStub::send_raw(const char* data, size_t len) {
    if (client_fd_ >= 0) {
        ssize_t n = ::send(client_fd_, data, len, 0);
        (void)n;
    }
}

void GdbStub::send_packet(const std::string& payload) {
    uint8_t csum = 0;
    for (unsigned char c : payload) csum += c;
    std::ostringstream pkt;
    pkt << '$' << payload << '#' << std::hex << std::setfill('0') << std::setw(2) << static_cast<int>(csum);
    std::string out = pkt.str();
    send_raw(out.data(), out.size());
}

std::string GdbStub::recv_packet() {
    char ch = 0;
    while (::recv(client_fd_, &ch, 1, 0) == 1) {
        if (ch == '\x03') return "CTRL_C";
        if (ch == '$') {
            std::string body;
            while (::recv(client_fd_, &ch, 1, 0) == 1 && ch != '#') {
                body.push_back(ch);
            }
            char csum_chars[2] = {0};
            ssize_t r = ::recv(client_fd_, csum_chars, 2, 0);
            (void)r;
            send_raw("+", 1); // ACK packet
            return body;
        }
    }
    return "";
}

bool GdbStub::should_break(uint64_t pc) {
    if (!is_connected()) return false;
    if (single_step_.load()) return true;
    std::lock_guard<std::mutex> lock(gdb_mtx_);
    return breakpoints_.count(pc) > 0;
}

void GdbStub::handle_stop(VCpu& vcpu, std::atomic<bool>& vm_running) {
    std::lock_guard<std::mutex> lock(gdb_mtx_);
    single_step_.store(false);
    send_packet("S05"); // SIGTRAP

    while (vm_running.load() && is_connected()) {
        std::string cmd = recv_packet();
        if (cmd.empty()) {
            close(client_fd_);
            client_fd_ = -1;
            break;
        }
        if (cmd == "CTRL_C") {
            send_packet("S02");
            continue;
        }
        if (cmd == "c" || cmd == "s") {
            if (cmd == "s") single_step_.store(true);
            break;
        }
        if (cmd == "k") {
            vm_running.store(false);
            break;
        }
        std::string reply = process_command(cmd, vcpu, vm_running);
        send_packet(reply);
    }
}

std::string GdbStub::process_command(const std::string& cmd, VCpu& vcpu, std::atomic<bool>& vm_running) {
    if (cmd == "?") return "S05";
    if (cmd.rfind("qSupported", 0) == 0) return "PacketSize=4096;swbreak+";
    if (cmd == "qAttached") return "1";
    if (cmd == "qfThreadInfo") return "m1";
    if (cmd == "qsThreadInfo") return "l";
    if (cmd == "qC") return "QC1";
    if (cmd[0] == 'H') return "OK";

    if (cmd == "g") {
        RegState regs{};
        vcpu.get_regs(regs);
        std::ostringstream oss;
        for (int i = 0; i < 31; ++i) oss << to_hex_le64(regs.gpr[i]);
        oss << to_hex_le64(regs.sp);
        oss << to_hex_le64(regs.pc);
        oss << std::hex << std::setfill('0') << std::setw(8) << __builtin_bswap32(static_cast<uint32_t>(regs.flags));
        return oss.str();
    }

    if (cmd[0] == 'G') {
        RegState regs{};
        vcpu.get_regs(regs);
        for (int i = 0; i < 31; ++i) regs.gpr[i] = from_hex_le64(cmd, 1 + i * 16);
        regs.sp = from_hex_le64(cmd, 1 + 31 * 16);
        regs.pc = from_hex_le64(cmd, 1 + 32 * 16);
        vcpu.set_regs(regs);
        return "OK";
    }

    if (cmd[0] == 'm') {
        size_t comma = cmd.find(',');
        if (comma == std::string::npos) return "E01";
        uint64_t addr = std::stoull(cmd.substr(1, comma - 1), nullptr, 16);
        size_t len = std::stoull(cmd.substr(comma + 1), nullptr, 16);
        if (addr < mem_.gpa_base() || addr + len > mem_.gpa_base() + mem_.size()) return "E02";

        const uint8_t* ptr = mem_.host_ptr() + (addr - mem_.gpa_base());
        std::ostringstream oss;
        oss << std::hex << std::setfill('0');
        for (size_t i = 0; i < len; ++i) oss << std::setw(2) << static_cast<unsigned int>(ptr[i]);
        return oss.str();
    }

    if (cmd[0] == 'M') {
        size_t comma = cmd.find(',');
        size_t colon = cmd.find(':');
        if (comma == std::string::npos || colon == std::string::npos) return "E01";
        uint64_t addr = std::stoull(cmd.substr(1, comma - 1), nullptr, 16);
        size_t len = std::stoull(cmd.substr(comma + 1, colon - comma - 1), nullptr, 16);
        if (addr < mem_.gpa_base() || addr + len > mem_.gpa_base() + mem_.size()) return "E02";

        uint8_t* ptr = mem_.host_ptr() + (addr - mem_.gpa_base());
        const char* hex = cmd.c_str() + colon + 1;
        for (size_t i = 0; i < len && (colon + 1 + i * 2 + 1) < cmd.size(); ++i) {
            ptr[i] = parse_hex_byte(hex + i * 2);
        }
        return "OK";
    }

    if (cmd.rfind("Z0,", 0) == 0 || cmd.rfind("z0,", 0) == 0) {
        size_t second_comma = cmd.find(',', 3);
        uint64_t addr = std::stoull(cmd.substr(3, second_comma - 3), nullptr, 16);
        if (cmd[0] == 'Z') breakpoints_.insert(addr);
        else breakpoints_.erase(addr);
        return "OK";
    }

    if (cmd == "D") {
        close(client_fd_);
        client_fd_ = -1;
        return "OK";
    }

    (void)vm_running;
    return "";
}

}
