#pragma once
#include "bhv/memory.hpp"
#include "bhv/vcpu.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace bhv {

// What the stub needs from the VM. All accessors are only used while paused.
class DebugTarget {
public:
    virtual ~DebugTarget() = default;
    virtual uint32_t cpu_count() const = 0;
    virtual void debug_pause() = 0;                    // returns once every vCPU is parked
    virtual void debug_resume(int step_cpu) = 0;       // -1: run all; else step just that vCPU
    virtual RegState debug_regs(uint32_t cpu) = 0;
    virtual void debug_set_regs(uint32_t cpu, const RegState& regs) = 0;
    virtual MmuState debug_mmu(uint32_t cpu) = 0;
    virtual void debug_kill() = 0;
};

// GDB Remote Serial Protocol server (all-stop), one debugger at a time.
class GdbStub {
public:
    GdbStub(uint16_t port, GuestMemory& mem, DebugTarget& target);
    ~GdbStub();

    void wait_for_connection();
    void start();                       // begin serving; the VM must already be paused
    void notify_stop(uint32_t cpu);     // a vCPU hit a breakpoint or finished a step
    void notify_exit();
    // Whether the debugger planted a breakpoint at this guest-physical address. Any thread.
    bool owns_breakpoint(uint64_t gpa);
    uint16_t port() const { return port_; }

private:
    void serve();
    bool accept_client();
    bool recv_packet(std::string& out);  // false: disconnected
    void send_packet(const std::string& payload);
    std::string handle(const std::string& cmd, bool& resume, int& step_cpu, bool& detach);
    std::string read_regs(uint32_t cpu);
    bool write_regs(uint32_t cpu, const std::string& hex);
    std::string read_memory(uint64_t addr, uint64_t len);
    bool access(uint64_t addr, uint8_t* buf, size_t len, bool write);
    bool set_breakpoint(uint64_t addr, bool insert);
    void clear_breakpoints();
    std::string stop_reply(uint32_t cpu);

    uint16_t port_;
    GuestMemory& mem_;
    DebugTarget& target_;
    int server_fd_ = -1;
    int client_fd_ = -1;
    int event_[2] = {-1, -1};
    uint32_t cur_cpu_ = 0;
    bool no_ack_ = false;
    std::atomic<bool> stopped_{true};    // the VM starts out held at its entry point
    std::mutex bp_mtx_;                  // breakpoints_ is written by the stub's thread only
    std::map<uint64_t, std::pair<uint64_t, std::vector<uint8_t>>> breakpoints_;  // va -> (gpa, original)
    std::thread thread_;
};

}
