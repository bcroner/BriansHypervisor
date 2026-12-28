#include <stdint.h>
#include <stddef.h>

namespace {

volatile uint32_t* const UART_DR = reinterpret_cast<volatile uint32_t*>(0x09000000);
constexpr uint64_t VIRTIO_GPU_BASE = 0x0B000000;
constexpr uint64_t VIRTIO_NET_BASE = 0x0C000000;

volatile uint32_t* mmio32(uint64_t base, uint64_t off) {
    return reinterpret_cast<volatile uint32_t*>(base + off);
}

void uart_putc(char c) {
    *UART_DR = static_cast<uint32_t>(c);
}

void uart_puts(const char* s) {
    while (*s) uart_putc(*s++);
}

void uart_put_hex(uint64_t val) {
    const char hex[] = "0123456789ABCDEF";
    uart_puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        uart_putc(hex[(val >> i) & 0xF]);
    }
}

void mem_zero(void* dst, size_t len) {
    auto* p = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < len; ++i) p[i] = 0;
}

void mem_copy(void* dst, const void* src, size_t len) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < len; ++i) d[i] = s[i];
}

struct VirtqDesc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct VirtqAvail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[64];
};

struct VirtqUsedElem {
    uint32_t id;
    uint32_t len;
};

struct VirtqUsed {
    uint16_t flags;
    uint16_t idx;
    VirtqUsedElem ring[64];
};

struct alignas(4096) SimpleVirtqueue {
    VirtqDesc desc[64];
    VirtqAvail avail;
    uint8_t pad[3964];
    VirtqUsed used;
};

void setup_virtio_queue(uint64_t base, uint32_t q_idx, SimpleVirtqueue& vq) {
    mem_zero(&vq, sizeof(vq));
    *mmio32(base, 0x030) = q_idx;
    *mmio32(base, 0x038) = 64;
    uint64_t desc_gpa = reinterpret_cast<uint64_t>(&vq.desc[0]);
    uint64_t avail_gpa = reinterpret_cast<uint64_t>(&vq.avail);
    uint64_t used_gpa = reinterpret_cast<uint64_t>(&vq.used);
    *mmio32(base, 0x080) = static_cast<uint32_t>(desc_gpa);
    *mmio32(base, 0x084) = static_cast<uint32_t>(desc_gpa >> 32);
    *mmio32(base, 0x090) = static_cast<uint32_t>(avail_gpa);
    *mmio32(base, 0x094) = static_cast<uint32_t>(avail_gpa >> 32);
    *mmio32(base, 0x0A0) = static_cast<uint32_t>(used_gpa);
    *mmio32(base, 0x0A4) = static_cast<uint32_t>(used_gpa >> 32);
    *mmio32(base, 0x044) = 1;
}

SimpleVirtqueue g_gpu_vq;
alignas(4096) uint32_t g_framebuffer[800 * 600];
uint8_t g_gpu_cmd_buf[128];
uint8_t g_gpu_resp_buf[128];
uint16_t g_gpu_avail_idx = 0;

void gpu_send_cmd(const void* cmd, uint32_t cmd_len) {
    mem_copy(g_gpu_cmd_buf, cmd, cmd_len);
    mem_zero(g_gpu_resp_buf, sizeof(g_gpu_resp_buf));

    g_gpu_vq.desc[0] = {reinterpret_cast<uint64_t>(g_gpu_cmd_buf), cmd_len, 1, 1};
    g_gpu_vq.desc[1] = {reinterpret_cast<uint64_t>(g_gpu_resp_buf), 64, 2, 0};
    g_gpu_vq.avail.ring[g_gpu_avail_idx % 64] = 0;
    g_gpu_avail_idx++;
    g_gpu_vq.avail.idx = g_gpu_avail_idx;
    *mmio32(VIRTIO_GPU_BASE, 0x050) = 0;
}

void init_and_draw_gpu() {
    if (*mmio32(VIRTIO_GPU_BASE, 0x000) != 0x74726976) {
        uart_puts("[Guest GPU] VirtIO-GPU not detected (run with --gui to see display).\n");
        return;
    }

    *mmio32(VIRTIO_GPU_BASE, 0x070) = 0;
    *mmio32(VIRTIO_GPU_BASE, 0x070) = 1 | 2 | 4;
    setup_virtio_queue(VIRTIO_GPU_BASE, 0, g_gpu_vq);

    // Draw vibrant test pattern + grid into 800x600 XRGB8888 framebuffer
    for (uint32_t y = 0; y < 600; ++y) {
        for (uint32_t x = 0; x < 800; ++x) {
            bool grid = (x % 50 == 0) || (y % 50 == 0);
            if (grid) {
                g_framebuffer[y * 800 + x] = 0xFFFFFFFFU;
            } else {
                uint8_t r = static_cast<uint8_t>((x * 255) / 800);
                uint8_t g = static_cast<uint8_t>((y * 255) / 600);
                uint8_t b = static_cast<uint8_t>(200 - ((x + y) * 180) / 1400);
                g_framebuffer[y * 800 + x] = 0xFF000000U | (r << 16) | (g << 8) | b;
            }
        }
    }

    // 1. RESOURCE_CREATE_2D (0x0101): res_id=1, format=1 (B8G8R8A8), 800x600
    uint32_t create_cmd[10] = {0x0101, 0, 0, 0, 0, 0, 1, 1, 800, 600};
    gpu_send_cmd(create_cmd, sizeof(create_cmd));

    // 2. RESOURCE_ATTACH_BACKING (0x0106): res_id=1, addr, len
    uint8_t attach_cmd[48] = {0};
    uint32_t t_attach = 0x0106;
    uint32_t res_id = 1;
    uint64_t fb_gpa = reinterpret_cast<uint64_t>(g_framebuffer);
    uint32_t fb_len = sizeof(g_framebuffer);
    mem_copy(attach_cmd + 0, &t_attach, 4);
    mem_copy(attach_cmd + 24, &res_id, 4);
    mem_copy(attach_cmd + 32, &fb_gpa, 8);
    mem_copy(attach_cmd + 40, &fb_len, 4);
    gpu_send_cmd(attach_cmd, sizeof(attach_cmd));

    // 3. SET_SCANOUT (0x0103): res_id=1
    uint32_t scanout_cmd[12] = {0x0103, 0, 0, 0, 0, 0, 0, 0, 800, 600, 0, 1};
    gpu_send_cmd(scanout_cmd, sizeof(scanout_cmd));

    // 4. RESOURCE_FLUSH (0x0104)
    uint32_t flush_cmd[12] = {0x0104, 0, 0, 0, 0, 0, 0, 0, 800, 600, 1, 0};
    gpu_send_cmd(flush_cmd, sizeof(flush_cmd));

    uart_puts("[Guest GPU] Flushed 800x600 framebuffer to VirtIO-GPU scanout!\n");
}

SimpleVirtqueue g_net_rx_vq;
SimpleVirtqueue g_net_tx_vq;
alignas(64) uint8_t g_net_rx_buf[2048];
alignas(64) uint8_t g_net_tx_buf[512];
uint16_t g_net_tx_idx = 0;

void test_virtio_net() {
    if (*mmio32(VIRTIO_NET_BASE, 0x000) != 0x74726976) {
        uart_puts("[Guest Net] VirtIO-Net not detected (run with --net to test networking).\n");
        return;
    }

    *mmio32(VIRTIO_NET_BASE, 0x070) = 0;
    *mmio32(VIRTIO_NET_BASE, 0x070) = 1 | 2 | 4;
    setup_virtio_queue(VIRTIO_NET_BASE, 0, g_net_rx_vq);
    setup_virtio_queue(VIRTIO_NET_BASE, 1, g_net_tx_vq);

    // Post RX buffer for gateway reply
    g_net_rx_vq.desc[0] = {reinterpret_cast<uint64_t>(g_net_rx_buf), sizeof(g_net_rx_buf), 2, 0};
    g_net_rx_vq.avail.ring[0] = 0;
    g_net_rx_vq.avail.idx = 1;
    *mmio32(VIRTIO_NET_BASE, 0x050) = 0;

    // Build VirtIO-Net header (12 bytes) + Ethernet + ARP Request for Gateway 10.0.2.2
    mem_zero(g_net_tx_buf, 64);
    uint8_t* eth = g_net_tx_buf + 12;
    for (int i = 0; i < 6; ++i) eth[i] = 0xFF; // Broadcast
    eth[6] = 0x52; eth[7] = 0x54; eth[8] = 0x00; eth[9] = 0x42; eth[10] = 0x48; eth[11] = 0x56;
    eth[12] = 0x08; eth[13] = 0x06; // ARP
    eth[15] = 1; eth[16] = 0x08; eth[18] = 6; eth[19] = 4; eth[21] = 1; // ARP Request
    mem_copy(eth + 22, eth + 6, 6);
    eth[28] = 10; eth[29] = 0; eth[30] = 2; eth[31] = 15; // Sender IP: 10.0.2.15
    eth[38] = 10; eth[39] = 0; eth[40] = 2; eth[41] = 2;  // Target IP: 10.0.2.2

    g_net_tx_vq.desc[0] = {reinterpret_cast<uint64_t>(g_net_tx_buf), 12 + 42, 0, 0};
    g_net_tx_vq.avail.ring[g_net_tx_idx % 64] = 0;
    g_net_tx_idx++;
    g_net_tx_vq.avail.idx = g_net_tx_idx;
    *mmio32(VIRTIO_NET_BASE, 0x050) = 1;

    if (g_net_rx_vq.used.idx >= 1) {
        uint8_t* rx_eth = g_net_rx_buf + 12;
        uint16_t oper = (static_cast<uint16_t>(rx_eth[20]) << 8) | rx_eth[21];
        if (oper == 2) {
            uart_puts("[Guest Net] Received ARP Reply from Gateway 10.0.2.2! Network Link Verified.\n");
        }
    }
}

volatile uint32_t g_cpus_checked_in = 1;

} // namespace

extern "C" int64_t psci_call(uint64_t fid, uint64_t arg1, uint64_t arg2, uint64_t arg3);
extern "C" void secondary_entry();

extern "C" void secondary_main(uint64_t cpu_id) {
    uart_puts("[Guest SMP] Secondary Core online -> CPU");
    uart_putc(static_cast<char>('0' + cpu_id));
    uart_puts("\n");
    __atomic_add_fetch(&g_cpus_checked_in, 1, __ATOMIC_SEQ_CST);
}

extern "C" void guest_main(uint64_t dtb_gpa) {
    uart_puts("\n====================================================\n");
    uart_puts("  Hello from BriansHypervisor Sample Guest Kernel!  \n");
    uart_puts("====================================================\n");
    uart_puts("[Guest Boot] DTB GPA passed in X0 = ");
    uart_put_hex(dtb_gpa);
    uart_puts("\n");

    uint32_t fdt_magic = *reinterpret_cast<volatile uint32_t*>(dtb_gpa);
    if (fdt_magic == 0xEDFE0DD0U) {
        uart_puts("[Guest Boot] Verified FDT Magic (0xD00DFEED) in RAM!\n");
    }

    // Wake secondary SMP CPUs 1..3 via PSCI CPU_ON_32 (0x84000003)
    uint64_t sec_pc = reinterpret_cast<uint64_t>(&secondary_entry);
    for (uint32_t cpu = 1; cpu < 4; ++cpu) {
        psci_call(0x84000003ULL, cpu, sec_pc, 0);
    }

    for (volatile int i = 0; i < 2000000; ++i) {}

    init_and_draw_gpu();
    test_virtio_net();

    uart_puts("[Guest Main] Demo complete. Entering interactive echo loop (or close GUI window).\n");
    if (*mmio32(VIRTIO_GPU_BASE, 0x000) == 0x74726976) {
        // Keep GUI window open so you can inspect the rendered framebuffer
        while (true) {
            asm volatile("wfe");
        }
    }
}
