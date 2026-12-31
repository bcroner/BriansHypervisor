#include "bhv/fdt.hpp"
#include <algorithm>
#include <cstring>
#include <sstream>

namespace bhv {

namespace {
constexpr uint32_t FDT_MAGIC      = 0xD00DFEED;
constexpr uint32_t FDT_VERSION    = 17;
constexpr uint32_t FDT_COMP_VER   = 16;

constexpr uint32_t FDT_BEGIN_NODE = 0x00000001;
constexpr uint32_t FDT_END_NODE   = 0x00000002;
constexpr uint32_t FDT_PROP       = 0x00000003;
constexpr uint32_t FDT_END        = 0x00000009;
constexpr uint32_t IRQ_LEVEL_HIGH = 4;

void write_be32_to(std::vector<uint8_t>& buf, size_t offset, uint32_t val) {
    buf[offset + 0] = static_cast<uint8_t>((val >> 24) & 0xFF);
    buf[offset + 1] = static_cast<uint8_t>((val >> 16) & 0xFF);
    buf[offset + 2] = static_cast<uint8_t>((val >> 8) & 0xFF);
    buf[offset + 3] = static_cast<uint8_t>(val & 0xFF);
}
}

void FdtBuilder::emit_be32(uint32_t val) {
    struct_block_.push_back(static_cast<uint8_t>((val >> 24) & 0xFF));
    struct_block_.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
    struct_block_.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
    struct_block_.push_back(static_cast<uint8_t>(val & 0xFF));
}

void FdtBuilder::align4() {
    while (struct_block_.size() % 4 != 0) {
        struct_block_.push_back(0);
    }
}

uint32_t FdtBuilder::add_string(const std::string& str) {
    uint32_t offset = static_cast<uint32_t>(strings_block_.size());
    strings_block_.insert(strings_block_.end(), str.begin(), str.end());
    strings_block_.push_back('\0');
    return offset;
}

void FdtBuilder::begin_node(const std::string& name) {
    emit_be32(FDT_BEGIN_NODE);
    struct_block_.insert(struct_block_.end(), name.begin(), name.end());
    struct_block_.push_back('\0');
    align4();
}

void FdtBuilder::end_node() {
    emit_be32(FDT_END_NODE);
}

void FdtBuilder::prop(const std::string& name, const std::vector<uint8_t>& data) {
    uint32_t nameoff = add_string(name);
    emit_be32(FDT_PROP);
    emit_be32(static_cast<uint32_t>(data.size()));
    emit_be32(nameoff);
    struct_block_.insert(struct_block_.end(), data.begin(), data.end());
    align4();
}

void FdtBuilder::prop_u64(const std::string& name, uint64_t val) {
    prop_cells(name, {static_cast<uint32_t>(val >> 32), static_cast<uint32_t>(val)});
}

void FdtBuilder::prop_cells(const std::string& name, const std::vector<uint32_t>& vals) {
    std::vector<uint8_t> d(vals.size() * 4);
    for (size_t i = 0; i < vals.size(); ++i) write_be32_to(d, i * 4, vals[i]);
    prop(name, d);
}

void FdtBuilder::prop_strings(const std::string& name, const std::vector<std::string>& strs) {
    std::vector<uint8_t> d;
    for (const auto& s : strs) {
        d.insert(d.end(), s.begin(), s.end());
        d.push_back(0);
    }
    prop(name, d);
}

void FdtBuilder::virtio_node(uint64_t base, uint32_t spi) {
    std::ostringstream name;
    name << "virtio_mmio@" << std::hex << base;
    begin_node(name.str());
    prop_strings("compatible", {"virtio,mmio"});
    prop_cells("reg", {0, static_cast<uint32_t>(base), 0, 0x1000});
    prop_cells("interrupts", {0, spi, IRQ_LEVEL_HIGH});
    prop_empty("dma-coherent");
    end_node();
}

std::vector<uint8_t> FdtBuilder::build(const FdtConfig& cfg) {
    FdtBuilder b;
    constexpr uint32_t GIC_PHANDLE = 1;
    constexpr uint32_t CLK_PHANDLE = 2;
    auto hi = [](uint64_t v) { return static_cast<uint32_t>(v >> 32); };
    auto lo = [](uint64_t v) { return static_cast<uint32_t>(v); };
    uint32_t num_cpus = static_cast<uint32_t>(cfg.cpu_mpidrs.size());

    b.begin_node("");
    b.prop_strings("compatible", {"linux,dummy-virt"});
    b.prop_strings("model", {"BriansHypervisor ARM64 Virtual Machine"});
    b.prop_u32("#address-cells", 2);
    b.prop_u32("#size-cells", 2);
    b.prop_u32("interrupt-parent", GIC_PHANDLE);

    b.begin_node("chosen");
    b.prop_strings("bootargs", {cfg.bootargs});
    b.prop_strings("stdout-path", {"/pl011@9000000"});
    if (cfg.initrd_end > cfg.initrd_start) {
        b.prop_u64("linux,initrd-start", cfg.initrd_start);
        b.prop_u64("linux,initrd-end", cfg.initrd_end);
    }
    b.end_node();

    b.begin_node("memory@40000000");
    b.prop_strings("device_type", {"memory"});
    b.prop_cells("reg", {hi(cfg.ram_base), lo(cfg.ram_base), hi(cfg.ram_size), lo(cfg.ram_size)});
    b.end_node();

    b.begin_node("cpus");
    b.prop_u32("#address-cells", 1);
    b.prop_u32("#size-cells", 0);
    for (uint64_t mpidr : cfg.cpu_mpidrs) {
        std::ostringstream name;
        name << "cpu@" << std::hex << mpidr;
        b.begin_node(name.str());
        b.prop_strings("device_type", {"cpu"});
        b.prop_strings("compatible", {"arm,armv8"});
        b.prop_strings("enable-method", {"psci"});
        b.prop_u32("reg", lo(mpidr));
        b.end_node();
    }
    b.end_node();

    b.begin_node("psci");
    b.prop_strings("compatible", {"arm,psci-1.0", "arm,psci-0.2"});
    b.prop_strings("method", {"hvc"});
    b.end_node();

    b.begin_node("apb-pclk");
    b.prop_strings("compatible", {"fixed-clock"});
    b.prop_u32("#clock-cells", 0);
    b.prop_u32("clock-frequency", 24000000);
    b.prop_strings("clock-output-names", {"clk24mhz"});
    b.prop_u32("phandle", CLK_PHANDLE);
    b.end_node();

    b.begin_node("intc@8000000");
    if (cfg.gic_version == 3) {
        b.prop_strings("compatible", {"arm,gic-v3"});
        b.prop_cells("reg", {0, 0x08000000, 0, 0x00010000,
                             0, 0x080A0000, 0, num_cpus * 0x20000});
    } else {
        b.prop_strings("compatible", {"arm,cortex-a15-gic"});
        b.prop_cells("reg", {0, 0x08000000, 0, 0x00010000,
                             0, 0x08010000, 0, 0x00010000});
    }
    b.prop_empty("interrupt-controller");
    b.prop_u32("#interrupt-cells", 3);
    b.prop_u32("phandle", GIC_PHANDLE);
    b.end_node();

    // Secure, non-secure, virtual and hypervisor timer PPIs. The GICv2 binding
    // carries a CPU mask in bits 15:8 of the flags.
    uint32_t ppi_flags = IRQ_LEVEL_HIGH |
        (cfg.gic_version == 2 ? ((1u << std::min(num_cpus, 8u)) - 1) << 8 : 0);
    b.begin_node("timer");
    b.prop_strings("compatible", {"arm,armv8-timer"});
    b.prop_empty("always-on");
    b.prop_cells("interrupts", {1, 13, ppi_flags, 1, 14, ppi_flags, 1, 11, ppi_flags, 1, 10, ppi_flags});
    b.end_node();

    b.begin_node("pl011@9000000");
    b.prop_strings("compatible", {"arm,pl011", "arm,primecell"});
    b.prop_cells("reg", {0, 0x09000000, 0, 0x1000});
    b.prop_cells("interrupts", {0, 1, IRQ_LEVEL_HIGH});
    b.prop_cells("clocks", {CLK_PHANDLE, CLK_PHANDLE});
    b.prop_strings("clock-names", {"uartclk", "apb_pclk"});
    b.end_node();

    if (cfg.has_virtio_blk) b.virtio_node(0x0A000000, 16);
    if (cfg.has_virtio_gpu) b.virtio_node(0x0B000000, 17);
    if (cfg.has_virtio_net) b.virtio_node(0x0C000000, 18);
    if (cfg.has_virtio_input) b.virtio_node(0x0D000000, 19);

    b.end_node();
    b.emit_be32(FDT_END);

    constexpr uint32_t HEADER_SIZE = 40;
    constexpr uint32_t RSVMAP_SIZE = 16;
    uint32_t off_mem_rsvmap = HEADER_SIZE;
    uint32_t off_dt_struct  = off_mem_rsvmap + RSVMAP_SIZE;
    uint32_t off_dt_strings = off_dt_struct + static_cast<uint32_t>(b.struct_block_.size());
    uint32_t totalsize      = off_dt_strings + static_cast<uint32_t>(b.strings_block_.size());

    std::vector<uint8_t> dtb(totalsize, 0);
    write_be32_to(dtb, 0,  FDT_MAGIC);
    write_be32_to(dtb, 4,  totalsize);
    write_be32_to(dtb, 8,  off_dt_struct);
    write_be32_to(dtb, 12, off_dt_strings);
    write_be32_to(dtb, 16, off_mem_rsvmap);
    write_be32_to(dtb, 20, FDT_VERSION);
    write_be32_to(dtb, 24, FDT_COMP_VER);
    write_be32_to(dtb, 28, 0);
    write_be32_to(dtb, 32, static_cast<uint32_t>(b.strings_block_.size()));
    write_be32_to(dtb, 36, static_cast<uint32_t>(b.struct_block_.size()));

    std::memcpy(dtb.data() + off_dt_struct, b.struct_block_.data(), b.struct_block_.size());
    std::memcpy(dtb.data() + off_dt_strings, b.strings_block_.data(), b.strings_block_.size());
    return dtb;
}

}
