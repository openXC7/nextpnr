# vc707-ledtest

The VC707's user LEDs held at a fixed pattern: a check that the HP-bank output pads drive. VC707 (xc7vx485tffg1761-2).

A **netlist** entry: `vc707-ledtest.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/vc707_ledtest.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`vc707_ledtest`; `vc707_ledtest.xdc` is the project's XDC.
