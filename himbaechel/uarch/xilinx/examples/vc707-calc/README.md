# vc707-calc

A UART calculator held in block RAM, on the VC707. VC707 (xc7vx485tffg1761-2).

A **netlist** entry: `vc707-calc.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/vc707_calc.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`top`; `top_min.xdc` is the project's XDC.
