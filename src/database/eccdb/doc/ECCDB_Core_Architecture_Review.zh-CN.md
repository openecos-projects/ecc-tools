# ECCDB 整体架构审查与精简建议

2026-12-12，基于 ecc-tools `refactor/eccdb-v2@4b600f87e` 和 ecos-studio `yell/eccdb_v2@2f1a33fc`，包含两仓未提交修改。本文区分现状和建议。当前实现进度仍查[公共几何计划](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md)。

**沿用 Tech、Library、Design 三域，让完整的可写设计只有一种持有方式，每个业务操作只有一处负责提交。** 读取允许直接借用源值。几何、规则、连接与归档按各自语义复用代码。判断精简是否有效，可以看新增一个源字段、一次编辑或一种读档方式时，调用方要跟着修改几处。

## 1. 审查范围和依据

下表为 A1–A4 实施前的基线。扫描 ECCDB 目录下 C/C++ 和 Rust 源文件，包含未跟踪文件。排除路径分量为 `test`、`tests`、`benchmarks`、`doc`、`target`、`build` 和 `generated` 的目录。计数包括注释、空行和文件内的测试，不代表构建时全部启用。对下表中的关键路径追踪了实现和外部使用点，未逐行审阅所有文件。

| 范围 | 文件 | 物理行 | 主要维护问题 |
| --- | ---: | ---: | --- |
| storage | 146 | 20,909 | 三域源记录、索引、顺序与引用约束。逐项清单见[几何审查](ECCDB_Geometry_Storage_Survey.zh-CN.md#可合并或删除的具体定义) |
| io | 75 | 19,542 | 外部格式语义、快照、只读表及版本分派 |
| adapters | 58 | 16,301 | 工具算法输入、阶段结果和回写 |
| bindings 和 include | 59 | 6,797 | C 句柄、C++ SDK、Rust FFI 及独立 reader |
| service | 21 | 5,530 | 修改协调、跨域物理计算和单表转发混用 |
| database、session、index、根头 | 12 | 950 | 体量小，决定对象寿命和各入口依赖 |
| 合计 | 371 | 70,029 | 另查 Python、命令入口及 Studio CXX，未计入上述总数 |

重点调用方为 [ECC 工具调度](../../../interface/eccdb/EccdbCommands.cpp)、[Python](../../../interface/python/py_eccdb/py_design_api.cpp)、[iRT](../adapters/irt/RTInterfaceEccdb.cpp)、[iMJ](../adapters/imj/AntennaRepairEccdb.cpp)、[Place](../adapters/place/PlaceMutationEngine.cpp) 和相邻仓库 `ecos/chip-viewer/crates/chip-view-backend/cpp/chip_view_backend.cpp`。CMake 中多个原生模块的对象合入同一 [eccdb_core_shared](../CMakeLists.txt)。原生头文件按目录安装，`EccDB::sdk` 则链接 C ABI。仓内零调用可以列入删除候选，无法证明所有外部使用者均已迁移。

## 2. 先收敛完整设计的所有权

审查时有两种完整设计持有方式。A2 已将它们统一到 ChipSession，避免 Python 转换时再建一组三域。

| 入口 | 现状与约束 |
| --- | --- |
| C++ [Database::open](../database/Database.cpp) | 持有 ChipSession 与导入诊断。支持 LEF/DEF、LEF/Verilog 和原生三文件。移动或 takeSession 后借用的 Context 地址保持稳定 |
| [ChipSession](../session/ChipSession.h) | 直接持有三域、Context、可选使用的层次和分析包，v3、C、Python、Place 使用。Context 只借用 Store |
| [Python 三文件导入](../../../interface/python/py_eccdb/py_tools.cpp) | 三文件及文本直接移交完整会话，删除 Registry 交换及第二套索引恢复清单 |
| Studio CXX | Session::Impl 持有 ChipSession，SnapshotFormat 指示保存方式。层次 Bus 和时钟按实际数据读取 |
| [C](../bindings/c/src/c_db.cpp) 与 [Python](../../../interface/python/py_eccdb/py_core_types.cpp) | 支持部分读取。全局信息或网表读取可停在 v3 只读表，首次需要可写对象时再物化。Python 还有压缩 DEF、诊断、可选保留层次等语义 |

**选择已有 ChipSession 作为完整设计的持有者。** `Database` 保留便捷打开、诊断和保存入口，内部持有地址稳定的 Session，其他入口可以直接接收同一加载实现生成的 Session。小型工具仍可借用独立 Store 构造 Context。每个设计各有自己的实例，允许同时打开多个设计。

```mermaid
flowchart TD
  Text["LEF / DEF / Verilog"] --> Load["格式导入或恢复"]
  Native["原生三文件"] --> Load
  V3["v3"] --> Load
  V3 --> Partial["按需只读表"]
  Partial -->|首次需要完整对象| Load
  Load --> Session["ChipSession 持有完整设计"]
  Session --> Stores["Tech / Library / Design"]
  Session --> Ctx["DatabaseContext 借用三域"]
  Session --> Extras["层次和分析包"]
  Ctx -.借用.-> Stores
  NativeAPI["Database 或绑定持有 Session"] --> Session
  Edit["业务修改"] --> Ctx
  Read["源数据读取与跨域计算"] --> Stores
  Tools["EDA 适配器与 CXX backend"] --> Read
  Tools --> Edit
```

原生三文件依次恢复到候选 Session 的 Tech、Library、Design，复用单域解码、根绑定和索引重建。失败销毁候选对象。文本诊断、部分读取保留。

保存格式是入口的显式选择。Studio 记录三文件或 v3 的保存方式及附件路径，读取 Bus 和时钟看层次及包是否存在。不能用持有者的 C++ 类型判断附件是否存在，也不能把三文件缺失的时钟包当作空的分析结果。保留原有写入暂存、冲突检查和 Bus 附件行为。

## 3. 给源值、关系和派生数据划界

| 问题 | 决定 | 实例 |
| --- | --- | --- |
| 能否被其他对象长期引用或独立修改 | 有明确业务身份时保留 ID。仅在所属对象内寻址时使用局部键 | Instance、Term、Net、Wire、Via 定义、Port 有业务 ID。SPECIALNET 独立条款用 Net ID 加局部序号，Wire 内部用带代次的 ShapeHandle |
| 子项是否与父对象一起创建、替换和销毁 | 直接持有值。语义相同且常一起读写的字段可组成公共值 | Port 和 Slot 共用有序 LayerGeometry。OBS 具有额外的间距与宽度，Fill 还有 Via 分支。重复出现的同一层不能被哈希表覆盖 |
| 是否需要独立附着或只在少量对象出现 | 可选组件有用。总成对存在的组件先检查访问和归档，再决定内嵌 | Master 的 OBS、Net 的 Guide 和通配连接是可选数据。TechViaGeometry 与 TechViaMaster 总是成对创建，普通和 NDR Via 都需覆盖 |
| 删除后能否从其余记录完整恢复 | 能恢复的加速结构放在查询方。无法恢复的顺序和关系保留在源模型 | 库逻辑端点名称索引、实例邻域树可重建，Net 内 Wire 顺序、DEF NEW 分组、mask、方向和原点具有源语义 |
| 变化是否仅因观察者、缩放或算法而起 | 由消费者拥有 | CXX 的投影、层过滤、拾取键、LOD 和磁盘缓存，iRT 的障碍、网格与邻接图，Place 的物理表和时序表 |

**一个容易误删的例子是 Net 到 Wire 的顺序。** [RoutingStorage](../storage/design/routing/storage/DesignRoutingStorage.cpp) 的 `_wires_by_net` 同时承担查找和网内顺序。Wire 上的 `net` 只回答归属。删除可能改变 EnTT 的紧凑排列。原生 [writeDesignPayload](../io/binary/BinaryPayload.cpp) 和 [v3 RoutingChunk](../io/binary/v3/RoutingChunk.cpp) 都先取 `wiresInNetOrder()`。以后若改为 Net 上的可选有序 Wire ID 列表，应让它取代现有列表，保留删除与重插后的顺序测试。当前没有必要同时更换 Wire 布局或持久化图。

**另一个例子是实例和库引脚。** [DesignInstanceTerm](../storage/design/netlist/model/NetlistComponents.h) 保存 Instance 与 MasterTerm ID、序号和连接。名称索引挂在[库 Master](../index/LibraryMasterTermNameIndex.h) 上，[查询](../storage/design/netlist/storage/DesignInstanceStorage.cpp) 用序号快速匹配并在必要时回退。历史文档所说的每实例名称表和直接指针字段已经不符合当前模型。适配器仍可能短期借用指针，保留其生命周期约束。

### 如何判断一次抽象有用

用一次具体修改检查依赖。假设给库 Port 增加一种 LEF 条款属性，应在 Port 或条款上表达，调整 LEF 读写、归档和实际关心它的工具。坐标算法、Slot、Fill 和 Viewer 的通用命中键都无需增加字段。若把所有源对象塞进带 owner、kind 和若干可选字段的 Shape，新增这一项就会迫使每个消费者理解“在哪些类型上有效”。同样，若只改 Wire 冷数据的内部编码，理想情况下只需改 Wire 编解码及直接依赖布局的归档，Viewer 的放弃编辑逻辑应该仍可使用源句柄和坐标。

保留小而直接的结构体本身成本很低。只有在多个调用方反复做字段搬运、重复维护同一约束，或同一变化必须修改多处时，合并才有明确收益。反向查询也按使用期选择。端点归属、库 Port 所属 Term 是长期关系。屏幕上的 Via 金属片指向哪条 Wire 是本次投影的关系，CXX 依据源句柄生成，跨修改使用前检查版本。

### common、类型与校验

- 基础公共头只放无业务依赖的值、DBU 算法和通用容器。依赖 TechLayerId 的 LayerGeometry 放在 Tech 层定义旁。库 Via 落点、实例朝向、生成 Via 公式各自留在使用它们的领域。单一模块的辅助函数收回实现文件。避免再增加一套 common 转发头。
- 一个概念使用一个主名称。设计中 InstanceTerm 与 BlockTerm 表示逻辑端点，BlockPin 表示物理端口，库中 MasterTerm 与 MasterPort 对应。原生网表的 Pin/Term 同义接口已移除。保留 DEF PIN、LEF PIN 与算法中的物理 Pin 术语。空的 TechStoreOptions、LibraryStoreOptions 和旧 Wire View 已删除。
- 校验放在能判断该规则的位置。解析器检查语法，Store 保证合法值、层和对象引用，业务修改保证跨对象约束，读档保留格式、长度、版本、寻址边界及构建索引所需的检查。可信归档的业务一致性由调用方按需诊断，见[时序图](ECCDB_Public_Geometry_UML.zh-CN.md#可信归档的打开与显式诊断)。以 [Fill](../storage/design/fill/storage/DesignFillStorage.cpp) 为例，打开时只按最大源序号恢复下次追加位置。创建和显式诊断共用 validateFill。
- [Netlist](../storage/design/netlist/storage/DesignNetlistStorage.cpp) 管端点及名称，[Routing](../storage/design/routing/storage/DesignRoutingStorage.h) 管 Wire 和独立布线。两者以 Net ID 关联。[ConnectivityService::deleteNet](../service/connectivity/ConnectivityService.cpp) 已负责断端点、删除 Wire、清独立几何和发通知。保留底层拒绝删除仍有引用的 Net，避免两个模块各自级联删除。

## 4. 统一提交语义，保留直接读

一次修改需要回答三个问题。谁可以改源值，谁维护引用和索引，谁通知已经观察到旧值的调用方。

| 路径 | 当前实现 | 建议 |
| --- | --- | --- |
| iRT 写回 | `outputNetList` 批量调用 [commitRoutedResults](../service/routing/RoutingService.cpp)，只替换选中的 routed Wire，未返回结果的 Net 保留 | 沿用该入口。适配器负责算法结果到源值的转换 |
| Viewer 平移与放弃 | CXX 检查预期版本，通过 [RoutingService](../service/routing/RouteTranslation.cpp) 预览和批量写回。保存累计逆位移 | 源服务校验整批目标和坐标，通知一次。CXX 管理预览、放弃和缓存 |
| Instance 摆放 | [placeBatch](../service/instance/InstanceService.cpp) 直接写 Registry 并清 PA、标记实例索引、更新几何版本和通知。单项更新走 NetlistStorage | 共用底层摆放写入和索引标记。保留批量预检和合并通知，避免逐项复制整个 Instance |
| Place 尺寸和缓冲变更 | [PlaceMutationEngine](../adapters/place/PlaceMutationEngine.cpp) 使用主 Context 延迟通知 | 保留专用回滚，成功后发布变更 |
| C 和 Python 事务 | [C](../bindings/c/src/c_tx.cpp) 和 [Python](../../../interface/python/py_eccdb/py_core_types.cpp) 用 [v3 clone](../io/binary/v3/BinaryV3Archive.cpp) 获取内存快照。C 还恢复句柄映射 | 回滚快照属于会话层。语言绑定分别处理令牌、错误和线程约束。改动归档须覆盖回滚，不能只验文件往返 |

批量平移使用 RouteTranslation，包含源句柄和 64 位 DBU 位移。预览和提交共用检查，同一目标重复出现时整批拒绝。

```mermaid
sequenceDiagram
  participant V as CXX backend
  participant R as RoutingService
  participant S as DesignRoutingStorage
  participant C as DatabaseContext
  V->>C: 写保护下核对会话版本
  V->>R: translateRoutes 源句柄与位移
  R->>C: 取得写保护
  R->>S: 整批解析与预检
  alt 目标过期、不可移动或越界
    R-->>V: 返回错误，保留旧源值
  else 有实际变化
    R->>C: notifyBefore 提交前通知
    R->>S: 提交坐标并标记几何变化
    R->>C: 发布受影响的 Net 和源句柄
    R-->>V: 提交成功
    V->>V: 更新撤销记录并失效派生投影
  end
```

CXX 在写保护范围内检查会话版本，服务校验源值。空操作不增加版本。预检失败时保留原值。放弃也通过相同服务提交逆位移。

**版本各有含义。** [Context](../service/context/DatabaseContext.cpp) 的 revision 随本 Context 的成功通知推进。[DesignRegistry](../storage/design/DesignRegistry.h) 的 geometryEpoch 和 instancesEpoch 分别供几何和实例派生查询使用。前者由 Store 等写路径标记，后者供[实例空间索引](../storage/design/netlist/storage/DesignInstanceSpatialIndex.cpp)追踪变化。[PlaceSession](../adapters/place/PlaceSession.cpp) 实际订阅变更域。C、Python、Viewer 还有各自的事务、会话替换或暂存版本。不能假定任意原生写都会推进所有版本。首先约束对外的提交路径，再评估能删除哪些通知字段。

**只读代码按计算量和语义分工。** [PhysicalDesignService](../service/geometry/PhysicalDesignService.cpp) 里直接取 Instance、Term、BlockPin 的函数可让调用方直接借用 Store。放置后的 Pin、OBS、Via、多层解释和网端点解析涉及多个域，工具和 Replay 需要共用实现。先迁单表转发，再按实际共享计算收缩物理查询。实例邻域索引有 iMJ、C、Python 和 CXX 调用。Viewer 专用 Shape 树与屏幕命中继续留在 CXX。

## 5. 归档和接口边界

- 原生三域 Tech 13、Library 7 和 Design 23，见 [BinarySchema](../io/binary/BinarySchema.h)。v3 Netlist 1.2。实例端点 flags 进入源记录，删除旧几何池读档转换。过期布局请从源文件重建。
- [v3](../io/binary/v3/BinaryV3Archive.cpp) 完整加载只有一条实现，删除恢复方式枚举。[BinaryLoadMask](../io/binary/v3/BinaryV3Reader.cpp) 保留按需读块。克隆逐域走原生载荷，单独复制层次和分析包。
- [分析包](../io/binary/v3/PackChunks.cpp) 承载 DRC、时钟树和其他分析结果。源设计编辑不等于重新运行分析。包的存在和自身 epoch 也不能单独证明结果对应当前设计。保留分析来源，结果是否过期由生产者与消费入口判断。显示颜色、LOD、屏幕坐标及拾取键不进入三域源对象。
- 移除 GeometryPayloadTraits。仅特殊网三种独立记录需要 netShapeKind，v3 和 Python 共用。

## 6. 建议顺序和完成条件

下表为验收清单。第 1、2 项已在现行入口实现，第 3、4 项已完成源记录与协议清理，生成式 Via 和其余单表转发按独立证据处理。逐项状态见[实施表](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md#21-2026-12-12-全库精简实施)。

| 顺序 | 可独立交付的改动 | 完成证据 |
| --- | --- | --- |
| 1 | 以 Viewer 坐标编辑为例统一提交，顺带清理该路径的旧 Wire View | 后端不再为平移和放弃手写通知。一次有效批量更新只发布一次，无变化、越界、固定线和过期句柄不误改。iRT 写回行为不变 |
| 2 | 原生三文件直接恢复到 ChipSession。随后迁 C++ Database、Python 和 Studio | Python 不再交换 Registry 或列举索引重建项。CXX 不再用两个持有类区分设计。跨格式验证端点、Wire 顺序、Fill 追加、附件、诊断、移动借用和失败保留旧会话 |
| 3 | 合并 Port/Slot、收缩重复输入和单表查询、统一术语。按实际依赖处理空 Options 及多余的恢复参数 | LEF 同层重复条款、OBS 属性、DEF Slot 和现有 ABI 消费入口逐项核对。生成式 Via 的公式与实际轮廓等价性另验 |
| 4 | 逐个收回泄漏的存储布局与协议标签，合并重复的校验和索引更新 | 工具、SDK、v3 部分加载和完整加载、事务回滚、历史输入均有明确的支持范围。新增源字段时绑定不需要手工重建索引 |

实施期间按改动范围做定向检查。涉及产品入口的改动集中验证真实 GUI 操作和截图，性能按相同输入另测。当前没有依据估算删除行数、加速比例或 RSS 改善。

## 7. A1–A4 后的 common 层次审查

2026-12-12 两仓工作树的实施前基线。ECCDB 下五个名为 common 的目录有 35 个源文件，2,108 行，含注释和空行。四个位于 storage，合计 31 个文件。减少同名目录的收益取决于能否同时缩小依赖和明确维护者。下表保留当时的清单，实施结果见本节末尾。

| 现有目录 | 文件数 | 维护建议 |
| --- | ---: | --- |
| storage/common | 15 | 留作唯一的存储基础目录。保留 Point、Rect、Polygon、无层的 PlanarGeometry、EnttId、SymbolTable 和容量辅助。基础几何头保持独立，Boost 适配显式包含。需要工艺语义的 Via 切孔和阵列计算随 Via 定义管理 |
| storage/tech/common | 8 | TechEntity、ID 和规则关系由 tech 直接管理。LayerGeometry、层类型和方向随层定义，天线类型与模型按规则归类。保持轻量 ID 头，避免每次引用层号都加载完整规则 |
| storage/library/common | 3 | LibraryTypes 和库内共享的 Via 放置值放在 library 根。Port 和 OBS 仍共享库内校验实现，只有 Port 需要的循环放回 Port 写入方。对象声明不引入完整工艺 Via 模型 |
| storage/design/common | 5 | 设计 ID、朝向和坐标变换、变更来源属于 design。紧凑句柄和编码归 routing。Die 和 Core 的边界约束属设计范围，保留它们共用的实现。复用 Polygon 的面积和自交检查，不把两点矩形和正交约束推广到全部 Polygon |
| adapters/common | 4 | 继续留在适配器层。STA/PW 的常量、工具阶段互斥、Liberty 加载和 Pin 中心计算有实际共享方。若按职责拆分，优先跟随真实工具模块，禁止 storage 依赖上层工具 |

### 实施前的依赖问题（链接指向迁移后的文件）

1. [DesignTypes](../storage/design/DesignTypes.h) 通过 DesignRouteShapeId 别名带入 [ShapeHandle](../storage/design/routing/component/ShapeHandle.h)，[坐标变换](../storage/design/GeometryTransform.h) 又为朝向引用 DesignTypes。建议把别名归还布线句柄，通知和路由读写方显式引用。把朝向及其校验与独立 ID 分离。当前 39 个 design 头中含句柄定义自身在内有 34 个可以沿引用到达它。
2. [LibraryGeometry](../storage/library/LibraryGeometry.h) 仅需 TechViaMasterId、TechLayerId 和 Point 来声明放置与验证接口，实际含 [ViaMasterComponents](../storage/tech/via_master/model/ViaMasterComponents.h)，再带入生成规则和布线层组件。13 个 library 头中有 6 个可达完整 Via 定义。将 TechViaMasterId 同其他 Tech ID 放在轻量声明头，完整类型留给验证实现及实际读取者。同步检查 DesignFill 等同类引用。
3. [GeometryOwner](../storage/design/GeometryOwner.h) 兼有领域来源和形状类别。DatabaseContext 的 geometry_replacements 及 Studio 的 DesignGeometrySpatialIndex 确实消费来源。保留按需由业务 ID 形成的来源。形状分类按归档、路由和投影的直接消费核对，禁止为反查在每个 Point 或 Rect 增加 owner。
4. [storage 构建](../storage/CMakeLists.txt) 将 SymbolTable.cpp 和 PolygonRectDecomposer.cpp 都编入 eccdb_geometry，独立 [library 构建](../storage/library/CMakeLists.txt) 重复列出两者。在扫描范围内多边形分解的生产直接调用入口均为适配器，空间查询工具同时有实例索引和 Studio CXX 调用。先统一构建源清单与命名，再移动独立算法。安装规则按目录收集 storage 头，迁移须同步 CXX 编译和安装后的消费者。

统计按 storage 下 .h 文件的双引号 include 做静态传递闭包，含目标文件自身，不展开预处理条件、系统头及生成代码。直接使用点覆盖 ECCDB、src/interface、src/replay 和 Studio chip-view-backend/cpp，排除测试与基准。数字仅说明依赖范围，不能推导编译加速或运行期内存变化。

### 实施后的边界

同一套静态闭包扫描得到下表。计数含目标头本身，前后分母随 ID、朝向和放置值拆分而变化。

| 起点与目标 | 原来 | 现在 |
| --- | ---: | ---: |
| Design 头 → ShapeHandle | 34/39 | 6/41 |
| Library 头 → ViaMasterComponents | 6/13 | 0/14 |
| Design 头 → ViaMasterComponents | 18/39 | 1/41 |

唯一仍需完整工艺 Via 定义的 Design 头是 [ViaReference](../storage/design/routing/via/ViaReference.h)，其中的 EnTT 组件检查必须知道完整类型。普通放置、Fill 和层引用只需要 [TechIds](../storage/tech/TechIds.h)。[DesignIds](../storage/design/DesignIds.h) 和 [Orientation](../storage/design/Orientation.h) 不引入布线编码。领域间共享的形状类别和变更来源继续由 [GeometryOwner](../storage/design/GeometryOwner.h) 声明，投影 ID 与索引仍由调用方创建。

[编译检查](../tests/unit/design/StorageHeaderDependenciesTest.cpp) 将变换、Fill、Slot 和 Port 放在独立翻译单元内，限制它们对 ShapeHandle、Via 定义和生成规则的传递依赖，同时约束 Slot 与 Port 的层值类型。新增源字段时应先判断消费者只用 ID 还是读取了完整定义，后者优先在实现文件包含所需组件。

[构建入口](../storage/common/CMakeLists.txt) 统一到 eccdb_storage_base。矩形分解移到 [adapters/common](../adapters/common/PolygonRectDecomposer.cpp)，只由适配器和测试链接。Boost R-tree 和取消查询工具位于 [index](../index/SpatialRTree.h)。Studio 的 build.rs 跟踪 index 改动。安装后原生消费者和独立 Design 构建均已验证。
