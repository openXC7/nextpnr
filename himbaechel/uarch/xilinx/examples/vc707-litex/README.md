# vc707-litex (xc7vx485tffg1761-2)

A minimal LiteX SoC with the bit-serial SERV RISC-V CPU, its BIOS and SRAM in block RAM, and a UART: no DDR3 and no Ethernet.

A **netlist** entry: `vc707-litex.json.gz` is Yosys 0.64's `synth_xilinx -flatten -abc9 -arch xc7` of the
gateware committed in xc7-bitstream-tools at `examples/vc707-litex/gateware` (commit a14090c), the
same sources that repository's `scripts/verify_examples.sh` builds and proves. Its
$readmemh contents are resolved into INIT words, so it needs no LiteX or RISC-V
toolchain. `xilinx_vc707.xdc` is that build's XDC.
