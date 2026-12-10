# legend64 photo-frame SoC on the Sonata (xc7a50tcsg324-1)

An RV64GC SoC on the lowRISC Sonata ONE, from
[legend64](https://github.com/jrrk2/legend64): one in-order legend64 core
(RV64IMAFDC, sv39 MMU, FPU), a direct-mapped cache in front of 8 MB of
HyperRAM, a boot ROM in block RAM, the on-board KSZ8851 Ethernet controller
(SPI), the 160x128 LCD with a frame buffer, SPI flash and an SD card
interface.  The core and the bus run at 50 MHz from the board's 25 MHz
oscillator through one MMCM.  The boot monitor in the ROM runs a self-test,
gets an address by DHCP, shows a photo frame on the LCD and boots Linux
from the flash or the network.

Like the other netlist entries this ships a **netlist**, not sources.
Unlike most of them it is not yosys output: `legend64_sonata.json.gz` is
written by the technology mapper in a Verilator fork (`verilator
--map-only-output`, github.com/jrrk2/verilator, branch fix-sweep at ee67fd5,
which removes logic nothing reads before writing the netlist).  It is the
second netlist in the gate from a front end other than yosys
(vc707-litex-romlinux is the first).  The ROM is resolved into RAMB36
`INIT` words: 16 RAMB36E1 in x4 mode hold the 49 KB boot monitor, so the
netlist needs no compiler.  15.2 MB raw, 0.96 MB gzipped.

| | |
|---|---|
| cells in the netlist | 41 666 (FD* 11 554, LUT 28 265, CARRY4 1 239, RAM64X1D 344, DSP48E1 33, RAMB36E1 55, MMCME2_ADV 1) |
| RAMB36E1 | 55 / 75 (73 %) |
| DSP48E1 | 33 / 120 (27 %) |
| clocks | `clk` 50 MHz (core and bus), `clk_rd` 50 MHz (HyperRAM read), `clk_ref` 25 MHz |

`legend64_sonata.xdc` is the pin and clock file the board build used
(only the 25 MHz input clock is constrained; the MMCM outputs are derived).

## Provenance

- Build id 0x50a70f02, `-GCLK_HZ=50000000`, boot monitor `boot_sonata.hex`;
  legend64 sources at its sonata-openflow-h work (1466305).
- Netlist sha256 `c1f27fbcae2b15e633d7e3258464fa5c5b0ccafccef7401b4a6fe270fc75438d`
  (before gzip); the boot ROM's `INIT` words were checked byte for byte
  against the hex file.
- Mapper options: `--map-only-timing-iterations 2 --map-only-max-fanout 1000
  --map-only-bram-x2-x4 --map-only-no-wide-lut`.

## Why it is in the gate, and why with the static placer

It is the gate's one entry placed by `--placer static`, so the static
placer's window legaliser and detailed optimiser (`-o static-legaliser`,
`-o static-refine`) are exercised on a full SoC with LUT RAM, carry chains,
MUXF7 trees, DSPs and block RAM, at 73 % of the part's block RAM.

HeAP is not an option for this netlist on a hosted runner.  With HeAP and
the board build's flags (`--placer-heap-timingweight 100
--placer-heap-congestion-spread --router2-cong-mult 1.0 --seed 2`) router2
took 3162 s to converge on a local 4-thread run, and on openXC7/nextpnr
main (8ec8c95d) it had not converged after 5.7 hours: iteration 260,
overuse oscillating between 40 and 115 wires.  The static placer's
placement routes in a few minutes.

## Hardware status

**The netlist is proved on a board; the CI placement is not.**  Bitstreams
placed and routed from this netlist have run on a Sonata at 50 MHz
(self-test, DHCP lease, the photo frame on the LCD, Linux): a HeAP build
(in flash slot 3) and static-placer builds (`-o static-legaliser=window
-o static-refine=dp+sa`, seed 2) made against a chipdb with a generator
option that is not in this tree.  Against the chipdb this tree generates,
the same static flags give a FASM feature-for-feature identical to the
local reference run's (43.56 MHz for `clk`), but that bitstream, and the
`dp`-only placement the CI entry uses, have not been loaded on a board.
The entry is a completion and Fmax check, like the other stretch entries.

The margin is thin, which is the other reason the entry is here.  Taken
through Vivado's timer (json2dcp), a HeAP route of this netlist that reported
48.87 MHz has a worst register endpoint of 34.84 ns at the slow corner,
against a 20 ns period: it works because a part at room temperature is 1.7
to 1.9 times faster than the slow corner.  So nextpnr's Fmax for this design
is a measurement worth watching, not a pass/fail line, and the entry runs
with `--timing-allow-fail` like every netlist entry.

## What the CI entry runs

    --threads 4 --placer static -o static-legaliser=window -o static-refine=dp

plus what the workflow step passes to every netlist entry (`--router router2
--timing-allow-fail -o hold-fix`).  The flags are the fastest of a small
sweep, measured locally with exactly the workflow step's command (4 threads
pinned to 4 cores; same chipdb as CI, prjxray-db b12466df):

| static-refine | router2-cong-mult | seed | wall | peak RSS | router2 | iterations | `clk` Fmax |
|---|---|---|---|---|---|---|---|
| dp+sa | 1.0 | 2 | 503 s | 1.23 GiB | 248 s | 77 | 43.56 MHz |
| dp | 1.0 | 2 | 376 s | 1.22 GiB | 230 s | 46 | 38.19 MHz |
| dp | 1.0 | 1 | 326 s | 1.21 GiB | 176 s | 49 | 37.54 MHz |
| **dp** | **2.0 (default)** | **2** | **353 s** | **1.21 GiB** | **206 s** | **71** | **38.88 MHz** |
| dp | 2.0 (default) | 1 | 271 s | 1.20 GiB | 132 s | 34 | 36.88 MHz |
| none | 2.0 (default) | 2 | 505 s | 1.23 GiB | 411 s | 95 | 37.57 MHz |

All routed to zero overuse.  `dp+sa` spends about 100 s more in simulated
annealing than `dp` alone, for a better `clk` (43.56 against about 38.5
MHz); with no refinement the legalised placement takes router2 twice as
long.  `--router2-cong-mult 1.0`, which the HeAP flow needed, is slower
here on two seeds out of two, so the entry takes router2's default.  The
whole job (nextpnr and chipdb build, prjxray tools, P&R, bitstream) took
713 s locally, 404 s of it P&R.

Dropped from the board build's command line, because they change nothing
here:

- `--placer-heap-timingweight 100 --placer-heap-congestion-spread`: HeAP
  options, unread by the static placer.
- `-o clock-tree=on -o bram-place=on`: the defaults, and both do nothing on
  xc7a50t, which has no measured clock delays.
- `-o hold-fix=8`: eight passes is the default, and the step already passes
  `-o hold-fix`.
- `NPNR_SEED_DELAY=0`: the join rule is off by default.

A run with and without all of these gives the same FASM, feature for
feature.

## Regenerating

In a legend64 checkout, `synthgui/` holds the Sonata open-flow project
(`make_sonata_project.py`); the mapper command is in the project's run
script.  The netlist is `legend64_sonata.json` and the constraints
`legend64_sonata_hnv_open.xdc`.
