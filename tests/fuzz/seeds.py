#!/usr/bin/env python3
"""Writes a seed corpus for fuzz_guest: one well-formed request of each kind.

    python3 tests/fuzz/seeds.py corpus/

The byte layout mirrors the action decoder in fuzz_guest.cpp.
"""
import struct
import sys
from pathlib import Path

BLK, GPU, INPUT, NET = 0, 1, 2, 5
RAM = 0x40000000
MAC = bytes.fromhex("525400424856")
GUEST, GW, DNS = bytes([10, 0, 2, 15]), bytes([10, 0, 2, 2]), bytes([10, 0, 2, 3])


def bring_up(dev):
    return bytes([3, dev, 4])                       # 16-entry queues


def desc(length, data=b"", writable=False):
    return bytes([1 if writable else 0]) + struct.pack("<HH", length, len(data)) + data


def submit(dev, queue, *descs):
    return bytes([11, dev, queue, len(descs) - 1]) + b"".join(descs)


def blk(kind, sector, *middle):
    return submit(BLK, 0, desc(16, struct.pack("<IIQ", kind, 0, sector)), *middle, desc(1, writable=True))


def gpu(queue, kind, body=b"", reply=64):
    cmd = struct.pack("<IIQII", kind, 0, 0, 0, 0) + body
    return submit(GPU, queue, desc(len(cmd), cmd), desc(reply, writable=True))


def csum(data):
    if len(data) % 2:
        data += b"\0"
    total = sum(struct.unpack(f">{len(data) // 2}H", data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return struct.pack(">H", ~total & 0xFFFF)


def frame(payload, ethertype=0x0800, dst=b"\xff" * 6):
    data = bytes(12) + dst + MAC + struct.pack(">H", ethertype) + payload
    return submit(NET, 1, desc(len(data), data))


def ipv4(proto, dst, l4):
    head = struct.pack(">BBHHHBBH", 0x45, 0, 20 + len(l4), 1, 0, 64, proto, 0) + GUEST + dst
    return head[:10] + csum(head) + head[12:] + l4


def udp(dst, sport, dport, data):
    return ipv4(17, dst, struct.pack(">HHHH", sport, dport, 8 + len(data), 0) + data)


def tcp(dst, flags, seq=1000, ack=0, data=b"", options=b""):
    head = struct.pack(">HHIIBBHHH", 40000, 80, seq, ack, (5 + len(options) // 4) << 4, flags, 65535, 0, 0)
    return ipv4(6, dst, head + options + data)


rect = struct.pack("<IIII", 0, 0, 64, 48)
dhcp = bytes([1, 1, 6, 0]) + bytes(24) + MAC + bytes(202) + bytes.fromhex("63825363") + bytes([53, 1, 1, 255])
arp = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 1) + MAC + GUEST + bytes(6) + GW
echo = bytes([8, 0]) + csum(bytes([8, 0, 0, 0, 0, 1, 0, 1]) + b"ping") + bytes([0, 1, 0, 1]) + b"ping"
rx_buffers = submit(NET, 0, desc(2048, writable=True)) * 4

seeds = {
    "blk_read": bring_up(BLK) + blk(0, 1, desc(1024, writable=True)),
    "blk_write": bring_up(BLK) + blk(1, 2, desc(512, b"data")) + blk(4, 0) + blk(0, 2, desc(512, writable=True)),
    "blk_id": bring_up(BLK) + blk(8, 0, desc(20, writable=True)),
    "gpu_scanout": bring_up(GPU) + gpu(0, 0x100, reply=512)
        + gpu(0, 0x101, struct.pack("<IIII", 1, 1, 64, 48))
        + gpu(0, 0x106, struct.pack("<IIQII", 1, 1, RAM + 0x30000, 64 * 48 * 4, 0))
        + gpu(0, 0x103, rect + struct.pack("<II", 0, 1))
        + gpu(0, 0x105, rect + struct.pack("<QII", 0, 1, 0))
        + gpu(0, 0x104, rect + struct.pack("<II", 1, 0))
        + bytes([12, GPU])
        + gpu(0, 0x107, struct.pack("<II", 1, 0)) + gpu(0, 0x102, struct.pack("<II", 1, 0)),
    "gpu_cursor": bring_up(GPU) + gpu(0, 0x101, struct.pack("<IIII", 2, 1, 64, 64))
        + gpu(1, 0x300, struct.pack("<IIIIIIII", 0, 5, 5, 0, 2, 1, 1, 0))
        + gpu(1, 0x301, struct.pack("<IIIIIIII", 0, 9, 9, 0, 0, 0, 0, 0)) + bytes([12, GPU]),
    "input_keys": bring_up(INPUT) + submit(INPUT, 0, desc(8, writable=True)) * 4 + bytes([7, INPUT, 30, 0, 1])
        + submit(INPUT, 1, desc(8, struct.pack("<HHI", 0x11, 0, 1))),
    "net_arp": bring_up(NET) + rx_buffers + frame(arp, 0x0806),
    "net_ping": bring_up(NET) + rx_buffers + frame(ipv4(1, GW, echo)),
    "net_dhcp": bring_up(NET) + rx_buffers + frame(udp(b"\xff" * 4, 68, 67, dhcp)),
    "net_dns": bring_up(NET) + rx_buffers + frame(udp(DNS, 5353, 53, b"\x12\x34\x01\x00\x00\x01" + bytes(6) + b"\x01a\x00\x00\x01\x00\x01")),
    "net_tcp": bring_up(NET) + rx_buffers
        + frame(tcp(GW, 0x02, options=bytes([2, 4, 5, 180, 1, 3, 3, 7])))
        + frame(tcp(GW, 0x10, seq=1001, ack=1, data=b"GET / HTTP/1.0\r\n\r\n"))
        + frame(tcp(GW, 0x11, seq=1019, ack=1)) + frame(tcp(GW, 0x04, seq=1020)),
    "snapshot": bring_up(BLK) + bytes([8, BLK]) + bring_up(GPU) + bytes([8, GPU]) + bytes([8, NET]),
    "gic": bytes([0x87, 0, 0, 0, 0, 0, 1, 2]) + bytes([5, 0, 0, 0, 0, 0, 1]) + bytes([5, 0, 0, 4, 0, 0, 0xF0])
        + bytes([0x87, 0, 0, 0, 1, 4, 0, 0, 0, 8, 2]) + bytes([7, 0, 0, 0, 4]) + bytes([6, 0, 0, 0x0C, 0])
        + bytes([5, 0, 0, 0x10, 0, 0, 27]) + bytes([0x88, 0, 0, 0, 1, 2]),
    "psci": bytes([9, 0, 0, 3, 0, 1, 1, 0, 0, 0, 0, 0, 0, 1]) + bytes([9, 0, 1, 2, 0, 0, 0, 0, 0, 0, 0]),
}

out = Path(sys.argv[1] if len(sys.argv) > 1 else "corpus")
out.mkdir(parents=True, exist_ok=True)
for name, data in seeds.items():
    (out / name).write_bytes(data)
print(f"wrote {len(seeds)} seeds to {out}")
