# EccDB 架构设计

**架构设计** · [C++ 开发指南](guide.md) · [API 参考](api.md) · [测试与验证](testing.md) · [性能报告](performance.md) · [English](../en/index.md)

EccDB 是面向芯片物理设计的 C++ 数据库。它从 LEF 读取工艺规则和单元定义，从 DEF 或结构化 Verilog 建立设计，向布局、布线和分析工具提供统一的网表和几何数据。

EccDB 的内存数据库建立在 [EnTT](../../../../third_party/entt/entt/entity/registry.hpp) 的实体与组件存储模型上。EnTT 负责分配实体 ID、按类型存储组件，并筛选具有指定组件的实体。EccDB 在此基础上定义芯片设计对象，维护对象间的关系，并通过服务协调设计修改。

数据库分别记录逻辑连接、单元位置和金属走线。三者相关，但更新规则不同。例如，移动一个标准单元会改变引脚在芯片上的位置，也会影响空间查询结果；原有的网络连接和布线坐标则保持不变。这个区别决定了数据的组织方式，也决定了工具在修改设计后需要重新计算哪些结果。

## 1. 数据组织与生命周期

[Database](../../database/Database.h) 负责导入、导出和诊断。每个打开的数据库拥有一个 [ChipSession](../../session/ChipSession.h)，其中包含工艺库、单元库、当前设计、设计层次和可选的分析结果。各项服务通过同一个 `DatabaseContext` 访问这些数据，不为每个工具复制一份设计。

| 存储模块 | 主要内容 | 引用关系 |
| --- | --- | --- |
| `TechStore` | 工艺层、过孔定义、布线规则 | 为库和设计提供工艺定义 |
| `LibraryStore` | 单元类型、尺寸、引脚、端口图形和阻挡 | 端口图形引用工艺层 |
| `DesignStore` | 实例、线网、放置、布线、约束和填充 | 实例引用库单元，布线引用层和过孔 |

三个存储模块各自拥有一个 `entt::basic_registry`。[TechRegistry](../../storage/tech/TechRegistry.h)、[LibraryRegistry](../../storage/library/LibraryRegistry.h) 和 [DesignRegistry](../../storage/design/DesignRegistry.h) 分别使用 `TechEntity`、`LibraryEntity` 和 `DesignEntity` 作为实体类型。同一模块内的各类对象共享注册表。例如，网表和布线都通过 `DesignNetId` 引用设计注册表中的同一条网；实例则通过 `LibraryCellMasterId` 引用单元库注册表中的原型。

此处的单元类型称为原型（Master）。设计中每使用一次原型，就产生一个实例。同一原型的所有实例共享尺寸和引脚轮廓，各自保存位置、朝向和连接。这样可以避免在大规模设计中重复存储相同的库图形。代价是查询实际引脚位置时，需要结合库定义和实例位置进行坐标变换。

下图中，实线表示所有权，虚线表示使用已有对象或引用其数据。服务的使用期不能超过对应的上下文和会话。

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

## 2. 网表与连接关系

[双与门设计](../../tests/fixtures/pdk-derived/sky130hd/input/and2.def)中，`u0` 和 `u1` 引用同一个 AND2 原型。两个实例都有输入脚 A，但 `u0/A` 连接输入网 `a`，`u1/A` 连接内部网 `link`。因此，名称、方向和几何形状由库引脚定义，连接关系则记录在各自的实例引脚上。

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

网表支持双向查询。给定实例引脚，可以直接取得它连接的网络；给定网络，可以分别列出实例引脚和芯片顶层引脚。以 `link` 为例，它有两个实例引脚 `u0/X`、`u1/A`，没有顶层引脚。输入网 `b` 同样有两个实例引脚，但还连接顶层引脚 B。一个顶层引脚可以包含多组物理图形，计算逻辑连接数时仍只计一次。

普通网和特殊网使用相同的网络 ID 类型，在端点上分别记录为 `net` 和 `special_net`。两种连接可以同时存在。[连接服务](../../service/connectivity/ConnectivityService.h)改接引脚时，根据目标网的类别更新对应关系，并同步维护新旧网络的引脚列表。只修改其中一侧会导致正向查询与反向查询不一致。

## 3. EnTT 存储模型与索引

在 EnTT 中，实体（Entity）标识一个对象，组件（Component）保存这个对象的不同数据。以[创建实例](../../storage/design/netlist/storage/DesignInstanceStorage.cpp)为例，EccDB 为 `u1` 分配一个实体，在该实体上添加两个组件：`DesignInstance` 保存原型引用和放置属性，`DesignInstanceTerms` 按顺序保存引脚 ID。每个引脚有各自的连接关系，需要独立标识，因此引脚本身也是实体。

EnTT 按组件类型分别建立[存储池](../../../../third_party/entt/entt/entity/storage.hpp)。每个池用稀疏集（Sparse Set）将实体 ID 映射到池内位置，组件数据按页存放。遍历实例位置时，只需读取 `DesignInstance` 组件，不必同时读取引脚列表。实例和实例引脚启用了 `in_place_delete`，删除一个对象不会搬移其他仍在使用的同类记录。这一保证不延伸到组件内部的动态数组。

[网表实现](../../storage/design/netlist/storage/DesignNetlistStorage.cpp)使用 EnTT 视图（View）区分普通网和特殊网。两者都有 `DesignNet` 组件，只有特殊网附带 `DesignSpecialNet` 标记。网络的可选属性另存于 `DesignNetOptions`，普通信号网不必为未使用的字符串和规则列表预留空间。

| 查询接口 | EnTT 视图 |
| --- | --- |
| `regularNets()`：排除带特殊网标记的实体 | `_registry.view<const DesignNet>(entt::exclude<DesignSpecialNet>)` |
| `specialNets()`：同时具有网络组件和特殊网标记的实体 | `_registry.view<const DesignNet, const DesignSpecialNet>()` |

视图按组件组合筛选实体，EccDB 再将符合条件的实体转换成网络 ID 列表。引脚顺序、双向连接和布线规则由 EccDB 维护。布线存储也体现了这一分工：导线是实体，导线内的线段和过孔则采用紧凑记录，不为每个图形单独创建 EnTT 实体。

[EnttId](../../storage/common/EnttId.h) 将注册表的实体类型和组件类型组合成 C++ 的强类型 ID。例如，`DesignInstanceId` 和 `DesignNetId` 的底层实体类型相同，但接口不能混用两种 ID。示例中的 AND2 有五个引脚，因此两个实例及其引脚合计占用十二个实体，尚未计入网络和其他对象。评估设计容量时，应按实体总数而非实例数选择[设计 ID 位宽](../../storage/design/schema/DesignEntitySchema.h)。32 位模式使用 20 位索引和 12 位代次，约有一百万个实体位置；64 位模式各使用 32 位。代次用于区分先后使用同一位置的对象。

[名称索引](../../storage/design/netlist/storage/DesignNetlistStorage.h)先将名字映射为符号编号，再通过对应的散列表查找对象 ID。查找实例引脚时，先从原型取得引脚序号并核对库引脚 ID；只有序号不再匹配时，才需要扫描该实例的引脚列表。

[网络引脚列表](../../storage/design/netlist/model/NetTermList.h)根据连接数采用两种删除策略。列表不超过 32 项时，顺序查找并删除。加入第 33 项时，建立从引脚 ID 到列表位置的索引。随后删除任一项，只需把末项移入空位并更新索引，无需搬移其余全部元素。因此，列表下标不能代替引脚 ID。列表缩减至 32 项时，位置索引随之释放。

## 4. 几何与布线表示

库图形使用单元局部坐标，设计几何使用整数数据库单位（DBU）。计算实例引脚位置时，先将尺寸换算成相同单位，再按实例朝向做旋转或镜像，最后加上实例原点。矩形变换后需要重新确定左下角和右上角。[几何变换](../../storage/design/GeometryTransform.h)使用宽整数计算中间值，再检查结果是否在有符号 32 位坐标范围内。

以[样本单元库](../../tests/fixtures/pdk-derived/sky130hd/input/and2.lef)中的 A 脚为例，设计单位为 1000 DBU/µm，单元宽 2300 DBU。该引脚在 li1 层的第一个矩形，局部 X 范围为 [100, 775]。实例 `u1` 的朝向是 `FN`，即左右镜像，因此矩形的设计坐标范围为 [X + 2300 − 775, X + 2300 − 100]。这里的 X 是实例的放置坐标。

| 对象 | 移动前（DBU） | 向右移动 460 DBU 后 |
| --- | ---: | ---: |
| 实例原点 X | 4600 | 5060 |
| 引脚矩形 X 范围 | [6125, 6800] | [6585, 7260] |
| 原走线终点 X | 6600 | 6600 |

走线终点的 Y 坐标为 1200，位于矩形的 Y 范围 [1075, 1325] 内。此次移动后终点仍在矩形内，但距左边界仅余 15 DBU。判断完整的物理连接还要考虑线宽、端部延伸和同层其他图形，不能仅依据网表中的连接关系。

[导线](../../storage/design/routing/component/RoutingComponents.h)将线段、过孔、补丁和独立点分开存储，用一张顺序表还原它们在路径中的先后关系。例如，一条跨层导线可以表示为：

```text
order[0] → segment[0]   M1 (0,0) → (800,0)
order[1] → via[0]       M1 → M2 @ (800,0)
order[2] → segment[1]   M2 (800,0) → (800,500)
order[3] → patch[0]     M2
```

每个顺序项占 4 字节，高 2 位表示图形种类，低 30 位表示对应数组的下标。线段、过孔和补丁的[基本记录](../../storage/design/routing/component/CompactWireBuffer.h)各占 24 字节。掩码、过孔阵列和端部延伸等属性按需存储。估算内存时还需计入导线对象、数组容量和索引。图形句柄记录导线的位置、代次和内部顺序项，遍历顺序改变时仍可定位原图形。

特殊网还可以直接包含矩形、多边形或过孔。这些记录不属于导线。统计整条网的几何时，应分别遍历导线和独立图形；统计过孔数量时，则不能把一个过孔在多个层上的图形重复计数。

## 5. 空间查询与变更通知

[实例空间索引](../../storage/design/netlist/storage/DesignInstanceSpatialIndex.cpp)用 R 树保存已放置、固定或处于 `COVER` 状态的实例外框。外框由原型尺寸、朝向和位置决定，不含放置预留区和走线。窗口与外框相交即可命中，包括边界相接。需要判断具体引脚是否相交时，还应对候选实例做逐层几何计算。

首次查询时批量建树。随后的实例修改先记入待更新列表，下次查询再根据保存的旧外框移除旧条目，并按当前位置重新插入。列表可记录 256 次变化；超过容量或无法确定具体实例时，旧树失效，下次查询重新构建。完整结果按 ID 排序，因此命中数量也会影响耗时。

[数据库上下文](../../service/context/DatabaseContext.cpp)通过同步通知协调工具缓存。以删除实例为例，观察者可以在删除前读取旧位置，删除后则只能使用原 ID 清理缓存。一次通知可以涉及多个对象。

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

`context.revision()` 表示已发布的设计变更。实例索引和几何缓存另有各自的版本号。例如，修改线宽规则可能影响金属范围，但不会移动任何实例。多个线程需要读取同一状态时，应用可通过 `freezeReads()` 在读取期间禁止修改，不必复制设计。访问控制本身不负责回滚多步编辑。

## 6. 持久化与恢复

原生二进制格式分别保存工艺、单元库和设计，按依赖顺序恢复。文件中保留符号、实体、组件和有序连接列表。名称索引、引脚序号、网络位置表和约束引用等可从这些记录重建，空间树则在首次使用时生成。

[导入器](../../io/binary/BinaryDatabaseImporter.cpp)检查文件类型、版本和实体位宽，再由 [DesignStore](../../storage/design/DesignStore.cpp) 绑定唯一的设计根对象。完整的设计一致性检查由 `validate()` 单独执行，避免每次打开大设计都扫描全部关系。

[v3 归档](../../io/binary/v3/BinaryV3Archive.h)支持将设计层次和分析数据与设计一同保存，也允许按需读取数据块。两种格式的使用方法见 [C++ 开发指南](guide.md)。
