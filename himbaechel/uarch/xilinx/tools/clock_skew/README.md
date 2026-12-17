# Measuring a 7-series part's global clock tree

nextpnr's clock tree model (`clock_tree.cc`) gives each global clock sink a delay that grows with its distance
from the BUFGs (per clock region row) and from the clock spine (per column), plus an offset at a block RAM's
clock pin. The rates come from Vivado, die by die. A die without them keeps a flat clock delay: no skew.
Hold-fix's region margin (`hold_fix.cc`) covers what a per-pin delay cannot express. These scripts measure both on
any 7-series part.

The test design fills the part with flip-flops and block RAMs on eight global clocks. Every cell is placed
explicitly, and Vivado routes it and dumps:

- the clock delay to every clock pin, at each corner;
- the worst hold path and the worst setup path into every endpoint, at each corner.

```
NEXTPNR=build/nextpnr-himbaechel ./run.sh xc7a50tcsg324-2 xc7a50t out-a50t
```

| step | script | |
|---|---|---|
| 1 | `sites.tcl PART OUT` | Vivado's device model: slice, RAMB36 and BUFGCTRL sites with their clock region and tile ROW/COLUMN; every tile; a clock-capable pin, I/O pins and an I/O standard their bank takes |
| 2 | `gen.py OUT [--clocks N] [--every K]` | the design (`top.v`), its placement (`place.tcl`), `cells.tsv`, `top.xdc` |
| 3 | `vivado.tcl PART OUT` | synthesis, placement as given, routing; `clock_net_delays.tsv`, `clock_pins.tsv`, `{hold,setup}_{Fast,Slow}.tsv` |
| 4 | `fit.py OUT DIE` | the rates, and the `clock_tree_rates` line for `clock_tree.cc`; Vivado's effective skew by kind of path, in one region and between two |
| 5 | `to_nextpnr.py OUT` | the same netlist for nextpnr, with Vivado's bel on every cell (`top_placed.json`) |
| 6 | `compare.py OUT DUMP [CORNER]` | nextpnr's hold slack on each register-to-register arc (`-o hold-dump`) against Vivado's |

## Another part

Nothing in the scripts names a part. Everything they need, they read from Vivado's model of it:

- **Geometry.** The clock region rows (the `CLK_HROW_*` tile rows), the spine (their column) and the BUFG rows
  (`CLK_BUFG_TOP/BOT`) come from `tiles.txt`. nextpnr reads the same geometry from the chipdb, and prjxray's grid
  is Vivado's tile ROW/COLUMN, so the numbers carry straight across.
- **Clock pin.** It is the first bonded clock-capable master pin in a bank. A high-performance bank gets LVCMOS18,
  a high-range bank LVCMOS33. The data ports go on other pins of banks of the same type.
- **BUFGs.** They are spread over the 32 BUFGCTRL sites of both halves. On the xc7a50t the eight gave the same tree
  to within 3 ps, so which BUFG drives a clock does not matter.
- **Large parts.** Use `--every K` to place one slice in K. An xc7vx485t has 75,900 slices, and the rates need
  only a few thousand clock pins spread over every region and column. Use `--every 8` or so.
- **Multi-SLR parts** (xc7v2000t, xc7vx1140t) have a clock spine per SLR. The fit assumes one, so it does not
  apply to them as it stands.

To add a die:

1. Run `run.sh` with its part.
2. Copy the line `fit.py` prints into `clock_tree_rates` in `clock_tree.cc`.
3. For the last field but one (`flat_route_ps`), use nextpnr's routed delay to a global clock sink on that die.
   Run with `-o clock-tree=off -o hold-dump=...`; it is the `launch_clock` column, the same for every arc.
4. Leave `bram_place_measured` false until `-o bram-place` has been measured there (#329).

## What the xc7a50t and the xc7vx485t gave (Vivado 2020.1, -2)

| | xc7a50t fast | xc7a50t slow | xc7vx485t fast | xc7vx485t slow | in `clock_tree.cc` |
|---|---|---|---|---|---|
| per clock region row from the BUFGs | 77 ps | 144 ps | 58 ps | 171 ps | 144 / 170 |
| per 10 columns from the spine | 7.4 ps | 16.6 ps | 9.9 ps | 16.1 ps | 17 / 17 |
| block RAM clock pin vs flip-flop, one region (effective skew) | +49 ps | +66 ps | +66 ps | +81 ps | 60 / 60 |
| flip-flop → flip-flop, clock pins in different regions | 270 ps | 98–123 ps | 209 ps | 117–154 ps | hold-fix margin |
| flip-flop → block RAM, clock pins in different regions | 321 ps | 154 ps | 244 ps | 184 ps | hold-fix margin |

The xc7vx485t entry was measured earlier from a LiteX SoC. This design, at `--every 8`, gives the same rates within
1 ps a row and a column.

Two clock pins in different clock regions cost a path 200–320 ps of hold at the fast corner, and about as much
setup. The geometry predicts about nothing, and in one region the cost is nil.

The cost is on-chip variation on the clock paths below the point where they part. Vivado's common path pessimism
removal can't take it back: in one region the paths part at the leaf, between two regions at the spine or the
HROW. A delay per clock pin can't express it, and nextpnr's common timing analyser carries one arrival per port,
so it has no place for it either. Hold-fix checks such register-to-register arcs itself.

The margin is calibrated from the register-to-register arcs both tools routed from one placement (`compare.py`).

- **Within a region.** Vivado's fast-corner slack is about 0.3 × nextpnr's + 120 ps. nextpnr's own check is
  conservative already: an arc it passes with zero slack has about 120 ps in Vivado, which covers the fit's 1%
  tail.
- **Between regions.** The extra skew comes to (skew − 120 ps) / 0.3, between 0.27 ns (xc7vx485t flip-flops) and
  0.66 ns (xc7a50t block RAMs) of nextpnr's slack. `-o hold-region-margin`'s default, 0.5 ns, is the middle.

Arcs that differ only by the margin, not in nextpnr's own analysis, are fixed by a routing detour where the sink's
setup slack takes it. They are never given a buffer: on sonata-linux the repair route after buffers cost 8 MHz of
setup.
