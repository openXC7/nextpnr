# sonata-chess

The same legend64 Sonata SoC as sonata-cbzone, running a chess program. Sonata ONE (xc7a50tcsg324-1).

A **netlist** entry: `sonata-chess.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/sonata_chess.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`legend64_sonata`; `top.xdc` is the project's XDC.
