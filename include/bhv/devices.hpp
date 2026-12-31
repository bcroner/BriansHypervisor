#pragma once
#include "bhv/bus.hpp"
#include "bhv/memory.hpp"
#include "bhv/virtio.hpp"
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <termios.h>
#include <thread>

namespace bhv {

// Host side of the serial console: raw-mode tty handling and a reader thread.
// Ctrl-A is the escape key: Ctrl-A x quits, Ctrl-A s snapshots, Ctrl-A Ctrl-A
// sends a literal Ctrl-A. Everything else, Ctrl-C included, goes to the guest.
class Console {
public:
    explicit Console(const std::string& tty_path = "");
    ~Console();

    void start(std::function<void(const uint8_t*, size_t)> on_input,
               std::function<void()> on_quit, std::function<void()> on_snapshot);
    void stop();
    void write(const uint8_t* data, size_t len);

private:
    void reader();
    int in_fd_ = 0, out_fd_ = 1;
    bool owns_fds_ = false, raw_ = false;
    struct termios orig_{};
    int wake_[2] = {-1, -1};
    std::thread thread_;
    std::function<void(const uint8_t*, size_t)> on_input_;
    std::function<void()> on_quit_, on_snapshot_;
};

class Uart : public MmioDevice {
public:
    virtual void receive(const uint8_t* data, size_t len) = 0;
};

class Pl011Uart : public Uart {
public:
    static constexpr uint64_t MMIO_BASE = 0x09000000;
    static constexpr uint64_t MMIO_SIZE = 0x1000;
    static constexpr uint32_t SPI = 1;

    using Output = std::function<void(uint8_t)>;
    Pl011Uart(Output out, IrqLine irq) : out_(std::move(out)), irq_(std::move(irq)) {}

    uint64_t read(uint64_t offset, uint32_t size) override;
    void write(uint64_t offset, uint64_t value, uint32_t size) override;
    void receive(const uint8_t* data, size_t len) override;
    void save(ByteWriter& w) const override;
    void load(ByteReader& r) override;

private:
    uint32_t raw_status() const;
    void update_irq();
    Output out_;
    IrqLine irq_;
    mutable std::mutex mtx_;
    std::deque<uint8_t> rx_;
    uint32_t cr_ = 0x300, imsc_ = 0, ibrd_ = 0, fbrd_ = 0, lcr_ = 0, ifls_ = 0x12, dmacr_ = 0;
    uint32_t tx_ris_ = 0;
};

// 16550A on x86 port I/O (COM1).
class Uart16550 : public Uart {
public:
    static constexpr uint16_t PORT_BASE = 0x3F8;
    static constexpr uint32_t IRQ = 4;

    using Output = std::function<void(uint8_t)>;
    Uart16550(Output out, IrqLine irq) : out_(std::move(out)), irq_(std::move(irq)) {}

    uint64_t read(uint64_t offset, uint32_t size) override;
    void write(uint64_t offset, uint64_t value, uint32_t size) override;
    void receive(const uint8_t* data, size_t len) override;
    void save(ByteWriter& w) const override;
    void load(ByteReader& r) override;

private:
    uint8_t iir() const;
    void update_irq();
    Output out_;
    IrqLine irq_;
    mutable std::mutex mtx_;
    std::deque<uint8_t> rx_;
    uint8_t ier_ = 0, fcr_ = 0, lcr_ = 0, mcr_ = 0, scr_ = 0, dll_ = 1, dlm_ = 0;
    bool thre_pending_ = false;
};

class VirtioBlk : public VirtioDevice {
public:
    static constexpr uint64_t MMIO_BASE = 0x0A000000;
    static constexpr uint32_t SPI = 16;

    VirtioBlk(const std::string& image_path, GuestMemory& mem, IrqLine irq);
    ~VirtioBlk() override;
    bool read_only() const { return read_only_; }

protected:
    void on_notify(uint32_t queue) override;
    uint8_t config_read(uint32_t offset) override;

private:
    struct Image { int fd; bool read_only; uint64_t bytes; };
    static Image open_image(const std::string& path);
    VirtioBlk(Image img, GuestMemory& mem, IrqLine irq);
    uint8_t transfer(const VirtqChain& c, uint32_t type, uint64_t sector, uint32_t& written);

    int fd_;
    bool read_only_;
    uint64_t sectors_;
};

}
