# cmoda7-bufr-bufg

A pad clock to a BUFG in a design that also has a BUFR, on the Digilent
Cmod A7-35T (xc7a35tcpg236-1).

`clk` (L17, bank 14) drives a BUFG; `clk2` (C17, bank 16, another clock
region) drives a BUFR. Each clocks a counter on an LED.

The router used to take `clk`'s way to the BUFG through an unused BUFR in
L17's own region:

    I2IOCLK -> IO_PLL_CLK_DMUX -> RCLK -> RCLK_BEFORE_DIV<i>
            -> (BUFR site I -> O) -> RCLK_OUT -> CK_BUFRCLK -> ... -> BUFG

The FASM writer configures a BUFR from its cell only, so that BUFR site got
no `IN_USE` and passed nothing: the bitstream loads and the BUFG's counter
never runs. `xilinx.cc` only kept the router off the BUFR datapath while the
design had no BUFR at all. It now never routes through a BUFR site, and the
BUFG takes the dedicated `HCLK_CMT_CCIO* -> HCLK_CMT_MUX_CLK*` path, as
Vivado does.

`.github/scripts/check-bufr-routethru.sh` fails on any
`HCLK_IOI_RCLK_BEFORE_DIV<i>` whose BUFR slot isn't in use. Before the fix it
failed on this design for every seed tried (no seed and seeds 1-5).

On the board, main's bitstream leaves `led[0]` (the BUFG's counter) dark;
with the fix it flashes about once every 1.4 s, as a 24-bit counter at
12 MHz should. `led[1]` stays off in both, since nothing drives C17.
