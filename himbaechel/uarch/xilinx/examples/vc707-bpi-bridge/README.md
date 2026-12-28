# vc707-bpi-bridge

A JTAG-to-BPI-flash bridge: two BSCANE2 user chains drive the VC707's parallel flash through bidirectional IOBUFs. VC707 (xc7vx485tffg1761-2).

A **netlist** entry: `vc707-bpi-bridge.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/vc707_bpi_bridge.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`vc707_bpi_bridge`; `vc707_bpi_bridge.xdc` is the project's XDC.
