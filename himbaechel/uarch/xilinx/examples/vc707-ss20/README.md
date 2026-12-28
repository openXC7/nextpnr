# VC707 SPARCstation 20 (xc7vx485tffg1761-2)

A SPARCstation 20 — sun4m: a SuperSPARC-compatible CPU with its MMU and
caches, the MBus, the SBus devices, ESP SCSI, LANCE Ethernet, the TCX frame
buffer and the ESCC serial ports — on the VC707, from
[jrrk2/SunSparcStation20_MiSTer](https://github.com/jrrk2/SunSparcStation20_MiSTer)
(branch `vc707`). One CPU at 30 MHz, the DDR3 through LiteDRAM, levelled by
the machine's own CPU before OpenBIOS starts, the SD card on four data lines,
SGMII Ethernet over a GTX, and HDMI.

This netlist, through nextpnr and prjxray, boots OpenBIOS, then SunOS 4.1.4
and NetBSD from the SD card on a VC707 (2026-12-13). nextpnr's report for
that build met every clock: the machine's `clk_sys` at 62.07 MHz against 30,
LiteDRAM's `mmcm_in` at 124.04 against 100.

## The netlist

`ss20_vc707.json.gz` is the board build's netlist (53.5 MB raw, 3.2 MB
here), mapped by Verilator's structural backend (openXC7/verilator,
`synthesis-sparc`), as built by synthgui's `projects/ss20_vc707`. Like the
other netlist entries it carries its own software: the OpenBIOS PROM and the
DDR3 levelling program are RAMB `INIT` words (99 of the PROM's 147 RAMB36s
have contents), so the netlist alone is a bootable machine.

`ss20_vc707.xdc` is the project's open-flow XDC, and
`delay-matrix-xc7vx485t.txt` the delay matrix the board build used (synthgui's
`projects/vc707_romlinux-src`; not the same file as vc707-litex-romlinux's).

## What it covers

124,454 cells, the largest netlist in the gate:

| | |
|---|---|
| LUTs | 76,526 (LUT1–LUT6) |
| flip-flops | 37,040 |
| CARRY4 | 4,040 |
| MUXF7 / MUXF8 | 4,003 / 394 |
| RAM64X1D | 1,305 |
| RAMB36E1 | 581 |
| DSP48E1 | 27 |
| clocking | 3 MMCME2, 1 PLLE2, a GTXE2 channel |

- **Distributed RAM at scale.** 1,305 RAM64X1D (register files, TLB and cache
  tags), many times what the LiteX SoCs use, so SLICEM placement and the
  LUT-RAM legality rules carry real load.
- **Block RAM with contents, 581 of them,** across the PROM, the caches, the
  frame buffer and the SBus devices.
- **Four clock domains crossing**: the machine, LiteDRAM's DDR3, the
  Ethernet's 125 MHz pair and the 65 MHz pixel clock.

## Flags

The board build's: `--placer-heap-timingweight 100
--placer-heap-congestion-spread -o delay-matrix=… -o hold-fix=8`, with the
gate's `--router router2`.
