#pragma once
#include "bhv/boot_x86.hpp"
#include "bhv/bus.hpp"
#include "bhv/config.hpp"
#include "bhv/devices.hpp"
#include "bhv/gdb_stub.hpp"
#include "bhv/gpu.hpp"
#include "bhv/memory.hpp"
#include "bhv/net_input.hpp"
#include "bhv/smp.hpp"
#include "bhv/snapshot.hpp"
#include "bhv/vcpu.hpp"
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace bhv {

class Vm : private DebugTarget {
public:
    explicit Vm(VmConfig cfg);
    ~Vm() override;

    // Runs the guest to completion. Returns the process exit code.
    int run();
    // Async-signal-safe.
    void request_quit() { quit_requested_.store(true); }
    void request_snapshot() { snapshot_requested_.store(true); }

private:
    struct CpuSlot {
        std::unique_ptr<VCpu> vcpu;
        std::thread thread;
        std::condition_variable wake;    // WFI / PSCI-off wait
        bool parked = false;             // stopped at a safe point
        bool done = false;               // thread has left the run loop
        // Refreshed when parking so other threads can look at a stopped vCPU.
        RegState regs;
        MmuState mmu;
        bool regs_dirty = false;
        std::vector<uint8_t> state;      // filled when a snapshot asks for it
    };

    void create_devices();
    void boot_guest();
    IrqLine irq_line(uint32_t arm_spi, uint32_t x86_irq);
    void cpu_thread(uint32_t id);
    void cpu_loop(uint32_t id);
    void handle_exit(uint32_t id, VmExit& e);
    void port_io(VmExit& e);
    void wait_for_interrupt(uint32_t id);
    void wait_powered(uint32_t id);
    void park(uint32_t id);
    void wake_cpu(uint32_t id);
    void stop(const std::string& why, int code = 0);
    void fail(const std::string& what);

    bool may_run(uint32_t id) const;     // mtx_ held
    void wait_parked();                  // from a non-vCPU thread, after setting a hold
    void hold(bool& flag);
    void release(bool& flag);
    void take_snapshot();
    void restore_devices();
    std::vector<std::pair<std::string, MmioDevice*>> stateful_devices();
    void control_loop();

    uint32_t cpu_count() const override { return cfg_.cpus; }
    void debug_pause() override { hold(hold_debug_); }
    void debug_resume(int step_cpu) override;
    RegState debug_regs(uint32_t cpu) override;
    void debug_set_regs(uint32_t cpu, const RegState& regs) override;
    MmuState debug_mmu(uint32_t cpu) override;
    void debug_kill() override { stop("killed by debugger"); }

    VmConfig cfg_;
    std::unique_ptr<GuestMemory> ram_;
    std::unique_ptr<Backend> backend_;
    std::unique_ptr<GicV2> gic_;
    std::unique_ptr<PsciController> psci_;
    std::unique_ptr<Console> console_;
    std::unique_ptr<Uart> uart_;
    std::unique_ptr<VirtioBlk> blk_;
    std::unique_ptr<VirtioNet> net_;
    std::unique_ptr<VirtioGpu> gpu_;
    std::unique_ptr<VirtioInput> input_;
    MmioBus bus_;
    std::unique_ptr<GdbStub> gdb_;
    uint8_t cmos_index_ = 0;

    RegState boot_regs_{};
    X86BootTables boot_tables_{};
    std::unique_ptr<Snapshot> restore_;
    std::vector<CpuSlot> cpus_;

    std::mutex mtx_;                     // guards the run-state fields below
    std::condition_variable state_cv_;
    uint32_t created_ = 0;
    bool started_ = false;
    bool teardown_ = false;
    bool hold_debug_ = false;            // stopped by the debugger
    bool hold_snapshot_ = false;         // stopped while a snapshot is written
    int run_only_ = -1;                  // debugger single-step: only this vCPU may run
    bool want_state_ = false;

    std::atomic<bool> running_{true};
    std::atomic<bool> pause_flag_{false};
    std::atomic<bool> quit_requested_{false};
    std::atomic<bool> snapshot_requested_{false};
    std::string stop_reason_;
    int exit_code_ = 0;
};

}
