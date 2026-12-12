#!/usr/bin/env bash
# run.sh NEXTPNR SEED OUT [all|picks]
#
# Places legend64_sonata once per candidate in candidates.txt (seed SEED, four
# threads, -o place-metrics) into OUT/NAME/, ranks the six candidates with
# rank (rank.cc, the rules of common/place/fom_rank.h; built here), and routes:
#   picks (default)  the FOM ranking's pick, the estimate ranking's pick and
#                    sd_s_dpsa -- what the CI entry checks;
#   all              every candidate, as the recorded experiment did.
# Each route is router2 with --timing-allow-fail -o hold-fix, cut off after
# ROUTE_TIMEOUT (default 45m).  Then rank --check prints the
# outcome beside the recorded one and fails if the FOM ranking's pick routed
# worse than the estimate ranking's.
#
# NEXTPNR is a nextpnr-himbaechel built with the xc7a50t chipdb (or give
# CHIPDB=path/chipdb-xc7a50t.bin).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
np=$1 seed=$2 out=$3 what=${4:-picks}
mkdir -p "$out"
# the ranking: C++, the rules in common/place/fom_rank.h
rank=$out/rank
c++ -std=c++17 -O2 -I"$here/../../../../../../common/place" "$here/rank.cc" -o "$rank"
gunzip -c "$here/../legend64_sonata.json.gz" > "$out/legend64_sonata.json"
base=("$np" --device xc7a50tcsg324-1 -o xdc="$here/../legend64_sonata.xdc" --threads 4)
[ -n "${CHIPDB:-}" ] && base+=(--chipdb "$CHIPDB")

grep -v '^#' "$here/candidates.txt" | while read -r name flags; do
    [ -n "$name" ] || continue
    d=$out/$name
    mkdir -p "$d"
    echo "== place $name: $flags --seed $seed"
    t0=$(date +%s)
    # shellcheck disable=SC2086
    if "${base[@]}" --json "$out/legend64_sonata.json" --no-route --timing-allow-fail --write "$d/placed.json" \
          -o place-metrics="$d/metrics.txt" --seed "$seed" $flags > "$d/place.log" 2>&1; then
        echo 0 > "$d/place.rc"
    else
        echo $? > "$d/place.rc"
    fi
    echo $(( $(date +%s) - t0 )) > "$d/place.secs"
    grep -m1 '^fom:' "$d/metrics.txt" || echo "   no fom line (place.rc $(cat "$d/place.rc"))"
done

route() {
    local d=$out/$1
    [ -f "$d/route.rc" ] && return 0
    [ -s "$d/placed.json" ] || { echo "   $1: no placement to route"; return 0; }
    echo "== route $1 (limit ${ROUTE_TIMEOUT:-45m})"
    local t0
    t0=$(date +%s)
    set +e
    timeout "${ROUTE_TIMEOUT:-45m}" "${base[@]}" --json "$d/placed.json" --no-pack --no-place --router router2 \
        --timing-allow-fail -o hold-fix > "$d/route.log" 2>&1
    echo $? > "$d/route.rc"
    set -e
    echo $(( $(date +%s) - t0 )) > "$d/route.secs"
    grep -E "Max frequency for clock +'clk'" "$d/route.log" | tail -1 || grep -E 'iter=' "$d/route.log" | tail -1 || true
}

if [ "$what" = all ]; then
    for d in "$out"/*/; do route "$(basename "$d")"; done
else
    for name in $("$rank" --picks "$out"); do route "$name"; done
fi
"$rank" --check "$out" "$seed" "$here"
