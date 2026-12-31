// BriansHypervisor Type-1 for ARM64 (QEMU "virt" memory map).
//
// One guest owns the machine: stage-2 maps physical memory 1:1, interrupts go
// straight to EL1, and the hypervisor keeps its own 2 MB block, the UART and the
// power-management interface to itself.
#include "../fdt_reserve.hpp"

using namespace bhv;

extern "C" {
struct GuestFrame { uint64_t x[31]; uint64_t elr, spsr, pad; };
struct BootSpec { uint64_t entry, context; };

void enter_el1_guest(uint64_t entry, uint64_t x0) __attribute__((noreturn));
void el2_enable_stage2(uint64_t vttbr, uint64_t vtcr, uint64_t hcr);
uint64_t smc_call(uint64_t f, uint64_t a1, uint64_t a2, uint64_t a3);
void secondary_entry();
void hang() __attribute__((noreturn));
extern uint8_t __hyp_base[], __image_end[], builtin_guest[], builtin_guest_end[];
}

namespace {
constexpr uint64_t RAM_BASE = 0x40000000;
constexpr uint64_t HYP_SIZE = 0x200000;
constexpr uint64_t UART_BASE = 0x09000000;
constexpr uint32_t MAX_CPUS = 8;

constexpr uint64_t HCR_VM = 1ULL << 0, HCR_SWIO = 1ULL << 1;
constexpr uint64_t HCR_TSC = 1ULL << 19, HCR_RW = 1ULL << 31;
constexpr uint64_t HCR_API_APK = 3ULL << 40;   // pointer authentication is the guest's business

constexpr uint64_t HCR_ATA = 1ULL << 56;       // so are memory tags

constexpr uint64_t BHV_VERSION_CALL = 0xC6000001, BHV_VERSION_VALUE = 0x42485601;

// Stage-2 tables, 4 KB granule, 40-bit IPA: two concatenated level-1 pages, 2 MB blocks below.
constexpr uint64_t L1_ENTRIES = 1024;
alignas(8192) uint64_t s2_l1[L1_ENTRIES];
alignas(4096) uint64_t s2_low[512];    // 0 .. 1 GB: devices
alignas(4096) uint64_t s2_ram0[512];   // the gigabyte holding the hypervisor
alignas(4096) uint64_t s2_uart[512];   // 4 KB pages around the UART
BootSpec boot_specs[MAX_CPUS];
uint64_t vtcr;

void uart_putc(char c) {
    auto reg = [](uint32_t off) { return reinterpret_cast<volatile uint32_t*>(UART_BASE + off); };
    while (*reg(0x18) & (1u << 5)) {}   // TX FIFO full
    *reg(0) = static_cast<uint8_t>(c);
}
void print(const char* s) {
    for (; *s; ++s) {
        if (*s == '\n') uart_putc('\r');
        uart_putc(*s);
    }
}
void print_hex(uint64_t v) {
    print("0x");
    bool on = false;
    for (int i = 60; i >= 0; i -= 4) {
        uint32_t d = (v >> i) & 15;
        on = on || d || i == 0;
        if (on) uart_putc("0123456789abcdef"[d]);
    }
}

constexpr uint64_t S2_VALID = 1, S2_TABLE = 3, S2_PAGE = 3, S2_AF = 1ULL << 10;
constexpr uint64_t S2_RW = 3ULL << 6, S2_INNER = 3ULL << 8, S2_XN = 2ULL << 53;
constexpr uint64_t S2_NORMAL = S2_AF | S2_RW | S2_INNER | (0xFULL << 2);   // write-back
constexpr uint64_t S2_DEVICE = S2_AF | S2_RW | S2_XN | (1ULL << 2);        // Device-nGnRE

uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }

void build_stage2() {
    constexpr uint64_t GB = 1ULL << 30, MB2 = 1ULL << 21;
    uint64_t hyp = addr(__hyp_base);
    for (uint64_t i = 0; i < 512; ++i) {
        s2_low[i] = (i * MB2) | S2_DEVICE | S2_VALID;
        uint64_t ram = RAM_BASE + i * MB2;
        s2_ram0[i] = ram == hyp ? 0 : ram | S2_NORMAL | S2_VALID;   // our own block stays unmapped
        uint64_t page = (UART_BASE & ~(MB2 - 1)) + i * 4096;
        s2_uart[i] = page == UART_BASE ? 0 : page | S2_DEVICE | S2_PAGE;
    }
    for (uint64_t i = 0; i < L1_ENTRIES; ++i)   // RAM from 1 GB up; PCIe windows on "virt" start at 256 GB
        s2_l1[i] = (i * GB) | (i >= 256 ? S2_DEVICE : S2_NORMAL) | S2_VALID;
    s2_low[UART_BASE / MB2] = addr(s2_uart) | S2_TABLE;
    s2_l1[0] = addr(s2_low) | S2_TABLE;
    s2_l1[RAM_BASE / GB] = addr(s2_ram0) | S2_TABLE;

    uint64_t mmfr0;
    asm volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    uint64_t ps = mmfr0 & 0xF;
    if (ps > 5) ps = 5;
    // T0SZ=24 (40 bits), start at level 1, write-back inner-shareable walks.
    vtcr = 24 | (1ULL << 6) | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (ps << 16) | (1ULL << 31);
}

void enable_stage2() {
    uint64_t isar1, pfr1;
    asm volatile("mrs %0, id_aa64isar1_el1" : "=r"(isar1));
    asm volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
    uint64_t hcr = HCR_VM | HCR_SWIO | HCR_TSC | HCR_RW;
    if (isar1 & 0xFF000FF0) hcr |= HCR_API_APK;
    if (((pfr1 >> 8) & 0xF) >= 2) hcr |= HCR_ATA;
    el2_enable_stage2(addr(s2_l1), vtcr, hcr);
}


[[noreturn]] void die(const char* why, const GuestFrame* f) {
    uint64_t esr, far;
    asm volatile("mrs %0, esr_el2" : "=r"(esr));
    asm volatile("mrs %0, far_el2" : "=r"(far));
    print("[BHV EL2] ");
    print(why);
    print(": esr=");
    print_hex(esr);
    print(" elr=");
    print_hex(f->elr);
    print(" far=");
    print_hex(far);
    print("\n");
    hang();
}

// PSCI passes through to the firmware, except that new CPUs must come up in EL2
// first so they get stage-2 translation and traps like CPU 0.
void handle_smccc(GuestFrame* f) {
    uint64_t fn = f->x[0] & 0xFFFFFFFF;
    if (fn == BHV_VERSION_CALL) {
        f->x[0] = BHV_VERSION_VALUE;
        return;
    }
    bool psci = (fn & 0xBFFFFFE0) == 0x84000000;
    if (!psci && fn != 0x80000000 && fn != 0x80000001) {
        f->x[0] = ~0ULL;   // SMCCC: not supported
        return;
    }
    if (fn == 0x84000003 || fn == 0xC4000003) {   // CPU_ON
        uint64_t cpu = f->x[1] & 0xFF;
        if ((f->x[1] & ~0x800000FFULL) || cpu >= MAX_CPUS) {
            f->x[0] = static_cast<uint64_t>(-2);
            return;
        }
        BootSpec& b = boot_specs[cpu];
        b.entry = f->x[2];
        b.context = f->x[3];
        // The other CPU reads this with its caches off.
        asm volatile("dc civac, %0; dsb sy" : : "r"(&b) : "memory");
        f->x[0] = smc_call(0xC4000003, f->x[1], addr(reinterpret_cast<void*>(secondary_entry)), addr(&b));
        return;
    }
    if (fn == 0x84000001 || fn == 0xC4000001) {   // CPU_SUSPEND: standby only, so no state is lost
        asm volatile("dsb sy; wfi");
        f->x[0] = 0;
        return;
    }
    if (fn == 0x84000008) print("[BHV EL2] Guest powered off\n");
    if (fn == 0x84000009) print("[BHV EL2] Guest requested a reset\n");
    f->x[0] = smc_call(f->x[0], f->x[1], f->x[2], f->x[3]);
}

// The UART page is unmapped in stage 2, so every access lands here and is
// replayed on the real device.
void handle_data_abort(GuestFrame* f, uint64_t esr) {
    uint64_t far, hpfar;
    asm volatile("mrs %0, far_el2" : "=r"(far));
    asm volatile("mrs %0, hpfar_el2" : "=r"(hpfar));
    uint64_t ipa = ((hpfar >> 4) << 12) | (far & 0xFFF);
    uint64_t hyp = addr(__hyp_base);
    bool uart = ipa >= UART_BASE && ipa < UART_BASE + 0x1000;
    bool ours = ipa >= hyp && ipa < hyp + HYP_SIZE;
    if (!(esr & (1u << 24)) || (!uart && !ours)) {   // no syndrome, or nothing there
        print("[BHV EL2] Guest touched unmapped address ");
        print_hex(ipa);
        print("\n");
        die("Guest data abort", f);
    }
    uint32_t size = 1u << ((esr >> 22) & 3), reg = (esr >> 16) & 31;
    if (esr & (1u << 6)) {
        uint64_t v = reg < 31 ? f->x[reg] : 0;
        if (uart) {
            if (size == 1) *reinterpret_cast<volatile uint8_t*>(ipa) = static_cast<uint8_t>(v);
            else if (size == 2) *reinterpret_cast<volatile uint16_t*>(ipa) = static_cast<uint16_t>(v);
            else *reinterpret_cast<volatile uint32_t*>(ipa) = static_cast<uint32_t>(v);
        }
    } else {
        uint64_t v = 0;   // hypervisor memory reads as zero
        if (uart) {
            if (size == 1) v = *reinterpret_cast<volatile uint8_t*>(ipa);
            else if (size == 2) v = *reinterpret_cast<volatile uint16_t*>(ipa);
            else v = *reinterpret_cast<volatile uint32_t*>(ipa);
        }
        if (esr & (1u << 21)) {   // sign-extending load
            uint32_t sh = 64 - size * 8;
            v = static_cast<uint64_t>(static_cast<int64_t>(v << sh) >> sh);
            if (!(esr & (1u << 15))) v &= 0xFFFFFFFF;
        }
        if (reg < 31) f->x[reg] = v;
    }
    f->elr += 4;
}

bool is_linux_image(uint64_t a) { return *reinterpret_cast<const uint32_t*>(a + 0x38) == 0x644D5241; }
}

extern "C" void handle_el2_vmexit(GuestFrame* f) {
    uint64_t esr;
    asm volatile("mrs %0, esr_el2" : "=r"(esr));
    switch ((esr >> 26) & 0x3F) {
        case 0x16: handle_smccc(f); break;                 // HVC: ELR already points past it
        case 0x17: f->elr += 4; handle_smccc(f); break;    // trapped SMC: it does not
        case 0x24: handle_data_abort(f, esr); break;
        case 0x20: die("Guest jumped to unmapped memory", f);
        default: die("Unexpected guest exit", f);
    }
}

extern "C" void el2_unexpected(GuestFrame* f) { die("Hypervisor fault", f); }

extern "C" void el2_secondary_main(BootSpec* b) {
    enable_stage2();
    enter_el1_guest(b->entry, b->context);
}

extern "C" void el2_hypervisor_main(uint8_t* dtb) {
    print("\n=== BriansHypervisor Type-1 Bare-Metal ARM64 EL2 Hypervisor ===\n");
    if (addr(__hyp_base) != (addr(reinterpret_cast<void*>(el2_hypervisor_main)) & ~(HYP_SIZE - 1))) {
        print("[BHV EL2] Loaded at the wrong address; expected ");
        print_hex(addr(__hyp_base));
        print("\n");
        hang();
    }
    build_stage2();

    // Guest kernel: an ARM64 Linux Image at the start of RAM, where the boot loader
    // (QEMU: -device loader,file=Image,addr=0x40200000,force-raw=on) placed it.
    constexpr uint64_t GUEST = RAM_BASE + 0x200000;
    uint64_t entry = 0, arg = 0;
    if (is_linux_image(GUEST)) {
        bool clash = addr(dtb) >= addr(__hyp_base) && addr(dtb) < addr(__hyp_base) + HYP_SIZE;
        uint32_t size = clash ? 0 : fdt_add_reservation(dtb, addr(__hyp_base), HYP_SIZE);
        if (!size) {
            print("[BHV EL2] No usable device tree from the boot loader\n");
            hang();
        }
        for (uint64_t p = addr(dtb) & ~15ULL; p < addr(dtb) + size; p += 16) asm volatile("dc civac, %0" : : "r"(p));
        asm volatile("dsb sy");
        entry = GUEST;
        arg = addr(dtb);
        print("[BHV EL2] Starting Linux guest at EL1\n");
    } else {
        uint64_t len = static_cast<uint64_t>(builtin_guest_end - builtin_guest);
        memcpy(reinterpret_cast<void*>(GUEST), builtin_guest, len);
        for (uint64_t p = GUEST; p < GUEST + len; p += 16) asm volatile("dc cvau, %0" : : "r"(p));
        asm volatile("dsb ish; ic ialluis; dsb ish; isb");
        entry = GUEST;
        print("[BHV EL2] No guest kernel found; starting the built-in EL1 guest\n");
    }
    enable_stage2();
    enter_el1_guest(entry, arg);
}
