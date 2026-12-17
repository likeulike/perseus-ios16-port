#!/usr/bin/env python3
"""Build 3-window Android sparse userdata image for Xiaomi Mi MIX 3 (perseus).

Window layout expected by package/PerseusUfs.cpp & package/PerseusPMGR.cpp:
  - 0 GiB ..  6 GiB (RO): Apple 20H392 OS APFS raw image
  - 6 GiB .. 10 GiB (RO): Apple 20H392 Cryptex1,SystemOS APFS raw image
  - 10 GiB .. 12 GiB (RW): 512-byte-sector GPT disk containing an HFS+ Data partition
                           at 4K LBA base+5 (sector 40 = byte offset 20480)
"""
import argparse
import binascii
import os
import shutil
import struct
import subprocess
import tempfile
import uuid
from pathlib import Path

GIB = 1024 * 1024 * 1024
OS_OFFSET = 0 * GIB
OS_LIMIT = 6 * GIB
SYS_OFFSET = 6 * GIB
SYS_LIMIT = 4 * GIB
DATA_OFFSET = 10 * GIB
DATA_SIZE = 2 * GIB
TOTAL_SIZE = 12 * GIB
SECTOR_SIZE = 512
SPARSE_BLK = 4096

HFS_TYPE_GUID = uuid.UUID('48465300-0000-11AA-AA11-00306543ECAC').bytes_le


def create_gpt_hfs_data_disk(out_raw: Path, label: str = 'Data') -> None:
    """Create a 2 GiB GPT image with one HFS+ partition starting at sector 40 (20 KiB)."""
    mkfs = shutil.which('mkfs.hfsplus')
    if not mkfs:
        raise RuntimeError('mkfs.hfsplus (hfsprogs) is required on Linux to format the Data partition')

    total_sectors = DATA_SIZE // SECTOR_SIZE
    first_lba = 40  # 40 * 512 = 20480 bytes = 5 * 4096 (matches PerseusUfs winLbaBase + 5 check)
    last_lba = total_sectors - 34
    part_sectors = last_lba - first_lba + 1

    with tempfile.NamedTemporaryFile(prefix='perseus-hfs-', suffix='.raw', delete=False) as tf:
        part_raw = Path(tf.name)
    try:
        subprocess.run(['truncate', '-s', str(part_sectors * SECTOR_SIZE), str(part_raw)], check=True)
        subprocess.run([mkfs, '-v', label, str(part_raw)], check=True)

        # Protective MBR + Primary & Backup GPT
        part_guid = uuid.uuid4().bytes_le
        disk_guid = uuid.uuid4().bytes_le
        entry = bytearray(128)
        entry[0:16] = HFS_TYPE_GUID
        entry[16:32] = part_guid
        struct.pack_into('<QQQ', entry, 32, first_lba, last_lba, 0)
        name_u16 = label.encode('utf-16-le')
        entry[56:56 + len(name_u16)] = name_u16

        entries = bytearray(128 * 128)
        entries[0:128] = entry
        entries_crc = binascii.crc32(entries) & 0xffffffff

        def gpt_hdr(cur_lba: int, alt_lba: int, part_lba: int) -> bytes:
            hdr = bytearray(92)
            hdr[0:8] = b'EFI PART'
            struct.pack_into('<IIIIQQQQ', hdr, 8, 0x00010000, 92, 0, 0, cur_lba, alt_lba, first_lba, last_lba)
            hdr[56:72] = disk_guid
            struct.pack_into('<QIII', hdr, 72, part_lba, 128, 128, entries_crc)
            crc = binascii.crc32(hdr) & 0xffffffff
            struct.pack_into('<I', hdr, 16, crc)
            return bytes(hdr).ljust(SECTOR_SIZE, b'\x00')

        pmbr = bytearray(SECTOR_SIZE)
        pmbr[446 + 4] = 0xEE
        struct.pack_into('<II', pmbr, 446 + 8, 1, min(total_sectors - 1, 0xffffffff))
        pmbr[510:512] = b'\x55\xaa'

        out_raw.parent.mkdir(parents=True, exist_ok=True)
        with out_raw.open('wb') as f:
            f.truncate(DATA_SIZE)
            f.seek(0)
            f.write(pmbr)
            f.write(gpt_hdr(1, total_sectors - 1, 2))
            f.write(entries)
            f.seek(first_lba * SECTOR_SIZE)
            with part_raw.open('rb') as pf:
                shutil.copyfileobj(pf, f, 4 * 1024 * 1024)
            f.seek((last_lba + 1) * SECTOR_SIZE)
            f.write(entries)
            f.seek((total_sectors - 1) * SECTOR_SIZE)
            f.write(gpt_hdr(total_sectors - 1, 1, last_lba + 1))
    finally:
        part_raw.unlink(missing_ok=True)


def write_sparse(windows: list[tuple[int, Path]], total_bytes: int, out_simg: Path) -> None:
    """Write an Android sparse v1.0 image from (offset, raw_file) windows with DONT_CARE gaps."""
    assert total_bytes % SPARSE_BLK == 0
    total_blks = total_bytes // SPARSE_BLK
    windows = sorted(windows, key=lambda x: x[0])

    # Pre-scan non-zero chunks at 4 KiB granularity (collapse all-zero runs into DONT_CARE)
    chunks: list[tuple[int, int, bytes | None]] = []  # (type, nblks, data_or_None)
    cur_blk = 0
    zero_blk = b'\x00' * SPARSE_BLK

    def add_dont_care(n: int) -> None:
        if n <= 0:
            return
        if chunks and chunks[-1][0] == 0xCAC3:
            t, prev_n, _ = chunks[-1]
            chunks[-1] = (t, prev_n + n, None)
        else:
            chunks.append((0xCAC3, n, None))

    for off, path in windows:
        if off % SPARSE_BLK != 0:
            raise ValueError(f'Window offset {off} not 4K-aligned')
        start_blk = off // SPARSE_BLK
        if start_blk < cur_blk:
            raise ValueError(f'Overlapping window at offset {off}')
        add_dont_care(start_blk - cur_blk)
        cur_blk = start_blk

        fsize = path.stat().st_size
        fblks = (fsize + SPARSE_BLK - 1) // SPARSE_BLK
        raw_run = bytearray()
        with path.open('rb') as fp:
            for _ in range(fblks):
                blk = fp.read(SPARSE_BLK)
                if len(blk) < SPARSE_BLK:
                    blk = blk.ljust(SPARSE_BLK, b'\x00')
                if blk == zero_blk:
                    if raw_run:
                        chunks.append((0xCAC1, len(raw_run) // SPARSE_BLK, bytes(raw_run)))
                        raw_run.clear()
                    add_dont_care(1)
                else:
                    raw_run.extend(blk)
                    if len(raw_run) >= 32 * 1024 * 1024:
                        chunks.append((0xCAC1, len(raw_run) // SPARSE_BLK, bytes(raw_run)))
                        raw_run.clear()
        if raw_run:
            chunks.append((0xCAC1, len(raw_run) // SPARSE_BLK, bytes(raw_run)))
        cur_blk += fblks

    add_dont_care(total_blks - cur_blk)

    out_simg.parent.mkdir(parents=True, exist_ok=True)
    with out_simg.open('wb') as out:
        # struct sparse_header (28 bytes)
        out.write(struct.pack('<IHHHHIIII', 0xED26FF3A, 1, 0, 28, 12, SPARSE_BLK, total_blks, len(chunks), 0))
        for ctype, nblks, payload in chunks:
            sz = 12 + (len(payload) if payload is not None else 0)
            out.write(struct.pack('<HHII', ctype, 0, nblks, sz))
            if payload is not None:
                out.write(payload)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--os-raw', type=Path, help='Raw Apple 20H392 OS APFS disk image (<= 6 GiB)')
    p.add_argument('--systemos-raw', type=Path, help='Raw Apple 20H392 Cryptex1,SystemOS APFS disk image (<= 4 GiB)')
    p.add_argument('--data-raw', type=Path, help='Optional existing 2 GiB Data GPT+HFS+ raw image; created if omitted')
    p.add_argument('--out', type=Path, required=True, help='Output sparse userdata image (.simg)')
    p.add_argument('--data-only', action='store_true', help='Write ONLY the 2 GiB Data window at offset 10 GiB (keeps OS/SystemOS intact)')
    args = p.parse_args()

    with tempfile.TemporaryDirectory(prefix='perseus-ud-') as td:
        td_path = Path(td)
        data_raw = args.data_raw
        if data_raw is None:
            data_raw = td_path / 'data.raw'
            create_gpt_hfs_data_disk(data_raw)

        if data_raw.stat().st_size > DATA_SIZE:
            raise SystemExit(f'Data image exceeds 2 GiB: {data_raw.stat().st_size}')

        if args.data_only:
            windows = [(DATA_OFFSET, data_raw)]
        else:
            if not args.os_raw or not args.systemos_raw:
                raise SystemExit('--os-raw and --systemos-raw are required unless --data-only is set')
            if args.os_raw.stat().st_size > OS_LIMIT:
                raise SystemExit('OS raw image exceeds 6 GiB window')
            if args.systemos_raw.stat().st_size > SYS_LIMIT:
                raise SystemExit('SystemOS raw image exceeds 4 GiB window')
            windows = [
                (OS_OFFSET, args.os_raw),
                (SYS_OFFSET, args.systemos_raw),
                (DATA_OFFSET, data_raw),
            ]

        write_sparse(windows, TOTAL_SIZE, args.out)
        print(f'Wrote {args.out} ({args.out.stat().st_size} bytes)')


if __name__ == '__main__':
    main()
