# ECCDB differential tests

[简体中文](Differential_Testing.zh-CN.md) · [Build instructions](../BUILDING.md) · [Data sources](Data_Sources.zh-CN.md) · [Benchmarks](../benchmarks/README.md)

Use the [runner](run_tests.sh) from the ecc-tools root. Set paths in a copy of [the example configuration](test_config.example.sh) and supply it with `--config FILE`.

```bash
runner=src/database/eccdb/doc/run_tests.sh
"$runner" test diff --filter 'StructuredDesignSemanticDifferTest.*'
"$runner" test diff --filter 'OpenRoadCompleteSyntaxDifferentialTest.*'
"$runner" test irt --filter 'Wrap.*:Writeback.*'
"$runner" test idrc --filter '*'
```

The runner's diff group builds two standalone programs.

- [DEF corpus](../tests/differential/DefFullCorpusSemanticTest.cpp) checks that importing an exported DEF preserves the represented design. This checks consistency within ECCDB.
- [OpenDB differential](../tests/differential/OpenDbDesignDifferentialTest.cpp) checks the semantic comparator, SI2 output against OpenROAD golden files, and DEF semantics after OpenDB normalization. Set OPENROAD_SOURCE_DIR and either OPENDB_TCL or OPENDB_PYTHON with OPENDB_PYTHONPATH. Use ECCDB_ROUTED_LEF and ECCDB_ROUTED_DEF for a custom routed case.

The [standalone differential target](../tests/differential/CMakeLists.txt) also builds [IFP snapshot tests](../tests/differential/IfpSemanticDifferentialTest.cpp). To compare saved runs, set ECCDB_IFP_MANIFEST and ECCDB_IFP_PAIR_ROOT.

The root build supplies [iRT](../tests/adapters/irt/IrtAdapterDifferentialTest.cpp) and [iDRC](../tests/adapters/idrc/IdrcAdapterDifferentialTest.cpp) checks for geometry, connectivity, source access and writeback. For the iRT technology case, set ECCDB_TOOL_DEF and ECCDB_TOOL_LEF_LIST. List the technology LEF first, then at least one cell LEF, one absolute path per line.

The ISPD19 test10_team12 case can run even without `--large`. Exclude it with `--filter '*-*/test10_team12'` when needed. Check the logs for unavailable inputs. Use `--strict` to fail on skipped tests.
