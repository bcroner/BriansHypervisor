#include <stdint.h>
#include <stddef.h>
#include "font8x8.hpp"

// The compiler may emit calls to these even in freestanding code.
extern "C" void* memcpy(void* dst, const void* src, size_t len) {
    auto* d = static_cast<uint8_t*>(dst);
    const auto* s = static_cast<const uint8_t*>(src);
    while (len--) *d++ = *s++;
    return dst;
}
extern "C" void* memset(void* dst, int value, size_t len) {
    auto* d = static_cast<uint8_t*>(dst);
    while (len--) *d++ = static_cast<uint8_t>(value);
    return dst;
}

namespace {

// Device register. Accesses must be plain LDR/STR: a hypervisor cannot decode
// the pre/post-indexed forms a compiler may pick for ordinary volatile pointers.
struct Reg32 {
    uint64_t addr;
    void operator=(uint32_t v) const { asm volatile("str %w0, [%1]" : : "r"(v), "r"(addr) : "memory"); }
    operator uint32_t() const {
        uint32_t v;
        asm volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
        return v;
    }
};
constexpr Reg32 UART_DR{0x09000000};
constexpr Reg32 UART_FR{0x09000018};

constexpr uint64_t VIRTIO_GPU_BASE   = 0x0B000000;
constexpr uint64_t VIRTIO_NET_BASE   = 0x0C000000;
constexpr uint64_t VIRTIO_INPUT_BASE = 0x0D000000;

constexpr uint32_t FB_W = 800;
constexpr uint32_t FB_H = 600;
constexpr uint32_t SCALE = 2;
constexpr uint32_t CELL_W = 8 * SCALE;
constexpr uint32_t CELL_H = 10 * SCALE;
constexpr uint32_t MARGIN_X = 24;
constexpr uint32_t MARGIN_Y = 24;

Reg32 mmio32(uint64_t base, uint64_t off) { return Reg32{base + off}; }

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

// VirtIO 1.0 initialisation up to the point where queues are set up.
bool virtio_begin(uint64_t base) {
    if (mmio32(base, 0x000) != 0x74726976) return false;
    mmio32(base, 0x070) = 0;              // reset
    mmio32(base, 0x070) = 1 | 2;          // ACKNOWLEDGE | DRIVER
    mmio32(base, 0x024) = 0;
    mmio32(base, 0x020) = 0;              // no optional features
    mmio32(base, 0x024) = 1;
    mmio32(base, 0x020) = 1;              // VIRTIO_F_VERSION_1
    mmio32(base, 0x070) = 1 | 2 | 8;      // FEATURES_OK
    return (mmio32(base, 0x070) & 8) != 0;
}

void virtio_finish(uint64_t base) {
    mmio32(base, 0x070) = 1 | 2 | 8 | 4;  // DRIVER_OK
}

void setup_virtio_queue(uint64_t base, uint32_t q_idx, SimpleVirtqueue& vq) {
    mem_zero(&vq, sizeof(vq));
    mmio32(base, 0x030) = q_idx;
    mmio32(base, 0x038) = 64;
    uint64_t desc_gpa = reinterpret_cast<uint64_t>(&vq.desc[0]);
    uint64_t avail_gpa = reinterpret_cast<uint64_t>(&vq.avail);
    uint64_t used_gpa = reinterpret_cast<uint64_t>(&vq.used);
    mmio32(base, 0x080) = static_cast<uint32_t>(desc_gpa);
    mmio32(base, 0x084) = static_cast<uint32_t>(desc_gpa >> 32);
    mmio32(base, 0x090) = static_cast<uint32_t>(avail_gpa);
    mmio32(base, 0x094) = static_cast<uint32_t>(avail_gpa >> 32);
    mmio32(base, 0x0A0) = static_cast<uint32_t>(used_gpa);
    mmio32(base, 0x0A4) = static_cast<uint32_t>(used_gpa >> 32);
    mmio32(base, 0x044) = 1;
}

SimpleVirtqueue g_gpu_vq;
alignas(4096) uint32_t g_framebuffer[FB_W * FB_H];
uint8_t g_gpu_cmd_buf[128];
uint8_t g_gpu_resp_buf[128];
uint16_t g_gpu_avail_idx = 0;
bool g_gpu_active = false;

uint32_t g_cursor_x = MARGIN_X;
uint32_t g_cursor_y = MARGIN_Y;
uint32_t g_fg_color = 0xFF38BDF8U;

// Mouse pointer state (10x14 arrow sprite + backing store)
constexpr uint32_t PTR_W = 10;
constexpr uint32_t PTR_H = 14;
const uint8_t kPointerSprite[PTR_H][PTR_W] = {
    {2,0,0,0,0,0,0,0,0,0},
    {2,2,0,0,0,0,0,0,0,0},
    {2,1,2,0,0,0,0,0,0,0},
    {2,1,1,2,0,0,0,0,0,0},
    {2,1,1,1,2,0,0,0,0,0},
    {2,1,1,1,1,2,0,0,0,0},
    {2,1,1,1,1,1,2,0,0,0},
    {2,1,1,1,1,1,1,2,0,0},
    {2,1,1,1,1,1,1,1,2,0},
    {2,1,1,1,1,2,2,2,2,2},
    {2,1,1,2,1,2,0,0,0,0},
    {2,1,2,0,2,1,2,0,0,0},
    {2,2,0,0,2,1,2,0,0,0},
    {0,0,0,0,0,2,0,0,0,0}
};

uint32_t g_mouse_x = FB_W / 2;
uint32_t g_mouse_y = FB_H / 2;
bool g_mouse_visible = false;
uint32_t g_mouse_save[PTR_H * PTR_W];

void hide_mouse_cursor() {
    if (!g_gpu_active || !g_mouse_visible) return;
    for (uint32_t dy = 0; dy < PTR_H; ++dy) {
        for (uint32_t dx = 0; dx < PTR_W; ++dx) {
            uint32_t px = g_mouse_x + dx;
            uint32_t py = g_mouse_y + dy;
            if (px < FB_W && py < FB_H && kPointerSprite[dy][dx] != 0) {
                g_framebuffer[py * FB_W + px] = g_mouse_save[dy * PTR_W + dx];
            }
        }
    }
    g_mouse_visible = false;
}

void show_mouse_cursor() {
    if (!g_gpu_active || g_mouse_visible) return;
    for (uint32_t dy = 0; dy < PTR_H; ++dy) {
        for (uint32_t dx = 0; dx < PTR_W; ++dx) {
            uint32_t px = g_mouse_x + dx;
            uint32_t py = g_mouse_y + dy;
            if (px < FB_W && py < FB_H) {
                g_mouse_save[dy * PTR_W + dx] = g_framebuffer[py * FB_W + px];
                uint8_t s = kPointerSprite[dy][dx];
                if (s == 1) g_framebuffer[py * FB_W + px] = 0xFFFFFFFFU;
                else if (s == 2) g_framebuffer[py * FB_W + px] = 0xFF000000U;
            }
        }
    }
    g_mouse_visible = true;
}

void gpu_send_cmd(const void* cmd, uint32_t cmd_len) {
    mem_copy(g_gpu_cmd_buf, cmd, cmd_len);
    mem_zero(g_gpu_resp_buf, sizeof(g_gpu_resp_buf));
    g_gpu_vq.desc[0] = {reinterpret_cast<uint64_t>(g_gpu_cmd_buf), cmd_len, 1, 1};
    g_gpu_vq.desc[1] = {reinterpret_cast<uint64_t>(g_gpu_resp_buf), 64, 2, 0};
    g_gpu_vq.avail.ring[g_gpu_avail_idx % 64] = 0;
    g_gpu_avail_idx++;
    g_gpu_vq.avail.idx = g_gpu_avail_idx;
    mmio32(VIRTIO_GPU_BASE, 0x050) = 0;
}

void gpu_flush_screen() {
    if (!g_gpu_active) return;
    show_mouse_cursor();
    uint32_t transfer_cmd[14] = {0x0105, 0, 0, 0, 0, 0, 0, 0, FB_W, FB_H, 0, 0, 1, 0};
    gpu_send_cmd(transfer_cmd, sizeof(transfer_cmd));
    uint32_t flush_cmd[12] = {0x0104, 0, 0, 0, 0, 0, 0, 0, FB_W, FB_H, 1, 0};
    gpu_send_cmd(flush_cmd, sizeof(flush_cmd));
}

void fb_clear_screen() {
    g_mouse_visible = false;
    for (uint32_t y = 0; y < FB_H; ++y) {
        for (uint32_t x = 0; x < FB_W; ++x) {
            bool border = (x < 12 || x >= FB_W - 12 || y < 12 || y >= FB_H - 12);
            if (border) {
                g_framebuffer[y * FB_W + x] = 0xFF1E293BU;
            } else {
                uint8_t b = static_cast<uint8_t>(0x18 + (y * 28) / FB_H);
                g_framebuffer[y * FB_W + x] = 0xFF0B1100U | b;
            }
        }
    }
    g_cursor_x = MARGIN_X;
    g_cursor_y = MARGIN_Y;
    gpu_flush_screen();
}

void fb_draw_char(char c) {
    if (!g_gpu_active) return;
    hide_mouse_cursor();

    if (c == '\r') return;
    if (c == '\n') {
        g_cursor_x = MARGIN_X;
        g_cursor_y += CELL_H;
        if (g_cursor_y + CELL_H >= FB_H - 16) fb_clear_screen();
        return;
    }
    if (c == '\b' || c == 0x7F) {
        if (g_cursor_x >= MARGIN_X + CELL_W) {
            g_cursor_x -= CELL_W;
            for (uint32_t dy = 0; dy < CELL_H; ++dy) {
                for (uint32_t dx = 0; dx < CELL_W; ++dx) {
                    g_framebuffer[(g_cursor_y + dy) * FB_W + (g_cursor_x + dx)] = 0xFF0B1120U;
                }
            }
        }
        return;
    }

    uint8_t glyph[8];
    guest_gfx::get_glyph_8x8(c, glyph);
    for (uint32_t row = 0; row < 8; ++row) {
        for (uint32_t col = 0; col < 8; ++col) {
            bool on = (glyph[row] & (0x80 >> col)) != 0;
            uint32_t px_color = on ? g_fg_color : 0xFF0B1120U;
            for (uint32_t sy = 0; sy < SCALE; ++sy) {
                for (uint32_t sx = 0; sx < SCALE; ++sx) {
                    uint32_t px = g_cursor_x + col * SCALE + sx;
                    uint32_t py = g_cursor_y + row * SCALE + sy;
                    if (px < FB_W - 16 && py < FB_H - 16) {
                        g_framebuffer[py * FB_W + px] = px_color;
                    }
                }
            }
        }
    }

    g_cursor_x += CELL_W;
    if (g_cursor_x + CELL_W >= FB_W - 16) {
        g_cursor_x = MARGIN_X;
        g_cursor_y += CELL_H;
        if (g_cursor_y + CELL_H >= FB_H - 16) fb_clear_screen();
    }
}

void console_putc(char c) {
    UART_DR = static_cast<uint32_t>(c);
    fb_draw_char(c);
}

void console_puts(const char* s) {
    while (*s) console_putc(*s++);
    gpu_flush_screen();
}

void console_put_hex(uint64_t val) {
    const char hex[] = "0123456789ABCDEF";
    console_puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        console_putc(hex[(val >> i) & 0xF]);
    }
    gpu_flush_screen();
}

void init_gpu() {
    if (!virtio_begin(VIRTIO_GPU_BASE)) return;
    setup_virtio_queue(VIRTIO_GPU_BASE, 0, g_gpu_vq);
    virtio_finish(VIRTIO_GPU_BASE);

    uint32_t create_cmd[10] = {0x0101, 0, 0, 0, 0, 0, 1, 1, FB_W, FB_H};
    gpu_send_cmd(create_cmd, sizeof(create_cmd));

    uint8_t attach_cmd[48] = {0};
    uint32_t t_attach = 0x0106;
    uint32_t res_id = 1;
    uint32_t entries = 1;
    uint64_t fb_gpa = reinterpret_cast<uint64_t>(g_framebuffer);
    uint32_t fb_len = sizeof(g_framebuffer);
    mem_copy(attach_cmd + 0, &t_attach, 4);
    mem_copy(attach_cmd + 24, &res_id, 4);
    mem_copy(attach_cmd + 28, &entries, 4);
    mem_copy(attach_cmd + 32, &fb_gpa, 8);
    mem_copy(attach_cmd + 40, &fb_len, 4);
    gpu_send_cmd(attach_cmd, sizeof(attach_cmd));

    uint32_t scanout_cmd[12] = {0x0103, 0, 0, 0, 0, 0, 0, 0, FB_W, FB_H, 0, 1};
    gpu_send_cmd(scanout_cmd, sizeof(scanout_cmd));

    g_gpu_active = true;
    fb_clear_screen();
}

struct VirtioInputEvent {
    uint16_t type;
    uint16_t code;
    uint32_t value;
};

SimpleVirtqueue g_input_vq;
alignas(64) VirtioInputEvent g_input_events[64];
uint16_t g_input_last_used = 0;
bool g_input_ready = false;

void init_virtio_input() {
    if (!virtio_begin(VIRTIO_INPUT_BASE)) return;
    setup_virtio_queue(VIRTIO_INPUT_BASE, 0, g_input_vq);

    for (uint16_t i = 0; i < 64; ++i) {
        g_input_vq.desc[i] = {reinterpret_cast<uint64_t>(&g_input_events[i]), sizeof(VirtioInputEvent), 2, 0};
        g_input_vq.avail.ring[i] = i;
    }
    g_input_vq.avail.idx = 64;
    virtio_finish(VIRTIO_INPUT_BASE);
    mmio32(VIRTIO_INPUT_BASE, 0x050) = 0;
    g_input_ready = true;
}

// Linux evdev key code -> ASCII (US layout).
char key_to_ascii(uint16_t code, bool shift) {
    static const char plain[] = "\0\0331234567890-=\b\tqwertyuiop[]\n\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ";
    static const char shifted[] = "\0\033!@#$%^&*()_+\b\tQWERTYUIOP{}\n\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";
    if (code >= sizeof(plain) - 1) return 0;
    return shift ? shifted[code] : plain[code];
}

bool g_shift = false;

void stamp_click_dot() {
    if (!g_gpu_active) return;
    hide_mouse_cursor();
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            int px = static_cast<int>(g_mouse_x) + dx;
            int py = static_cast<int>(g_mouse_y) + dy;
            if (px >= 14 && px < static_cast<int>(FB_W - 14) &&
                py >= 14 && py < static_cast<int>(FB_H - 14)) {
                g_framebuffer[py * FB_W + px] = g_fg_color;
            }
        }
    }
}

char poll_virtio_input() {
    if (!g_input_ready) return 0;
    bool mouse_dirty = false;

    while (g_input_last_used != __atomic_load_n(&g_input_vq.used.idx, __ATOMIC_ACQUIRE)) {
        uint16_t slot = g_input_last_used % 64;
        uint32_t desc_id = g_input_vq.used.ring[slot].id & 63;
        VirtioInputEvent ev = g_input_events[desc_id];

        uint16_t avail_slot = g_input_vq.avail.idx % 64;
        g_input_vq.avail.ring[avail_slot] = static_cast<uint16_t>(desc_id);
        g_input_vq.avail.idx++;
        g_input_last_used++;

        if (ev.type == 3) { // EV_ABS pointer motion
            hide_mouse_cursor();
            if (ev.code == 0) {
                g_mouse_x = (ev.value * (FB_W - 1)) / 32767U;
            } else if (ev.code == 1) {
                g_mouse_y = (ev.value * (FB_H - 1)) / 32767U;
            }
            mouse_dirty = true;
        } else if (ev.type == 1) { // EV_KEY
            if (ev.code == 0x110 && ev.value == 1) {
                stamp_click_dot();
                mouse_dirty = true;
            } else if (ev.code == 42 || ev.code == 54) {   // either Shift key
                g_shift = ev.value != 0;
            } else if (ev.value == 1) {
                char ascii = key_to_ascii(ev.code, g_shift);
                if (ascii != 0) {
                    if (mouse_dirty) gpu_flush_screen();
                    return ascii;
                }
            }
        }
    }

    if (mouse_dirty) {
        gpu_flush_screen();
    }
    return 0;
}

SimpleVirtqueue g_net_rx_vq;
SimpleVirtqueue g_net_tx_vq;
alignas(64) uint8_t g_net_rx_buf[2048];
alignas(64) uint8_t g_net_tx_buf[512];
uint16_t g_net_tx_idx = 0;
bool g_net_ready = false;

void init_and_ping_net() {
    if (mmio32(VIRTIO_NET_BASE, 0x000) != 0x74726976) {
        console_puts("[NET] VIRTIO-NET NOT ATTACHED (PASS --NET).\n");
        return;
    }
    if (!g_net_ready) {
        if (!virtio_begin(VIRTIO_NET_BASE)) return;
        setup_virtio_queue(VIRTIO_NET_BASE, 0, g_net_rx_vq);
        setup_virtio_queue(VIRTIO_NET_BASE, 1, g_net_tx_vq);
        virtio_finish(VIRTIO_NET_BASE);
        g_net_ready = true;
    }

    uint16_t rx_slot = g_net_rx_vq.avail.idx % 64;
    g_net_rx_vq.desc[0] = {reinterpret_cast<uint64_t>(g_net_rx_buf), sizeof(g_net_rx_buf), 2, 0};
    g_net_rx_vq.avail.ring[rx_slot] = 0;
    g_net_rx_vq.avail.idx++;
    mmio32(VIRTIO_NET_BASE, 0x050) = 0;

    mem_zero(g_net_tx_buf, 64);
    uint8_t* eth = g_net_tx_buf + 12;
    for (int i = 0; i < 6; ++i) eth[i] = 0xFF;
    eth[6] = 0x52; eth[7] = 0x54; eth[8] = 0x00; eth[9] = 0x42; eth[10] = 0x48; eth[11] = 0x56;
    eth[12] = 0x08; eth[13] = 0x06;
    eth[15] = 1; eth[16] = 0x08; eth[18] = 6; eth[19] = 4; eth[21] = 1;
    mem_copy(eth + 22, eth + 6, 6);
    eth[28] = 10; eth[29] = 0; eth[30] = 2; eth[31] = 15;
    eth[38] = 10; eth[39] = 0; eth[40] = 2; eth[41] = 2;

    g_net_tx_vq.desc[0] = {reinterpret_cast<uint64_t>(g_net_tx_buf), 12 + 42, 0, 0};
    g_net_tx_vq.avail.ring[g_net_tx_idx % 64] = 0;
    g_net_tx_idx++;
    g_net_tx_vq.avail.idx = g_net_tx_idx;
    mmio32(VIRTIO_NET_BASE, 0x050) = 1;

    uint8_t* rx_eth = g_net_rx_buf + 12;
    uint16_t oper = (static_cast<uint16_t>(rx_eth[20]) << 8) | rx_eth[21];
    if (oper == 2) {
        console_puts("[NET] ARP REPLY FROM GATEWAY 10.0.2.2 -> LINK UP!\n");
    } else {
        console_puts("[NET] ARP PACKET SENT TO 10.0.2.2.\n");
    }
}

bool str_eq(const char* a, const char* b) {
    while (*a && *b) {
        if (*a != *b) return false;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

char read_next_char_dual() {
    while (true) {
        char hid_ch = poll_virtio_input();
        if (hid_ch != 0) return hid_ch;

        if ((UART_FR & (1 << 4)) == 0) {
            return static_cast<char>(UART_DR & 0xFF);
        }
        for (volatile int d = 0; d < 2000; ++d) {}
    }
}

// One flag per CPU, each written only by its owner. A shared atomic counter would
// need the MMU on: exclusive and LSE accesses fault on real CPUs without it.
volatile uint32_t g_cpu_up[8] = {1};

uint32_t cpus_online() {
    uint32_t n = 0;
    for (uint32_t i = 0; i < 8; ++i) n += g_cpu_up[i];
    return n;
}
uint64_t g_saved_dtb = 0;

} // namespace

extern "C" int64_t psci_call(uint64_t fid, uint64_t arg1, uint64_t arg2, uint64_t arg3);
extern "C" void secondary_entry();

extern "C" void secondary_main(uint64_t cpu_id) {
    if (cpu_id < 8) g_cpu_up[cpu_id] = 1;
}

extern "C" void guest_main(uint64_t dtb_gpa) {
    g_saved_dtb = dtb_gpa;
    init_gpu();
    init_virtio_input();

    uint64_t sec_pc = reinterpret_cast<uint64_t>(&secondary_entry);
    for (uint32_t cpu = 1; cpu < 8; ++cpu) {
        psci_call(0x84000003ULL, cpu, sec_pc, 0);
    }
    for (volatile int i = 0; i < 1500000; ++i) {}

    console_puts("=========================================\n");
    console_puts(" BRIANSHYPERVISOR INTERACTIVE GUEST OS   \n");
    console_puts("=========================================\n");
    console_puts("SMP CORES ONLINE: ");
    console_putc(static_cast<char>('0' + cpus_online()));
    console_puts(" (ARM64 EL1 + PSCI)\n");
    console_puts("HID: LIVE MOUSE CURSOR + GUI KEYBOARD\n");
    console_puts("TYPE 'HELP' OR MOVE/CLICK MOUSE.\n\n");

    const uint32_t palette[4] = {0xFF38BDF8U, 0xFF4ADE80U, 0xFFFBBF24U, 0xFFF8FAFCU};
    uint32_t color_idx = 0;

    char line[64];
    while (true) {
        console_puts("BHV-GUEST> ");
        size_t len = 0;

        while (true) {
            char ch = read_next_char_dual();
            if (ch == '\r' || ch == '\n') {
                console_puts("\n");
                line[len] = '\0';
                break;
            } else if ((ch == '\b' || ch == 0x7F) && len > 0) {
                len--;
                UART_DR = '\b';
                UART_DR = ' ';
                UART_DR = '\b';
                fb_draw_char('\b');
                gpu_flush_screen();
            } else if (ch >= 0x20 && ch <= 0x7E && len + 1 < sizeof(line)) {
                if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - ('a' - 'A'));
                line[len++] = ch;
                console_putc(ch);
                gpu_flush_screen();
            }
        }

        if (len == 0) continue;

        if (str_eq(line, "HELP")) {
            console_puts("COMMANDS: HELP | SYSINFO | PING | COLOR | CLEAR | HALT\n");
        } else if (str_eq(line, "SYSINFO")) {
            console_puts("ARCH: ARM64 EL1 | CORES: ");
            console_putc(static_cast<char>('0' + cpus_online()));
            console_puts(" | DTB: ");
            console_put_hex(g_saved_dtb);
            console_puts("\n");
        } else if (str_eq(line, "PING")) {
            init_and_ping_net();
        } else if (str_eq(line, "COLOR")) {
            color_idx = (color_idx + 1) % 4;
            g_fg_color = palette[color_idx];
            console_puts("CONSOLE COLOR UPDATED.\n");
        } else if (str_eq(line, "CLEAR")) {
            fb_clear_screen();
        } else if (str_eq(line, "HALT")) {
            console_puts("INVOKING PSCI SYSTEM_OFF...\n");
            return;
        } else {
            console_puts("UNKNOWN COMMAND. TYPE 'HELP'.\n");
        }
    }
}
