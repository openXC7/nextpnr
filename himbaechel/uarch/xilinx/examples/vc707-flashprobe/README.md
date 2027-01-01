# vc707-flashprobe

A static probe of the VC707's BPI flash: an asynchronous array read held on the pins, shown on the LEDs. VC707 (xc7vx485tffg1761-2).

A **netlist** entry: `vc707-flashprobe.json.gz` is synthgui's own synthesis (its Verilator front end
and Xilinx mapper, openXC7/synthgui) of the project `projects/vc707_flashprobe.json`, made
2026-12-22: the netlist synthgui's CI places and routes for that project. Top module
`vc707_flashprobe`; `vc707_flashprobe.xdc` is the project's XDC.
