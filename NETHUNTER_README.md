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
   are renamed `rtw8188eu_*` in the rtl8188eus submodule; `nethunter/Kconfig`
   `select CAN_SLCAN && m` (invalid in 4.14 Kconfig) becomes
   `select CAN_SLCAN` in the nethunter submodule. **Those two submodule
   changes live in their own repos and must be forked/committed there** (or
   the drivers vendored in-tree) before this tree builds from a fresh clone.
   Until then, apply them after `git submodule update --init`:
   `patches/rtl8188eus-submodule.patch` inside
   `drivers/net/wireless/realtek/rtl8188eus/` and
   `patches/nethunter-submodule.patch` inside `nethunter/`
   (e.g. `git -C <submodule> apply $PWD/patches/<patch>` from the tree root).
3. **No Docker, ROM-aligned memory config** — `CONFIG_DOCKER*`, `MEMCG`,
   `CGROUP_NET_PRIO/CLASSID` off; `PSI_DEFAULT_DISABLED` and
   `ANDROID_SIMPLE_LMK` on, matching crDroid `surya_defconfig`.
   Docker containers will not work; NetHunter chroot/USB/HID/wireless do.
4. Small build fixes (smack `isp`→`shp`, qcacld `A_ERROR`→
   `QDF_STATUS_E_FAILURE` for newer clang).

Kernel version: `4.14.357-Nethunter` (same sublevel as crDroid 12.11's
`4.14.357-[死神]`, so no rollback warning).

## Build

```sh
git submodule update --init drivers/net/wireless/realtek/rtl8188eus \
  drivers/net/wireless/realtek/rtl88x2bu drivers/net/wireless/realtek/rtl8812au \
  drivers/net/wireless/mediatek/mt76 nethunter docker
make O=out ARCH=arm64 nethunter_surya_defconfig
make -j$(nproc) O=out ARCH=arm64 CC=clang LD=ld.lld AS=llvm-as AR=llvm-ar \
  NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip \
  CROSS_COMPILE=aarch64-linux-gnu- CROSS_COMPILE_COMPAT=arm-linux-gnueabi- \
  LLVM=1 LLVM_IAS=1 Image.gz dtb.img dtbo.img
# package: copy Image.gz dtb.img dtbo.img into AnyKernel3/ and zip it
```

Do **not** use the in-tree `build.sh` for a NetHunter build: it builds
`surya_defconfig` and deletes the in-tree `AnyKernel3/`.
Toolchain: AOSP clang 17 (r498229) is the pinned/expected compiler;
the 2026-12-31 release zip was built with system clang/LLD 23.1.8 and the
fixes in (4). Host tools needed: bc, cpio (or equivalents).

CI: `.github/workflows/build.yml` builds the flashable zip on GitHub
Actions — run it manually from the Actions tab (zip is uploaded as a
workflow artifact), or push a `v*` tag to attach the zip to that tag's
release. It checks out submodules, applies the two `patches/`, builds
with clang/LLD 23, and fails if KSU/RTL8188EU/SLCAN/Simple LMK are not
`=y` or any `=m` module symbols appear.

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
