#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
GUEST_DIR="${ROOT}/guests/linux-arm64"
mkdir -p "${GUEST_DIR}"

MIRROR="dl-cdn.alpinelinux.org"
ALPINE_BASE=$(printf "https://%s/alpine/v3.21/releases/aarch64/netboot" "$MIRROR")

echo "=== Fetching ARM64 Linux Kernel (vmlinuz-virt) & initramfs ==="
if [ ! -f "${GUEST_DIR}/vmlinuz-virt" ]; then
    curl -fL "${ALPINE_BASE}/vmlinuz-virt" -o "${GUEST_DIR}/vmlinuz-virt"
fi

if [ ! -f "${GUEST_DIR}/initramfs-virt" ]; then
    curl -fL "${ALPINE_BASE}/initramfs-virt" -o "${GUEST_DIR}/initramfs-virt"
fi

python3 - "${GUEST_DIR}/vmlinuz-virt" "${GUEST_DIR}/Image" << 'PY'
import sys, zlib

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read()

if len(data) >= 0x40 and data[0x38:0x3C] == b"ARM\x64":
    open(dst, "wb").write(data)
    print("[BHV] Raw ARM64 Linux Image ready.")
    sys.exit(0)

# Scan for embedded gzip stream (EFI zboot / vmlinuz)
pos = 0
while True:
    idx = data.find(b"\x1f\x8b\x08", pos)
    if idx < 0:
        raise SystemExit("[BHV] Could not locate embedded gzip Linux Image in vmlinuz-virt")
    try:
        dec = zlib.decompressobj(16 + zlib.MAX_WBITS).decompress(data[idx:])
        if len(dec) >= 0x40 and dec[0x38:0x3C] == b"ARM\x64":
            open(dst, "wb").write(dec)
            print(f"[BHV] Extracted uncompressed ARM64 Linux Image ({len(dec)} bytes) from offset 0x{idx:x}")
            sys.exit(0)
    except Exception:
        pass
    pos = idx + 1
PY

echo "=== Booting ARM64 Linux inside BriansHypervisor (4 SMP CPUs, 1024 MB RAM) ==="
"${ROOT}/build/bhv" \
    --cpus 4 \
    --ram 1024 \
    --kernel "${GUEST_DIR}/Image" \
    --initrd "${GUEST_DIR}/initramfs-virt" \
    --cmdline "console=ttyAMA0 earlycon=pl011,0x09000000 rdinit=/bin/sh" \
    --net "$@"
