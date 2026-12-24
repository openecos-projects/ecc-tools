# Native C++ integration

[Architecture](index.md) · **C++ integration** · [API reference](api.md) · [Testing](testing.md) · [Performance](performance.md) · [简体中文](../zh-CN/guide.md)

This guide uses the [bundled Sky130 HD design](../../tests/fixtures/pdk-derived/sky130hd/input) to demonstrate an independent C++ application. It imports LEF and DEF, moves instance `u1` by one placement site, exports DEF and checks connectivity after restoring a binary snapshot. No full PDK or OpenDB installation is required.

## 1. Build and installation

The example uses a C++20 compiler, CMake 3.21 or later, Ninja and Boost 1.75 or later with PFR. Run the commands from the ecc-tools root. Both the SDK and example reside under `build`. Keep the same shell for `repo` and `prefix`.

```bash
repo="$PWD"
prefix="$repo/build/eccdb-install"
cmake -S src/database/eccdb -B build/eccdb-api -G Ninja \
  -DECCDB_INSTALL_SDK=ON -DECCDB_BUILD_TESTS=OFF \
  -DECCDB_STANDALONE_LEF_DEF=ON -DCMAKE_INSTALL_PREFIX="$prefix"
cmake --build build/eccdb-api --parallel 4
cmake --install build/eccdb-api
mkdir -p build/eccdb-example
cd build/eccdb-example
```

Create `CMakeLists.txt` in the example directory. `EccDB::database` supplies the database and I/O interfaces; `EccDB::core` supplies native storage and services. The application and SDK must agree on the C++ ABI and design ID width. Use a fresh build directory when changing compilers or `ECCDB_DESIGN_ENTITY_BITS`.

```cmake
cmake_minimum_required(VERSION 3.21)
project(InspectDesign LANGUAGES CXX)
find_package(EccDB CONFIG REQUIRED COMPONENTS database core)
add_executable(inspect main.cpp)
target_compile_features(inspect PRIVATE cxx_std_20)
target_link_libraries(inspect PRIVATE EccDB::database EccDB::core)
```

## 2. Design import, editing and verification

Save this program as `main.cpp`. Net `link` connects `u0/X` and `u1/A`. The program verifies the connection before editing, counts route shapes after the move and resolves names again in the restored database. IDs belong to the design that issued them.

```cpp
#include <eccdb.h>
#include <instance/InstanceService.h>
#include <filesystem>
#include <iostream>

int main(int argc, char** argv)
{
  if (argc != 2 || !eccdb::Database::supportsLefDef()) return 1;
  const std::filesystem::path input{argv[1]};
  auto database = eccdb::Database::open({
      .input = eccdb::LefDefInput{
          .lef_files = {input / "tech.lef", input / "and2.lef"},
          .def_file = input / "and2.def",
      },
  });
  auto& context = database.context();
  const auto& design = context.design();
  const auto& netlist = design.netlistStorage();
  const auto instance = netlist.findInstance("u1");
  const auto net = netlist.findRegularNet("link");
  if (!instance || !net) return 2;
  const auto sink = netlist.findInstanceTerm(instance, "A");
  if (!sink || netlist.instanceTerm(sink).net != net) return 3;

  const auto before = netlist.instance(instance).origin;
  eccdb::InstanceService instances{context};
  instances.move(instance, 460, 0);
  const auto after = netlist.instance(instance).origin;
  std::cout << before.x << " -> " << after.x << ", endpoints: "
            << netlist.instanceTerms(net).size() << '\n';
  database.writeDef("edited.def");

  const auto& routing = design.routingStorage();
  std::size_t count = 0;
  for (const auto wire : routing.wireIds(net)) {
    routing.forEachShape(wire, [&](auto, const auto&, const auto*) { ++count; });
  }
  std::cout << "wire shapes: " << count
            << ", independent: " << routing.netShapes(net).size() << '\n';

  eccdb::BinaryFiles files{
      .technology = "technology.edb",
      .library = "library.edb",
      .design = "design.edb",
  };
  database.writeBinary(files);
  auto restored = eccdb::Database::open({.input = eccdb::BinaryInput{.files = files}});
  const auto& loaded = restored.context().design();
  loaded.validate();
  const auto& nets = loaded.netlistStorage();
  const auto moved = nets.findInstance("u1");
  const auto link = nets.findRegularNet("link");
  if (!moved || !link || nets.instance(moved).origin.x != 5060) return 4;
  const auto pin = nets.findInstanceTerm(moved, "A");
  if (!pin || nets.instanceTerm(pin).net != link) return 5;
}
```

Build and run with the sample directory as the argument:

```bash
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH="$prefix"
cmake --build build
./build/inspect "$repo/src/database/eccdb/tests/fixtures/pdk-derived/sky130hd/input"
```

Expected output:

```text
4600 -> 5060, endpoints: 2
wire shapes: 1, independent: 0
```

The placement of `u1` in `edited.def` should read `PLACED ( 5060 0 ) FN`. Net `link` retains two instance pins, one wire shape and no independent shapes. Normal exit confirms the restored position and connection of `u1/A`. The move does not reroute the design. Physical contact requires a separate [geometry check](index.md#4-geometry-and-routing).

Exit code 1 indicates an argument error or missing LEF/DEF support. Codes 2 and 3 indicate unexpected input objects or connectivity. Codes 4 and 5 indicate a discrepancy after restoration. I/O and consistency check exceptions are separate from these exit codes.

## 3. Queries and edits

The object returned by `Database::open` owns the session. `context()` provides access to it. Storage interfaces support queries; instance, connectivity and routing services coordinate edits and notifications. End all operations before releasing the session. Move construction leaves the original session address intact. Move assignment releases the previous destination session and invalidates its references.

| Operation | Native interface | Contract |
| --- | --- | --- |
| Find an instance or net | `findInstance`, `findRegularNet`, `findSpecialNet` | A miss returns a null ID. `findNet` prefers regular nets on a collision |
| Query pins | `findInstanceTerm`, `instanceTerms`, `blockTerms` | Enumerate instance and top-level terminals separately. Reacquire lists after edits |
| Move or place | `move`, `place`, `placeBatch` | `move` takes a displacement; `place` supplies origin, orientation and status |
| Change master | `swapMasterCompatible`, `replaceMaster` | Compatible swaps preserve terminal IDs and connectivity; resolve rebuilt pins again |
| Change connectivity | `reconnect`, `disconnect`, `replaceNetConnections` | A specified net targets one kind; single-argument `disconnect` removes both kinds |
| Traverse routing | `forEachNetWireShape`, `forEachNetGeometry` | The first visits wires; the second visits standalone special-net shapes |

A non-null ID can refer to a deleted object. Check cached IDs with `contains` on the owning storage. References, pointers and spans do not own data; reacquire them after changes to the corresponding collection. Decoded wire records are valid only during the callback. Copy fields needed later.

Interfaces: [netlist](../../storage/design/netlist/storage/DesignNetlistStorage.h) · [instances](../../service/instance/InstanceService.h) · [connectivity](../../service/connectivity/ConnectivityService.h) · [routing](../../storage/design/routing/storage/DesignRoutingStorage.h).

## 4. Spatial queries and parallel reads

Insert the following fragment before and after `instances.move`, wrapping each copy in its own braces. The window initially lies inside `u1`. After the move, the instance's left edge lies beyond the right edge of the window. The two queries should return one hit and zero hits respectively.

```cpp
const eccdb::Rect window{4700, 100, 4800, 200};
const auto& index = design.instanceIndex();
index.prepare();
const auto hits = index.queryInstances(window);
std::cout << "hits: " << hits.size() << '\n';
```

`prepare()` builds the index in advance. `queryInstances` returns all matches; `queryInstancesPrefix` limits candidates before sorting them. For a complete count, check that `truncated` and `cancelled` are both false.

Acquire a read freeze before starting parallel readers and hold it until all tasks finish. The following scope belongs after the lookup of `net` and before the move. Use const storage accessors to avoid requesting write access.

```cpp
{
  const auto frozen = context.freezeReads();
  const auto& frozen_design = context.design();
  const auto& pins = frozen_design.netlistStorage();
  const auto members = pins.instanceTerms(net);
  if (members.size() != 2) return 6;
}
```

Service writes during a freeze throw `std::logic_error`. Observer callbacks must not reenter the same context to perform writes. For asynchronous processing, copy required IDs and old values. Unsubscribe observers before destroying them.

## 5. Formats and session transfer

| Purpose | Interface and input |
| --- | --- |
| Exchange physical designs | `LefDefInput` reads technology and cell LEFs before DEF. `writeDef` writes the design; retain matching LEFs separately |
| Import structural netlists | `LefVerilogInput` uses LEF definitions and Verilog connections with optional `top_module`. It does not produce placement or routing |
| Reopen a design | `writeBinary` saves technology, library and design. `BinaryInput` reads a matching set |
| Preserve hierarchy and analysis data | `BinaryV3Archive::save` and `load` write and restore a v3 bundle |

`Config::binary_cache` writes a snapshot after successful text import. It does not select existing files automatically. Reopen with `BinaryInput` and omit the cache setting. The three files are written sequentially. To preserve a previous snapshot, write a new directory and validate the result before switching. Access import diagnostics with `database.diagnostics()`.

For v3, add the headers below to the example and insert the following statements at the end of `main`. `takeSession()` transfers ownership from `database` to `session`. Access the design through the recipient after transfer.

```cpp
#include <binary/v3/BinaryV3Archive.h>
#include <utility>
```

```cpp
using Archive = eccdb::binary_v3::BinaryV3Archive;
auto session = std::move(database).takeSession();
Archive::save("design.bundle", *session);
auto copy = Archive::load("design.bundle");
copy->design().validate();
```

A separate library requires technology; a separate design requires both technology and library. Supply dependencies through `BinaryDependencies` to [load](../../io/binary/v3/BinaryV3Archive.h). Use [BinaryV3Reader](../../io/binary/v3/BinaryV3Reader.h) for selected chunks.

## 6. Placement integration

[PlaceSession](../../adapters/place/PlaceSession.h) projects design data into arrays of coordinates, dimensions and connectivity. `physicalTable()` orders movable instances before fixed instances and blockages, followed by top-level ports. In the example `u0` is fixed and `u1` movable, so the first coordinates belong to `u1` despite the DEF order.

`node_names` and `node_master_names` contain node and master names. Blockage and top-level port rows have empty master names. The movable count is `num_nodes - num_terminals - num_terminal_NIs`. Check the node order before submission. Refresh the table after adding, deleting or reclassifying instances.

`applyPlacement` requires equal-length X and Y arrays covering at least the movable nodes and at most the total node count. An optional mask must have the same length. Movable cell bounds include halos. Writeback adds the left and bottom offsets before converting coordinates.

| Mode | Coordinates and orientation |
| --- | --- |
| `global` | Truncate toward zero. Use the nearest row at or above the target Y without snapping location |
| `row` | Round to nearest. Change orientation only on an exact row match |
| `preserve` | Round to nearest and retain orientation |
| `macro` | Update movable macros only, round to nearest and retain orientation |

[Batch buffer removal](../../adapters/place/PlaceMutationEngine.cpp) checks instances, nets and constraints before editing. For a chain, it reconnects loads starting at the sink end before deleting redundant cells and nets. On failure it restores objects in reverse order and recovers endpoint order and groups. If recovery itself fails, the interface publishes a change and rethrows the original exception. The caller must reread the design.
