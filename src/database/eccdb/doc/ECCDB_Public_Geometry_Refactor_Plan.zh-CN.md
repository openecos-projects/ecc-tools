# ECCDB 公共几何类型与存储精简设计

日期 2026-12-11。本文是公共几何重构的前置设计和交接依据。目标是减少重复的几何生命周期管理、缩短跨域查询路径、让每类对象拥有自己原始几何，并保留 ECCDB 面向 iRT、iDRC、iRCX、iEMIR、iMJ、DEF/GDS 和 CXX backend 的权威数据能力。

本文是持续实施计划和交接依据，不把未完成的阶段写成完成。必须满足的消费者需求见[公共几何需求规格](ECCDB_Public_Geometry_Requirements.zh-CN.md)。配套类图、时序图和目录关系见 [公共几何重构 UML](ECCDB_Public_Geometry_UML.zh-CN.md)。公共几何统一使用 Point、Rect、Polygon；PlanarGeometry 保存分组值。Boost traits 与 Polygon 校验已有定向回归。`PolygonRectDecomposer.*` 已收敛到 `storage/common`，原 `storage/geometry` 的重复声明已删除。G2 Library Port/OBS、G4 Tech Via 和 Design 几何均已改为 owner 持有，运行时独立几何池已移除，阶段完成状态仍以第 8 节和 daily 中的证据为准。

## 2026-12-12 可信归档读档调整

PG-045 已接入原生三文件、v3 和内存克隆。以前各阶段提到的恢复时全量业务检查改由调用方按需执行。格式和版本以第 21 节为准。见[打开时序](ECCDB_Public_Geometry_UML.zh-CN.md#可信归档的打开与显式诊断)。

- [根绑定](../storage/design/DesignStore.cpp)只恢复状态、派生索引和计数。端点序号未进归档，读档仍需按实例内的顺序回填。Fill 按最大序号恢复追加位置，无需排序。紧凑 Wire 在读入时直接检查下标范围，不展开 Shape。
- [DesignStore::validate()](../storage/design/DesignStore.cpp) 和 [LibraryStore::validateRestoredGeometry()](../storage/library/LibraryStore.cpp) 供测试与诊断使用。写入、编辑、DEF 导入回滚继续执行相应约束。若通过裸 registry 写入错误数据，业务错误可能延迟到显式诊断或实际访问才暴露。
- [v3 单文件](../io/binary/v3/BinaryV3Archive.cpp)读入不重算内含域指纹。独立 v3 Library/Design 仍校验外部依赖，写入保留指纹字段。原生三文件不计算这些指纹。

## 2026-12-12 全库审查

[整体架构审查](ECCDB_Core_Architecture_Review.zh-CN.md)补充三域持有、归档、业务修改和工具读取的关系。第 20 节记录局部类型合并的顺序。Viewer 布线提交和完整设计持有已接通。归档要求见[第 21 节](#21-2026-12-12-全库精简实施)，目录和调用接口以[第 22 节](#22-公共目录和依赖收敛)为准。

## 1. 精简目标

重构前的重复主要来自四层。

1. 几何值由 `Point`、`Rect`、点集和多个业务 payload 分别表达，公共算法在不同目录重复实现。
2. Tech、Library、Design 的很多原始几何都通过 `GeometryRegistry` 为每个 primitive 创建 EnTT entity，再由所属组件保存 ID 列表。
3. `DesignGeometryStorage` 需要根据 owner domain、kind 和 payload 类型分发，删除时还要维护多个对象的 ID 列表和失败回滚。
4. `PhysicalDesignService` 同时承担跨域物理计算和大量 Store 薄转发，Viewer 派生 Shape、LOD、缓存已经移到 CXX backend。

精简后的判断标准如下。

| 标准 | 具体要求 |
| --- | --- |
| 数据只有一个权威副本 | LEF/DEF 原始坐标由拥有它的业务对象保存。实例坐标、Via 各层轮廓、包围盒和屏幕 Shape 都是计算结果 |
| 生命周期跟随 owner | Port、OBS、Via 定义、Fill、Blockage、特殊网 geometry 的删除和替换由对应 Store 完成 |
| 公共几何没有数据库依赖 | `Point`、`Rect`、无孔 Polygon、基础集合和 Boost traits 不依赖 EnTT、Net、Layer 或 Viewer |
| 需要独立编辑寻址的记录保留稳定句柄 | Wire 的 Segment/Via/Patch 使用现有紧凑槽位。需要跨操作引用的特殊网记录采用 owner 内部槽位或明确的业务 ID |
| Viewer 不回写派生 Shape | CXX backend 建立空间索引、LOD、投影和缓存。ECCDB 只发布 revision/geometry epoch |
| 可验证地删除代码 | 每次删除必须有调用方审计、归档读写审计和定向构建证据 |

## 2. 公共几何数据结构

### 2.1 基础值类型

公共类型放在 `storage/common`。它们使用 DBU 坐标，默认采用 `int32_t`，涉及平移、面积或包围盒计算时在算法内部提升到 `int64_t` 或 `__int128`。

```cpp
struct Point {
  int32_t x = 0;
  int32_t y = 0;
};

struct Rect {
  int32_t ll_x = 0;
  int32_t ll_y = 0;
  int32_t ur_x = 0;
  int32_t ur_y = 0;
};

// 一个无孔源轮廓，保存 LEF/DEF 原始点序。
struct Polygon {
  std::vector<Point> points;
};

```

`Point` 注册为 Boost.Geometry point，`Rect` 注册为 box。`Polygon` 是一个无孔线性环，注册为 Boost.Geometry ring。目标环视图以 open 表示，末边隐含闭合。Boost 的绕向是类型常量；接受两种源点序时，选择匹配绕向的只读视图，或在临时副本规范化。需要面积、并集或布尔运算的入口先验证闭合、绕向、自相交和退化条件，算法不得静默改写源点序。

Boost 只提供算法实现。ECCDB 自己保留 DBU 范围、矩形边界相交规则、溢出检查和序列化字段名。空间索引可以把 `Rect` 转换为 64 位 Boost box，以便进行安全的宽坐标查询。

### 2.2 按业务对象组织集合

G1 的公共类型名为 `Point`、`Rect`、`Polygon`。Port/OBS 的层条款内嵌 `PlanarGeometry geometry`，矩形和多边形通过 `geometry.rects` 和 `geometry.polygons` 读取。Tech Via 三层的批量写入仍可使用写入端现有输入结构。依据见[集合使用审计](ECCDB_Geometry_Storage_Survey.zh-CN.md#集合使用审计)。

```text
LibraryMasterPort entity
└── LibraryMasterPort component
    ├── layer_clauses[]
    │   ├── layer: TechLayerId
    │   └── geometry: PlanarGeometry
    │       ├── rects[]: Rect
    │       └── polygons[]: Polygon
    └── vias[]: LibraryViaPlacement

LibraryCellMaster entity
└── optional LibraryMasterObs component
    ├── layer_clauses[]
    │   ├── layer: TechLayerId
    │   ├── spacing/width attributes
    │   └── geometry: PlanarGeometry
    │       ├── rects[]: Rect
    │       └── polygons[]: Polygon
    └── vias[]: LibraryViaPlacement

DesignNet entity
└── special geometry component
    ├── next_shape_id: uint64
    └── shapes[]: {local serial, variant<DesignNetRectangle, DesignNetPolygon, DesignNetVia>}

DesignWire entity
└── compact routing component
    ├── order[]
    ├── segments[]
    ├── vias[]
    ├── patches[]
    └── cold path attributes
```

Port 和 OBS 的层条款必须保留源顺序。同一层出现多个 OBS 条款时，不能合并，因为每个条款可能有不同的 `SPACING`、`DESIGNRULEWIDTH`、`WIDTH` 或 `EXCEPTPGNET` 属性。Fill 保存 Layer 的 Rect/Polygon 或 Via 的引用和落点，条款顺序由 Fill 记录。Wire 使用专用紧凑记录，保留 Path 顺序、来源路径、Via 定义、阵列和编辑寻址。

### 2.3 哪些对象仍需要 entity

EnTT entity 的价值是业务对象身份、关系和生命周期。它不应再自动代表每一个简单几何 primitive。

| 对象 | 是否保留 entity | 原因 |
| --- | --- | --- |
| Net、Wire、Instance、Master、Port、Term、Via 定义 | 保留 | 有名称、关系、编辑和跨模块引用 |
| Library Port/OBS 的矩形和无孔 Polygon | 不单独建 entity | 跟随 Port/OBS 替换和销毁，调用方不需要跨操作持有单条 primitive 身份 |
| Tech 固定 Via 的各层轮廓 | 第一阶段保留原有关系，第二阶段评估按 Via 定义值存 | iRT、iDRC、iRCX 需要共享 Via 定义，迁移前先清点 ID 消费者 |
| Wire Segment/Via/Patch | 不创建独立 geometry entity | 已有 `DesignWire` 紧凑数组和 `ShapeHandle`，编辑需要的是 Wire 槽位和 order index |
| 特殊网独立 Rect/Polygon/Via | 暂时保留业务类型和 owner 内部顺序 | DEF/GDS、iDRC、iRT、iEMIR 和 CXX 需要源顺序和可定位记录。完成编辑用例后再评估本地槽位替代 registry ID |
| Die/Core boundary、Region、Blockage、Fill | 由所属 Design 组件持有 | 删除约束和归档语义都属于所属 Store |

## 3. 目标类图

```mermaid
classDiagram
  class Point {
    +int32 x
    +int32 y
  }
  class Rect {
    +int32 ll_x
    +int32 ll_y
    +int32 ur_x
    +int32 ur_y
    +normalized()
    +contains()
    +intersects()
  }
  class Polygon {
    +vector~Point~ points
    +validate()
    +bounds()
  }
  class PlanarGeometry {
    +vector~Rect~ rects
    +vector~Polygon~ polygons
    +empty()
  }
  class LibraryMasterPort {
    +vector~LayerGeometry~ layer_clauses
    +vector~LibraryViaPlacement~ vias
  }
  class LibraryMasterObs {
    +vector~LibraryObsLayerClause~ layer_clauses
    +vector~LibraryViaPlacement~ vias
  }
  class LayerGeometry {
    +TechLayerId layer
    +PlanarGeometry geometry
  }
  class LibraryObsLayerClause {
    +TechLayerId layer
    +uint32 flags
    +int32 spacing
    +int32 design_rule_width
    +int32 path_width
    +PlanarGeometry geometry
  }
  class DesignWire {
    +vector~uint32~ order
    +vector~CompactRouteSegment~ segments
    +vector~CompactRouteVia~ vias
    +vector~CompactRoutePatch~ patches
  }
  class CxxBackend {
    +project(viewport)
    +hitTest(point)
    +editWire(command)
    +invalidate(revision)
  }
  Point <-- Polygon
  PlanarGeometry *-- Rect
  PlanarGeometry *-- Polygon
  LayerGeometry *-- PlanarGeometry
  LibraryObsLayerClause *-- PlanarGeometry
  DesignBlockage *-- PlanarGeometry
  DesignFill *-- PlanarGeometry
  TechViaGeometry *-- "3" PlanarGeometry
  TechLayerId <-- LayerGeometry
  TechLayerId <-- LibraryObsLayerClause
  LibraryMasterPort *-- LayerGeometry
  DefFloorplanExtensions *-- LayerGeometry : slots
  LibraryMasterObs *-- LibraryObsLayerClause
  CxxBackend ..> LibraryMasterPort : reads source
  CxxBackend ..> DesignWire : projects source
```

Wire 仍以紧凑数组保存，CXX backend 或物理服务按需把它展开成公共 `Rect`、线段或 Via 层轮廓。

## 4. 目标查询和编辑路径

```mermaid
sequenceDiagram
  participant Import as LEF/DEF importer
  participant Store as owning Store
  participant DB as ECCDB
  participant BE as CXX backend
  participant UI as Rust Viewer
  Import->>Store: parse and validate Point/Rect/Polygon
  Store->>DB: emplace owner component with source geometry
  UI->>BE: query viewport or hit test
  BE->>DB: read owner component and compact Wire
  BE->>BE: build projection, R-tree, LOD and cache entry
  BE-->>UI: render batch and source owner IDs
  UI->>BE: edit Wire/PDN/Via
  BE->>DB: validate and mutate authoritative source record
  DB-->>BE: revision and geometry epoch change
  BE->>BE: invalidate affected index and projection
  BE-->>UI: updated batch and edit result
```

ECCDB 不负责屏幕 Shape、相机 LOD、GPU buffer、Viewer selection 或持久化 Overview。它仍负责源几何合法性、业务关系、工具物理枚举、权威修改、DEF/LEF/GDS 和 v3 权威读写。

## 5. 影响范围

### 5.1 必须迁移的调用方

| 范围 | 当前依赖 | 迁移动作 |
| --- | --- | --- |
| LEF importer | `GeometryInput`、DomainGeometryStorage、Library registry | 输入直接构造公共值，Store 负责校验并挂到 Port/OBS/Via 定义 |
| LEF exporter | 通过 ID 查 registry 后写 Rect/Polygon/Via | 遍历 Port/OBS 条款中的值，保留源顺序和属性 |
| iRT/iDRC/iRCX/iEMIR | `PhysicalDesignService`、`GeometryRegistry`、Port/OBS ID | visitor 直接读取 owner 组件，放置和 Via 展开函数继续保留 |
| iMJ | Cut/Flatten 追加或回滚 SPECIALNET 记录，Cut/MetalFill 更新 Fill | SPECIALNET 写入归 Routing Store/Service，回滚同时携带 Net ID 和源记录 ID。Fill 写入归 FillService，由 Fill owner 通知失效 |
| DEF/GDS exporter | `forEachNetGeometry` 和实体 payload | 特殊网迁移前保持兼容 visitor，完成后由 Net 的类型化集合提供同一顺序 |
| Binary v3 | registry snapshot、GeometryPod、Library Master POD | 先实现新组件的读写，再删除旧 registry snapshot。字段版本和旧包读入策略单独登记 |
| C/C++/Python SDK | GeometryShapeId、实例查询和几何批次 | 保留工具必要的实例查询和原始访问。Viewer 专属 Shape、Occurrence、LOD API 不回迁到 ECCDB |
| Studio CXX backend | `GeometryShapeId`、Wire `ShapeHandle`、Pin projection | 让 backend 使用稳定 owner ID 和 Wire 紧凑句柄，构建自己的 Shape 索引和缓存 |

### 5.2 只读调用方和编辑调用方的区别

只读工具只需要按层遍历几何值和计算包围盒，可以直接从所属组件读取。编辑器需要知道修改的对象、影响的 Net/Instance 和失效范围。不能因为几何值统一，就删除 Wire 的 `ShapeHandle` 或所有业务对象 ID。

## 6. 可删除、可合并和必须保留的代码

| 代码或职责 | 处理建议 | 删除条件 |
| --- | --- | --- |
| `GeometryRegistry::create/destroy/get/contains` 对 Library Port/OBS primitive 的使用 | 删除并由 Port/OBS Store 直接管理值 | LEF、Binary、iRT、iDRC、LEF exporter 全部不再请求这些 ID |
| `LibraryPortLayerGeometry::vector<GeometryShapeId>` | 迁为内嵌的 `PlanarGeometry` | Port 更新、OBS 追加和异常回滚已改为组件级替换 |
| `LibraryObsLayerClause::geometry` | 迁为内嵌的 `PlanarGeometry` | OBS 条款顺序、属性和 Via 往返测试通过 |
| `DomainGeometryStorage::append/appendTrusted/destroy` | 按域拆成值校验与 Via 定义存储 | 三个域都已迁到 owner；SPECIALNET 的独立源记录在 Net 内寻址 |
| `GeometryEntity` 公共 metadata 的 owner/kind/layer | 从已迁移的 Library payload 删除 | 实时读取方已迁到条款和 owner 组件；历史实体 metadata 在二进制解码边界恢复 |
| `DesignGeometryStorage::shape()` 的多类型 registry 分发 | 已删除 | Wire 和 Design primitive 的读取已分别进入 Routing/Net/owner Store |
| `DesignGeometryStorage::destroy()` 的 owner switch | 按所属 Store 拆散 | 每种 owner 的删除约束和通知已由对应 Store 覆盖 |
| `ShapeHandle` 的 compact Wire 编码 | 保留 | Wire 编辑、CXX hit-test、Replay source path 或工具调用仍需要稳定定位 |
| `SpatialRTree`、`SpatialQuery` | 保留公共查询算法或迁至 CXX | ECCDB 实例索引和工具的真实范围查询仍使用时不能删除。Viewer Shape 索引不应放回 ECCDB |
| `PolygonRectDecomposer` | 放入 common 算法模块 | iDRC、iRT、iRCX、iMJ 仍需要 LEF Polygon 的矩形覆盖时保留 |
| `GeneratedViaGeometry`、`GeometryTransform` | 前者归 Design Via，后者归 Design 公共放置变换，见第 12 节 | 物理工具和 CXX 仍需逐层 Via 和 DEF 朝向变换 |
| `PhysicalDesignService` 薄转发 | 删除或迁到直接 Store | 所有调用方都能访问同一 Store，且没有统一校验、组合或变换语义时才能删 |
| Viewer LOD、Render/Overview、GPU buffer 和屏幕 Shape | 继续留在 CXX backend | ECCDB 不再保存或维护 Viewer 派生数据 |

## 7. 归档和版本策略

G1 只调整内存值类型和算法适配，维持既有字节合同。G2 改 Library 布局之前，先确定原生恢复所用快照和独立读者所用 POD 表的版本分派。若持久字段不兼容，沿用现有版本机制区分新旧布局，旧档在读取边界转换。Design 域单独处理。

新写入的 Library schema 7 直接保存 Port/OBS 的几何值和所属组件，移除 schema 6 写入时临时建的历史几何池。v3 `kLibMastersPod` 的 minor 1 只升级其 C++ 恢复用 archive section，公开 Master/Term/几何 POD 表布局延续 major 1。native schema 6 与 v3 minor 0 继续在读档时转换。拆分 v3 必须配对同次导出的各域文件，归档依赖指纹以实际读取的原始字节校验。

Design schema 22 和 v3 Floorplan minor 3 将 Rect、Polygon 和 Via Fill 的来源值与顺序写进同一个 Fill 组件。此前分散在 Fill entity、附属组件和 Root 扩展的值在读取边界转换。旧档的输出次序以原格式可还原的顺序为准。Wire 使用原归档字段，保存时沿 Net 的 Wire 顺序输出。

归档检查必须覆盖以下组合。

1. LEF 导入、LEF 导出、重新导入，矩形、Polygon 点序、OBS 条款属性和 Via 放置一致。
2. 三域写出、三域读入，Port/OBS 的 Master 共享关系和实例放置投影一致。
3. v3 保存、重开和 CXX backend 重建，owner ID、Wire source path、层和包围盒一致。
4. 旧 v3 读入。若旧包仍含 registry snapshot，转换层只在读入时展开到新的 owner component，不能让运行时继续维护两套权威数据。
5. Binary 输出只保存权威源数据。CXX cache、LOD 和 Overview 绑定独立的 cache schema、输入 revision 和算法版本。

## 8. 阶段计划和交接条件

| 阶段 | 工作内容 | 交接条件 |
| --- | --- | --- |
| G0 文档和基线 | 固定本地两仓提交、远程 v2 差异、未提交草案和调用矩阵 | 设计文档、类图、删除矩阵和影响列表已审阅 |
| G1 common 几何 | **已实现，定向验证通过**。定义 Point/Rect/Polygon、Boost traits、验证和序列化契约 | G1 阶段 ASan/UBSan 11/11；最终独立 PublicGeometryTest 7/7，含完整 DBU 范围分解及点序检查 |
| G2 Library Port/OBS | **已实现，定向验证通过**。组件直接持有值，迁移 LEF、物理枚举、导出、iDRC/iRT/iEMIR 和 v3 | 本轮 LEF 往返/错误回滚 3/3、owner/物理服务 15/15、原生 archive 3/3、legacy/v3 Library archive 7/7、v3 archive 8 passed/1 fixture skipped。iDRC/iRT/EMIR 语法和共享核心已编译。ICS55 三域和 v3 往返、真实四 LEF 的 GCD 工具投影已通过 |
| G3 Wire 和 CXX 编辑 | CXX 与 Rust bridge 已有 preview/apply，支持紧凑 Segment 和 Via 的平移、revision 校验及 fixed/cover 保护。源码入口是 Session::preview_route_translation 和 apply_route_translation。普通窗口由 Rust 面板调用 CXX，按源句柄编辑并重查选区 | Xvfb 已实测普通与 PDN 的 Segment/Via 共四次移动、fixed 拒绝、保存及第二进程重开。stale 拒绝由 Rust→CXX 回归覆盖。 |
| G4 其余 Tech/Design 几何 | Tech Via、Design 区域、顶层 Pin、Design Via、Guide、Track 和 SPECIALNET 已由 owner 持有。SPECIALNET 记录格式见第 16 节。native Design 写 21，v3 geometry 私有区写 minor 2 | 已通过 Design 与 v3 定向归档；跨仓 CXX 投影与 ICS55 GCD 真实输入已有验证 |
| G5 清理服务和旧实现 | 两个旧几何存储目录和运行时几何池已移除。Wire 句柄由 Routing 定义；通知使用业务 owner 和布线句柄。历史池由 binary reader 临时创建。Track/GCell 枚举归 Floorplan；Wire、SPECIALNET 源条款及布线包围盒归 Routing。名称查询直接走所属 Store。物理服务仍共用跨域放置和逐层 Via 投影 | 核对 SDK、CXX 和实际 adapter 的构建及验收范围 |
| G6 集中验收 | headless 鼠标键盘、截图、旧 DB trace、test10 RSS/耗时和 Release 构建 | 实测含 routed test10 普通窗口、精确查询、跨进程缓存与小网四类编辑，详见第 10 节 |

开发期只做针对当前阶段的编译和定向测试。G2–G5 全部接通后集中执行真实窗口和性能验证。每个阶段在 daily 记录输入、版本、配置、结果、RSS/耗时、故障原因、修复和未完成事项。

## 9. 初步规模估计

立项估算时 `storage/geometry` 约 1,674 行，`service/geometry` 约 1,684 行。预计影响如下，数值是源码范围估计，不是实测收益。

| 目标 | 当前范围 | 预估净变化 |
| --- | --- | ---: |
| Library Port/OBS 子实体生命周期 | `MasterPortStorage.cpp`、`CellMasterStorage.cpp` 共 601 行 | 减少 100–170 行 |
| Library primitive registry 层 | `GeometryRegistry`、Domain payload、Domain storage 的 Library 部分 | 删除或迁出约 250–420 行，扣除 Tech/Design 仍需保留的共用部分 |
| Design geometry 总门面 | `DesignGeometryStorage.cpp/.h` 约 556 行 | 分批迁移后预估减少 180–300 行。必须扣除 Wire 分发、边界校验和删除约束 |
| PhysicalDesignService 薄转发 | 43 个候选定义，约 215 行实现 | 预估减少 80–150 行，取决于调用方迁移 |
| CXX backend | 视口索引和投影 | 增加 owner 查询、编辑失效和独立缓存代码，不能以 ECCDB 行数减少代替总系统复杂度 |

真正的收益指标是单一所有权、减少 EnTT primitive 数、减少 registry 查表、缩短更新回滚路径和更明确的模块依赖。最终必须用真实 LEF/DEF、三域和 routed test10 量测实体数量、归档字节、冷/热打开、查询和编辑 RSS/耗时。

## 10. 集中验收与交接

- G1 的公共值运算、Boost traits、源点序和序列化已通过定向回归及 sanitizer。G2/G4 的 ICS55 三域及 v3 往返、大尺寸 routed test10 保存重开和字节稳定性已验证。旧文件在 IO 边界转换为 owner 值。
- G5 的 iDRC、iRT、iMJ、iFP、iRCX 与 iEMIR 已有真实工具目标验收。iEMIR 已按 PG-023 支持 Manhattan SPECIALNET Polygon、Pin 和 Via 的多边形，并明确拒绝其线段模型无法表示的斜边电源导体。
- G3 普通窗口已经接到带 revision 的 CXX 写入口。选区刷新修复后已完成四种源记录的实际移动与跨进程重开；fixed 拒绝有画面证据。
- G6 在真实框选中发现 Die/Core 内部也会误选边界。CXX 现按轮廓计算框选，保留单击背景命中规则。Xvfb 上替换选择、Shift 追加、Ctrl 切换与 Escape 清空均通过，选区和高亮一致。
- G6 普通 test10 已取得真实平移、选中 owner、窗口 RSS、查询计时与零旧库事件。首屏与无界最近查询退化、远景纹理差异作为实测结果保留。该组大设计测量未控制 OS 冷缓存。
- G6 对比同源 routed test10 的编辑、保存和重开。核对句柄、Net/Wire、Path 与路由计数。小网窗口回放覆盖四类编辑，test10 的窗口编辑到画面刷新的耗时待测。

## 11. 代码组织与第一条迁移路径

第 11–15 节按实施顺序保留迁移前的调用方审计、设计选择和阶段证据。当前源码状态见第 8 节。

**建议先完成一条可以闭环的路径：导入一个 LEF Master，读取其中一个 Port，替换它，保存再打开。** 同一条路径中能去掉跨模块的实体分配、反查和释放，才算结构简化。单纯移动目录不计入收益。

| 代码位置 | 目标职责与改法 | 迁移后应能删掉的负担 |
|---|---|---|
| `storage/common/GeometryTypes.h` 及轻量 Polygon 定义 | 复用 Point、Rect 与已有 DBU 语义。Polygon 只拥有有序顶点。Boost 适配放在算法使用方显式包含的头中；读取简单坐标无需引入 Boost 或 EnTT | 清点同义的输入 Polygon 和持久 Polygon。保留 Binary schema 所需的读档映射后归并 |
| `storage/library/{master_port,cell_master}` 的 model 和 storage | 维持两种条款类型。Port 条款保存 layer 和 geometry，OBS 另有规则属性。Via placement 是两者已有的值类型，保留在各自条款列表外。输入和组件复用相同条款定义；Port 的父 Term 引用由 Store 绑定 | 两套只为把条款值转换成 ID 的 materialize/destroy 循环，以及重复的输入条款结构 |
| `storage/library/master_term` 与 LibraryStore 构造 | 查所有级联销毁。Term 删除仍更新父子和名称索引；Port 的 vector 随 Port 实体析构 | Term 级联删除已改为释放 Port 及其内嵌值，已去掉 Term Store 的几何池依赖。[级联删除](../storage/library/master_term/storage/MasterTermStorage.cpp#L272) |
| `storage/tech` 与 `library/common/LibraryGeometry` | Tech 和 NDR Via 的三层写入保留局部分组。Library 引用 Tech Via 时共用一个有效性检查；当前 LibraryViaPlacement 表达 Via 定义和原点，其 MASK 支持单独评估 | G2 完成后，Library Via 放置的 registry traits 在归档及直接读者清点后退役。[Library Via](../storage/library/LibraryGeometry.h) |
| `io/lef`、`io/binary` | LEF 解析负责单位换算、名称解析和 PATH 展开，直接填充目标条款。LEF 输出按条款写出。Binary 编码、旧格式解码留在 IO 层，复验 v3 读表与原生恢复两条路径 | 持久 Store 无需了解 staging、二进制行号或历史几何 ID。[LEF 写入准备](../io/lef/LefLibraryImporter.cpp#L704) · [v3 读表写出](../io/binary/v3/TechLibraryChunks.cpp#L67) |
| `service/geometry`、adaptors 和 Studio CXX | 读原始局部值的调用方直接迭代条款；需要放置实例或逐层 Via 的消费者继续共享物理枚举。iRT/iDRC 的矩形覆盖仅在消费端生成，CXX 管理自己的投影序号、选择及缓存 | 逐条 kind 查询和子 ID 到坐标的反查。先迁移 Library 读取分支，Tech/Design 仍使用同一 helper 的路径单独核对。[iRT](../adapters/irt/RTInterfaceEccdb.cpp#L431) · [实例 Pin 投影](../../../../../ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/pin_projection.cpp#L16) |

**写操作。** 先准备完整条款并校验层、Via 引用和几何，成功后移动到组件。更新 Port 保留父 Term 和 Port ID；校验失败后旧组件和父子索引仍可读取。创建 Port 时仍要保证注册实体和挂入 Term 同时成功。OBS 追加先为两个目标列表准备容量，保留原有条款顺序；失败时不发布半批几何。只有无法复用这些语义的 owner 才需要独立写接口。[Port 的创建与更新](../storage/library/master_port/storage/MasterPortStorage.cpp) · [OBS 追加](../storage/library/cell_master/storage/CellMasterStorage.cpp#L188)

**读操作。** LEF writer 需要原始点序，iRT 需要分层矩形覆盖，Viewer 需要实例坐标和投影身份。这三个结果可以来自同一个 clause。先保留直接循环；遇到两处相同的变换、溢出规则或分解算法，再提取语义明确的函数。CXX 当前用实例端子、Port、类型和序号组织 Pin 投影；Port 替换或会话重开后应重查，序号不能作为独立、永久的库几何 ID。

**第一批收尾。** 用同一个含重复 M1 OBS 条款、Polygon、Via 和两个不同朝向实例的 Master，核对导入、局部遍历、实例投影、Port 替换失败后的原值以及三域/v3 重开。单独覆盖“删除 Term 后级联释放多个 Port”。搜索 Library 创建、更新、级联删除、LEF 失败回滚、直接 adapter 和 archive 读写的旧 ID 依赖；将剩余命中按历史解码或生产访问登记。公共几何名称、traits 和布局稳定后再考虑下一类 owner。

## 12. 两个 geometry 目录按调用方拆分

下表是目标归属。现有对象的写锁、变更事件、删除约束和显式诊断应随操作一并迁移。单纯移动文件不计为精简。

| 当前实现 | 目标与退役条件 |
|---|---|
| DomainGeometryStorage 的 shapeCount(span) | 已删除未使用的 `DomainGeometryStorage.h`，并移除 Tech 目标对旧 geometry object 目标的依赖。TechViaMasterStorage 的同名业务方法仍按 Via owner 值实现。Design 的运行时 registry 也已删除；历史格式的私有 registry 由 IO 使用 |
| RouteViaArray、GeneratedViaGeometry | 前者按 Wire 阵列枚举 Via 摆放位置，归 design/routing 的公共读接口。后者按 DesignGeneratedVia 计算单个定义的 enclosure 和 cut，归 design/routing/via。iRT、DRC、抽取和 CXX 复用同一公式 |
| DesignGeometryValidation、GeometryTransform | 前者由 DieArea 和 CoreArea 写入口共同使用，归 design/common 的边界校验。后者依赖 DesignOrientation，归同层的放置变换。都无需操作 DatabaseContext |
| DesignInstanceSpatialIndex、SpatialRTree、SpatialQuery | 实例树随 Design 的实例编辑维护，归 design/netlist 或 DesignStore 附近。通用 R-tree 适配与查询结果类型由 ECCDB 和 CXX 共用；Viewer 自身的 Shape 树由 CXX 持有 |
| DomainGeometryComponents、DomainGeometryStorage、GeometryEntity、GeometryRegistry、ShapeHandle、DesignGeometryStorage | Port/OBS 先退出子实体生命周期；Tech Via 和 Design 的所有 owner 已迁移。历史归档解码使用私有 registry。Wire 编码句柄只表示实时布线，不再与历史 ID 互转 |
| GeometryEditService、GeometryMutation | iMJ MetalFill 和 DefCut 的 Fill 操作进入 `FillService`。Cut/Flatten 已知道 Net，使用 `RoutingService::destroyNetShape(net, id)`，保留源顺序、最后一条删除及 before/after 通知。Wire 由紧凑句柄解出 Wire owner，从 Wire 取 Net 后发布同一协议。移除只为通用删除存在的 owner switch 和 `GeometryMutation`，其余对象继续使用各自 Store 的写入口 |
| PhysicalDesignService | 名称查询直接走 Netlist、Library 或 Tech。网格归 Floorplan。Net 内的紧凑 Wire 枚举和 SPECIALNET 条款枚举统一走 Routing Store。跨 Tech/Library/Design 的已放置 Pin/OBS 枚举及 Via 展开共用物理服务 |

紧凑 Wire 删除前检查句柄是否仍存活。iMJ 的特殊网回滚使用 Net ID 和独立记录 ID。整网删除直接由 Routing 清理所属记录，再删除 Net，避免逐条在同一列表中搜索。当前定向回归检查了保序、错 Net 拒绝、变更通知、最后一条移除和 DEF/Binary 重开。iMJ 工具回归覆盖了混合 SPECIALNET 的 Cut 替换路径。[Routing 写入](../storage/design/routing/storage/DesignNetGeometryStorage.cpp) · [Cut 回滚与删除原记录](../adapters/imj/DefCutEccdb.cpp) · [FillService](../service/fill/FillService.cpp) · [放置 OBS 读取](../service/geometry/PhysicalDesignService.cpp#L691)

## 13. G4 第一候选：Tech Via 轮廓值化

源码审计确认，固定 Via 与 NDR Via 都以 `TechViaMasterId` 作为业务身份。原 `TechViaGeometry` 中 bottom/cut/top 三个 `vector<GeometryShapeId>` 仅指回同一个 Via 的 EnTT 几何 payload；调用方不单独编辑或长期持有其中的 primitive ID。因此已按 owner 直接持有 `PlanarGeometry`。`bounding_box` 是同一源值的派生字段，在构造时计算，不能变成第二个可独立写入值。

影响面已经定位如下，迁移要作为一个完整批次：

| 位置 | 当前调用 | 目标 |
|---|---|---|
| `storage/tech/via_master/model/ViaMasterComponents.h` | 三个 GeometryShapeId 数组 | 三个直接值 `PlanarGeometry`，保留层归属和轮廓点序 |
| `storage/tech/via_master/storage/ViaMasterStorage.cpp` | materialize/rollback/destroy；rect 和 polygon accessor 逐 ID 扫描 | 共享值校验、值访问器直接读数组、删除手动子实体清理 |
| `storage/tech/non_default_rule/storage/NonDefaultRuleStorage.cpp` | NDR Via 重复 materialize 和 rollback | 复用同一个 TechViaGeometry 值构造与校验入口，仍由 NDR owner 维护定义 ID 关系 |
| `service/geometry/PhysicalDesignService.cpp`、`storage/design/routing/storage/DesignRoutingBounds.cpp` | 对 Technology geometry registry 做 kind/type 查找并变换 | 遍历 rects/polygons 值并在 visitor 边界投影 |
| `adapters/idrc/DRCInterfaceEccdb.cpp`、`adapters/irt/RTInterfaceEccdb.cpp`、`io/lef/LefTechExporter.cpp`、`io/binary/v3/TechLibraryChunks.cpp` | 每个 ID 再判 kind 并取坐标 | 直接迭代每层 rects/polygons；v3 仅写原始轮廓与投影表 |
| native Binary、v3 archive、LEF importer rollback | 新写入的 native Tech schema 13 保存 owner 值；schema 12 和 v3 历史快照仍可能保存 GeometryShapeId | `BinaryDatabaseImporter` 在读档边界把历史 Tech v12 几何 DTO 恢复为 `TechViaGeometry` 值，运行时不保留旧 Tech geometry pool。v3 继续保留旧依赖指纹校验，值化后的新块不再写 Tech registry。LEF importer 的回滚只恢复 owner 组件 |

Tech 批次已完成 LEF 导入导出往返、native/v3 旧档恢复、NDR 共享 Via 引用及级联删除、物理枚举和 routing bounds 逐层回归。iDRC/iRT 已用真实 ICS55 输入验证值读取。Design owner 随后完成迁移，旧几何池在归档解码边界使用。

## 14. Design 边界与编辑接手点

Die/Core 是同一个 DesignRoot 上的两个可选组件，各自只引用一条边界。DEF/GDS 已经读取 `dieBoundary()`，floorplan 的 core fallback 读取已存在的 Die。CXX 的逻辑层视口、3D、点选详情目前沿 registry 边界句柄定位，不能仅把字段改成点数组。迁移时将有序点直接写入根组件，在 CXX 用根 ID 和 Die/Core 类别建立会话内的投影身份，并走同一套拾取过滤。保留 DEF 两点矩形和多点轮廓的输入语义。native Design snapshot 以及 v3 `kDesignGeometryPod` 的私有快照要同时升级，旧边界 ID 在解码阶段转换。

G3 编辑仍按 PG-034 追踪。现有 CXX placement 提供 expected revision 和持久化基线，现有 RoutingService 管理 Wire 和紧凑句柄。Wire 编辑应由 CXX 在同一写锁下核对 revision、句柄和 Wire 状态后落权威修改，Rust 接线使用实际画布选中对象和现有保存流程。可先用一条已放行的 Wire 修改验证成功、stale、保护状态和重开，再继续 PDN 与 Via 的正式入口。

## 15. G4 Design 几何值迁移

Region、Blockage、Fill 的写入、删除和归档以 owner 为单位，矩形直接用 `vector<Rect>`，Blockage 的多边形沿用输入点序。约束和 Fill 的变更通知发送 owner；CXX 用 owner 重新生成空间查询记录。Python 的 Blockage 多边形现在返回点数组。iMJ、放置列、RCX、DEF/GDS、Replay 均改为读取几何值。Design schema 20 写新值，读取过往 schema 时在归档入口解析旧记录并检查所属对象；v3 floorplan chunk 的私有区从 minor 2 开始保存值。集中验收前应分别证实源值编辑、归档重开以及 CXX 的可见结果。

第二批同时迁移 Die/Core 边界和 DEF COMPONENT 内联 REGION。边界保留两点矩形或多点轮廓，实例的区域矩形与命名 Region 引用分别存储。剩余独立记录需处理顶层 Pin、固定 Design Via、Guide、Track Assignment 和 SPECIALNET 独立几何，其中单条 SPECIALNET 记录仍用于 iMJ 删除和回滚。


## 16. SPECIALNET 的编辑、查询和持久化

每个含独立 DEF RECT、POLYGON 或 VIA 条款的 Net 拥有一个可选的 DesignNetGeometry。记录按写入顺序排列，variant 的类型决定载荷。记录序号只在所属 Net 内唯一。例如 VDD 的第 0 条和 VSS 的第 0 条可同时存在，iMJ 的回滚日志始终保存完整 Net ID 与序号。删除前方记录时，其余记录保留各自序号。清空后组件保留下一序号，Net 删除时一起释放。跨写入只能保留源键，遍历得到的引用随 vector 修改失效。

DEF writer 和物理 visitor 直接顺序遍历。RoutingService 删除成功后通过 Net owner 通知订阅者重查；直接操作 Store 更新 geometry epoch。native 21 的私有快照保存记录及下一序号，v3 geometry minor 2 包含用于无损恢复的 owner 数据。只读 GeometryPod 的行号仅供该归档使用。旧归档由 reader 解析原 owner 关系并检查孤儿、重复引用与载荷一致性。

CXX 显示 ID 和 Python 查询 ID 需要独立处理不同 Net 的相同序号。开发验收检查删除、清空和保存重开后的选择、查询和投影。

## 17. common、Via 和校验归属复核

| 位置 | 当前职责 | 精简方向 |
| --- | --- | --- |
| `storage/common` | 三域共享的坐标值与几何算法，以及 EnTT ID、符号表、容量和空间索引工具 | 几何值和纯算法共用。每个 Store 保留自己的关系及写入约束 |
| `storage/design/common` | Design ID、朝向、放置变换、变更通知的 owner 标识和 Die/Core 边界校验 | 朝向及变换有跨模块调用。Die/Core 的规则收归边界写入和显式诊断，通用面积及边相交公式复用公共 Polygon 算法 |
| `storage/library/common` | Library ID，LEF Port/OBS 共用的 Via 放置值、层和轮廓校验，以及 OBS 专属规则 | 保留 Port/OBS 共用的局部轮廓校验。OBS 的标志及参数校验跟随 Master OBS 的写入和诊断入口 |
| `storage/design/via` | 两个头文件，保存 DEF `VIAS` 定义的类型及生成式展开算法。增删改和引用校验由 Routing Store 实现 | DEF 固定与生成式定义继续由 Design 拥有。若整理目录，将组件和展开算法与 Routing 中的定义实现一起归位 |

一个 `DesignViaId` 标识一个可共享的 DEF 定义。固定式在定义内保存局部 Rect/Polygon、层和 MASK。生成式保存 VIARULE、三层、cut 尺寸与间距、enclosure、ROWCOL、原点和偏移等参数，按需产生各层矩形。Wire 上的 Via 只保存定义引用与自己的落点、朝向及可选放置阵列。一个定义内的 cut 阵列与 Wire 上重复放置多个 Via 是两级操作。DEF writer、Routing bounds、物理工具和 Studio CXX 都消费这一结构。[定义类型](../storage/design/routing/via/ViaComponents.h) · [定义读写](../storage/design/routing/storage/DesignRoutingDefinitions.cpp) · [生成展开](../storage/design/routing/via/GeneratedViaGeometry.h) · [放置阵列](../storage/design/routing/RouteViaArray.h)

1. Die/Core 在写入和归档恢复时已经检查轮廓，`dieBounds()`、`coreBounds()` 和 Core 的 Die 回退仍会重新跑包含 O(n²) 边相交检查的校验。核对所有能写入组件的路径后，正常读取可直接调用 `pointBounds`。源规则继续区分两点有序矩形和至少四点的简单正交轮廓，保留现有错误语义。公共 Polygon 支持显式闭合、非正交边和共线延续，须保留这些不同的输入规则。[Die 写入与读取](../storage/design/global/storage/DesignGlobalStorage.cpp#L71) · [Core 写入与读取](../storage/design/floorplan/storage/DesignFloorplanStorage.cpp#L356) · [边界规则](../storage/design/floorplan/BoundaryValidation.cpp#L41)
2. `Rect::hasArea()` 已蕴含角点顺序，要求正面积的路径可以收掉前置 `isValid()`。Library Port/OBS 已共用轮廓校验。LEF Port/OBS 用完整 Polygon 校验，DEF 固定 Via、顶层 Pin 和 SPECIALNET 的现有检查主要看点数；统一算法前先确认各自的输入合同。[公共 Rect](../storage/common/GeometryTypes.h#L56) · [公共 Polygon](../storage/common/Polygon.h#L95) · [Library 校验](../storage/library/LibraryGeometry.cpp#L17)
3. DEF 生成式 Via 的尺寸规则在写入校验和展开入口重复。可共用同一套尺寸判定，将 tech 层匹配、VIARULE 引用、DEF flag 与 payload 一致性留在 Routing。LEF 生成式 Via 展开和 iFP 预览也包含重叠的 cut 阵列及 enclosure 公式。合并前须对照整数舍入、坐标溢出和 pattern。LEF 会解码 pattern 筛 cut，当前 DEF 展开保存并往返 `cut_pattern` 字段，但几何展开枚举完整 ROWCOL。[DEF 尺寸和引用校验](../storage/design/routing/storage/DesignRoutingDefinitions.cpp#L164) · [LEF 展开](../io/lef/detail/LefTechObjects.cpp#L297) · [iFP 预览](../adapters/ifp/FPInterfaceEccdb.cpp#L1366)

## 18. Routing、Fill 与归档恢复审计

| 优先级 | 问题与证据 | 收敛方向 |
| --- | --- | --- |
| 数据一致性 | **本地 Via 删除遗漏 FILL VIA。** DEF 导入将引用放在 `DefFloorplanExtensions::via_fills`，Routing 的引用扫描未覆盖它。当前 Release 已复现 `destroyVia()` 返回成功，随后 DEF 导出报未找到该 Via | 删除约束收归 Routing 的唯一写入路径，覆盖 Fill。Pin Access 的引用遍历由所属模块定义，保留直接调用 Storage 也能拒绝误删的约束。分别验证仍被 Fill 引用和移除 Fill 后可删除。[DEF 导入](../io/def/DefDesignImporter.cpp#L1694) · [Routing 引用检查](../storage/design/routing/storage/DesignRoutingDefinitions.cpp#L314) |
| 数据一致性 | **可变 Wire 引用绕过索引。** `wire(id)` 的可变重载能直接修改 `net`。现有 Release 复现 Wire 仍挂在 A 的索引，B 按空网删除，Wire 仍存活且引用已删除的 B | 限制已入库 Wire 的可变访问，将 owner/内容改动统一到负责索引与 epoch 的入口。区分构建中的 Wire 缓冲和发布后的 Wire。[可变访问](../storage/design/routing/storage/DesignRoutingStorage.cpp#L399) · [主索引读写](../storage/design/routing/storage/DesignRoutingStorage.cpp#L428) |
| 数据一致性 | **归档重开改变同一 Net 的 Wire 顺序。** 输入及首次导出 `ROUTED → FIXED`，native 三域与 v3 重开后均为 `FIXED → ROUTED`。发布时追加到索引，恢复时依 EnTT view 遍历重建，DEF writer 直接消费该索引 | 明确 Net 内 Wire 顺序的权威表示。复验两种归档及删除后再插入的场景，不能以 EnTT view 的遍历顺序推断稳定业务顺序。[索引重建](../storage/design/routing/storage/DesignRoutingStorage.cpp#L437) · [DEF 顺序](../io/def/DefDesignExporter.cpp#L1160) |
| 统计语义 | **Path 计数与 DEF 实际输出分叉。** `routingStatistics()` 和 `ShapePathWriter` 各维护一套 Path 连续性，前者把 MASK 变化当作分段条件，后者在同一 Path 内输出 MASK。小夹具含一条 PDN Path 和一条带两次 MASK 切换的普通 Path，统计报 4 条，DEF 写 2 条 | 若统计目标是导出的 Path，复用 writer 的分段判定。若目标是紧凑存储中的来源分组，重新命名字段并明确计数规则。[统计](../storage/design/routing/storage/DesignRoutingStorage.cpp#L479) · [writer](../io/def/DefDesignExporter.cpp#L1040) |
| 校验职责 | `validateShapeValue` 把单个紧凑记录展开为临时 `DesignWirePathView` 再校验。路由层检查重复，恢复还为只读校验复制含字符串的 attributes。相同的 Tech/Design Via 二选一与存活检查分别出现在 Wire、SPECIALNET、Block Pin、NDR 和 Pin Access | 校验紧凑记录时直接借用载荷。把定义引用检查与 Wire 的层转换、Pin 的 mask、NDR 的规则等业务条件分开。恢复仍检查紧凑下标、owner 和字段一致性。保留各入口现有诊断。[布线校验](../storage/design/routing/storage/DesignRoutingStorage.cpp#L162) · [恢复](../storage/design/routing/storage/DesignRoutingStorage.cpp#L542) |
| 投影职责 | Routing 与物理服务分别从 Via 定义提取两侧 routing layer。Routing 现用宽容返回，物理服务要求两层有效并按 Tech stack 排序。私有 `viaExitLayer()` 的搜寻结果仅为声明和定义。实例包围盒也有两套相同坐标公式，实例索引向上限截断，`placedMasterBounds()` 则报告溢出 | 抽取共同的层识别与足迹计算，保留各调用方的错误和越界策略。核对两层、异常层与 DBU 边界用例，删除未使用的私有出口计算。[Routing Via 层](../storage/design/routing/storage/DesignRoutingBounds.cpp#L157) · [物理服务 Via 层](../service/geometry/PhysicalDesignService.cpp#L515) · [实例索引](../storage/design/netlist/storage/DesignInstanceSpatialIndex.cpp#L17) |

审计时 `FILLS` 有三个写入位置。矩形进 `DesignFill`，同一条款的 Polygon 经 importer 直接附加在 Fill entity，纯 Polygon 和 Via 放在 Floorplan 的根扩展中。DEF、GDS、归档及 CXX 各自拼接相关记录。归并后的 Fill Store 见第 19 节。

四项行为问题已用当前 Release DSO 和小型 LEF/DEF 夹具共同复现。此处记录调整前的行为，完整校验现已改为显式诊断。

## 19. common、Routing 和 Fill 精简实施

| 范围 | 实现与产品入口 |
| --- | --- |
| `storage/common` | `ViaArrayGeometry` 提供受检的局部 cut 网格及 enclosure，供 DEF、LEF 与 iFP 共用。`ViaCutPattern` 解码 LEF/DEF 的按行重复与按位存在性，投影只展开存在的 cut，cut 范围以实际 cut 计算。 |
| `design/common` | Die/Core 写入和显式诊断检查轮廓，读 bounds 直接求点集范围。实例变换和空间索引复用同一套 Master 尺寸校正，读接口报告溢出、索引截断到 DBU 范围。 |
| `library/common` | Port 与 OBS 共用几何和 Via 放置校验。OBS 参数和 flags 校验随 `CellMasterStorage` 写入和显式诊断。 |
| `design/routing/via` | DEF Via 定义、生成规则和引用校验移入 Routing。各 Store 复用引用存活检查，仍拥有各自的层、MASK 和业务约束。物理服务复用两侧 routing layer 提取后按 Tech stack 排序。Pin Access 的 Via 引用扫描由其 Store 提供给 Routing 删除入口。 |
| Wire | 已入库 Wire 通过 const 引用读取，Store 负责事务内坐标修改和 geometry epoch。CXX 编辑和 Discard 经坐标批量写入口。native/v3 保存保留 Net 内的 Wire 顺序。DEF 导出和 Path 统计使用同一个连续性判断。 |
| Fill | 一条 DEF Fill 对应一个 `DesignFillId`，保存层上 Rect/Polygon 或 Via 定义与落点，以及 MASK、OPC 和顺序。DEF、GDS、iMJ、iRCX、Replay 和 CXX 投影直接读取 Fill Storage。CXX 仍负责按视口查询、图形 ID 与高亮。 |

DEF `VIAS + PATTERN` 原串可往返。有效 pattern 参与精确 cut 与范围计算，无法解码的历史名称沿用完整 ROWCOL。`_MR` 与 `_MC` 后缀用于识别几何排列，按后缀自动分配每个 cut 的 mask 仍待实现。格式参考 [LEF/DEF 5.8 VIAS](https://coriolis.lip6.fr/doc/lefdef/lefdefref/DEFSyntax.html)。

## 20. 扁平源记录与公共代码边界

ECCDB 的源对象直接持有 `Point`、`Rect`、轮廓点、层和各自的属性。Wire 继续用紧凑记录按需解码，Fill 和 Port 直接持有各自的数组。工具 visitor 借用源值或临时坐标。Viewer 的绘制批次与 Shape ID 在 CXX backend 生成。

| 当前封装 | 精简方向 |
| --- | --- |
| `GeometryOwner.h` 同时定义 owner 标签、Shape 类型和归档 traits | 先清理发布端。`DatabaseChange.geometry_replacements` 和 `geometry_deletions` 的仓内读取目前只在测试中，CXX Floorplan 投影按 revision/epoch 更新。复核公开通知接口后去掉多余负载，归档类型留在 I/O，显示分类与拾取身份归 CXX。 |
| `GeometryTransform.h` 同时包含八向坐标公式、Via/Pin 落点转换和 Master 外框 | 共用一套八向公式与受检 DBU 加法。Master 尺寸修正和实例外框归摆放代码。空间索引继续按它自己的边界策略处理溢出。 |
| `PlanarGeometry` 与 `DesignWirePathView` | `PlanarGeometry` 由 Tech Via、Port、OBS、Slot、Fill 和 Blockage 共用，留在 storage/common。`DesignWirePathView` 的生产引用只剩它自己的构造链，清理它与专用 iterators，并将测试使用的 Path 输入留在夹具。 |

本节记录源码复核和实施顺序。保留现有版本分派与消费者语义的验证要求。

`storage/library/ViaPlacement.h` 定义 Port/OBS 的 Via 放置值。写入与恢复共用 `storage/library/LibraryGeometry.cpp` 中的层引用和轮廓校验。公共几何只提供坐标值与轮廓算法。

`TechViaGeometry` 是每个 `TechViaMaster` 必有的同实体组件，包含 bottom/cut/top 三层数据和派生 bbox。固定 Via 的层轮廓是源值，生成式 Via 目前同时持有公式和展开轮廓。若改为扁平的 Via 定义，先合并 `TechViaMasterShapeInput` 与持久层数据的重复结构，再核对 NDR、LEF、归档与工具的组件访问。生成式 Via 是否保留展开缓存是独立决定，先确认历史数据和程序化创建的几何能由公式完整重建。

全量定义与消费位置见[Storage 几何定义清单](ECCDB_Geometry_Storage_Survey.zh-CN.md#storage-几何定义清单)。新增收缩项包括顶层 Pin 输入与组件的重复字段、Slot 专用记录的泛化命名、公共坐标头里的 `GeometryLayerKind`，以及 canonical Wire 解码值残留的旧 Path 下标。归档字段与快照迁移一并核对。

相同的几何原语统一使用公共值。Blockage、Fill 和 Slot 的轮廓数组统一由 `PlanarGeometry` 持有，其中每个 `Polygon` 持有一个有序轮廓。Pin、Via 和 SPECIALNET 的单个多边形有自己的 layer、MASK 等属性，其轮廓可继续收敛为 `Polygon`。Die/Core 的两点矩形与轮廓、Via 的落点列表、Wire 的中心线都具有各自的表示语义。源记录保留这些区别，派生的渲染批次归 CXX。

### 共享层记录与反查

Port 与 DEF Slot 共用 `LayerGeometry { TechLayerId layer, PlanarGeometry geometry }`，按输入顺序保留重复层。OBS 的层条款内嵌同一集合，额外保留 SPACING、DESIGNRULEWIDTH、WIDTH 和 EXCEPTPGNET。Fill 和 Blockage 直接持有平面集合。只有所属对象能判断允许的层、掩码、轮廓和 Via 落点组合。

反查使用 CXX 已生成的 Shape ID。`GeometryShapeRef` 已能关联 owner 域、业务 ID 和 layer，`DefFloorplanProjection` 已支持按 owner 枚举，实例 Pin 的选择键已有实例端口和库 Port 信息。在需要精确定位源轮廓时，沿这些键携带条款序号、矩形或多边形的局部序号和所在快照。编辑提交验证 revision，按原有业务 ID 与源记录更新。共享的 `LayerGeometry` 无需存 owner、投影 ID 或反向索引。

按[全域候选清单](ECCDB_Geometry_Storage_Survey.zh-CN.md#可合并或删除的具体定义)实施。第一批合并 Port/Slot 的同构记录，删除无消费者的旧 Wire View，核对 Tech Via 六个只读转发的公开接口。第二批收敛 Port/Block Pin 输入重复、OBS/Fill 的共用字段和单条 Polygon。Tech Via 的内嵌与公式派生最后单独验证，需要覆盖普通 Via、NDR Via、LEF 导出、两类归档和工具投影。

## 21. 2026-12-12 全库精简实施

目标是当前 Studio CXX backend 与 ECCDB 的现行工具适配器。允许直接修改接口及全部使用者。撤销旧 API 和旧版接入的兼容要求，不为历史几何池添加桥接。现行三文件、v3、观察者和跨域引用仍有实际消费者。保留实际数据往返、工具写回和编辑失败不污染旧状态的约束。旧文档的兼容条件如有冲突，以本节为准。

本次已抓取两仓 origin/yell/eccdb_v2。ecc-tools 对照 7cab97485，Studio 对照 81250823。按源码差异取功能，保留当前工作树中已经接通的新源模型。

| 项目 | 对照提交和需求 | 落点 |
| --- | --- | --- |
| A1 | 06650e28c iRT 缓用层与 Via 解析结果、逐网消费、整批失败回退。39ac448f2 Place 同 Context 批量通知与写锁。Studio 原生线段和 Via 平移 | RoutingService、DesignAccess、Place、iRT 及 CXX 编辑入口。删除历史 Path View |
| A2 | 77fe99701 完整设计克隆与只读块解耦。23c1cd44、8b5eae2b 只取必要块，Electron 异步读取宏信息。81250823 更新子模块引用 | 完整写会话统一由 ChipSession 持有。保留部分读取和独立保存格式。UI 异步调度留在 Studio |
| A3 | 2f822b8da 和 7cab97485 按职责拆分大文件。a1624f33 低分配枚举和 GPU 分块缓存 | 合并同义源类型，保留借用和消费者侧缓存。拆分优先处理真实变化路径 |
| A4 | afde8091e 原生 gzip DEF、线程覆盖、空 DRC 结果与 GDS 抽象单元报告。07ed470b5 和 7d578e7fa 过滤 GDS 依赖并拒绝可达环。06650e28c、39ac448f2 还涉及 STA/PW 临时输入、时序列和 Replay 缓存 | 按导入导出、工具及 Replay 消费者逐项核对。未接通的项目不计为已实现 |

### 交付状态与取舍

| 阶段 | 当前实现和入口 | 已检查的范围 |
| --- | --- | --- |
| A1 写操作 | [平移服务](../service/routing/RouteTranslation.cpp) 以源 ID 和有符号位移处理 Segment、Via。CXX 查会话版本、预览、记录逆位移和失效投影。iRT 逐网消费、最后统一提交。Place 在同一 Context 延迟通知 | 批量失败、过期目标、固定线、阵列边界、无变化、通知和回滚。真实窗口预览、提交、保存、重开 |
| A2 所有权 | [Database](../database/Database.h) 持有可直接移交的 ChipSession。原生三文件直接恢复到目标，文本和 v3 也得到同一持有类型。C、Python、CXX 共用入口。部分读取仍按块选择。克隆逐域使用原生载荷并复制层次与包 | 跨入口读写、Store 与 Context 地址、层次、端点标志、Wire 删除后重插顺序、读写版本拒绝。Studio 只保留源格式选择 |
| A3 源记录 | [LayerGeometry](../storage/tech/layer/LayerGeometry.h) 给 LEF Port 与 DEF Slot 共用。Port、BlockPin 创建参数直接用源记录，存储维护 term。OBS 有规则，Fill 有 mask、OPC 与 Via，保留语义差异。删除空 Store 选项、九个 Via 转发、旧 Wire View 和 GeometryPayloadTraits | iFP、iMJ、DEF、GDS、Replay、Python model 和 CXX 消费者已改。查同层重复条款、属性和 Slot、Fill 反查 |
| A4 工具和格式 | 接入 SI2 gzip DEF、Verilog 压缩流、iFP 和 RCX 线程覆盖、DRC 清空与 detach、GDS 可达依赖和环检查、抽象单元报告、可限线程的 v3 压缩。STA/PW 释放临时输入。置入前后的 OBS 复用遍历 | 覆盖 C++、C11、Python、Rust/CXX、Electron 服务和类型检查。外部 PDK 和大设计未纳入这批检查 |

**格式切换**。三文件写入 Tech 13 / Library 7 / Design 23，v3 Netlist 1.2。实例端点 flags 在权威记录中直接保存。移除历史几何池转换和完整恢复枚举。过期数据需从源文件重建，分析包按生产工具重新生成。Studio Electron 校验容器和块头，宏暂存由 CXX 读取，Electron 负责保存的 TCL。避免再维护一套 TypeScript 宏解码器。

**上游范围**。以上是功能选取，两仓远端未整体合并。旧 Rust DB 的 GPU 缓存、Replay 读取器和重复宏解码均未引入。Tech Via 内嵌和生成公式去重仍需普通与 NDR Via 的独立往返证据。旧格式桥接已从待办移除。

### 上游选取的实施结果

- 7d578e7fa 的 GDS 可达引用和环检测已有实现。补齐 Python 能力标志 `GDS_TRANSITIVE_LIBRARY_MERGE`，SDK 用例直接核对 GDS 结构名称及可达子单元。标志供 ecc 的 `export_step_gds` 决定是否需要 KLayout 再合并。独立 ecc 的流程未改动。
- 7cab97485 的 CutLayer 拆分已接入，补齐 LEF 工艺层规则、库 Pin 几何及 DEF 摆放、布线、gzip 读写拆分。2f822b8da 的 iRT、iCTS、iFP、iDRC 与物理查询拆分沿用现有内嵌记录、紧凑 Wire 和流式写回。公开头及归档版本未随拆分改变。
- 39ac448f2 的录制优化位于 `src/replay`。一次采集内按库 MasterTerm 复用局部中心与 Via 存在性。实例坐标仍按各自的放置和朝向计算。Studio 共用采集投影，Viewer 视口索引、Overview 和编辑失效仍归 CXX backend。
- 77fe99701 只保留按域克隆和压缩线程数控制。Render 和 Overview 选项、独立 GeometryRegistry 与概览克隆不进入当前 ECCDB。Studio 上游仅依赖旧 DB 的优化不直接接入。今后若有同类热点，沿 CXX 会话和现有 Rust 渲染职责实现。
- 本批范围为功能选取，未升级任一子模块指针。

## 22. 公共目录和依赖收敛

按[审查第 7 节](ECCDB_Core_Architecture_Review.zh-CN.md#7-a1a4-后的-common-层次审查)继续在两仓当前工作树实施。优先隔离 Design ID、朝向、Wire 句柄及 Tech Via ID。取消 design、library、tech 各自的 common 目录，基础值留在 storage/common。迁移索引和 Via 算法、工具专属的多边形分解、重复校验和构建源清单。逻辑端点采用 InstanceTerm / BlockTerm，物理端口采用 BlockPin。原生旧名不留转发，现行使用者一起迁移。源记录布局和业务语义保持不变。完成后核对传递引用、Release 构建、现行适配器、Studio、安装头及受影响窗口操作。

### 实施结果

- ECCDB 只保留 storage/common 和 adapters/common。Design、Library、Tech 的公共声明进入各自根目录，层与天线规则按业务归类。索引工具在 index，Via 生成辅助在 tech/via_master。构建清单和安装包同步修改，未保留旧头转发。
- Port 的写入和显式诊断都走 MasterPortStorage 的同一校验，层和 Via 检查与 OBS 共享。Die/Core 仍支持两点矩形和特有的正交边规则，面积与自交检查调用 validatePolygon。
- [网表](../storage/design/netlist/storage/DesignNetlistStorage.h) 只保留 instanceTerm 与 blockTerm 系列逻辑端点接口，物理 BlockPin 单独操作。反向连接使用两个按 ID 类型实例化的 NetTermList。删除六种只有同名源值的 Input 别名。同步迁移当前适配器、C/Python 绑定实现、Replay、Studio、测试和基准代码。归档字段与顺序不变。
- 结果和依赖统计见[架构审查](ECCDB_Core_Architecture_Review.zh-CN.md#实施后的边界)。本节覆盖目录、引用及接口收敛。生成式 Via 的物化策略、其他性能专题仍独立处理。

## 23. 基准和文档清理

2026-12-12。当前基准只保留直接导入、网表操作和三文件归档。[基准说明](../benchmarks/README.md)统一维护命令和测量口径。网表直接读取真实 LEF/DEF，在计时前提取实例和普通网连接，不再依赖外部 JSON 夹具。原布局实验及外部 TritonRoute 跟踪对照已退出本仓构建。已删除 v3 独立性能基准，保留[归档正确性测试](../tests/io/binary/BinaryV3ArchiveTest.cpp)。Studio 的首屏、拾取和 LOD 仍按 ChipViewer 计划验证。

[文档目录](README.md)连接当前接口、需求、架构、审计和测试说明。已移除旧服务架构、迁移检查点、过时对照及演示结果。

## 24. 统一平面几何集合

2026-12-12。按用户范围，保持布线源结构、路径分组、Via 定义和 Wire 归档不变。用 [PlanarGeometry](../storage/common/PlanarGeometry.h) 统一一组矩形与多边形。Port、Slot 的 LayerGeometry 和 OBS 的 LibraryObsLayerClause、DesignBlockage、DesignFill 都内嵌 geometry。层、规则、MASK、OPC、源顺序和 Via 落点由所属对象保留。Region 只允许矩形，BlockPin 的每条记录有独立的层和属性，两者维持原模型。

原有矩形数组在前、多边形数组在后的归档字段顺序不变。同步迁移 LEF/DEF、GDS、三文件与 v3 投影、适配器、Python 以及 Studio CXX。公共几何值不依赖工艺层类型或业务校验策略。

实施完成。DEF 导入使用同一个 floorplanGeometry，Port/OBS 校验和物理遍历直接接收集合，iRT、iDRC、iRCX 共用[矩形遍历与分解](../adapters/common/PolygonRectDecomposer.h)。Replay 对 Blockage、Slot 和 Fill 统一读取。差分快照补齐 Fill 多边形。CXX 投影保留各对象原有的选择键。
