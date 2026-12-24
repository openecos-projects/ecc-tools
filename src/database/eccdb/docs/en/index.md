# EccDB architecture

**Architecture** · [C++ integration](guide.md) · [API reference](api.md) · [Testing](testing.md) · [Performance](performance.md) · [简体中文](../zh-CN/index.md)

EccDB is a C++ physical design database. It reads technology and cell definitions from LEF, builds designs from DEF or structural Verilog, and provides placement, routing and analysis tools with a shared netlist and geometry model.

EccDB uses the entity and component storage model of [EnTT](../../../../third_party/entt/entt/entity/registry.hpp) for its in-memory database. EnTT allocates entity IDs, stores components by type and selects entities by their components. EccDB defines the design objects, maintains their relationships and coordinates edits through services.

Connectivity, placement and routed metal are related but updated independently. Moving a standard cell changes the physical location of its pins and the results of spatial queries. It leaves the net assignments and existing wire coordinates unchanged. These distinctions determine which records are stored together and which results tools must recompute after an edit.

## 1. Organization and lifetime

[Database](../../database/Database.h) handles import, export and diagnostics. Each open database owns a [ChipSession](../../session/ChipSession.h) containing technology, library, design, hierarchy and optional analysis results. Services access the stores through a shared `DatabaseContext` instead of duplicating the design for each tool.

| Store | Contents | References |
| --- | --- | --- |
| `TechStore` | Layers, via definitions and routing rules | Provides technology definitions to library and design |
| `LibraryStore` | Cell types, dimensions, pins, port shapes and obstructions | Port shapes reference layers |
| `DesignStore` | Instances, nets, placement, routes, constraints and fills | Instances reference cell masters; routes reference layers and vias |

Each store owns a separate `entt::basic_registry`. [TechRegistry](../../storage/tech/TechRegistry.h), [LibraryRegistry](../../storage/library/LibraryRegistry.h) and [DesignRegistry](../../storage/design/DesignRegistry.h) use `TechEntity`, `LibraryEntity` and `DesignEntity` respectively. Modules within a store share its registry. For example, the netlist and routing modules refer to the same net by `DesignNetId`. An instance refers to a master in another registry by `LibraryCellMasterId`.

Each occurrence of a cell master is an instance. Instances share master dimensions and pin contours but have separate placements, orientations and connections. This avoids repeating library geometry in large designs. Computing a placed pin shape therefore requires both the library definition and an instance transform.

Solid arrows indicate ownership. Dotted arrows indicate access to objects or data owned elsewhere. Services must not outlive their context and session.

```mermaid
flowchart TD
    Database --> ChipSession
    ChipSession --> TechStore
    ChipSession --> LibraryStore
    ChipSession --> DesignStore
    TechStore --> TechRegistry["TechRegistry · EnTT"]
    LibraryStore --> LibraryRegistry["LibraryRegistry · EnTT"]
    DesignStore --> DesignRegistry["DesignRegistry · EnTT"]
    ChipSession --> DatabaseContext
    ChipSession --> DesignHierarchyStorage
    ChipSession --> DomainPack
    InstanceService -.-> DatabaseContext
    ConnectivityService -.-> DatabaseContext
    DatabaseContext -.-> DesignStore
    DatabaseContext -.-> LibraryStore
    DatabaseContext -.-> TechStore
    DesignStore -.-> LibraryRegistry
    DesignStore -.-> TechRegistry
```

## 2. Netlist and connectivity

In the [two-gate design](../../tests/fixtures/pdk-derived/sky130hd/input/and2.def), `u0` and `u1` share an AND2 master. Both have an input named A, but `u0/A` connects to input net `a` and `u1/A` to internal net `link`. The library terminal defines name, direction and geometry. The instance terminal records the connection.

```text
DesignInstance(u1) ─── master ──────────────────► LibraryCellMaster(AND2)
       │                                                 │
       │ DesignInstanceTerms.values                      │ terms
       ▼                                                 ▼
DesignInstanceTerm(u1/A) ─── master_term ───────► LibraryMasterTerm(A)
       │           ▲
   net │           │ DesignNetInstanceTerms.values
       ▼           │
   DesignNet(link) ┘
```

The netlist supports lookup in both directions. An instance terminal identifies its net. A net lists instance and top-level terminals separately. Net `link` connects `u0/X` and `u1/A` with no top-level terminals. Net `b` also connects two instance terminals but has a top-level terminal B as well. Multiple physical port groups on a terminal still represent one logical endpoint.

Regular and special nets share an ID type. Terminals store independent `net` and `special_net` relations, which can coexist. On reconnection the [connectivity service](../../service/connectivity/ConnectivityService.h) selects the relation by target kind and updates membership on both the old and new nets. Updating one side alone would make forward and reverse queries disagree.

## 3. EnTT storage and indexing

An entity identifies a design object. Its components hold distinct sets of data. For example, [instance creation](../../storage/design/netlist/storage/DesignInstanceStorage.cpp) allocates one entity for `u1` and attaches two components: `DesignInstance` stores the master reference and placement, and `DesignInstanceTerms` stores an ordered list of terminal IDs. Each terminal is a separate entity because it has its own identity and connections.

EnTT maintains a [storage pool per component type](../../../../third_party/entt/entt/entity/storage.hpp). A sparse set maps an entity ID to a position in that pool. Component values are stored in pages. This layout allows a scan of instance positions without reading the terminal lists. Instances and terminals use `in_place_delete` so deleting one does not relocate another live record of the same type. This does not guarantee the stability of a vector inside a component.

The [netlist implementation](../../storage/design/netlist/storage/DesignNetlistStorage.cpp) distinguishes regular and special nets with EnTT views. Both carry `DesignNet`. Only special nets carry the `DesignSpecialNet` tag, and optional properties are stored separately in `DesignNetOptions`.

| Query | EnTT view |
| --- | --- |
| `regularNets()` | `_registry.view<const DesignNet>(entt::exclude<DesignSpecialNet>)` |
| `specialNets()` | `_registry.view<const DesignNet, const DesignSpecialNet>()` |

The view selects entities by component membership. EccDB then collects their typed IDs into the returned vector. Pin order, connectivity and routing semantics remain the responsibility of EccDB. The same distinction applies within a wire: the wire is an entity, while individual segments and vias are compact records within that wire rather than separate EnTT entities.

[EnttId](../../storage/common/EnttId.h) combines the registry entity type and the component type in a C++ ID. For example, `DesignInstanceId` and `DesignNetId` share the same underlying entity type but are not interchangeable. The AND2 master has five pins, so two instances and their pins consume twelve entities before counting nets or other objects. Choose the [design ID width](../../storage/design/schema/DesignEntitySchema.h) based on total entities, not instance count. The 32-bit mode has 20 index and 12 generation bits, providing roughly one million slots. The 64-bit mode uses 32 bits for each. Generations distinguish successive occupants of a slot.

[Name lookup](../../storage/design/netlist/storage/DesignNetlistStorage.h) resolves a string to a symbol ID and then searches the corresponding hash table for the object ID. An instance pin lookup uses the master ordinal and checks the master terminal ID. Only a mismatch requires scanning the instance's pin list.

A [net terminal list](../../storage/design/netlist/model/NetTermList.h) with up to 32 entries uses linear search and ordered removal. Appending entry 33 creates a map from terminal ID to position. Deletion can then fill the gap with the last entry and update the map without shifting the entire tail. List positions are therefore unsuitable as persistent IDs. The position map is released when the list shrinks to 32 entries.

## 4. Geometry and routing

Library shapes use cell-local coordinates. The design uses integer database units (DBU). Placing a pin requires a common unit system, rotation or reflection according to the instance orientation, and translation by the instance origin. Normalize rectangle corners after transformation. [Geometry transforms](../../storage/design/GeometryTransform.h) use wide intermediates and check the signed 32-bit coordinate range before narrowing.

Consider the first li1 rectangle of pin A in the [sample library](../../tests/fixtures/pdk-derived/sky130hd/input/and2.lef). At 1000 DBU/µm the cell width is 2300 DBU, with a local rectangle X range of [100, 775]. Instance `u1` is mirrored left to right (`FN`). Its rectangle therefore spans [X + 2300 − 775, X + 2300 − 100], where X is the instance origin.

| Object | Before (DBU) | After a 460 DBU shift |
| --- | ---: | ---: |
| Instance origin X | 4600 | 5060 |
| Pin rectangle X range | [6125, 6800] | [6585, 7260] |
| Existing route endpoint X | 6600 | 6600 |

The route ends at Y = 1200, inside [1075, 1325]. After the move its endpoint remains inside the rectangle, only 15 DBU from the left edge. A full contact check must also consider wire width, end extensions and other shapes on the layer. Netlist membership alone does not establish physical contact.

A [wire](../../storage/design/routing/component/RoutingComponents.h) stores segments, vias, patches and standalone points in separate arrays. An order table reconstructs their sequence. A route crossing layers might look like this:

```text
order[0] → segment[0]   M1 (0,0) → (800,0)
order[1] → via[0]       M1 → M2 @ (800,0)
order[2] → segment[1]   M2 (800,0) → (800,500)
order[3] → patch[0]     M2
```

Each four-byte order entry uses two high bits for the shape kind and 30 low bits for the array index. Segment, via and patch [base records](../../storage/design/routing/component/CompactWireBuffer.h) occupy 24 bytes each. Masks, via arrays and end extensions use additional storage as needed. Memory estimates must also account for wire objects, reserved capacity and indexes. Shape handles identify the wire slot, generation and order slot independently of traversal order.

Special nets can also own rectangles, polygons and vias directly. A complete inventory requires both wire and independent shape traversal. Counting vias must not count the individual layer shapes of a single via as separate occurrences.

## 5. Spatial queries and change notifications

The [instance spatial index](../../storage/design/netlist/storage/DesignInstanceSpatialIndex.cpp) uses an R-tree over placed, fixed and cover instances. Bounds depend on master dimensions, orientation and location, excluding halos and wires. Boundary contact counts as an intersection. Pin-level intersection requires a separate geometry check on the relevant layer.

The first query bulk-builds the tree. Later edits enqueue changed IDs. The next query removes the stored previous bounds and inserts current ones. The queue holds 256 changes. Overflow or a change without an identifiable instance invalidates the tree for rebuilding on the next read. Sorting the full result by ID makes query cost sensitive to the number of hits.

The [context](../../service/context/DatabaseContext.cpp) sends synchronous notifications to maintain tool caches. On deletion, an observer can inspect the old position before the edit and use the ID for cache eviction afterward. One notification may cover multiple objects.

```mermaid
sequenceDiagram
    participant Caller
    participant InstanceService
    participant DatabaseContext
    participant DesignStore
    participant Observer
    Caller->>InstanceService: destroy(instance)
    InstanceService->>DatabaseContext: writeGuard()
    InstanceService->>DesignStore: check relations
    InstanceService->>DatabaseContext: notifyBefore(change)
    DatabaseContext->>Observer: beforeChange(change)
    InstanceService->>DesignStore: detach terms and retire instance
    InstanceService->>DatabaseContext: notifyAfter(change)
    DatabaseContext->>DatabaseContext: revision++
    DatabaseContext->>Observer: afterChange(change)
    InstanceService-->>Caller: true
```

`context.revision()` tracks published design changes. Instance and geometry indexes use separate versions: a width rule change may affect metal bounds without moving a cell. For a consistent view across readers, `freezeReads()` prevents edits without copying the design. Access control alone does not roll back multi-step edits.

## 6. Persistence and restoration

The native format stores technology, library and design in separate files and restores them in dependency order. Symbols, entities, components and ordered connection lists are persisted. Name indexes, terminal ordinals, position maps and constraint references are reconstructed. The spatial tree is built on demand.

The [importer](../../io/binary/BinaryDatabaseImporter.cpp) checks file kind, schema version and entity width before [DesignStore](../../storage/design/DesignStore.cpp) binds the unique design root. Full consistency checks run separately through `validate()`, avoiding a scan of all relationships on each open.

The [v3 archive](../../io/binary/v3/BinaryV3Archive.h) can include hierarchy and analysis data in one bundle and supports selective chunk reads. For both formats see [C++ integration](guide.md).
