# Signoff capacitance extraction

## Generate a library

Run the Tcl command once for each process stack.

```tcl
captab_gen -itf nominal.itf -out nominal.captab
```

The defaults are `-mode signoff -preset compact -compress 1`. Use `-preset fast`
for small test fixtures or `-preset accurate` for denser sampling. Use
`-compress 0` to inspect a raw binary. Both modes require an explicit `-out`.
The separate `-mode preroute` generator writes OpenCapTab text.

## Configure a corner

```json
{
  "name": "nominal",
  "temperature": [25, 85],
  "process_file": "nominal.itf",
  "captab_file": "nominal.captab"
}
```

Put this object in the configuration's `corners` array. Paths are relative to
the configuration file. The library uses process layer names. The layer map
binds design names at extraction time.

`DataManager` reads each canonical table path once and shares the immutable
library across temperatures. It checks every corner against the ITF conductor
and dielectric geometry, capacitive etch and geometry scale, including when
another corner already loaded that file.

The reader detects gzip by signature regardless of the filename. The 16-byte
zero-padded `IRCX_CAPTAB` identifier is immediately followed by the lateral
window in micrometers, encoded as a little-endian double. The reader checks
CRC32 and complete tensor coverage. Regenerate incompatible libraries from
their ITFs. The builder and reader use the response definitions in
`source/cap_table/signoff/CapLibrary.cpp`.

## Extraction

1. Build a shared topology from the union of route and via metal, excluding
   standard-cell pin overlaps. Index the nearest lateral neighbors and
   cross-layer geometry.
2. Apply each corner's scale and capacitive etch. Evaluate isolated wires,
   lateral neighbors, adjacent finite conductors, screened coupling across
   two to four routing layers and via capacitance.
3. For each cross-layer observation between different signal nets, subtract
   half the locally shielded coupling from the observing wire's ground and
   clamp it to zero. A wire that does not observe the pair incurs no debit.
4. Reconcile coupling independently of available ground. For a pair observed
   from both sides, average the directional totals and apply both lateral
   shields. For a one-sided pair, use the locally shielded total.
