#pragma once
#include "bhv/memory.hpp"
#include <cstdint>
#include <string>
#include <fstream>
#include <deque>
#include <termios.h>

namespace bhv {

class Pl011Uart {
public:
    static constexpr uint64_t MMIO_BASE = 0x09000000;
    static constexpr uint64_t MMIO_SIZE = 0x1000;

    explicit Pl011Uart(const std::string& tty_path = "");
    ~Pl011Uart();

    void enable_raw_stdin();
    void restore_stdin();
    void poll_stdin();

    uint64_t read(uint64_t offset);
    void write(uint64_t offset, uint64_t value);

private:
    int in_fd_ = 0;
    int out_fd_ = 1;
    bool owns_fds_ = false;
    std::deque<uint8_t> rx_fifo_;
    uint32_t control_ = 0x0301;
    uint32_t imsc_ = 0;
    bool raw_enabled_ = false;
    struct termios orig_termios_{};
};

class VirtioBlk {
public:
    static constexpr uint64_t MMIO_BASE = 0x0A000000;
    static constexpr uint64_t MMIO_SIZE = 0x1000;

    explicit VirtioBlk(const std::string& image_path, GuestMemory& mem);
    ~VirtioBlk();

    uint64_t read(uint64_t offset);
    void write(uint64_t offset, uint64_t value);

private:
    void process_queue();

    GuestMemory& mem_;
    std::fstream disk_;
    uint64_t capacity_sectors_ = 0;
    uint32_t status_ = 0;
    uint32_t driver_features_ = 0;
    uint32_t queue_sel_ = 0;
    uint32_t queue_num_ = 128;
    uint32_t queue_ready_ = 0;
    uint64_t desc_addr_ = 0;
    uint64_t avail_addr_ = 0;
    uint64_t used_addr_ = 0;
    uint16_t last_avail_idx_ = 0;
    uint32_t interrupt_status_ = 0;
};

}
