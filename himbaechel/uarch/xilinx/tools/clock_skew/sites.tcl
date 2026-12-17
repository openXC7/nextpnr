# sites.tcl PART OUTDIR: what gen.py needs to know of a 7-series part, from Vivado's device model.
#   OUTDIR/sites.txt   type, site, clock region, tile, tile ROW, tile COLUMN of every SLICEL/SLICEM, RAMB36, BUFGCTRL
#   OUTDIR/tiles.txt   every tile: name, ROW, COLUMN, type (ROW/COLUMN are prjxray's grid, nextpnr's tile x/y)
#   OUTDIR/clkpin.txt  a clock-capable package pin and an I/O standard its bank takes
#   OUTDIR/iopins.txt  bonded pins in banks of that type, for the data ports
# vivado -mode batch -source sites.tcl -tclargs xc7a50tcsg324-2 out
lassign $argv part out
file mkdir $out
set f [open $out/probe.v w]; puts $f "module probe(input a, output b); assign b = a; endmodule"; close $f
read_verilog $out/probe.v
synth_design -top probe -part $part
set o [open $out/sites.txt w]
foreach s [get_sites -filter {SITE_TYPE == SLICEL || SITE_TYPE == SLICEM || NAME =~ RAMB36_* || SITE_TYPE == BUFGCTRL}] {
    set t [get_tiles -of $s]
    set type [get_property SITE_TYPE $s]
    if {[string match RAMB36_* $s]} { set type RAMB36 }
    puts $o "$type\t$s\t[get_property CLOCK_REGION $s]\t$t\t[get_property ROW $t]\t[get_property COLUMN $t]"
}
close $o
set o [open $out/tiles.txt w]
foreach t [get_tiles] { puts $o "$t\t[get_property ROW $t]\t[get_property COLUMN $t]\t[get_property TILE_TYPE $t]" }
close $o
# a bonded multi-region clock-capable master pin; a high-performance bank takes no 3.3 V standard
set pin ""
foreach p [get_package_pins -filter {IS_CLK_CAPABLE && IS_MASTER && IS_BONDED}] {
    set b [get_iobanks -quiet -of $p]
    if {$b eq ""} continue
    set pin $p
    # BT_HIGH_PERFORMANCE banks take 1.8 V at most; BT_HIGH_RANGE banks take 3.3 V
    set std [expr {[string match *HIGH_PERF* [get_property BANK_TYPE $b]] ? "LVCMOS18" : "LVCMOS33"}]
    break
}
set o [open $out/clkpin.txt w]; puts $o "$pin $std"; close $o
set btype [get_property BANK_TYPE [get_iobanks -of $pin]]
set o [open $out/iopins.txt w]
foreach s [get_sites -filter {IS_BONDED && SITE_TYPE =~ IOB*}] {
    set p [get_package_pins -quiet -of $s]
    set b [get_iobanks -quiet -of $s]
    if {$p eq "" || $b eq "" || [get_property IS_CLK_CAPABLE $p]} continue
    if {[get_property BANK_TYPE $b] eq $btype} { puts $o $p }
}
close $o
puts "sites.tcl: [llength [get_sites -filter {SITE_TYPE == SLICEL || SITE_TYPE == SLICEM}]] slices, clock pin $pin ($std)"
