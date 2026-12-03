#!/usr/bin/env bash
# Builds Release benchmark binaries for a git revision (default HEAD) outside the working tree, as the
# baseline for bench/abcompare.sh. The revision's src/ is built with the working tree's bench/ sources,
# so both sides run the same benchmark harness (pass --rev-bench to use the revision's bench/ instead).
# The build directory is reused per revision; the last output line is its path.
#
# Usage: bench/buildbase.sh [--rev-bench] [rev] [target...]
#   default targets: filelistbench graphbench scandirs
#   e.g. base=$(bench/buildbase.sh | tail -1); bench/abcompare.sh ... "$base/graphbench" build/graphbench
set -euo pipefail

rev_bench=false
if [[ "${1:-}" == "--rev-bench" ]]; then
    rev_bench=true
    shift
fi
rev=${1:-HEAD}
shift || true
targets=("$@")
[[ ${#targets[@]} -eq 0 ]] && targets=(filelistbench graphbench scandirs)

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$repo_root"
sha=$(git rev-parse --short=12 "$rev^{commit}")
suffix=$sha
[[ "$rev_bench" == true ]] && suffix=$sha-rev-bench
root=${LDIRSTAT_BASE_DIR:-${TMPDIR:-/tmp}/ldirstat-base}/$suffix

if [[ ! -f "$root/src/CMakeLists.txt" ]]; then
    rm -rf "$root"
    mkdir -p "$root/src"
    git archive "$sha" | tar -x -C "$root/src"
fi
if [[ "$rev_bench" != true ]]; then
    # Refresh on every call: the working tree's harness may have changed since the last build.
    for f in bench/*.cpp; do
        cmp -s "$f" "$root/src/$f" || cp "$f" "$root/src/$f"
    done
fi
cmake -S "$root/src" -B "$root/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF > /dev/null
cmake --build "$root/build" --target "${targets[@]}" > /dev/null
echo "baseline $rev ($sha) built in:"
echo "$root/build"
