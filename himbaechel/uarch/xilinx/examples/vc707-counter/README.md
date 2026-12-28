# vc707-counter

A bit-banged 8N1 transmitter that repeats `JRRK` at 115200 baud on the VC707's UART. VC707 (xc7vx485tffg1761-2).

A **netlist** entry: `vc707-counter.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/counter.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`top`; `top.xdc` is the project's XDC.
