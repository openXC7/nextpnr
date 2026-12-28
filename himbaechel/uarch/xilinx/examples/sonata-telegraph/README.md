# sonata-telegraph

A bit-banged 8N1 UART that repeats the string `JRRK`, on the Sonata board. Sonata ONE (xc7a50tcsg324-1).

A **netlist** entry: `sonata-telegraph.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/sonata_telegraph.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`top`; `top.xdc` is the project's XDC.
