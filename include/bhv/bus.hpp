#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace bhv {

class ByteWriter;
class ByteReader;

// Level-triggered interrupt output of a device.
using IrqLine = std::function<void(bool)>;

class MmioDevice {
public:
    virtual ~MmioDevice() = default;
    virtual uint64_t read(uint64_t offset, uint32_t size) = 0;
    virtual void write(uint64_t offset, uint64_t value, uint32_t size) = 0;
    virtual void save(ByteWriter&) const {}
    virtual void load(ByteReader&) {}
};

// Address decoder shared by all vCPUs. Devices do their own locking; the map
// itself is immutable once the guest is running.
class MmioBus {
public:
    void attach(const std::string& name, uint64_t base, uint64_t size, MmioDevice* dev) {
        regions_.push_back({name, base, size, dev});
    }
    bool read(uint64_t addr, uint32_t size, uint64_t& out) const {
        const Region* r = find(addr);
        out = r ? r->dev->read(addr - r->base, size) : 0;
        return r != nullptr;
    }
    bool write(uint64_t addr, uint64_t value, uint32_t size) const {
        const Region* r = find(addr);
        if (r) r->dev->write(addr - r->base, value, size);
        return r != nullptr;
    }

    struct Region {
        std::string name;
        uint64_t base, size;
        MmioDevice* dev;
    };
    const std::vector<Region>& regions() const { return regions_; }

private:
    const Region* find(uint64_t addr) const {
        for (const auto& r : regions_)
            if (addr >= r.base && addr - r.base < r.size) return &r;
        return nullptr;
    }
    std::vector<Region> regions_;
};

}
