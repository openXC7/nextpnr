# cmoda7-bufmr-bufio

openXC7/nextpnr#15's reproducer, on the Cmod A7-35T's part
(xc7a35tcpg236-1): IBUFDS -> BUFMR -> BUFIO (bit clock) for an IDDR, and
BUFR / 4 (byte clock) for the logic behind it and a counter.

The clock is the MRCC pair L17/K17 (TMDS_33), the IDDR's data is N18. The
board has no differential clock on L17/K17, so this one is for comparing
bits with Vivado, not for running.

nextpnr puts the BUFMR at the pair's dedicated input, the BUFIO in the
data pad's region (its IDDR sits there), through the own-region input of
a PHASER_IN reference mux (PHASERREF0), and the BUFR in the region above
(PHASERREF_BELOW0). With Vivado 2025.2 on the same sites, the BUFMR, BUFIO
and BUFR tiles have the same bits, and Vivado meets timing at 2.5 ns. The
other differences are equivalent choices (PHASER_IN A/B against C/D and
the PERFCLK index).

Needs the BUFMRCE site type in nextpnr-xilinx-meta and the database rows of
openXC7/prjxray-db#46 and #48.
