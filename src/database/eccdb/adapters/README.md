# EccDB Operation adaptors

These adaptors connect EccDB to the Operation tools. An adaptor reads EccDB
into the tool's working model and writes results through EccDB services where
the tool updates a design. Tool algorithms consume their own working models.

iFP, iCTS, iRT, iDRC, iSTA, iPW, iEMIR, iLVS, iMJ and iRCX expose database-neutral input hooks. Their EccDB
Context, projection and binding logic lives here, rather than in the Operation
interface. Link the appropriate adaptor target and bind the caller-owned
Context for the duration of the run:

| Tool | Header under `adapters/` | Binding API | Target |
|---|---|---|---|
| iFP | `ifp/FPInterfaceEccdb.h` | `bindFpSource(tool, context)` | `eccdb_ifp_adapter` |
| iSTA | `ista/STAInterfaceEccdb.h` | `bindStaSource(tool, context, inputs)` | `eccdb_ista_adapter` |
| iPW | `ipw/PWInterfaceEccdb.h` | `bindPwSource(tool, context, inputs)` | `eccdb_ipw_adapter` |
| iCTS | `icts/CtsEccdbAdapter.hh` | `eccdb::adapter::icts::CtsEccdbAdapter` passed to `CTSAPI::setDesignSource` | `eccdb_icts_adapter` |
| iRT | `irt/RTInterfaceEccdb.h` | `bindRtSource(tool, context)` | `eccdb_irt_adapter` |
| iDRC | `idrc/DRCInterfaceEccdb.h` | `bindDrcSource(tool, context)` | `eccdb_idrc_adapter` |
| iEMIR | `iemir/EMIRInterfaceEccdb.h` | `extractEmirDesign(context, include_top_def_sources)` | `eccdb_iemir_adapter` |
| iLVS | `ilvs/LVSInterfaceEccdb.h` | `bindLvsSource(tool, context, reference)` | `eccdb_ilvs_adapter` |
| iRCX | `ircx/RCXInterfaceEccdb.h` | `bindRcxSource(tool, context)` | `eccdb_ircx_adapter` |
| iMJ | `imj/MJInterfaceEccdb.h` | `bindMjSource(tool, context)` | `eccdb_imj_adapter` |

Pass a null Context to detach the EccDB source. iLVS also
borrows an independent logical reference for the run; `wrapLvsNetlist(context)`
projects that reference without modifying the physical database. The source
and reference must outlive the binding. Detach after both success and failure.
iDRC keeps its per-run net-name snapshot in its adaptor source; standalone
queries use the live design after the run is torn down.

The `bind*Source` functions are in `eccdb::adapters`. For iCTS, clear its source
with `setDesignSource(nullptr)`. iRT's binder also
binds the iDRC source used inside routing to the same Context. Complete or abort
the routing session before detaching both sources with `bindRtSource(tool,
nullptr)`. Its `RTDesignSource` contract fills the existing router work model;
the concrete implementation and Context lifetime live in the adaptor library.
The wrapper comparison lives under `tests/adapters/irt` and is not compiled
into the production tool or Python extension. Tests and native benchmarks
explicitly link the adaptor.

iFP sources fill and write the existing floorplan work model; keep the source
bound through `destroyFP()`, which publishes the result, then detach. Failed
sessions use `abortFP()` without writing results. iSTA/iPW bind a database wrapper
and retain their existing explicit timing/power inputs. The caller owns the
Context, Liberty libraries and SPEF/VCD readers until the session is destroyed or
aborted. iRCX uses its normal process, capture-table and layer-map inputs with
the routing and density geometry supplied by EccDB.

The experimental OpenROAD/TritonRoute bridge, external patches and local build
scripts are maintained outside this repository. They are not Operation adaptors.
The independent OpenDB replay projections belong to `../benchmarks/odb/`.

iMJ owns the antenna evaluator, metal-fill planner, and filler master selection
under `src/operation/iMJ/source/module`. The EccDB adapter supplies the geometry
and rules those algorithms consume.

`adapters/place` owns the native placement session used by DreamPlace. It
projects the design and timing inputs into placement columns and applies
placement results through EccDB services.

Use `EccDB` for the database name in documentation and diagnostics, `Eccdb`
in C++ identifiers, and `eccdb` in variables and paths. Backend-specific input
and output helpers use `FromEccdb` and `ToEccdb`; interface implementation files
use `InterfaceEccdb.cpp`. For example:

```cpp
void wrapDatabaseFromEccdb();
void outputToEccdb();
```

EnTT is an implementation dependency, not the backend's name. Keep `entt::`,
EnTT header paths and terminology describing entity storage unchanged.
