#!/usr/bin/env bash
# render_compare.sh <old-build-dir> <new-build-dir> — render the benchmark
# songs with two builds of cm7 and check they are bit-identical (for engine
# changes, which the interpreter and the JIT share). Run from the repo root.
set -u
OLD=${1:?usage: render_compare.sh <old-build-dir> <new-build-dir>}
NEW=${2:?usage: render_compare.sh <old-build-dir> <new-build-dir>}
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
fail=0
run() {   # name, args...
    local name=$1; shift
    local t=()
    for which in old new; do
        local dir=$OLD; [ $which = new ] && dir=$NEW
        local a b
        a=$(date +%s%N)
        if ! "$dir/lang/cm7" "$@" -o "$OUT/$name.$which.wav" > "$OUT/$name.$which.log" 2>&1; then
            echo "$name: cm7 failed ($which)"; cat "$OUT/$name.$which.log"; fail=1; return
        fi
        b=$(date +%s%N)
        t+=("$(( (b - a) / 1000000 ))")
    done
    local same=identical
    cmp -s "$OUT/$name.old.wav" "$OUT/$name.new.wav" || { same=DIFFERENT; fail=1; }
    printf '%-18s old %6s ms   new %6s ms   %s\n' "$name" "${t[0]}" "${t[1]}" "$same"
}
run acoustic_guitar lang/demo/guitars.cm7 --call acoustic_guitar
run electric_guitar lang/demo/guitars.cm7 --call electric_guitar
run synths editor/templates/synths.cm7
run showcase editor/templates/showcase.cm7
run basic editor/templates/basic.cm7
exit $fail
