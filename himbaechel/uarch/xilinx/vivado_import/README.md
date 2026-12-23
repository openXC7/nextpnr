# Importing Vivado's placement and routing into nextpnr-himbaechel

These tools take Vivado's placement and routing of a netlist from synthgui's mapper and load them into
nextpnr-himbaechel (xilinx uarch). The result is a baseline that the open placer and router can be measured
against, and a way to find the cases where nextpnr refuses a placement or route that Vivado finds legal.

You need:
- nextpnr-himbaechel with the xilinx uarch from this tree. It provides `-o preplaced`, `-o vivado-routes`, `-o lut-pins`,
  `-o carry-di-ref` and `-o lut-routethru-ref`, and a chipdb generated from this tree (for the import-only pips).
- json_drc-portable (jrrk2/json_drc-portable), for the RapidWright jars `rapidwright_dcp2xml.jar` and
  `rapidwright_dcp2routes.jar` and for `tools/run_vivado_timing_late.sh`.
- Vivado 2021.1, which is only used to place, to route, and to time.
- prjxray-db `virtex7/xc7vx485t/tilegrid.json`.

The steps below use the example names of `legend64_tip75`. `B` is `build/synthgui/legend64_tip75` and
`V` is `$B/vivado_place`.

## 1. Place and route with Vivado

```
vivado -mode batch -source <synthgui>/scripts/vivado_place.tcl -tclargs $B/legend64_vc707.edf synthgui/legend64_tip75_open.xdc $V
cd $V && vivado -mode batch -source /dev/stdin <<< 'open_checkpoint place.dcp; route_design; write_checkpoint -force route.dcp'
```

`vivado_place.tcl` runs neither opt_design nor physical synthesis, so every cell keeps its mapper name.

## 2. Convert the checkpoints

Run these with `RAPIDWRIGHT_PATH=<json_drc-portable>/data`.

```
java -jar lib/rapidwright_dcp2xml.jar    $V/place.dcp $V/place.xml          # also writes place.edif
java -jar lib/rapidwright_dcp2routes.jar $V/route.dcp $V/route.routes       # "<net> TILE/src->TILE/dst" per pip
```

## 3. Make nextpnr's input files

```
match.py       $V/route.xml $B/legend64_vc707.json $V/route.match.preplaced $B/legend64_vc707.edf
mkpre.py       $V/route.match.preplaced $B/legend64_vc707.json $V/route.preplaced
vivroutes2nx.py $V/route.routes tilegrid.json $V/route.vroutes
ffroutethru.py $V/route.xml $V/route.ffroutethru     # from dcp2xml of route.dcp
```

- `match.py` matches Vivado's cells to the netlist's cells by name, allowing for the renaming of registers,
  LUTRAM halves and phys_opt suffixes. Given the EDIF that Vivado read, it first matches registers by the loads
  they drive. The mapper's EDIF renames a slice of a wide register to `<name>_reg[<n>]` with its own numbering, and
  a guess from the name alone pinned some registers to a neighbour's bel. Use `route.xml` (from route.dcp), not
  `place.xml`: Vivado's router reassigns LUT pins, and `lut-pins` needs the final assignment. It writes:
  - `<out>`: one `<cell>\t<site>/<bel>` line per matched cell.
  - `<out base>.routethru`: the LUT route-throughs, `<cell>\t<D|S[k]|DI[k]>\t<site>/<bel>\t<pin>`: a flip-flop's D
    or a carry input that Vivado feeds through a LUT, and the LUT pin it uses.
  - `<out base>.carrydi`: each carry stage's DI source, `<carry>\t<stage>\t<X|O5>` (the bypass pin or the 5LUT).
  - `<out base>.lutpins`: Vivado's pin assignment for each LUT, `<cell>\t<site>/<bel>\tI0:A2 I1:A3 ...`.

  The side files are named after `<out>`. Give `<out>` a name of its own so that `mkpre.py`'s output is not
  overwritten.
- `mkpre.py` keeps the SLICE, RAMB36 and DSP48 places, only where the bel suits the cell's type, and the global
  clock buffers, MMCMs and PLLs on Vivado's sites. The I/O and the I/O logic are left to nextpnr's packer and the
  XDC, which give them the same sites.
- `ffroutethru.py` lists the main flip-flops that Vivado uses as route-throughs. When a position's output mux is
  taken, Vivado passes a signal through a flip-flop held transparent: the slice is in latch mode with CLKINV set, and
  the clock pin is left at its idle 0. It does this for a 5LUT's O5 beside an F7 on AMUX, and for a carry's top sum
  beside the carry-out on DMUX. Each line is `<site>/<bel>\t<mux input>`.
- `vivroutes2nx.py` renames the pips to nextpnr's `X<grid_x>Y<grid_y>/<dst>/<src>` form. Vivado's EDIF renames most
  nets, so nextpnr identifies each net by what its route connects, not by its name.

## 4. Place and route with nextpnr, from Vivado's result

Add these options to the usual nextpnr command line (see `$B/vviv3/nextpnr.sh`), and leave out the hold fix
(Vivado's route is already free of hold violations):

```
-o preplaced=$V/route.preplaced -o preplaced-share=1 -o preplaced-why=why.txt -o ff-x-share-5ff=on
-o ff-routethru-ref=$V/route.ffroutethru
-o vivado-routes=$V/route.vroutes -o vivado-routes-why=vr_why.txt
-o lut-pins=$V/route.match.lutpins -o carry-di-ref=$V/route.match.carrydi
-o lut-routethru-ref=$V/route.match.routethru
```

- `ff-routethru-ref` puts a route-through cell (a transparent latch, timed as a wire from D to Q) on each of
  Vivado's flip-flop route-throughs. Where Vivado passes a carry's top sum through the DFF, the packer ends the
  chain on the CO pin rather than adding a feed-out stage.
- With `preplaced-share`, the packer also follows the reference in three places:
  - An S LUT that Vivado placed outside the carry's position gets a one-input feed-through in that position, not a
    copy. This leaves the 5LUT free, as in Vivado.
  - A DI LUT that Vivado placed in the position's 5LUT stays there.
  - A flip-flop whose X pin is taken, the main FF or the 5FF, may take its D through the position's idle 5LUT.
- `lut-pins` moves each LUT's logical inputs onto the physical pins Vivado used. Without it, a route that Vivado
  ends on A6 cannot be matched, because the chipdb has no LUT permutation pip into or out of A6.
- `carry-di-ref` gives each carry stage Vivado's DI source: the bypass pin, or a LUT in the stage's 5LUT.
- `lut-routethru-ref` creates the LUT route-throughs Vivado has, on its bel and its pin: a flip-flop's 5LUT or 6LUT
  pass, and the feed-through LUT of a carry's S or DI. After `lut-pins`, the LUTs it did not pin (the packer's own)
  are fitted around those it did, each input on its partner's pin for the same net, else on Vivado's
  route-through pin, and a fractured pair keeps A6 high.
- `vivado-routes` binds each Vivado route to the net whose driver and loads it connects. It bridges the
  site-wire gaps with a short search, prunes branches that reach no sink, and leaves the rest to router2. It
  logs a summary of nets, pips, roots and sinks.
  - A load on the output of one of the packer's one-input LUTs counts as a load of that LUT's input net, since in
    Vivado the signal went through the LUT as a route-through.
  - The clocks `route_clocks` routed give way to Vivado's routes. A clock whose Vivado route stops short of a sink
    gets its own route back.
  - Some pips are only for the import (`PIP_CFG_IMPORT_ONLY` in the chipdb): the block RAM address cascade
    (`CASCIN*_ADDR`) and two clock-network entries (`CLK_HROW_CK_INT`, `CLK_BUFG_R_FBG_OUT`). They have bits in
    prjxray, but router2 misused them, so the router may not take one.
  - The DI1 muxes' write-data legs (`ADI1MUX <- BDI1`, `BDI1MUX <- DI`, `CDI1MUX <- DI`) can be used only into a
    LUTRAM.
- `vivado-routes-strength` sets how firmly the routes are bound:
  - `strong` (the default) hands the routes to router2 as a starting point, and router2 may rip them up.
  - `locked` keeps them fixed.
- `vivado-routes-why` lists the routes that matched no net, with their roots, the drivers found for them and
  those drivers' load votes. Setting the environment variable `NPNR_VR_DBG=<net>` dumps the wires around one net.

## What is still not imported (Lumiere GPU system, VC707)

Of 2,084,216 sinks, 512,624 are on Vivado's route and 1,571,564 are joined by the short search. 28 are left to the
router. 13,477 of Vivado's 6,755,009 pips have no counterpart:
- the CLB `xMUX <- x` and `DMUX <- COUT` pseudo-pips: prjxray's hints, covered by the site routing.
- GTX `IMUX_DELAY -> IMUX_OUT` (the TXDATA input delay) and `HCLK_CMT_MUX_CLK -> CK_IN` (a GTX clock into the
  HROW): prjxray had no bits for either, so they were unavailable. The differential fuzz below found them.
- 7 slice LUT input sinks.

## Checking the import against Vivado's bitstream

Run nextpnr with `-o vivado-routes-strength=locked`, so the router only finishes what the import left. Then compare
its FASM with Vivado's bitstream, decoded by prjxray:

```
vivado -mode batch -source /dev/stdin <<< 'open_checkpoint route.dcp; set_property BITSTREAM.GENERAL.COMPRESS FALSE [current_design]; write_bitstream -force vivado.bit'
bit2fasm.py --db-root prjxray-db/virtex7 --part xc7vx485tffg1761-2 --bitread bitread --canonical vivado.bit > vivado.fasm
fasmdiff.py vivado.fasm chip_top.fasm diff.txt
```

`fasmdiff.py` expands both into single-bit features and counts the differences by tile type and feature kind.

## Finding the bits of a pip prjxray lacks (a differential fuzz of Vivado's own route)

When Vivado's route uses a pip with no bits in prjxray, nextpnr cannot reproduce it. `vivado-routes-why` lists such
pips as `collide ... unavailable` lines. The route that uses them is also the design you need to fuzz them:

1. `fuzz.tcl` opens the checkpoint once. It reroutes one of the listed nets at a time by editing its ROUTE string,
   and writes a bitstream after each step. Vivado refuses a bitstream with any net unrouted, and that check cannot
   be turned off, so each step must reroute the net rather than unroute it. The script handles two cases:
   - a GTX TXDATA input without its `IMUX_DELAY` node, so it takes the direct leg;
   - a GTX clock moved through each `HCLK_CMT_CK_IN` in turn.

   Add cases for other pips in the same way.
2. `diffsteps.sh` dumps each step with bitread and diffs it with the step before.
3. `bitdiff.py` names each changed bit by tile and segbit, for every tile whose frames hold it.
4. `fuzz2segbits.py` writes the segbits lines. It stops if a pip comes out with different bits in two places.

Check the result by decoding Vivado's bitstream again with the new database: the pip's bits should no longer be
unknown. This is how the GTX interface delay legs and the HCLK_CMT_L `CK_IN <- MUX_CLK` pips were added to
prjxray-db.

## 5. Time the result with Vivado

```
source /opt/Xilinx/Vivado/2021.1/settings64.sh
TILEGRID=tilegrid.json bash <json_drc-portable>/tools/run_vivado_timing_late.sh \
    $B/vviv3/legend64_vc707_routed.json $B/vviv3/legend64_vc707.fasm $B/legend64_vc707.json legend64_vc707 \
    synthgui/legend64_tip75_timing.xdc $B/vtime/vviv3
```

The core clock is the line `CLOCK u_litedram.main_clkout1` (clk_sys). The `_late` script runs
report_route_status last: on these checkpoints it can crash Vivado after the timing has been written.

## Results so far (legend64_tip75, clk_sys, 75 MHz target)

| route | nextpnr Fmax | Vivado's timing of the same route |
|---|---|---|
| Vivado alone | - | 76.9 MHz |
| Vivado placement, nextpnr route (vimpjc) | 58.05 MHz | 61.9 MHz |
| Vivado placement and routes, strong (vviv) | 52.03 MHz | 59.1 MHz |

Before lut-pins, the import bound 60,804 nets and 1.07 M pips. 5,094 routes found no net, and 15,269 of 293,279
sinks were left to the router. In the final vviv route, 68% of the pips were Vivado's.
