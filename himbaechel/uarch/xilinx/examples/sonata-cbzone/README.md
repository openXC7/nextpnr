# sonata-cbzone

legend64 on the Sonata board, bare metal, running a tank game: the core, block RAM for program and data, a double-buffered framebuffer on the LCD, the joystick and the LEDs. Sonata ONE (xc7a50tcsg324-1).

A **netlist** entry: `sonata-cbzone.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/sonata_cbzone.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`legend64_sonata`; `top.xdc` is the project's XDC.
