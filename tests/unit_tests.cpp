// Unit tests for everything that does not need a hypervisor: the software GIC,
// PSCI, VirtIO devices (through a tiny driver), NAT, loaders, snapshots, the
// device tree and the GDB protocol.
#include "bhv/boot_x86.hpp"
#include "bhv/config.hpp"
#include "bhv/devices.hpp"
#include "bhv/fdt.hpp"
#include "bhv/gdb_stub.hpp"
#include "bhv/gpu.hpp"
#include "bhv/loader.hpp"
#include "bhv/net_input.hpp"
#include "bhv/serial.hpp"
#include "bhv/smp.hpp"
#include "bhv/snapshot.hpp"
#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <random>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace bhv;

static int g_failures = 0, g_checks = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failures; \
    std::fprintf(stderr, "  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
template <typename F> static bool throws(F f) {
    try { f(); } catch (const std::exception&) { return true; }
    return false;
}

static std::vector<std::pair<const char*, std::function<void()>>>& tests() {
    static std::vector<std::pair<const char*, std::function<void()>>> t;
    return t;
}
struct Register { Register(const char* n, std::function<void()> f) { tests().emplace_back(n, std::move(f)); } };
#define TEST(name) static void name(); static Register reg_##name(#name, name); static void name()

constexpr uint64_t RAM = 0x40000000;

struct TempFile {
    std::string path;
    explicit TempFile(const std::vector<uint8_t>& data = {}) {
        const char* dir = std::getenv("TMPDIR");
        std::string t = std::string(dir ? dir : "/tmp") + "/bhv_test_XXXXXX";
        int fd = mkstemp(t.data());
        if (fd < 0) std::abort();
        close(fd);
        path = t;
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    ~TempFile() { unlink(path.c_str()); }
    std::vector<uint8_t> read() const {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
};

// ------------------------------------------------------------- basic pieces

TEST(memory_bounds) {
    GuestMemory m(RAM, 1 << 20);
    CHECK(m.ptr(RAM, 1 << 20));
    CHECK(!m.ptr(RAM, (1 << 20) + 1));
    CHECK(!m.ptr(RAM - 1, 1));
    CHECK(!m.ptr(RAM + (1 << 20) - 4, 8));
    CHECK(!m.ptr(~0ULL - 3, 8));
    CHECK(!m.ptr(RAM + 16, ~0ULL - 8));
    uint8_t b[8] = {0};
    CHECK(!m.load_binary(~0ULL - 3, b, 8));
}

TEST(config_json) {
    auto c = VmConfig::parse_json(R"({ "name": "a \"b\" kernel", "cpus": 2, "ram_mb": 512,
        "cmdline": "x=1, y:2 }", "net": true, "gui": false, "gdb_port": 1234, "disk": "" })");
    CHECK(c.name == "a \"b\" kernel" && c.cpus == 2 && c.ram_mb == 512);
    CHECK(c.cmdline == "x=1, y:2 }" && c.net && !c.gui && c.gdb_port == 1234 && c.kernel.empty());
    CHECK(throws([] { VmConfig::parse_json("{ \"cpus\": \"many\" }"); }));
    CHECK(throws([] { VmConfig::parse_json("{ \"cpu\": 2 }"); }));
    CHECK(throws([] { VmConfig::parse_json("{ \"cpus\": 2 "); }));
    CHECK(throws([] { VmConfig::parse_json("{ \"net\": maybe }"); }));
}

TEST(fdt_structure) {
    FdtConfig f;
    f.cpu_mpidrs = {0, 1, 2};
    f.has_virtio_net = true;
    f.bootargs = "console=ttyAMA0";
    f.initrd_start = 0x44000000;
    f.initrd_end = 0x44001000;
    for (uint32_t gic : {2u, 3u}) {
        f.gic_version = gic;
        auto d = FdtBuilder::build(f);
        auto be = [&](size_t o) { return static_cast<uint32_t>(d[o] << 24 | d[o + 1] << 16 | d[o + 2] << 8 | d[o + 3]); };
        CHECK(be(0) == 0xD00DFEED && be(4) == d.size());
        size_t p = be(8), strings = be(12);
        int depth = 0, cpus = 0, virtio = 0;
        bool done = false, balanced = true;
        std::string compat_gic;
        while (!done && p < strings) {
            uint32_t tok = be(p);
            p += 4;
            if (tok == 1) {
                std::string n(reinterpret_cast<char*>(&d[p]));
                cpus += n.rfind("cpu@", 0) == 0;
                virtio += n.rfind("virtio_mmio@", 0) == 0;
                p = (p + n.size() + 4) & ~size_t{3};
                ++depth;
            } else if (tok == 2) {
                balanced = balanced && --depth >= 0;
            } else if (tok == 3) {
                uint32_t len = be(p), name = be(p + 4);
                std::string n(reinterpret_cast<char*>(&d[strings + name]));
                std::string v(reinterpret_cast<char*>(&d[p + 8]), len ? strnlen(reinterpret_cast<char*>(&d[p + 8]), len) : 0);
                if (n == "compatible" && v.find("gic") != std::string::npos) compat_gic = v;
                p = (p + 8 + len + 3) & ~size_t{3};
            } else {
                CHECK(tok == 9);
                done = true;
            }
        }
        CHECK(done && balanced && depth == 0 && cpus == 3 && virtio == 1);
        CHECK(compat_gic == (gic == 3 ? "arm,gic-v3" : "arm,cortex-a15-gic"));
    }
}

TEST(snapshot_roundtrip) {
    GuestMemory a(RAM, 1 << 20), b(RAM, 1 << 20), small(RAM, 1 << 19);
    std::mt19937 rng(1);
    for (size_t i = 0; i < 3 * 4096; ++i) a.host_ptr()[8192 + i] = static_cast<uint8_t>(rng());   // incompressible
    std::memset(a.host_ptr() + 65536, 0x5A, 9000);
    for (int i = 0; i < 4096; ++i) a.host_ptr()[131072 + i] = static_cast<uint8_t>(i / 3);
    b.host_ptr()[5] = 7;   // stale data must disappear
    Snapshot s;
    s.arch = 1;
    s.num_cpus = 2;
    s.sections["vcpu0"] = {1, 2, 3};
    s.sections["empty"] = {};
    TempFile f;
    SnapshotManager::save(f.path, a, s);
    Snapshot r = SnapshotManager::load(f.path, b);
    CHECK(std::memcmp(a.host_ptr(), b.host_ptr(), a.size()) == 0);
    CHECK(r.num_cpus == 2 && r.section("vcpu0") == s.sections["vcpu0"] && r.section("empty").empty());
    CHECK(throws([&] { r.section("missing"); }));
    CHECK(throws([&] { SnapshotManager::load(f.path, small); }));
    auto bytes = f.read();
    CHECK(bytes.size() < 40000);
    for (size_t cut : {size_t{0}, size_t{10}, size_t{60}, bytes.size() / 2, bytes.size() - 1}) {
        TempFile t(std::vector<uint8_t>(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(cut)));
        CHECK(throws([&] { SnapshotManager::load(t.path, b); }));
    }
    for (int i = 0; i < 300; ++i) {   // flipped bytes must never crash or write outside RAM
        auto bad = bytes;
        bad[rng() % bad.size()] ^= static_cast<uint8_t>(1 + rng() % 255);
        TempFile t(bad);
        try { SnapshotManager::load(t.path, b); } catch (const std::exception&) {}
    }
}

// ----------------------------------------------------------------- loaders

static std::vector<uint8_t> make_elf(uint64_t vaddr, uint64_t paddr, uint64_t entry, uint64_t memsz) {
    std::vector<uint8_t> e(0x200, 0);
    auto put = [&](size_t o, auto v) { std::memcpy(&e[o], &v, sizeof(v)); };
    put(0, uint32_t{0x464C457F});
    e[4] = 2;
    e[5] = 1;
    put(18, uint16_t(kHostArch == Arch::ARM64 ? 183 : 62));
    put(24, entry);
    put(32, uint64_t{64});
    put(54, uint16_t{56});
    put(56, uint16_t{1});
    put(64, uint32_t{1});
    put(72, uint64_t{0x100});
    put(80, vaddr);
    put(88, paddr);
    put(96, uint64_t{0x100});
    put(104, memsz);
    for (size_t i = 0; i < 0x100; ++i) e[0x100 + i] = static_cast<uint8_t>(i);
    return e;
}

TEST(loader_elf) {
    GuestMemory m(RAM, 32 << 20);
    std::memset(m.host_ptr(), 0xEE, m.size());
    auto r = KernelLoader::load(make_elf(RAM + 0x1000, RAM + 0x1000, RAM + 0x1010, 0x300), m, RAM);
    CHECK(r.format == BinaryFormat::Elf64 && r.entry_gpa == RAM + 0x1010 && r.end_gpa == RAM + 0x1300);
    CHECK(m.host_ptr()[0x1005] == 5 && m.host_ptr()[0x1100] == 0 && m.host_ptr()[0x12FF] == 0 && m.host_ptr()[0x1300] == 0xEE);
    // Linked at a kernel virtual address: moved into RAM as a block, entry follows.
    r = KernelLoader::load(make_elf(0xFFFFFF8000081000ULL, 0, 0xFFFFFF8000081020ULL, 0x100), m, RAM);
    CHECK(r.entry_gpa == RAM + 0x81020 && m.host_ptr()[0x81021] == 0x21);
    // Virtual entry with a separate physical load address.
    r = KernelLoader::load(make_elf(0xFFFF000000000000ULL, RAM + 0x4000, 0xFFFF000000000008ULL, 0x100), m, RAM);
    CHECK(r.entry_gpa == RAM + 0x4008);
    CHECK(throws([&] { KernelLoader::load(make_elf(RAM, RAM, RAM, 64ULL << 20), m, RAM); }));
    CHECK(throws([&] { KernelLoader::load(make_elf(RAM, RAM, RAM + 0x5000, 0x100), m, RAM); }));
    CHECK(throws([&] { KernelLoader::load(make_elf(RAM, RAM, RAM, ~0ULL - 0x1000), m, RAM); }));
    auto wrong = make_elf(RAM, RAM, RAM, 0x100);
    wrong[18] ^= 0xFF;
    CHECK(throws([&] { KernelLoader::load(wrong, m, RAM); }));
    CHECK(throws([&] { KernelLoader::load(std::vector<uint8_t>{0x1F, 0x8B, 8, 0}, m, RAM); }));
    CHECK(throws([&] { KernelLoader::load(std::vector<uint8_t>{}, m, RAM); }));
    r = KernelLoader::load(std::vector<uint8_t>{1, 2, 3, 4}, m, RAM + 0x100);
    CHECK(r.format == BinaryFormat::RawFlat && r.entry_gpa == RAM + 0x100 && m.host_ptr()[0x103] == 4);
}

TEST(loader_linux_image) {
    GuestMemory m(kHostArch == Arch::ARM64 ? RAM : 0, 32 << 20);
    if (kHostArch == Arch::ARM64) {
        std::vector<uint8_t> img(0x1000, 0);
        uint64_t image_size = 0x200000;
        std::memcpy(&img[16], &image_size, 8);
        std::memcpy(&img[56], "ARM\x64", 4);
        auto r = KernelLoader::load(img, m, RAM);
        CHECK(r.entry_gpa == RAM && r.end_gpa == RAM + image_size);   // text_offset 0 is honoured
        image_size = 64 << 20;
        std::memcpy(&img[16], &image_size, 8);
        CHECK(throws([&] { KernelLoader::load(img, m, RAM); }));
    } else {
        std::vector<uint8_t> bz(0x3000, 0);
        auto put = [&](size_t o, auto v) { std::memcpy(&bz[o], &v, sizeof(v)); };
        bz[0x1F1] = 1;
        put(0x1FE, uint16_t{0xAA55});
        bz[0x201] = 0x6A;
        put(0x202, uint32_t{0x53726448});
        put(0x206, uint16_t{0x020F});
        put(0x236, uint16_t{1});
        put(0x258, uint64_t{0x1000000});
        put(0x260, uint32_t{0x100000});
        bz[0x400] = 0xAB;
        auto r = KernelLoader::load(bz, m, 0);
        CHECK(r.format == BinaryFormat::X86BzImage && r.entry_gpa == 0x100200 && m.host_ptr()[0x100000] == 0xAB);
        X86BootTables t;
        auto regs = setup_x86_boot(m, r, "console=ttyS0", 0x1800000, 0x1900000, 2, t);
        uint64_t zp = regs.gpr[4];
        uint32_t cmd = 0, rd = 0;
        m.read_val(zp + 0x228, cmd);
        m.read_val(zp + 0x218, rd);
        CHECK(std::strcmp(reinterpret_cast<char*>(m.host_ptr() + cmd), "console=ttyS0") == 0 && rd == 0x1800000);
        CHECK(std::memcmp(m.host_ptr() + 0xF0000, "_MP_", 4) == 0);
        uint8_t sum = 0;
        for (int i = 0; i < 16; ++i) sum = static_cast<uint8_t>(sum + m.host_ptr()[0xF0000 + i]);
        CHECK(sum == 0);
        MmuState mmu;
        mmu.cr0 = 0x80000001;
        mmu.efer = 0x500;
        mmu.cr3 = t.cr3;
        CHECK(translate_x86(mmu, m, 0x1234567) == 0x1234567u && !translate_x86(mmu, m, 5ULL << 30));
        put(0x260, uint32_t{0x10000000});
        CHECK(throws([&] { KernelLoader::load(bz, m, 0); }));
    }
}

TEST(mmu_walk_arm64) {
    GuestMemory m(RAM, 1 << 20);
    MmuState s;
    CHECK(translate_arm64(s, m, 0x1234) == 0x1234u);   // MMU off
    s.sctlr = 1;
    s.tcr = 25 | (25 << 16) | (2ULL << 30);            // 39-bit, 4K both halves
    s.ttbr1 = RAM;
    s.ttbr0 = RAM + 0x3000;
    m.write_val<uint64_t>(RAM + 511 * 8, (RAM + 0x1000) | 3);
    m.write_val<uint64_t>(RAM + 0x1000 + 1 * 8, 0x80200000ULL | 1);                 // 2 MB block
    m.write_val<uint64_t>(RAM + 0x1000 + 2 * 8, (RAM + 0x2000) | 3);
    m.write_val<uint64_t>(RAM + 0x2000 + 5 * 8, 0x0060000040055403ULL | (1u << 10)); // page with attributes
    uint64_t base = 0xFFFFFFFFC0000000ULL;
    CHECK(translate_arm64(s, m, base + 0x212345) == 0x80212345u);
    CHECK(translate_arm64(s, m, base + 0x405678) == 0x40055678u);
    CHECK(!translate_arm64(s, m, base));
    CHECK(!translate_arm64(s, m, 0x1000));
    CHECK(!translate_arm64(s, m, 0x00FF000000000000ULL));
}

// ------------------------------------------------------- interrupts and PSCI

struct GicRig {
    GicV2 gic;
    std::vector<int> kicks;
    explicit GicRig(uint32_t n) : gic(n), kicks(n, 0) {
        gic.set_kick([this](uint32_t c) { ++kicks[c]; });
        gic.write_dist(0, 0x000, 1, 4);
        for (uint32_t c = 0; c < n; ++c) {
            gic.write_cpu(c, 0x0, 1);
            gic.write_cpu(c, 0x4, 0xF0);
        }
    }
    uint32_t ack(uint32_t c) { return static_cast<uint32_t>(gic.read_cpu(c, 0xC)); }
    void eoi(uint32_t c, uint32_t v) { gic.write_cpu(c, 0x10, v); }
    void enable(uint32_t irq, uint8_t target, uint8_t prio, uint32_t cpu = 0) {
        gic.write_dist(cpu, 0x100 + irq / 32 * 4, 1u << (irq % 32), 4);
        gic.write_dist(cpu, 0x400 + irq, prio, 1);
        gic.write_dist(cpu, 0x800 + irq, target, 1);
    }
};

TEST(gic_level_spi) {
    GicRig r(2);
    r.gic.set_spi(18, true);
    CHECK(!r.gic.irq_output(0) && !r.gic.irq_output(1));   // not enabled yet, but not lost either
    r.enable(50, 0b10, 0xA0);
    CHECK(!r.gic.irq_output(0) && r.gic.irq_output(1) && r.kicks[1] == 1 && r.kicks[0] == 0);
    CHECK(r.ack(0) == 1023);
    CHECK(r.ack(1) == 50);
    CHECK(!r.gic.irq_output(1) && r.ack(1) == 1023);       // active: not signalled again
    r.eoi(1, 50);
    CHECK(r.gic.irq_output(1));                            // line still high
    CHECK(r.ack(1) == 50);
    r.gic.set_spi(18, false);
    r.eoi(1, 50);
    CHECK(!r.gic.irq_output(1));
}

TEST(gic_edge_spi) {
    GicRig r(1);
    r.enable(40, 1, 0x80);
    r.gic.write_dist(0, 0xC00 + 40 / 16 * 4, 2u << (2 * (40 % 16)), 4);
    r.gic.set_spi(8, true);
    r.gic.set_spi(8, false);
    CHECK(r.ack(0) == 40);
    r.gic.set_spi(8, true);
    CHECK(!r.gic.irq_output(0));
    r.eoi(0, 40);
    CHECK(r.ack(0) == 40);
    r.eoi(0, 40);
    CHECK(!r.gic.irq_output(0));                           // high level alone does not retrigger
}

TEST(gic_priorities) {
    GicRig r(1);
    r.enable(33, 1, 0xA0);
    r.enable(34, 1, 0x40);
    r.enable(35, 1, 0xF8);
    r.gic.set_spi(3, true);
    CHECK(!r.gic.irq_output(0));                           // below the priority mask
    r.gic.set_spi(1, true);
    CHECK(r.ack(0) == 33);
    CHECK(!r.gic.irq_output(0));
    r.gic.set_spi(2, true);
    CHECK(r.gic.irq_output(0) && r.ack(0) == 34);          // preempts
    CHECK(r.gic.read_cpu(0, 0x14) == 0x40);
    r.eoi(0, 34);
    r.gic.set_spi(2, false);
    CHECK(r.gic.read_cpu(0, 0x14) == 0xA0);
}

TEST(gic_split_eoi) {
    GicRig r(1);
    r.gic.write_cpu(0, 0x0, 1 | 1u << 9);                  // EOImode: priority drop and deactivate apart
    r.enable(33, 1, 0x80);
    r.enable(34, 1, 0xA0);
    r.gic.set_spi(1, true);
    r.gic.set_spi(2, true);
    CHECK(r.ack(0) == 33);
    r.eoi(0, 33);
    CHECK(r.ack(0) == 34);                                 // 33 is still active, so 34 goes first
    r.eoi(0, 34);
    CHECK(!r.gic.irq_output(0));
    CHECK(r.gic.read_dist(0, 0x304, 4) == 0b110);
    r.gic.write_cpu(0, 0x1000, 33);
    CHECK(r.ack(0) == 33);
}

TEST(gic_sgi_ppi_and_state) {
    GicRig r(4);
    for (uint32_t c = 0; c < 4; ++c) r.gic.write_dist(c, 0x400, 0xA0A0A0A0, 4);
    r.gic.write_dist(1, 0xF00, 1u << 24 | 2, 4);           // CPU 1 -> everyone else, SGI 2
    CHECK(r.gic.irq_output(0) && !r.gic.irq_output(1) && r.gic.irq_output(2) && r.gic.irq_output(3));
    r.gic.write_dist(3, 0xF00, 1u << 16 | 2, 4);           // CPU 3 -> CPU 0, same SGI
    uint32_t a = r.ack(0);
    CHECK(a == (2u | 1u << 10));
    r.eoi(0, a);
    a = r.ack(0);
    CHECK(a == (2u | 3u << 10));                           // one per source
    r.eoi(0, a);
    CHECK(!r.gic.irq_output(0));
    for (uint32_t c = 0; c < 4; ++c) CHECK(r.gic.read_dist(c, 0x800, 4) == 0x01010101u << c);
    CHECK((r.gic.read_dist(0, 4, 4) & 0xFF) == (4u | 3u << 5));

    r.enable(27, 0, 0x90, 2);                              // timer PPI is private to CPU 2
    r.eoi(2, r.ack(2));
    r.gic.set_ppi(1, 27, true);
    CHECK(!r.gic.irq_output(1));
    r.gic.set_ppi(2, 27, true);
    CHECK(r.gic.irq_output(2));

    ByteWriter w;
    r.gic.save(w);
    auto blob = w.take();
    GicV2 copy(4), other(2);
    ByteReader rd(blob), rd2(blob);
    copy.load(rd);
    CHECK(copy.irq_output(2) && copy.read_cpu(2, 0xC) == 27 && copy.irq_output(3) && !copy.irq_output(0));
    CHECK(throws([&] { other.load(rd2); }));
    CHECK(throws([] { GicV2 g(9); }));
}

TEST(psci) {
    PsciController p(2);
    using A = PsciController::Action;
    CHECK(p.handle(0, 0x84000000, 0, 0, 0).ret == 0x10001);
    CHECK(p.handle(0, 0xC4000004, 1, 0, 0).ret == 1);
    auto r = p.handle(0, 0xC4000003, 1, 0x1000, 42);
    CHECK(r.ret == 0 && r.cpu_on == 1);
    CHECK(p.handle(0, 0xC4000003, 1, 0, 0).ret == PsciController::RET_ON_PENDING);
    SecondaryBootSpec b;
    CHECK(!p.take_boot(0, b) && p.take_boot(1, b) && b.entry_pc == 0x1000 && b.context_id == 42 && p.online(1));
    CHECK(p.handle(0, 0xC4000003, 1, 0, 0).ret == PsciController::RET_ALREADY_ON);
    CHECK(p.handle(0, 0xC4000003, 2, 0, 0).ret == PsciController::RET_INVALID_PARAMS);
    CHECK(p.handle(1, 0x84000002, 0, 0, 0).action == A::CpuOff && !p.online(1));
    CHECK(p.handle(0, 0x84000003, 1, 0x2000, 0).cpu_on == 1);   // can come back
    CHECK(p.handle(0, 0x84000008, 0, 0, 0).action == A::SystemOff);
    CHECK(p.handle(0, 0x12345678, 0, 0, 0).ret == PsciController::RET_NOT_SUPPORTED);
}

// ------------------------------------------------------------------- UARTs

TEST(pl011) {
    std::string out;
    bool irq = false;
    Pl011Uart u([&](uint8_t c) { out += static_cast<char>(c); }, [&](bool l) { irq = l; });
    u.write(0, 'H', 4);
    u.write(0, 'i', 4);
    CHECK(out == "Hi" && (u.read(0x18, 4) & 0x10));
    u.receive(reinterpret_cast<const uint8_t*>("ab"), 2);
    CHECK(!irq);
    u.write(0x38, 0x50, 4);
    CHECK(irq && (u.read(0x40, 4) & 0x10) && !(u.read(0x18, 4) & 0x10));
    CHECK(u.read(0, 4) == 'a' && irq && u.read(0, 4) == 'b' && !irq);
    u.write(0x38, 0x20, 4);
    CHECK(irq);   // transmitter ready
    u.write(0x44, 0x20, 4);
    CHECK(!irq);
    CHECK((u.read(0xFF0, 4) | u.read(0xFF4, 4) << 8 | u.read(0xFF8, 4) << 16 | u.read(0xFFC, 4) << 24) == 0xB105F00D);
}

TEST(uart16550) {
    std::string out;
    int edges = 0;
    bool irq = false;
    Uart16550 u([&](uint8_t c) { out += static_cast<char>(c); }, [&](bool l) { edges += l && !irq; irq = l; });
    u.write(3, 0x80, 1);
    u.write(0, 0x01, 1);
    CHECK(u.read(0, 1) == 1 && out.empty());
    u.write(3, 0x03, 1);
    u.write(4, 0x0B, 1);
    u.write(1, 0x03, 1);
    CHECK(irq && (u.read(2, 1) & 0xF) == 2 && !irq && (u.read(2, 1) & 0xF) == 1);
    u.write(0, 'x', 1);
    u.write(0, 'y', 1);
    CHECK(out == "xy" && edges == 3);   // one edge per byte
    u.read(2, 1);
    u.receive(reinterpret_cast<const uint8_t*>("q"), 1);
    CHECK(irq && (u.read(2, 1) & 0xF) == 4 && (u.read(5, 1) & 1) && u.read(0, 1) == 'q' && !irq);
}

// ------------------------------------------------- VirtIO through a mini driver

struct Desc { uint64_t addr; uint32_t len; uint16_t flags, next; };

struct Driver {
    GuestMemory& m;
    MmioDevice& d;
    struct Q { uint64_t base; uint16_t avail = 0, used = 0; } q[2];
    static constexpr uint32_t N = 16;

    Driver(GuestMemory& mem, MmioDevice& dev, int queues, uint64_t area = RAM + 0x10000) : m(mem), d(dev) {
        d.write(0x70, 0, 4);
        d.write(0x70, 3, 4);
        d.write(0x24, 1, 4);
        d.write(0x20, 1, 4);
        d.write(0x70, 11, 4);
        for (int i = 0; i < queues; ++i) {
            q[i].base = area + static_cast<uint64_t>(i) * 0x1000;
            d.write(0x30, static_cast<uint64_t>(i), 4);
            d.write(0x38, N, 4);
            d.write(0x80, q[i].base, 4);
            d.write(0x90, q[i].base + 0x400, 4);
            d.write(0xA0, q[i].base + 0x800, 4);
            d.write(0x44, 1, 4);
        }
        d.write(0x70, 15, 4);
    }
    void desc(int qi, uint16_t i, Desc x) { m.write_val(q[qi].base + i * 16u, x); }
    void submit(int qi, uint16_t head, bool notify = true) {
        m.write_val<uint16_t>(q[qi].base + 0x404 + 2u * (q[qi].avail % N), head);
        m.write_val<uint16_t>(q[qi].base + 0x402, ++q[qi].avail);
        if (notify) d.write(0x50, static_cast<uint64_t>(qi), 4);
    }
    bool completed(int qi, uint32_t* len = nullptr, uint32_t* id = nullptr) {
        uint16_t idx = 0;
        m.read_val(q[qi].base + 0x802, idx);
        if (idx == q[qi].used) return false;
        uint32_t e[2];
        m.read(q[qi].base + 0x804 + 8u * (q[qi].used++ % N), e, 8);
        if (id) *id = e[0];
        if (len) *len = e[1];
        return true;
    }
    uint32_t status() { return static_cast<uint32_t>(d.read(0x70, 4)); }
};
constexpr uint16_t NEXT = 1, WRITE = 2, INDIRECT = 4;

TEST(virtio_negotiation) {
    GuestMemory m(RAM, 1 << 20);
    VirtioInput in(m, nullptr);
    CHECK(in.read(0, 4) == 0x74726976 && in.read(4, 4) == 2 && in.read(8, 4) == 18);
    in.write(0x14, 1, 4);
    CHECK(in.read(0x10, 4) & 1);         // VIRTIO_F_VERSION_1 is offered
    in.write(0x70, 3, 4);
    in.write(0x70, 11, 4);
    CHECK(!(in.read(0x70, 4) & 8));      // refused without it
    in.write(0x24, 1, 4);
    in.write(0x20, 0x81, 4);
    in.write(0x70, 11, 4);
    CHECK(!(in.read(0x70, 4) & 8));      // refused with features we never offered
    in.write(0x20, 1, 4);
    in.write(0x70, 11, 4);
    CHECK(in.read(0x70, 4) & 8);
    in.write(0x38, 16, 4);
    in.write(0x80, RAM + (1 << 20) - 64, 4);   // ring runs off the end of RAM
    in.write(0x44, 1, 4);
    CHECK(in.read(0x44, 4) == 0);
}

TEST(virtio_blk) {
    std::vector<uint8_t> img(64 * 512);
    for (size_t i = 0; i < img.size(); ++i) img[i] = static_cast<uint8_t>(i / 512);
    TempFile f(img);
    GuestMemory m(RAM, 1 << 20);
    bool irq = false;
    VirtioBlk blk(f.path, m, [&](bool l) { irq = l; });
    CHECK(blk.read(0x100, 8) == 64);
    Driver d(m, blk, 1);
    constexpr uint64_t H = RAM + 0x1000, B = RAM + 0x2000, S = RAM + 0x5000;
    auto request = [&](uint32_t type, uint64_t sector, uint32_t len, bool in) {
        struct { uint32_t t, r; uint64_t s; } h{type, 0, sector};
        m.write_val(H, h);
        m.write_val<uint8_t>(S, 0xFF);
        d.desc(0, 0, {H, 16, NEXT, 1});
        d.desc(0, 1, {B, len / 2, static_cast<uint16_t>(NEXT | (in ? WRITE : 0)), 2});   // split data buffer
        d.desc(0, 2, {B + 0x1000, len - len / 2, static_cast<uint16_t>(NEXT | (in ? WRITE : 0)), 3});
        d.desc(0, 3, {S, 1, WRITE, 0});
        d.submit(0, 0);
        uint8_t st = 0xFF;
        m.read_val(S, st);
        CHECK(d.completed(0));
        return st;
    };
    CHECK(request(0, 3, 1024, true) == 0 && irq);
    CHECK(m.host_ptr()[0x2000] == 3 && m.host_ptr()[0x3000] == 4);
    blk.write(0x64, 1, 4);
    CHECK(!irq);
    std::memset(m.host_ptr() + 0x2000, 0xAA, 512);
    std::memset(m.host_ptr() + 0x3000, 0xBB, 512);
    CHECK(request(1, 62, 1024, false) == 0);
    auto after = f.read();
    CHECK(after[62 * 512] == 0xAA && after[63 * 512 + 511] == 0xBB && after[61 * 512] == 61 && after.size() == img.size());
    CHECK(request(0, 63, 1024, true) == 1);         // past the end
    CHECK(request(1, 1ULL << 60, 1024, false) == 1);
    CHECK(request(0, 0, 1000, true) == 1);          // not a whole number of sectors
    CHECK(request(99, 0, 1024, true) == 2);
    CHECK(request(4, 0, 0, false) == 0);            // flush
    CHECK(request(8, 0, 20, true) == 0 && std::memcmp(m.host_ptr() + 0x2000, "BHV-DISK-0", 10) == 0);

    // Same read through an indirect table.
    d.desc(1 - 1, 5, {RAM + 0x6000, 48, INDIRECT, 0});
    Desc t[3] = {{H, 16, NEXT, 1}, {B, 512, NEXT | WRITE, 2}, {S, 1, WRITE, 0}};
    m.write(RAM + 0x6000, t, sizeof(t));
    struct { uint32_t t, r; uint64_t s; } h{0, 0, 9};
    m.write_val(H, h);
    uint32_t len = 0;
    d.submit(0, 5);
    CHECK(d.completed(0, &len) && len == 513 && m.host_ptr()[0x2000] == 9);

    chmod(f.path.c_str(), 0400);
    if (geteuid() != 0) {
        VirtioBlk ro(f.path, m, nullptr);
        CHECK(ro.read_only() && (ro.read(0x10, 4) & (1 << 5)));
    }
    CHECK(throws([&] { VirtioBlk x("/nonexistent/disk", m, nullptr); }));
}

TEST(virtio_malformed_rings) {
    TempFile f(std::vector<uint8_t>(4096));
    GuestMemory m(RAM, 1 << 20);
    auto broken = [&](std::function<void(Driver&)> setup) {
        bool irq = false;
        VirtioBlk blk(f.path, m, [&](bool l) { irq = l; });
        Driver d(m, blk, 1);
        setup(d);
        CHECK((d.status() & 64) && irq);   // DEVICE_NEEDS_RESET, config interrupt
        blk.write(0x70, 0, 4);
        CHECK(blk.read(0x70, 4) == 0 && !irq);
    };
    broken([](Driver& d) { d.desc(0, 0, {RAM, 16, NEXT, 0}); d.submit(0, 0); });                  // loop
    broken([](Driver& d) { d.desc(0, 0, {RAM, 16, NEXT, 999}); d.submit(0, 0); });                // bad index
    broken([](Driver& d) { d.submit(0, 500); });                                                  // bad head
    broken([](Driver& d) { d.desc(0, 0, {0x1000, 16, 0, 0}); d.submit(0, 0); });                  // outside RAM
    broken([](Driver& d) { d.desc(0, 0, {RAM + 100, 0xFFFFFFFF, WRITE, 0}); d.submit(0, 0); });   // too long
    broken([](Driver& d) { d.desc(0, 0, {RAM, 17, INDIRECT, 0}); d.submit(0, 0); });
    broken([](Driver& d) { d.q[0].avail = 1000; d.submit(0, 0); });                               // index jump
}

TEST(virtio_input) {
    GuestMemory m(RAM, 1 << 20);
    VirtioInput in(m, nullptr);
    in.push_key(30, true);   // no driver yet: dropped
    Driver d(m, in, 2);
    for (uint16_t i = 0; i < 8; ++i) {
        d.desc(0, i, {RAM + 0x1000 + i * 8u, 8, WRITE, 0});
        d.submit(0, i);
    }
    CHECK(!d.completed(0));
    in.push_key(30, true);
    in.push_pointer(100, 200, 0x110, true);
    VirtioInputEvent ev[6];
    m.read(RAM + 0x1000, ev, sizeof(ev));
    CHECK(ev[0].type == 1 && ev[0].code == 30 && ev[0].value == 1 && ev[1].type == 0);
    CHECK(ev[2].type == 3 && ev[2].value == 100 && ev[3].code == 1 && ev[3].value == 200 && ev[4].code == 0x110);
    in.push_key(31, true);
    in.push_key(31, false);   // only 2 of these 4 events fit; the rest wait for buffers
    int n = 0;
    while (d.completed(0)) ++n;
    CHECK(n == 8);
    d.submit(0, 0);
    CHECK(d.completed(0));
    m.read(RAM + 0x1000, ev, 8);
    CHECK(ev[0].code == 31 && ev[0].value == 0);
    in.write(0x100, 0x12, 1);
    in.write(0x101, 0, 1);
    CHECK(in.read(0x102, 1) == 20 && in.read(0x10C, 4) == 32767);
    in.write(0x100, 0x11, 1);
    in.write(0x101, 1, 1);
    CHECK(in.read(0x102, 1) == 35 && in.read(0x108, 4) == 0xFFFFFFFEu);
}

struct GpuRig {
    GuestMemory m{RAM, 8 << 20};
    VirtioGpu gpu{64, 48, m, nullptr};
    Driver d{m, gpu, 2};
    uint32_t cmd(std::vector<uint32_t> words, int q = 0) {
        std::vector<uint32_t> full = {words[0], 0, 0, 0, 0, 0};
        full.insert(full.end(), words.begin() + 1, words.end());
        m.write(RAM + 0x1000, full.data(), full.size() * 4);
        d.desc(q, 0, {RAM + 0x1000, static_cast<uint32_t>(full.size() * 4), NEXT, 1});
        d.desc(q, 1, {RAM + 0x3000, 512, WRITE, 0});
        d.submit(q, 0);
        uint32_t t = 0;
        CHECK(d.completed(q));
        m.read_val(RAM + 0x3000, t);
        return t;
    }
};

TEST(virtio_gpu) {
    GpuRig r;
    CHECK(r.gpu.read(0x108, 4) == 1);
    CHECK(r.cmd({0x100}) == 0x1101 && *reinterpret_cast<uint32_t*>(r.m.host_ptr() + 0x3000 + 24 + 8) == 64);
    CHECK(r.cmd({0x101, 7, 2, 64, 48}) == 0x1100);
    CHECK(r.cmd({0x101, 7, 2, 64, 48}) == 0x1203);              // duplicate id
    CHECK(r.cmd({0x101, 8, 2, 100000, 48}) == 0x1205);
    // Backing split into two segments, the second one unaligned to rows.
    uint32_t total = 64 * 48 * 4;
    CHECK(r.cmd({0x106, 7, 2, uint32_t(RAM + 0x100000), 0, 1000, 0, uint32_t(RAM + 0x200000), 0, total - 1000, 0}) == 0x1100);
    CHECK(r.cmd({0x106, 7, 1, 0x1000, 0, 4096, 0}) == 0x1205);  // outside RAM
    CHECK(r.cmd({0x106, 7, 5000, 0, 0, 0, 0}) == 0x1205);       // more entries than sent
    for (uint32_t i = 0; i < total / 4; ++i) {
        uint32_t px = i;
        size_t off = i * 4;
        r.m.write_val(off < 1000 ? RAM + 0x100000 + off : RAM + 0x200000 + off - 1000, px);
    }
    CHECK(r.cmd({0x103, 0, 0, 64, 48, 0, 7}) == 0x1100);
    CHECK(r.cmd({0x105, 0, 10, 64, 20, 64 * 10 * 4, 0, 7, 0}) == 0x1100);
    CHECK(r.cmd({0x104, 0, 0, 64, 48, 7, 0}) == 0x1100);
    std::vector<uint32_t> fb;
    r.gpu.copy_framebuffer(fb);
    CHECK(fb[64 * 10 + 5] == (0xFF000000u | (64 * 10 + 5)) && fb[64 * 29 + 63] == (0xFF000000u | (64 * 29 + 63)));
    CHECK(fb[0] == 0xFF000000u);                                 // not transferred yet
    CHECK(r.cmd({0x105, 60, 0, 10, 1, 0, 0, 7, 0}) == 0x1205);   // rectangle outside the resource
    CHECK(r.cmd({0x105, 0, 0, 0xFFFFFFFF, 0xFFFFFFFF, 0, 0, 7, 0}) == 0x1205);
    CHECK(r.cmd({0x103, 0, 0, 65, 48, 0, 7}) == 0x1205);

    // Hardware cursor: one opaque red pixel.
    CHECK(r.cmd({0x101, 9, 1, 1, 1}) == 0x1100);
    CHECK(r.cmd({0x106, 9, 1, uint32_t(RAM + 0x300000), 0, 4, 0}) == 0x1100);
    r.m.write_val<uint32_t>(RAM + 0x300000, 0xFFFF0000);
    CHECK(r.cmd({0x105, 0, 0, 1, 1, 0, 0, 9, 0}) == 0x1100);
    CHECK(r.cmd({0x300, 0, 3, 2, 0, 9, 0, 0, 0}, 1) == 0x1100);
    r.gpu.copy_framebuffer(fb);
    CHECK(fb[2 * 64 + 3] == 0xFFFF0000u);

    ByteWriter w;
    r.gpu.save(w);
    auto blob = w.take();
    VirtioGpu copy(64, 48, r.m, nullptr);
    ByteReader rd(blob);
    copy.load(rd);
    std::vector<uint32_t> fb2;
    copy.copy_framebuffer(fb2);
    CHECK(fb == fb2);
    CHECK(r.cmd({0x102, 7, 0}) == 0x1100 && r.cmd({0x104, 0, 0, 64, 48, 7, 0}) == 0x1203);
}

// --------------------------------------------------------------- networking

struct NetRig {
    GuestMemory m{RAM, 1 << 20};
    VirtioNet net;
    Driver d;
    uint8_t mac[6] = {0x52, 0x54, 0, 0x42, 0x48, 0x56};

    explicit NetRig(NetOptions o = {}) : net(m, nullptr, o), d(m, net, 2) {
        for (uint16_t i = 0; i < 8; ++i) {
            d.desc(0, i, {RAM + 0x20000 + i * 2048u, 2048, WRITE, 0});
            d.submit(0, i, false);
        }
        net.write(0x50, 0, 4);
    }
    void send(const std::vector<uint8_t>& f) {
        std::vector<uint8_t> v(12 + f.size(), 0);
        std::memcpy(&v[12], f.data(), f.size());
        m.write(RAM + 0x40000, v.data(), v.size());
        d.desc(1, 0, {RAM + 0x40000, static_cast<uint32_t>(v.size()), 0, 0});
        d.submit(1, 0);
        CHECK(d.completed(1));
    }
    std::vector<uint8_t> recv(int timeout_ms = 3000) {
        for (int t = 0; t <= timeout_ms; ++t) {
            uint32_t len = 0, id = 0;
            if (d.completed(0, &len, &id)) {
                std::vector<uint8_t> f(len > 12 ? len - 12 : 0);
                m.read(RAM + 0x20000 + id * 2048u + 12, f.data(), f.size());
                d.submit(0, static_cast<uint16_t>(id));
                return f;
            }
            if (t < timeout_ms) usleep(1000);
        }
        return {};
    }
    static void w16(std::vector<uint8_t>& v, size_t o, uint32_t x) { v[o] = uint8_t(x >> 8); v[o + 1] = uint8_t(x); }
    static void w32(std::vector<uint8_t>& v, size_t o, uint32_t x) { w16(v, o, x >> 16); w16(v, o + 2, x); }
    static uint32_t r16(const std::vector<uint8_t>& v, size_t o) { return uint32_t(v[o] << 8 | v[o + 1]); }
    static uint32_t r32(const std::vector<uint8_t>& v, size_t o) { return r16(v, o) << 16 | r16(v, o + 2); }
    static uint32_t csum(const std::vector<uint8_t>& v, size_t from, size_t to, uint32_t s = 0) {
        for (size_t i = from; i < to; i += 2) s += uint32_t(v[i] << 8 | (i + 1 < to ? v[i + 1] : 0));
        while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
        return s;
    }
    std::vector<uint8_t> ip(uint8_t proto, uint32_t dst, const std::vector<uint8_t>& l4) {
        std::vector<uint8_t> f(34 + l4.size(), 0);
        std::memset(&f[0], 0xFF, 6);
        std::memcpy(&f[6], mac, 6);
        w16(f, 12, 0x0800);
        f[14] = 0x45;
        w16(f, 16, uint32_t(20 + l4.size()));
        f[22] = 64;
        f[23] = proto;
        w32(f, 26, 0x0A00020F);
        w32(f, 30, dst);
        if (!l4.empty()) std::memcpy(&f[34], l4.data(), l4.size());
        return f;
    }
    std::vector<uint8_t> udp(uint32_t dst, uint16_t sp, uint16_t dp, const std::vector<uint8_t>& p) {
        std::vector<uint8_t> u(8 + p.size(), 0);
        w16(u, 0, sp);
        w16(u, 2, dp);
        w16(u, 4, uint32_t(u.size()));
        if (!p.empty()) std::memcpy(&u[8], p.data(), p.size());
        return ip(17, dst, u);
    }
    std::vector<uint8_t> tcp(uint16_t dp, uint32_t seq, uint32_t ack, uint8_t flags, const std::string& p = "", uint16_t win = 60000) {
        std::vector<uint8_t> t(20 + p.size(), 0);
        w16(t, 0, 5555);
        w16(t, 2, dp);
        w32(t, 4, seq);
        w32(t, 8, ack);
        t[12] = 0x50;
        t[13] = flags;
        w16(t, 14, win);
        std::memcpy(t.data() + 20, p.data(), p.size());
        return ip(6, 0x0A000202, t);
    }
    // Header and payload checksums of an incoming unfragmented UDP/TCP frame.
    static bool sums_ok(const std::vector<uint8_t>& f) {
        size_t end = 14 + r16(f, 16);
        uint32_t pseudo = csum(f, 26, 34) + f[23] + uint32_t(end - 34);
        return csum(f, 14, 34) == 0xFFFF && csum(f, 34, end, pseudo) == 0xFFFF;
    }
};

TEST(net_arp_icmp_dhcp) {
    NetRig r;
    CHECK(r.net.read(0x100, 1) == 0x52 && r.net.read(0x105, 1) == 0x56 && r.net.read(0x106, 2) == 1);
    auto arp = [&](uint32_t target) {
        std::vector<uint8_t> f(42, 0);
        std::memset(&f[0], 0xFF, 6);
        std::memcpy(&f[6], r.mac, 6);
        NetRig::w16(f, 12, 0x0806);
        NetRig::w16(f, 14, 1);
        NetRig::w16(f, 16, 0x0800);
        f[18] = 6;
        f[19] = 4;
        NetRig::w16(f, 20, 1);
        std::memcpy(&f[22], r.mac, 6);
        NetRig::w32(f, 28, 0x0A00020F);
        NetRig::w32(f, 38, target);
        return f;
    };
    r.send(arp(0x0A00020F));
    CHECK(r.recv(20).empty());   // must not claim the guest's own address
    r.send(arp(0x0A000202));
    auto a = r.recv();
    CHECK(a.size() == 42 && NetRig::r16(a, 20) == 2 && NetRig::r32(a, 28) == 0x0A000202 && std::memcmp(&a[32], r.mac, 6) == 0);

    r.send(r.ip(1, 0x0A000202, {8, 0, 0, 0, 0, 1, 0, 2, 'p', 'i', 'n', 'g'}));
    auto e = r.recv();
    CHECK(e.size() == 46 && e[34] == 0 && std::memcmp(&e[42], "ping", 4) == 0 && NetRig::csum(e, 34, 46) == 0xFFFF);
    r.send(r.ip(1, 0x08080808, {8, 0, 0, 0, 0, 1, 0, 2}));
    CHECK(r.recv(20).empty());   // no made-up replies for the outside world

    std::vector<uint8_t> dh(244, 0);
    dh[0] = dh[1] = 1;
    dh[2] = 6;
    dh[4] = 0xAB;
    NetRig::w32(dh, 236, 0x63825363);
    dh[240] = 53;
    dh[241] = 1;
    dh[242] = 1;
    dh[243] = 255;
    r.send(r.udp(0xFFFFFFFF, 68, 67, dh));
    auto o = r.recv();
    CHECK(o.size() > 290 && o[42] == 2 && o[46] == 0xAB && NetRig::r32(o, 58) == 0x0A00020F && o[284] == 2 && NetRig::sums_ok(o));
    dh[242] = 3;
    r.send(r.udp(0xFFFFFFFF, 68, 67, dh));
    CHECK(r.recv()[284] == 5);
}

static int listen_on(int type, uint16_t& port) {
    int fd = socket(AF_INET, type, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t l = sizeof(a);
    if (bind(fd, reinterpret_cast<sockaddr*>(&a), l) != 0) std::abort();
    if (type == SOCK_STREAM) listen(fd, 4);
    getsockname(fd, reinterpret_cast<sockaddr*>(&a), &l);
    port = ntohs(a.sin_port);
    return fd;
}

TEST(net_udp_nat) {
    uint16_t port = 0;
    int srv = listen_on(SOCK_DGRAM, port);
    NetRig closed;   // loopback access is off by default
    closed.send(closed.udp(0x0A000202, 4000, port, {'x'}));
    NetRig r(NetOptions{true});
    r.send(r.udp(0x0A000202, 4000, port, {'h', 'e', 'y'}));
    char buf[4096];
    sockaddr_in from{};
    socklen_t l = sizeof(from);
    CHECK(recvfrom(srv, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &l) == 3 && buf[0] == 'h');
    CHECK(sendto(srv, "yo", 2, 0, reinterpret_cast<sockaddr*>(&from), l) == 2);
    auto f = r.recv();
    CHECK(f.size() == 44 && NetRig::r32(f, 26) == 0x0A000202 && NetRig::r16(f, 36) == 4000 && NetRig::sums_ok(f));
    std::memset(buf, 'z', sizeof(buf));
    CHECK(sendto(srv, buf, 3000, 0, reinterpret_cast<sockaddr*>(&from), l) == 3000);   // needs fragmentation
    size_t got = 0;
    for (int i = 0; i < 3; ++i) {
        auto p = r.recv();
        CHECK(p.size() <= 1514 && p.size() > 34);
        CHECK((NetRig::r16(p, 20) & 0x1FFF) * 8 == got && !!(NetRig::r16(p, 20) & 0x2000) == (i < 2));
        got += p.size() - 34;
    }
    CHECK(got == 3008);
    close(srv);
}

TEST(net_tcp_nat) {
    uint16_t port = 0;
    int srv = listen_on(SOCK_STREAM, port);
    NetRig blocked;
    blocked.send(blocked.tcp(port, 1000, 0, 0x02));
    CHECK(blocked.recv()[47] == 0x14);   // RST|ACK: loopback not enabled

    NetRig r(NetOptions{true});
    r.send(r.tcp(port, 1000, 0, 0x02));
    auto s = r.recv();
    CHECK(s.size() > 54 && s[47] == 0x12 && NetRig::r32(s, 42) == 1001 && NetRig::sums_ok(s));
    uint32_t their = NetRig::r32(s, 38) + 1;
    int c = accept(srv, nullptr, nullptr);
    r.send(r.tcp(port, 1001, their, 0x10));

    char buf[8192];
    r.send(r.tcp(port, 1006, their, 0x18, "world"));                    // out of order
    CHECK(NetRig::r32(r.recv(), 42) == 1001);                           // duplicate ACK
    r.send(r.tcp(port, 1001, their, 0x18, "hello"));
    CHECK(NetRig::r32(r.recv(), 42) == 1006);
    r.send(r.tcp(port, 1003, their, 0x18, "lloworld"));                 // overlapping retransmission
    CHECK(NetRig::r32(r.recv(), 42) == 1011);
    CHECK(read(c, buf, sizeof(buf)) >= 5);
    usleep(20000);

    // Host to guest honours the guest's receive window (3 bytes).
    r.send(r.tcp(port, 1011, their, 0x10, "", 3));
    CHECK(write(c, "abcdefgh", 8) == 8);
    auto p = r.recv();
    CHECK(p.size() == 57 && std::memcmp(&p[54], "abc", 3) == 0 && NetRig::sums_ok(p));
    CHECK(r.recv(100).empty());
    p = r.recv(2500);                                                   // unacknowledged: retransmitted
    CHECK(p.size() == 57 && NetRig::r32(p, 38) == their);
    r.send(r.tcp(port, 1011, their + 3, 0x10));
    p = r.recv();
    CHECK(p.size() == 59 && std::memcmp(&p[54], "defgh", 5) == 0);
    r.send(r.tcp(port, 1011, their + 8, 0x10));

    // Guest closes first; the host can still send, then closes too.
    r.send(r.tcp(port, 1011, their + 8, 0x11));
    CHECK(NetRig::r32(r.recv(), 42) == 1012);
    CHECK(read(c, buf, sizeof(buf)) >= 0);
    CHECK(write(c, "bye", 3) == 3);
    p = r.recv();
    CHECK(p.size() == 57);
    close(c);
    auto fin = r.recv();
    CHECK(!fin.empty() && (fin[47] & 1) && NetRig::r32(fin, 38) == their + 11);
    r.send(r.tcp(port, 1012, their + 12, 0x10));
    CHECK(r.recv(50).empty());
    r.send(r.tcp(port, 1012, their + 12, 0x18, "x"));                   // connection is gone
    CHECK(r.recv()[47] & 0x04);

    close(srv);
    r.send(r.tcp(port, 9000, 0, 0x02));
    CHECK(r.recv()[47] & 0x04);                                         // refused, not silently accepted
}

// ------------------------------------------------------------------ GDB stub

struct FakeTarget : DebugTarget {
    RegState regs[2];
    std::atomic<int> resumed{0}, last_step{-2}, killed{0};
    uint32_t cpu_count() const override { return 2; }
    void debug_pause() override {}
    void debug_resume(int s) override { last_step = s; ++resumed; }
    RegState debug_regs(uint32_t c) override { return regs[c]; }
    void debug_set_regs(uint32_t c, const RegState& r) override { regs[c] = r; }
    MmuState debug_mmu(uint32_t) override { return {}; }
    void debug_kill() override { ++killed; }
};

TEST(gdb_protocol) {
    GuestMemory m(RAM, 1 << 20);
    FakeTarget t;
    t.regs[0].pc = RAM;
    t.regs[1].pc = 0x1122334455667788;
    uint16_t port = 0;
    close(listen_on(SOCK_STREAM, port));
    GdbStub stub(port, m, t);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    CHECK(connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
    stub.wait_for_connection();
    stub.start();
    auto send_pkt = [&](const std::string& s) {
        unsigned sum = 0;
        for (char c : s) sum += static_cast<uint8_t>(c);
        char tail[4];
        std::snprintf(tail, sizeof(tail), "#%02x", sum & 0xFF);
        std::string p = "$" + s + tail;
        CHECK(write(fd, p.data(), p.size()) == static_cast<ssize_t>(p.size()));
    };
    auto recv_pkt = [&] {
        std::string s;
        char c = 0;
        while (read(fd, &c, 1) == 1 && c != '$') {}
        while (read(fd, &c, 1) == 1 && c != '#') s += c;
        char x[2];
        CHECK(read(fd, x, 2) == 2);
        return s;
    };
    auto ask = [&](const std::string& s) { send_pkt(s); return recv_pkt(); };

    CHECK(ask("qSupported:x").find("qXfer:features:read+") != std::string::npos);
    CHECK(ask("QStartNoAckMode") == "OK");
    CHECK(ask("?") == "T05thread:01;");
    CHECK(ask("qfThreadInfo") == "m01,02");
    CHECK(ask("M40000010,4:deadbeef") == "OK" && m.host_ptr()[0x10] == 0xDE);
    CHECK(ask("m40000010,4") == "deadbeef");
    CHECK(ask("m0,4") == "E0e" && ask("m400ffffe,8") != "" && ask("mzz") == "E01" && ask("M40000010,4:de") == "E01");
    CHECK(ask("Z0,40000010,4") == "OK" && m.host_ptr()[0x10] != 0xDE);
    CHECK(ask("m40000010,4") == "deadbeef");   // patched instruction is hidden
    CHECK(ask("z0,40000010,4") == "OK" && m.host_ptr()[0x10] == 0xDE && m.host_ptr()[0x13] == 0xEF);
    CHECK(ask("Hg2") == "OK" && ask("Hg9") == "E01");
    std::string g = ask("g");
    size_t pc_at = kHostArch == Arch::ARM64 ? 32 * 16 : 16 * 16;
    CHECK(g.substr(pc_at, 16) == "8877665544332211");
    CHECK(ask("G" + std::string(16, '1') + g.substr(16)) == "OK" && t.regs[1].gpr[0] == 0x1111111111111111);
    CHECK(ask("vMustReplyEmpty").empty());
    std::string xml = ask("qXfer:features:read:target.xml:0,40");
    CHECK(xml[0] == 'm' && xml.size() == 0x41);
    CHECK(ask("Z0,40000010,4") == "OK" && stub.owns_breakpoint(RAM + 0x10) && !stub.owns_breakpoint(RAM + 0x14));
    CHECK(ask("z0,40000010,4") == "OK" && !stub.owns_breakpoint(RAM + 0x10));
    stub.notify_stop(1);                       // simultaneous trap on another vCPU: must be dropped
    send_pkt("vCont;s:1;c");
    for (int i = 0; i < 1000 && t.resumed == 0; ++i) usleep(1000);
    stub.notify_stop(0);
    CHECK(recv_pkt() == "T05thread:01;" && t.last_step == 0);
    send_pkt("vCont;c");
    CHECK(write(fd, "\x03", 1) == 1);
    CHECK(recv_pkt().substr(0, 3) == "T02" && t.last_step == -1);
    CHECK(ask("Z0,40000010,4") == "OK");
    int before = t.resumed;
    CHECK(ask("D") == "OK");
    char c;
    CHECK(read(fd, &c, 1) == 0);
    for (int i = 0; i < 1000 && t.resumed == before; ++i) usleep(1000);
    CHECK(t.resumed == before + 1 && m.host_ptr()[0x10] == 0xDE);   // detaching removes breakpoints
    close(fd);
}

// ------------------------------------------------------------------- fuzzing

// A hostile guest: random register writes and random descriptors. Run under
// AddressSanitizer this shows that no guest input reaches host memory.
TEST(fuzz_devices) {
    TempFile f(std::vector<uint8_t>(64 * 512));
    GuestMemory m(RAM, 1 << 18);
    VirtioBlk blk(f.path, m, nullptr);
    VirtioGpu gpu(64, 48, m, nullptr);
    VirtioInput in(m, nullptr);
    VirtioNet net(m, nullptr);
    GicV2 gic(4);
    std::mt19937_64 rng(12345);
    const uint32_t gpu_cmds[] = {0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107, 0x300, 0x301, 0x999};
    auto interesting = [&]() -> uint64_t {
        switch (rng() % 7) {
            case 0: return rng() % 32;
            case 1: return RAM + rng() % m.size();
            case 2: return RAM + m.size() - rng() % 64;
            case 3: return ~0ULL - rng() % 64;
            case 4: return 0xFFFFFFFFu - rng() % 16;
            case 5: return rng();
            default: return 1ULL << (rng() % 64);
        }
    };
    int iterations = std::getenv("BHV_FUZZ") ? std::atoi(std::getenv("BHV_FUZZ")) : 3000;
    for (int it = 0; it < iterations; ++it) {
        struct { MmioDevice* d; int queues; } devs[] = {{&blk, 1}, {&gpu, 2}, {&in, 2}, {&net, 2}};
        auto [dev, queues] = devs[rng() % 4];
        Driver d(m, *dev, queues, RAM + 0x10000);
        for (int k = 0; k < 6; ++k) {
            int q = static_cast<int>(rng() % static_cast<uint64_t>(queues));
            uint32_t hdr[24];
            for (auto& w : hdr) w = static_cast<uint32_t>(interesting());
            if (dev == &gpu) hdr[0] = gpu_cmds[rng() % 11];
            if (dev == &blk) { hdr[0] = static_cast<uint32_t>(rng() % 9); hdr[2] = static_cast<uint32_t>(rng() % 70); hdr[3] = 0; }
            if (dev == &net) {   // plausible Ethernet/IP so that the parsers are reached
                auto* b = reinterpret_cast<uint8_t*>(hdr);
                b[24] = 8;
                b[25] = (rng() & 1) ? 0 : 6;
                b[26] = 0x45 + static_cast<uint8_t>(rng() % 3);
                b[28] = 0;
                b[32] = b[33] = 0;
                b[35] = (rng() & 1) ? 6 : 17;
                b[42] = 10; b[43] = 0; b[44] = 2; b[45] = static_cast<uint8_t>(rng() % 5);
                b[48] = 0; b[49] = 67;
            }
            m.write(RAM + 0x1000, hdr, sizeof(hdr));
            for (uint16_t i = 0; i < 4; ++i) {
                Desc x{RAM + 0x1000 + rng() % 8 * 4 * (i ? 1 : 0), static_cast<uint32_t>(rng() % 97),
                       static_cast<uint16_t>(rng() % 3), static_cast<uint16_t>(i + 1)};
                if (rng() % 6 == 0) x.addr = interesting();
                if (rng() % 6 == 0) x.len = static_cast<uint32_t>(interesting());
                if (rng() % 12 == 0) x.flags = static_cast<uint16_t>(rng());
                if (rng() % 12 == 0) x.next = static_cast<uint16_t>(rng());
                d.desc(q, i, x);
            }
            d.submit(q, 0);
            in.push_key(static_cast<uint16_t>(rng()), true);
            if (rng() % 4 == 0) dev->write(rng() % 0x120, interesting(), 1u << (rng() % 4));
            dev->read(rng() % 0x200, 1u << (rng() % 4));
            uint32_t c = static_cast<uint32_t>(rng() % 4);
            gic.write_dist(c, rng() % 0x1000, interesting(), 1u << (rng() % 3));
            gic.read_dist(c, rng() % 0x1000, 1u << (rng() % 3));
            gic.write_cpu(c, (rng() % 8) * 4, interesting());
            gic.read_cpu(c, (rng() % 8) * 4);
        }
    }
    CHECK(blk.read(0, 4) == 0x74726976);
}

int main(int argc, char** argv) {
    for (auto& [name, fn] : tests()) {
        if (argc > 1 && std::string(argv[1]) != name) continue;
        int before = g_failures;
        try {
            fn();
        } catch (const std::exception& e) {
            ++g_failures;
            std::fprintf(stderr, "  EXCEPTION: %s\n", e.what());
        }
        std::printf("%-28s %s\n", name, g_failures == before ? "ok" : "FAILED");
    }
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
