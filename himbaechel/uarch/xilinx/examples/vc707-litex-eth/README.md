# vc707-litex-eth (xc7vx485tffg1761-2)

The minimal SERV LiteX SoC with LiteEth: a 1G Ethernet MAC over the VC707's SGMII PHY.

A **netlist** entry: `vc707-litex-eth.json.gz` is Yosys 0.64's `synth_xilinx -flatten -abc9 -arch xc7` of the
gateware committed in xc7-bitstream-tools at `examples/vc707-litex-eth/gateware` (commit a14090c), the
same sources that repository's `scripts/verify_examples.sh` builds and proves. Its
$readmemh contents are resolved into INIT words, so it needs no LiteX or RISC-V
toolchain. `xilinx_vc707.xdc` is that build's XDC.
