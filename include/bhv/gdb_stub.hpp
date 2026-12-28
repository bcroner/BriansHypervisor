#pragma once
#include "bhv/vcpu.hpp"
#include "bhv/memory.hpp"
#include <cstdint>
#include <string>
#include <atomic>
#include <mutex>
#include <unordered_set>

namespace bhv {

class GdbStub {
public:
    GdbStub(uint16_t port, GuestMemory& mem);
    ~GdbStub();

    void wait_for_connection();
    bool is_connected() const { return client_fd_ >= 0; }

    bool should_break(uint64_t pc);
    void handle_stop(VCpu& vcpu, std::atomic<bool>& vm_running);

private:
    std::string recv_packet();
    void send_packet(const std::string& payload);
    void send_raw(const char* data, size_t len);
    std::string process_command(const std::string& cmd, VCpu& vcpu, std::atomic<bool>& vm_running);

    uint16_t port_;
    GuestMemory& mem_;
    int server_fd_ = -1;
    int client_fd_ = -1;
    std::mutex gdb_mtx_;
    std::atomic<bool> single_step_{false};
    std::unordered_set<uint64_t> breakpoints_;
};

}
