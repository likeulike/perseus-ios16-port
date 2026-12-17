#!/usr/bin/env python3
"""Generate PerseusA630Fw.h embedding perseus Adreno 630 firmware blobs."""
from pathlib import Path
import sys

DEVICE = Path(__file__).resolve().parents[1]
FW_DIR = DEVICE / 'firmware' / 'adreno'
OUT_H = Path(sys.argv[1]) if len(sys.argv) > 1 else DEVICE / '.cache' / 'pmgr' / 'PerseusA630Fw.h'

BLOBS = [
    ('kA630GmuFw', FW_DIR / 'a630_gmu.bin'),
    ('kA630SqeFw', FW_DIR / 'a630_sqe.fw'),
    ('kA630ZapMdt', FW_DIR / 'a630_zap.mdt'),
    ('kA630ZapB02', FW_DIR / 'a630_zap.b02'),
]

lines = [
    '#pragma once',
    '#include <stdint.h>',
    '',
]
for sym, path in BLOBS:
    data = path.read_bytes()
    lines.append(f'static constexpr uint32_t {sym}Size = {len(data)}u;')
    lines.append(f'static const uint8_t {sym}[{len(data)}] = {{')
    for i in range(0, len(data), 16):
        chunk = ', '.join(f'0x{b:02x}' for b in data[i:i+16])
        lines.append(f'    {chunk},')
    lines.append('};')
    lines.append('')

OUT_H.parent.mkdir(parents=True, exist_ok=True)
new_text = '\n'.join(lines)
if not OUT_H.exists() or OUT_H.read_text() != new_text:
    OUT_H.write_text(new_text)
print(f'Generated {OUT_H}')
