# cmoda7-bufmr

BUFMR -> two BUFRs on the Digilent Cmod A7-35T (xc7a35tcpg236-1), for
openXC7/nextpnr#15. Self-checking on the board.

The 12 MHz pin L17 (IO_L12P_T1_MRCC_14) drives a BUFMR and a BUFG. The
BUFMR drives two BUFRs, dividing by 1 and by 4. Each BUFR clocks a
Gray-coded counter, which the BUFG domain samples once a second and
prints over the UART (J18, 115200 8N1):

    R0=00B71B00 R1=002DC6C0

that is 12000000 and 3000000 cycles per second. A dead regional clock reads
00000000.

nextpnr places the BUFMR at L17's dedicated input (HCLK_CMT_CCIO0 ->
BUFMR_INP0) and both BUFRs in the region above, reached through a
PHASER_IN of the CMT column: BUFMRCE_O0 -> BUFMR_PHASEREF0 -> the PHASER_IN
reference mux (PHASERREF_BELOW0) and route-through -> PHASERIN_RCLK0 ->
HCLK_CMT_MUX_PHSR_PERFCLK3 -> the BUFRs.

Checked on a Cmod A7-35T: nextpnr's bitstream, and Vivado 2025.2's built on
the same sites, both print the line above every second, and the LEDs of
both BUFRs blink. With Vivado on the same sites, the BUFMR and the BUFR
tile have the same bits; Vivado takes a different PHASER_IN of the column
(C instead of A), which works the same.

Needs the BUFMRCE site type in nextpnr-xilinx-meta and the database rows of
openXC7/prjxray-db#46 and #48.
