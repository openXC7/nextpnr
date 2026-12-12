#!/usr/bin/env bash
# No clock through an unused BUFR.
#
# HCLK_IOI_RCLK_BEFORE_DIV<i> is the input of a BUFR's divider: a route that
# uses it goes through that BUFR, and the BUFR passes nothing unless its site
# is configured (BUFR_Y<y>.IN_USE).  nextpnr configures a BUFR from its cell
# only, so a route through an unbound BUFR site comes out as a clock that
# never arrives -- the bitstream loads and nothing runs.  This fails if any
# HCLK_IOI tile of the FASM uses a BUFR's divider input without that BUFR in
# use.  The slot of divider input i is the one fasm.cc's pseudo-pip table
# gives it (rclk_y_to_i = {2, 3, 0, 1}): i = 2, 3, 0, 1 is BUFR_Y0, 1, 2, 3.
#
# Usage: check-bufr-routethru.sh <produced.fasm>
set -euo pipefail
fasm="${1:?usage: $0 <fasm>}"
if [ ! -r "$fasm" ]; then
    echo "::error::cannot read $fasm"
    exit 2
fi
bad=0
while read -r tile i; do
    case "$i" in 2) y=0 ;; 3) y=1 ;; 0) y=2 ;; 1) y=3 ;; *) echo "unexpected divider input $i"; exit 2 ;; esac
    if ! grep -qx "$tile\.BUFR_Y$y\.IN_USE" "$fasm"; then
        echo "::error::$tile: route through BUFR_Y$y (HCLK_IOI_RCLK_BEFORE_DIV$i) with no BUFR placed there"
        bad=1
    fi
done < <(sed -n 's/^\(HCLK_IOI[A-Z0-9_]*_X[0-9]*Y[0-9]*\)\.HCLK_IOI_RCLK_BEFORE_DIV\([0-3]\)\..*/\1 \2/p' "$fasm" | sort -u)
if [ "$bad" = 0 ]; then
    n=$(grep -c '\.BUFR_Y[0-3]\.IN_USE$' "$fasm" || true)
    echo "no BUFR route-through ($n BUFRs in use)"
fi
exit "$bad"
