#!/usr/bin/env bash
# Build the worker from pinned sources without modifying the benchmark checkout.
set -euo pipefail

if [[ $# -ne 3 ]]; then
    echo 'Usage: bash native/swipe-build.sh FUTO_SOURCE BUILD_DIR INSTALL_PREFIX' >&2
    exit 2
fi
native=$(realpath "$(dirname "$0")")
futo=$(realpath "$1")
build=$(realpath -m "$2")
prefix=$(realpath -m "$3")
et="$futo/third_party/executorch"
et_build=$(realpath -m "${ET_BUILD:-$et/cmake-out-host}")
cmake=${CMAKE:-cmake}
futo_rev=e8ade0e03bc18e9609e1f56afbd4394049185a99
et_rev=0b0e2c5cdd67c8b4396a46ea1d1aa72ffb0128d7
json_rev=ac0133ea89a8fd730a9cc9649c5226a9995dc3e1

if [[ $(git -C "$futo" rev-parse HEAD) != "$futo_rev" ||
      $(git -C "$et" rev-parse HEAD) != "$et_rev" ||
      $(git -C "$et/third-party/json" rev-parse HEAD) != "$json_rev" ]]; then
    echo 'Wrong FUTO swipe-library, ExecuTorch or JSON revision; see native/swipe.md.' >&2
    exit 1
fi
if [[ ! -f "$et_build/libexecutorch.a" ]]; then
    echo 'Build host ExecuTorch first; see native/swipe.md.' >&2
    exit 1
fi
case "$build/" in
    "${native%/*}/"*|"$futo/"*)
        echo 'BUILD_DIR must be outside the Tabula and FUTO worktrees.' >&2
        exit 2;;
esac
case "$prefix/" in
    "${native%/*}/"*|"$futo/"*)
        echo 'INSTALL_PREFIX must be outside the Tabula and FUTO worktrees.' >&2
        exit 2;;
esac

# FUTO generates include/generated/scoring.json in its source tree. Stage
# its pinned tracked sources first so no file in the benchmark tree changes.
mkdir -p "$build/source"
git -C "$futo" archive "$futo_rev" | tar -x -C "$build/source"
printf '\ninclude("${TABULA_SWIPE_NATIVE}/swipe-worker.cmake")\n' >> "$build/source/CMakeLists.txt"

"$cmake" -S "$build/source" -B "$build/worker" -DCMAKE_BUILD_TYPE=Release \
    -DUSE_MARCH_NATIVE=OFF "-DEXECUTORCH_ROOT=$et" "-DET_BUILD=$et_build" \
    "-DTABULA_SWIPE_NATIVE=$native"
"$cmake" --build "$build/worker" --target tabula-futo-swipe --parallel
"$cmake" --install "$build/worker" --prefix "$prefix"
