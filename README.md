# BriansHypervisor (`bhv`) v1.1.0

A clean-room, zero-dependency **Type-1 / Type-2 hypervisor** written in C++20, Objective-C++ (Cocoa) and assembly, licensed under **GNU AGPL-3.0-or-later**.

- **Type-2 (`bhv`)** runs guests as a normal process on macOS (Apple Silicon, `Hypervisor.framework`) and Linux (`/dev/kvm`, x86-64 and ARM64).
- **Type-1 (`baremetal/`)** boots directly on ARM64 (EL2) and RISC-V (HS-mode) and runs a guest OS on top.

---

## Features

**Guests**
- Boots unmodified Linux with SMP: ARM64 `Image` on ARM64 hosts, `bzImage` on x86-64 hosts, each with an initrd.
- Also loads ELF64, Mach-O 64-bit and flat binaries, with x0 (ARM64) or RSI (x86) pointing at the device tree or `boot_params`.
- ARM64: generated device tree, PSCI 1.1, architected timer. x86-64: 64-bit boot protocol, MP table, 16550 UART, CMOS clock.

**Interrupts**
- Software GICv2 (up to 8 vCPUs) with priorities, active state, SGIs/PPIs/SPIs and split EOI. Always used on macOS.
- In-kernel GICv2, GICv3 or x86 APIC/IOAPIC on Linux.

**Devices** (VirtIO 1.x over MMIO)
- **Block**: raw images and ISOs; read-only when the file is.
- **Network**: DHCP, ARP, ping to the gateway, DNS relay and TCP/UDP NAT over ordinary host sockets. No root needed.
- **Display and input**: 2D display with hardware cursor, keyboard and absolute pointer. Native window on macOS; `--screenshot` everywhere.
- Every guest-supplied address is bounds-checked, and CI fuzzes the devices with libFuzzer under AddressSanitizer.

**Snapshots**: pause, save and resume a running VM (`--save-state`, `--load-state`). Zero pages are dropped and the rest is RLE-compressed.

**Debugging**: GDB/LLDB server with software breakpoints, single-step, Ctrl-C, per-vCPU threads and guest-virtual memory access.

---

## Build

```bash
cmake -B build
cmake --build build -j
ctest --test-dir build          # unit tests, no hypervisor needed
./build/bhv --cpus 4            # built-in self-test guest, prints "OK!"
```

On macOS the build signs `build/bhv` and `build/BriansHypervisor.app` with the hypervisor entitlement. If you copy the binary elsewhere and macOS refuses to run VMs, sign it again:

```bash
codesign --entitlements entitlements.plist --force -s - ./bhv
```

On Linux you need read/write access to `/dev/kvm` (usually membership of the `kvm` group).

---

## Use

```bash
# ARM64 Linux with 4 cores and networking (downloads Alpine's kernel and initramfs)
./scripts/fetch_and_boot_linux.sh

# Your own kernel and disk
./build/bhv --cpus 4 --ram 1024 --kernel ./Image --initrd ./initramfs.cpio.gz --disk ./disk.img --net

# The interactive sample guest, in a window (macOS)
./examples/hello_guest/build.sh && ./scripts/run_gui.sh

# From a JSON file
./build/bhv --config examples/default_vm.json
```

`bhv --help` lists every option. The serial console is the terminal you start it from:

| Key | Action |
| :--- | :--- |
| `Ctrl-A x` | Quit |
| `Ctrl-A s` | Snapshot to the `--save-state` file |
| `Ctrl-A Ctrl-A` | Send a literal Ctrl-A |

Everything else, including Ctrl-C, goes to the guest.

### Snapshots

```bash
./build/bhv --cpus 2 --kernel ./Image --initrd ./initrd --save-state vm.bhvs   # then Ctrl-A s, or: kill -USR1 <pid>
./build/bhv --cpus 2 --load-state vm.bhvs
```

Resume with the same `--cpus`, `--ram` and device options, on the same kind of CPU. Disk images are not part of the snapshot, so keep a matching copy, and open network connections are dropped.

### Debugging

```bash
./build/bhv --kernel ./kernel.elf --gdb 1234     # waits for the debugger
gdb ./kernel.elf -ex 'target remote :1234'       # or: lldb -o 'gdb-remote 1234'
```

Breakpoints are written into guest memory, so set them once the code is loaded and mapped. For Linux, add `nokaslr` to `--cmdline`.

### Networking

The guest gets `10.0.2.15` by DHCP; the gateway is `10.0.2.2` and DNS is `10.0.2.3`. Services on the host's own `127.0.0.1` are unreachable unless you pass `--net-host-loopback`, which exposes them to the guest at `10.0.2.2`.

---

## Type-1 targets

```bash
./scripts/build_baremetal.sh     # GCC cross toolchains, or clang + lld
```

Each hypervisor hands the machine to one guest. Second-stage translation maps memory 1:1 except for the hypervisor's own 2 MB, which the guest cannot reach. Secondary CPUs are caught on their way up, so they run under the same translation.

| | ARM64 (EL2) | RISC-V (HS-mode) |
| :--- | :--- | :--- |
| Trapped and handled | UART, HVC/SMC, PSCI | SBI calls, interrupts, PLIC claims, IPIs, timer without Sstc |
| Direct to the guest | Interrupts, timer, other devices | UART, Sstc timer, other devices |

Without a guest kernel, each runs a small built-in guest that checks hypercalls, trapping and memory isolation:

```bash
qemu-system-aarch64 -M virt,virtualization=on -cpu cortex-a57 -m 1G -nographic \
    -kernel build/baremetal/bhv_arm64_el2.bin
qemu-system-riscv64 -M virt -cpu rv64,h=true -m 1G -nographic \
    -kernel build/baremetal/bhv_riscv64_hs.bin
```

To boot Linux on top, load an uncompressed kernel next to it. The boot loader's device tree, command line and initrd are passed through:

```bash
qemu-system-aarch64 -M virt,virtualization=on,gic-version=3 -cpu cortex-a57 -smp 4 -m 2G -nographic \
    -kernel build/baremetal/bhv_arm64_el2.bin \
    -device loader,file=Image,addr=0x40200000,force-raw=on \
    -initrd initrd.cpio -append "console=ttyAMA0"

qemu-system-riscv64 -M virt -cpu rv64,h=true -smp 4 -m 2G -nographic \
    -kernel build/baremetal/bhv_riscv64_hs.bin \
    -device loader,file=Image,addr=0x80400000,force-raw=on \
    -initrd initrd.cpio -append "console=ttyS0"
```

Both assume the QEMU `virt` memory map; another board needs its RAM and UART addresses in `linker.ld` and the `*_main.cpp` constants.

---

## Guest memory map

| ARM64 address | Size | Device | Interrupt |
| :--- | :--- | :--- | :--- |
| `0x08000000` | 64 KB | GIC distributor | - |
| `0x08010000` | 64 KB | GICv2 CPU interface | - |
| `0x080A0000` | 128 KB per CPU | GICv3 redistributors (KVM with GICv3) | - |
| `0x09000000` | 4 KB | PL011 UART | SPI 1 |
| `0x0A000000` | 4 KB | VirtIO block (`--disk`) | SPI 16 |
| `0x0B000000` | 4 KB | VirtIO GPU (`--gui`, `--screenshot`) | SPI 17 |
| `0x0C000000` | 4 KB | VirtIO network (`--net`) | SPI 18 |
| `0x0D000000` | 4 KB | VirtIO input (`--gui`, `--screenshot`) | SPI 19 |
| `0x40000000` | `--ram` | RAM; device tree in the last 2 MB | - |

On x86-64, RAM starts at 0 (3 GB at most), the UART is COM1 (`0x3F8`, IRQ 4), and the VirtIO devices sit at the same offsets from `0xD0000000` on IRQs 5 (block), 9 (GPU), 10 (network) and 11 (input).

---

## Limits

- A guest reset ends the VM instead of rebooting it.
- Device registers must be accessed with plain loads and stores. Pair, SIMD and writeback forms cannot be decoded by ARM hardware and stop the VM with an error.
- Snapshots on ARM64 use the software GIC, so they are limited to 8 vCPUs.
- No PCI, sound, USB or nested virtualization.
- The Type-1 targets do not program an IOMMU. A guest that controls a DMA-capable device could therefore still reach hypervisor memory.

---

## Tests

| Command | Covers | Needs |
| :--- | :--- | :--- |
| `ctest --test-dir build` | GIC, PSCI, VirtIO, NAT, loaders, snapshots, GDB protocol, fuzzing | - |
| `fuzz_guest`, `fuzz_files` (below) | Devices, GIC and PSCI against a hostile guest; loaders, snapshots and config against hostile files | clang |
| `tests/kvm_smoke.sh <bhv> <kernel>` | Linux SMP boot, disk, network, snapshot, debugger | `/dev/kvm`, static busybox |
| `tests/type1.sh` | Both bare-metal hypervisors, optionally with Linux | QEMU, cross toolchains |
| `scripts/build_guest_test.sh` | BriansSoftwareNet drivers as a guest | ARM64 toolchain |

### Fuzzing

```bash
cmake -B build-fuzz -DBHV_FUZZ=ON -DCMAKE_CXX_COMPILER=clang++
cmake --build build-fuzz -j --target fuzz_guest fuzz_files
python3 tests/fuzz/seeds.py corpus/guest            # one well-formed request of each kind
sudo ./build-fuzz/fuzz_guest -max_total_time=300 corpus/guest
mkdir -p corpus/files && ./build-fuzz/fuzz_files -max_total_time=300 corpus/files
```

`fuzz_guest` includes the network device only when it can move into an empty network namespace (Linux, as root or with user namespaces), because the NAT opens host sockets for whatever the guest sends. Elsewhere it says so and fuzzes the rest. TCP is fuzzed up to the handshake; data on an established connection is covered by the unit tests only.

A crash is written to `crash-*`; run the target with that file as its only argument to reproduce it.
