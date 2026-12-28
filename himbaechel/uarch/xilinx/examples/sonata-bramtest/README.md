# sonata-bramtest

A block RAM write-then-read-back check, reporting on the Sonata board's LCD. Sonata ONE (xc7a50tcsg324-1).

A **netlist** entry: `sonata-bramtest.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/sonata_bramtest.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`top`; `top.xdc` is the project's XDC.
