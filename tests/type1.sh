#!/usr/bin/env bash
# Boots both bare-metal hypervisors in QEMU with their built-in guests.
#
# Optionally boots Linux on top as well: set ARM64_IMAGE / RISCV64_IMAGE to
# uncompressed kernel Images and ARM64_INITRD / RISCV64_INITRD to initramfs
# archives whose /init prints "GUEST: done" and powers off.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="${ROOT}/build/baremetal"
LOG="$(mktemp)"
trap 'rm -f "${LOG}"' EXIT
failed=0

run() {   # run <description> <pattern> <qemu command...>
    local what="$1" pattern="$2"; shift 2
    timeout "${TIMEOUT:-60}" "$@" -nographic -no-reboot < /dev/null > "${LOG}" 2>&1 || true
    if grep -aq "${pattern}" "${LOG}"; then echo "ok:   ${what}"; else echo "FAIL: ${what}"; tail -n 40 "${LOG}"; failed=1; fi
}

"${ROOT}/scripts/build_baremetal.sh"
for gic in 2 3; do
    ARM=(qemu-system-aarch64 -M "virt,virtualization=on,gic-version=${gic}" -cpu cortex-a57 -smp 4 -m 2G -kernel "${BIN}/bhv_arm64_el2.bin")
    run "ARM64 EL2, GICv${gic}, built-in guest" "EL1 guest\] PASS" "${ARM[@]}"
    if [ -n "${ARM64_IMAGE:-}" ]; then
        TIMEOUT=300 run "ARM64 EL2, GICv${gic}, SMP Linux" "GUEST: done" "${ARM[@]}" \
            -device "loader,file=${ARM64_IMAGE},addr=0x40200000,force-raw=on" -initrd "${ARM64_INITRD}" \
            -append "console=ttyAMA0 rdinit=/init"
    fi
done
for sstc in true false; do
    RV=(qemu-system-riscv64 -M virt -cpu "rv64,h=true,sstc=${sstc}" -smp 4 -m 2G -kernel "${BIN}/bhv_riscv64_hs.bin")
    run "RISC-V HS, sstc=${sstc}, built-in guest" "VS guest\] PASS" "${RV[@]}"
    if [ -n "${RISCV64_IMAGE:-}" ]; then
        TIMEOUT=300 run "RISC-V HS, sstc=${sstc}, SMP Linux" "GUEST: done" "${RV[@]}" \
            -device "loader,file=${RISCV64_IMAGE},addr=0x80400000,force-raw=on" -initrd "${RISCV64_INITRD}" \
            -append "console=ttyS0 rdinit=/init"
    fi
done
exit "${failed}"
