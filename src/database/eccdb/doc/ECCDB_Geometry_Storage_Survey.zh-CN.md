# ECCDB 当前几何存储调研

2026-12-12 已合并 Port 与 Slot 的图层值并删除旧 Wire 视图和历史归档转换。Port、OBS、Slot、Fill 和 Blockage 已和 Tech Via 共用 PlanarGeometry。下文保留调研时的判断，当前实现见[集合统一](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md#24-统一平面几何集合)。

日期 2026-12-10。以 `ecc-tools` 的 `refactor/eccdb-v2`（HEAD `4b600f87e`）和相邻 `ecos-studio` 的 `yell/eccdb_v2`（HEAD `2f1a33fc`）当前工作树为准，包含两仓未提交实现。本文核对源码中的导入、内存、归档和产品读取路径。RSS、耗时及各类记录数量未测。

## 2026-12-11 工作树复核

下文编号章节记录 12 月 10 日的布局。三个域的运行时几何已迁到源对象。判断当前状态以本节和当日 daily 为准。

| 当前源数据 | 持有方式 | 可精简的范围 |
| --- | --- | --- |
| Library Port、OBS，Tech 固定 Via | 所属对象持有几何值。Wire 也持有自己的紧凑记录 | 这些运行时数据已经脱离独立几何池，继续使用各自的类型化入口 |
| Die/Core、Region、Blockage、Fill 矩形、实例区域约束 | 所属对象直接保存边界点、矩形和多边形 | 已迁移编辑、DEF、native/v3 归档和 CXX 投影入口 |
| Guide、Track Assignment | Net 上的两个可选组件直接保存有序源值 | 路由阶段成对替换及无变更分支、重复追加和显式诊断已迁移 |
| DEF 顶层 Pin、固定 Design Via | 对象直接持有按源顺序存放的每层矩形、多边形或 Via 放置 | 由物理服务按位置和朝向展开 |
| SPECIALNET 独立几何 | 有序 variant 加 Net 内单调递增序号 | iMJ 的回滚键由 Net ID 和记录序号组成；删除不会使其他键指向错误的记录 |
| Wire | 紧凑记录由 Wire 持有，句柄按槽位、代次和顺序项寻址 | 服务通知也传布线句柄；普通数值和历史几何实体 ID 不能转换为有效 Wire 键 |

在精简中途的工作树快照里，`storage/geometry` 为 14 个文件、1227 行。按可复现的 Git HEAD `4b600f87e` 对比，该目录为 8 个文件、705 行，另有 `storage/design/geometry` 11 个文件、2828 行。当前工作树这两个目录都已移除。变更通知使用 [GeometryOwner](../storage/design/GeometryOwner.h)，紧凑布线使用 [ShapeHandle](../storage/design/routing/component/ShapeHandle.h)。历史归档的 EnTT 身份和临时池只在 [binary/legacy](../io/binary/legacy) 下定义。native Design 22 和 v3 Floorplan minor 3 保存统一 Fill，v3 Geometry minor 2 保存 SPECIALNET 源记录。实例邻域索引位于 `design/netlist/storage`，iMJ 天线修复有生产调用。边界校验和生成式 DEF Via 公式分别位于 `design/common` 和 `design/routing/via`。[归档](../io/binary/v3/BinaryV3Archive.cpp) · [实例邻域查询](../adapters/imj/AntennaRepairEccdb.cpp)

## Storage 几何定义清单

范围为当前工作树 `storage` 的 146 个 C++ 头文件和实现文件。按顶点、矩形、轮廓、放置、布线、图层、包围盒、派生索引和归档标签检索定义，再核对实际读写入口。下表记录内存的真实持有方。

| 定义 | 当前数据和持有方式 | 精简判断 |
| --- | --- | --- |
| `Point`、`Rect`、`Polygon` | 整数 DBU 值。`Polygon` 只有一个有序 `vector<Point>` 字段。LEF 条款和 DEF Blockage、Fill、Slot 的轮廓集合直接使用 `vector<Polygon>` | 公共值统一到大 `common`。Pin、Via 和 SPECIALNET 多边形记录的轮廓值仍可收敛，统一时核对闭合点、边约束和归档字段。[坐标值](../storage/common/GeometryTypes.h) · [Polygon](../storage/common/Polygon.h) |
| `PolygonRingView`、分解和空间工具 | Boost 借用带闭合语义的轮廓，矩形分解为计算输出。`SpatialRTree`、`SpatialQueryPrefix`、`SpatialCancel` 是索引和查询辅助 | 借用的 Boost 适配和分解算法放公共几何。空间工具归公共索引代码，具体索引由消费方持有。`GeometryLayerKind` 当前服务于物理层分类与绑定，归 Tech 或接口 DTO。[Boost 适配](../storage/common/GeometryBoost.h) · [索引](../index/SpatialRTree.h) |
| Tech Via 与 NDR Via | `TechViaMaster`、必有的 `TechViaGeometry`、可选 `TechGeneratedViaMaster` 在同一实体。`PlanarGeometry` 是 Via 单层的两个数组。NDR 单独关联 Via owner。写入结构重复声明三层字段，bbox 在写入时派生 | 三层数据直接由 Via 定义持有，输入复用层记录。生成式的公式与展开轮廓分开审查，确认重建等价后决定派生缓存。NDR 引用与 Tech/Design 各自 ID 仍有业务意义。[Via](../storage/tech/via_master/model/ViaMasterComponents.h) · [Via 输入](../storage/tech/via_master/storage/ViaMasterInput.h) · [NDR](../storage/tech/non_default_rule/model/NonDefaultRuleComponents.h) |
| LEF Via 规则与 DEF Via | `TechViaRule` 及 `TechViaRuleGenerate` 保存候选和生成约束，后者有 cut 矩形、间距及两侧金属约束。`DesignVia` 直接拥有显式 Rect/Polygon，或 `DesignGeneratedVia` 的公式 | Via 规则和具体 Via 各有源语义。Tech 与 Design 生成式 Via 的 cut size、spacing、enclosure、ROWCOL、偏移及 pattern 重叠，适合复用参数值和展开函数。层引用、规则 ID、原始 flags 留各域，Tech conductor 还支持 masterslice。[LEF 规则](../storage/tech/via_rule_generate/model/ViaRuleGenerateComponents.h) · [DEF 定义](../storage/design/routing/via/ViaComponents.h) |
| LEF Master、Port、OBS | Master 保存原点、宽高和 PIN 关系，Port 持有层条款和 Via 放置，OBS 组件挂 Master，层条款额外携带 SPACING、WIDTH 等属性 | 保留有序源条款，实例只引用 Master 并保存摆放。`LibraryGeometry` 可缩成 Library 类型中的 Via 放置值和写入模块间的内部校验。[Master](../storage/library/cell_master/model/CellMasterComponents.h) · [Port](../storage/library/master_port/model/MasterPortComponents.h) · [OBS](../storage/library/cell_master/model/MasterObsComponents.h) |
| DEF 顶层 Pin、实例和约束 | `DesignBlockPin` 直接保存 Rect/Polygon/Via 以及 Port 的摆放信息。`DesignInstance` 保存原点、朝向、Halo 和内联 Region 矩形。`DesignRegion`、`DesignBlockage` 是各自的业务实体和源数组 | `DesignBlockPinInput` 和 `DesignBlockPin` 重复六类源字段，适合复用值，Store 单独赋 owner。Pin 的 per-shape MASK、SPACING、DESIGNRULEWIDTH 属于 Pin 条款。实例的世界包围盒按 Master 尺寸和朝向计算。[Pin、实例](../storage/design/netlist/model/NetlistComponents.h) · [约束](../storage/design/constraint/model/ConstraintComponents.h) |
| Die、Core、Row、Tracks、GCell、Slot、Fill | Die/Core 两点矩形或轮廓点存根组件。网格保存起点、数量与步长。Slot 是 `DefFloorplanExtensions` 中的层、矩形和多边形。Fill 每条款有自己的 ID、Mask、OPC、顺序及层几何或 Via 落点 | 边界校验归 Floorplan 写入与恢复，共用纯几何公式。`DesignLayerShapes` 的字段与 Port 层几何一致，两者可用同一个值类型。Fill 保持单一记录。[Die](../storage/design/global/model/DesignGlobalComponents.h) · [Core 与网格](../storage/design/floorplan/model/FloorplanComponents.h) · [Slot](../storage/design/floorplan/model/DefFloorplanComponents.h) · [Fill](../storage/design/fill/model/FillComponents.h) |
| Wire、SPECIALNET | Wire 持有紧凑 Segment/Via/Patch、lone point 和可选冷数据。`DesignRouteShape` 是解码/写入值。`ShapeHandle` 定位 Wire 中的稳定顺序项。SPECIALNET 持有独立的有序 Rect/Polygon/Via 记录和 Net 内序号 | 继续从紧凑记录直接遍历。已删除旧 WireRoutingView、专用迭代器和 DesignWireVia::point_index。SPECIALNET 属性仍属源记录。[紧凑布局](../storage/design/routing/component/CompactWireBuffer.h) · [解码和 PDN](../storage/design/routing/component/RoutingComponents.h) |
| Guide、Track Assignment、Pin Access | Guide 和 Track Assignment 为 Net 组件，含层和 `Rect`，可独立替换。Pin Access 有来源坐标、候选 Via、访问方向、路径段与引用。归档存在专用 Pin Access section | 它们属于路由阶段的状态，已有独立替换与引用规则。将几何算法和 Viewer 投影留在各自入口。Pin Access 跨工具发布的实际依赖须单独审计后再决定持久化去留。[Guide](../storage/design/guide/model/GuideComponents.h) · [Pin Access](../storage/design/pin_access/model/PinAccessComponents.h) |
| Owner 标签、变换与实例索引 | `GeometryOwner`、`GeometryShapeKind`、`GeometryPayloadTraits` 混合通知、归档与投影类别。`GeometryTransform` 内含共享八向公式及实例尺寸语义。实例索引按世界 bbox 查询，C SDK、iMJ 与 CXX 均调用 | 历史标签收回归档，CXX 拥有显示 ID 与类别。有生产消费的实例查询保留类型化接口，模型边界与 Viewer 派生 Shape 索引各有持有者。坐标公式可共用，实例变换归摆放。[Owner](../storage/design/GeometryOwner.h) · [变换](../storage/design/GeometryTransform.h) · [实例索引](../storage/design/netlist/storage/DesignInstanceSpatialIndex.h) |

同样的 `Rect` 可以表达 Via cut、Pin 金属或 Blockage。公共值共享坐标和算法，三类对象分别持有层、MASK、布线约束等源字段。几何类型的精简优先处理重复输入结构、归档标签和无消费的读视图，其次按实际调用审查派生缓存。名为 `AntennaPwlPoint` 的源值是天线规则曲线的自变量与因变量，归 Tech 规则模型。

### 可合并或删除的具体定义

本次扫描包括 `common` 15 个、Tech 48 个、Library 21 个、Design 62 个 C++ 文件。除源字段外，核对了声明、实例化、使用方和归档入口。

| 候选 | 可收敛的代码 | 实施时核对的合同 |
| --- | --- | --- |
| `LibraryPortLayerGeometry`、`LibraryPortLayerGeometryInput`、`DesignLayerShapes` | 以一份 `LayerGeometry` 直接替换两个实际结构及 Port 的输入别名。现有 `PlanarGeometry` 的两组数组也可与该定义集中组织。`LibraryObsLayerClause`、Blockage/Fill 的轮廓值可以复用同一对数组。 | Port/Slot 的字段类型和顺序相同。OBS 的限制、Blockage 的可选 routing layer、Fill 的两种条款与各自的有序数组是源语义。对 OBS/Fill 做组合时核对字段顺序，避免归档仅因 C++ 成员重排而变化。 |
| `TechViaMasterShapeInput`、`TechViaGeometry` | 共用三层轮廓记录，再决定是否把必有几何组件内嵌 Via 定义。`bottomRects`、`cutRects`、`topRects` 和三个 `*PolygonCount` 在两个工作树的源码搜索中只有声明和定义，可一并审查删除。 | Tech Via 三层类型包含 conductor 与 cut，NDR Via 创建入口也装配同一组件。生成式创建允许同时传公式和几何，校验检查层与参数，目前没有检查轮廓与公式重建结果完全等价。先做结构收敛，再评估派生数据。 |
| `DesignBlockPinInput`、`DesignBlockPin` 及 Port 输入 | Block Pin 输入和组件重复 flags、状态、原点、朝向及三个几何数组。库 Port 输入和组件也重复 Port class、层条款和 Via 落点。每对复用一份数据，写入口继续由 Store 赋 `term`。 | 顶层 Pin 的单图形 MASK、SPACING、DESIGNRULEWIDTH 与 Via 的三层 MASK 必须对外可读。实例 Pin 通过 Library Master/Port 引用共享源轮廓，位置在放置后计算。 |
| `DesignPinPolygon`、`DesignViaPolygon`、`DesignNetPolygon` | 三类记录的轮廓字段统一用 `Polygon`。各自的 Rect/Via 载荷也按真正重复的字段复用。 | Pin 的参数、Via 定义的 layer/MASK、独立 SPECIALNET 的 route status、shield、shape 和 Net 内序号属于不同源条款。三类记录的 `GeometryPayloadTraits` 应随归档和绑定映射移出源模型。 |
| `DesignWireRoutingInput`、`DesignWirePathView`、范围和迭代器 | 在两仓的定义搜索只见旧 View 的自身构造链及 `DesignWirePath` 的路由单测夹具。可删运行时 View 和 `DesignWireRouting` 别名，将夹具输入留在测试。 | 路由写入口、源 Path 顺序、紧凑 Wire 代次和 slot 句柄继续可用。历史快照使用的字段在 I/O 转换入口处理。 |
| `GeometryBoost.h`、`GeometryOwner.h`、`GeometryLayerKind` | `GeometryBoost.h` 的仓内直接 include 只有 `PublicGeometryTest.cpp`。若当前公共接口无需对外提供 Boost 轮廓适配，可把它移回测试或合并到实际使用点。`GeometryOwner.h` 里的兼容标签和 Viewer 分类沿消费者迁移。`GeometryLayerKind` 脱离坐标头。 | Boost 适配与实际生产使用的 `SpatialRTree` 分开核对。Owner traits 还有原生/v3 归档和 Python 绑定消费，清理通知字段后逐边界迁移。 |

检查过的规则类、网表关系、坐标公式也有明确的数据用途。Tech routing/cut/implant 的间距、格点和 enclosure 是工艺规则。Design Die/Core 保留两点矩形及其轮廓规则，Row/Tracks/GCell 保存生成参数。Guide 与 Track Assignment 的替换和退化矩形语义不同，Pin Access 有候选组和引用。`TechViaRuleGenerate` 的 cut 矩形描述规则，`TechViaMaster` 的矩形描述具体定义。各处直接共享几何原语即可。

反查已有两层路径。ECCDB 的 `LibraryMasterPortStorage::owner` 能从 Port 找回逻辑 Pin，Netlist、Routing 和约束也维护各自的关系。实例 R-tree 返回 `DesignInstanceId`，有 iMJ、C SDK 和 CXX 的实际消费。CXX 的 `GeometryShapeRef`、`DefFloorplanProjection::visit_owner`、实例 `PinKey` 用于显示与拾取。若用户需要编辑某块轮廓，在 CXX 的选择映射里加上条款和轮廓的局部位置，修改前核对 revision，再把业务 ID 和源位置交给 Store。源 `Rect`、`Polygon` 和 `LayerGeometry` 无需承担反查职责。

## 1. 12 月 10 日的几何表示

| 表示 | 存在哪里 | 典型内容 |
| --- | --- | --- |
| Wire 紧凑记录 | `DesignEntity` 上的 `DesignWire` 组件 | DEF Wire Path 中的线段、Via、Patch 和孤立点。Net 与 Wire 各有 ID，Wire 中每条记录由编码句柄定位 |
| 独立 `GeometryEntity` | Tech、Library、Design 各自的 `GeometryRegistry` | LEF Pin/OBS、固定 Via 几何，DEF 独立特殊网几何、顶层 Pin、区域、障碍、Fill 和边界等 |
| 根据原始记录计算的几何 | ECCDB 的物理枚举和几何函数按调用计算 | 放置实例的 Pin/OBS 坐标、走线路径的金属范围、Via 各层几何、包围盒 |
| Viewer 派生数据 | Studio CXX backend 的会话与独立缓存 | 分层空间索引、视口图形、拾取数据、Overview/LOD 网格 |

```mermaid
flowchart TD
    LEF[LEF] --> TL[Tech 和 Library 的源几何]
    DEF[DEF] --> W[DesignWire 紧凑记录]
    DEF --> DG[Design GeometryRegistry]
    TL --> DB[ECCDB session]
    W --> DB
    DG --> DB
    Bin[三域归档或 v3] <-->|保存或恢复| DB
    DB --> Tools[iDRC / iRT / iRCX / iEMIR / iMJ]
    DB --> CXX[CXX backend 投影、分层索引、LOD]
    CXX --> Rust[Rust Viewer 绘制]
```

## 2. `GeometryEntity` 和 ID 列表

`GeometryShapeId` 包装 64 位 `GeometryEntity`。创建一条独立几何时，`GeometryRegistry::create()` 为同一个 EnTT 实体挂公共 `GeometryShape` 组件和具体类型组件。公共组件保存 `owner`、`kind`、`layer`、`flags` 等信息，具体组件保存 Rect、点序列或 Via 引用及位置。Tech、Library 和 Design 的 registry 实例分别持有各自的几何，读取时要使用该数据域的 registry。实体与元数据（已删除的 `GeometryEntity.h`） · 创建和删除（已删除的 `GeometryRegistry.h`） · [Tech Store](../storage/tech/TechStore.h) · [Library Store](../storage/library/LibraryStore.h) · [Design Registry](../storage/design/DesignRegistry.h)

| 所属对象 | 所在对象保存什么 | 几何记录保存什么 |
| --- | --- | --- |
| LEF Master Pin 的 Port | 每个 layer clause 的 `vector<GeometryShapeId>`，另有 Via ID 列表 | Master 局部矩形、Polygon 点和 Via 放置。Pin 几何的反向 `owner` 值来自 Port ID |
| LEF Master OBS | 每个 clause 的 layer、约束及几何 ID 列表，另有 Via ID 列表 | Master 局部几何。OBS 的反向 `owner` 值来自 Cell Master ID |
| Tech 固定 Via | `bottom_geometry`、`cut_geometry`、`top_geometry` 三组几何 ID，另有各层 ID | 固定 Via 定义的矩形和多边形。生成式 Via 的规则参数用于按需展开 |
| DEF Net 的独立 `RECT`、`POLYGON`、`VIA` | `DesignNetGeometry::shapes`，一条 `vector<GeometryShapeId>` | `DesignNetRectangle`、`DesignNetPolygon` 或 `DesignNetVia`。包含各自的几何、DEF 状态与可选属性。独立 Via 的一条记录可以带多个 `origins` |
| DEF BlockPin、Region、Blockage、Fill、Die/Core | BlockPin 按 Rect、Polygon、Via 分成三个 ID 列表。Region、Blockage、Fill 也持有对应列表。Die/Core 各持有一个 `boundary` ID | 端口轮廓、区域范围、障碍、填充或边界。Guide 和 TrackAssignment 也用独立几何 ID 记录 |

[Port 结构](../storage/library/master_port/model/MasterPortComponents.h) · [Port 写入](../storage/library/master_port/storage/MasterPortStorage.cpp#L210) · [OBS 写入](../storage/library/cell_master/storage/CellMasterStorage.cpp#L321) · [Tech Via 结构](../storage/tech/via_master/model/ViaMasterComponents.h#L67) · [Net 几何结构](../storage/design/routing/component/RoutingComponents.h#L132) · [BlockPin](../storage/design/netlist/model/NetlistComponents.h#L225) · [Region 和 Blockage](../storage/design/constraint/model/ConstraintComponents.h) · [Fill](../storage/design/fill/model/FillComponents.h#L28) · [DieArea](../storage/design/global/model/DesignGlobalComponents.h#L32) · [CoreArea](../storage/design/floorplan/model/FloorplanComponents.h#L19) · [Guide 和 TrackAssignment](../storage/design/guide/model/GuideComponents.h)

LEF 导入先把 Port/OBS 几何整理成输入记录，然后转成 Library 域的实体。矩形规范化，Polygon 保存点集，部分 `PATH` 在导入阶段即转成矩形。以某个 Master 的 M1 Pin 矩形为例，该 Port 的列表里放一个 ID，坐标由 Library registry 保存。摆放一万个该 Master 的实例时，各实例共享这一份局部轮廓，各自的实际坐标由放置位置和朝向计算。按文件视角，它是一份 LEF 解析结果。按运行时视角，它是工具查询和归档使用的源几何。实例的显示轮廓是由它计算的投影。[LEF 几何准备](../io/lef/LefLibraryImporter.cpp#L669) · 写入 Rect 和 Polygon（已删除的 `DomainGeometryStorage.h#L136`） · [实例 Pin 几何枚举](../service/geometry/PhysicalDesignService.cpp#L854)

## 3. DEF 的 Wire 和独立特殊网几何

DEF 导入分别处理 `numRectangles()`、`numPolygons()`、Via 规格和 `numWires()`。因此同一个特殊网可以同时拥有 Wire Path 和直接挂在 Net 上的几何。前者经过 `createWire()`，后者经过 `appendNetShape()`。Net 和 Wire 都有 `DesignEntity` ID。`createWire()` 写入 `DesignWire` 组件，并在 `_wires_by_net` 保存从 Net 找 Wire 的关系。`appendNetShape()` 创建独立几何实体，随后把 ID 加入 Net 的 `DesignNetGeometry::shapes`。[DEF 导入分支](../io/def/DefDesignImporter.cpp#L1517) · [Wire 创建](../storage/design/routing/storage/DesignRoutingStorage.cpp#L246) · 独立 Net 几何追加（已删除的 `DesignGeometryStorage.cpp#L210`）

```text
VDD (DesignNetId)
  ├─ wireIds(VDD) → DesignWireId → DesignWire
  │     ├─ order            [Segment #0, Via #0, Segment #1]
  │     ├─ segments         [源坐标, 源坐标]
  │     └─ vias             [位置 + Via 定义引用 + 朝向]
  └─ DesignNetGeometry::shapes → [GeometryShapeId, GeometryShapeId]
        ├─ DesignNetRectangle 的实体
        └─ DesignNetVia 的实体
```

`order` 编码记录类型和类型数组下标。`segments`、`vias`、`patches`、`lone_points` 直接存数据。前三种记录各 24 字节，由源码 `static_assert` 约束。`cold` 按需补充 Path 属性、Via mask/阵列、端点扩展等。`next_source_path` 和 `last_source_path` 维护 Path 编号分配与最近写入的 Path，记录借助 `kSameSource` 和稀疏覆盖表达来源。读路径解码成 `DesignRouteShape` 视图供上层使用。[Wire 成员](../storage/design/routing/component/RoutingComponents.h#L35) · [紧凑布局](../storage/design/routing/component/CompactWireBuffer.h) · [存取解码](../storage/design/routing/component/CompactWireBuffer.cpp)

`ShapeHandle` 支持两种编码。Registry 形态指向独立实体。Wire 形态编码 Wire 槽位、代数和 `order` 下标。`DesignRoutingStorage::shapeIds()` 为兼容调用方也返回 `vector<GeometryShapeId>`，其中装的是转成该类型的 Wire 句柄。核查实体数量和归档时，要按句柄种类判断底层来源。`DesignGeometryStorage::shape()` 负责分发两类读取。[句柄定义](../storage/design/routing/component/ShapeHandle.h) · [shapeIds](../storage/design/routing/storage/DesignRoutingStorage.cpp#L360) · 读取分发（已删除的 `DesignGeometryStorage.cpp#L84`）

## 4. 工具怎么使用这些记录

| 调用入口 | 读取或修改的内容 |
| --- | --- |
| `PhysicalDesignService::forEachNetWireShape()` 和 `forEachNetGeometry()` | iRT、iDRC、iEMIR 分别遍历 Wire 和独立 Net 几何。独立 Net 几何的 visitor 拿到类型化 payload，ID 查找由服务完成 |
| Pin、OBS、Via 的物理枚举 | iRT 读库轮廓，iDRC 用实例变换后的 OBS，iRCX 读取放置后的 Pin 和 Via 几何。Wire Via 按定义、原点、朝向和阵列参数展开 |
| DEF/GDS 导出 | DEF 从源记录写回路径或独立几何及其属性。GDS 按层输出需要的轮廓 |
| `RoutingService`、`FillService` 和所属 Store | iMJ 的 DEF Cut、Flatten、MetalFill 增删源记录。SPECIALNET 写入与删除归 Routing，Fill 归 Fill。变更事件仍携带来源，供下游失效 |

[物理遍历分发](../service/geometry/PhysicalDesignService.cpp#L738) · [iRT](../adapters/irt/RTInterfaceEccdb.cpp#L1353) · [iDRC](../adapters/idrc/DRCInterfaceEccdb.cpp#L1257) · [iEMIR](../adapters/iemir/EMIRInterfaceEccdb.cpp#L353) · [iRCX](../adapters/ircx/RCXInterfaceEccdb.cpp#L156) · [DEF 导出](../io/def/DefDesignExporter.cpp#L847) · [GDS 导出](../io/gds/GdsDesignExporter.cpp#L99) · [DEF Cut](../adapters/imj/DefCutEccdb.cpp#L364) · [MetalFill](../adapters/imj/MetalFillEccdb.cpp#L440) · 独立实体删除（已删除的 `DesignGeometryStorage.cpp#L247`）

## 5. 归档保存了什么

- **三域的 registry payload** 写出 Tech、Library、Design 对象及相应几何 registry。owner 关系和类型化几何随设计恢复，工具从归档打开后即可读取这些原始记录。[普通 Binary payload](../io/binary/BinaryPayload.cpp) · [序列化组件清单](../io/binary/BinarySchema.h#L231)
- **v3 Wire** 将 Wire 行和 order、segment、via、patch、point 等数组写入 `kDesignCompactRouting`。Wire 行记录各数组范围、Path 状态和冷数据的位置，回读时恢复到 `DesignWire`。[路由块写入与恢复](../io/binary/v3/RoutingChunk.cpp#L66)
- **v3 的几何归档和读取表并存**。Design 几何块同时含 registry 快照、`GeometryPod` 行和点表。POD 行带写出时计算的 bounds，源多边形点也写入点表。Library Master 块同时含 Library 快照及 Pin/OBS 的矩形、多边形和点等 POD 表。v3 的原生恢复从这些块里的归档区取 registry 数据。删除运行时 ECS `GeometryBounds` 后，写盘时为 POD 表计算 bounds 的代码仍在。这是目前源码里可以明确定位的重复表达，后续可沿读取表的消费者继续审计。[Design 几何块](../io/binary/v3/DesignChunks.cpp#L159) · [Library Master 块](../io/binary/v3/TechLibraryChunks.cpp#L150) · [归档恢复](../io/binary/v3/BinaryV3Archive.cpp#L198) · [Rust v3 读取表定义](../bindings/rust/eccdb-reader/src/design.rs)

## 6. Viewer 派生几何在哪里

ECCDB 用 `DesignGeometryStorage::bounds()`、路由几何函数和放置变换按需计算范围，并保留摆放实例的空间索引。`DesignRegistry::geometryEpoch()` 表达会影响这些计算的修改。CXX backend 持有另一棵按 Viewer Shape 组织的分层索引，同时枚举独立 Registry 几何和紧凑 Wire。它按 geometry epoch 懒更新，用候选记录生成视口投影，再把图形批次送给 Rust 绘制。核心范围计算（已删除的 `DesignGeometryStorage.cpp#L165`） · [核心实例索引](../storage/design/netlist/storage/DesignInstanceSpatialIndex.cpp) · [几何代次](../storage/design/DesignRegistry.h#L34) · [CXX 分层索引](../../../../../ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/DesignGeometrySpatialIndex.cpp#L233) · [CXX 投影](../../../../../ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/geometry_projection.cpp)

普通会话的 Overview 已有 CXX 进程内对象和独立磁盘缓存入口。打开三域文件或单文件 v3 时采集输入身份，可以复用缓存。会话 revision 或 geometry epoch 离开打开时的状态后，当前缓存路径会改用会话内计算。这里缓存的是概览结果，LEF Pin/OBS 源轮廓仍在 ECCDB Library。旧 ECCDB v3 Render/Overview 的退役与当前 CXX 缓存边界见存储审计。[CXX Overview 缓存](../../../../../ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/chip_view_backend.cpp#L675) · [存储审计](ChipViewer_Audit_Storage.zh-CN.md)

## 7. 为下一轮精简保留的调查项

1. **Library Port/OBS 是可单独研究的一组。** 当前明确有 `owner → ID 列表 → registry payload` 的间接访问。研究将几何直接挂到 clause 或 Library 域连续表时，先盘清 `GeometryShapeId` 是否进入可编辑接口、二进制和外部调用。按 Master 局部坐标存一份的共享语义仍然适用。
2. **独立特殊网几何与 Wire Path 分别核查。** 独立几何有 DEF 导出、工具和 CXX 直接读取，原始记录需要继续提供。可以评估由 Net 直接持有类型化数据，或者通过本地槽位寻址。调用方需要保持顺序、属性、删除后的引用语义和 DEF 往返。现有紧凑 Wire 已走专用布局。
3. **序列化重复表达适合单独计数。** v3 的 `GeometryPod`、点表和 Library 派生读表已有明确位置。下一步先数真实输入上的各类记录与字节，再审 POD 读取方，区分可以去除的重复写出和需要继续提供的查询能力。

本轮交付为源码调研。这里的建议还未经过布局实验，尚无各类数据的占比、实体开销或保留任一种布局的实测差值。

### Library 的组件应该挂在哪个实体上

Port 本身已有实体和 `LibraryMasterPort` 组件。更新 Port 时保留 Port ID，替换整个组件并销毁原有子几何。OBS 已是 Cell Master 上按需创建的 `LibraryMasterObs` 组件。建议保留这两个挂载点，在已有组件的 layer clause 内直接保存矩形和多边形，在 Port/OBS 内直接保存 Via 放置值。重复出现的同层 OBS clause 可能带不同的 SPACING、WIDTH 等属性，应保留各 clause 的边界和顺序。[Port 创建与更新](../storage/library/master_port/storage/MasterPortStorage.cpp#L143) · [OBS 挂载](../storage/library/cell_master/storage/CellMasterStorage.cpp#L165) · [OBS 的层条款](../storage/library/cell_master/model/MasterObsComponents.h#L29)

HEAD 中的写入类型 `GeometryInput` 已按 Rect 和 Polygon 分表，`appendUnchecked()` 先创建所有矩形，再创建多边形。这条正式写入路径已经按类型分组。按此语义可以在持久条款内分别存两个数组，由 Store 负责写入校验。这个决定只涉及 clause 内部，两种类型均有需要保持的遍历顺序。iRT、iDRC、LEF 导出和 v3 Library 写盘均有直接按子 ID 取值的路径，实施时须逐一迁移。Design 特殊网另有按单条句柄删除的调用约定，应单独评估。[当前工作树中的公共值类型草案](../storage/common/PlanarGeometry.h) · 写入顺序（已删除的 `DomainGeometryStorage.h#L136`） · [iRT](../adapters/irt/RTInterfaceEccdb.cpp#L431) · [iDRC](../adapters/idrc/DRCInterfaceEccdb.cpp#L407) · [LEF 输出](../io/lef/LefLibraryExporter.cpp#L398) · 单条几何删除（已删除的 `DesignGeometryStorage.cpp#L247`）

### Port 和 OBS 的精简规模估算

仅给现有 Point/Rect 注册 Boost.Geometry traits，仍需维持 DBU、边界相交语义及序列化，预计行数大致持平。若 Port/OBS 组件直接持有几何值，可省去为每个子记录创建实体、替换时追踪新旧 ID、逐条销毁及相应异常清理。按当前函数边界，MasterPortStorage.cpp 共 243 行，估计净减 40–70 行。CellMasterStorage.cpp 共 358 行，估计净减 60–100 行。合计 601 行中的 100–170 行（约 17%–28%）。区间扣除了仍需保留的校验、追加与 owner 关系处理。这个估算只覆盖上述两个实现文件。生产树净差还取决于直接消费者、归档读写及历史版本恢复，本轮未作 diff 原型。Tech 仍共用 DomainGeometryStorage，Design 仍使用独立实体与 Wire 句柄。

### 两个 geometry 目录自身的精简空间

工作树行数为 storage/geometry 18 文件 1,674 行，service/geometry 7 文件 1,684 行。上节的 100–170 行属于 Library 的两个实现文件，应单独记账。服务目录中 PhysicalDesignService 的头和实现占 1,428 行。按函数体只有一条直接返回 Tech、Library 或 Design 存储调用的表达式计，当前匹配 43 个定义（含重载）。以现有每个定义约 5 行计算，候选实现体量约 215 行；最终可删量取决于适配器是否已经有对应 Store，以及哪些查询应继续集中提供。[转发示例](../service/geometry/PhysicalDesignService.cpp#L615)

存储目录内，DomainGeometryStorage 的 shapeCount 只取 span 长度，本次在 ecc-tools 的 src 和相邻 Studio 的 CXX backend 内未发现调用。相同目录内的 DesignGeometryStorage 仍负责解析紧凑 Wire 和独立实体两套句柄、按 owner 删除以及归档恢复校验；迁移 Library 的 Port/OBS 对这些 Design 分支没有直接影响。Tech 固定 Via 仍通过 DomainGeometryStorage 存几何。扩大精简时，应分别审计 Tech 与 Design 的所有者和消费者，保留实例查询、几何变更通知和各域的写入约束。

## 8. 几何核心精简实施规划

消费者必须满足的行为见[公共几何需求规格](ECCDB_Public_Geometry_Requirements.zh-CN.md)。公共类型和删除边界的详细类图、数据结构、调用影响与阶段验收见[公共几何重构设计](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md)。本节只保留整体阶段顺序，实施前以后者为准。

**目标**：用最短的读取路径表达设计。给定一个库 Port 就能遍历其局部轮廓，给定一个实例和朝向就能得到放置后的 Pin，给定一条 Wire 记录就能定位、修改和保存它。每个阶段以少维护一份数据、一个生命周期或一层转发来衡量，文件移动单独记账。

### 职责与归属

| 位置 | 承担的职责 | 边界 |
|---|---|---|
| storage/common | DBU Point、Rect、Polygon 及需要时的值集合、包围盒、多边形算法 | 类型可脱离数据库使用。适合的算法通过 Boost 适配，保留坐标宽度、边界相交与溢出约定 |
| Library、Tech | Port、OBS 和 Via 定义拥有局部几何。层、mask、规则放在定义它们的条款上 | 实例共享 Master。固定 Via 保存轮廓，生成式 Via 保存参数 |
| Design 与 routing | 业务对象、原始布线、必要索引、可定位源记录和写入约束 | 实例范围查询继续服务工具。几何变更发布 revision/epoch，支持缓存失效 |
| ECCDB 物理服务 | 工具共享的跨域物理计算，例如放置变换和逐层 Via 展开 | 只有单次 Store 转发的接口，按调用方能否直接访问 Store 决定去留 |
| Studio CXX 与 Rust | CXX 持有会话、分层 Shape 索引、拾取、LOD、显示缓存和编辑协调。Rust 负责手势、预览、绘制 | 编辑最终写回 ECCDB。缓存可从源记录重建 |

### 实施顺序与每阶段出口

| 阶段 | 交付 | 完成条件 |
|---|---|---|
| 0．确定基线 | 区分现有未提交代码、公共值类型草案、远程 v2 的物理服务拆分。记录草案触及的头文件、CMake 与直接调用方 | 确定复用哪些改动，标记验证状态。涉及物理服务的修改映射到上游三个实现文件 |
| 1．Library Port/OBS 纵向迁移 | 组件按 clause 直接拥有矩形、多边形及相应属性，Via 放置仍在 Port/OBS 下。同步 LEF 导入导出、归档和直接读取的 iRT/iDRC、物理服务及 CXX 调用路径 | 同一 Master 的多实例共享源轮廓。替换 Port、重复同层 OBS 条款、带 Via 的轮廓及放置变换正确。新数据读写往返后相同。移除这一类子实体的创建、销毁、ID 列表及失败清理 |
| 2．转回 CXX 编辑 | 对照远程 Studio 的 Wire/PDN/Via 操作，用一条实际编辑串通拾取、预演、版本检查、执行、失效、保存和重开 | 一次成功修改能定位源记录并刷新画面，陈旧请求或固定布线受保护时保持设计一致。以这条链确定哪些源记录需要跨操作引用 |
| 3．按来源收缩其余核心 | 先检查 Tech 固定 Via 的几何 ID 消费者，再分批评估 Design 的边界、Fill、Blockage、独立特殊网。紧凑 Wire 已有专用定位。逐类登记调用方、编辑粒度、归档读写与失效规则 | 每迁完一类才移除对应 registry 分支。通用实体管理的最后一个生产读写和归档依赖消失后，才移除整个实现。固定 Via、Fill 等删除约束回到各自 Store |
| 4．服务与归档收尾 | 在上游拆分后的物理服务上清理可直接替代的转发。归档逐表盘点 writer、原生恢复和 POD 读取方，将 Viewer 派生数据归 CXX cache | 核心可脱离 Viewer 完成设计读写，工具可枚举精确几何。格式变化沿用版本机制，登记所需旧档读取路径。生产调用方收口后再删重复表 |

**验证节奏。** 开发期每批只做有针对性的编译与语义往返。Library 批覆盖 LEF、三域/v3 和放置后轮廓，编辑批覆盖成功、拒绝和保存重开。整批完成后沿主计划统一做真实 headless 操作与截图、旧库调用审计、同源 routed test10 的 Release 耗时/RSS 对照。单独记录实际删除的生命周期、目录内外净行数和归档字节，候选行数不能充当实测收益。

**当前状态。** 阶段 0 已识别未提交的 PlanarGeometry 和多边形分解文件移动。Library 仍通过独立实体持有源几何。阶段 1–4 是后续交付，当前规划没有引入新的格式、存储布局或产品行为。

### 集合使用审计

2026-12-11 核对 ecc-tools HEAD `4b600f87e`、未提交草案和相邻 Studio 工作树。HEAD 的 `GeometryInput` 含矩形数组和多边形数组；草案将它改称 `PlanarGeometry`，把 `GeometryPolygonInput` 和持久 payload 的点序列共用。名称变化不表示已完成 Port/OBS 持久化迁移。

| 路径 | 实际消费方式 | 对目标类型的约束 |
|---|---|---|
| LEF 导入 → Port/OBS 写入 | 导入器分别填充矩形和多边形，Store 按条款把整组交给 append/appendTrusted。存储先写全部矩形，再写多边形 | 写入存在批量操作，条款顺序和各类内部顺序有意义。未见在这条路径恢复两类之间原始交错次序的能力。[导入](../io/lef/LefLibraryImporter.cpp#L726) · [Port](../storage/library/master_port/storage/MasterPortStorage.cpp#L210) · [OBS](../storage/library/cell_master/storage/CellMasterStorage.cpp#L321) |
| Tech Via 和 NDR Via | bottom、cut、top 各接收一组轮廓，分别规范化、校验和追加，并可在失败时撤销已创建的记录 | 整组传参有实际用途。迁移 Library 后仍应保留 Tech 写入侧的输入结构，或者提供经调用方验证的替代入口。[输入字段](../storage/tech/via_master/storage/ViaMasterInput.h) · [NDR 写入](../storage/tech/non_default_rule/storage/NonDefaultRuleStorage.cpp#L29) |
| iRT、LEF 写出、CXX Pin 投影 | iRT 遍历条款并分解多边形，LEF exporter 按条款输出，CXX 消费放置后的 Pin visitor | 调用方要的是层、轮廓及放置语义。这些操作可以直接遍历条款字段，不要求跨模块传递一个拥有坐标的通用集合。[iRT](../adapters/irt/RTInterfaceEccdb.cpp#L1092) · [LEF 导出](../io/lef/LefLibraryExporter.cpp#L398) · [CXX](../../../../../ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/pin_projection.cpp#L50) |

**设计取舍。** 公共值类型采用 `Point`、`Rect`、`Polygon`。Port/OBS 条款直接持有 `rects`、`polygons`，Via 放置保存在所属 Port/OBS。输入端保留有消费者的批量传参能力。只有出现跨业务域的共同所有权或必须整组交付的公共 API，才重新评估通用集合。实施时检查 Tech 和 NDR 输入、归档 schema 与 SDK 导出，确认草案中的旧类型名可以退出后再删代码。
