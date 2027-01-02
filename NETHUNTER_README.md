# NetHunter kernel for POCO X3 / X3 NFC (surya/karna) — crDroid 12.11

Fork of [akabul0us/android_kernel_xiaomi_surya_nethunter](https://github.com/akabul0us/android_kernel_xiaomi_surya_nethunter)
(default branch `rebase-2-electric-boogaloo` @ `a8d904ef`, which already merges
crDroid `16.0` @ `95cfd2e0`), with these changes on top:

1. **KernelSU-Next restored** — the exact v3.0.1 driver crDroid 12.11 ships
   (`drivers/kernelsu/`, version 33044), `CONFIG_KSU=y`, `CONFIG_KSU_SUSFS=y`.
   The upstream NetHunter fork removes KernelSU; this fork keeps it.
2. **RTL8188EU, SLCAN and CAN EMS USB built in** (`=y`, were `=m`) — no
   modules `.tar.gz`, no `insmod`. The rtl8188eus symbols
   `rtw_sec_write_cam`/`rtw_regd_init` collide with rtw88 when built in and
   are renamed `rtw8188eu_*`; `nethunter/Kconfig`
   `select CAN_SLCAN && m` (invalid in 4.14 Kconfig) becomes
   `select CAN_SLCAN`. Both trees are **vendored in-tree** with those fixes
   applied, so a fresh clone builds with no patches:
   `drivers/net/wireless/realtek/rtl8188eus/` from
   [akabul0us/rtl8188eus](https://github.com/akabul0us/rtl8188eus) @ `5ad53d08`
   (upstream: aircrack-ng/rtl8188eus; `ReleaseNotes.pdf` omitted, and four
   files' Big5-encoded comments transcoded to UTF-8) and `nethunter/` from
   [cyberknight777/android_kernel_nethunter](https://github.com/cyberknight777/android_kernel_nethunter)
   @ `964eca25`.
3. **No Docker, ROM-aligned memory config** — there is no `CONFIG_DOCKER*`
   in this tree's Kconfig at all (the dead defconfig lines were removed);
   `MEMCG`, `CGROUP_NET_PRIO` and `DEBUG_FS` off, `PSI_DEFAULT_DISABLED`
   and `ANDROID_SIMPLE_LMK` on, matching crDroid `surya_defconfig`.
   Note `CGROUP_NET_CLASSID` is **on** in the final config despite the
   defconfig's "not set" line: `NET_CLS_CGROUP=y` selects it
   (`net/sched/Kconfig`). Docker containers will not work; NetHunter
   chroot/USB/HID/wireless do.
4. Small build fixes (smack `isp`→`shp`, qcacld `A_ERROR`→
   `QDF_STATUS_E_FAILURE` for newer clang).

Kernel version: `4.14.357-Nethunter` (same sublevel as crDroid 12.11's
`4.14.357-[死神]`, so no rollback warning).

## Internal WiFi monitor/injection status: NOT READY

This branch also carries work-in-progress QCACLD changes for
management-frame injection on the internal WiFi (hidden STA helper
vdev + monitor self-peer). **Injection is NOT READY**: it is not
runtime-validated, the current HEAD is not build-validated, and
known blockers remain open (ledger IDs C2 DMA quiescence unprovable,
H9 duplicate/late firmware completion, H13 helper create rollback
quarantine, M11 HTC async flush/cancel -- see
`Documentation/networking/qcacld-mgmt-tx-issue-ledger.md`). Do not
flash this branch expecting working injection, and do not treat a
successful build as validation. Monitor-mode RX and the rest of the
NetHunter feature set are unaffected by this status.

## USB WiFi adapter (RTL8188EUS, e.g. TP-Link TL-WN722N v2/v3)

`CONFIG_RTL8188EU=y` is **built in**, not a module: there is no
`8188eu.ko` to `insmod`, `lsmod` is empty (this kernel has zero
`=m` symbols), and an app that detects drivers by looking for a
module file or `lsmod` entry will wrongly report "No driver in
Android". The driver registers at boot (`module_init` ->
`usb_register`, driver name `8188eu`) and claims USB ID
`2357:010c` (TL-WN722N v2/v3/v4) directly; that ID is already
the WLAN personality, so no CD-ROM mode switch is needed for it.
Firmware is embedded in the driver (header arrays), not loaded
from a file; optional PHY parameter files under `/lib/firmware/`
fall back to embedded tables when absent. On plug-in it should
create a `wlan<N>` interface (usually `wlan1`).

Exact device checks (root shell) to tell an app false-negative
from a real probe/enumeration failure:

```sh
uname -r
zcat /proc/config.gz | grep -E 'CONFIG_RTL8188EU|CONFIG_USB_DWC3_DUAL_ROLE'
ls -l /sys/bus/usb/drivers/8188eu/
for d in /sys/bus/usb/devices/*/; do
  echo "$d $(cat $d/idVendor 2>/dev/null):$(cat $d/idProduct 2>/dev/null)"
done
dmesg | grep -iE '8188eu|rtw|2357|new high-speed|new full-speed'
ip link; iw dev
ls -l /sys/class/net/*/device/driver
```

- `wlan1` present (and/or the `8188eu` driver dir lists the
  device): the driver works; the app message is a detection
  false-negative for a built-in driver. Use it directly, e.g.
  `ip link set wlan1 down; iw dev wlan1 set type monitor;
  ip link set wlan1 up`.
- `2357:010c` enumerates but no `wlan<N>` and no driver symlink:
  real probe failure -- capture the `dmesg` lines above.
- Nothing enumerates at all: OTG/host problem, not the driver.
  Use a known-good OTG adapter, try a powered hub (the phone
  must supply VBUS; DWC3 is dual-role), and check `dmesg` for
  any USB attach event. A different ID with a mass-storage
  interface class (`bInterfaceClass=08` in
  `/sys/bus/usb/devices/*:*/bInterfaceClass`) is a CD-ROM
  personality needing a mode switch; `2357:010c` is not.

## Build

```sh
git submodule update --init --depth=1 drivers/net/wireless/realtek/rtl88x2bu \
  drivers/net/wireless/realtek/rtl8812au drivers/net/wireless/mediatek/mt76
# (only these three driver submodules are needed; the
# kali-nethunter-kernel-builder submodule is not used by this build.
# They are sourced unconditionally by Kconfig, so skipping them
# breaks defconfig parsing.)
make O=out ARCH=arm64 nethunter_surya_defconfig
export PATH="/usr/lib/llvm-23/bin:$PATH"
make -j$(nproc) O=out ARCH=arm64 CC=clang-23 LD=ld.lld-23 AS=llvm-as-23 \
  AR=llvm-ar-23 NM=llvm-nm-23 OBJCOPY=llvm-objcopy-23 \
  OBJDUMP=llvm-objdump-23 STRIP=llvm-strip-23 \
  CROSS_COMPILE=aarch64-linux-gnu- CROSS_COMPILE_COMPAT=arm-linux-gnueabi- \
  LLVM=1 LLVM_IAS=1 Image.gz dtb.img dtbo.img
# package: copy Image.gz dtb.img dtbo.img into AnyKernel3/ and zip it
```

Or simply `bash build.sh`, which mirrors CI (same defconfig, config
checks and in-tree AnyKernel3 packaging; it never clones, deletes or
overwrites the defconfig).
Toolchain: clang/LLD **23.1.8** (apt.llvm.org) is the pinned/expected
compiler, matching CI and the 2026-12-31 boot-tested zip, with the
fixes in (4). `build.sh` refuses any other clang/LLD point release
(no unversioned fallback) unless `ALLOW_TOOLCHAIN_MISMATCH=1`.
Host tools needed: bc, bison, flex, cpio, libelf-dev, libssl-dev,
gcc-aarch64-linux-gnu, gcc-arm-linux-gnueabi, zip, unzip.
Toolchain point-release procedure: when apt.llvm.org moves clang-23
to a new point release, update the 23.1.8 pin in `build.sh`,
`.github/workflows/build.yml` and this README together, rebuild,
and boot-test before tagging a release -- do not just relax the
assertion.

CI: `.github/workflows/build.yml` builds the flashable zip on GitHub
Actions — run it manually from the Actions tab (zip is uploaded as a
workflow artifact), or push a `v*` tag to attach the zip to that tag's
release. It fetches only the three driver submodules, builds with
clang/LLD 23.1.8 (version asserted), and fails unless the final
config has KSU, KSU_SUSFS, KSU_MANUAL_HOOK, THREAD_INFO_IN_TASK,
RTL8188EU, CAN_SLCAN, CAN_EMS_USB, CAN_KVASER_USB, Simple LMK,
QCA_CLD_WLAN (default profile, monitor-mode flag on) and LTO_NONE
`=y`, MEMCG and DEBUG_FS unset, `LOCALVERSION="-Nethunter"` on
4.14.357, and zero `=m` module symbols. Packaging asserts the boot
images are fresh from that run and checks the zip contents.

## Flash

Back up your current `boot.img` first (e.g. in SmartPack Kernel Manager or
recovery). Flash the zip with SmartPack Kernel Manager (per the original
developer's instructions, not TWRP). Device check: surya/karna only.
Tested target: crDroid 12.11 (Android 16). Not tested on crDroid 13/Android 17.

## Credits

- akabul0us — original surya NetHunter kernel fork and driver backports
- crDroid team / surya maintainers — base kernel (`16.0` branch)
- KernelSU-Next team — root driver
- Kali NetHunter, aircrack-ng (rtl8188eus), MediaTek mt76, Realtek rtw88

## License

Linux kernel: GPL-2.0 (see `COPYING`). KernelSU-Next driver: GPL-3.0
(see `drivers/kernelsu/LICENSE`). Vendor drivers retain their own licenses.
