#!/usr/bin/env bash
set -euo pipefail

mkdir -p build
CC_BIN="aarch64-elf-gcc"
OBJCOPY_BIN="aarch64-elf-objcopy"
if ! command -v "$CC_BIN" >/dev/null 2>&1; then
    CC_BIN="aarch64-linux-gnu-gcc"
    OBJCOPY_BIN="aarch64-linux-gnu-objcopy"
fi

"$CC_BIN" -ffreestanding -fno-builtin -nostdlib \
    -Wl,--no-warn-rwx-segments \
    -Ideps/BriansSoftwareNet/include \
    -T guests/bsnet_guest_test/linker.ld \
    guests/bsnet_guest_test/boot.S \
    guests/bsnet_guest_test/guest_main.c \
    deps/BriansSoftwareNet/drivers/virtio_kbd.c \
    deps/BriansSoftwareNet/drivers/virtio_net.c \
    deps/BriansSoftwareNet/src/bs_net.c \
    -o build/bsnet_guest_test.elf

"$OBJCOPY_BIN" -O binary build/bsnet_guest_test.elf build/bsnet_guest_test.bin
echo "Built build/bsnet_guest_test.elf and build/bsnet_guest_test.bin"
