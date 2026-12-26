#!/bin/bash
# Host tests: of the tools, and of kernel code that can run without a phone or a kernel build. Each of the latter includes the
# kernel's own source files (kernel/overlay), so it tests what the kernel compiles, built with the host's cc.
#
#   workbench/run.sh             all of them
#   workbench/run.sh NAME...     only the named tests (a test's name is its file's name without the extension)
#
# Compiled tests are built and run in the background, at most 6 at a time. Each test's output is kept together, and the
# outputs are printed in the order of this file. The last block names every failed test; the exit status is 1 if there is one.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
CC=${CC:-cc}
CLANG=${CLANG:-clang}
JOBS=6
WORK=$(mktemp -d)
OUT=$WORK/out
mkdir -p "$OUT"
trap 'rm -rf "$WORK"' EXIT

ONLY=()
for name in "$@"; do
	ONLY+=("${name%.*}")
done
FOUND=()
FAILED=()
PIDS=()
SECTIONS=0
PRINTED=0

# ---- the sections: each test's output is a section of its own, kept in $OUT until it is printed in turn ----------------

# selected NAME: whether the section NAME runs: setup always does, the others when no names are given or they are named
selected() {
	local name
	[ "$1" = setup ] && return 0
	[ "${#ONLY[@]}" -eq 0 ] && return 0
	for name in "${ONLY[@]}"; do
		if [ "$name" = "$1" ]; then
			FOUND+=("$name")
			return 0
		fi
	done
	return 1
}

# run_section N NAME HEADING COMMAND...: the section's output and status, into its files (the status last, so a finished one has both)
run_section() {
	local n=$1 name=$2 heading=$3 rc=0
	shift 3
	{
		if [ -n "$heading" ]; then
			echo "== $heading"
		fi
		"$@"
	} > "$OUT/$n.log" 2>&1 || rc=$?
	echo "$name" > "$OUT/$n.name"
	echo "$rc" > "$OUT/$n.rc.part"
	mv "$OUT/$n.rc.part" "$OUT/$n.rc"       # (whole at once: drain looks for the file while this runs)
}

# drain: prints the finished sections that come next in order, and notes the failed ones
drain() {
	local n name rc
	while [ "$PRINTED" -lt "$SECTIONS" ]; do
		n=$(printf %04d "$PRINTED")
		[ -e "$OUT/$n.rc" ] || break
		cat "$OUT/$n.log"
		read -r rc < "$OUT/$n.rc"
		read -r name < "$OUT/$n.name"
		if [ "$rc" -ne 0 ]; then
			FAILED+=("$name")
		fi
		PRINTED=$((PRINTED + 1))
	done
}

# serial NAME HEADING COMMAND...: a section run where it stands, its output printed at once
serial() {
	local name=$1 heading=$2 n
	shift 2
	selected "$name" || return 0
	n=$(printf %04d "$SECTIONS")
	SECTIONS=$((SECTIONS + 1))
	run_section "$n" "$name" "$heading" "$@"
	drain
}

# throttle: waits until fewer than JOBS background sections are running
throttle() {
	local alive p
	while :; do
		alive=0
		for p in ${PIDS[@]+"${PIDS[@]}"}; do
			if kill -0 "$p" 2> /dev/null; then
				alive=$((alive + 1))
			fi
		done
		[ "$alive" -lt "$JOBS" ] && return 0
		wait -n || true
	done
}

# parallel NAME HEADING COMMAND...: a section run in the background, at most JOBS at a time
parallel() {
	local name=$1 heading=$2 n
	shift 2
	selected "$name" || return 0
	n=$(printf %04d "$SECTIONS")
	SECTIONS=$((SECTIONS + 1))
	throttle
	run_section "$n" "$name" "$heading" "$@" &
	PIDS+=("$!")
	drain
}

# ---- what the tests are built from ------------------------------------------------------------------------------------

# compiled NAME ARGUMENTS...: a test compiled with the host's compiler (the arguments are its source and flags), and run
compiled() {
	local name=$1
	shift
	"$CC" -std=c11 -Wall -Wextra -Werror -O2 "$@" -o "$WORK/$name" && "$WORK/$name"
}

# run NAME ARGUMENTS...: compiled, in the background
run() {
	local name=$1
	shift
	parallel "$name" "$name" compiled "$name" "$@"
}

# py_test FILE: a Python test. Its last three lines when it passes, all of its output when it does not
py_test() {
	local out status=0
	out=$(python3 "$HERE/$1" 2>&1) || status=$?
	if [ "$status" -eq 0 ]; then
		printf '%s\n' "$out" | tail -3
	else
		printf '%s\n' "$out"
	fi
	return "$status"
}

# qmi_test: the QMI tests, without the lines the driver says once per run
qmi_test() {
	local out status=0
	out=$("$HERE/qmi/run.sh" 2>&1) || status=1
	printf '%s\n' "$out" | grep -v "said once" || true
	return "$status"
}

# scenarios RUNNER BINARY: each scenario the binary lists, one process each; a test that names none fails
scenarios() {
	local runner=$1 binary=$2 scenario list status=0
	list=$($runner "$binary") || status=1
	# a test that names no scenario runs none, and would pass for that
	if [ -z "$list" ]; then
		echo "FAIL: $(basename "$binary") lists no scenario"
		return 1
	fi
	for scenario in $list; do
		timeout 120 $runner "$binary" "$scenario" || status=1
	done
	return $status
}

# setup_tables: the tables the code under test is built with (the repository's own boards and the tests' phones in
# workbench/devices, which stand in for real ones -- device packages are not part of this repository), and the stub of
# the touch firmware that is not ours to publish
setup_tables() {
	local status=0
	"$HERE/../tools/boards.py" --devices "$HERE/devices" check || status=1
	"$HERE/../tools/gen_headers.py" --devices "$HERE/devices" --out "$BOARDS" hakios || status=1
	# (one touch driver includes a controller's firmware, which is not ours to publish: the stub the kernel's build has without it)
	(source "$HERE/../kernel/lib.sh" && focaltech_stub > "$BOARDS/focaltech_fw.h") || status=1
	return $status
}

# loader_section: the loader with the generated platforms, built and linked as arch/arm64/boot/build.sh does (clang and
# lld, where they are installed), then booted by a UEFI in QEMU
loader_section() {
	local status=0
	if ! command -v clang > /dev/null || ! command -v lld-link > /dev/null; then
		echo "== (no clang or lld-link: the loader is not built)"
		return 0
	fi
	echo "== loader (arch/arm64/boot/loader.c and its parts in arch/arm64/boot/src, with the generated platforms.h)"
	# (in a directory of its own, with the identity that has nothing of Apple's: identity.h is made from an IPSW,
	# and one made here must not decide whether this compiles)
	mkdir -p "$WORK/loader"
	cp -r "$HERE/../arch/arm64/boot/loader.c" "$HERE/../arch/arm64/boot/efi.h" "$HERE/../arch/arm64/boot/src" "$WORK/loader/"
	cp "$WORK/identity/identity.h" "$WORK/loader/"
	if clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector -fshort-wchar \
		-mgeneral-regs-only -O1 -Wall -Wextra -Werror -Wno-unused-parameter -I"$BOARDS" -c "$WORK/loader/loader.c" -o "$WORK/loader.obj" &&
	    lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /base:0xA1000000 /Brepro \
		"/out:$WORK/loader.efi" "$WORK/loader.obj"; then
		echo "loader.efi: $(stat -c %s "$WORK/loader.efi") bytes, ok"
		echo "== the loader booted by a UEFI in QEMU (workbench/loader_boot_test.sh)"
		"$HERE/loader_boot_test.sh" "$WORK/loader.efi" || status=1
	else
		status=1
	fi
	return $status
}

# driver_test NAME SOURCE: a driver's test on the host, under the sanitizers where there are, and on aarch64 under qemu-aarch64
# where that is there; one scenario a process
driver_test() {
	local test=$1 source=$2 status=0
	echo "== $test (host${SANITIZE[0]:+, sanitizers})"
	if "$CC" "${DRIVER_FLAGS[@]}" "${SANITIZE[@]}" "$source" -o "$WORK/$test"; then
		scenarios "" "$WORK/$test" || status=1
	else
		status=1
	fi
	if command -v aarch64-linux-gnu-gcc > /dev/null && command -v qemu-aarch64 > /dev/null; then
		echo "== $test (aarch64, qemu-aarch64)"
		if aarch64-linux-gnu-gcc -static "${DRIVER_FLAGS[@]}" "$source" -o "$WORK/$test.a64"; then
			scenarios qemu-aarch64 "$WORK/$test.a64" || status=1
		else
			status=1
		fi
	else
		echo "== (no aarch64-linux-gnu-gcc or qemu-aarch64: the aarch64 run is left out)"
	fi
	return $status
}

# host_test NAME SOURCE FLAGS...: a plain C test on the host, under the sanitizers where there are, with the maths library;
# one scenario a process
host_test() {
	local test=$1 source=$2 status=0
	shift 2
	echo "== $test (host${SANITIZE[0]:+, sanitizers})"
	if "$CC" -std=gnu11 -Wall -Wextra -Werror -O2 -pthread "${SANITIZE[@]}" "$source" "$@" -o "$WORK/$test" -lm; then
		scenarios "" "$WORK/$test" || status=1
	else
		status=1
	fi
	return $status
}

# plain_test NAME SOURCE: host_test, and then the same for aarch64 under qemu-aarch64 where that is there
plain_test() {
	local test=$1 source=$2 status=0
	host_test "$test" "$source" || status=1
	if command -v aarch64-linux-gnu-gcc > /dev/null && command -v qemu-aarch64 > /dev/null; then
		echo "== $test (aarch64, qemu-aarch64)"
		if aarch64-linux-gnu-gcc -static -std=gnu11 -Wall -Wextra -Werror -O2 -pthread "$source" -o "$WORK/$test.a64" -lm; then
			scenarios qemu-aarch64 "$WORK/$test.a64" || status=1
		else
			status=1
		fi
	fi
	return $status
}

# clang_test NAME SOURCE FLAGS...: a test with the blocks of clang (-fblocks: gcc has none), under the sanitizers clang has
clang_test() {
	local test=$1 source=$2
	shift 2
	echo "== $test (host, clang${CLANG_SANITIZE[0]:+, sanitizers})"
	if "$CLANG" -std=gnu11 -fblocks -Wall -Wextra -Werror -O2 -pthread "${CLANG_SANITIZE[@]}" "$source" "$@" -o "$WORK/$test" -lm; then
		TMPDIR=$WORK scenarios "" "$WORK/$test"
	else
		return 1
	fi
}

# cxx_test NAME SOURCE FLAGS...: a C++ test on the host, under the sanitizers where there are; one scenario a process
cxx_test() {
	local test=$1 source=$2
	shift 2
	echo "== $test (host${SANITIZE[0]:+, sanitizers})"
	"${CXX:-c++}" -std=gnu++17 -Wall -Wextra -Werror -Wno-unused-parameter "${SANITIZE[@]}" "$@" "$source" -o "$WORK/$test" || return 1
	scenarios "" "$WORK/$test"
}

# minicrypto_test: the host under the sanitizers, and aarch64 under qemu-aarch64 where it is there (the picture processor's
# DIT register is left out of the aarch64 build: gcc has no builtin for it, and it would not run)
minicrypto_test() {
	local status=0
	echo "== minicrypto_test (host${SANITIZE[0]:+, sanitizers})"
	if "$CC" "${MINICRYPTO_FLAGS[@]}" "${SANITIZE[@]}" "${MINICRYPTO_SOURCES[@]}" -o "$WORK/minicrypto_test" && "$WORK/minicrypto_test"; then
		:
	else
		status=1
	fi
	if command -v aarch64-linux-gnu-gcc > /dev/null && command -v qemu-aarch64 > /dev/null; then
		echo "== minicrypto_test (aarch64, qemu-aarch64)"
		if aarch64-linux-gnu-gcc -static "${MINICRYPTO_FLAGS[@]}" -DCC_DIT_MAYBE_SUPPORTED=0 "${MINICRYPTO_SOURCES[@]}" -o "$WORK/minicrypto_test.a64" &&
		    qemu-aarch64 "$WORK/minicrypto_test.a64"; then
			:
		else
			status=1
		fi
	fi
	return $status
}

# mutate_checks: the helper that breaks a driver on purpose (workbench/mutate.sh), on the example driver: a change that
# matters is caught, one that changes nothing is not, one that does not compile is said to be that
mutate_checks() {
	local status=0 got
	mutation() {    # mutation WANTED-EXIT OLD NEW
		local wanted=$1 got=0
		"$HERE/mutate.sh" example_led_test example_led.c "$2" "$3" > "$WORK/mutation" 2>&1 || got=$?
		if [ "$got" -ne "$wanted" ]; then
			echo "FAIL: replacing \"$2\" by \"$3\": exit $got, wanted $wanted"
			sed 's/^/    /' "$WORK/mutation"
			status=1
		fi
	}
	mutation 0 'if (((found_cfg >> 2) & 0xf) != 0) {' 'if (0) {'
	mutation 1 'static bool taken;' 'static bool taken; '
	mutation 2 'static bool taken;' 'static bool taken'
	mutation 2 'text that is not there' ''
	# ... and a file the test never sees cannot be broken through it
	if "$HERE/mutate.sh" example_led_test board/ddr.c 'uint32_t level = 2;' 'uint32_t level = 3;' > "$WORK/mutation" 2>&1 ||
		! grep -q "does not include board/ddr.c" "$WORK/mutation"; then
		echo "FAIL: a file the test does not include was taken for one it does"
		status=1
	fi
	if [ "$status" -eq 0 ]; then
		echo "mutate.sh: 5 checks, ok"
	fi
	return $status
}

# ---- the tables and the kernel's files, made once ---------------------------------------------------------------------

# the kernel's files of ours at their paths in its tree (drivers/board as bsd/dev/board, include/board as
# bsd/sys/board, ...: tools/kernel-view.sh), and the drivers under test there, as the kernel compiles them
"$HERE/../tools/kernel-view.sh" "$WORK/kernel"
SRC=$WORK/kernel/bsd/dev
# the iPhone identity with nothing of Apple's in it, for everything here that builds the loader or its parts:
# identity.h is made from an IPSW, and one made on this machine must not decide what the tests see
mkdir -p "$WORK/identity"
python3 "$HERE/../arch/arm64/boot/mkidentity.py" --placeholder > "$WORK/identity/identity.h"
BOARDS=$WORK/boards

# the kernel's own parts the tests take out of the source files, unchanged
mkdir -p "$WORK/a618"
sed -n '/^\/\* False: the SMMU did not say/,/^}/p' "$HERE/../drivers/board/adreno_a618.c" > "$WORK/a618/unmap.h"
mkdir -p "$WORK/compass"
sed -n '/^\/\* ---- magnetometer calibration (begin)/,/^\/\* ---- magnetometer calibration (end)/p' \
	"$HERE/../userland/userland/src/hid_sensors.h" > "$WORK/compass/mag_cal.h"

# the headers of FreeBSD's and LinuxKPI's that lx_base.c includes are empty files of the same names here, made from the
# file's own #include lines (the test has the little of them the file uses)
LXKPI_STUBS=$WORK/lxkpi-headers
for header in $(sed -n 's/^#include <\(.*\)>$/\1/p' "$HERE/../kernel/lx/src/lx_base.c"); do
	mkdir -p "$LXKPI_STUBS/$(dirname "$header")"
	: > "$LXKPI_STUBS/$header"
done

# Darwin's side of the sound, the files themselves included in a test that has what they need of Darwin's frameworks:
# Darwin's headers they include are empty files of the same names here, and the HAL's four-character constants are no warning
DARWIN_STUBS=$WORK/darwin-headers
for header in CoreFoundation/CoreFoundation.h CoreFoundation/CFPlugInCOM.h CoreAudioTypes/CoreAudioTypes.h mach/mach_time.h \
	mach/mach.h libkern/OSCacheControl.h sys/ioccom.h objc/message.h objc/runtime.h dispatch/dispatch.h sys/sysctl.h \
	CoreMedia/CoreMedia.h CoreVideo/CoreVideo.h IOSurface/IOSurfaceRef.h; do
	mkdir -p "$DARWIN_STUBS/$(dirname "$header")"
	: > "$DARWIN_STUBS/$header"
done

# backboardd's touch screen and buttons on Darwin 26 (userland/userland/src/inject26.c): the part of the file between its
# "---- backboardd" and "---- big thread stacks" lines, cut out unchanged (the rest is Objective-C runtime calls and
# blocks), and the same part of the main Darwin 26/27 image's library (inject.c, darwin/userland/inj26.sh)
mkdir -p "$WORK/inject26" "$WORK/inject"
sed -n '/^\/\* ---- backboardd: the touch screen and the buttons/,/^\/\* ---- big thread stacks/p' \
	"$HERE/../userland/userland/src/inject26.c" > "$WORK/inject26/inject26_input.c"
sed -n '/^\/\* ---- backboardd: the touch screen and the buttons/,/^\/\* ---- containermanagerd/p' \
	"$HERE/../userland/userland/src/inject.c" > "$WORK/inject/inject_input.c"

# SpringBoard's remote control (userland/userland/src/inject_sb.c): the part of the file from its SEND macros to Control
# Center's fades, cut out unchanged but for those two macros (the test's own call a method of its runtime with the types given)
mkdir -p "$WORK/inject_sb"
sed -n '/^#define SEND(type/,/^#define CC_FADE_MS/p' "$HERE/../userland/userland/src/inject_sb.c" |
	sed -e '/^#define SEND(/d' -e '/^#define SEND1(/,/objc_msgSend/d' > "$WORK/inject_sb/inject_sb_remote.c"

# the kernel's stand-in for corecrypto (crypto/, as osfmk/minicrypto) with the parts of XNU's own corecrypto it rests on,
# from the kernel tree kernel/env.sh names (XNU_SRC): left out where that tree is not there
XNU=$(source "$HERE/../kernel/env.sh" > /dev/null 2>&1 && echo "$XNU_SRC") || XNU=''

# the sanitizers: where the compiler has them, the drivers are built with the address and undefined-behaviour sanitizers
# (a read or a write past a buffer, or a load of a 64-bit number from an address that is not a multiple of 8, fails the
# scenario; what the drivers leak on purpose -- a run's memory is never given back -- is not looked for)
SANITIZE=()
if echo 'int main(void) { return 0; }' | "$CC" -fsanitize=address,undefined -x c - -o "$WORK/sanitizers" 2> /dev/null; then
	SANITIZE=(-O1 '-fsanitize=address,undefined' -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
	export ASAN_OPTIONS=detect_leaks=0
fi
CLANG_SANITIZE=()
if command -v "$CLANG" > /dev/null &&
	echo 'int main(void) { return 0; }' | "$CLANG" -fsanitize=address,undefined -x c - -o "$WORK/sanitizers-clang" 2> /dev/null; then
	CLANG_SANITIZE=(-O1 '-fsanitize=address,undefined' -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
fi

# the cellular radio's part of the Mi 9T's modem driver, cut out unchanged (sm7150_mpss_test.c)
mkdir -p "$WORK/mpss"
MPSS=$HERE/../drivers/board/sm7150_mpss.c
{
	grep '^#define QRTR_TYPE_DATA' "$MPSS"
	sed -n '/^struct qrtr_hdr_v1 {/,/^}/p' "$MPSS"
	awk 'prev ~ /^static (void|bool|uint32_t)$/ && $0 ~ /^(qmi_put_header|qmi_put_tlv|tftp_send_to)\(/ { p=1; print prev }
		p { print } p && /^}/ { p=0 } { prev=$0 }' "$MPSS"
	awk '/^#define DMS_SERVICE/ {p=1} p {print} p && /^sweet_dms_handle\(/ {h=1} p && h && /^}/ {exit}' "$MPSS"
} > "$WORK/mpss/mpss_dms.h"
sed -n '/the new modem is asked again/,/^	g_events_length = 0/p' "$MPSS" | sed '$d' > "$WORK/mpss/mpss_restart.h"
# who may name a surface: two functions of the surfaces' C++, cut out unchanged (iosurface_owner_test.cpp)
mkdir -p "$WORK/owner"
{
	echo '/*'
	sed -n '/^ \* May the calling program name this surface/,/^}/p' "$HERE/../drivers/iokit/MiniIOSurface.cpp"
	echo 'MiniIOSurface *'
	sed -n '/^MiniIOSurfaceCopyForCaller(uint32_t sid)/,/^}/p' "$HERE/../drivers/iokit/MiniIOSurface.cpp"
} > "$WORK/owner/callermay.inc"

# the loader's parts that are plain C, and the drivers themselves against models of the hardware, one scenario a process; on
# the host, then built for aarch64 and run under qemu-aarch64 when both are there (apt: gcc-aarch64-linux-gnu qemu-user)
DRIVER_FLAGS=(-std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -O2 -pthread
	-I"$WORK/mpss" -I"$HERE" -I"$HERE/fakekernel" -I"$SRC" -I"$SRC/.." -I"$BOARDS" -I"$WORK/identity" -I"$HERE/../arch/arm64/boot" "$HERE/fakekernel/fakekernel.c")
# (the last is the example driver of Documentation/writing-a-driver.md, which lives beside the guide)
EXAMPLES=$HERE/../Documentation/examples

serial setup "setup (the tables the code is built with: boards, the generated headers)" setup_tables

# ---- the checks of the repository and of the tools ----------------------------------------------------------------------

serial tools_test "tools_test (the repository's own checks: tools/check-links.py, tools/components.py)" py_test tools_test.py
serial maintainers_test "maintainers_test (MAINTAINERS and the readmes)" py_test maintainers_test.py
serial logcheck_test "logcheck_test" py_test logcheck_test.py
serial phone_day_test "phone_day_test" py_test phone_day_test.py
serial phone_ready_test "phone_ready_test" py_test phone_ready_test.py
serial release_test "release_test" py_test release_test.py
serial kconfig_test "kconfig_test" py_test kconfig_test.py
serial bench_test "bench_test" py_test bench_test.py
serial logmerge_test "logmerge_test" py_test logmerge_test.py

serial boards_test "boards_test (arch/arm64/boot/dts/, tools/boards.py)" py_test boards_test.py
serial boards_check "boards_check (tools/boards.py check)" "$HERE/../tools/boards.py" check
serial device_test "device_test (device packages: tools/device.py)" py_test device_test.py
serial mkboot_test "mkboot_test (the boot image a phone is started with: arch/arm64/boot/mkboot.py)" py_test mkboot_test.py
serial image_test "image_test (the boot image a phone is started with: arch/arm64/boot/mkboot.py)" py_test image_test.py
serial loader_boot_test "loader_boot_test (the loader: built and booted in QEMU)" loader_section
serial qupclocks_test "qupclocks_test (a serial engine's clocks out of Linux's clock driver: tools/qupclocks.py)" py_test qupclocks_test.py
serial identity_test "identity_test (a phone's identity: tools/identity.py)" py_test identity_test.py
serial darwin_tools_test "darwin_tools_test (the Darwin image tool's helpers: darwin/tools/mkimage26.py)" py_test darwin_tools_test.py
serial ipa_test "ipa_test (the Darwin image tool's helpers: darwin/tools/mkimage26.py)" py_test ipa_test.py
serial jb_preinstall_test "jb_preinstall_test (the packages put into the prefix of tweaks: components/tweaks/tools/jb-preinstall.py)" py_test jb_preinstall_test.py
serial qemu_helpers_test "qemu_helpers_test (what the QEMU boot test judges with: workbench/tone_in_wav.py, workbench/screen_shows_draw.py)" py_test qemu_helpers_test.py
serial bootargs_test "bootargs_test (boot-args reference: tools/bootargs.py)" py_test bootargs_test.py
serial porting_test "porting_test (Documentation/porting.md on a made-up phone)" "$HERE/porting_test.sh"
serial kernel_tools_test "kernel_tools_test" "$HERE/kernel_tools_test.sh"
serial place_kernel_test "place_kernel_test (kernel/host/llvm/place-kernel.py: the kernel ld64.lld links, laid out to boot)" py_test place_kernel_test.py
serial apfs_image_test "apfs_image_test (APFS images: tools/apfs/mkapfs.py, read back by the kernel's reader)" "$HERE/apfs_image_test.sh"
serial qmi "qmi (drivers/board/qmi.c under the sanitizers)" qmi_test

# ---- the compiled tests of the host: built and run in the background -------------------------------------------------------

run cmdline_test "$HERE/cmdline_test.c"
run backlight_test -I"$SRC" "$HERE/backlight_test.c"
run thermal_test -I"$SRC" "$HERE/thermal_test.c"
# the video layer's arithmetic (drivers/iokit/fb_video.h, boot-arg fb_video_pipe=1): plain C, the header is the kernel's
run fb_video_test -I"$HERE/../drivers/iokit" "$HERE/fb_video_test.c"
# the compressed screen (drivers/iokit/fb_ubwc.h, boot-arg fb_ubwc=1): the layout against mainline's numbers, the registers on a fake file
run fb_ubwc_test -I"$HERE/../drivers/iokit" "$HERE/fb_ubwc_test.c"
run synaptics_report_test -I"$SRC" "$HERE/synaptics_report_test.c"
# the data volume's store (init/var_store.c), against libmini's header as on the phone, over a sparse file for the partition
run var_store_test -I"$HERE/../lib/libmini" "$HERE/var_store_test.c"
# process 1 (init/init.c), the same way, its files under a directory of the test's and its children only noted
run init_test -I"$HERE/../lib/libmini" "$HERE/init_test.c"
# audiomxd's CoreAudio host clock patch (userland/userland/src/audio_clock.h, used by inject_audioclock.c): the matcher over the cache's own
# instruction words, the constants, a Mach-O image and the page writer with a page opener that fails
run audio_clock_test -I"$HERE/../userland/userland/src" "$HERE/audio_clock_test.c"
# the rules of XNU's mappings that drivers/iokit/BoardGPU.cpp dropUserMaps() depends on (an IOSurface's memory held after surface and buffer are gone), as a model
run iosurface_maps_test "$HERE/iosurface_maps_test.c"
parallel iosurface_owner_test "" cxx_test iosurface_owner_test "$HERE/iosurface_owner_test.cpp" -I"$WORK/owner"
# the A618's unmap, cut out of its driver unchanged, with the page tables both GPU drivers share
run adreno_a618_test -I"$WORK/a618" -I"$HERE/../drivers/board" "$HERE/adreno_a618_test.c"
run venus_hfi_encode_test "$HERE/venus_hfi_encode_test.c"
# the magnetometer's hard-iron calibration (userland/userland/src/hid_sensors.h, between its "(begin)" and "(end)" lines), cut out unchanged
run compass_cal_test -I"$WORK/compass" "$HERE/compass_cal_test.c" -lm

# the drivers themselves, against models of the hardware: one section a driver (see driver_test)
for test in bt_uart_test bt_hci_test bt_qca_test bt_queue_test bt_host_test bluetooth_test bluetooth_driver_test loader_test loader_window_test loader_download_test loader_dsu_test loader_log_partition_test loader_own_partition_test board_test drivers_list_test touch_goodix_wiring_test touch_fts_wiring_test touch_fts_read_test touch_goodix_poll_test touch_reports_test touch_fts_reports_test touch_fts_thread_test touch_ft5x06_test geni_spi_test spmi_test cmd_db_test rpmh_test tlmm_test i2c_gpio_test smem_test glink_queue_test qrtr_frame_test mdt_test fat_test ipc_test backlight_driver_test thermal_driver_test cpufreq_driver_test ddr_driver_test buttons_driver_test pmic_adc_test rtc_driver_test torch_driver_test led_driver_test battery_driver_test battery_soc_test battery_pmic_test chg_hold_test plug_watch_test haptic_driver_test haptic_ldo_driver_test nfc_driver_test imu_driver_test adreno_driver_test cell_driver_test mpss_driver_test nas_test speaker_driver_test tfa_driver_test scmi_perf_test audio_device_test station_test apple80211_test lx_test camera_wiring_test camera_driver_test camera_probe_test sound_driver_test wifi_driver_test wlan_fast_test mic_driver_test adsp_driver_test sensors_see_test sensors_see_link_test sensors_see_hid_test sparse_driver_test ufs_driver_test ufs_whitelist_test ufs_write_gate_test ufs_scratch_test ufs_native_read_test input_queue_test guard_test gic_v3_irq_test psci_smp_test a64emu_test user_exception_trace_test memory_floor_test sandbox_blastdoor_test install_check_test drivers_kconfig_test orientation_test sensor_axes_test sensors_test lsm6dso_test bmi160_test gps_loc_test cell_probe_test sm7150_mpss_test torch_battery_test screen_off_test sm7150_venus_test one_reader_test example_led_test; do
	source=$HERE/$test.c
	[ -f "$source" ] || source=$EXAMPLES/$test.c
	parallel "$test" "" driver_test "$test" "$source"
done

# the camera's picture processor and the WPA2 handshake: plain C, a scenario a process
for test in camera_isp_test lx_wpa_test; do
	parallel "$test" "" plain_test "$test" "$HERE/$test.c"
done

# components/video: which HEVC streams the hardware decoder takes
run hevc_format_test "$HERE/hevc_format_test.c"
run annexb_test "$HERE/annexb_test.c"

# the layer under the Wi-Fi driver (kernel/lx/src/lx_base.c): its work, timers, waits and memory on the host's threads, under
# the sanitizers. The glibc's <sched.h> takes linux/sched/types.h from the system, and its linux/types.h, which the stubs leave out
parallel lx_base_test "" host_test lx_base_test "$HERE/lx_base_test.c" -I"$LXKPI_STUBS"

# Darwin's side of the sound, and the brightness slider's library injected into SpringBoard, backboardd and Settings
for test in audio_plugin_test record_analysis_test brightness_slider_test; do
	parallel "$test" "" host_test "$test" "$HERE/$test.c" -I"$DARWIN_STUBS" -Wno-multichar
done

# Darwin's capture device in cameracaptured (components/camera/src/camera_device.c, with the picture processor it is built
# with), with clang (CLANG), for the file's one block type, under the sanitizers where that clang has them; left out where
# there is no clang
if command -v "$CLANG" > /dev/null; then
	parallel camera_device_test "" clang_test camera_device_test "$HERE/camera_device_test.c" -I"$DARWIN_STUBS"
else
	echo "== (no clang: camera_device_test is left out)"
fi

# backboardd's touch screen and buttons: the part of inject26.c, and of inject.c (the main Darwin 26/27 image), against the
# test's own Darwin and the device; the same scenarios, in backboard_input_test.c
parallel backboard_input_test "" host_test backboard_input_test "$HERE/backboard_input_test.c" -I"$WORK/inject26" \
	-I"$HERE/../userland/userland/src"
parallel backboard_input16_test "" host_test backboard_input16_test "$HERE/backboard_input16_test.c" -I"$WORK/inject" \
	-I"$HERE/../userland/userland/src" -I"$DARWIN_STUBS"

# SpringBoard's remote control, what any program's com.hakios.layers and com.hakios.switcher make it do: the file's blocks
# need clang (CLANG, -fblocks; gcc has no blocks), so it is left out where there is no clang. Its SEND calls each have their
# own anonymous struct for a frame, so the sanitizer's function-type check (-fno-sanitize=function) calls them a mismatch
if command -v "$CLANG" > /dev/null; then
	parallel springboard_remote_test "" clang_test springboard_remote_test "$HERE/springboard_remote_test.c" -I"$WORK/inject_sb" \
		-fno-sanitize=function
else
	echo "== (no clang: springboard_remote_test is left out: its blocks need clang -fblocks)"
fi

# the kernel's stand-in for corecrypto (see XNU above): left out where that tree is not there
if [ -n "$XNU" ] && [ -f "$XNU/osfmk/corecrypto/cchmac.c" ] && [ -d "$XNU/EXTERNAL_HEADERS/corecrypto" ]; then
	MINICRYPTO=$WORK/kernel/osfmk/minicrypto
	MINICRYPTO_SOURCES=("$HERE/minicrypto_test.c" "$MINICRYPTO/mc_aes.c" "$MINICRYPTO/mc_digests.c")
	for part in ccdigest_init ccdigest_update ccdigest_final_64be cchmac_init cchmac_update cchmac_final cchmac cc_clear cc_cmp_safe; do
		MINICRYPTO_SOURCES+=("$XNU/osfmk/corecrypto/$part.c")
	done
	MINICRYPTO_FLAGS=(-std=gnu11 -Wall -Wextra -Werror -O2 -I"$MINICRYPTO" -I"$XNU/EXTERNAL_HEADERS" -I"$XNU/osfmk/corecrypto"
		'-D__unused=__attribute__((unused))' -Wno-parentheses)
	parallel minicrypto_test "" minicrypto_test
else
	echo "== (no kernel tree at ${XNU:-the place kernel/env.sh names}: minicrypto_test is left out)"
fi

serial mutate "mutate (the helper that breaks a driver on purpose: workbench/mutate.sh, on Documentation/examples/example_led.c)" mutate_checks

# ---- the end: wait for the rest, name the failed tests, and exit ---------------------------------------------------------

for pid in ${PIDS[@]+"${PIDS[@]}"}; do
	wait "$pid" || true
done
drain
for name in ${ONLY[@]+"${ONLY[@]}"}; do
	found=0
	for f in ${FOUND[@]+"${FOUND[@]}"}; do
		[ "$f" = "$name" ] && found=1
	done
	if [ "$found" -eq 0 ]; then
		echo "FAIL: no test named $name"
		FAILED+=("$name (not a test)")
	fi
done
if [ "${#FAILED[@]}" -gt 0 ]; then
	echo "== failed: ${#FAILED[@]}"
	printf '   %s\n' "${FAILED[@]}"
	exit 1
fi
echo "== all the tests passed"
