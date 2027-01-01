# vc707-sdtest (xc7vx485tffg1761-2)

LiteSDCard's SD block and a state machine that drives it to the first data transfer, reporting on eight LEDs: no CPU, no BIOS, no wishbone fabric. It is the SD path of the SERV SoC reduced to what differs between Vivado and the open flow.

A **netlist** entry: `vc707-sdtest.json.gz` is Yosys 0.64's `synth_xilinx -flatten -abc9 -arch xc7` of the
gateware committed in xc7-bitstream-tools at `examples/vc707-sdtest/build-openflow` (commit a14090c), the
same sources that repository's `scripts/verify_examples.sh` builds and proves. It needs no LiteX toolchain. `vc707_sdtest.xdc` is that build's XDC.
