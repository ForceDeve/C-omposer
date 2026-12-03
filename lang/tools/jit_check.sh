#!/usr/bin/env bash
# jit_check.sh <build-dir> — render the benchmark songs with the JIT off and
# on, print both times, and check the renders are bit-identical.
# Run from the repository root.
set -u
B=${1:?usage: jit_check.sh <build-dir>}
CM7="$B/lang/cm7"
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
fail=0
run() {   # name, args...
    local name=$1; shift
    local t=()
    for m in 0 1; do
        local a b
        a=$(date +%s%N)
        if ! CM7_JIT=$m "$CM7" "$@" -o "$OUT/$name.$m.wav" > "$OUT/$name.$m.log" 2>&1; then
            echo "$name: cm7 failed (CM7_JIT=$m)"; cat "$OUT/$name.$m.log"; fail=1; return
        fi
        b=$(date +%s%N)
        t+=("$(( (b - a) / 1000000 ))")
    done
    local same=identical
    cmp -s "$OUT/$name.0.wav" "$OUT/$name.1.wav" || { same=DIFFERENT; fail=1; }
    printf '%-18s interp %6s ms   jit %6s ms   %s\n' "$name" "${t[0]}" "${t[1]}" "$same"
}
run acoustic_guitar lang/demo/guitars.cm7 --call acoustic_guitar
run electric_guitar lang/demo/guitars.cm7 --call electric_guitar
run synths editor/templates/synths.cm7
run showcase editor/templates/showcase.cm7
run basic editor/templates/basic.cm7
exit $fail
