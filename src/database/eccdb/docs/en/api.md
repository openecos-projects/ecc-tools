# EccDB API reference

[Architecture](index.md) · [C++ integration](guide.md) · **API reference** · [Testing](testing.md) · [Performance](performance.md) · [简体中文](../zh-CN/api.md)

Use native C++ for direct access to the netlist, routing and spatial indexes. For bulk placement exchange through a shared library, use the C++ SDK or call the C ABI directly. The SDK wraps C handles and status codes. Its `eccdb::sdk::Database` is a different type from the native `eccdb::Database`.

| Interface | CMake targets | Entry points | Instance name not found |
| --- | --- | --- | --- |
| [Native C++](#1-native-database-and-session) | `EccDB::database`, `EccDB::core` | [eccdb.h](../../eccdb.h) | `netlist.findInstance(name)` returns a null `DesignInstanceId` |
| [C++ SDK](#3-c-sdk) | `EccDB::sdk` | [eccdb/sdk/Sdk.hpp](../../include/eccdb/sdk/Sdk.hpp) | `db.design().findInstance(name)` throws `eccdb::sdk::Error` with `status()` equal to `ECCDB_ERR_NOT_FOUND` |
| [C ABI](#4-c-abi) | `EccDB::c` | [eccdb_db.h](../../bindings/c/include/eccdb_c/eccdb_db.h), [eccdb_design.h](../../bindings/c/include/eccdb_c/eccdb_design.h) | `eccdb_find_instance(db, name, &id)` returns `ECCDB_ERR_NOT_FOUND` |

Coordinates, widths and offsets use database units (DBU). IDs belong to one database. Look up objects by name again after reopening a file. This reference shows common calls and return values, omitting some qualifiers and overloads. Follow the header links for full declarations. See [C++ integration](guide.md) for installation and a complete native example.

## 1. Native database and session

[Database](../../database/Database.h) owns a session and is movable but not copyable. `Database::open(const Config&)` returns a database by value. Set `input` in [Config](../../database/DatabaseConfig.h) to one of these types:

| Input | Arguments and requirements |
| --- | --- |
| `LefDefInput` | `lef_files` requires at least one LEF. Technology and cell definitions may share a file. `def_file` identifies the design. `Database::supportsLefDef()` reports whether the build supports this import path |
| `LefVerilogInput` | `lef_files` defines cells and `verilog_file` supplies a structural netlist. `top_module` may be empty. Import creates neither placement nor routing |
| `BinaryInput` | `technology`, `library` and `design` in `files` must identify three distinct files from the same snapshot. Omit `binary_cache` |

For text inputs, `Config::binary_cache` writes a snapshot after successful import. It does not read an existing cache. Empty paths, empty LEF lists and duplicate binary paths raise `std::invalid_argument`. Read and parse failures can also throw. Use `diagnostics()` on a successfully opened database to inspect import records.

| Call | Result and effects |
| --- | --- |
| `db.diagnostics()` | `const std::vector<ImportDiagnostic>&`. Each record contains `source`, `statement` and `occurrence_count` |
| `db.importVerilog(file, top_module)` | Returns `VerilogNetlistImportResult`. Uses the loaded cell library to create instances and terminals. The top name defaults to empty |
| `db.writeDef(path)` | Writes the design DEF without its companion LEFs |
| `db.writeBinary(files)` | Writes technology, library and design in order. For an existing session, use `Database::writeBinary(session, files)` |
| `db.context()` | Borrows a `DatabaseContext&`. Move construction preserves the session. Move assignment invalidates references to the old destination session |
| `std::move(db).takeSession()` | Transfers ownership in a `std::unique_ptr<ChipSession>`. Calling `context()` on the original object afterwards throws `std::logic_error` |

[DatabaseContext](../../service/context/DatabaseContext.h) returns a [DesignStore](../../storage/design/DesignStore.h) reference from `design()`. `technology()` and `library()` return pointers to [TechStore](../../storage/tech/TechStore.h) and [LibraryStore](../../storage/library/LibraryStore.h). Both pointers can be null in a design-only context. Access routing layers and via masters through `routingLayerStorage()` and `viaMasterStorage()`, and cell masters and their terminals through `cellMasterStorage()` and `masterTermStorage()`.

## 2. Native queries and edits

Bind `const auto& design = db.context().design()` for read access. References and spans borrow storage. Acquire them again after modifying the collection. A returned vector owns the list but does not keep the identified objects alive.

### Netlist and routing

The following methods belong to `design.netlistStorage()`. See [DesignNetlistStorage](../../storage/design/netlist/storage/DesignNetlistStorage.h) for declarations.

| Call | Result and scope |
| --- | --- |
| `findInstance(name)`, `instance(id)` | Look up a `DesignInstanceId`, then pass a valid ID to obtain a `const DesignInstance&`. Check cached IDs with `contains(id)` |
| `findInstanceTerm(instance, name)` | Returns a `DesignInstanceTermId` on this instance. `instanceTerm(id).net` is the regular connection and `special_net` is the special connection |
| `findNet(name)` | Returns a `DesignNetId`, preferring the regular net if names coincide. Use `findRegularNet(name)` or `findSpecialNet(name)` to select a particular kind |
| `instanceTerms(instance)` | All terminal IDs on the instance, including unconnected terminals |
| `instanceTerms(net)`, `blockTerms(net)` | Views of the net's instance and top-level terminal IDs respectively. Add both sizes to count endpoints |
| `instances()`, `regularNets()`, `specialNets()` | Vectors of IDs by object type. Use `instanceCount()` if only the number of instances is needed |

[DesignRoutingStorage](../../storage/design/routing/storage/DesignRoutingStorage.h) stores wire shapes separately from shapes attached directly to a net. `design.routingStorage().wireIds(net)` returns a view of wire IDs. `forEachShape(wire, visitor)` visits one wire and `forEachNetWireShape(net, visitor)` visits all wires on the net. For special nets, also read independent shapes with `netShapes(net)` or `forEachNetGeometry(net, visitor)`. Copy decoded data before the callback returns if it must persist.

The [spatial index](../../storage/design/netlist/storage/DesignInstanceSpatialIndex.h) returns a complete vector of instance IDs from `design.instanceIndex().queryInstances(box)`. `queryInstancesPrefix` limits candidates. If either `truncated` or `cancelled` is true, the result size is not a total hit count.

### Edits and concurrent reads

Construct [InstanceService](../../service/instance/InstanceService.h) and [ConnectivityService](../../service/connectivity/ConnectivityService.h) with `db.context()`. The services maintain related objects and indexes during edits. Here `term` can denote an instance or a top-level terminal.

| Service | Call | Effect |
| --- | --- | --- |
| `InstanceService` | `move(id, dx, dy)` | Adds offsets to the current origin without rerouting |
| `InstanceService` | `place(id, origin, orientation, status)`, `placeBatch(placements)` | Sets absolute positions, orientations and placement status. The batch takes a `std::span<const InstancePlacement>` and validates all entries before publication |
| `InstanceService` | `swapMasterCompatible(id, master)`, `replaceMaster(id, master, preserve_pins)` | Compatible swaps preserve terminal IDs. When rebuilding terminals, `preserve_pins` defaults to true and restores matching connections by name. Look up rebuilt terminals again |
| `ConnectivityService` | `reconnect(term, net, allowed_source_nets)` | Only replaces a connection of the target kind. If the optional source list is nonempty, an existing same-kind connection must come from that list |
| `ConnectivityService` | `disconnect(term, net)`, `disconnect(term)` | The first removes only the matching connection. The second removes both regular and special connections |
| `ConnectivityService` | `disconnectAll(net)`, `deleteNet(net)` | The first retains the net and its routing. The second deletes the net and its owned objects and returns `bool` |

`context.revision()` reports the revision of published changes. For parallel reads, keep the guard from `context.freezeReads()` alive until all readers finish. Service writes throw `std::logic_error` while frozen. `addObserver(observer)` registers a synchronous observer. ID lists are valid only during the callback. Call `removeObserver(observer)` before destroying the observer.

## 3. C++ SDK

Use `find_package(EccDB CONFIG REQUIRED COMPONENTS sdk)`, link `EccDB::sdk` and include `<eccdb/sdk/Sdk.hpp>`. Here `db` is an [eccdb::sdk::Database](../../include/eccdb/sdk/Database.hpp). It must outlive its domain views, transactions and edit sessions.

| Call | Arguments and result |
| --- | --- |
| `Database::openLefDef(lefs, def)`, `Database::openLefVerilog(lefs, file, top)` | `lefs` is a `std::span<const std::filesystem::path>`. `top` is optional. Both return an SDK database |
| `Database::openBinaryV3(path, mask, techDep, libDep)` | Defaults to full loading. A separate library requires technology; a separate design requires both technology and library. `LoadMask::kGlobalOnly` exposes metadata and `kNetlistOnly` adds name lookups |
| `db.writeBinaryV3(path, domain, codec)` | Writes an uncompressed bundle by default or a selected domain. Other exporters are `writeDef`, `writeVerilog`, `writeGds`, `writeAbstractLef` and `writeMacroTcl` |
| `db.designInfo()` | `DesignInfo` contains `name`, `dbuPerMicron`, `instanceCount`, `netCount` and `wireCount` |
| `db.tech().layerByName(name)`, `db.library().cellMasterByName(name)` | Return `TechLayerInfo` and `CellMasterInfo` respectively. Copy borrowed metadata strings and arrays before the next call on the same database |
| `db.design().getInstance(id)` | Returns `InstanceInfo` with master ID, name, origin, orientation and status. Use `placeInstance(id, origin, orient, status)` for absolute placement |
| `db.geometry().queryInstancesInRect(bounds, capacity)` | Returns `QueryResult<InstanceId>`. `ids` contains at most `capacity` entries. If `truncated` is true, more instances matched. Retry with a larger capacity |

The [editing interface](../../include/eccdb/sdk/Editors.hpp) supports two ways to commit changes. `beginTransaction()` groups reads and writes performed directly on the database. Commit or roll back on the initiating thread. Other threads encounter a conflict. `beginEditSession(expectedRevision)` accumulates instance offsets. `commit()` applies them together and returns `DeltaEvents`. If the revision has changed, the call reports `ECCDB_ERR_CONFLICT`. Discard the stale session and recompute offsets from the current design.

The program takes the [two-gate fixture directory](../../tests/fixtures/pdk-derived/sky130hd/input) as its only argument. It prints `4600 -> 5060` after commit and checks the new coordinate with `getInstance`.

```cpp
#include <eccdb/sdk/Sdk.hpp>
#include <array>
#include <filesystem>
#include <iostream>

int main(int argc, char** argv)
{
  if (argc != 2) return 1;
  try {
    const std::filesystem::path input{argv[1]};
    const std::array lefs{input / "tech.lef", input / "and2.lef"};
    auto db = eccdb::sdk::Database::openLefDef(lefs, input / "and2.def");
    const auto revision = db.revision();
    const auto instance = db.design().findInstance("u1");
    auto edit = db.beginEditSession(revision);
    edit.moveInstance(instance, 460, 0);
    const auto events = edit.commit();
    if (events.deltas().size() != 1) return 2;
    const auto& change = events.deltas().front();
    std::cout << change.before.x << " -> " << change.after.x << '\n';
    return db.design().getInstance(instance).origin.x == 5060 ? 0 : 3;
  } catch (const eccdb::sdk::Error& error) {
    std::cerr << error.status() << ": " << error.what() << '\n';
    return 4;
  }
}
```

For bulk reads, `db.exportPlacementBatch()` returns a [PlacementBatch](../../include/eccdb/sdk/Views.hpp). The same row in `instanceIds()`, `x()`, `y()` and `orient()` describes one instance. `exportInstanceViewBatch()` adds master IDs and names. Adjacent entries in `nameOffsets()` delimit a name in `names()`. The batch owns the arrays, so they remain readable after database close. Releasing the batch invalidates the borrowed views.

`db.applyPlacementBatch(ids, x, y, orient)` accepts instance tokens only from the originating database. Both coordinate columns must match the ID count. Omit the orientation column or supply one entry per ID. Mismatched lengths raise [Error](../../include/eccdb/sdk/Error.hpp) with status `ECCDB_ERR_INVALID_ARGUMENT`.

## 4. C ABI

Use `find_package(EccDB CONFIG REQUIRED COMPONENTS c)` and link `EccDB::c`, or get compiler and linker flags from `pkg-config --cflags --libs eccdb_c`. For functions returning `eccdb_status_t`, use the outputs only on `ECCDB_OK`. On failure read `eccdb_last_error_message()` before the next status-reporting call on the same thread, including `eccdb_close`.

This C11 example takes the paths to `tech.lef`, `and2.lef` and `and2.def` in that order. It returns 0 after finding `u1` and closing the database. The length in `eccdb_str_view_t` counts bytes and does not require a trailing null character.

```c
#include <eccdb_db.h>
#include <eccdb_design.h>
#include <stdio.h>

int main(int argc, char** argv)
{
  if (argc != 4) return 1;
  const char* lefs[] = {argv[1], argv[2]};
  eccdb_db_t* db = NULL;
  eccdb_status_t status = eccdb_open_lef_def(2, lefs, argv[3], &db);
  if (status != ECCDB_OK) {
    fprintf(stderr, "%s\n", eccdb_last_error_message());
    return 2;
  }
  eccdb_instance_id_t instance;
  status = eccdb_find_instance(db, (eccdb_str_view_t){"u1", 2}, &instance);
  if (status != ECCDB_OK) fprintf(stderr, "%s\n", eccdb_last_error_message());
  const eccdb_status_t closed = eccdb_close(db);
  return status == ECCDB_OK && closed == ECCDB_OK ? 0 : 3;
}
```

| Declarations | Calls and ownership |
| --- | --- |
| [eccdb_types.h](../../bindings/c/include/eccdb_c/eccdb_types.h) | IDs contain `raw` and `db_cookie` and cannot cross databases. Non-batch strings are borrowed until the next call on the same database |
| [eccdb_db.h](../../bindings/c/include/eccdb_c/eccdb_db.h) | `eccdb_open_lef_def`, `eccdb_open_lef_verilog` and `eccdb_open_binary_v3` return handles through output arguments. Release them with `eccdb_close`. `eccdb_revision(db)` returns the revision directly, with 0 indicating failure |
| [eccdb_tech_lib.h](../../bindings/c/include/eccdb_c/eccdb_tech_lib.h) · [eccdb_design.h](../../bindings/c/include/eccdb_c/eccdb_design.h) | Query layers, vias, masters and terminals. Get an instance ID with `eccdb_find_instance` and read its properties with `eccdb_get_instance` |
| [eccdb_geometry.h](../../bindings/c/include/eccdb_c/eccdb_geometry.h) | `eccdb_query_instances_in_rect` writes IDs into the caller's buffer and reports the written count and truncation flag. After a successful edit commit release the array with `eccdb_delta_events_release`. On failure end the session with `eccdb_edit_session_abort` |
| [eccdb_batch.h](../../bindings/c/include/eccdb_c/eccdb_batch.h) | Release batches with `eccdb_placement_batch_release` or `eccdb_instance_view_batch_release` respectively. Call the individual `release` callbacks on exported Arrow arrays and schemas |
| [eccdb_packs.h](../../bindings/c/include/eccdb_c/eccdb_packs.h) | Read or update DRC records, and query or clear clock tree summaries |
