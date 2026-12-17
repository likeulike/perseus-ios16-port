# Third-Party Notices and Content Policy

This repository contains original board drivers, configurations, build scripts,
and patches for running Apple's open-source XNU kernel and user-supplied iOS
images on the Xiaomi Mi MIX 3 (`perseus`).

## No Proprietary Binaries Distributed

To respect copyright and prevent redistribution of third-party binaries, this
repository intentionally excludes:

1. **Apple Inc. software & images**: No IPSW, `kernelcache`, `dyld_shared_cache`,
   DeviceTree, TrustCache, or Apple binaries are included. Users supply the
   unmodified `iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw` downloaded
   directly from Apple CDN (`updates.cdn-apple.com`) on their own build host.
   ABI offsets for `IOMobileFramebufferLegacy` / `IOHIDDevice` are computed on
   the user's machine from their local `kernelcache` by `scripts/build-perseus-pmgr.py`.
2. **Qualcomm / Xiaomi proprietary firmware & binary DTB**: No `a630_gmu.bin`,
   `a630_sqe.fw`, `a630_zap.*`, or stock Android binary `.dtb` files are stored
   in this repository. Users extract these directly from their own Mi MIX 3
   hardware (`/vendor/firmware/` and stock `boot.img`) and may optionally verify
   them against the SHA-256 digests recorded in `upstream.lock.json`.

## Component Licenses

- `package/*.cpp`, `scripts/*`, `tools/*`, `configs/*`: BSD-2-Clause-Patent / MIT
  compatible with upstream UniXNU (`UniXNU/UniXNU`).
- `external/os-profiles/**/patches/xnu/*.patch`, `patches/xnu/*.patch`: Patches
  against Apple's open-source XNU (`APSL-2.0`), retaining upstream notices.
- `patches/mesa/turnip-a6xx-emulate-8bit-16bit-ssbo.patch`: MIT (Mesa / Turnip).
- `external/uefi-perseus/`, `external/patches/uefi-perseus.patch`:
  `BSD-2-Clause-Patent` (Project Silicium / Mu-Silicium).
