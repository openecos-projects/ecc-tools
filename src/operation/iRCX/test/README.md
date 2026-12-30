# iRCX tests

Keep iRCX tests, fixtures and test helpers in this directory. Test output belongs
in the build directory or a temporary directory, never in the source tree.

## Run tests

The ITF reader builds and runs its parser tests independently.

```sh
cmake -S src/operation/iRCX/source/itf -B /tmp/ircx-itf -DBUILD_TESTING=ON
cmake --build /tmp/ircx-itf --parallel 4
ctest --test-dir /tmp/ircx-itf -L ircx --output-on-failure
```

The standalone process build also includes the reader and the evaluator tests.

```sh
cmake -S src/operation/iRCX/source/process -B /tmp/ircx-process -DBUILD_TESTING=ON
cmake --build /tmp/ircx-process --target ircx_tests --parallel 4
ctest --test-dir /tmp/ircx-process -L ircx --output-on-failure
```

For a configured full repository build with `BUILD_TESTING=ON`:

```sh
cmake --build build --target ecc_bin ircx_tests -j $(nproc)
ctest --test-dir build -L ircx --output-on-failure
ctest --test-dir build -R '^ircx_resistance_' --output-on-failure
```

The native fixture tests use Python's standard library:

```sh
python3 -B -m unittest discover -s src/operation/iRCX/test -p test_native_fixture.py -v
```

CTest registers these tests when a Python 3 interpreter is available. They
check configuration, binary fixture integrity and the nonzero RC assertions.
The GCD native smoke runs the module helper with actual extraction.

## Coverage and ownership

| Files | Essential regressions | CTest labels |
| --- | --- | --- |
| `RCXProcessParserTest.cpp` | ITF process syntax, diagnostics and concurrent readers | `process`, `unit` |
| `RCXProcessEvaluatorTest.cpp`, `RCXSpatialProcessTest.cpp` | Etch, thickness, density, resistance and spatial interpolation | `process`, `unit` |
| `RCXDataManagerTest.cpp`, `RCXUtilityTest.cpp` | Data indexing, RC accumulation and numeric utilities | `unit` |
| `RCXMetalDensityTest.cpp` | Density union | `unit` |
| `RCXLayoutDensityTest.cpp` | Layout density | `integration` |
| `RCXSignoffCapLibraryTest.cpp` | Binary schema, integrity checks and interpolation | `unit` |
| `RCXSignoffCapEngineTest.cpp` | Layer mapping, shielding, reciprocal coupling and per-observation ground debits | `unit` |
| `RCXSignoffCapAccuracyTest.cpp` | Response accuracy and screen transmission | `integration` |
| `RCXOpenCapTabTest.cpp` | PreRoute text format | `unit` |
| `RCXCaptabGenTest.cpp`, `RCXFieldSolverTest.cpp` | Generator modes, field solves and process identity | `integration` |
| `RCXInterfaceTest.cpp` | Extraction entry, database preconditions and density shapes | `integration` |
| `RCXInterfaceCapacitanceTest.cpp` | Table input, corners, coupling and capacitance geometry | `integration` |
| `RCXInterfaceSPEFTest.cpp`, `RCXSPEFTest.cpp` | Writer sections, escaping, sanitization and reader interoperability | `integration` |
| `RCXResistanceGeometryTest.cpp` | Wire/via resistance, scale, invalid geometry and error reporting | `integration` |
| `RCXResistanceProcessTest.cpp`, `RCXResistanceIntervalTest.cpp` | Process configuration and interval/density integration | `integration` |
| `native_fixture.py`, `test_native_fixture.py` | Synthetic process inputs and native smoke output checks | `python` |

All entries also carry the `ircx` label. `ircx_tests` builds every C++ test registered for that build.
Assertions stay enabled in Release builds. Each CTest entry has its own working
directory. File fixtures use `support/TestSupport.hpp` for automatic cleanup.

## Native smoke fixtures

`fixtures/native/nominal.itf` and `layers.map` define a synthetic seven-layer
stack. `native_fixture.py` reuses the binary `nominal.captab`. To regenerate it
after changing the stack, build `ecc_bin` and run this from the repository root.

```sh
bin/ecc_bin -script /dev/stdin <<'TCL'
set dir src/operation/iRCX/test/fixtures/native
captab_gen -mode signoff -itf $dir/nominal.itf -out $dir/nominal.captab -preset fast -compress 1
exit
TCL
```

The field solver test checks the fixture's process fingerprint against the ITF.
For small analytic cases, `support/SignoffFixture.hpp` builds complete libraries
using the same schema and serializer as the generator.

## Add a regression

1. Put the smallest reproducible case in the suite owning the behavior above.
   Use explicit, independently calculated expectations and include the relevant
   invalid-input or boundary case. Keep large designs and exploratory output out.
2. Reuse `support/TestSupport.hpp` and the interface/resistance fixtures. Avoid
   another test framework, duplicate runners or persistent output files.
3. Register a new executable or scenario only in this directory's `CMakeLists.txt`.
   Use `ircx_test_target` and `ircx_test_case`, including the appropriate label.
4. Run the affected suite, then `ctest -L ircx` in the applicable build. A failing
   regression stays visible until its behavior is resolved; do not disable it
   or change expected values solely to obtain a passing run.
