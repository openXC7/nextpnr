# sonata-cdc6000

The simple CDC 6000 core on the Sonata board. Sonata ONE (xc7a50tcsg324-1).

A **netlist** entry: `sonata-cdc6000.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/sonata_cdc6000.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`sonata_cdc_top`; `top.xdc` is the project's XDC.
