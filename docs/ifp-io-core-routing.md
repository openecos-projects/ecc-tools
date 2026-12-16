# IO-core power routing policy

The dedicated `PDNGenerator::buildIOCoreConnect()` connector permits only
straight `IOWIRE` paths: collinear same-layer `direct_extension`, OpenROAD
`PadDirectConnectionStraps`-style preferred-direction `cross_layer_bridge`
landing a legal via stack onto an orthogonal core stripe, and fallback
same-layer `straight_bridge`. Manhattan bends, same-layer detours and
layer-change detours remain disabled; there is no configuration switch to
re-enable bends.

When `io_core_connect.pin_layers` is omitted, all core-facing routing layers on
the IO power cell pin are eligible so preferred-direction pin layers (such as
horizontal `MET3` on Left/Right pads) can bridge under opposite-net core stripes
onto same-net vertical stripes without a core ring. On Core-perimeter sides of
placed macros where `macro_placement_halo` leaves less than a stripe pitch to
the Core boundary and no macro lies closer to that boundary, PG stripe keepout
falls back to `macro_routing_halo` so perimeter supply channels stay open while
interior macro-to-macro `macro_placement_halo` corridors remain blocked.

The restriction applies to the IO power pin selected by the IO-cell definition.
It does not change the separate macro-PG connector or ordinary signal routing.
Existing width, grid, obstacle, spacing and contact checks still apply.

Use the existing strict configuration for chip-level verification:

```json
"io_core_connect": {"enable": true, "fail_on_unresolved": true}
```

Blocked, misaligned or out-of-core pads without a legal straight connection
remain unresolved in `pdn_generator/io_core_connect.rpt`. Strict mode fails
instead of falling back to a bend. Setting `fail_on_unresolved=false` does not
waive the separate PLOC requirement for a connected IO power cell on each
selected supply net. An all-unconnected supply still prevents PLOC export.

The report records `policy=straight` and `outside_core_range` independently;
an out-of-core pad does not mean a Manhattan route was generated. A successful
connection report is not a DRC pass. Re-enabling non-straight candidates needs
both physical connectivity and corner/adjacent-via DRC validation.

`test_ifp_pdn_generator` exercises legal straight extensions/bridges and the
blocked, offset and out-of-core cases. It checks emitted geometry and unresolved
reports, including strict-connectivity and downstream PLOC failure behavior.
