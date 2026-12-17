# vivado.tcl PART OUTDIR: synthesise gen.py's design, place it where gen.py says, route it, and dump
#   OUTDIR/routed.dcp
#   OUTDIR/clock_net_delays.tsv   BUFG -> every clock pin: FAST_MIN FAST_MAX SLOW_MIN SLOW_MAX (ps)
#   OUTDIR/clock_pins.tsv         clock pin, site, clock region, tile, ROW, COLUMN, cell type
#   OUTDIR/{hold,setup}_{Fast,Slow}.tsv   one path into every endpoint, each corner alone
# vivado -mode batch -source vivado.tcl -tclargs xc7a50tcsg324-2 out
lassign $argv part out
read_verilog $out/top.v
synth_design -top top -part $part -flatten_hierarchy full
read_xdc $out/top.xdc
# the BUFGs on the far half of the die from the pin are not on a dedicated route; nothing measured depends on it
set_property CLOCK_DEDICATED_ROUTE FALSE [get_nets clk_ibuf]
set_false_path -from [get_ports din]
set_false_path -to [get_ports dout*]
source $out/place.tcl
place_design
route_design
write_checkpoint -force $out/routed.dcp
report_route_status -file $out/route_status.rpt

set clknets [get_nets -filter {NAME =~ clk? || NAME =~ clk??}]
set o [open $out/clock_net_delays.tsv w]
puts $o "net\tpin\tFAST_MIN\tFAST_MAX\tSLOW_MIN\tSLOW_MAX"
foreach n $clknets {
    foreach d [get_net_delays -of_objects $n] {
        puts $o "$n\t[get_property TO_PIN $d]\t[get_property FAST_MIN $d]\t[get_property FAST_MAX $d]\t[get_property SLOW_MIN $d]\t[get_property SLOW_MAX $d]"
    }
}
close $o
set o [open $out/clock_pins.tsv w]
foreach p [get_pins -of $clknets -filter {DIRECTION == IN}] {
    set c [get_cells -of $p]
    set s [get_sites -of $c]
    set t [get_tiles -of $s]
    puts $o "$p\t$s\t[get_property CLOCK_REGION $s]\t$t\t[get_property ROW $t]\t[get_property COLUMN $t]\t[get_property REF_NAME $c]"
}
close $o

proc dump_paths {file args} {
    set ps [get_timing_paths {*}$args -max_paths 1000000 -nworst 1 -unique_pins]
    set props {STARTPOINT_PIN ENDPOINT_PIN SLACK DATAPATH_DELAY STARTPOINT_CLOCK_DELAY ENDPOINT_CLOCK_DELAY
               CLOCK_PESSIMISM SKEW REQUIREMENT}
    set o [open $file w]
    puts $o [join $props \t]
    foreach p $ps {
        set row {}
        foreach q $props { lappend row [get_property $q $p] }
        puts $o [join $row \t]
    }
    close $o
}
foreach corner {Fast Slow} other {Slow Fast} {
    config_timing_corners -corner $corner -delay_type min_max
    config_timing_corners -corner $other -delay_type none
    dump_paths $out/hold_$corner.tsv -hold
    dump_paths $out/setup_$corner.tsv -setup
}
puts "vivado.tcl: done"
