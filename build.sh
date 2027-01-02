#!/bin/bash
# Safe local build for the surya NetHunter kernel.
#
# Mirrors .github/workflows/build.yml: nethunter_surya_defconfig,
# clang/LLD 23.1.8, in-tree AnyKernel3 packaging. This script never
# clones, checks out, deletes or overwrites tracked files (in
# particular it never regenerates or overwrites the defconfig and
# never removes AnyKernel3/); the only tracked files it writes are
# the packaged boot images AnyKernel3/{Image.gz,dtb.img,dtbo.img},
# exactly like CI. Run with: bash build.sh
set -euo pipefail

cd "$(dirname "$0")"

if [ "$#" -ne 0 ]; then
	echo "error: build.sh takes no arguments (got: $*)" >&2
	echo "Defconfig regeneration and cleaning are intentionally not" >&2
	echo "supported here; see NETHUNTER_README.md / CI workflow." >&2
	exit 1
fi

DEFCONFIG="nethunter_surya_defconfig"
# Pinned toolchain: clang/LLD 23.1.8 (apt.llvm.org), matching CI and
# the boot-tested build. Other versions are refused unless explicitly
# overridden, because this 4.14 tree carries clang-23 build fixes.
CLANG="${CLANG:-clang-23}"
LLD="${LLD:-ld.lld-23}"
command -v "$CLANG" >/dev/null || CLANG=clang
command -v "$LLD" >/dev/null || LLD=ld.lld
for tool in "$CLANG" "$LLD" make zip; do
	command -v "$tool" >/dev/null || {
		echo "error: $tool not found in PATH" >&2
		exit 1
	}
done
if ! "$CLANG" --version | head -1 | grep -q "clang version 23\.1\.8"; then
	if [ "${ALLOW_TOOLCHAIN_MISMATCH:-0}" != "1" ]; then
		echo "error: expected clang 23.1.8, got: $("$CLANG" --version | head -1)" >&2
		echo "Install clang-23/lld-23 from apt.llvm.org, or set" >&2
		echo "ALLOW_TOOLCHAIN_MISMATCH=1 to build anyway (untested)." >&2
		exit 1
	fi
	echo "warning: building with untested toolchain: $("$CLANG" --version | head -1)" >&2
fi
LLVM_BIN="$(dirname "$(command -v "$CLANG")")"
export PATH="$LLVM_BIN:$PATH"

# The three driver submodules are sourced unconditionally by Kconfig
# (4.14 Kconfig has no optional source), so fail early with the fix
# instead of a cryptic Kconfig parse error. The kali-nethunter-kernel-
# builder submodule is not needed.
for k in drivers/net/wireless/realtek/rtl8812au/Kconfig \
	 drivers/net/wireless/realtek/rtl88x2bu/Kconfig \
	 drivers/net/wireless/mediatek/mt76/Kconfig; do
	[ -f "$k" ] || {
		echo "error: missing submodule file $k" >&2
		echo "Run: git submodule update --init --depth=1 \\" >&2
		echo "  drivers/net/wireless/realtek/rtl8812au \\" >&2
		echo "  drivers/net/wireless/realtek/rtl88x2bu \\" >&2
		echo "  drivers/net/wireless/mediatek/mt76" >&2
		exit 1
	}
done
[ -f "AnyKernel3/anykernel.sh" ] || {
	echo "error: in-tree AnyKernel3/ not found; refusing to clone one" >&2
	exit 1
}

export KBUILD_BUILD_TIMESTAMP="${KBUILD_BUILD_TIMESTAMP:-$(git log -1 --format=%cI 2>/dev/null || date -u +%Y-%m-%dT%H:%M:%SZ)}"
export KBUILD_BUILD_USER="${KBUILD_BUILD_USER:-surya-nethunter}"
export KBUILD_BUILD_HOST="${KBUILD_BUILD_HOST:-local}"

make O=out ARCH=arm64 "$DEFCONFIG"

# Same config invariants CI verifies.
fail=0
for sym in CONFIG_KSU CONFIG_KSU_SUSFS CONFIG_KSU_MANUAL_HOOK \
	   CONFIG_THREAD_INFO_IN_TASK CONFIG_RTL8188EU CONFIG_CAN_SLCAN \
	   CONFIG_CAN_EMS_USB CONFIG_CAN_KVASER_USB \
	   CONFIG_ANDROID_SIMPLE_LMK CONFIG_QCA_CLD_WLAN CONFIG_LTO_NONE; do
	grep -qx "$sym=y" out/.config || { echo "error: $sym is not =y" >&2; fail=1; }
done
for sym in CONFIG_MEMCG CONFIG_DEBUG_FS; do
	grep -qx "$sym=y" out/.config && { echo "error: $sym must be unset" >&2; fail=1; }
done
grep -qx 'CONFIG_LOCALVERSION="-Nethunter"' out/.config || {
	echo "error: CONFIG_LOCALVERSION is not \"-Nethunter\"" >&2; fail=1; }
grep -qx 'CONFIG_QCA_CLD_WLAN_PROFILE="default"' out/.config || {
	echo "error: CONFIG_QCA_CLD_WLAN_PROFILE is not \"default\"" >&2; fail=1; }
grep -qx 'CONFIG_FEATURE_MONITOR_MODE_SUPPORT := y' \
	drivers/staging/qcacld-3.0/configs/default_defconfig || {
	echo "error: FEATURE_MONITOR_MODE_SUPPORT is not y" >&2; fail=1; }
if grep -q '=m$' out/.config; then
	echo "error: module symbols present, expected zero =m" >&2
	grep '=m$' out/.config >&2
	fail=1
fi
[ "$fail" -eq 0 ] || exit 1

marker="$(mktemp)"
trap 'rm -f "$marker"' EXIT
make -j"$(nproc)" O=out ARCH=arm64 \
	CC="$CLANG" LD="$LLD" AS=llvm-as AR=llvm-ar NM=llvm-nm \
	OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip \
	CROSS_COMPILE=aarch64-linux-gnu- \
	CROSS_COMPILE_COMPAT=arm-linux-gnueabi- \
	LLVM=1 LLVM_IAS=1 \
	Image.gz dtb.img dtbo.img

for img in Image.gz dtb.img dtbo.img; do
	src="out/arch/arm64/boot/$img"
	[ -s "$src" ] || { echo "error: $src missing or empty" >&2; exit 1; }
	[ "$src" -nt "$marker" ] || {
		echo "error: $src is not newer than build start (stale?)" >&2
		exit 1
	}
	cp "$src" "AnyKernel3/$img"
	cmp "$src" "AnyKernel3/$img"
done

short_sha="$(git rev-parse --short=8 HEAD 2>/dev/null || echo unknown)"
ZIP="surya_nethunter_$(date -u +%Y%m%d)-${short_sha}-ksunext-builtin.zip"
[ ! -e "$ZIP" ] || { echo "error: $ZIP already exists; not overwriting" >&2; exit 1; }
(cd AnyKernel3 && zip -r9 "../$ZIP" . -x '*.git*')
unzip -t "$ZIP" >/dev/null
echo "Zip: $ZIP"
sha256sum "$ZIP"
