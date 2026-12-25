# Importing Vivado's placement and routing into nextpnr-himbaechel

These tools load Vivado's placement and routing of a netlist into nextpnr-himbaechel (xilinx uarch). The result is
a baseline that the open placer and router can be measured against, and a way to find the cases where nextpnr
refuses a placement or route that Vivado finds legal. With the routes locked, nextpnr's FASM can be compared bit
for bit with Vivado's bitstream.

You need:
- nextpnr-himbaechel with the xilinx uarch from this tree, and a chipdb generated from this tree (it marks the
  import-only pips).
- RapidWright, to read Vivado's checkpoints: a placement dump (`dcp2xml`: each site's cells, bels and pin
  assignments, as XML) and a route dump (`dcp2routes`: `<net> TILE/src->TILE/dst`, one pip per line). The
  scripts below take those two formats.
- Vivado, to place and route, and to write the EDIF and the bitstream of the routed checkpoint.
- prjxray-db, for `tilegrid.json` and for decoding bitstreams.

The netlist given to nextpnr must be the one Vivado placed, as yosys JSON, so that cells can be matched by name:
either the JSON that was turned into the EDIF Vivado read (Vivado then runs no opt_design or phys_opt, and every
cell keeps its name), or a conversion of the EDIF that Vivado writes from its routed checkpoint (`write_edif`),
after which `constbits.py` gives the constant nets the form yosys uses.

Below, `design.json` is that netlist, `route.dcp` Vivado's routed checkpoint, and `route.xml` / `route.routes` its
two RapidWright dumps.

## 1. Place and route with Vivado

Any flow that ends in a routed checkpoint will do. Keep cell names stable: with the netlist's own JSON, skip
opt_design and phys_opt_design; with an EDIF written back from the checkpoint, any flow is fine.

## 2. Convert the checkpoint

Dump `route.dcp` with RapidWright to `route.xml` (sites, cells, bels, pins) and `route.routes` (the pips of each net).

## 3. Make nextpnr's input files

```
match.py        route.xml design.json route.match.preplaced [design.edf]
mkpre.py        route.match.preplaced design.json route.preplaced
vivroutes2nx.py route.routes tilegrid.json route.vroutes
ffroutethru.py  route.xml route.ffroutethru
```

- `match.py` matches Vivado's cells to the netlist's cells by name, allowing for the renaming of registers,
  LUTRAM halves and phys_opt suffixes. Given the EDIF that Vivado read, it first matches registers by the loads
  they drive: an EDIF writer may rename a slice of a wide register to `<name>_reg[<n>]` with its own numbering,
  and a guess from the name alone pinned some registers to a neighbour's bel. Use `route.xml` (from route.dcp), not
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

Add these options to the usual nextpnr command line, and leave out the hold fix (Vivado's route is already free
of hold violations):

```
-o preplaced=route.preplaced -o preplaced-share=1 -o preplaced-why=why.txt -o ff-x-share-5ff=on
-o ff-routethru-ref=route.ffroutethru
-o vivado-routes=route.vroutes -o vivado-routes-why=vr_why.txt
-o lut-pins=route.match.lutpins -o carry-di-ref=route.match.carrydi
-o lut-routethru-ref=route.match.routethru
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

## Checking the import against Vivado's bitstream

Run nextpnr with `-o vivado-routes-strength=locked`, so the router only finishes what the import left. Then compare
its FASM with Vivado's bitstream, decoded by prjxray:

```
vivado -mode batch -source /dev/stdin <<< 'open_checkpoint route.dcp; set_property BITSTREAM.GENERAL.COMPRESS FALSE [current_design]; write_bitstream -force vivado.bit'
bit2fasm.py --db-root prjxray-db/virtex7 --part xc7vx485tffg1761-2 --bitread bitread --canonical vivado.bit > vivado.fasm
fasmdiff.py vivado.fasm nextpnr.fasm diff.txt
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

## Status

Tested on xc7vx485t (VC707) with routed checkpoints from Vivado 2020.1–2021.1, the routes locked:

| Design | Refused placements | Sinks left to the router | Result |
|---|---|---|---|
| Lumiere SoC, 90 MHz | 0 | 0 of 2.25 M | boots Linux on the board, with HDMI |
| HDMI test card | 0 | 0 of 9,122 | picture on the board |
| z86 PC (two builds) | 0 | 3 and 9 | FASM written |
| sigil | 0 | 1 | FASM written |
| Sargantana (two builds) | 0 | 2 and 0 | FASM written |

nextpnr's bitstream of the 90 MHz Lumiere design differs from Vivado's in 16,623 of 19.8 M bits (11,974 set only by
Vivado, 4,649 only by nextpnr). Most are bits prjxray cannot name (LUTRAM and block RAM configuration); none of them stopped the design working.

What is not supported yet:

- Designs with Xilinx's DDR3 memory interface (MIG): its hard PHY (PHASER_IN/OUT_PHY, PHASER_REF, PHY_CONTROL,
  IN_FIFO, OUT_FIFO) has no bits in prjxray and no packer in nextpnr, so they are not in the tests above.
- `IDELAYE2_FINEDELAY` places as an IDELAYE2, but prjxray has no bit for `FINEDELAY=ADD_DLY`; nextpnr warns and
  writes it as BYPASS.
- A checkpoint with IEEE 1735 encrypted IP: Vivado will not write its netlist.
- The router still finishes the few sinks the import leaves, so they are routed differently from Vivado.

This needs prjxray-db additions for virtex7, which are not in the upstream database yet: the GTX interface delay legs
and the HCLK_CMT_L `CK_IN` pips (from the fuzz above), the GTX_COMMON `IBUFDS_GTE2_Y0.IN_USE` bit, and the
MONITOR_BOT (XADC) segbits, copied from artix7 and checked against two Vivado bitstreams.
