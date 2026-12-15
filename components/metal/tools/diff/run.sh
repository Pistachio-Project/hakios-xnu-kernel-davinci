#!/bin/bash
# tools/diff/run.sh ARGS...: diff.py with the build directory DIFF_OUT (default ./out, made by tools/diff/build.sh)
export DIFF_OUT=${DIFF_OUT:-$PWD/out}
exec python3 -I "$(dirname "$(readlink -f "$0")")/diff.py" "$@"
