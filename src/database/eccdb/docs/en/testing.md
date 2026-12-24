# EccDB testing and verification

[Architecture](index.md) · [C++ integration](guide.md) · [API reference](api.md) · **Testing** · [Performance](performance.md) · [简体中文](../zh-CN/testing.md)

The default regression uses inline inputs and bundled fixtures. Separate groups cover complete process libraries, contest designs and live OpenDB comparisons. The runner configures, builds, selects cases and summarizes results. It does not download data or install tools.

## 1. Local regression and test groups

Run the commands from the repository root to check prerequisites, run the default suite and select only route motifs. In addition to the [build dependencies](guide.md), the runner requires Bash 4+, Python 3, GoogleTest and CTest 3.21 or later.

```bash
runner=src/database/eccdb/tests/tools/run_tests.sh
"$runner" doctor
"$runner" test
"$runner" test bundled --filter 'RouteMotif'
```

| Group | Selection and dependencies | Build tree |
| --- | --- | --- |
| `local` | `eccdb_core` and `eccdb_bundled`, no external data | Local |
| `bundled` | `eccdb_bundled` only | Local |
| `live-bundled` | `eccdb_live_bundled`, bundled inputs with live OpenDB | Local |
| `live` | `eccdb_live`, also needs OpenROAD data and `ECCDB_ROUTED_LEF` / `ECCDB_ROUTED_DEF` for a complete run | Local |
| `external` | `eccdb_external`, GCD, saved iFP pairs and optional tool readback | External |
| `large` | `eccdb_large`, full libraries, designs and ISPD cases | External |
| `stress` | `eccdb_stress`, generated million-scale cases | Local |
| `host` | `eccdb_host`, permissions, extended attributes and ACLs | Local |

Local and external tests use `build/eccdb-local` and `build/eccdb-differential` respectively. Override the paths with `ECCDB_LOCAL_BUILD` and `ECCDB_DIFF_BUILD`. The `live-bundled` group is a subset of `live`, and `eccdb_differential` spans groups. Deduplicate by case when combining counts.

## 2. Differential testing

DEF import and export tests compare design contents. Net `link` can have two pins before and after export and still be miswired. Check that the pins are `u0/X` and `u1/A`, then compare routing layers, coordinates and vias. The three methods differ in their reference data:

| Method | Comparison | Scope |
| --- | --- | --- |
| Round trip | EccDB import of the original DEF and reimport of the exported DEF | Data lost or changed on export |
| Frozen reference | Imported results and reviewed `golden` files in the repository | Offline checks independent of installed tool versions |
| Live comparison | One OpenDB version reads both the original and EccDB-exported DEF | Agreement between implementations |

These commands run offline and live comparisons on the same two-gate fixture. Live cases require OpenDB Python bindings or `OPENDB_TCL`. Tests run OpenDB separately; it is not linked into EccDB.

```bash
"$runner" test bundled --filter '^BundledTech/MiniCellTest'
"$runner" doctor live-bundled
"$runner" test live-bundled --filter '^BundledTech/MiniCellTest'
```

If only the frozen comparison fails, check the [catalog](../../tests/fixtures/catalog.json), tool version and comparison settings before considering reference changes. If both fail, follow the first differing instance or net through the original DEF, exported DEF and [field comparison](../../tests/differential/StructuredDesignSemanticDiffer.h). These checks do not replace physical design rule verification.

## 3. Configuration, selection and results

For external data, copy the [configuration template](../../tests/tools/test_config.example.sh) outside the repository, set absolute paths and run `"$runner" --config /path/to/config.sh test live-bundled`. Command-line options override the configuration file, which overrides inherited environment variables. `"$runner" env` reports the effective configuration. Use a fresh build tree when switching compilers.

`list` reads an existing build. Both `list` and `test` accept CTest regular expressions with `--filter`. The following example selects ISPD18 test1 but excludes test10. Without filtering, the large group includes ISPD19 test10. Use `--no-build` only with current binaries.

```bash
"$runner" build large
"$runner" list large
"$runner" test large --no-build --filter '^Ispd18/.*/test1( |$)'
```

The legacy `unit`, `io`, `binary`, `diff`, `irt` and `idrc` groups use GoogleTest patterns and do not support `list`. The `diff` group does not filter by size, and `--large` controls only some ISPD cases. The `irt` and `idrc` adapters require the root build. The legacy `all` combines those targets and is not the default suite.

The default suite and groups in the table fail on failed, skipped or empty selections. Legacy targets report skips separately unless `--strict` is set. Each run receives a separate directory with `commands.sh`, numbered logs, XML details and `summary.json`. Set the parent directory with `--output`.

When running CTest directly, anchor the labels to avoid matching live cases by substring. These commands run the built local suite and check the test tools separately. `--no-tests=error` catches empty selections but not skips. Review the [classification rules](../../tests/CTestTiers.cmake.in) when adding cases.

```bash
ctest --test-dir build/eccdb-local -L '^eccdb_(core|bundled)$' --no-tests=error --output-on-failure
python3 -m unittest discover -s src/database/eccdb/tests/tools
```

## External data sources and preparation

Only the corresponding external tests require these datasets. Replace `/path/to/workspace` with the local workspace. Set `ECCDB_TEST_DATA_ROOT` to the parent of `scripts/foundry` and reconfigure and rebuild after changes. [Bundled inputs and references](../../tests/fixtures/catalog.json) do not depend on this directory.

| Input | Official source | Local path or setting |
| --- | --- | --- |
| OpenROAD, Nangate45, GCD, AES, large01 | [OpenROAD](https://github.com/The-OpenROAD-Project/OpenROAD) | `OPENROAD_SOURCE_DIR` |
| OpenDB Python bindings | Build from the same source using the [build guide](https://github.com/The-OpenROAD-Project/OpenROAD/blob/master/docs/user/Build.md) | `OpenROAD/bazel-bin/src/odb`, not a similarly named PyPI package |
| IHP130 / SG13G2 | [IHP Open PDK](https://github.com/IHP-GmbH/IHP-Open-PDK) | `workspace/scripts/foundry/ihp130/ihp-sg13g2/libs.ref` |
| Original Sky130 PDK | [SkyWater](https://github.com/google/skywater-pdk) | The original layout differs from the merged LEFs used here |
| Sky130 merged LEFs | [ecc-tools](https://github.com/openecos-projects/ecc-tools) history containing `scripts/foundry/sky130` | `workspace/scripts/foundry/sky130/lef` |
| ICS55 v2 technology and cells | [icsprout55-pdk](https://github.com/openecos-projects/icsprout55-pdk/tree/v2-2026.10.28-r1) | `ECCDB_ICS55_V2_ROOT` containing `prtech`, `IP` and `techfile` |
| ICS55 v2 routed GCD | `test/fixtures/gcd/v2/input/harden_in.def.gz` | Default for binary and GDS tests. Override with `ECCDB_ICS55_V2_GCD_DEF` |
| ISPD2018 inputs | [Benchmark table](https://www.ispd.cc/contests/18/) | `workspace/reference/ispd2018` |
| ISPD2019 inputs | [Benchmark table](https://ispd.cc/contests/19/) | `workspace/reference/ispd2019` |
| ISPD2019 routed solutions | Final Solution Files on the contest site, hosted on Google Drive | `reference/ispd2019/solutions/extracted` |

### Routed test10 from Team 12

For the `test10_team12` comparison and design archive stress case, select `ispd19_test10` in the [ISPD2019 Final Solution Files](https://ispd.cc/contests/19/). Download [test10.tgz](https://drive.google.com/file/d/1DJfvEa3clBh-fQxO2vasjzk-tljPyxIK/view?usp=sharing) and extract `test10/def/12.t10.def`, the NTUidRoute submission. **This is not the benchmark input archive** `ispd19_test10.tgz`. The latter supplies the required `ispd19_test10.input.lef`, initial DEF and guide.

Download manually or run [gdown](https://github.com/wkentaro/gdown) through `uv`:

```bash
workspace=/path/to/workspace
ispd19_root="$workspace/reference/ispd2019"
mkdir -p "$ispd19_root/solutions/extracted" "$ispd19_root/input"

UV_INDEX_URL=https://pypi.tuna.tsinghua.edu.cn/simple \
  uv tool run --from gdown gdown --fuzzy \
  'https://drive.google.com/file/d/1DJfvEa3clBh-fQxO2vasjzk-tljPyxIK/view?usp=sharing' \
  -O "$ispd19_root/test10.tgz"

gzip -t "$ispd19_root/test10.tgz"
# Extract only Team 12; omit the member name for the whole archive.
tar -xzf "$ispd19_root/test10.tgz" \
  -C "$ispd19_root/solutions/extracted" test10/def/12.t10.def
```

If the download hits a quota, try the official page in a browser. Verify the archive with `gzip -t` to distinguish a download from a confirmation page. [Differential tests](../../tests/differential/OpenDbDesignDifferentialTest.cpp) and [archive stress tests](../../tests/io/binary/DesignBinaryDatabaseArchiveTest.cpp) share [path resolution](../../tests/common/IspdFixture.h). They independently try these locations under `ECCDB_ISPD19_ROOT`:

| File | Preferred | Fallback |
| --- | --- | --- |
| LEF | `ispd19_test10/ispd19_test10.input.lef` | `input/ispd19_test10/ispd19_test10.input.lef` |
| Routed DEF | `test10/def/12.t10.def` | `solutions/extracted/test10/def/12.t10.def` |

Both tests read full files. For small cases covering rows, connectivity, vias and patches, use `test bundled --filter RouteMotif`.

### ISPD2018 and ISPD2019 inputs

- [ISPD18 sample](https://www.ispd.cc/contests/18/ispd18_sample.tgz)
- [ISPD18 test10](https://www.ispd.cc/contests/18/ispd18_test10.tgz)
- [ISPD19 sample3](https://ispd.cc/contests/19/benchmarks/ispd19_sample3.tgz)
- [ISPD19 test10 inputs](https://ispd.cc/contests/19/benchmarks/ispd19_test10.tgz)

The 2018 collection contains sample through sample3 and test1–10. The 2019 collection adds sample4. Keep archives and extracted inputs separately. To prepare one 2019 case:

```bash
workspace=/path/to/workspace
ispd19_root="$workspace/reference/ispd2019"
case_name=ispd19_test10
mkdir -p "$ispd19_root"
curl --fail --location --retry 3 \
  "https://ispd.cc/contests/19/benchmarks/$case_name.tgz" \
  --output "$ispd19_root/$case_name.tgz"
gzip -t "$ispd19_root/$case_name.tgz"
tar -tzf "$ispd19_root/$case_name.tgz"   # Inspect the directory structure.
tar -xzf "$ispd19_root/$case_name.tgz" -C "$ispd19_root"
```

The expected path is `$ispd19_root/$case_name/$case_name.input.{lef,def}`. Avoid duplicate directory levels. Import comparisons need no guide. Sample solutions do not replace the final test10 submission.

### OpenROAD and OpenDB

Record the source version used for comparison. Fetch the source tree and submodules if needed:

```bash
git clone --recursive https://github.com/The-OpenROAD-Project/OpenROAD.git \
  /path/to/workspace/OpenROAD
```

The checkout supplies original LEF, DEF and AU files, but not compiled Python bindings. Follow the build guide for the selected version. If `src/odb/BUILD` provides `odb_py` and `_odb.so`, run this from the OpenROAD root:

```bash
bazel build //src/odb:odb_py
```

Adjust these paths to actual build products. Check that Python and `_odb.so` use compatible ABIs. The EccDB runner does not build OpenROAD.

```bash
export OPENROAD_SOURCE_DIR=/path/to/workspace/OpenROAD
export OPENDB_PYTHON=/usr/bin/python3
export OPENDB_PYTHON_MODULE_DIR="$OPENROAD_SOURCE_DIR/bazel-bin/src/odb"
export OPENDB_PYTHONPATH="$OPENDB_PYTHON_MODULE_DIR"
PYTHONPATH="$OPENDB_PYTHONPATH${PYTHONPATH:+:$PYTHONPATH}" \
  "$OPENDB_PYTHON" -c 'import odb; print(odb.__file__); print(odb.dbDatabase.create())'
```

### IHP130

This example pins a specific IHP Open PDK revision:

```bash
workspace=/path/to/workspace
mkdir -p "$workspace/scripts/foundry"
git clone https://github.com/IHP-GmbH/IHP-Open-PDK.git \
  "$workspace/scripts/foundry/ihp130"
git -C "$workspace/scripts/foundry/ihp130" checkout \
  68eebafcd9b2f5e92c69d37a8d3d90eb266550f5
```

The checkout itself contains `ihp-sg13g2/`. Place its root at `foundry/ihp130`. See [LefPdkCorpus.h](../../tests/differential/LefPdkCorpus.h) for the standard-cell, IO and SRAM file list.

### Sky130 merged LEFs

The full test expects merged HD/HS LEFs, IO and SRAM inputs. The original SkyWater checkout may not contain files such as `sky130_fd_sc_hd_merged.lef`. If available, extract the data directory from an ecc-tools revision that contains it:

```bash
workspace=/path/to/workspace
repo="$workspace/ecc-tools"
git -C "$repo" log --oneline --all -- scripts/foundry/sky130
revision=REVISION_WITH_SKY130_DATA # Choose a revision containing this directory.
git -C "$repo" cat-file -e "$revision^{commit}"
git -C "$repo" archive "$revision" scripts/foundry/sky130 \
  | tar -x -C "$workspace"
```

Otherwise supply compatible files from the list in `LefPdkCorpus.h`. Set `ECCDB_TEST_DATA_ROOT` to `workspace` rather than `scripts`. The external data tree can be separate from the checkout.
