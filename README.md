# BriansHypervisor (`bhv`) v1.0.0

A clean-room, zero-dependency **Type-1 / Type-2 Cross-Platform Hypervisor** written in C++20, Objective-C++ (Cocoa), and Assembly, licensed under **GNU AGPL-3.0-or-later**.

---

## Key Features

- **Hardware-Accelerated Type-2 Backends:**
  - **macOS (Apple Silicon):** Native `Hypervisor.framework` (`ARM64` EL1/EL0 virtualization with `MPIDR_EL1` SMP affinity).
  - **Linux:** Native `/dev/kvm` (`x86_64` & `ARM64` ioctl VMM).
- **Bare-Metal Type-1 Boot Targets (`baremetal/`):**
  - **ARM64 EL2 (`baremetal/arm64_el2/`):** `VBAR_EL2` vector table, `HCR_EL2` trap routing, and `eret` into EL1 guest kernels.
  - **RISC-V64 HS-Mode (`baremetal/riscv64_hs/`):** `stvec`/`hedeleg` trap setup, `hstatus.SPV`, and `sret` into VS-mode guests.
- **Multi-Format Kernel & Ramdisk Loader:**
  - Automatically detects **ARM64 Linux `Image`** (`ARM\x64` header), **ELF64**, **Mach-O 64-bit**, and raw flat binaries, plus `--initrd` injection.
- **Automatic Flattened Device Tree (`.dtb` / FDT v17) Generator:**
  - Dynamically builds a compliant Devicetree Blob in guest RAM and passes its GPA in `X0` on boot.
- **SMP Multi-vCPU + ARM64 PSCI v1.1 + GICv2:**
  - Scales across `--cpus N` with `PSCI_VERSION`, `CPU_ON`, `CPU_OFF`, `SYSTEM_OFF`, `SYSTEM_RESET`, and GICv2 Distributor/CPU interface routing.
- **Full VirtIO MMIO Device Suite:**
  - **PL011 UART (`0x09000000`):** Interactive raw-mode serial TX/RX console.
  - **VirtIO-blk (`0x0A000000`):** Raw disk and `.iso` block storage.
  - **VirtIO-gpu (`0x0B000000`):** 2D framebuffer rendered in a native macOS Cocoa window (`--gui`).
  - **VirtIO-net (`0x0C000000`):** Built-in DHCP server (`10.0.2.15`), ARP/ICMP gateway (`10.0.2.2`), and non-blocking host NAT TCP/UDP socket proxy (`--net`).
  - **VirtIO-input (`0x0D000000`):** Live keyboard and mouse HID event forwarding from the GUI window.
- **GDB Remote Serial Protocol (`--gdb <port>`):**
  - Attach `lldb` or `gdb-multiarch` over TCP to inspect registers, read/write guest memory, set software breakpoints, and single-step.
- **Compressed Live VM Snapshots (`--save-state` / `--load-state`):**
  - Zero-page elimination + RLE RAM compression alongside vCPU register and GICv2 state serialization.

---

## Guest MMIO Memory Map

| Address Range | Size | Device / Subsystem | IRQ |
| :--- | :--- | :--- | :--- |
| `0x08000000 - 0x0800FFFF` | `64 KB` | GICv2 Distributor (`GICD`) | — |
| `0x08010000 - 0x0801FFFF` | `64 KB` | GICv2 CPU Interface (`GICC`) | — |
| `0x09000000 - 0x09000FFF` | `4 KB` | ARM PL011 UART Serial Console | SPI 1 |
| `0x0A000000 - 0x0A000FFF` | `4 KB` | VirtIO-blk Storage (`--disk`) | SPI 16 |
| `0x0B000000 - 0x0B000FFF` | `4 KB` | VirtIO-gpu 2D Display (`--gui`) | SPI 17 |
| `0x0C000000 - 0x0C000FFF` | `4 KB` | VirtIO-net Host NAT + DHCP (`--net`) | SPI 18 |
| `0x0D000000 - 0x0D000FFF` | `4 KB` | VirtIO-input Keyboard & Mouse (`--gui`) | SPI 19 |
| `0x40000000 + RAM` | `--ram` | Guest Physical RAM (FDT `.dtb` at top `- 2 MB`) | — |

---

## Build & Run

### 1. Hosted VMM (macOS Apple Silicon & Linux)
```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# Required on macOS for Hypervisor.framework access:
codesign --entitlements entitlements.plist --force -s - ./build/bhv

# Run 4-core self-test:
./build/bhv --cpus 4
```

### 2. Bare-Metal Type-1 Targets (ARM64 EL2 & RISC-V64 HS-Mode)
```bash
./scripts/build_baremetal.sh
```

---

## CLI Reference & Examples

```bash
# Launch from a JSON VM configuration file
./build/bhv --config examples/default_vm.json

# Boot an ARM64 Linux Image + initramfs with 4 SMP cores and Host NAT networking
./build/bhv --cpus 4 --ram 1024 --kernel ./Image --initrd ./initramfs.cpio.gz --net

# Boot a custom Mach-O / ELF64 kernel with a native VirtIO-GPU Cocoa display window
./build/bhv --cpus 4 --ram 512 --kernel ./kernel.elf --disk ./disk.img --gui --net

# Debug a guest kernel live using LLDB / GDB Remote Serial Protocol
./build/bhv --cpus 1 --kernel ./kernel.elf --gdb 1234
# In another terminal: lldb -o "gdb-remote 1234"

# Save and restore compressed VM snapshots
./build/bhv --cpus 4 --save-state ./vm_state.bhvs
./build/bhv --cpus 4 --load-state ./vm_state.bhvs
```

---

## macOS GUI App Bundle (`BriansHypervisor.app`)

On macOS, `cmake --build build` automatically packages and codesigns **`build/BriansHypervisor.app`** with `Hypervisor.framework` entitlements so macOS WindowServer opens a native Cocoa VirtIO-GPU display window.

```bash
# Build the interactive sample guest kernel
./examples/hello_guest/build.sh

# Launch the native macOS Cocoa GUI window + interactive Terminal UART shell
./scripts/run_gui.sh
```
