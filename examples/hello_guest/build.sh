#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${DIR}/build"
mkdir -p "${OUT}"

CXX=""
for t in aarch64-elf-g++ aarch64-none-elf-g++ aarch64-linux-gnu-g++; do
    if command -v "$t" >/dev/null 2>&1; then CXX="$t"; break; fi
done

if [ -n "${CXX}" ]; then
    "${CXX}" -ffreestanding -fno-tree-loop-distribute-patterns -fno-exceptions -fno-rtti -fno-pic -fno-pie -mno-outline-atomics -mstrict-align -fno-stack-protector -mgeneral-regs-only -O2 -Wall \
        -T "${DIR}/linker.ld" -nostdlib -static -no-pie -Wl,--build-id=none -Wl,--no-warn-rwx-segments \
        "${DIR}/start.S" "${DIR}/kernel.cpp" -o "${OUT}/hello_guest.elf"
    echo "[OK] Built ${OUT}/hello_guest.elf"
elif command -v clang++ >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1; then
    clang++ --target=aarch64-none-elf -ffreestanding -fno-exceptions -fno-rtti -fno-pic -fno-pie -mno-outline-atomics -mstrict-align -mgeneral-regs-only -O2 \
        -c "${DIR}/start.S" -o "${OUT}/start.o"
    clang++ --target=aarch64-none-elf -ffreestanding -fno-exceptions -fno-rtti -fno-pic -fno-pie -mno-outline-atomics -mstrict-align -mgeneral-regs-only -O2 \
        -c "${DIR}/kernel.cpp" -o "${OUT}/kernel.o"
    ld.lld -T "${DIR}/linker.ld" "${OUT}/start.o" "${OUT}/kernel.o" -o "${OUT}/hello_guest.elf"
    echo "[OK] Built ${OUT}/hello_guest.elf"
else
    echo "[!] Install aarch64-elf-gcc or llvm (brew install aarch64-elf-gcc lld) to build hello_guest.elf"
    exit 1
fi
