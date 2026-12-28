#include "bhv/fdt.hpp"
#include <cstring>

namespace bhv {

namespace {
constexpr uint32_t FDT_MAGIC      = 0xD00DFEED;
constexpr uint32_t FDT_VERSION    = 17;
constexpr uint32_t FDT_COMP_VER   = 16;

constexpr uint32_t FDT_BEGIN_NODE = 0x00000001;
constexpr uint32_t FDT_END_NODE   = 0x00000002;
constexpr uint32_t FDT_PROP       = 0x00000003;
constexpr uint32_t FDT_END        = 0x00000009;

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

void FdtBuilder::prop_empty(const std::string& name) {
    uint32_t nameoff = add_string(name);
    emit_be32(FDT_PROP);
    emit_be32(0);
    emit_be32(nameoff);
}

void FdtBuilder::prop_u32(const std::string& name, uint32_t val) {
    uint32_t nameoff = add_string(name);
    emit_be32(FDT_PROP);
    emit_be32(4);
    emit_be32(nameoff);
    emit_be32(val);
}

void FdtBuilder::prop_u64(const std::string& name, uint64_t val) {
    uint32_t nameoff = add_string(name);
    emit_be32(FDT_PROP);
    emit_be32(8);
    emit_be32(nameoff);
    emit_be32(static_cast<uint32_t>(val >> 32));
    emit_be32(static_cast<uint32_t>(val & 0xFFFFFFFFULL));
}

void FdtBuilder::prop_u32_array(const std::string& name, const std::vector<uint32_t>& vals) {
    uint32_t nameoff = add_string(name);
    emit_be32(FDT_PROP);
    emit_be32(static_cast<uint32_t>(vals.size() * 4));
    emit_be32(nameoff);
    for (uint32_t v : vals) {
        emit_be32(v);
    }
}

void FdtBuilder::prop_string(const std::string& name, const std::string& str) {
    uint32_t nameoff = add_string(name);
    emit_be32(FDT_PROP);
    emit_be32(static_cast<uint32_t>(str.size() + 1));
    emit_be32(nameoff);
    struct_block_.insert(struct_block_.end(), str.begin(), str.end());
    struct_block_.push_back('\0');
    align4();
}

void FdtBuilder::prop_stringlist(const std::string& name, const std::vector<std::string>& strs) {
    uint32_t nameoff = add_string(name);
    uint32_t total_len = 0;
    for (const auto& s : strs) total_len += static_cast<uint32_t>(s.size() + 1);
    emit_be32(FDT_PROP);
    emit_be32(total_len);
    emit_be32(nameoff);
    for (const auto& s : strs) {
        struct_block_.insert(struct_block_.end(), s.begin(), s.end());
        struct_block_.push_back('\0');
    }
    align4();
}

std::vector<uint8_t> FdtBuilder::build(const FdtConfig& cfg) {
    FdtBuilder b;
    constexpr uint32_t GIC_PHANDLE = 1;
    constexpr uint32_t CLK_PHANDLE = 2;

    b.begin_node("");
    b.prop_string("compatible", "linux,dummy-virt");
    b.prop_string("model", "BriansHypervisor ARM64 Virtual Machine");
    b.prop_u32("#address-cells", 2);
    b.prop_u32("#size-cells", 2);
    b.prop_u32("interrupt-parent", GIC_PHANDLE);

    b.begin_node("chosen");
    b.prop_string("bootargs", cfg.bootargs);
    b.prop_string("stdout-path", "/pl011@9000000");
    if (cfg.initrd_end > cfg.initrd_start) {
        b.prop_u64("linux,initrd-start", cfg.initrd_start);
        b.prop_u64("linux,initrd-end", cfg.initrd_end);
    }
    b.end_node();

    b.begin_node("memory@40000000");
    b.prop_string("device_type", "memory");
    b.prop_u32_array("reg", {
        static_cast<uint32_t>(cfg.ram_base >> 32),
        static_cast<uint32_t>(cfg.ram_base & 0xFFFFFFFFULL),
        static_cast<uint32_t>(cfg.ram_size >> 32),
        static_cast<uint32_t>(cfg.ram_size & 0xFFFFFFFFULL)
    });
    b.end_node();

    b.begin_node("cpus");
    b.prop_u32("#address-cells", 1);
    b.prop_u32("#size-cells", 0);
    for (uint32_t i = 0; i < cfg.num_cpus; ++i) {
        b.begin_node("cpu@" + std::to_string(i));
        b.prop_string("device_type", "cpu");
        b.prop_string("compatible", "arm,armv8");
        b.prop_string("enable-method", "psci");
        b.prop_u32("reg", i);
        b.end_node();
    }
    b.end_node();

    b.begin_node("psci");
    b.prop_stringlist("compatible", {"arm,psci-1.0", "arm,psci-0.2", "arm,psci"});
    b.prop_string("method", "hvc");
    b.end_node();

    b.begin_node("apb-pclk");
    b.prop_string("compatible", "fixed-clock");
    b.prop_u32("#clock-cells", 0);
    b.prop_u32("clock-frequency", 24000000);
    b.prop_string("clock-output-names", "clk24mhz");
    b.prop_u32("phandle", CLK_PHANDLE);
    b.end_node();

    b.begin_node("intc@8000000");
    b.prop_string("compatible", "arm,cortex-a15-gic");
    b.prop_empty("interrupt-controller");
    b.prop_u32("#interrupt-cells", 3);
    b.prop_u32("phandle", GIC_PHANDLE);
    b.prop_u32_array("reg", {
        0x0, 0x08000000, 0x0, 0x00010000,
        0x0, 0x08010000, 0x0, 0x00010000
    });
    b.end_node();

    b.begin_node("timer");
    b.prop_string("compatible", "arm,armv8-timer");
    b.prop_empty("always-on");
    b.prop_u32_array("interrupts", {
        1, 13, 0xF08,
        1, 14, 0xF08,
        1, 11, 0xF08,
        1, 10, 0xF08
    });
    b.end_node();

    b.begin_node("pl011@9000000");
    b.prop_stringlist("compatible", {"arm,pl011", "arm,primecell"});
    b.prop_u32_array("reg", {0x0, 0x09000000, 0x0, 0x00001000});
    b.prop_u32_array("interrupts", {0, 1, 4});
    b.prop_u32_array("clocks", {CLK_PHANDLE, CLK_PHANDLE});
    b.prop_stringlist("clock-names", {"uartclk", "apb_pclk"});
    b.end_node();

    if (cfg.has_virtio_blk) {
        b.begin_node("virtio_mmio@a000000");
        b.prop_string("compatible", "virtio,mmio");
        b.prop_u32_array("reg", {0x0, 0x0A000000, 0x0, 0x00001000});
        b.prop_u32_array("interrupts", {0, 16, 1});
        b.end_node();
    }

    if (cfg.has_virtio_net) { b.begin_node("virtio_mmio@c000000"); b.prop_string("compatible", "virtio,mmio"); b.prop_u32_array("reg", {0x0, 0x0C000000, 0x0, 0x00001000}); b.prop_u32_array("interrupts", {0, 18, 1}); b.end_node(); } if (cfg.has_virtio_input) { b.begin_node("virtio_mmio@d000000"); b.prop_string("compatible", "virtio,mmio"); b.prop_u32_array("reg", {0x0, 0x0D000000, 0x0, 0x00001000}); b.prop_u32_array("interrupts", {0, 19, 1}); b.end_node(); } if (cfg.has_virtio_gpu) {
        b.begin_node("virtio_mmio@b000000");
        b.prop_string("compatible", "virtio,mmio");
        b.prop_u32_array("reg", {0x0, 0x0B000000, 0x0, 0x00001000});
        b.prop_u32_array("interrupts", {0, 17, 1});
        b.end_node();
    }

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
