// libFuzzer target: hostile files.
//
// Everything bhv reads from disk on the user's say-so: kernel images (ELF,
// Mach-O, Linux Image, bzImage), snapshot files, device state inside a snapshot
// and JSON configuration. A bad file may be rejected with an exception; it may
// not crash, hang or write outside guest RAM.
//
//   ./build-fuzz/fuzz_files -max_total_time=300 corpus/
#include "bhv/boot_x86.hpp"
#include "bhv/config.hpp"
#include "bhv/devices.hpp"
#include "bhv/gpu.hpp"
#include "bhv/loader.hpp"
#include "bhv/net_input.hpp"
#include "bhv/serial.hpp"
#include "bhv/smp.hpp"
#include "bhv/snapshot.hpp"
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

using namespace bhv;

namespace {
constexpr uint64_t RAM = kHostArch == Arch::ARM64 ? 0x40000000 : 0;
constexpr size_t RAM_SIZE = 8 << 20;

GuestMemory* g_ram;
std::string g_file, g_disk;

void write_file(const std::string& path, const uint8_t* data, size_t size) {
    int fd = open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0 || (size && write(fd, data, size) != static_cast<ssize_t>(size))) std::abort();
    close(fd);
}

std::string temp_file(const char* name) {
    const char* dir = std::getenv("TMPDIR");
    std::string path = std::string(dir ? dir : "/tmp") + "/" + name + "_XXXXXX";
    int fd = mkstemp(path.data());
    if (fd < 0) std::abort();
    close(fd);
    return path;
}

// Loads `state` into a device, then uses the device the way a resumed guest would.
void resume(MmioDevice& dev, const uint8_t* state, size_t size, uint32_t queues) {
    ByteReader r(state, size);
    dev.load(r);
    for (uint32_t off = 0; off < 0x120; off += 4) dev.read(off, 4);
    for (uint32_t q = 0; q < queues; ++q) dev.write(0x050, q, 4);
    ByteWriter w;
    dev.save(w);
}
}

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    g_ram = new GuestMemory(RAM, RAM_SIZE);
    g_file = temp_file("bhv_fuzz_file");
    g_disk = temp_file("bhv_fuzz_disk");
    static const uint8_t zeros[16 * 512] = {0};
    write_file(g_disk, zeros, sizeof(zeros));
    std::atexit([] {
        unlink(g_file.c_str());
        unlink(g_disk.c_str());
    });
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 1) return 0;
    uint8_t kind = data[0];
    ++data;
    --size;
    try {
        switch (kind % 6) {
            case 0: {   // --kernel
                std::vector<uint8_t> image(data, data + size);
                LoadedKernel k = KernelLoader::load(image, *g_ram, RAM + 0x100000);
                if (kHostArch == Arch::X86_64) {
                    X86BootTables t;
                    setup_x86_boot(*g_ram, k, "console=ttyS0", 0x600000, 0x700000, 1 + kind % 8, t);
                }
                break;
            }
            case 1:     // --load-state, the whole file
                write_file(g_file, data, size);
                SnapshotManager::load(g_file, *g_ram);
                break;
            case 2: {   // the RAM image inside a snapshot
                static uint8_t page[16 * 4096];
                SnapshotManager::decompress_ram(data, size, page, sizeof(page));
                break;
            }
            case 3:     // --config
                VmConfig::parse_json(std::string(reinterpret_cast<const char*>(data), size));
                break;
            case 4: {   // device sections of a snapshot
                if (size < 1) break;
                uint8_t which = data[0];
                ++data;
                --size;
                switch (which % 6) {
                    case 0: { VirtioBlk d(g_disk, *g_ram, nullptr); resume(d, data, size, 1); break; }
                    case 1: {
                        VirtioGpu d(64, 48, *g_ram, nullptr);
                        resume(d, data, size, 2);
                        std::vector<uint32_t> px;
                        d.copy_framebuffer(px);
                        break;
                    }
                    case 2: { VirtioInput d(*g_ram, nullptr); resume(d, data, size, 2); d.push_key(30, true); break; }
                    case 3: { Pl011Uart d([](uint8_t) {}, nullptr); resume(d, data, size, 0); break; }
                    case 4: { Uart16550 d([](uint8_t) {}, nullptr); resume(d, data, size, 0); break; }
                    default: break;
                }
                break;
            }
            default: {  // interrupt-controller section of a snapshot
                GicV2 gic(4);
                ByteReader r(data, size);
                gic.load(r);
                for (uint32_t cpu = 0; cpu < 4; ++cpu) {
                    gic.irq_output(cpu);
                    uint64_t irq = gic.read_cpu(cpu, 0xC);
                    gic.write_cpu(cpu, 0x10, irq);
                    gic.write_cpu(cpu, 0x1000, irq);
                }
                for (uint32_t off = 0; off < 0x1000; off += 4) gic.read_dist(0, off, 4);
                break;
            }
        }
    } catch (const std::exception&) {
        // Rejecting a bad file is the correct outcome.
    }
    return 0;
}
