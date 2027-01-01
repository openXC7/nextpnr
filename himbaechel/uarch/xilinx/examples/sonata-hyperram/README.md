# sonata-hyperram

An 8 MB test of the Sonata board's HyperRAM, with results on the LCD. Sonata ONE (xc7a50tcsg324-1).

A **netlist** entry: `sonata-hyperram.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/sonata_hyperram.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`top`; `top.xdc` is the project's XDC.
