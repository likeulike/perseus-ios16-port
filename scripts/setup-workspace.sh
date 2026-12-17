#!/usr/bin/env bash
set -euo pipefail

# Bootstrap a clean sibling workspace (<ws>/UniXNU, <ws>/UniXNU-sdm845-common,
# <ws>/uefi-perseus) at the exact upstream SHAs in upstream.lock.json and apply
# all perseus patches.

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WS_DIR="${1:-$(cd "$REPO_DIR/.." && pwd)}"

UNIXNU_COMMIT="46e733132a52b16fb92f12802cfbe244814e6f2b"
UEFI_COMMIT="08427148f2f344615b0106922aefdfaea6f1269c"

declare -A SUBMODULE_SHAS=(
  ["drivers/ArmCpu"]="7620b6517dd101e13467d1bf7eb27602ea6b2d2a"
  ["drivers/DarwinBoot"]="59fcf5d493a579d1a8a81b758a06686ff23f3910"
  ["drivers/GopFramebuffer"]="2bb3503f0d6206a14011abe5104448e82700f19d"
  ["kits/XnuPrelink"]="cece654a0d2eb258acd6ec0d221ff0ccf7a47b64"
)

echo "[1/5] Workspace: $WS_DIR"
mkdir -p "$WS_DIR"

if [ ! -d "$WS_DIR/UniXNU/.git" ]; then
  git clone https://github.com/UniXNU/UniXNU.git "$WS_DIR/UniXNU"
fi
git -C "$WS_DIR/UniXNU" fetch origin "$UNIXNU_COMMIT"
git -C "$WS_DIR/UniXNU" checkout -f "$UNIXNU_COMMIT"
git -C "$WS_DIR/UniXNU" submodule update --init --recursive

for sub in "${!SUBMODULE_SHAS[@]}"; do
  sha="${SUBMODULE_SHAS[$sub]}"
  git -C "$WS_DIR/UniXNU/$sub" fetch origin "$sha" || true
  git -C "$WS_DIR/UniXNU/$sub" checkout -f "$sha"
done

echo "[2/5] Applying UniXNU core, submodule, and OS profile patches..."
if [ -s "$REPO_DIR/external/patches/unixnu-core.patch" ]; then
  git -C "$WS_DIR/UniXNU" apply --check "$REPO_DIR/external/patches/unixnu-core.patch"
  git -C "$WS_DIR/UniXNU" apply "$REPO_DIR/external/patches/unixnu-core.patch"
fi

declare -A SUBMODULE_PATCHES=(
  ["drivers/ArmCpu"]="unixnu-ArmCpu.patch"
  ["drivers/DarwinBoot"]="unixnu-DarwinBoot.patch"
  ["drivers/GopFramebuffer"]="unixnu-GopFramebuffer.patch"
  ["kits/XnuPrelink"]="unixnu-XnuPrelink.patch"
)
for sub in "${!SUBMODULE_PATCHES[@]}"; do
  pfile="$REPO_DIR/external/patches/${SUBMODULE_PATCHES[$sub]}"
  if [ -s "$pfile" ]; then
    git -C "$WS_DIR/UniXNU/$sub" apply --check "$pfile"
    git -C "$WS_DIR/UniXNU/$sub" apply "$pfile"
  fi
done

rm -rf "$WS_DIR/UniXNU/profiles/os/ios-16.7.16-20H392-unixnu"
cp -a "$REPO_DIR/external/os-profiles/ios-16.7.16-20H392-unixnu" \
      "$WS_DIR/UniXNU/profiles/os/ios-16.7.16-20H392-unixnu"

echo "[3/5] Installing UniXNU-sdm845-common..."
rm -rf "$WS_DIR/UniXNU-sdm845-common"
cp -a "$REPO_DIR/external/UniXNU-sdm845-common" "$WS_DIR/UniXNU-sdm845-common"

echo "[4/5] Preparing Mu-Silicium (uefi-perseus)..."
if [ ! -d "$WS_DIR/uefi-perseus/.git" ]; then
  git clone https://github.com/Project-Silicium/Mu-Silicium.git "$WS_DIR/uefi-perseus"
fi
git -C "$WS_DIR/uefi-perseus" fetch origin "$UEFI_COMMIT"
git -C "$WS_DIR/uefi-perseus" checkout -f "$UEFI_COMMIT"
if [ -s "$REPO_DIR/external/patches/uefi-perseus.patch" ]; then
  git -C "$WS_DIR/uefi-perseus" apply --check "$REPO_DIR/external/patches/uefi-perseus.patch"
  git -C "$WS_DIR/uefi-perseus" apply "$REPO_DIR/external/patches/uefi-perseus.patch"
fi
mkdir -p "$WS_DIR/uefi-perseus/Platforms/Xiaomi" "$WS_DIR/uefi-perseus/Resources/Configs"
rm -rf "$WS_DIR/uefi-perseus/Platforms/Xiaomi/perseusPkg"
cp -a "$REPO_DIR/external/uefi-perseus/Platforms/Xiaomi/perseusPkg" \
      "$WS_DIR/uefi-perseus/Platforms/Xiaomi/perseusPkg"
cp -a "$REPO_DIR/external/uefi-perseus/Resources/Configs/perseus.toml" \
      "$WS_DIR/uefi-perseus/Resources/Configs/perseus.toml"

echo "[5/5] Done!"
echo "Next steps:"
echo "  1) Place owner-extracted Qualcomm A630 firmware in: $REPO_DIR/firmware/adreno/"
echo "  2) Place owner-extracted stock DTB at: $REPO_DIR/firmware/boot_dtb_1.dtb"
echo "  3) Follow docs/BUILD_FROM_ZERO.md to fetch 20H392 IPSW and build."
