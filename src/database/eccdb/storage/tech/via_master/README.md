# Via Master Storage

`via_master/` stores concrete technology VIA definitions. Every ViaMaster is
one entity in the shared `TechRegistry`:

```text
Fixed ViaMaster entity
  TechViaMaster
  TechViaGeometry

Generated ViaMaster entity
  TechViaMaster
  TechViaGeometry
  TechGeneratedViaMaster
```

`TechGeneratedViaMaster` is optional; its presence distinguishes generated
VIAs from fixed VIAs. It stores the generation parameters and an optional
`TechViaRuleGenerateId`. `TechViaGeometry` stores the source geometry used by
router, DRC, extraction, and LEF export.

The bottom, CUT, and top layer clauses each directly own a `PlanarGeometry`
value containing rectangles and ordered polygons. `TechViaMasterShapeInput`
uses the same value representation, which storage validates before moving it
onto the VIA definition. The enclosing `TechViaMasterId` is the stable business
identity. Per-primitive EnTT geometry identities are not used by consumers.
