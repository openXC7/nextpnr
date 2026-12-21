#!/usr/bin/env bash
# The BUFMR -> BUFIO/BUFR path in a FASM.
#
# A BUFMR reaches BUFIOs and BUFRs only through a PHASER_IN of the CMT
# column: its output (HCLK_CMT_BUFMR_PHASEREF<k>) enters a PHASER_IN's
# reference mux, passes the PHASER_IN's route-through (CMT_PHASER_IN_*_RCLK
# from *_PHASEREFCLK) and comes back through HCLK_CMT_MUX_PHSR_PERFCLK<m>.
# For each BUFMRCE in use this checks that the FASM has its output pip,
# a reference-mux input and route-through in some CMT_TOP tile, and a
# PERFCLK pip; and that every BUFR/BUFIO slot it routes into is in use.
#
# Usage: check-bufmr-path.sh <produced.fasm> <expected number of BUFMRCEs>
set -euo pipefail
fasm="${1:?usage: $0 <fasm> <n_bufmr>}"
want="${2:?usage: $0 <fasm> <n_bufmr>}"
if [ ! -r "$fasm" ]; then
    echo "::error::cannot read $fasm"
    exit 2
fi
bad=0
fail() { echo "::error::$*"; bad=1; }
n=$(grep -c '\.BUFMRCE\.BUFMRCE_X0Y[01]\.IN_USE$' "$fasm" || true)
[ "$n" = "$want" ] || fail "$n BUFMRCE(s) in use, expected $want"
grep -q '\.HCLK_CMT_BUFMR_PHASEREF[01]\.HCLK_CMT_BUFMRCE_O[01]$' "$fasm" || fail "no BUFMRCE output pip"
grep -q '^CMT_TOP_[LR]_\(UPPER_B\|LOWER_T\)_X[0-9]*Y[0-9]*\.CMT_PHASERREF[A-Z_]*_PHASERIN_[A-D]\.' "$fasm" || fail "no PHASER_IN reference-mux input"
grep -q '^CMT_TOP_[LR]_\(UPPER_B\|LOWER_T\)_X[0-9]*Y[0-9]*\.CMT_PHASER_IN_\(CA\|DB\)_RCLK\.CMT_PHASER_IN_\(CA\|DB\)_PHASEREFCLK$' "$fasm" || fail "no PHASER_IN route-through"
grep -q '\.HCLK_CMT_MUX_PHSR_PERFCLK[0-3]\.HCLK_CMT_PHASERIN_RCLK[0-3]$' "$fasm" || fail "no PHASERIN -> PERFCLK pip"
# Every BUFR divider input used must be a BUFR in use (the slot of divider
# input i is BUFR_Y{2:0,3:1,0:2,1:3}[i], as in fasm.cc's pseudo-pip table).
while read -r tile i; do
    case "$i" in 2) y=0 ;; 3) y=1 ;; 0) y=2 ;; 1) y=3 ;; esac
    grep -qx "$tile\.BUFR_Y$y\.IN_USE" "$fasm" || fail "$tile: HCLK_IOI_RCLK_BEFORE_DIV$i used, BUFR_Y$y not in use"
done < <(sed -n 's/^\(HCLK_IOI[A-Z0-9_]*_X[0-9]*Y[0-9]*\)\.HCLK_IOI_RCLK_BEFORE_DIV\([0-3]\)\..*/\1 \2/p' "$fasm" | sort -u)
# Every BUFIO output used must be a BUFIO in use, in the slot that drives
# it.  The slots are numbered as the BUFRs' (2, 3, 0, 1 is Y0..Y3): Vivado's
# own bitstreams (kalj/vivado-jobs job 031) have BUFIO_Y0 on IOCLK2 and
# BUFIO_Y1 on IOCLK3.
while read -r tile k; do
    case "$k" in 2) y=0 ;; 3) y=1 ;; 0) y=2 ;; 1) y=3 ;; esac
    grep -qx "$tile\.BUFIO_Y$y\.IN_USE" "$fasm" || fail "$tile: HCLK_IOI_BUFIO_O$k used, BUFIO_Y$y not in use"
done < <(sed -n 's/^\(HCLK_IOI[A-Z0-9_]*_X[0-9]*Y[0-9]*\)\.HCLK_IOI_IOCLK[0-3]\.HCLK_IOI_BUFIO_O\([0-3]\)$/\1 \2/p' "$fasm" | sort -u)
[ "$bad" = 0 ] && echo "BUFMR path present ($n BUFMRCE)"
exit "$bad"
