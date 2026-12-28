# sonata-romlinux

The VC707 LiteX Linux-from-ROM SoC retargeted to the Sonata board, with its ROM and RAM outside the FPGA. Sonata ONE (xc7a50tcsg324-1).

A **netlist** entry: `sonata-romlinux.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/sonata_romlinux.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`gen_soc`; `gen_soc.xdc` is the project's XDC.
