#!/bin/bash
# The Metal plug-in for iOS 26/27, arm64e, into $OBJ (darwin/userland/env.sh): $OBJ/HakiosMetal, the executable of
# HakiosMetal.bundle, which root26-darwin.sh puts into the small image as /hakios/lib/HakiosMetal.bundle and the
# system image links into /System/Library/Extensions (mkimage26.py). Metal loads it in every program that asks for
# a device once the kernel names it (boot-arg metal=1), CoreAnimation's renderer in backboardd first.
#
# It is components/metal/plugin/plugin/HakiosMetalCA.m, the plug-in that serves CoreAnimation (with plugin/ca_paths.c and plugin/stitch_cache.c), over components/metal/plugin/'s driver built with its
# compiler (make ios MESA=1) and Mesa's compiler archives (components/metal/plugin/tools/mk-mesa.sh). Like the other libraries:
# pacstrip, then ldid; root26-darwin.sh signs it ad hoc with the rest.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
M=$IOS_REPO/components/metal/plugin
# arm64e with ld64 (DARWIN_LD); with ld64.lld (DARWIN_LLD=1) arm64, its header named arm64e by pac_strip (env.sh)
if [ "${DARWIN_LLD:-0}" = 1 ]; then export IOS_ARCH=arm64; else export IOS_ARCH=arm64e; fi
# (every time: it copies the front end in again and ninja rebuilds what changed, so an edit of components/metal/plugin/tools/mesa/air
# is in this plug-in)
# The phones with the A618 have one SoC, the SM7150 (Cortex-A76 and A55): the driver and its compiler are built for it.
# IOS_CPU= (empty): for any arm64, as the others
if [ "${HAKIOS_METAL_CHIP:-}" = 618 ]; then IOS_CPU=${IOS_CPU-cortex-a76}; fi
export IOS_CPU=${IOS_CPU:-}
mkdir -p "$OBJ"
"$M/tools/mk-mesa.sh" > "$OBJ/mk-mesa.log" 2>&1 || { tail -20 "$OBJ/mk-mesa.log" >&2; exit 1; }
# HAKIOS_METAL_CHIP=618: the plug-in built with the Adreno 618's tables (the Pixel 4a)
# HAKIOS_METAL_TARGET=out/ios/libhakios-metal.a: only the library the bundle needs (not the probe, whose fixtures ld64.lld
# refuses: "INVALID relocation has invalid width of 8 bytes")
make -s -C "$M" "${HAKIOS_METAL_TARGET:-ios}" MESA=1 CHIP="${HAKIOS_METAL_CHIP:-}" IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" -j"$(nproc)"
# the archives the driver's compiler links, as components/metal/plugin/tools/compiler.mk lists them (HAKIOS_METAL_IOS_MESA_LIBS)
MESA_LIBS=$(make -s -C "$M" -f /dev/stdin IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" print <<'MK'
include tools/compiler.mk
print:
	@echo $(HAKIOS_METAL_IOS_MESA_LIBS)
MK
)
# Metal on Vulkan (boot-arg metal_m2v=1) is not built here: the plug-in imports its five functions weakly and
# finds them NULL, so the linker is told they may stay undefined
M2V_LEFT=
for f in open first_problem status formats variant_hook; do
	M2V_LEFT="$M2V_LEFT -Wl,-U,_native_bridge_metal_$f"
done
# shellcheck disable=SC2086  # (DYN, MESA_LIBS and M2V_LEFT are lists of words)
$DYN ${IOS_CPU:+-mcpu=$IOS_CPU} -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lobjc \
	-I"$M/include" -I"$M/plugin" -o "$OBJ/HakiosMetal" "$M/plugin/HakiosMetalCA.m" "$M/plugin/ca_paths.c" "$M/plugin/stitch_cache.c" "$M/out/ios/libhakios-metal.a" $MESA_LIBS -lc++ \
	$M2V_LEFT
pac_strip "$OBJ/HakiosMetal"
"$LDID" -S "$OBJ/HakiosMetal"
if [ "$(uname -s)" = Darwin ]; then SIZE=$(stat -f %z "$OBJ/HakiosMetal"); else SIZE=$(stat -c %s "$OBJ/HakiosMetal"); fi
echo "  HakiosMetal: $(file -b "$OBJ/HakiosMetal" | cut -c1-60), $SIZE bytes"
