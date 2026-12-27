#!/bin/bash
# The Mi 9T (davinci) from a clone to a running home screen: Documentation/davinci.md.
#
#   scripts/davinci.sh check         what is missing (changes nothing)
#   scripts/davinci.sh unpack IPSW   Apple's files of your own IPSW into $IOS
#   scripts/davinci.sh build         kernel, loader, libraries, small image
#   scripts/davinci.sh system        the system image, and the command that writes it to the phone
#   scripts/davinci.sh run [ARGS]    boot it from the phone's RAM; ARGS are more boot arguments
#
# Everything is found beside the checkout or on PATH; each can be set: IOS, XNU_SRC, THEOS, DARWIN_SDK, LDID,
# BOARD_FROM (the board's package), RUN_SECS (900), ANDROID_SERIAL (which phone, when several are plugged in).
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
export IOS=${IOS:-$(cd .. && pwd)/ios27}
export HAKIOS_BOARD=davinci BENCH_BOARD=davinci
export TOOLCHAIN=${TOOLCHAIN:-llvm}
export XNU_CLANG_DIR=${XNU_CLANG_DIR:-$(dirname "$(command -v clang || echo /usr/bin/clang)")}
BOARD_FROM=${BOARD_FROM:-https://github.com/Pistachio-Project/hakios-davinci}
DTS=arch/arm64/boot/dts/davinci
FW=firmware/davinci

die() { echo "davinci.sh: $*" >&2; exit 1; }
board() { [ -f $DTS/board.dts ] || tools/device.py add davinci --from "$BOARD_FROM"; }

check() {
	local bad=0 t
	miss() { echo "MISSING $*"; bad=1; }
	for t in clang ld.lld python3 git cc make adb fastboot unzip 7z ipsw bison flex; do
		command -v $t > /dev/null || miss "$t (install it)"
	done
	command -v "${LDID:-ldid}" > /dev/null || [ -x "${THEOS:-$HOME/theos}/toolchain/linux/iphone/bin/ldid" ] || miss "ldid (or LDID=FILE)"
	[ -d "${DARWIN_SDK:-${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk}" ] || miss "iPhoneOS16.5.sdk (github.com/theos/sdks; DARWIN_SDK=DIR)"
	[ -f $DTS/board.dts ] || echo "note: build fetches the board package from $BOARD_FROM"
	[ -f "$IOS/BuildManifest.plist" ] || miss "Apple's files in $IOS (scripts/davinci.sh unpack IPSW)"
	[ -d $FW/fw ] || miss "$FW/fw: your own phone's firmware (Documentation/davinci.md)"
	[ -f $FW/uefi/SILICIUM_UEFI.fd ] || miss "$FW/uefi: the UEFI build (Documentation/davinci.md)"
	[ -f $FW/darwin.json ] || miss "$FW/darwin.json: your phone's darwin partition (Documentation/davinci.md)"
	[ $bad = 0 ] && echo "nothing missing"
	return $bad
}

# Apple's shared cache without pointer authentication, once per IPSW
strip_cache() {
	[ -f "$IOS/dyld-strip/.done" ] && return
	[ -d "$IOS/dyld" ] || die "no $IOS/dyld: scripts/davinci.sh unpack IPSW"
	cc -O2 -o arch/arm64/tools/pacstrip arch/arm64/tools/pacstrip.c -lcrypto
	rm -rf "$IOS/dyld-strip" && mkdir -p "$IOS/dyld-strip"
	local f c=()
	for f in "$IOS"/dyld/dyld_shared_cache_arm64e{,.[0-9]*}; do
		case $f in *.symbols | *.atlas | *.map) ;; *) [ -f "$f" ] && c+=("$f") ;; esac
	done
	arch/arm64/tools/pacstrip cache "$IOS/dyld-strip" "${c[@]}"
	# corecrypto's self test: the stored and the computed HMAC of iOS 27.2 (24B119) after this pacstrip
	python3 darwin/tools/fips26.py "$IOS/dyld-strip" \
		AE2C707EB9149A03BA76C9B332CA5C2FBF758191271C221E28EACA40D8065C18 \
		F0BBB5196E13FC74FEF80014965B915B0882AD557535BCAA07E34BA4959771D1
	touch "$IOS/dyld-strip/.done"
}

build() {
	[ -d $FW/fw ] || die "no $FW/fw: the image would have no GPU (Documentation/davinci.md)"
	board
	KERNEL_DEFCONFIG=$PWD/$DTS/kernel_defconfig KCONFIG_FRAGMENTS=$PWD/$DTS/kernel.config kernel/build.sh
	arch/arm64/boot/build.sh   # (makes loader-davinci.efi with the board's loader.cflags; bench takes it)
	strip_cache
	darwin/userland/inj26.sh
	HAKIOS_METAL_CHIP=618 HAKIOS_METAL_TARGET=out/ios/libhakios-metal.a DARWIN_LLD=1 bash darwin/userland/metal.sh
	BOARD=davinci EDRSERVER=1 bash darwin/userland/root26-darwin.sh
	echo "built. Then: scripts/davinci.sh system (once), scripts/davinci.sh run"
}

system() {
	[ -d "$IOS/jobs26" ] || die "scripts/davinci.sh build first"
	LAUNCHDAEMONS="$IOS/jobs26" WORK="$IOS/image-tree-full" python3 darwin/tools/mkimage26.py --metal "$IOS/system27-full.apfs"
	echo
	echo "Nothing was written to the phone. To write it into the darwin partition (phone in Android, adb root; 'plan' for 'write' only checks):"
	echo "  DARWIN_WRITE=yes python3 darwin/tools/darwin-write.py write $IOS/system27-full.apfs 0"
}

run() {
	[ -f "$IOS/flashboot.apfs" ] || die "scripts/davinci.sh build first"
	./bench enter
	./bench ramdisk "$IOS/flashboot.apfs"
	BENCH_CMDLINE="wifi=1 bl_level=400 bl_auto=0 $*" BENCH_SECS=${RUN_SECS:-900} ./bench run
}

case ${1:-} in
check) check ;;
unpack) [ $# = 2 ] || die "unpack IPSW"; darwin/tools/unpack.sh "$2" "$IOS" ;;
build) build ;;
system) system ;;
run) shift; run "$@" ;;
*) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
