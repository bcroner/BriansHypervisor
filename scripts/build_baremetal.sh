#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT_DIR}/build/baremetal"
mkdir -p "${OUT_DIR}"

echo "=== Building BriansHypervisor Bare-Metal Type-1 Targets ==="

# 1. ARM64 EL2 Type-1 Hypervisor
if command -v aarch64-elf-g++ >/dev/null 2>&1; then
    aarch64-elf-g++ -ffreestanding -fno-exceptions -fno-rtti -O2 -Wall \
        -T "${ROOT_DIR}/baremetal/arm64_el2/linker.ld" -nostdlib \
        "${ROOT_DIR}/baremetal/arm64_el2/el2_boot.S" \
        "${ROOT_DIR}/baremetal/arm64_el2/el2_main.cpp" \
        -o "${OUT_DIR}/bhv_arm64_el2.elf"
    aarch64-elf-objcopy -O binary "${OUT_DIR}/bhv_arm64_el2.elf" "${OUT_DIR}/bhv_arm64_el2.bin"
    echo "[OK] Built ARM64 EL2 Type-1 Hypervisor -> ${OUT_DIR}/bhv_arm64_el2.bin"
elif command -v clang++ >/dev/null 2>&1; then
    clang++ --target=aarch64-none-elf -ffreestanding -fno-exceptions -fno-rtti -O2 \
        -c "${ROOT_DIR}/baremetal/arm64_el2/el2_boot.S" -o "${OUT_DIR}/el2_boot.o"
    clang++ --target=aarch64-none-elf -ffreestanding -fno-exceptions -fno-rtti -O2 \
        -c "${ROOT_DIR}/baremetal/arm64_el2/el2_main.cpp" -o "${OUT_DIR}/el2_main.o"
    if command -v ld.lld >/dev/null 2>&1; then
        ld.lld -T "${ROOT_DIR}/baremetal/arm64_el2/linker.ld" \
            "${OUT_DIR}/el2_boot.o" "${OUT_DIR}/el2_main.o" -o "${OUT_DIR}/bhv_arm64_el2.elf"
        echo "[OK] Built ARM64 EL2 ELF -> ${OUT_DIR}/bhv_arm64_el2.elf"
    else
        echo "[OK] Compiled ARM64 EL2 objects -> ${OUT_DIR}/el2_boot.o, ${OUT_DIR}/el2_main.o (install lld or aarch64-elf-gcc to link)"
    fi
fi

# 2. RISC-V64 HS-Mode Type-1 Hypervisor
if command -v riscv64-unknown-elf-g++ >/dev/null 2>&1; then
    riscv64-unknown-elf-g++ -march=rv64imafdc_h -mabi=lp64d -ffreestanding -fno-exceptions -fno-rtti -O2 \
        -T "${ROOT_DIR}/baremetal/riscv64_hs/linker.ld" -nostdlib \
        "${ROOT_DIR}/baremetal/riscv64_hs/hs_boot.S" \
        "${ROOT_DIR}/baremetal/riscv64_hs/hs_main.cpp" \
        -o "${OUT_DIR}/bhv_riscv64_hs.elf"
    riscv64-unknown-elf-objcopy -O binary "${OUT_DIR}/bhv_riscv64_hs.elf" "${OUT_DIR}/bhv_riscv64_hs.bin"
    echo "[OK] Built RISC-V64 HS-Mode Type-1 Hypervisor -> ${OUT_DIR}/bhv_riscv64_hs.bin"
elif command -v clang++ >/dev/null 2>&1; then
    clang++ --target=riscv64-none-elf -march=rv64imafdc_zicsr_zifencei -ffreestanding -fno-exceptions -fno-rtti -O2 \
        -c "${ROOT_DIR}/baremetal/riscv64_hs/hs_boot.S" -o "${OUT_DIR}/hs_boot.o"
    clang++ --target=riscv64-none-elf -march=rv64imafdc_zicsr_zifencei -ffreestanding -fno-exceptions -fno-rtti -O2 \
        -c "${ROOT_DIR}/baremetal/riscv64_hs/hs_main.cpp" -o "${OUT_DIR}/hs_main.o"
    if command -v ld.lld >/dev/null 2>&1; then
        ld.lld -T "${ROOT_DIR}/baremetal/riscv64_hs/linker.ld" \
            "${OUT_DIR}/hs_boot.o" "${OUT_DIR}/hs_main.o" -o "${OUT_DIR}/bhv_riscv64_hs.elf"
        echo "[OK] Built RISC-V64 HS-Mode ELF -> ${OUT_DIR}/bhv_riscv64_hs.elf"
    else
        echo "[OK] Compiled RISC-V64 HS-Mode objects -> ${OUT_DIR}/hs_boot.o, ${OUT_DIR}/hs_main.o"
    fi
fi
