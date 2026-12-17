#!/bin/bash
# run.sh PART DIE OUTDIR [--every K] [--clocks N]: measure a 7-series part's global clock tree with Vivado, and,
# when NEXTPNR is set, route the same placement with nextpnr and compare the hold slack of every arc.
#   VIVADO   vivado binary (default: the newest /opt/Xilinx/Vivado/*/bin/vivado)
#   NEXTPNR  nextpnr-himbaechel built with DIE's chipdb (optional)
#   YOSYS    yosys, for nextpnr's netlist (default: yosys on PATH)
# e.g.  NEXTPNR=build/nextpnr-himbaechel ./run.sh xc7a50tcsg324-2 xc7a50t out-a50t
#       ./run.sh xc7vx485tffg1761-2 xc7vx485t out-vx485t --every 8
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ $# -ge 3 ] || { sed -n '2,8p' "$0"; exit 2; }
part=$1 die=$2 out=$3; shift 3
VIVADO=${VIVADO:-$(ls /opt/Xilinx/Vivado/*/bin/vivado 2>/dev/null | sort -V | tail -1)}
mkdir -p "$out"; out=$(realpath "$out")
viv() { (cd "$out" && "$VIVADO" -mode batch -nojournal -log "$1.log" -source "$HERE/$1.tcl" -tclargs "$part" . > "$1.out" 2>&1) ||
        { echo "$1.tcl failed; see $out/$1.log" >&2; exit 1; }; }
viv sites
python3 "$HERE/gen.py" "$out" "$@"
viv vivado
python3 "$HERE/fit.py" "$out" "$die" | tee "$out/fit.txt"
if [ -n "${NEXTPNR:-}" ]; then
    python3 "$HERE/to_nextpnr.py" "$out" --yosys "${YOSYS:-yosys}"
    (cd "$out" && "$NEXTPNR" --device "$part" -o xdc=top.xdc --json top_placed.json --router router2 \
        -o hold-region-margin=0 -o hold-dump=nextpnr_hold.tsv > nextpnr.log 2>&1) ||
        { echo "nextpnr failed; see $out/nextpnr.log" >&2; exit 1; }
    python3 "$HERE/compare.py" "$out" "$out/nextpnr_hold.tsv" Fast | tee "$out/compare.txt"
fi
