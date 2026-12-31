#!/usr/bin/env bash
# Builds both Type-1 hypervisors. Uses a GCC cross toolchain when there is one,
# otherwise clang + lld. Fails if a target cannot be linked.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${ROOT}/build/baremetal"
mkdir -p "${OUT}"

COMMON=(-std=c++20 -ffreestanding -fno-exceptions -fno-rtti -fno-pic -fno-stack-protector
        -fno-asynchronous-unwind-tables -O2 -Wall -Wextra)

find_tool() { for t in "$@"; do command -v "$t" && return 0; done; return 1; }

# build <name> <source dir> <boot.S> <main.cpp> <clang target> <gcc candidates> -- <arch flags>
build() {
    local name="$1" dir="${ROOT}/baremetal/$2" boot="$3" main="$4" target="$5" gccs="$6"; shift 7
    local arch=("$@") cxx objcopy elf="${OUT}/${name}.elf"
    if cxx="$(find_tool ${gccs})"; then
        objcopy="${cxx%g++}objcopy"
        "${cxx}" "${COMMON[@]}" "${arch[@]}" -nostdlib -static -no-pie -T "${dir}/linker.ld" \
            -Wl,--build-id=none -Wl,-z,max-page-size=4096 -Wl,--no-warn-rwx-segments \
            "${dir}/${boot}" "${dir}/${main}" -o "${elf}"
    elif cxx="$(find_tool clang++)" && command -v ld.lld >/dev/null && objcopy="$(find_tool llvm-objcopy)"; then
        "${cxx}" --target="${target}" "${COMMON[@]}" "${arch[@]}" -c "${dir}/${boot}" -o "${OUT}/${name}_boot.o" -Wno-unused-command-line-argument
        "${cxx}" --target="${target}" "${COMMON[@]}" "${arch[@]}" -c "${dir}/${main}" -o "${OUT}/${name}_main.o"
        ld.lld -static -T "${dir}/linker.ld" "${OUT}/${name}_boot.o" "${OUT}/${name}_main.o" -o "${elf}"
    else
        echo "[!] ${name}: install ${gccs%% *} (or clang, lld and llvm-objcopy)" >&2
        return 1
    fi
    "${objcopy}" -O binary "${elf}" "${OUT}/${name}.bin"
    echo "[OK] ${OUT}/${name}.bin"
}

echo "=== Building BriansHypervisor Type-1 targets ==="
build bhv_arm64_el2 arm64_el2 el2_boot.S el2_main.cpp aarch64-none-elf \
    "aarch64-elf-g++ aarch64-none-elf-g++ aarch64-linux-gnu-g++" -- \
    -march=armv8-a -mgeneral-regs-only -mstrict-align
build bhv_riscv64_hs riscv64_hs hs_boot.S hs_main.cpp riscv64-none-elf \
    "riscv64-unknown-elf-g++ riscv64-elf-g++ riscv64-linux-gnu-g++" -- \
    -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany -mno-relax
