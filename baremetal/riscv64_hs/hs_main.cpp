// BriansHypervisor Type-1 for RISC-V HS-mode (QEMU "virt" memory map, on top of
// any SBI firmware).
//
// One guest owns the machine: G-stage translation maps physical memory 1:1 minus
// the hypervisor's own 2 MB block. Interrupts arrive in HS-mode and are forwarded
// as virtual ones; SBI calls are filtered and passed on to the firmware.
#include "../fdt_reserve.hpp"

using namespace bhv;

extern "C" {
struct GuestFrame { uint64_t x[32]; };
struct BootSpec { uint64_t entry, opaque; };

void enter_vs_guest(uint64_t entry, uint64_t hart, uint64_t a1) __attribute__((noreturn));
void secondary_entry();
void hang() __attribute__((noreturn));
extern uint8_t __hyp_base[], builtin_guest[], builtin_guest_end[];
}

#define STR_(x) #x
#define STR(x) STR_(x)
#define CSR_READ(n) ({ uint64_t v_; asm volatile("csrr %0, " STR(n) : "=r"(v_)); v_; })
#define CSR_WRITE(n, v) asm volatile("csrw " STR(n) ", %0" : : "r"(static_cast<uint64_t>(v)))
#define CSR_SET(n, v) asm volatile("csrs " STR(n) ", %0" : : "r"(static_cast<uint64_t>(v)))
#define CSR_CLEAR(n, v) asm volatile("csrc " STR(n) ", %0" : : "r"(static_cast<uint64_t>(v)))

// Hypervisor-extension CSRs, by number.
#define VSSTATUS   0x200
#define VSTVEC     0x205
#define VSEPC      0x241
#define VSCAUSE    0x242
#define VSTVAL     0x243
#define VSTIMECMP  0x24D
#define HSTATUS    0x600
#define HEDELEG    0x602
#define HIDELEG    0x603
#define HIE        0x604
#define HTIMEDELTA 0x605
#define HCOUNTEREN 0x606
#define HENVCFG    0x60A
#define HTVAL      0x643
#define HVIP       0x645
#define HTINST     0x64A
#define HGATP      0x680

namespace {
constexpr uint64_t HYP_SIZE = 0x200000, GUEST = 0x80400000;
constexpr uint64_t UART = 0x10000000;
constexpr uint64_t PLIC_CTX = 0x0C200000, PLIC_CTX_SIZE = 0x200000;
constexpr uint32_t MAX_HARTS = 8;

constexpr uint64_t IRQ_S_SOFT = 1ULL << 1, IRQ_VS_SOFT = 1ULL << 2;
constexpr uint64_t IRQ_S_TIMER = 1ULL << 5, IRQ_VS_TIMER = 1ULL << 6;
constexpr uint64_t IRQ_S_EXT = 1ULL << 9, IRQ_VS_EXT = 1ULL << 10;
constexpr uint64_t ENVCFG_STCE = 1ULL << 63;

constexpr uint64_t SBI_BASE = 0x10, SBI_TIME = 0x54494D45, SBI_IPI = 0x735049, SBI_RFENCE = 0x52464E43;
constexpr uint64_t SBI_HSM = 0x48534D, SBI_SRST = 0x53525354, SBI_BHV = 0x0A485642;
constexpr int64_t SBI_NOT_SUPPORTED = -2, SBI_INVALID_PARAM = -3;
constexpr uint64_t BHV_VERSION_VALUE = 0x42485601;

// Sv39x4: a 16 KB root covering 2 TB, with 2 MB tables where holes are needed.
alignas(16384) uint64_t g_root[2048];
alignas(4096) uint64_t g_dev[512];
alignas(4096) uint64_t g_ram[512];
BootSpec boot_specs[MAX_HARTS];
bool have_sstc;

uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }

void put(char c) {
    auto reg = [](uint32_t off) { return reinterpret_cast<volatile uint8_t*>(UART + off); };
    while (!(*reg(5) & 0x20)) {}   // transmitter busy
    *reg(0) = static_cast<uint8_t>(c);
}
void print(const char* s) {
    for (; *s; ++s) {
        if (*s == '\n') put('\r');
        put(*s);
    }
}
void print_hex(uint64_t v) {
    char buf[19] = "0x0000000000000000";
    for (int i = 0; i < 16; ++i) buf[17 - i] = "0123456789abcdef"[(v >> (4 * i)) & 15];
    print(buf);
}

struct SbiRet { int64_t error; uint64_t value; };
SbiRet sbi(uint64_t eid, uint64_t fid, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0,
           uint64_t a3 = 0, uint64_t a4 = 0, uint64_t a5 = 0) {
    register uint64_t r0 asm("a0") = a0;
    register uint64_t r1 asm("a1") = a1;
    register uint64_t r2 asm("a2") = a2;
    register uint64_t r3 asm("a3") = a3;
    register uint64_t r4 asm("a4") = a4;
    register uint64_t r5 asm("a5") = a5;
    register uint64_t r6 asm("a6") = fid;
    register uint64_t r7 asm("a7") = eid;
    asm volatile("ecall" : "+r"(r0), "+r"(r1) : "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r6), "r"(r7) : "memory");
    return {static_cast<int64_t>(r0), r1};
}

[[noreturn]] void die(const char* why) {
    print("[BHV HS] ");
    print(why);
    print(": scause=");
    print_hex(CSR_READ(scause));
    print(" sepc=");
    print_hex(CSR_READ(sepc));
    print(" stval=");
    print_hex(CSR_READ(stval));
    print("\n");
    hang();
}

void build_gstage() {
    constexpr uint64_t GB = 1ULL << 30, MB2 = 1ULL << 21, LEAF = 0xDF;   // D A U X W R V
    for (uint64_t i = 0; i < 2048; ++i) g_root[i] = ((i * GB) >> 12 << 10) | LEAF;
    uint64_t hyp = addr(__hyp_base);
    for (uint64_t i = 0; i < 512; ++i) {
        uint64_t dev = i * MB2, ram = 2 * GB + i * MB2;
        g_dev[i] = dev == PLIC_CTX ? 0 : (dev >> 12 << 10) | LEAF;
        g_ram[i] = ram == hyp ? 0 : (ram >> 12 << 10) | LEAF;
    }
    g_root[0] = (addr(g_dev) >> 12 << 10) | 1;
    g_root[2] = (addr(g_ram) >> 12 << 10) | 1;
}

void setup_hart() {
    CSR_WRITE(HGATP, (8ULL << 60) | (addr(g_root) >> 12));
    asm volatile(".word 0x62000073");            // hfence.gvma x0, x0
    CSR_WRITE(HSTATUS, 2ULL << 32);              // VSXL = 64
    CSR_WRITE(HEDELEG, 0xB1FF);                  // everything a normal S-mode kernel handles
    CSR_WRITE(HIDELEG, IRQ_VS_SOFT | IRQ_VS_TIMER | IRQ_VS_EXT);
    CSR_WRITE(HCOUNTEREN, ~0ULL);
    CSR_WRITE(HTIMEDELTA, 0);
    CSR_WRITE(HIE, 0);
    CSR_WRITE(HVIP, 0);
    // Pass on whatever the firmware enabled: Sstc, page-based memory types, cache ops.
    CSR_WRITE(HENVCFG, ENVCFG_STCE | (1ULL << 62) | 0xF0);
    if (CSR_READ(HENVCFG) & ENVCFG_STCE) {
        have_sstc = true;
        CSR_WRITE(VSTIMECMP, ~0ULL);
    }
    CSR_WRITE(VSSTATUS, 2ULL << 32);             // UXL = 64
    CSR_WRITE(0x280, 0);                         // vsatp
    CSR_SET(sstatus, (3ULL << 13) | (3ULL << 9));  // FP and vector state usable by the guest
    CSR_CLEAR(sip, IRQ_S_SOFT);
    CSR_WRITE(sie, IRQ_S_SOFT | IRQ_S_EXT);
}

// Reflect an exception into the guest, as if hardware had delegated it.
void inject_exception(uint64_t cause, uint64_t tval) {
    uint64_t vs = CSR_READ(VSSTATUS), hs = CSR_READ(sstatus);
    uint64_t spp = hs & (1ULL << 8), sie_bit = (vs >> 1) & 1;
    vs = (vs & ~((1ULL << 8) | (1ULL << 5) | (1ULL << 1))) | spp | (sie_bit << 5);
    CSR_WRITE(VSSTATUS, vs);
    CSR_WRITE(VSEPC, CSR_READ(sepc));
    CSR_WRITE(VSCAUSE, cause);
    CSR_WRITE(VSTVAL, tval);
    CSR_WRITE(sepc, CSR_READ(VSTVEC) & ~3ULL);
    CSR_SET(sstatus, 1ULL << 8);
}

SbiRet handle_sbi(const GuestFrame* f) {
    const uint64_t* a = &f->x[10];
    uint64_t eid = a[7], fid = a[6];
    switch (eid) {
        case SBI_BHV: return {0, BHV_VERSION_VALUE};
        case SBI_BASE:
            if (fid == 3) {   // probe: only advertise what is handled below
                bool ok = a[0] == SBI_BASE || a[0] == SBI_TIME || a[0] == SBI_IPI || a[0] == SBI_RFENCE ||
                          a[0] == SBI_HSM || a[0] == SBI_SRST || a[0] <= 2;
                if (!ok) return {0, 0};
            }
            return sbi(eid, fid, a[0]);
        case SBI_TIME:
            if (fid != 0) return {SBI_NOT_SUPPORTED, 0};
            if (have_sstc) {
                CSR_WRITE(VSTIMECMP, a[0]);
            } else {
                CSR_CLEAR(HVIP, IRQ_VS_TIMER);
                sbi(SBI_TIME, 0, a[0]);
                CSR_SET(sie, IRQ_S_TIMER);
            }
            return {0, 0};
        case SBI_IPI:
        case SBI_SRST:
            if (eid == SBI_SRST) print(a[0] == 0 ? "[BHV HS] Guest powered off\n" : "[BHV HS] Guest requested a reset\n");
            return sbi(eid, fid, a[0], a[1]);
        case SBI_RFENCE: {
            // The guest's S-mode fences are VS-stage fences from here.
            static const uint64_t map[3] = {0, 6, 5};
            if (fid > 2) return {SBI_NOT_SUPPORTED, 0};
            return sbi(eid, map[fid], a[0], a[1], a[2], a[3], a[4]);
        }
        case SBI_HSM:
            if (fid == 0) {   // hart_start: bring it up in HS-mode first
                if (a[0] >= MAX_HARTS) return {SBI_INVALID_PARAM, 0};
                BootSpec& b = boot_specs[a[0]];
                b = {a[1], a[2]};
                asm volatile("fence rw, rw");
                return sbi(eid, 0, a[0], addr(reinterpret_cast<void*>(secondary_entry)), addr(&b));
            }
            if (fid == 3 && (a[0] & 0x80000000)) return {SBI_NOT_SUPPORTED, 0};   // would lose our state
            return sbi(eid, fid, a[0], a[1], a[2]);
        default:
            return {SBI_NOT_SUPPORTED, 0};
    }
}

uint16_t fetch16(uint64_t va) {   // hlvx.hu: guest translation, execute permission
    register uint64_t p asm("a0") = va;
    register uint64_t r asm("a1");
    asm volatile(".word 0x643545F3" : "=r"(r) : "r"(p));
    return static_cast<uint16_t>(r);
}

// PLIC context registers are unmapped, so claims can be kept in step with the
// virtual external interrupt. Hypervisor memory reads as zero.
void handle_guest_fault(GuestFrame* f, bool store) {
    uint64_t pa = (CSR_READ(HTVAL) << 2) | (CSR_READ(stval) & 3);
    uint64_t pc = CSR_READ(sepc);
    uint32_t insn = static_cast<uint32_t>(CSR_READ(HTINST));
    uint32_t len;
    if (insn & 1) {              // transformed instruction from hardware; bit 1 = "was 4 bytes"
        len = (insn & 2) ? 4 : 2;
        insn |= 2;
    } else {
        insn = fetch16(pc);
        len = 2;
        if ((insn & 3) == 3) {
            insn |= static_cast<uint32_t>(fetch16(pc + 2)) << 16;
            len = 4;
        } else {                 // c.lw / c.sw / c.ld / c.sd, rewritten as the full form
            uint32_t r = ((insn >> 2) & 7) + 8, f3 = (insn >> 13) & 7;
            if ((insn & 3) != 0 || !(f3 == 2 || f3 == 3 || f3 == 6 || f3 == 7)) die("Cannot decode guest MMIO access");
            uint32_t width = (f3 & 1) ? 3 : 2;
            insn = f3 < 4 ? 0x03 | r << 7 | width << 12 : 0x23 | r << 20 | width << 12;
        }
    }
    uint32_t op = insn & 0x7F, width = (insn >> 12) & 7;
    bool plic = pa >= PLIC_CTX && pa < PLIC_CTX + PLIC_CTX_SIZE;
    uint64_t hyp = addr(__hyp_base);
    bool ours = pa >= hyp && pa < hyp + HYP_SIZE;
    if ((!plic && !ours) || op != (store ? 0x23u : 0x03u)) {
        print("[BHV HS] Guest touched unmapped address ");
        print_hex(pa);
        print("\n");
        die("Guest page fault");
    }
    auto* reg = reinterpret_cast<volatile uint32_t*>(pa & ~3ULL);
    if (store) {
        if (plic) *reg = static_cast<uint32_t>(f->x[(insn >> 20) & 31]);
    } else {
        uint64_t v = plic ? *reg : 0;
        if (plic && (pa & 0xFFF) == 4) {         // claim: line drops until the next one is pending
            CSR_CLEAR(HVIP, IRQ_VS_EXT);
            CSR_SET(sie, IRQ_S_EXT);
        }
        if (width == 2) v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v)));
        uint32_t rd = (insn >> 7) & 31;
        if (rd) f->x[rd] = v;
    }
    CSR_WRITE(sepc, pc + len);
}

bool is_linux_image(uint64_t a) { return *reinterpret_cast<const uint32_t*>(a + 0x38) == 0x05435352; }   // "RSC\x05"
}

extern "C" void handle_hs_vmexit(GuestFrame* f) {
    uint64_t cause = CSR_READ(scause);
    if (cause >> 63) {
        switch (cause & 0xFF) {
            case 1:   // IPI
                CSR_CLEAR(sip, IRQ_S_SOFT);
                CSR_SET(HVIP, IRQ_VS_SOFT);
                return;
            case 5:   // timer, only without Sstc
                CSR_CLEAR(sie, IRQ_S_TIMER);
                CSR_SET(HVIP, IRQ_VS_TIMER);
                return;
            case 9:   // device: masked here until the guest claims it
                CSR_CLEAR(sie, IRQ_S_EXT);
                CSR_SET(HVIP, IRQ_VS_EXT);
                return;
            default: die("Unexpected interrupt");
        }
    }
    switch (cause) {
        case 10: {   // ecall from VS-mode
            SbiRet r = handle_sbi(f);
            f->x[10] = static_cast<uint64_t>(r.error);
            f->x[11] = r.value;
            CSR_WRITE(sepc, CSR_READ(sepc) + 4);
            return;
        }
        case 21: handle_guest_fault(f, false); return;
        case 23: handle_guest_fault(f, true); return;
        case 22: inject_exception(2, CSR_READ(stval)); return;   // virtual instruction -> illegal
        default: die("Unexpected guest exit");
    }
}

extern "C" void hs_unexpected() { die("Hypervisor fault"); }

extern "C" void hs_secondary_main(uint64_t hart, BootSpec* b) {
    setup_hart();
    enter_vs_guest(b->entry, hart, b->opaque);
}

extern "C" void hs_hypervisor_main(uint64_t hart, uint8_t* dtb) {
    print("\n=== BriansHypervisor Type-1 Bare-Metal RISC-V64 HS-Mode Hypervisor ===\n");
    build_gstage();
    setup_hart();
    if ((CSR_READ(HGATP) >> 60) != 8) {
        print("[BHV HS] This hart does not support Sv39x4 guest translation\n");
        hang();
    }

    // Guest kernel: a RISC-V Linux Image placed by the boot loader
    // (QEMU: -device loader,file=Image,addr=0x80400000,force-raw=on).
    uint64_t arg = 0;
    if (is_linux_image(GUEST)) {
        if (!fdt_add_reservation(dtb, addr(__hyp_base), HYP_SIZE)) {
            print("[BHV HS] No usable device tree from the firmware\n");
            hang();
        }
        arg = addr(dtb);
        print("[BHV HS] Starting Linux guest in VS-mode\n");
    } else {
        memcpy(reinterpret_cast<void*>(GUEST), builtin_guest, static_cast<uint64_t>(builtin_guest_end - builtin_guest));
        asm volatile("fence.i");
        print("[BHV HS] No guest kernel found; starting the built-in VS-mode guest\n");
    }
    enter_vs_guest(GUEST, hart, arg);
}
