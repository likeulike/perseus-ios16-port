#!/usr/bin/env python3
"""Generate the Apple Device Tree (ADT) for Xiaomi Mi MIX 3 (perseus, SDM845)."""
import argparse
from pathlib import Path
import os
import struct
import zlib

# Upper DDR bank above every Qualcomm XPU carve-out.
# Safe default bank window (1.95 GiB above 4 GiB) works on 6/8/10 GiB SDM845 variants.
DRAM_BASE = 0x100000000
DRAM_SIZE_SAFE = 0x7CC00000
ARMIO_BASE = 0x01000000
# Verified from stock perseus SDM845 v2.1 DTB (boot_dtb_1.dtb)
GICD = 0x17A00000
GICR = 0x17A60000
TIMEBASE = 19200000
TIMER_INTID = 19
# 4x Kryo 385 Silver (Cortex-A55, 0x000..0x300) + 4x Gold (Cortex-A75, 0x400..0x700)
SILVER_CORES = 4
SILVER_HZ = 1804800000
GOLD_HZ = 2803200000


def u32(value):
    return struct.pack('<I', value)


def u64(*values):
    return struct.pack('<' + 'Q' * len(values), *values)


def node(name, properties=(), children=()):
    properties = [('name', name.encode() + b'\0'), *properties]
    result = bytearray(struct.pack('<II', len(properties), len(children)))
    for key, value in properties:
        encoded = key.encode()
        if len(encoded) > 31:
            raise ValueError('ADT property name exceeds 31 bytes')
        result += struct.pack('<32sI', encoded, len(value))
        result += value + bytes(-len(value) % 4)
    return bytes(result) + b''.join(children)


def empty_nvram_proxy():
    def header(name, size):
        raw = bytearray(struct.pack('<BBH12s', 0x70, 0, size // 16, name))
        checksum = sum(raw)
        while checksum > 255:
            checksum = (checksum & 255) + (checksum >> 8)
        raw[1] = checksum
        return raw

    image = bytearray(8192)
    image[:16] = header(b'nvram', 32)
    image[32:48] = header(b'common', 16 + 2048)
    free_at = 32 + 16 + 2048
    image[free_at:free_at + 16] = header(b'free', len(image) - free_at)
    struct.pack_into('<I', image, 16, zlib.adler32(image[20:]))
    return [('nvram-bank-size', u32(len(image))),
            ('nvram-bank-count', u32(1)), ('nvram-current-bank', u32(0)),
            ('nvram-proxy-data', bytes(image))]


def build(*, cpu_count=1, dram_size=DRAM_SIZE_SAFE, owned_memory_size=0x40000000, seed=None):
    if cpu_count not in range(1, 9):
        raise ValueError('cpu count must be 1..8')
    seed = os.urandom(64) if seed is None else seed
    cpus = []
    for core in range(cpu_count):
        gold = core >= SILVER_CORES
        cpus.append(node(f'cpu{core}', [
            ('device_type', b'cpu\0'),
            ('compatible', b'arm,cortex-a75\0' if gold else b'arm,cortex-a55\0'),
            ('reg', u32(core << 8)),
            ('state', b'running\0' if core == 0 else b'waiting\0'),
            ('timebase-frequency', u32(TIMEBASE)),
            ('clock-frequency', u32(GOLD_HZ if gold else SILVER_HZ)),
        ]))
    return node('device-tree', [
        ('model', b'perseus-platform-bringup\0'),
        ('compatible', b'xiaomi,perseus\0qcom,sdm845\0'),
        ('#address-cells', u32(2)), ('#size-cells', u32(2)),
    ], [
        node('chosen', [
            ('random-seed', seed),
            ('dram-base', u64(DRAM_BASE)), ('dram-size', u64(dram_size)),
            ('darwinboot-memory-size', u64(owned_memory_size)),
            ('darwinboot-memory-range', u64(DRAM_BASE, dram_size)),
            ('crypto-hash-method', b'sha2-384\0'),
            *empty_nvram_proxy(),
        ], [node('memory-map'), node('manifest-properties')]),
        node('cpus', [('#address-cells', u32(1)), ('#size-cells', u32(0))], cpus),
        node('psci', [('compatible', b'arm,psci-1.0\0'), ('method', b'smc\0')]),
        node('defaults', [('sleep-disabled', u32(1))]), node('options'),
        node('product', [('product-name', b'Mi MIX 3\0'),
                         ('model', b'xiaomi,perseus\0')]),
        node('arm-io', [
            ('device_type', b'perseus-io\0'),
            ('#address-cells', u32(2)), ('#size-cells', u32(2)),
            ('ranges', u64(0, ARMIO_BASE, 0x100000000 - ARMIO_BASE)),
        ], [node('intc', [
            ('compatible', b'arm,gic-v3\0'), ('interrupt-controller', b''),
            ('reg', u64(GICD - ARMIO_BASE, 0x10000, GICR - ARMIO_BASE, 0x100000)),
            ('redistributor-stride', u64(0x20000)),
            ('virtual-timer-intid', u32(TIMER_INTID)),
        ])]),
    ])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--owned-memory-size', type=lambda v: int(v, 0), default=0x40000000)
    parser.add_argument('--dram-size', type=lambda v: int(v, 0), default=None)
    parser.add_argument('--cpu-regs', default='0')
    parser.add_argument('--psci-method', choices=['smc'], default='smc')
    args, _unknown = parser.parse_known_args()
    regs = [int(v, 0) for v in args.cpu_regs.split(',')]
    dram_sz = args.dram_size if args.dram_size is not None else max(DRAM_SIZE_SAFE, args.owned_memory_size + 0x10000000)
    blob = build(cpu_count=len(regs), owned_memory_size=args.owned_memory_size, dram_size=dram_sz)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(blob)
    print(f'{args.output}: {len(blob)} bytes')


if __name__ == '__main__':
    main()
