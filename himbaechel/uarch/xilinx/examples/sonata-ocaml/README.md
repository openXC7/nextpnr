# sonata-ocaml

An OCaml 4.14 bytecode processor on the Sonata board, running its program straight from block RAM. Sonata ONE (xc7a50tcsg324-1).

A **netlist** entry: `sonata-ocaml.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/sonata_ocaml.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`ocaml_sonata`; `top.xdc` is the project's XDC.
