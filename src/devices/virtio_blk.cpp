#include "bhv/devices.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace bhv {

namespace {
constexpr uint32_t SECTOR = 512;
constexpr uint32_t QUEUE_MAX = 128;
constexpr uint64_t F_SEG_MAX = 1u << 2, F_RO = 1u << 5, F_BLK_SIZE = 1u << 6, F_FLUSH = 1u << 9;
constexpr uint32_t T_IN = 0, T_OUT = 1, T_FLUSH = 4, T_GET_ID = 8;
constexpr uint8_t S_OK = 0, S_IOERR = 1, S_UNSUPP = 2;

struct ReqHeader {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

bool full_io(int fd, uint8_t* p, size_t len, off_t off, bool write) {
    while (len > 0) {
        ssize_t n = write ? ::pwrite(fd, p, len, off) : ::pread(fd, p, len, off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        off += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}
}

VirtioBlk::Image VirtioBlk::open_image(const std::string& path) {
    bool ro = false;
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0 && (errno == EACCES || errno == EROFS || errno == EPERM)) {
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        ro = true;
    }
    if (fd < 0)
        throw std::runtime_error("[BHV VirtIO-blk] Failed to open disk image " + path + ": " + std::strerror(errno));
    off_t end = ::lseek(fd, 0, SEEK_END);
    if (end < 0) {
        ::close(fd);
        throw std::runtime_error("[BHV VirtIO-blk] Cannot determine size of " + path);
    }
    return {fd, ro, static_cast<uint64_t>(end)};
}

VirtioBlk::VirtioBlk(const std::string& image_path, GuestMemory& mem, IrqLine irq)
    : VirtioBlk(open_image(image_path), mem, std::move(irq)) {}

VirtioBlk::VirtioBlk(Image img, GuestMemory& mem, IrqLine irq)
    : VirtioDevice(mem, 2, 1, QUEUE_MAX, F_SEG_MAX | F_BLK_SIZE | F_FLUSH | (img.read_only ? F_RO : 0),
                   std::move(irq)),
      fd_(img.fd), read_only_(img.read_only), sectors_(img.bytes / SECTOR) {}

VirtioBlk::~VirtioBlk() {
    ::close(fd_);
}

uint8_t VirtioBlk::config_read(uint32_t offset) {
    uint8_t cfg[24] = {0};
    uint32_t seg_max = QUEUE_MAX - 2, blk_size = SECTOR;
    std::memcpy(cfg + 0, &sectors_, 8);
    std::memcpy(cfg + 12, &seg_max, 4);
    std::memcpy(cfg + 20, &blk_size, 4);
    return offset < sizeof(cfg) ? cfg[offset] : 0;
}

uint8_t VirtioBlk::transfer(const VirtqChain& c, uint32_t type, uint64_t sector, uint32_t& written) {
    bool write = type == T_OUT;
    size_t skip = write ? sizeof(ReqHeader) : 0;
    // Reads: the last writable byte is the status byte, not data.
    size_t len = write ? c.out_len() - skip : c.in_len() - 1;
    if (len % SECTOR || sector > sectors_ || len / SECTOR > sectors_ - sector) return S_IOERR;
    if (write && read_only_) return S_IOERR;

    off_t off = static_cast<off_t>(sector * SECTOR);
    for (const auto& b : write ? c.out : c.in) {
        if (skip >= b.len) { skip -= b.len; continue; }
        size_t n = std::min<size_t>(b.len - skip, len);
        if (!full_io(fd_, b.data + skip, n, off, write)) return S_IOERR;
        off += static_cast<off_t>(n);
        len -= n;
        skip = 0;
    }
    if (!write) written += static_cast<uint32_t>(c.in_len() - 1);
    return S_OK;
}

void VirtioBlk::on_notify(uint32_t queue) {
    VirtqChain c;
    bool any = false;
    while (pop(queue, c)) {
        any = true;
        ReqHeader req{};
        size_t in_len = c.in_len();
        if (in_len == 0) {   // nowhere to report a status
            push(queue, c, 0);
            continue;
        }
        uint32_t written = 1;
        uint8_t status = S_IOERR;
        if (c.copy_out(0, &req, sizeof(req)) == sizeof(req)) {
            switch (req.type) {
                case T_IN:
                case T_OUT:
                    status = transfer(c, req.type, req.sector, written);
                    break;
                case T_FLUSH:
                    status = ::fsync(fd_) == 0 ? S_OK : S_IOERR;
                    break;
                case T_GET_ID: {
                    char id[20] = "BHV-DISK-0";
                    written += static_cast<uint32_t>(c.copy_in(0, id, std::min(sizeof(id), in_len - 1)));
                    status = S_OK;
                    break;
                }
                default: status = S_UNSUPP; break;
            }
        }
        c.copy_in(in_len - 1, &status, 1);
        push(queue, c, written);
    }
    if (any) raise_queue_irq(queue);
}

}
