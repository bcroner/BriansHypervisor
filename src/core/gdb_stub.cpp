#include "bhv/gdb_stub.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cstring>
#include <iostream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace bhv {

namespace {
constexpr size_t MAX_PACKET = 0x4000;

int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string to_hex(const uint8_t* p, size_t n) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s += digits[p[i] >> 4];
        s += digits[p[i] & 15];
    }
    return s;
}

bool from_hex(const std::string& s, size_t pos, uint8_t* out, size_t n) {
    if (s.size() < pos || s.size() - pos < n * 2) return false;
    for (size_t i = 0; i < n; ++i) {
        int h = nibble(s[pos + 2 * i]), l = nibble(s[pos + 2 * i + 1]);
        if (h < 0 || l < 0) return false;
        out[i] = static_cast<uint8_t>(h << 4 | l);
    }
    return true;
}

// Parses hex digits at `pos`, leaving it at the first other character.
bool parse_num(const std::string& s, size_t& pos, uint64_t& v) {
    size_t start = pos;
    v = 0;
    while (pos < s.size() && nibble(s[pos]) >= 0) v = v << 4 | static_cast<uint64_t>(nibble(s[pos++]));
    return pos > start && pos - start <= 16;
}

bool parse_pair(const std::string& s, size_t pos, uint64_t& a, uint64_t& b, size_t& end) {
    if (!parse_num(s, pos, a) || pos >= s.size() || s[pos] != ',') return false;
    ++pos;
    if (!parse_num(s, pos, b)) return false;
    end = pos;
    return true;
}

// Register layout, in the order of the 'g' packet and target.xml.
struct RegDesc { size_t offset; size_t size; };

const std::vector<RegDesc>& reg_layout() {
    static const std::vector<RegDesc> layout = [] {
        std::vector<RegDesc> v;
        if (kHostArch == Arch::ARM64) {
            for (size_t i = 0; i < 31; ++i) v.push_back({offsetof(RegState, gpr) + i * 8, 8});
            v.push_back({offsetof(RegState, sp), 8});
            v.push_back({offsetof(RegState, pc), 8});
            v.push_back({offsetof(RegState, flags), 4});
        } else {
            for (size_t i = 0; i < 16; ++i) v.push_back({offsetof(RegState, gpr) + i * 8, 8});
            v.push_back({offsetof(RegState, pc), 8});
            v.push_back({offsetof(RegState, flags), 4});
            for (size_t i = 0; i < 6; ++i) v.push_back({offsetof(RegState, segs) + i * 4, 4});
        }
        return v;
    }();
    return layout;
}

std::string target_xml() {
    std::string x = "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\"><target version=\"1.0\">";
    auto reg = [&](const std::string& n, int bits, const char* type) {
        x += "<reg name=\"" + n + "\" bitsize=\"" + std::to_string(bits) + "\" type=\"" + type + "\"/>";
    };
    if (kHostArch == Arch::ARM64) {
        x += "<architecture>aarch64</architecture><feature name=\"org.gnu.gdb.aarch64.core\">";
        for (int i = 0; i < 31; ++i) reg("x" + std::to_string(i), 64, "int");
        reg("sp", 64, "data_ptr");
        reg("pc", 64, "code_ptr");
        reg("cpsr", 32, "int");
        x += "</feature>";
    } else {
        x += "<architecture>i386:x86-64</architecture><feature name=\"org.gnu.gdb.i386.core\">";
        for (const char* n : {"rax", "rbx", "rcx", "rdx", "rsi", "rdi"}) reg(n, 64, "int64");
        reg("rbp", 64, "data_ptr");
        reg("rsp", 64, "data_ptr");
        for (int i = 8; i < 16; ++i) reg("r" + std::to_string(i), 64, "int64");
        reg("rip", 64, "code_ptr");
        reg("eflags", 32, "int32");
        for (const char* n : {"cs", "ss", "ds", "es", "fs", "gs"}) reg(n, 32, "int32");
        // GDB insists on the x87 group; the values are not tracked.
        for (int i = 0; i < 8; ++i) reg("st" + std::to_string(i), 80, "i387_ext");
        for (const char* n : {"fctrl", "fstat", "ftag", "fiseg", "fioff", "foseg", "fooff", "fop"}) reg(n, 32, "int");
        x += "</feature>";
    }
    return x + "</target>";
}

std::vector<uint8_t> breakpoint_insn() {
    if (kHostArch == Arch::ARM64) return {0x00, 0x00, 0x20, 0xD4};   // brk #0
    return {0xCC};                                                   // int3
}
}

GdbStub::GdbStub(uint16_t port, GuestMemory& mem, DebugTarget& target) : port_(port), mem_(mem), target_(target) {
    server_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd_ < 0) throw std::runtime_error("[BHV GDB] Failed to create TCP socket");
    int one = 1;
    setsockopt(server_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port_);
    if (::bind(server_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || ::listen(server_fd_, 1) < 0 ||
        ::pipe(event_) != 0) {
        ::close(server_fd_);
        throw std::runtime_error("[BHV GDB] Failed to listen on port " + std::to_string(port_));
    }
}

GdbStub::~GdbStub() {
    notify_exit();
    // A stopped VM means the thread is blocked reading from the debugger.
    if (stopped_.load() && client_fd_ >= 0) ::shutdown(client_fd_, SHUT_RDWR);
    if (thread_.joinable()) thread_.join();
    for (int fd : {client_fd_, server_fd_, event_[0], event_[1]})
        if (fd >= 0) ::close(fd);
}

bool GdbStub::accept_client() {
    client_fd_ = ::accept(server_fd_, nullptr, nullptr);
    if (client_fd_ < 0) return false;
    int one = 1;
    setsockopt(client_fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    setsockopt(client_fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    no_ack_ = false;
    cur_cpu_ = 0;
    std::cerr << "[BHV GDB] Debugger attached.\n";
    return true;
}

void GdbStub::wait_for_connection() {
    std::cerr << "[BHV GDB] Listening on 127.0.0.1:" << port_ << " (gdb: target remote :" << port_
              << "   lldb: gdb-remote " << port_ << ")...\n";
    if (!accept_client()) throw std::runtime_error("[BHV GDB] accept() failed");
}

void GdbStub::start() {
    thread_ = std::thread([this] { serve(); });
}

void GdbStub::notify_stop(uint32_t cpu) {
    uint8_t msg = static_cast<uint8_t>(cpu);
    ssize_t n = ::write(event_[1], &msg, 1);
    (void)n;
}

void GdbStub::notify_exit() { notify_stop(0xFF); }

void GdbStub::send_packet(const std::string& payload) {
    uint8_t sum = 0;
    for (char c : payload) sum = static_cast<uint8_t>(sum + static_cast<uint8_t>(c));
    std::string pkt = "$" + payload + "#" + to_hex(&sum, 1);
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    for (size_t done = 0; done < pkt.size();) {
        ssize_t n = ::send(client_fd_, pkt.data() + done, pkt.size() - done, flags);
        if (n <= 0) return;   // recv_packet() will notice the disconnect
        done += static_cast<size_t>(n);
    }
}

bool GdbStub::recv_packet(std::string& out) {
    auto next = [&](char& c) { return ::recv(client_fd_, &c, 1, 0) == 1; };
    char c = 0;
    while (next(c)) {
        if (c == '\x03') { out = "\x03"; return true; }
        if (c != '$') continue;   // acks and noise
        out.clear();
        uint8_t sum = 0;
        while (true) {
            if (!next(c)) return false;
            if (c == '#') break;
            sum = static_cast<uint8_t>(sum + static_cast<uint8_t>(c));
            if (out.size() < MAX_PACKET * 2 + 64) out += c;
        }
        char want[2];
        if (!next(want[0]) || !next(want[1])) return false;
        bool ok = no_ack_ || sum == (nibble(want[0]) << 4 | nibble(want[1]));
        if (!no_ack_ && ::send(client_fd_, ok ? "+" : "-", 1, 0) != 1) return false;
        if (ok) return true;
    }
    return false;
}

std::string GdbStub::stop_reply(uint32_t cpu) {
    cur_cpu_ = cpu;
    uint8_t tid = static_cast<uint8_t>(cpu + 1);
    return "T05thread:" + to_hex(&tid, 1) + ";";
}

void GdbStub::serve() {
    bool attached = client_fd_ >= 0;

    auto detach = [&] {
        clear_breakpoints();
        ::close(client_fd_);
        client_fd_ = -1;
        attached = false;
        std::cerr << "[BHV GDB] Debugger detached.\n";
        if (stopped_.load()) target_.debug_resume(-1);
        stopped_.store(false);
    };

    target_.debug_pause();   // wait for the vCPUs to reach the hold point
    while (true) {
        if (!stopped_.load() || !attached) {
            struct pollfd p[2] = {{event_[0], POLLIN, 0}, {attached ? client_fd_ : server_fd_, POLLIN, 0}};
            if (::poll(p, 2, -1) < 0) continue;
            if (p[0].revents) {
                uint8_t cpu = 0;
                if (::read(event_[0], &cpu, 1) != 1) continue;
                if (cpu == 0xFF) {   // VM is gone
                    if (attached) send_packet("W00");
                    return;
                }
                if (!attached) {     // leftover trap from a debugger that went away
                    target_.debug_pause();
                    target_.debug_resume(-1);
                    continue;
                }
                target_.debug_pause();
                stopped_.store(true);
                send_packet(stop_reply(cpu));
                continue;
            }
            if (!attached) {
                if (!accept_client()) continue;
                attached = true;
                target_.debug_pause();
                stopped_.store(true);
                continue;
            }
        }

        std::string cmd;
        if (!recv_packet(cmd)) { detach(); continue; }
        if (cmd == "\x03") {
            if (stopped_.load()) continue;
            target_.debug_pause();
            stopped_.store(true);
            send_packet("T02thread:01;");
            cur_cpu_ = 0;
            continue;
        }
        if (!stopped_.load()) continue;
        if (cmd == "k") {
            target_.debug_kill();
            clear_breakpoints();
            target_.debug_resume(-1);
            return;
        }
        bool resume = false, leave = false;
        int step_cpu = -1;
        std::string reply = handle(cmd, resume, step_cpu, leave);
        if (leave) {
            send_packet("OK");
            detach();
        } else if (resume) {
            // Other vCPUs may have trapped at the same moment. They have not moved, so
            // they will simply hit the breakpoint again: forget those reports.
            struct pollfd p{event_[0], POLLIN, 0};
            bool gone = false;
            while (::poll(&p, 1, 0) > 0) {
                uint8_t cpu = 0;
                if (::read(event_[0], &cpu, 1) == 1 && cpu == 0xFF) gone = true;
            }
            if (gone) notify_exit();
            stopped_.store(false);
            target_.debug_resume(step_cpu);
        } else {
            send_packet(reply);
        }
    }
}

std::string GdbStub::read_regs(uint32_t cpu) {
    RegState regs = target_.debug_regs(cpu);
    std::string s;
    for (const auto& r : reg_layout()) s += to_hex(reinterpret_cast<const uint8_t*>(&regs) + r.offset, r.size);
    if (kHostArch == Arch::X86_64) s += std::string((8 * 10 + 8 * 4) * 2, '0');
    return s;
}

bool GdbStub::write_regs(uint32_t cpu, const std::string& hex) {
    RegState regs = target_.debug_regs(cpu);
    size_t pos = 0;
    for (const auto& r : reg_layout()) {
        if (!from_hex(hex, pos, reinterpret_cast<uint8_t*>(&regs) + r.offset, r.size)) return false;
        pos += r.size * 2;
    }
    target_.debug_set_regs(cpu, regs);
    return true;
}

// Guest-virtual access through the current vCPU's page tables.
bool GdbStub::access(uint64_t addr, uint8_t* buf, size_t len, bool write) {
    MmuState mmu = target_.debug_mmu(cur_cpu_);
    while (len > 0) {
        size_t n = std::min<size_t>(len, 4096 - (addr & 4095));
        auto gpa = translate_va(mmu, mem_, addr);
        uint8_t* p = gpa ? mem_.ptr(*gpa, n) : nullptr;
        if (!p) return false;
        if (write) {
            std::memcpy(p, buf, n);
            __builtin___clear_cache(reinterpret_cast<char*>(p), reinterpret_cast<char*>(p + n));
        } else {
            std::memcpy(buf, p, n);
        }
        addr += n;
        buf += n;
        len -= n;
    }
    return true;
}

std::string GdbStub::read_memory(uint64_t addr, uint64_t len) {
    std::vector<uint8_t> buf(std::min<uint64_t>(len, MAX_PACKET / 2 - 32));
    if (!access(addr, buf.data(), buf.size(), false)) {
        // Return what is readable up to the end of the first page.
        buf.resize(std::min<size_t>(buf.size(), 4096 - (addr & 4095)));
        if (!access(addr, buf.data(), buf.size(), false)) return "E0e";
    }
    for (const auto& [va, bp] : breakpoints_)   // hide our own patches
        for (size_t i = 0; i < bp.second.size(); ++i)
            if (va + i - addr < buf.size()) buf[va + i - addr] = bp.second[i];
    return to_hex(buf.data(), buf.size());
}

bool GdbStub::set_breakpoint(uint64_t addr, bool insert) {
    auto it = breakpoints_.find(addr);
    auto insn = breakpoint_insn();
    if (insert) {
        if (it != breakpoints_.end()) return true;
        std::vector<uint8_t> orig(insn.size());
        auto gpa = translate_va(target_.debug_mmu(cur_cpu_), mem_, addr);
        if (!gpa || !access(addr, orig.data(), orig.size(), false) ||
            !access(addr, insn.data(), insn.size(), true)) return false;
        std::lock_guard<std::mutex> lock(bp_mtx_);
        breakpoints_[addr] = {*gpa, orig};
        return true;
    }
    if (it == breakpoints_.end()) return true;
    // Restore by physical address: the mapping may have changed since.
    const auto& [gpa, orig] = it->second;
    uint8_t* p = mem_.ptr(gpa, orig.size());
    if (p && std::memcmp(p, insn.data(), insn.size()) == 0) {
        std::memcpy(p, orig.data(), orig.size());
        __builtin___clear_cache(reinterpret_cast<char*>(p), reinterpret_cast<char*>(p + orig.size()));
    }
    std::lock_guard<std::mutex> lock(bp_mtx_);
    breakpoints_.erase(it);
    return true;
}

bool GdbStub::owns_breakpoint(uint64_t gpa) {
    std::lock_guard<std::mutex> lock(bp_mtx_);
    for (const auto& [va, bp] : breakpoints_)
        if (bp.first == gpa) return true;
    return false;
}

void GdbStub::clear_breakpoints() {
    while (!breakpoints_.empty()) set_breakpoint(breakpoints_.begin()->first, false);
}

std::string GdbStub::handle(const std::string& cmd, bool& resume, int& step_cpu, bool& detach) {
    auto starts = [&](const char* p) { return cmd.rfind(p, 0) == 0; };
    auto thread_arg = [&](size_t pos) -> int {   // -1/0 mean "any"
        if (pos >= cmd.size() || cmd[pos] == '-') return -1;
        uint64_t t = 0;
        if (!parse_num(cmd, pos, t) || t == 0) return -1;
        return t <= target_.cpu_count() ? static_cast<int>(t - 1) : -2;
    };
    if (cmd.empty()) return "";

    if (cmd == "?") return stop_reply(cur_cpu_);
    if (starts("qSupported")) return "PacketSize=4000;QStartNoAckMode+;qXfer:features:read+;swbreak-;hwbreak-;vContSupported+";
    if (cmd == "QStartNoAckMode") { no_ack_ = true; return "OK"; }
    if (cmd == "qAttached") return "1";
    if (cmd == "qC") { uint8_t t = static_cast<uint8_t>(cur_cpu_ + 1); return "QC" + to_hex(&t, 1); }
    if (cmd == "qfThreadInfo") {
        std::string s = "m";
        for (uint32_t i = 0; i < target_.cpu_count(); ++i) {
            uint8_t t = static_cast<uint8_t>(i + 1);
            s += (i ? "," : "") + to_hex(&t, 1);
        }
        return s;
    }
    if (cmd == "qsThreadInfo") return "l";
    if (starts("qThreadExtraInfo,")) {
        int t = thread_arg(17);
        std::string s = "vCPU " + std::to_string(t < 0 ? 0 : t);
        return to_hex(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
    if (starts("qXfer:features:read:target.xml:")) {
        uint64_t off = 0, len = 0;
        size_t end = 0;
        if (!parse_pair(cmd, 31, off, len, end)) return "E01";
        std::string xml = target_xml();
        if (off >= xml.size()) return "l";
        std::string part = xml.substr(off, std::min<uint64_t>(len, MAX_PACKET - 8));
        return (off + part.size() >= xml.size() ? "l" : "m") + part;
    }
    if (cmd[0] == 'H' && cmd.size() >= 2) {
        int t = thread_arg(2);
        if (t == -2) return "E01";
        if (cmd[1] == 'g' && t >= 0) cur_cpu_ = static_cast<uint32_t>(t);
        return "OK";
    }
    if (cmd[0] == 'T') return thread_arg(1) >= 0 ? "OK" : "E01";
    if (cmd == "vCont?") return "vCont;c;C;s;S";
    if (starts("vCont;")) {
        // A step request wins; other threads stay put while one is stepped.
        resume = true;
        for (size_t pos = 5; pos != std::string::npos && pos + 1 < cmd.size(); pos = cmd.find(';', pos + 1)) {
            char act = cmd[pos + 1];
            if (act != 's' && act != 'S') continue;
            size_t next = cmd.find(';', pos + 1), colon = cmd.find(':', pos + 1);
            int t = colon != std::string::npos && (next == std::string::npos || colon < next) ? thread_arg(colon + 1) : -1;
            step_cpu = t >= 0 ? t : static_cast<int>(cur_cpu_);
            break;
        }
        return "";
    }
    if (cmd[0] == 'c' || cmd[0] == 's') {
        size_t pos = 1;
        uint64_t addr = 0;
        if (parse_num(cmd, pos, addr)) {
            RegState r = target_.debug_regs(cur_cpu_);
            r.pc = addr;
            target_.debug_set_regs(cur_cpu_, r);
        }
        resume = true;
        if (cmd[0] == 's') step_cpu = static_cast<int>(cur_cpu_);
        return "";
    }
    if (cmd[0] == 'D') { detach = true; return "OK"; }
    if (cmd == "g") return read_regs(cur_cpu_);
    if (cmd[0] == 'G') return write_regs(cur_cpu_, cmd.substr(1)) ? "OK" : "E01";
    if (cmd[0] == 'p' || cmd[0] == 'P') {
        size_t pos = 1;
        uint64_t n = 0;
        if (!parse_num(cmd, pos, n)) return "E01";
        if (n >= reg_layout().size()) return cmd[0] == 'p' ? "xxxxxxxx" : "E01";
        const RegDesc& d = reg_layout()[n];
        RegState r = target_.debug_regs(cur_cpu_);
        auto* p = reinterpret_cast<uint8_t*>(&r) + d.offset;
        if (cmd[0] == 'p') return to_hex(p, d.size);
        if (pos >= cmd.size() || cmd[pos] != '=' || !from_hex(cmd, pos + 1, p, d.size)) return "E01";
        target_.debug_set_regs(cur_cpu_, r);
        return "OK";
    }
    if (cmd[0] == 'm') {
        uint64_t addr = 0, len = 0;
        size_t end = 0;
        return parse_pair(cmd, 1, addr, len, end) ? read_memory(addr, len) : "E01";
    }
    if (cmd[0] == 'M') {
        uint64_t addr = 0, len = 0;
        size_t end = 0;
        if (!parse_pair(cmd, 1, addr, len, end) || end >= cmd.size() || cmd[end] != ':' || len > MAX_PACKET) return "E01";
        std::vector<uint8_t> buf(len);
        if (!from_hex(cmd, end + 1, buf.data(), len)) return "E01";
        return access(addr, buf.data(), len, true) ? "OK" : "E0e";
    }
    if (starts("Z0,") || starts("z0,")) {
        size_t pos = 3;
        uint64_t addr = 0;
        if (!parse_num(cmd, pos, addr)) return "E01";
        return set_breakpoint(addr, cmd[0] == 'Z') ? "OK" : "E0e";
    }
    return "";   // unsupported
}

}
