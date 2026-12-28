# vc707-bramtest

A block RAM test reporting over the VC707's UART. VC707 (xc7vx485tffg1761-2).

A **netlist** entry: `vc707-bramtest.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/vc707_bramtest.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`vc707_bramtest`; `vc707_bramtest_open.xdc` is the project's XDC.
