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

# Refuse a dirty tree: the zip name carries HEAD's SHA, so
# uncommitted changes would ship under a commit that does not
# contain them. AnyKernel3 boot images and out/ are gitignored
# build outputs and do not count. ALLOW_DIRTY=1 overrides for
# local test builds (the zip name then lies; do not release it).
if [ "${ALLOW_DIRTY:-0}" != "1" ]; then
	command -v git >/dev/null || {
		echo "error: git not found (needed for dirty-tree check)" >&2
		exit 1
	}
	dirty="$(git status --porcelain --untracked-files=normal)"
	if [ -n "$dirty" ]; then
		echo "error: dirty working tree; commit/stash or ALLOW_DIRTY=1:" >&2
		echo "$dirty" >&2
		exit 1
	fi
fi

DEFCONFIG="nethunter_surya_defconfig"
# Pinned toolchain: clang/LLD 23.1.8 (apt.llvm.org), matching CI and
# the boot-tested build. Other versions are refused unless explicitly
# overridden, because this 4.14 tree carries clang-23 build fixes.
# No silent fallback to unversioned clang/ld.lld: that could pick a
# different major version than the pin. Point-release bump procedure:
# update the 23.1.8 pin here, in .github/workflows/build.yml and in
# NETHUNTER_README.md together, then boot-test before tagging.
CLANG="${CLANG:-clang-23}"
LLD="${LLD:-ld.lld-23}"
for tool in "$CLANG" "$LLD" make zip unzip sha256sum cmp \
	    aarch64-linux-gnu-gcc arm-linux-gnueabi-gcc; do
	command -v "$tool" >/dev/null || {
		echo "error: $tool not found in PATH" >&2
		exit 1
	}
done
toolchain_ok=1
"$CLANG" --version | head -1 | grep -q "clang version 23\.1\.8" || toolchain_ok=0
"$LLD" --version | head -1 | grep -q "LLD 23\.1\.8" || toolchain_ok=0
if [ "$toolchain_ok" -ne 1 ]; then
	if [ "${ALLOW_TOOLCHAIN_MISMATCH:-0}" != "1" ]; then
		echo "error: expected clang/LLD 23.1.8, got:" >&2
		echo "  $("$CLANG" --version | head -1)" >&2
		echo "  $("$LLD" --version | head -1)" >&2
		echo "Install clang-23/lld-23 from apt.llvm.org, or set" >&2
		echo "ALLOW_TOOLCHAIN_MISMATCH=1 to build anyway (untested)." >&2
		exit 1
	fi
	echo "warning: building with untested toolchain:" >&2
	echo "  $("$CLANG" --version | head -1)" >&2
	echo "  $("$LLD" --version | head -1)" >&2
fi
LLVM_BIN="$(dirname "$(command -v "$CLANG")")"
# Pin the LLVM binutils to clang's directory (prefer -23 suffixed
# names) instead of whatever PATH resolves first.
llvm_tool() {
	if [ -x "$LLVM_BIN/$1-23" ]; then echo "$LLVM_BIN/$1-23";
	elif [ -x "$LLVM_BIN/$1" ]; then echo "$LLVM_BIN/$1";
	elif command -v "$1-23" >/dev/null; then command -v "$1-23";
	else echo "error: $1-23 not found" >&2; exit 1; fi
}
LLVM_AS="$(llvm_tool llvm-as)"
LLVM_AR="$(llvm_tool llvm-ar)"
LLVM_NM="$(llvm_tool llvm-nm)"
LLVM_OBJCOPY="$(llvm_tool llvm-objcopy)"
LLVM_OBJDUMP="$(llvm_tool llvm-objdump)"
LLVM_STRIP="$(llvm_tool llvm-strip)"
# Every LLVM binutil must be the pinned 23.1.8 too, not just
# clang/LLD: a stray llvm-objcopy from another major version
# in clang's directory or PATH would silently change the
# packaged images. --version prints "LLVM version 23.1.8"
# (possibly distro-prefixed).
for tool in "$LLVM_AS" "$LLVM_AR" "$LLVM_NM" "$LLVM_OBJCOPY" \
	    "$LLVM_OBJDUMP" "$LLVM_STRIP"; do
	"$tool" --version | head -2 | grep -q "LLVM version 23\.1\.8" || {
		if [ "${ALLOW_TOOLCHAIN_MISMATCH:-0}" != "1" ]; then
			echo "error: $tool is not LLVM 23.1.8:" >&2
			"$tool" --version | head -2 >&2
			exit 1
		fi
		echo "warning: $tool is not LLVM 23.1.8 (untested)" >&2
	}
done
export PATH="$LLVM_BIN:$PATH"

# Fail before the long build if the output zip already exists
# (its name is date+HEAD based, known up front).
short_sha="$(git rev-parse --short=8 HEAD 2>/dev/null || echo unknown)"
ZIP="surya_nethunter_$(date -u +%Y%m%d)-${short_sha}-ksunext-builtin.zip"
[ ! -e "$ZIP" ] || { echo "error: $ZIP already exists; not overwriting" >&2; exit 1; }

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
# Submodules must be at the exact SHAs recorded in HEAD's
# gitlinks and clean inside: a drifted submodule changes the
# built drivers while the zip still claims HEAD's SHA.
for sub in drivers/net/wireless/realtek/rtl8812au \
	   drivers/net/wireless/realtek/rtl88x2bu \
	   drivers/net/wireless/mediatek/mt76; do
	recorded="$(git ls-tree HEAD "$sub" | awk '{print $3}')"
	actual="$(git -C "$sub" rev-parse HEAD 2>/dev/null || echo none)"
	if [ -z "$recorded" ] || [ "$actual" != "$recorded" ]; then
		echo "error: submodule $sub at $actual, recorded $recorded" >&2
		echo "Run: git submodule update --init --depth=1 $sub" >&2
		exit 1
	fi
	if [ -n "$(git -C "$sub" status --porcelain)" ]; then
		echo "error: submodule $sub is dirty" >&2
		exit 1
	fi
	echo "submodule $sub @ $actual"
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
grep -qx '# CONFIG_LOCALVERSION_AUTO is not set' out/.config || {
	echo "error: CONFIG_LOCALVERSION_AUTO must be unset" >&2; fail=1; }
grep -qx 'VERSION = 4' Makefile && grep -qx 'PATCHLEVEL = 14' Makefile \
	&& grep -qx 'SUBLEVEL = 357' Makefile || {
	echo "error: kernel version is not 4.14.357" >&2; fail=1; }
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

make -j"$(nproc)" O=out ARCH=arm64 \
	CC="$CLANG" LD="$LLD" AS="$LLVM_AS" AR="$LLVM_AR" NM="$LLVM_NM" \
	OBJCOPY="$LLVM_OBJCOPY" OBJDUMP="$LLVM_OBJDUMP" \
	STRIP="$LLVM_STRIP" \
	CROSS_COMPILE=aarch64-linux-gnu- \
	CROSS_COMPILE_COMPAT=arm-linux-gnueabi- \
	LLVM=1 LLVM_IAS=1 \
	Image.gz dtb.img dtbo.img

# Freshness by content hash, not mtime: make is the authority on
# whether outputs are up to date (a no-op rebuild leaves valid
# images older than any marker), so record each output's sha256
# and verify the packaged zip entries hash identically. That
# proves the zip carries exactly this build's outputs -- never
# the tracked AnyKernel3 placeholder images.
declare -A img_sha
for img in Image.gz dtb.img dtbo.img; do
	src="out/arch/arm64/boot/$img"
	[ -s "$src" ] || { echo "error: $src missing or empty" >&2; exit 1; }
	img_sha[$img]="$(sha256sum "$src" | cut -d' ' -f1)"
	cp "$src" "AnyKernel3/$img"
	cmp "$src" "AnyKernel3/$img"
	echo "$img sha256 ${img_sha[$img]}"
done

# Package an explicit allowlist only (tracked AnyKernel3 files
# plus the three fresh boot images): zipping the whole
# directory would sweep in stray local files (old images,
# editor backups, .git) under a release name.
ZIP_FILES=(
	Image.gz dtb.img dtbo.img
	anykernel.sh banner LICENSE
	META-INF/com/google/android/update-binary
	META-INF/com/google/android/updater-script
	tools/ak3-core.sh tools/busybox tools/fec tools/httools_static
	tools/lptools_static tools/magiskboot tools/magiskpolicy
	tools/snapshotupdater_static
)
for f in "${ZIP_FILES[@]}"; do
	[ -f "AnyKernel3/$f" ] || {
		echo "error: AnyKernel3/$f missing; refusing to package" >&2
		exit 1
	}
done
(cd AnyKernel3 && zip -9 "../$ZIP" "${ZIP_FILES[@]}")
unzip -t "$ZIP" >/dev/null
# The zip must contain exactly the allowlist, nothing else.
zip_entries="$(unzip -Z1 "$ZIP" | sort)"
want_entries="$(printf '%s\n' "${ZIP_FILES[@]}" | sort)"
if [ "$zip_entries" != "$want_entries" ]; then
	echo "error: zip entries differ from allowlist:" >&2
	diff <(echo "$want_entries") <(echo "$zip_entries") >&2 || true
	exit 1
fi
for img in Image.gz dtb.img dtbo.img; do
	zip_sha="$(unzip -p "$ZIP" "$img" | sha256sum | cut -d' ' -f1)"
	[ "$zip_sha" = "${img_sha[$img]}" ] || {
		echo "error: $img in zip hashes $zip_sha, expected ${img_sha[$img]}" >&2
		exit 1
	}
done
echo "Zip: $ZIP"
sha256sum "$ZIP"
