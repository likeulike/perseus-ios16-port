#!/usr/bin/env python3
"""Download GitHub Actions GPU plugin artifact (or use local dir), merge 20H392 trustcache, build payload + bootimg."""
import argparse
import json
import os
import shutil
import subprocess
from pathlib import Path

PERSEUS = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()
UNIXNU = Path(os.environ.get('UNIXNU_ROOT') or (PERSEUS.parent / 'UniXNU')).resolve()
UEFI = Path(os.environ.get('UNIXNU_UEFI') or (PERSEUS.parent / 'uefi-perseus')).resolve()
OS_PROFILE = 'ios-16.7.16-20H392-unixnu'
OUT_WORK = UNIXNU / 'out/perseus' / OS_PROFILE / 'perseus_ios16_mainline'


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--run-id', help='GitHub Actions run ID to download GPU plugin artifact from')
    p.add_argument('--repo', default='likeulike/UniXNU-perseus', help='GitHub repo hosting the GPU plugin workflow')
    p.add_argument('--artifact-dir', type=Path, default=PERSEUS / 'build/gh-gpu-artifact')
    p.add_argument('--unixnu', type=Path, default=UNIXNU)
    p.add_argument('--uefi', type=Path, default=UEFI)
    p.add_argument('--dtb', type=Path, default=Path(os.environ.get('PERSEUS_DTB') or (PERSEUS / 'firmware/boot_dtb_1.dtb')))
    p.add_argument('--fd', type=Path, default=OUT_WORK / 'firmware/SILICIUM_UEFI.fd')
    p.add_argument('--kernelcache', type=Path, default=Path(os.environ.get('UNIXNU_KERNELCACHE') or (UNIXNU / 'out/ipsw/20H392/kernelcache.decompressed')))
    p.add_argument('--base-tc', type=Path, default=UNIXNU / 'out/ipsw/20H392/20H392-all.darwinboot.trustcache')
    p.add_argument('--boot-out', type=Path, default=PERSEUS / 'build/perseus-unixnu-ios16-mainline-boot.img')
    p.add_argument('--no-gpu', action='store_true', help='Build CPU-fallback boot.img without GPU addon / gpu-metal=1')
    p.add_argument('--reset-data', action='store_true', help='Embed data-reset=1 boot-arg (WARNING: resets Data volume)')
    args = p.parse_args()

    unixnu = args.unixnu.resolve()
    uefi = args.uefi.resolve()
    dtb = args.dtb.resolve()
    fd = args.fd.resolve()
    kc = args.kernelcache.resolve()
    base_tc = args.base_tc.resolve()
    boot_out = args.boot_out.resolve()
    boot_out.parent.mkdir(parents=True, exist_ok=True)

    import tomllib
    bt = tomllib.loads((PERSEUS / 'board.toml').read_text())
    kline_parts = ([] if args.no_gpu else ['gpu-metal=1', 'gpu-addon=1']) + [str(x) for x in bt['payload']['kernel_args']]
    kline = ' '.join(kline_parts)
    assert len(kline) <= 607, f'kernel_args ({len(kline)} bytes) exceeds XNU BOOT_LINE_LENGTH 607!'
    payload_cmd = [
        'python3', str(unixnu / 'unixnu'), 'build', 'payload',
        '-D', str(PERSEUS),
        '--os', OS_PROFILE,
        '--kernelcache', str(kc),
    ]

    if args.no_gpu:
        payload_cmd += ['--owner-trust-cache', str(base_tc)]
    else:
        art = args.artifact_dir.resolve()
        if args.run_id:
            if art.exists():
                shutil.rmtree(art)
            art.mkdir(parents=True, exist_ok=True)
            subprocess.run([
                'gh', 'run', 'download', args.run_id,
                '--repo', args.repo,
                '-n', 'perseus-gpu-plugin-ios16.7',
                '-D', str(art),
            ], check=True)
        trust_json = next(art.rglob('trust.json'))
        gpu_addon = next(art.rglob('gpu-addon.bin'))
        wp_dir = PERSEUS / 'build/wallpaper-overlay'
        if wp_dir.is_dir():
            import struct, zlib
            raw = gpu_addon.read_bytes()
            assert raw[:8] == b'NGPUADD2'
            cnt, pad0, _ = struct.unpack('<IIQ', raw[8:24])
            body, extra = bytearray(raw[24:]), 0
            for wf in sorted(wp_dir.rglob('*')):
                if not wf.is_file(): continue
                rel = wf.relative_to(wp_dir).as_posix().encode('utf-8') + b'\0'
                d = wf.read_bytes(); c = zlib.compress(d, 6)
                body += struct.pack('<IIQQ', len(rel), 0o644, len(d), len(c))
                body += rel + bytes(-len(rel) % 8) + c + bytes(-len(c) % 8)
                extra += 1
            if extra:
                out_a = art / 'gpu-addon-wallpaper.bin'
                out_a.write_bytes(b'NGPUADD2' + struct.pack('<IIQ', cnt + extra, 0, 24 + len(body)) + bytes(body))
                gpu_addon = out_a
        trust = json.loads(trust_json.read_text())
        hashes = [trust['cdhash'], trust['daemon_cdhash'], trust['turnip_cdhash']]
        merged_tc = art / '20H392-owner-gpu.trustcache'
        subprocess.run([
            'python3', str(unixnu / 'scripts/trust-append-module.py'),
            str(base_tc), str(merged_tc), *hashes,
        ], check=True)
        payload_cmd += [
            '--owner-trust-cache', str(merged_tc),
            '--gpu-addon', str(gpu_addon),
            '--kernel-arg', 'gpu-metal=1',
            '--kernel-arg', 'gpu-addon=1',
        ]

    if args.reset_data:
        payload_cmd += ['--kernel-arg', 'data-reset=1']
    subprocess.run(payload_cmd, cwd=str(unixnu), check=True)

    boot_cmd = [
        'python3', str(unixnu / 'unixnu'), 'bootimg',
        '-D', str(PERSEUS),
        '--os', OS_PROFILE,
        '--uefi', str(uefi),
        '--fd', str(fd),
        '--dtb', str(dtb),
        '-o', str(boot_out),
    ]
    subprocess.run(boot_cmd, cwd=str(unixnu), check=True)
    print(f'READY: {boot_out} ({boot_out.stat().st_size} bytes)')


if __name__ == '__main__':
    main()

