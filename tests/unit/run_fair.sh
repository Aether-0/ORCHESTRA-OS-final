#!/usr/bin/env bash
# Build outside the checkout. No privilege or host scheduler changes.
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
tmp=$(mktemp -d "${TMPDIR:-/tmp}/orchestra-fair.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
flags=(-std=c11 -O2 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2 -Werror)
if [ "${1:-}" = --report ] && [ "$#" -eq 1 ]; then
    "${CC:-cc}" "${flags[@]}" tools/benchmark/fair_service.c -lm -o "$tmp/report"
    "$tmp/report"
    exit 0
fi
[ "$#" -eq 0 ] || exit 2
export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
san=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined)
gcc "${flags[@]}" "${san[@]}" tests/unit/test_fair_math.c -o "$tmp/math"
timeout 20s "$tmp/math"
gcc "${flags[@]}" "${san[@]}" tools/benchmark/fair_service.c -lm -o "$tmp/report"
timeout 30s "$tmp/report" >"$tmp/report.json"
python3 -m json.tool "$tmp/report.json" >/dev/null
echo 'PASS 9 fair service model cases, 540000 dispatches'
# The two empty include shims are only searched by this host compiler.
# mock_fair_scx.h supplies the complete test surface before the real entry.
mkdir "$tmp/scx"
touch "$tmp/scx/common.bpf.h" "$tmp/vmlinux.h"
for mode in 0 1 2; do
    gcc -std=gnu11 -Wall -Wextra -Werror -Wno-unknown-pragmas \
        -Wno-unused-function -Wno-unused-variable -Wno-unused-const-variable \
        -Wno-missing-field-initializers "${san[@]}" -I"$tmp" \
        -DORCHESTRA_FAIR="$mode" tests/unit/test_fair_bpf.c -lm -o "$tmp/callbacks"
    timeout 20s "$tmp/callbacks"
done
