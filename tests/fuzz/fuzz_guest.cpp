// libFuzzer target: a hostile guest.
//
// The input is a little program of guest actions (RAM writes, device register
// accesses, queue notifications, interrupt-controller accesses, PSCI calls) run
// against every device model and the software GIC. Nothing a guest does may
// reach host memory outside guest RAM, throw, or hang.
//
//   cmake -B build-fuzz -DBHV_FUZZ=ON -DCMAKE_CXX_COMPILER=clang++
//   cmake --build build-fuzz -j
//   ./build-fuzz/fuzz_guest -max_total_time=300 corpus/
//
// The network device opens host sockets for whatever the guest sends, so it is
// only fuzzed inside an empty network namespace (Linux, as root or with user
// namespaces). Elsewhere it is left out and a note is printed.
#include "bhv/devices.hpp"
#include "bhv/gpu.hpp"
#include "bhv/net_input.hpp"
#include "bhv/serial.hpp"
#include "bhv/smp.hpp"
#include "bhv/vcpu.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unistd.h>
#ifdef __linux__
#include <sched.h>
#endif

using namespace bhv;

namespace {
constexpr uint64_t RAM = 0x40000000;
constexpr size_t RAM_SIZE = 1 << 18;
constexpr size_t DISK_BYTES = 16 * 512;

GuestMemory* g_ram;
std::string g_disk;
int g_disk_fd = -1;
bool g_net = false;

// Reads the fuzz input; returns zeros once it runs out.
struct Input {
    const uint8_t* p;
    size_t left;
    bool empty() const { return left == 0; }
    template <typename T> T get() {
        T v{};
        size_t n = left < sizeof(T) ? left : sizeof(T);
        std::memcpy(&v, p, n);
        p += n;
        left -= n;
        return v;
    }
    // Values a guest would plausibly hand over: mostly addresses in or near RAM.
    uint64_t value() {
        uint8_t kind = get<uint8_t>();
        switch (kind % 6) {
            case 0: return get<uint8_t>();
            case 1: return RAM + get<uint32_t>() % RAM_SIZE;
            case 2: return RAM + RAM_SIZE - get<uint8_t>();
            case 3: return ~0ULL - get<uint8_t>();
            case 4: return get<uint32_t>();
            default: return get<uint64_t>();
        }
    }
    uint32_t size() { return 1u << (get<uint8_t>() % 4); }
};

struct Machine {
    GicV2 gic{4};
    PsciController psci{4};
    IrqLine spi(uint32_t n) { return [this, n](bool level) { gic.set_spi(n, level); }; }

    VirtioBlk blk{g_disk, *g_ram, spi(VirtioBlk::SPI)};
    VirtioGpu gpu{64, 48, *g_ram, spi(VirtioGpu::SPI)};
    VirtioInput input{*g_ram, spi(VirtioInput::SPI)};
    std::unique_ptr<VirtioNet> net;
    Pl011Uart pl011{[](uint8_t) {}, spi(Pl011Uart::SPI)};
    Uart16550 com1{[](uint8_t) {}, spi(2)};

    struct Dev { MmioDevice* dev; uint32_t span; uint32_t queues; uint32_t queue_size = 0; uint16_t avail[2] = {0, 0}; };
    std::vector<Dev> devs;

    Machine() {
        devs = {{&blk, 0x200, 1}, {&gpu, 0x200, 2}, {&input, 0x200, 2}, {&pl011, 0x1000, 0}, {&com1, 8, 0}};
        if (g_net) {
            net = std::make_unique<VirtioNet>(*g_ram, spi(VirtioNet::SPI), NetOptions{true});
            devs.push_back({net.get(), 0x200, 2});
        }
    }

    // What a correct driver does first, so that the fuzzer starts from live queues
    // instead of having to discover the whole handshake.
    void bring_up(Dev& d, uint32_t queue_size) {
        d.queue_size = queue_size;
        d.avail[0] = d.avail[1] = 0;
        MmioDevice& v = *d.dev;
        v.write(0x070, 0, 4);
        v.write(0x070, 1, 4);
        v.write(0x070, 3, 4);
        v.write(0x024, 0, 4);
        v.write(0x020, 1u << 28, 4);   // indirect descriptors
        v.write(0x024, 1, 4);
        v.write(0x020, 1, 4);          // VIRTIO_F_VERSION_1
        v.write(0x070, 11, 4);
        for (uint32_t q = 0; q < d.queues; ++q) {
            uint64_t base = RAM + 0x4000 + q * 0x3000ULL;
            v.write(0x030, q, 4);
            v.write(0x038, queue_size, 4);
            v.write(0x080, base, 4);
            v.write(0x084, base >> 32, 4);
            v.write(0x090, base + 0x1000, 4);
            v.write(0x094, (base + 0x1000) >> 32, 4);
            v.write(0x0A0, base + 0x2000, 4);
            v.write(0x0A4, (base + 0x2000) >> 32, 4);
            v.write(0x044, 1, 4);
        }
        v.write(0x070, 15, 4);
    }

    // One request, the way a driver queues it: up to four descriptors whose
    // address, length and flags the fuzzer may leave sane or replace.
    void submit(Dev& d, Input& in) {
        if (!d.queue_size) return;
        uint32_t q = in.get<uint8_t>() % d.queues;
        uint64_t base = RAM + 0x4000 + q * 0x3000ULL;
        uint8_t shape = in.get<uint8_t>();
        uint32_t count = 1 + shape % 4;
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t how = in.get<uint8_t>();
            struct { uint64_t addr; uint32_t len; uint16_t flags, next; } desc;
            desc.addr = RAM + 0x20000 + i * 0x2000ULL;
            desc.len = in.get<uint16_t>() % 0x2000;
            desc.flags = static_cast<uint16_t>((i + 1 < count ? 1 : 0) | ((how & 1) ? 2 : 0));
            desc.next = static_cast<uint16_t>(i + 1);
            if ((how & 0x0E) == 0x0E) desc.addr = in.value();
            if ((how & 0x30) == 0x30) desc.len = static_cast<uint32_t>(in.value());
            if ((how & 0xC0) == 0xC0) {
                desc.flags = in.get<uint16_t>();
                desc.next = in.get<uint16_t>();
            }
            g_ram->write_val(base + 16ULL * i, desc);
            // The start of each buffer comes from the input: request headers, frames.
            size_t n = in.get<uint16_t>() % 512;
            if (n > in.left) n = in.left;
            g_ram->write(RAM + 0x20000 + i * 0x2000ULL, in.p, n);
            in.p += n;
            in.left -= n;
        }
        uint16_t head = 0;
        g_ram->write_val(base + 0x1000 + 4 + 2ULL * (d.avail[q] % d.queue_size), head);
        g_ram->write_val(base + 0x1000 + 2, ++d.avail[q]);
        d.dev->write(0x050, q, 4);
    }
};

void isolate_network() {
    const char* want = std::getenv("BHV_FUZZ_NET");
    if (want && want[0] == '0') return;
#ifdef __linux__
    // A fresh namespace has no routes and loopback is down: connects fail at once
    // and no packet leaves the process.
    g_net = unshare(CLONE_NEWNET) == 0 || unshare(CLONE_NEWUSER | CLONE_NEWNET) == 0;
#endif
    if (!g_net)
        std::fprintf(stderr, "[fuzz_guest] No private network namespace; the network device is not fuzzed.\n");
}
}

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    isolate_network();
    g_ram = new GuestMemory(RAM, RAM_SIZE);
    const char* dir = std::getenv("TMPDIR");
    g_disk = std::string(dir ? dir : "/tmp") + "/bhv_fuzz_disk_XXXXXX";
    g_disk_fd = mkstemp(g_disk.data());
    if (g_disk_fd < 0) std::abort();
    std::atexit([] { unlink(g_disk.c_str()); });
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    // Same starting state every time, so that a crash reproduces from its input alone.
    std::memset(g_ram->host_ptr(), 0, RAM_SIZE);
    static const uint8_t zeros[DISK_BYTES] = {0};
    if (ftruncate(g_disk_fd, 0) != 0 || pwrite(g_disk_fd, zeros, DISK_BYTES, 0) != static_cast<ssize_t>(DISK_BYTES))
        std::abort();

    Machine m;
    Input in{data, size};
    while (!in.empty()) {
        uint8_t op = in.get<uint8_t>();
        Machine::Dev& d = m.devs[in.get<uint8_t>() % m.devs.size()];
        switch (op % 13) {
            case 0: {   // the guest writes its own memory
                uint32_t off = in.get<uint32_t>() % RAM_SIZE;
                size_t len = in.get<uint8_t>();
                if (len > in.left) len = in.left;
                if (len > RAM_SIZE - off) len = RAM_SIZE - off;
                std::memcpy(g_ram->host_ptr() + off, in.p, len);
                in.p += len;
                in.left -= len;
                break;
            }
            case 1: {
                uint32_t off = in.get<uint16_t>() % d.span;
                uint64_t v = in.value();
                d.dev->write(off, v, in.size());
                break;
            }
            case 2: {
                uint32_t off = in.get<uint16_t>() % d.span;
                d.dev->read(off, in.size());
                break;
            }
            case 3:
                if (d.queues) m.bring_up(d, 1u << (in.get<uint8_t>() % 9));
                break;
            case 4:
                if (d.queues) d.dev->write(0x050, in.get<uint8_t>() % 4, 4);
                break;
            case 5: {
                uint32_t cpu = in.get<uint8_t>() % 4;
                uint64_t off = in.get<uint16_t>();
                uint64_t v = in.value();
                if (op & 0x80) m.gic.write_dist(cpu, off, v, in.size());
                else m.gic.write_cpu(cpu, off, v);
                break;
            }
            case 6: {
                uint32_t cpu = in.get<uint8_t>() % 4;
                uint64_t off = in.get<uint16_t>();
                if (op & 0x80) m.gic.read_dist(cpu, off, in.size());
                else m.gic.read_cpu(cpu, off);
                m.gic.irq_output(cpu);
                break;
            }
            case 7: {   // things the host side does while the guest runs
                uint16_t a = in.get<uint16_t>();
                uint8_t b = in.get<uint8_t>();
                m.input.push_key(a, b & 1);
                m.input.push_pointer(a, b, 0x110, b & 2);
                m.pl011.receive(&b, 1);
                m.com1.receive(&b, 1);
                m.gic.set_ppi(b % 4, GicV2::VTIMER_PPI, b & 4);
                break;
            }
            case 8: {   // a snapshot taken at any moment must load again
                ByteWriter w;
                d.dev->save(w);
                auto bytes = w.take();
                ByteReader r(bytes);
                d.dev->load(r);
                ByteWriter g;
                m.gic.save(g);
                auto gb = g.take();
                ByteReader gr(gb);
                m.gic.load(gr);
                break;
            }
            case 9: {
                uint32_t cpu = in.get<uint8_t>() % 4;
                uint64_t fn = (op & 0x80) ? in.get<uint32_t>() : 0x84000000u | (in.get<uint8_t>() & 0x0F);
                if (op & 0x40) fn |= 0x40000000;
                uint64_t a1 = in.value(), a2 = in.value();
                m.psci.handle(cpu, fn, a1, a2, in.value());
                SecondaryBootSpec spec;
                m.psci.take_boot(in.get<uint8_t>() % 4, spec);
                break;
            }
            case 10: {   // the debugger walks page tables the guest wrote
                MmuState s;
                s.sctlr = s.cr0 = in.value();
                s.tcr = s.efer = in.get<uint64_t>();
                s.ttbr0 = s.cr3 = in.value();
                s.ttbr1 = s.cr4 = in.value();
                uint64_t va = in.get<uint64_t>();
                translate_arm64(s, *g_ram, va);
                translate_x86(s, *g_ram, va);
                break;
            }
            case 11:
                if (d.queues) m.submit(d, in);
                break;
            default: {
                std::vector<uint32_t> px;
                m.gpu.copy_framebuffer(px);
                break;
            }
        }
    }
    return 0;
}
