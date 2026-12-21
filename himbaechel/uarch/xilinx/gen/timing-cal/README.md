# Timing calibration files for `xilinx_gen.py --timing-cal`

    python3 gen/xilinx_gen.py --xray <prjxray-db>/virtex7 --device xc7vx485t \
        --timing-cal gen/timing-cal/xc7vx485t-2.slow.cal.json --bba chipdb-xc7vx485t.bba

Without `--timing-cal`, the generator's output is unchanged.

## Schema (all delays in ps)

| key | form | meaning |
|---|---|---|
| `classes` | `{class: {rise: f, fall: f}}` | a factor on nextpnr's delay (pip intrinsic delay, pip output resistance, node resistance) for pips into wires of that class: `sgl dbl quad hex lvb lv lh` (see `cal_wire_class` in `xilinx_gen.py`) |
| `per_use` | `{class: {rise: ps, fall: ps}}` | a fixed delay for pips into that class (`fan`, `byp`), which prjxray prices at about 0 ps |
| `lut_pin` | `{A1..A6: {rise: ps, fall: ps}}` | the cost of a LUT stage entered on that physical pin, beyond its IMUX pip (timing classes `LUTPIN<j>`, and `LUTRT<j>` for route-throughs) |
| `lut_stage_overhead` | ps | what nextpnr already prices in every stage outside the fitted classes (site stub, CLB pips), subtracted from `lut_pin` |
| `dsp48e1` | `{"<src>-><dst>": [min, max], "add:<src>-><dst>": ..., "clk->P", "preg_setup", "preg_hold"}` | DSP48E1 arcs per pair of buses, for the multiplier and (with `add:`) for USE_MULT=NONE. Without this key the DSP has no arcs, as before |
| `clk_q` | `[min, max]` | the flip-flop's clock to Q, in place of the stub |
| `setup`, `hold` | `{D, CE, SR, WE, DI, WA: [min, max]}` | flip-flop (D, CE, SR) and LUT-RAM (WE, DI, WA) setup and hold, in place of the stubs |
| `bram` | `{setup, hold: {ADDR, WE, EN, RST, DI_WF, DI_RF, DI_NC: [min, max]}, clk_q: {DO: [min, max]}}` | block RAM setup, hold (DI by WRITE_MODE) and clock to DO, in place of the SDF and Vivado-hold figures |
| `site_zero` | `true` | slice-internal pips that Vivado times at 0 cost 0 instead of the 20 ps stub: COUTUSED (the carry chain's link to the next slice) and the flip-flop input muxes `[A-D]5?FFMUX` fed from inside the slice (not from the AX-DX bypass) |

nextpnr times one value per pip: max takes the fall figure and min the rise figure. Keys the generator does not know (`units`, `source`, `sources`, `note`, `*_note`) are ignored.

## xc7vx485t-2.slow.cal.json

This is the VC707 (xc7vx485t-2). It is the 2026-11-09 fit of nextpnr's pip delays to silicon measurements on hand-routed windows, rescaled to Vivado's slow corner (max) and fast corner (min). The rescaling was done against Vivado's endpoint timing of a nextpnr route imported with json2dcp (legend64, all 34,778 endpoints matched by placement). After the rescaling, nextpnr's delays are 1.02 times Vivado's slow corner overall (0.95 to 1.12 for 10% to 90% of endpoints), and the worst paths are 17.98 ns in nextpnr against 18.28 ns in Vivado. The `source` and `note` fields give the history.

In the `dsp48e1` table only A->P and B->P are read off Vivado; the other entries are estimates from the -2 data sheet's ratios. These are typical delays of one part, for steering place and route, not for timing sign-off.

**Not fitted again (2026-12-10).** Like the first fit of the xc7a50t-1 file below, this one was made against the STA of the time: no load term in the reported delays, and a node's resistance and capacitance read in each other's place. With both fixed, its `classes`, `per_use` and `lut_pin` over-correct, as the xc7a50t-1 entries did before they were fitted again: a chipdb built with this file reports longer delays and a lower Fmax than it did. Fitting it again takes Vivado's interconnect delay per connection on a route of an xc7vx485t-2 (step 1 of the method below), on a Vivado licensed for that part.

## xc7a50t-1.slow.cal.json

This is the Artix-7 xc7a50t-1 (Sonata board). The aim is consistency: on the same routed design, nextpnr's post-route STA should report what Vivado's slow corner reports for the json2dcp conversion of that route, endpoint by endpoint and above all on the worst path. Where the two cannot agree exactly, nextpnr comes out slightly high, never low. Setup, hold and clock-to-out stay at Vivado's library or measured values; only the routing parameters are fitted, so this is not margin added on top.

    python3 gen/xilinx_gen.py --xray <prjxray-db>/artix7 --device xc7a50t \
        --timing-cal gen/timing-cal/xc7a50t-1.slow.cal.json --bba chipdb-xc7a50t.bba

**Method.**
1. A non-negative least-squares fit on the per-connection decomposition (perturbation re-times; 129,682 connections) gives the shape: the 7 wire-class factors, FAN/BYP, and the LUT pin costs A1-A6.
2. An endpoint-level LP fits two scales. Its loss is an asymmetric L1 on nextpnr/Vivado - 1 (tau 0.8). The 20 worst Vivado endpoints of each fitted route must lie in [1.00, 1.03].
3. Fitted routes: A, nextpnr's own route of legend64; B, Vivado's own route imported (lower bound only); F1, a fresh static-placer route. H and sw_static are held out.

The Vivado references come from json2dcp with a fix for dual-exit nets. Without it, json2dcp writes a LUT output that leaves the slice through both the direct pin and the xMUX pin with two source pins, and Vivado times every sink of such a net as *estimated*, which is optimistic.

Each entry's source (measured, Vivado library, prjxray SDF or estimated) is in the file's `sources` key.

**Validation.** Ratio = nextpnr / Vivado slow corner, endpoints matched by placement, paths over 6 ns.

| route | median | p2 | p98 | worst path, nextpnr / Vivado (ns) | Fmax, nextpnr / Vivado |
|---|---|---|---|---|---|
| A (fitted) | 1.020 | 0.935 | 1.105 | 35.85 / 34.95 = 1.026 | 27.90 / 28.61 MHz |
| H (held out) | 1.026 | 0.911 | 1.149 | 42.75 / 39.81 = 1.074 | 23.39 / 25.12 MHz |
| sw_static (held out) | 1.014 | 0.952 | 1.138 | 39.88 / 39.06 = 1.021 | 25.08 / 25.60 MHz |
| new static-placer P&R with this chipdb | 1.014 | 0.938 | 1.077 | 39.46 / 37.75 = 1.045 | 25.34 / 26.49 MHz |
| B, Vivado's route imported (lower bound) | 1.072 | 0.986 | 1.242 | 23.56 / 19.81 = 1.189 | 42.44 / 50.48 MHz |

On every route, the worst endpoint is the same in both tools.

- H's 1.074 is the tail of the per-connection error on four long vertical nets through a combinational DSP multiplier. The DSP arcs themselves match Vivado's routed figures (A->P 4.05 ns).
- The fast-corner (rise, min) figures of the wire classes, LUT pins and FAN/BYP are estimated from the VC707 ratio. They are not measured.

As with the VC707 file, these are typical delays of one part, for steering place and route, not for timing sign-off.

**Routing entries fitted again (2026-12-10).** The method and the table above are those of the first fit, made against the STA of the time: no load term in the reported delays, and a node's resistance and capacitance read in each other's place. With both fixed, those `classes`, `per_use` and `lut_pin` over-correct. They were fitted again by step 1 alone (least squares with no negative coefficient on the per-connection decomposition), against Vivado 2026.1's interconnect delay per connection on Vivado's own route of a two-core picorv32 on xc7a50tfgg484-1 (20,394 connections). Step 2 needs json2dcp conversions of nextpnr's routes and was not repeated; the other entries are untouched.

Per connection, nextpnr against Vivado's interconnect delay (the LUT's own arc, which `lut_pin` carries on the pip into the LUT, taken off):

| route | earlier entries | fitted again |
|---|---|---|
| xc7a50tfgg484-1 (fitted) | 340 ps RMS, +265 ps, 24% | 35 ps RMS, +6 ps, 3.7% |
| xc7a50tcsg324 timed as a -1 (held out) | 347 ps RMS, +278 ps, 25% | 36 ps RMS, +8 ps, 3.9% |

The wire classes come back to about 1: `sgl` 1.31 to 1.00, `dbl` 1.33 to 1.00, `quad` 1.45 to 1.02, `hex` 1.32 to 1.01.
