# iLVS: Layout Versus Netlist Checking

iLVS checks post-route layout-versus-netlist consistency after routing and
DRC. The active implementation compares value-owned netlist and DEF views,
checks routing and power connectivity, and writes RPT and JSON reports. The
previous implementation is retained under `src/operation/refactor/iLVS` and
is not part of the default build.

The active Tcl lifecycle is:

```tcl
init_lvs ?-temp_directory_path <directory>? ?-thread_number <integer>?
run_lvs
destroy_lvs
```

`run_lvs` executes EntityChecker, RoutingChecker, PDNChecker, and
LVSReporter in that order. The compared views are independent: the netlist
view is the reference netlist loaded with `lvs_verilog_init` (`addVerilog`)
and the DEF view is the layout loaded with `def_init`. EntityChecker reports
IO, instance, and net-terminal differences between the two; a run with only
one shared view is refused, because comparing a view against itself would
report clean without checking anything.
