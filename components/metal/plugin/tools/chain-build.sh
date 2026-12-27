#!/bin/bash
# Host build of tools/sweep.cpp (and of the front end it links) from THIS tree, into OUT (default: ./chain-out), for
# tools/chain-spec.py: the front end is compiled afresh from tools/mesa/air with the host Mesa's own flags
# (tools/mklibair.py), so an edit of the front end is what runs. Needs the host Mesa of tools/mk-mesa-host.sh
# (XNUDEPS/build/mesa-host); its ir3 is linked as it is: for a private copy, set MESA_HOST_BUILD.
#   tools/chain-build.sh [OUT]
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PLUGIN=$(dirname "$HERE")
OUT=$(realpath -m "${1:-chain-out}")
M=${MESA_HOST_BUILD:-${XNUDEPS:-$(dirname "${BASH_SOURCE[0]}")/../../../../../xnu-12377-hakios-deps}/build/mesa-host/build}
S=$(dirname "$M")/mesa-25.0.7
mkdir -p "$OUT"
python3 -I "$HERE/mklibair.py" "$PLUGIN/../../.." "$OUT/libair" "$M" >/dev/null
INC=""
for d in "$S/src" "$S/include" "$S/src/freedreno" "$S/src/freedreno/common" "$S/src/compiler" "$S/src/compiler/nir" "$S/src/gallium/include" \
	"$M/src" "$M/src/compiler" "$M/src/compiler/nir" "$M/src/freedreno" "$M/src/freedreno/common" "$M/src/freedreno/isa" "$PLUGIN/tools/mesa/air"; do INC="$INC -isystem $d"; done
L="$M/src"
cd "$PLUGIN"
g++ -O2 -g -std=c++17 -Wall -Wextra -Iinclude -DHAKIOS_METAL_MESA -D_FILE_OFFSET_BITS=64 -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS \
	-DHAVE_FREEDRENO -DUSE_SSE41 -DUSE_GCC_ATOMIC_BUILTINS -DUSE_X86_64_ASM -DMAJOR_IN_SYSMACROS -DHAVE_PTHREAD -DHAVE_ZLIB -DHAVE_COMPRESSION \
	-DHAVE_STRUCT_TIMESPEC -D_GNU_SOURCE -DHAVE_ENDIAN_H -DHAVE_LIBDRM -DLLVM_AVAILABLE=0 -DHAVE___BUILTIN_BSWAP32 -DHAVE___BUILTIN_BSWAP64 \
	-DHAVE___BUILTIN_CLZ -DHAVE___BUILTIN_CLZLL -DHAVE___BUILTIN_CTZ -DHAVE___BUILTIN_EXPECT -DHAVE___BUILTIN_FFS -DHAVE___BUILTIN_FFSLL \
	-DHAVE___BUILTIN_POPCOUNT -DHAVE___BUILTIN_POPCOUNTLL -DHAVE___BUILTIN_UNREACHABLE -DHAVE_FUNC_ATTRIBUTE_CONST -DHAVE_FUNC_ATTRIBUTE_FLATTEN \
	-DHAVE_FUNC_ATTRIBUTE_MALLOC -DHAVE_FUNC_ATTRIBUTE_PURE -DHAVE_FUNC_ATTRIBUTE_UNUSED -DHAVE_FUNC_ATTRIBUTE_WARN_UNUSED_RESULT \
	-DHAVE_FUNC_ATTRIBUTE_WEAK -DHAVE_FUNC_ATTRIBUTE_FORMAT -DHAVE_FUNC_ATTRIBUTE_PACKED -DHAVE_FUNC_ATTRIBUTE_RETURNS_NONNULL \
	-DHAVE_FUNC_ATTRIBUTE_NORETURN -DHAVE_UINT128 -DHAVE_POSIX_MEMALIGN -DHAVE_SECURE_GETENV -DHAVE_RANDOM_R -DHAVE_GNU_QSORT_R -DHAVE_STRTOK_R -DHAVE_GETRANDOM -DHAVE_REALLOCARRAY -DHAVE_FMEMOPEN -DHAVE_STRTOF -DHAVE_MKOSTEMP -DHAVE_MEMFD_CREATE \
	$INC -pthread -o "$OUT/sweep" tools/sweep.cpp src/pm4.cpp src/gpu.cpp src/command.cpp src/compute.cpp src/texture.cpp src/render.cpp \
	src/link.cpp src/compiler.cpp src/metallib.cpp src/c_api.cpp src/fake_gpu.cpp -Wl,--start-group "$OUT/libair/src/compiler/air/libair.a" \
	"$L/freedreno/ir3/libfreedreno_ir3.a" "$L/freedreno/isa/libir3encode.a" "$L/freedreno/isa/libir3decode.a" "$L/compiler/isaspec/libisaspec.a" \
	"$L/compiler/nir/libnir.a" "$L/compiler/libcompiler.a" "$L/freedreno/fdl/libfreedreno_layout.a" "$L/freedreno/common/libfreedreno_common.a" \
	"$L/util/libmesa_util.a" "$L/util/libmesa_util_sse41.a" "$L/util/blake3/libblake3.a" "$L/c11/impl/libmesa_util_c11.a" -Wl,--end-group -lz -lm -pthread
echo "$OUT/sweep"
