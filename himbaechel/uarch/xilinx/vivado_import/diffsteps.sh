#!/bin/bash
# For each stepNN.bit in the current directory (as fuzz.tcl writes it): its bitread dump, and the comm against the
# step before, as stepNN.diff ("-bit_..." cleared by the step, "+bit_..." set).  Runs alongside fuzz.tcl.
#   diffsteps.sh <bitread> <part.yaml> <base.bits>
# <base.bits>: the unchanged route's bitstream, dumped with "bitread -part_file <part.yaml> -z -y" and sorted (LC_ALL=C).
BR=$1; PY=$2
prev=$3
k=1
while :; do
    b=$(printf "step%02d.bit" $k); n=$(printf "step%02d" $k)
    while [ ! -s $b ] || pgrep -f "write_bitstream.*$b" >/dev/null; do
        pgrep -f 'source fuzz.tcl' >/dev/null || [ -s $b ] || exit 0
        sleep 20
    done
    sleep 30   # the bitstream is complete once the next step starts or vivado ends
    $BR -part_file $PY -o $n.unsorted -z -y $b > /dev/null 2>&1; LC_ALL=C sort -o $n.bits $n.unsorted; rm -f $n.unsorted
    LC_ALL=C comm -3 $prev $n.bits | sed -e 's/^\t/+/' -e 't' -e 's/^/-/' > $n.diff
    [ $prev != "$3" ] && rm -f $prev
    prev=$n.bits
    echo "$n: $(wc -l < $n.diff) bits changed"
    k=$((k+1))
done
