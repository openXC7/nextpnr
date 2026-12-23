# Differential fuzz on Vivado's own route of the Lumiere GPU system, for the pips prjxray has no bits for.
# Each step re-routes one net by editing its ROUTE string and writes a bitstream; consecutive bitstreams differ
# in that net's changed pips only.
#   steps 1..19: a GTX TXDATA net without its IMUX_DELAY node (the direct IMUX -> IMUX_OUT leg)
#   then: each GTX clock through HCLK_CMT_CK_IN0..13 in turn (MUX_CLK_5 / MUX_CLK_7 -> CK_INn)
#   vivado -mode batch -source fuzz.tcl -tclargs <route.dcp> <nets.txt>
# <nets.txt>: one Vivado net per line, those on the pips to fuzz (vivado-routes-why's "collide" lines name them).
open_checkpoint [lindex $argv 0]
set_property BITSTREAM.GENERAL.COMPRESS FALSE [current_design]
set out [open steps.txt w]
set k 0
proc reroute {net route} {
    set old [get_property ROUTE $net]
    route_design -unroute -nets $net
    if {[catch {set_property ROUTE $route $net} err] || [get_property ROUTE_STATUS $net] ne "ROUTED"} {
        route_design -unroute -nets $net
        set_property ROUTE $old $net
        return 0
    }
    return 1
}
proc step {what} {
    global k out
    incr k
    puts $out "$k\t$what"
    flush $out
    write_bitstream -force -no_partial_bitfile [format "step%02d.bit" $k]
}
set f [open [lindex $argv 1] r]
set nets [split [string trim [read $f]] "\n"]
close $f
foreach n $nets {
    set net [get_nets $n]
    set r [get_property ROUTE $net]
    if {[regexp {GTXE2_INT_INTERFACE_IMUX_DELAY(\d+)} $r -> i]} {
        set r2 [regsub " GTXE2_INT_INTERFACE_IMUX_DELAY$i " $r " "]
        set pips [get_pips -of_objects $net -filter {NAME =~ *GTX*INT_INTERFACE*}]
        if {[reroute $net $r2]} { step "$n\tno IMUX_DELAY$i\twas: [join $pips { }]" } else { puts $out "-\t$n\tdirect leg refused" }
    }
}
foreach n $nets {
    set net [get_nets $n]
    set r [get_property ROUTE $net]
    if {![regexp {HCLK_CMT_CK_IN(\d+)} $r -> i0]} continue
    set base $r
    for {set i 0} {$i < 14} {incr i} {
        if {$i == $i0} continue
        set r2 [regsub "HCLK_CMT_CK_IN$i0 " $base "HCLK_CMT_CK_IN$i "]
        if {[reroute $net $r2]} {
            set pips [get_pips -of_objects $net -filter {NAME =~ *HCLK_CMT* || NAME =~ *CLK_HROW*}]
            step "$n\tCK_IN$i\tnow: [join $pips { }]"
        } else { puts $out "-\t$n\tCK_IN$i refused"; flush $out }
    }
}
close $out
