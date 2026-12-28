#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
GUEST_DIR="${ROOT}/guests/linux-arm64"
mkdir -p "${GUEST_DIR}"

ALPINE_VER="3.21.3"
ALPINE_BASE="https://alpinelinux.org"

echo "=== Fetching ARM64 Linux Kernel (vmlinuz-virt) & initramfs ==="
if [ ! -f "${GUEST_DIR}/vmlinuz-virt" ]; then
    curl -fL "${ALPINE_BASE}/vmlinuz-virt" -o "${GUEST_DIR}/vmlinuz-virt"
fi

if [ ! -f "${GUEST_DIR}/initramfs-virt" ]; then
    curl -fL "${ALPINE_BASE}/initramfs-virt" -o "${GUEST_DIR}/initramfs-virt"
fi

# Decompress gzip-compressed ARM64 Image if needed (Linux ARM64 Image magic = "ARM\x64" at 0x38)
if file "${GUEST_DIR}/vmlinuz-virt" | grep -q "gzip compressed"; then
    echo "[BHV] Decompressing gzip-compressed ARM64 Linux Image..."
    gunzip -c "${GUEST_DIR}/vmlinuz-virt" > "${GUEST_DIR}/Image"
else
    cp "${GUEST_DIR}/vmlinuz-virt" "${GUEST_DIR}/Image"
fi

echo "=== Booting ARM64 Linux inside BriansHypervisor (4 SMP CPUs, 1024 MB RAM) ==="
"${ROOT}/build/bhv" \
    --cpus 4 \
    --ram 1024 \
    --kernel "${GUEST_DIR}/Image" \
    --initrd "${GUEST_DIR}/initramfs-virt" \
    --cmdline "console=ttyAMA0 earlycon=pl011,0x09000000 rdinit=/bin/sh" \
    --net
