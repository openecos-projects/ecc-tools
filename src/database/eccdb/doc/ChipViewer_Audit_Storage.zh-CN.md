# ChipViewer 原版数据、查询与存储功能审计

**维护约定。** 接手本域任务先读对应功能行并核对当前代码。每次实现、修复或验收后更新受影响行的现状、证据和缺口，同时同步[主计划](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md)与当日 daily。原版行为按注明的提交复核，出现误读时补上源码依据。

审计日期：2026-12-07。原版为 Studio `2f1a33fc75436b6ef737dcd5b418c92dc362d794` 的 `ecos/chip-viewer`；ECCDB 为 `refactor/eccdb-v2@4b600f87e`。当前实现另核对 Studio 工作树中的 `crates/chip-view-backend/{src/bridge.rs,cpp/chip_view_backend.*}`。原版使用 Git 对象和同提交归档读取，不能把工作树后来补入的能力记到原版。

本文件覆盖[源码索引](ChipViewer_Source_Inventory.zh-CN.md)中归入“数据与兼容”的 63 个 Rust 文件，包括 probe、测试、格式、reader、model 和 `chip-view-db`。画布策略见[画布审计](ChipViewer_Audit_Canvas.zh-CN.md)，报告来源及宏编辑见[分析与编辑审计](ChipViewer_Audit_Analysis_Edit.zh-CN.md)，历史帧与播放见[Replay 审计](ChipViewer_Audit_Replay.zh-CN.md)。本次是源码审计，没有新增产品运行耗时、RSS 或 GUI 验收结果。

## 1. 结论与职责边界

原版 `EccdbBackend` 是 Binary v3 快照到稳定 shape/owner 表的适配器。`ChipViewDb` 在其上保存空间、名称、连接、端点和视口查询索引。把文件读取改成 CXX，而继续履行原版完整切片合同，仍会要求展开整个设计。新合同应由 C++ session 持有 ECCDB，接受有界的查询或操作，返回带会话身份和 revision 的结果。

| 数据或算法 | ECCDB 核心 | C++ viewer backend | Rust / Studio |
|---|---|---|---|
| Tech/Library/Design、端子、Net/Wire、布线坐标、Via 定义和引用、原始 Rect/Polygon、DEF 属性 | 持有权威数据、ID、原始关系及必要名称/连接索引；原生保存和恢复 | 借用 DB，校验输入组合与来源 | 传输入描述，显示摘要 |
| Master Pin/OBS 和 Via 的放置展开、Wire 的金属边界、实例 bbox/halo、绘图类别 | 保留原始几何、放置与层规则 | 计算、查询、命中、缓存和失效；投影不成为设计事实 | 绘制批次，提供屏幕坐标与样式 |
| 层空间查询、形状到对象映射、端点定位、未布线引导线 | 提供原始对象访问；可保留工具共用的必要索引 | 拥有 viewer 所需空间索引、批次和关联算法 | 相机、输入事件、选中表现 |
| LOD、occupancy、large-shape 摘要、viewport/cache、预取、统计 | 不保存 viewer LOD/cache | 生成、限额、持久化 sidecar、校验后复用和 revision 失效 | GPU/软件渲染资源、字体测量、呈现统计 |
| DRC/STA/LVS/antenna/IR/RCX/clock-tree 报告及 display asset | 不把工具报告和展示结果变成 DB 核心表 | 可接收外部来源，解析、索引、绑定实体和历史阶段，返回覆盖/详情/定位 DTO | Studio 发现和授权来源，Rust 面板、图表、配色及交互 |
| 历史帧、checkpoint/delta、冻结分析与结果 | 提供设计读写/修改事实，不拥有播放器 | 历史数据、帧还原、关联缓存及查询会话 | 播放时间、字幕、控件、镜头和动画表现 |
| 编辑与保存 | 权威变更服务、约束、原始数据落盘 | 编辑事务、undo/redo、投影联动失效、操作结果和草稿 | Rust 手势/预览；Studio 工程锁、expected revision、发布和下游失效 |

原始 Rect/Polygon 可能就是设计事实，不能因为名称里有 geometry 就删除。需要移出的，是可以由原始数据重建、只服务 viewer 的放置展开、检索、缓存和显示产物。

当前 CXX session 已有原生读取、摘要、层/网格目录、视口 shape/ref/render、部分搜索/选择/连接及概览接口；ECCDB 的空间索引返回布线和 Via 候选与引用。CXX backend 构建精确布线、实例 Pin 的显示批次，并维护 Viewer LOD。C／Python 的兼容接口及 iMJ 仍使用 ECCDB 几何服务，阶段缩略图已走 CXX 会话，历史归档只加载权威数据。

## 2. 三种旧/现有存储的实际区别

| 系列 | 当前版本及布局 | 原版消费者 | 迁移决定与缺口 |
|---|---|---|---|
| Legacy ECGEOM | `GEOMETRY_SCHEMA_VERSION=1`；manifest 加 meta/shapes/owners/payload/names/name_index/sidmap/view，delta 可缺省；目录可再带 TSV/display/clock 文件 | `GeometrySnapshot`、`LegacyEcgeomBackend` | 供原版基准与转换 fixture；新 backend 不要求继续以全量 shape 文件通信。原来的缺省值、来源发现及可恢复错误要逐项保留 |
| Viewer Binary v3 snapshot | `BinaryV3FileHeader.format_major=3`，chunk schema major=1；可 None/Zlib/Zstd；既有原始 archive 又有 `RenderLayerShapesPod`/`OverviewTilesPod` 和可选分析 pack | `EccdbFile`、`EccdbBackend` | 原生另存沿 v3 版本序列，使用 `kNativeDesignOnly` 标记省略两块旧投影；旧产品对照使用带投影的归档。原生三域使用独立版本序列。 |
| ECCDB native binary | magic `IEDAEDB\0`，外层 `format_version=2`，32 字节 header；Tech/Library/Design schema 为 12/6/19，Design 可读取旧 15/16/17/18，其中 15/16 迁移 compact wire | `Database::open(BinaryInput)`、CXX `open_binary` | 普通新版产品以三份独立文件为权威输入。Design 恢复时按独立 Wire 并行执行既有校验，保留编解码、索引和错误语义。完整 test10 三域中的 Design 重写逐字节一致。若改 native 容器或任一域 schema，应独立递增相应序列 |

原版 `ChipViewDb::is_eccdb` 对 `.edb` 扩展名直接选择 v3 reader；其余路径探测 v3 magic。原生三域文件不能仅因也叫 `.edb` 就沿此入口打开。新的产品输入合同必须显式区分系列，并报出实际格式/版本与缺失来源。

### 2.1 Legacy 的已有校验和懒加载语义

`chipgeom-reader::read_manifest` 读取有限大小的 key/value manifest，拒绝重复 key。相对路径逐项校验，canonical 目标必须留在快照目录内。主几何文件验证 magic、schema、kind、record size、count 和 payload size，再核对 manifest/meta 计数及 sidmap 数量。TSV 目录并行解析，但按固定顺序返回结果和错误。

Clock-tree 扩展懒加载并缓存结果，缺失或损坏的扩展与主布局错误分开。五个 clock 文件必须来自同一 epoch，记录范围、字符串、节点/边/时序引用受校验。`DisplayAsset` 打开时只读元数据和索引边界；cell/MessagePack record 按索引读取，有 metadata/record 限额、有限数值和范围检查。backend analysis provider 应保留这些语义，而不是启动时把全部扩展反序列化。

### 2.2 v3 的已有校验与实际开销

`EccdbFile::open` mmap 文件，先校验 header/TOC，拒绝错误 major、重叠或乱序 chunk、重复 type、未知必需 type、错误 stride/对齐/范围。未知可选 chunk 可以跳过；opaque archive 不暴露为 Rust POD。压缩 chunk 首次访问解压到对齐 heap 并缓存。ECCDB 仓内及 Studio 内的 Rust reader 均忽略旧 header/chunk CRC 和整包摘要字段。并行 STA 的 Python 预检也接受预留字段为零的原生 v3 包。依赖文件配对继续使用既有 Tech/Library dependency IDs。

`RenderView` 的目录设置为 O(layers)，按需构造每层 R-tree；预览是候选抽样，exact prefix 和取消是另一种合同。`EccdbBackend::open` 又投影目录、连接、Net/Bus/Group、Overview 和 DRC 元数据；shapes/owners、instance/endpoint 索引随后按消费触发。当前工作树已延迟旧连接展开，但原版 `Catalog::read` 是立即展开端点。二者必须用不同构建身份记录。

### 2.3 原生二进制已经没有持久化 LOD，但职责尚未完全瘦身

`BinaryPayload.cpp` 保存显式列出的 Tech/Library/Design ECS 组件和原始 geometry registry；Design 的 wire 保存 compact 缓冲和稀疏 DEF 属性。`DesignGeometryOverview` 和 `GeometryBounds` 不在 native schema。加载会重建名称、wildcard、wire 关系并验证恢复数据，所以“无 LOD”不等于“读取只做磁盘拷贝”。

`DesignStore` 直接持有 `DesignGeometrySpatialIndex` 和 `DesignInstanceSpatialIndex`。旧 `DesignGeometryOverview` 已删除，阶段和普通 Viewer 的 LOD 由 CXX 会话维护。原生三域也不保存 `ChipSession` 的 DRC/clock/opaque analysis packs 或独立 hierarchy。不能直接删掉旧快照后假定这些原版功能仍有输入。

C SDK 概览和缩略图、Python 的概览查询及种子入口一并退役。原生 ChipViewer 的 `Session::query_overview_filtered` 使用 CXX 会话缓存，阶段快照也从 CXX 获取 PNG。旧 SDK 展示几何批量查询已退役。

### ECCDB 精简的第一批边界

| 项目 | 当前源码状态 | 实施方向 |
| --- | --- | --- |
| Viewer LOD、投影与绘制批次 | ChipViewer 的粗 Overview、磁盘缓存和视口候选已由 C++ 会话持有。GPU 顶点、索引及纹理 buffer 在 Rust 渲染器管理 | 保持由现有会话按设计版本计算和失效。缓存文件独立重建 |
| ECCDB 的历史 Overview | 运行时缓存、种子及输出 API 已移除。 | CXX backend 持有 Viewer LOD。 |
| v3 Render／Overview | C++／C SDK／Python 的三域或 v3 均只保存权威数据和报告。不再提供旧首帧归档读取；历史归档只消费权威块 | 用同源数据验证权威读写和 CXX 视口结果。延续格式版本 |
| ECS Bounds | Net 和 Wire 的空 `GeometryBounds` 已从新建与读档去掉；生命周期恢复和 spatial query 仍可用 | 逐一确认实例／端子和 Tech／Library 的缓存合同，按实际几何读者精简。可由外部显式附加的 Bounds 仍随 Wire 销毁清理 |
| `viewer/` 门面 | 已移除独立目标、SDK 导出及 Studio 打包的旧库路径。模型转换与三份 Pybind 私有头进入 `py_eccdb` | 旧 `ecc-gui-demo` Rust bridge 使用退役的目录及目标，当前产品入口为 ChipViewer CXX |
| 通用与显示几何 | Viewer 的 `geometry_projection` 和 `pin_projection` 按需返回临时批次。部分 Via 和坐标变换在多处展开 | 原始 wire、Via 定义和放置、Pin／OBS、Fill／约束只跟随权威设计存储。按输出语义比对重复算法，优先共用八向变换、Via 数组与逐层实际几何，显示分类、拾取优先级和 LOD 留给 Viewer。保留工具需要的通用空间查询 |

首批验证现有缩略图与概览、旧 v3 权威读取和新 v3 权威往返。通用几何复用另以 iMJ、Via 跨层和实例八向变换验证；以 routed test10 量测归档大小、打开耗时和 RSS。

### 原始 refactor v1 到当前 v2 的几何差异

本地原始 `refactor_eccdb_v1` 为 `516070aed`，本地记录的 `origin/refactor_eccdb_v1` 为后期集成点 `172682a51`。两者分别对照当前 `refactor/eccdb-v2` 的 `4b600f87e` 加工作树。后期 v1 已有 GeometryRegistry、每条 route 图元的 EnTT 实体及旧 Overview。当前 v2 的普通 Wire 已经改用各自的紧凑向量，保留路由 slot 句柄和编辑能力。

| 位置 | 原始 v1 与当前 v2 对照 | 精简候选 |
| --- | --- | --- |
| 权威几何 | 原始 v1 的 Tech 和 Library 各用相同实现的 `GeometryPool`，Design 的 Region、Blockage、Fill 和固定 Via 则在 owner 中维护独立容器。原始 v1 的 Tech generated Via 同时保存生成公式、已有展开图形和 bbox，当前 v2 继续保留公式与展开图形 | 先区分显式 Via 几何和可重建的 generated Via 展开。若输入合同保证与公式一致，按定义缓存一次，并核对 DRC、布线、导出和非规则 cut pattern。Region／Fill 等的实际几何保留；逐类确认独立 Shape ID 是否有生产消费者 |
| Wire 和 Path | 原始 v1 Wire 引用全 Design 的按 Path 池，连续共享点只记一次。更新追加新范围，删除移走 Wire，原生 writer 仍写全池。当前 v2 Wire 自带 segments/vias/patches/points 和 order，普通相邻线段分别写两端点，Path 来源由标志和少量覆盖值恢复 | 保持当前编辑、顺序、mask、扩展和旧档恢复合同。单独评估 Path 范围或共享点能否解决长路径的端点重复，以及 Path 级稀疏属性能否只记一次。用短 Path 追加、长 Path 扫描、编辑和 DEF 往返作对照 |
| 物理展开 | 当前 `GeometryPayloadService.cpp` 与 Viewer 的 `geometry_projection.cpp` 在去空行、首尾空格及类限定名后，784／786 行中有 776 行按顺序相同，连续块至少 10 行的匹配合计 772 行。八向点变换还有 `PhysicalDesignService` 的一份实现 | 抽出统一的物理几何枚举或批量内核。C、Python、iMJ 和 Viewer 共用公式及边界条件。Viewer 继续拥有视口、显示分类、LOD、命中和缓存策略 |
| 空间目录 | 当前层记录带 bbox、ID、layer、kind、net、wire、owner，另有句柄位置 hash，Via 有联合框及分层记录。R-tree 在使用的层按需建立 | 留一套通用候选。先测 route 记录能否从 wire / slot 推出 owner/net、普通记录能否省掉通用位置 hash，layer 是否可由所属分桶推导。Via 保留精确分层语义，避免整条记录复制。用查询命中、编辑失效和 mmap 大设计测量 |
| 归档 | 原始 v1 原生 writer 写权威 ECS、pool 和 route。v2 兼容 v3 增加显示投影和若干 POD 读视图。无 Render／Overview 的 v3 仍带 `DesignGeometryPod` 的 bbox/点表和原始 registry archive，原生恢复使用后者 | 先移出只供显示的 Render 与 Overview。再根据读取者按需保留 POD view，先量字段占用再决定，延续旧格式读档 |

已存同源 routed test10 无压缩 v3 的 TOC 显示，旧 `none.edb` 为 6,121,954,064 B，`Render` 为 3,575,069,192 B，`Overview` 为 660,496 B。无两块的 `canonical.edb` 为 2,546,224,296 B，缩小 58.4%。该文件的 compact routing chunk 仍为 1,730,845,385 B。Geometry POD 的 3,222 条记录及点只有 180,448 B，和同 chunk 的约 67.9 MB 原始 archive 相比优先级低。既有 Release Probe 的重查询采样报告空间记录容量 8,455,127,112 B、映射条目 2,185,796,088 B，R-tree value 为零。上述字段采用各自口径，容量及映射条目统计只用于定位，不直接换算成 RSS。

### Viewer 门面、几何服务和 ECS 附件

| 文件或子系统 | 当前职责和调用方 | 清理边界 |
| --- | --- | --- |
| `viewer/` | `eccdb_viewer` 独立共享库只编译 `DesignModelAdapter.cpp` 和提供空链接符号的 `ViewerLibrary.cpp`。Python `db.model()`、普通库的技术层枚举以及 `ecc-gui-demo` 使用模型与几何绑定。SDK 导出 `EccDB::viewer`，并安装模型头文件。ChipViewer 正常构建链接 `libeccdb_core` | 将 pybind 表及 NumPy 批次包装移到 `py_eccdb`。把技术层遍历接到通用 Tech 查询，保留查询结果顺序和 ID。将模型门面归到可选兼容目标，随后盘点已导出 C++ 头和符号的下游使用范围 |
| `service/geometry` | Query 混合通用空间查询与旧 Overview、拾取。Payload 服务 iMJ 和 C SDK。Occurrence 通过 Python 公开实例/模板 Pin 几何。Edit 同时含原生几何修改和交互撤销日志 | 通用候选、物理展开和权威修改保留。旧 LOD、旧拾取接口和编辑 journal 随兼容会话移动，保留 C／Python 入口。ChipViewer 继续用自身的 CXX 命中与编辑会话 |
| `storage/geometry` 中的 Design 门面 | `DesignGeometryStorage` 提供 Design 原始非 Wire 几何访问和 owner 关系解析。空间索引由 `DesignStore` 持有，旧 Overview 已移除 |通用空间索引保留，按真实查询压缩记录。逐类核对所有者的子形状顺序及独立 ID 的消费者，再决定 Region、Fill、固定 Via 等能否按 owner 聚合 |
| `storage/geometry` 与 `GeometryBounds` | `GeometryRegistry` 的 EnTT 组件保存原始形状及 owner；`GeometryBounds` 是另一份运行时 bbox 组件。创建和读档时给 Instance、Net、Wire、BlockTerm、BlockPin 等挂空 Bounds，Tech／Library 也有读档初始化。当前仓内生产源码未找到将该组件标为有效的 `set(..., BoundsSpace...)` 调用；const 查询在无有效缓存时直接计算 | 优先验证并去掉批量挂空 Bounds以及“只为置脏而创建”的路径。确认已导出头文件的调用方后决定组件是否整体退役。已有空间记录和实际原始几何继续供工具共享 |
| 临时 view／buffer | `GeometryPayloadBatch` 是请求生命周期内的向量，旧 v3 Render/Overview 曾是兼容写出块，GPU buffer 归 Rust。当前 `DesignWire` 挂在 EnTT 上并拥有紧凑向量，里面保存的是原始 Segment、Via、Patch、Point 和 Path 顺序 | 按请求创建有界几何批次。Wire 的紧凑向量按权威格式验证，和显示 buffer 分开评估 |

已删除 `DesignShapeSet`、`DesignLayerGeometry`、两组旧校验及从未调用的差分测试 helper。DIEAREA／COREAREA 和几何编辑所用的正交边界校验迁到 `storage/geometry/DesignGeometryValidation.*`。

### 两个几何目录的收敛

- `storage/geometry` 提供共用的 `GeometryRegistry`、基础 payload 和 Tech／Library 共用的 `DomainGeometryStorage`。Tech、Library、Design 各持有自己的 registry，保持对象 ID、所有权和原始记录边界。
- `storage/geometry/DesignGeometryStorage` 是 Design 查询门面。它通过 `DesignRoutingStorage` 访问 DesignRegistry 的同一份非 Wire 几何，同时按需解码 Wire 槽位。空间索引使用这些来源生成候选范围。
- 点集包围盒现由 `pointBounds` 提供，DEF 八向变换现由 `orientCoordinates` 提供。两个目录、Routing bounds、PhysicalDesignService、GeometryPayloadService 和 Studio CXX 投影复用相应实现。调用方保留整型范围及平移检查顺序。后续对照 Tech／Design Via 的显式几何、生成式 cut 阵列以及压缩查询范围，收敛分层枚举。

**目录收敛。** `storage/geometry` 是几何存储、Design 几何门面与空间查询实现的唯一目录。原 `storage/design/geometry` 中的 11 个文件迁入此处，调用方统一包含 `geometry/...`。四个 Design 实现仍属于 `eccdb_design_objects`，沿用该目标的实体宽度和依赖。旧 Overview 在完成阶段缩略图迁移后已从该目录删除。

### 几何冗余的处置方案

以 Tech／Library／Design 的创建和恢复为权威输入，沿路径追到工具、绑定、归档和 Studio。每项按下表处理。

| 范围 | 权威数据和现有消费者 | 处置 |
|---|---|---|
| 通用原语与各域存储 | Tech Via 定义、Library PIN/OBS、Design 的 Pin、约束、Fill 等分别有 owner。Wire 自有紧凑记录，Design 几何门面借用原始值 | 共用 registry 实现和几何函数，保留分域数据、DEF 顺序、显式 Patch／Via。几何实现集中在 `storage/geometry`；计算出的结果按调用生命周期持有 |
| `design/common` 的旧几何容器 | 仅剩未调用的差分 helper 和 NDR 多余 include。正交边界检查由生产代码消费 | 已删旧类型、旧校验与无效 helper，保留并移动正交校验。实体 ID 类型继续位于 `design/common` |
| ECS Bounds | 有效值只由测试写入，生产的几何计算可从源记录得出 | 已删除组件和创建、读档、移动时的相关操作。原始边界、Halo 和放置数据按其业务类型保存 |
| 通用空间索引与 Viewer 索引 | Design 索引服务 iMJ、SDK、天线及 CXX 候选查询 | 空间记录由 72 B 减为 48 B。去掉重复 Wire ID，压紧 layer、owner 和 kind。保留按层查询及编辑反查。 |
| Viewer 旧 Overview | Studio 调用无窗口 Viewer 生成 PNG | 已删除旧运行时 Overview、TilePod、种子及各语言绑定。历史归档格式描述用于独立对照读者。 |
| 精确 Via 与包围盒 | 物理服务提供逐层精确几何，Routing bounds 提供阵列范围 | 生成式 Design Via 共享一个局部矩形枚举。逐 cut 和包围盒共用尺寸和偏移，借用 Design 的重复公式已移除。 |
| Python／C API 与 CXX 投影 | iMJ／C SDK 消费物理 payload，Viewer 使用自己的 DTO 和拾取。Python 模型已有绑定内实现 | DTO 转换留各自入口，复用物理函数。只移除 Viewer 专属的旧 ABI 与代码。用真实调用核对 DEF/GDS、工具编辑与 Viewer 点选 |

实施顺序为先清掉已确认无调用的定义，再迁缩略图和核心中的显示缓存，然后合并 Via 运算和按证据缩减索引。每批用当前输入和对应工具做定向回归，整批结束执行同源 test10、Studio 发布和真实 GUI 回放。

### 统一物理几何接口

ECCDB 的 `viewer/` 独立目标已退役。Python 模型和 NumPy 接口由 binding 适配通用服务。SDK 的模型头与链接目标同时移除。

在 ECCDB 收敛为一套物理几何展开和查询合同。沿现有 `PhysicalDesignService::forEach*Geometry` 扩展到带源对象身份的按需遍历。当前 iDRC、iRCX、iMJ 等已使用这套访问，ChipViewer 和 C／Python 将同一结果组装成各自的缓冲。先集中八向变换、Via 展开、逐层几何与 bounds，避免另建一套与 `GeometryPayloadService` 等价的实现。底层继续由 Tech 保存规则和 Via 定义，Library 保存 Master 本地 Pin／OBS，Design 保存实例、路由和权威设计几何。可共享矩形／多边形存储实现，并分域持有各自数据；当前 Wire 仍用原有紧凑缓冲。

以实例 Pin 为验收例。Library 只存 Master 的局部图形，Design 实例保存 master、位置和朝向。通用接口按需通过同一变换输出 Design 坐标，并附层和源身份。DRC 消费物理图形，Viewer 执行视口裁剪、命中和绘制。关键验收为同一 Pin 在八种朝向下的矩形／多边形一致、Via 的逐层与阵列几何一致、DEF 与旧归档往返保持源定义。

布线沿同一原则处理。ECCDB 持有紧凑源记录，包括线段、Via 放置、显式 Patch、Path 顺序和稀疏 DEF 属性。按需从这些记录产生实际金属、Via 逐层图形或包围盒，始终复用同一物理展开规则。Viewer 图形 ID、跨层投影身份及命中映射由 CXX 会话维护。核心的编辑和工具查询通过类型化源位置访问，例如带代次的 WireId 加局部槽位。当前统一 `ShapeHandle` 同时承担这种源定位和兼容图形身份，iDRC、iLVS、天线和 GDS 导出都消费它。迁移时先建立源定位合同并适配调用方，再解除 Viewer 为主的位打包约束；新档不另保存显示 ID。


**按 Path 存点的候选布局（待原型）**。每条 Wire 持有 Path 目录、连续点表和有序附加项。每个目录项给出起始层、点范围和附加项范围。附加项含 Path 内点号、Via／Rect 标签和对应载荷下标。同一 Path 内按点号递增分组，同点保留输入顺序。到达一点后依次处理该点附加项，随后在当前层走向下一点。每条 Path 重置起始层。普通双点 Path 的附加项范围为空。当前 DEF 导入的 `appendParsedPathShapes` 已按元素顺序维护锚点、当前层和逐元素 mask，原型需保留这些语义以及孤点、端点延伸、VIRTUAL 和 Via 的方向／阵列／分层 mask。Patch 现有权威值是绝对矩形，锚点服务 DEF 输出，单改锚点应保留矩形；移动整块由明确的编辑操作决定。局部下标绑定 Wire 版本；替换 Path 后一起发布各范围和新版本。需验证旧档读取、DEF 往返、同点交错 Via／RECT 和源引用失效，尚无候选性能数据。

`writeBinaryFile` 直接截断目标，失败时删除该目标；`Database::writeBinary` 依次写三个文件。目前没有一次发布三份匹配 revision 的产品事务。产品保存应先写新的 epoch 文件，校验后原子发布清单；失败保留上一份有效设计。现有原生 header 没有 v3 的依赖 hash/CRC 合同，三域身份、混用和损坏检测需要按产品合同另行实现/验证。

C 和 Python 事务的内存回滚克隆使用 v3 原生设计恢复路径，保留报告 pack 和权威设计身份。Render、Overview 及其瓦片配置从事务路径移除。

### 几何服务与 Net/Wire 的调用审计（2026-12-10）

| 现有实现 | 当前调用与后续处置 |
|---|---|
| `PhysicalDesignService`、`RouteViaArray` | iDRC、iLVS、iRCX、iEMIR、iRT、iMJ 天线检查和修复、iSTA、布局和 GDS/LEF 导出消费物理遍历、Pin/OBS 坐标变换或 Via 展开。Studio CXX Pin 投影也调用物理回调。保留 ECCDB 通用物理计算。 |
| `GeometryQueryService` | Studio CXX 正式路径用 `queryRefs`、`queryLayerSample`、`queryInstancesPrefix` 和 `designBounds`。保留通用空间候选和源句柄查询，按方法清理旧绑定相关的精确点选、框选和批次接口。 |
| `GeometryPayloadService` 与 `GeometryOccurrenceService` | 已从 ECCDB、C ABI 与语言包装退役。Viewer 保留自己的投影，由核心提供物理枚举和源数据。旧 ecc-gui-demo 的 Python 实时几何入口随此退役。 |
| `GeometryHitTestService` | ECCDB 侧由 `GeometryQueryService::hitTest/intersectShapes` 接到 C ABI `eccdb_hit_test_point`、C++／Rust 包装、Python `hit_test/intersect_shapes`。Studio CXX 有独立实现，两份源码除 include 与命名空间标记外相同。若退役这些 SDK 拾取入口，可一并删除 ECCDB 的重复实现。空间候选查询仍有正式消费者。 |
| `GeometryOccurrenceService` | 当前两仓的产品源码中只找到 Python `db.occurrences()` 暴露。独立 `ecc-gui-demo` 仍有探针和试验程序引用同类接口。Studio 只剩 `build.rs` 的旧头文件变更监听，Pin 投影已走 `PhysicalDesignService`。若此次范围允许退役 demo 风格的 Python 接口，可一起删除服务、绑定和监听。 |
| `GeometryEditService` / `GeometryMutation` | `DefCutEccdb` 与 `DefFlattenEccdb` 用永久删除，MetalFill 用 Fill 创建与失败回滚。Python 另暴露可逆 `remove/restore` journal。将工具所需 CRUD、索引增量更新和事件落到类型化核心修改接口。可逆日志按 Python 接口去留单独处理，Viewer 的编辑历史继续在 CXX 会话。 |

C、C++、Rust 的上述查询／批量接口共用同一个 C ABI。两仓内调用审计找到包装与测试，未找到 Studio 正式 Viewer/Probe 使用这些 SDK 投影调用。独立 Python demo 有源码引用。当前证据无法判定已发布 SDK 的外部消费者。

空间查询按源几何粒度建立派生候选目录。每个 R-tree 值保存包围盒和目录下标，目录记录保存 `ShapeHandle`、层、类型、owner 和 Net。Wire 在建索引时按紧凑路由槽位计算范围。一个 Via 的整组包围盒和各物理层包围盒都引用同一个源句柄。实例查询使用独立的 `DesignInstanceId` R-tree，die/core 范围直接查声明，冷抽样可直接访问分层记录。是否继续由 ECCDB 持有几何索引应按 MetalFill 等替换后的调用方决定；若只剩 Viewer 使用，同一份派生索引可迁到 CXX，保留对源记录的引用与失效机制。

#### Viewer 几何索引迁移边界

- 当前 `storage/geometry` 约 3,000 行。纯 Shape 候选索引约 800 行，含分层目录、R-tree、Via 反查、抽样及编辑失效。盘点中确认 `queryRecords` 和 `forEachLayerRecord` 无调用，已删除。CXX 平移的窗口缓存仍用 `visitRecords`。
- 目标由 CXX 会话持有整套 Viewer Shape 索引及窗口缓存，沿现有分层记录、按需建树及冷抽样移交。`DesignStore` 只提供原始数据、源句柄、包围盒、放置变换和变更通知。迁移时保持跨层 Via 的同源去重、可取消的候选预算、冷抽样不建树、以及编辑后失效。一次接线移交 Viewer 现用索引，避免同一会话常驻两份全量几何索引。
- MetalFill 已改用物理遍历直接构建每层障碍物 R-tree。CXX 会话持有并编译 Shape 索引。SDK 逐层接口、批次、occurrence 和旧 Python 编辑入口已删。DesignStore 删除索引对象，ECCDB 修改仅维护权威几何、代次与原有通知。天线修复继续使用独立的实例碰撞查询。跨仓定向构建可用 Studio 源码跑原形状索引测试，ECCDB 单仓构建仍运行核心用例。

- `DesignNetlistStorage` 保存 Net ID、普通／特殊网标记、NDR 引用和端子连接。普通和特殊网共用 `DesignNet`。Wire 数据只在 `DesignRoutingStorage`，每个 `DesignWire::net` 保存归属。`_wires_by_net` 是反查索引。独立 SPECIALNET RECT／POLYGON／VIA 由同一个 Net 的 `DesignNetGeometry` 记录顺序并引用 `GeometryRegistry`，Wire 内的 Patch／Via 属于路径记录。DEF 分别读写这两种构造。
- 两项缺陷已用现有 Release 核心复现。其一，Wire 创建按追加顺序登记，读档以 EnTT 组件迭代顺序重建，导致同网两个 Wire 在三域／v3 读取后都从 `ROUTED, FIXED` 变成 `FIXED, ROUTED`，并改变 DEF 导出顺序。其二，公开可写的 `wire(id)` 可绕过索引变更。直接改 Wire 的 Net 字段后，A 仍列该 Wire，B 为空且可被删除，Wire 悬挂。常规生产入口扫描未发现直接改已存在 Wire 的 owner。
- 先让已入库 Wire 的公开访问只读，内部修改走 RoutingStorage／RoutingService，确立 Net 内 Wire 顺序并检查创建、删除、三域和 v3 往返。当前正式跨域 Net 删除已经由 `ConnectivityService::deleteNet` 协调，底层直接删除还有 Wire 存在性防护。保留防护，缩窄 Netlist 获取该信息的接口。几何门面可从 `DesignRegistry` 直接取非 Wire registry、锁和 epoch，RoutingStorage 负责 Wire 解码及路由校验。沿现有模块调整依赖，保留紧凑 Wire 布局。

#### storage/geometry 逐文件归属复核

当前两个工作树中，此目录共 21 个文件、3,022 行。按现有代码与建议拆分如下，均为设计结论。

| 文件（含所列同名头和实现） | 处置依据 |
|---|---|
| `DesignGeometrySpatialIndex.{h,cpp}` | 800 行。分层候选、冷抽样、可取消前缀、按源 ID 去重、内存统计适合 Viewer 会话。原有按层 Via 范围与所有层联合范围对应不同查询语义。保留用于加速编辑的源记录反查；`removed_slots` 目前仅计数及诊断，restore 实际读编辑日志，迁移时可省此集合并单独验证撤销。 |
| `DesignInstanceSpatialIndex.{h,cpp}`、`SpatialRTree.h`、`SpatialQuery.h` | 实例索引被天线修复用于摆放冲突检测。树模板别名及按预算返回、取消等基础类型也供实例查询使用。Viewer 独有的可见性和采样规则与这些通用设施分开。 |
| `DesignGeometryStorage.{h,cpp}`、`DesignGeometryValidation.{h,cpp}` | 保留读档 owner 归属和 payload 唯一性验证、物理 bounds、设计编辑及删除后的 owner 清理。逐接口审查统一 Shape 浏览门面。删除 Region 最后一个矩形等操作有设计约束，不能折叠成删除渲染记录。 |
| `GeometryEntity.h`、`ShapeHandle.h`、`GeometryRegistry.h`、`DesignGeometryComponents.h` | 保存非 Wire 权威几何、owner 和类型，紧凑 Wire 使用带代次与槽位的源引用。保留源对象语义；Viewer 显示 ID 在 backend 管理。`GeometryRegistry::replace` 会为失效调用可写 `ensureBounds`，可单独收敛为只使已存在的缓存失效。 |
| `DomainGeometryComponents.h`、`DomainGeometryStorage.h`、`GeometryInput.h` | Tech 与 Library 的原始矩形、多边形、owner 和输入形式，支持导入及物理遍历。 |
| `GeometryTransform.h`、`GeneratedViaGeometry.h`、`PolygonRectDecomposer.{h,cpp}` | 朝向、生成式 Via 金属及 cut 几何、多边形分解是工具实际依赖。iRT、iDRC、iRCX 和 DefCut 有分解调用。公共计算保留在 ECCDB。 |

**另查 v3 写出。** `io/binary/v3/DesignChunks.cpp::encodeGeometry` 为 registry 中的非紧凑 Wire 几何生成每行 56 B 的 POD、计算 bbox 并复制适用的点列，同时保存原始 archive。C++ 原生恢复在 `BinaryV3Archive.cpp::restoreDesign` 取同一块的 archive；Studio 独立 Rust reader 暴露 records / points。先核对独立 reader 的实际消费者，再决定权威 writer 能否省行表并沿版本序列升级。Viewer R-tree 本身没有被此函数写入。建议单测实际块大小和保存耗时，以评估这项独立精简。

## 3. 数据与查询功能逐项矩阵

状态“部分”表示存在某些 CXX 入口或测试，不能据此宣称对应产品功能全部迁移。“待接入”是 bridge 目前没有等价能力或仍需要旧表的消费者。

| ID | 原版功能与源码定位 | backend 需要的数据/算法 | Rust/DB 留下的职责 | 当前覆盖及验收缺口 |
|---|---|---|---|---|
| ST-01 | `ChipViewDb::open/open_auto`、`LegacyEcgeomBackend::open`、`EccdbBackend::open` | 输入识别、session 生命周期、加载进度、错误和 reload 原子替换 | Rust 加载提示；DB 读写核心 | 部分。普通 `--eccdb`、三域和 LEF/DEF 直接创建原生会话。带权威设计的 `--manifest` 随附 Bus、DRC、display 和 Clock。旧 v3 原生读取跳过 Render／Overview，独立另存为原生设计包可重开。ECC CLI、Studio 普通阶段和 DEF View 都发现权威设计，非标准名称跳过 Tech 与 Library 候选。普通查看和宏编辑在仅投影时早期报错，宏编辑可从只声明 companion 的阶段发现三域设计。定向服务用例覆盖阶段三种 DRC 来源、早期拒绝、三域启动与宏发布。已有 Release test10、三域重载、Pin 搜索和零旧 DB trace 证据。Studio 允许只有旁置 display 报告的 DRC 设计打开。三域／v3 直接打开和 companion 路径共用旁置 catalog 监视，打开时尚未生成的文件也登记。只有旁置 catalog 变化时重启分析 worker 并保留 CXX 会话。设计文件或 companion 变化走完整会话重载。正式入口与延迟消费者全链 trace、仅投影提示实际窗口和 DRC 缺失／补发待集中验收。 |
| ST-02 | `source_path/watch_paths/display_paths` | 三域+manifest+analysis 来源身份与监测目录；变化后取消旧查询 | Studio 发现来源；Rust 调度 watcher | 部分。正式窗口 Xvfb 已操作三域工具栏重载，移除 library.edb 后保留原图，恢复文件后 watcher 自动刷新。真实 v3、裸三域和 companion 的报告晚发布、损坏和移除已在普通应用状态入口定向验证。真实窗口的报告换版和跨版本切换待验收 |
| ST-03 | `design_metadata/viewport_stats/read_die_bounds` | DBU、die/core、设计身份与投影统计 | DB 原始单位/范围；Rust 相机/标尺 | CXX summary／diagnostics 已接正式窗口和 Probe。DEF 原始声明随三域 Design 19 和 v3 Global 1.1 保留。旧归档可从显式 companion 取版本，旧 v3 Global 1.0 的固定值不作为来源。新增 DEF 5.7 三域重开和 v3 往返断言；集中验收待执行 |
| ST-04 | `layer_catalog/layer_summaries` | 物理层 ID/order、几何计数、规则摘要 | TechStore 保存规则；Rust 层面板/可见性 | 部分：layer_catalog 已有；旧 min_area/min_step/enclosure 等字段需逐项决定和对照，零形状层也不能丢 |
| ST-05 | Site/Master/Via/Net/Bus/Group 目录及 `*_by_name` | 有界目录/详情、成员解析及对象定位 | DB 保存定义；Rust 列表与详情 | 部分。CXX BackendSession 提供 Site、Master、技术 Via 与设计 Via 目录，Probe JSON 已接通。三域及 companion manifest 回归验证 Site 类型/对称性、Master class/site/term count 和 V12 三层顺序/default。Probe 输出生成 Via 的公式标量，实际生成 Via 及排序的旧新结果仍待对照。Group、Net、Bus 见各自功能项 |
| ST-06 | `shape_records/find_shape/shape_detail/shape_geometry` | 句柄解析、原始对象关联、按需 payload 和详情；session/revision 约束 | DB ID 与原始几何；Rust 短期 DTO | 部分：entity_detail/render/ref 已有。2026-12-09 Release GUI 由原生三域 `--eccdb design.edb` 输入 Shape ID `1`，CXX 返回 Region kind/category/bounds 并更新 Selection 面板、相机和高亮。隐藏全部 drawing categories 后复查返回 `shape 1 not found` 且 CXX selection 为空。两次旧 DB trace 为零。正式 Selection 和 Probe 已读取布线状态及存在的 DEF 路径属性。其他 owner 类型、路由/实例/Via 详情、单层隐藏和无效/过期 ID 等价语义继续验收；新接口无全设计切片义务 |
| ST-07 | `query_layer(s)_intersect`、`LayerShapeIndex` | layer/category/viewport broad phase、稳定排序与精确相交合同 | DB 可提供通用必要索引；Rust 请求视口 | 部分：query_refs/render/marquee 已有。Probe 的 query_refs 由空间索引复用 Via 物理层目录，保持源句柄、整形 bounds 和宽相候选数，按层引用不再触发旧 payload；大网候选预算、取消和返回上限尚不是统一 bridge 合同 |
| ST-08 | `try_query_layer_intersect_prefix_with_cancel` | exact prefix 与候选/结果双预算；超预算/取消不可伪装为完整结果 | Rust generation 取消与重试策略 | 部分。普通原生画布的精细查询加入 ECCDB 候选上限、CXX 顶点预算和跨语言取消。Rust 按视口、可见性与 revision 校验发布，取消或超预算时保留概览。普通窗口的大设计路径已从 CXX 按请求层顺序消费精细前缀，候选和顶点预算跨层累计，取消或超预算不会发布完成帧。已验证 Via 同一 ID 在三个物理层各输出本层部件。CXX 按层内绘制顺序分块返回，Rust 每帧合并最多八块。定向覆盖同层重叠布线及 Via，块拼接后的图元和顶点顺序与整层查询一致。ECCDB 仍需先完成本层 payload，索引首次构建中的取消仍开放。候选额度限制返回并展开的命中，不是 R-tree 内部节点访问硬上限；运行时候选访问数仍未统计 |
| ST-09 | `query_layer_intersect_sample` | 分层预览抽样、访问候选计数、明确 approximate 状态 | Rust progressive 呈现 | 部分。原生 Probe cold sample 调用 ECCDB queryLayerSample，物理层返回 approximate、实际检查的空间候选记录数量及候选上限是否达到。test10 抽样阶段观察到 0 棵已建物理层树。普通 NativeCanvasScene 已在大设计精细查询前经 CXX 对当前视口的可见物理层抽样，并在逻辑层可见时按 4×4 网格查询已放置实例。样本由同一 worker 回传并叠绘于当前概览。过期或取消请求的样本不发布。首个精细层到达时替换抽样，概览保留至整个视口完成。逻辑层抽样已接 Halo 和 Row，复用精细画布的 ID 与类别。12 月 10 日打包 Release 的 test10 六次实际滚轮已目视核对抽样、前缀及精细画面；其他渲染模式和组合显隐待集中复核 |
| ST-10 | `query_cached_layer_record_indices`、`WindowQueries` | 相同窗口复用、包含过滤、平移暴露条带查询及去重、缓存 key | Rust 请求和 GPU 缓存 | 已接入正式画布的单批及渐进精细查询。CXX 会话按图层集合、ECCDB revision 与 geometry epoch 复用候选。同窗口复用，有包含关系时按候选包围盒过滤，重叠平移仅查询暴露条带。按句柄去重和排序，再进入 ECCDB 同一 payload 展开。定向验证与整窗查询相等、查询计数、Via 和宏编辑失效。routed test10 Release Xvfb 平移验证整窗计数保持 19，平移多出 76 次条带查询和 38 次复用，已核对截图。实例与行仍走各自的查询 |
| ST-11 | `pick_top_rect/pick_top_shape/nearest_shape` | 精确形状/容差命中、可见层/类别、叠放优先级及确定性 tie-break | Rust 屏幕容差到 DBU 转换 | 部分：hit/nearest 已有；原版 bbox picking 与新精确 picking 有差异，需同图回放确认 intended behavior；逻辑层的 Halo／Row 已接正式 point/hover/marquee；按自身投影范围与当前类别过滤，Halo 外伸区可单独命中。大坐标边界待集中覆盖 |
| ST-12 | Owner 名称、aliases、local name 与 owner type 过滤 | DB 对象名称/别名和 shape 关联；不解析展示文本作为事实 | DB 保存 canonical name/alias；Rust 展示文案 | 正式 Selection 和 Probe 由同一 CXX 实体详情返回 owner 类型、名称、Pin 局部名和端子／端口句柄。Net 别名来自 ECCDB 原有关系，All 和 Net 搜索均纳入。布线 owner 分类区分普通、特殊与 Via，Probe 可按所属 Wire 或 Net 筛选。实例 OBS 已使用独立投影句柄和实例 owner。DEF Slot 已接画布和 Probe，Grid 仍以原生参数显示。历史图元过滤和旧快照别名对照继续核对 |
| ST-13 | `query_owner_name_pattern_bounded`、Instance/Net 搜索 | regex/字面匹配、限额、取消、去重和定位 bounds | Rust 当前可拥有 matcher 与输入校验 | 部分：六种搜索已接 CXX，使用 Rust matcher。默认搜索 worker 及其定向单测使用原生会话，旧搜索仅在显式 legacy-comparison 构建启用；六类搜索的联合 GUI 对照待验。2D Shape ID 查询已走 CXX，会话句柄受图层和类别过滤 |
| ST-14 | `query_pin_name_bounded/query_endpoint_pin_name` | 顶层/实例端子消歧、普通/特殊 Net 连接、Pin 实际几何与连接线 | DB 端子关系；Rust 搜索输入 | 部分：search_pins/render_pin_highlights 已有；正式 Pin 搜索新增仅 Via 的顶层端口，查找普通和特殊两条连接，未放置实例仅查询关联走线。原版局部名 fallback 和多端口顺序待逐项对照 |
| ST-15 | `query_bus_name/query_bus_name_bounded` | Bus 位范围、成员 Net/Pin 和 fallback，不能靠名字猜成员 | hierarchy 来源由核心逻辑数据或 backend companion 提供 | 部分：CXX `bus_catalog/search_buses` 从 snapshot 的 `ChipSession::hierarchy()` 按声明位序和 occurrence 端口绑定解析扁平 Net，返回包含 Via/Patch 的成员几何与顶层 Pin；普通 search worker 的 Bus 已接原生接口，不再借用旧 DB。`load_bus_metadata(revision,path)` 在 C++ 直接读取原版 TSV/gdisplay 及 JSON 显式成员，同名覆盖、原子替换、失败保留。嵌套双实例、降序位、逐 Bus fallback、多匹配、去重、limit、取消、无声明不猜 Bus、文本/display 成员与坏索引/过期 revision 的定向验证通过。三域/LEFDEF 不含 hierarchy。Studio 三域和 v3 产物按清单显式传入成员文件，CLI 同会话加载并监测；独立三域及 v3 另存均持久化已加载的外部成员，Viewer 和 Probe 自动发现。三域整目录发布，v3 先发布附件再发布档案。Locate 已接线。2026-12-09 AppImage Release headless GUI 用 `--eccdb`、兼容 v3 Bus hierarchy 与显式 geometry companion 搜索 `BUS`，返回 6 个成员几何 ID，Locate 后镜头聚焦联合范围并高亮 Net/Via/Pin，旧 DB trace 为零。三域产品工作区 companion 的正式 GUI 联验、六模式 parity 与搜索性能仍待验 |
| ST-16 | `query_group_name/query_group_name_bounded` | Group 成员实例及 Region，去重/取消/有界结果 | DB 原始 Group/Region；Rust 输入 | 部分：C++ `search_groups` 查成员、Halo 与 Region，原生画布搜索和 Locate 已接通。2026-12-09 Release GUI 通过正常 `--eccdb design.edb` 入口读取 ECCDB 原生 `IEDAEDB` 三域，返回两个已放置实例、Halo 和 Region 的 4 个唯一 ID，bounds 与 backend 测试一致，Locate 后截图确认对象高亮，旧 DB trace 为零。定向测试覆盖重叠组、截断、缺失和取消。Studio Electron 工作区全链路、旧版对照、大设计交互继续验收 |
| ST-17 | `connectivity_for_net/instance/pin` | 按 owner 读取端子和普通/特殊连接，有界明细及总数 | DB 必要连接索引；Rust 面板 | 部分。普通窗口点选、STA 实例查询与 Probe 共用 CXX 连接读取。按名称可查未放置实例和无几何 IO，同名普通网与特殊网保留各自端点。端点包含 Net ID、用途、是否特殊网及端点类型。routed test10 全量 Probe JSON 经有界分批产生，记录数与 CXX summary 相同。原版与新版 Selection 面板均显示至多六条连接并报告省略数，新版已支持连接行触发 CXX 按视口查询 Net 高亮。分页属于大连接表扩展，现有用户功能按六条预览验收；通用分析批量解析仍开放 |
| ST-18 | `endpoint_pin_rects/resolve_endpoint_pins` | 批量端点到实例/Pin 实际 bounds 和层几何；重名消歧 | DB 实例位置/朝向和 Master；Rust 展示 | 部分。CXX timing_endpoints 批接口已进入普通 STA 正式 Viewer。TinyRocket 归档的真实 timing_paths.json 与对应 routed DEF/LEF 在 Release Viewer 中加载，Xvfb 操作验证首条及第二条报告路径的卡片选择、路径端点、路由支路及时间线更新；报告端点顺序和批/单条字段 parity 有定向测试。截图检查修复了 clock endpoint 重复文案和路径选择后的重绘。STA 专用同源 Release 回放通过，第二条卡片、时间线、路由一致，旧 DB 构造零。默认构建仅编译 CXX 端点查询。具体旧版 pin/shape 逐路径 parity、完整 STA 性能对照留待集中验收 |
| ST-19 | `visit_visible_instance_geometry`、`expand_instance_pins_obs` | viewport-local Master Pin/OBS 变换，保留多边形和 layer；避免全设计展开 | LibraryStore 原始定义；Rust 渲染 | 部分。正式 2D/3D 均从 CXX query_instance_details 获取视口内的 Pin/OBS 批次。Pin 的八种 DEF 朝向及多层 Via 有定向覆盖。修复该批次遗漏的关联 Net ID，保持与点选详情和连接高亮一致，并保留 OBS 图形 flags。每个 OBS 的会话句柄按实例及源遍历次序分配，索引不受视口裁剪影响。2D 近景拾取和 3D 局部批次、Selection、Probe 和高亮复用对应源几何。移动、撤销、重做后验证 Pin/OBS/Halo 与引导线。需继续核对 OBS 各朝向、非零 origin 和越界；CXX `pin_projection` 直接消费 ECCDB PhysicalDesignService 的放置后 PORT 和分层 Via 回调，并维护位置、图形序号和 Via 来源关系。普通生产路径已移除旧 occurrence payload 调用 |
| ST-20 | `visit_tech_via/expanded_via_source_id` | 多层 Via 展开、tech/design Via 引用、朝向/阵列及源对象分组 | DB Via 定义/放置；Rust 使用返回几何 | 部分。CXX 已展开 Via 并保持路由阵列的单一源 ID，任一层点选均返回同一源。正式选择详情与 Probe detail 已接 ECCDB 放置朝向、三层 mask、阵列行列及步距，定义级属性保留已有字段。定向 DEF 的 2×3 阵列在每层产生 6 个图元，三个层共享同一 ID；Pin Via 详情也返回实例放置朝向。IO Pin 使用 DEF 本地 Design Via 的朝向和 mask 已经定向验证。仍需真实 GUI、旧新版对照和生成规则详情组合回归 |
| ST-21 | `unrouted_net_guides` | 未布线网端点中心/质心、星形引导线、排除已路由和特殊网的规则 | DB 连接与原始 route；Rust 控制显示 | 部分。正式普通窗口由 CXX 生成未布线引导线，忽略未放置实例端点，并使用 IO Via 的几何联合范围，避免单个未放置实例令全部引导线加载失败。定向验证已布线网排除和实际引导线中心与范围。CXX 会话按 design revision/geometry epoch 缓存投影，经当前视口和网类别稳定筛选。正式窗口仅在启动后台读取全局分类数量，画布查询当前范围。改放置已有失效证据，连接／路由变更和大网速度待验收 |
| ST-22 | `view_tile_records/query_view_tiles/overview_occupancy` | 多 LOD、层/类别 occupancy、large-shape 处理、有界 tiles 和持久化 cache | Rust 根据屏幕像素选择级别、渲染；DB 不保存 viewer cache | 部分：普通入口 CXX CoarseOverview 返回 layer/category 汇总和 16×16 layer occupancy，Rust 将本格占用的全部可见层按层 ID 及密度合成一次绘制。test10 的实际窗口已复核新版着色。CXX 运行期缓存随摆放、撤销、重做和丢弃失效；三域和 v3 已启用独立粗 Overview sidecar 与命中／未命中统计。新的运行会话只在权威源文件身份和格式版本一致时复用。LEF/DEF 保留会话内缓存。首次 overview 耗时见集中对照。 CXX 不再从 ECCDB 读旧网格配置和缓存统计，使用自身的 4096 DBU 基础网格、非空 tile 和 payload 计数。新版 v3 独立另存和 ECC 正常阶段发布均省去旧投影块。 粗细两档现在包含实例、Halo 与 Row，细档保留独立 DEF Slot／Fill 投影及物理层。 |
| ST-23 | `stats/memory_stats/delta_stats/OpenTimings` | 核心、projection、index/cache bytes 和构建/查询计时；历史 revision 明确 | Rust GPU/进程统计；DB 只报自身 | 部分。Probe JSON 提供 CXX 视口候选容量、有效版本、复用计数、ECCDB 空间记录容量和索引元素字节数、Overview 元素和容量及 backend 粗层级数据量。原生 delta 以当前 CXX 摆放历史的 revision、epoch、undo/redo 事务、保存参考位置和暂存槽计数表示，Probe 与普通画布 trace 已接线。各容器节点、allocator 开销及核心数据总内存仍待补。旧归档 delta 序号仅适用于历史格式。进程 RSS 单独采集 |
| ST-24 | `drc_source`、`has_clock_tree/clock_tree` | analysis provider 读取 embedded/sidecar，懒加载、错误隔离、关联当前 session | DB 不持有工具报告；Rust 面板和 graph 布局 | 部分：v3 DRC 与 Clock pack 已由 CXX provider 按需读取并接普通窗口及 Replay。三域通过显式报告路径，外部报告解析、优先级与重载见分析审计 |
| ST-25 | `DisplayAsset::open/cell/record`、`read_display_manifest` | 索引式 cell/record 读取、元数据目录、空间/对象映射和缓存 | Rust legend、颜色和图表；Studio 来源路径 | 普通报告与 Replay 的索引式 display、格网及相应记录通过 backend 解码。普通报告按阶段、路径、DBU 和会话几何 epoch 接入。Replay 核对 attempt、文件清单和大小。Rust 适配 manifest、报告控件和图例。真实报告 GUI 待验。正式目录与选中数据共用 CXX `.gdisplay` 容器解析。目录只读元数据、记录数和索引边界，完整解码延至选中视图。记录损坏与索引损坏的区别待集中回归 |
| ST-26 | `ClockGraphIndex/ClockTreeView` | 报告完整性、阶段/corner 与实体映射可放 analysis provider | Rust 保留树布局、屏幕交互和必要邻接浏览；DB 不承担 STA | 已接 CXX 拓扑邻接、深度与子树统计；普通窗口从当前 ECCDB session 解析对象，Replay 从冻结帧解析。带时序的 CTS Replay 和实地编辑后的双向定位待验 |
| ST-27 | `GeometryEditCommand/Result`、delta 记录 | command ID、source/expected version、staging revision、事务结果及重放 | DB 权威修改；Rust 操作事件；Studio 工程发布 | 宏编辑提交、撤销/重做、独立保存和工程发布均已接正常入口；源版本校验及冲突保留草稿有证据，同窗口重同步与失败路径见 ME-11/13 |
| ST-28 | `replay::{Manifest,Frame,Object,SharedGeometry}`、analysis reference | 历史 source/attempt/fingerprint、帧对象与增量及 analysis binding | Rust 播放交互；DB 不拥有录制产物 | 正式 Replay 用 CXX 核对发布身份、恢复帧、查询空间与分析关联；Rust 保留兼容 schema 适配与播放。各录制来源及余项见 Replay 审计 |
| ST-29 | probe CLI 的查询、JSON、bench-open/point/viewport 和六类名称查询 | 与 GUI 共享 session/provider 查询，不维护第二套 shape 表 | Rust CLI 解析和输出格式、独立进程测量 | 默认 CLI 经 CXX BackendSession 与 ECCDB，历史 ChipViewDb 限于 legacy-comparison feature。workspace smoke 已切换并以真实三域通过。已接 Site/Master/Via 目录、owner、形状详情、Bus/grid/clock、命名连接端点、可选全量 JSON 连接输出、视口/点/nearest/名称基准和峰值 RSS。按名连接与全量流式导出已接通。使用 --json --connectivity 输出全表，默认只返回计数和按名结果。routed test10 导出 3,957,499 条，等于同一会话的连接摘要。JSON 约 507 MiB，默认报告不包含明细。精确视口已输出 ECCDB 空间候选数；三域 schema、companion 写入统计与历史 delta 已接线，Probe 和 Viewer 共用时钟扩展入口。物理层冷抽样输出实际检查的记录数，最多 4096；精确查询计入规范空间候选和原生 DEF 扩展投影候选。旧 mmap 指标与索引内部节点访问量待对照。新增断言待集中执行 |

## 4. 当前 CXX 工作树的边界核对

`Session::Impl` 持有原生 ECCDB 数据、通用 `GeometryQueryService`、`CoarseOverview`、类别/层计数、diagnostics 和 PinKey 到 projection ID 的表。普通 Pin 投影通过 `PhysicalDesignService` 获取放置后物理几何。粗概览按需读取会话或跨进程缓存，未命中时才扫描原始几何、Wire 与实例。

Instance、Halo、Row、Pin 使用投影 ID；Pin ID 由当前 session 中的 key 表分配。旧 v3 则为每个 render record 分配连续 viewer ID，同一源 Via 的多个矩形可以有不同 viewer ID。这两种 ID 不能跨入口或 session 互换，更不能直接作为 ECCDB 设计修改 ID。编辑需解析到源对象/分量并验证 revision。

目前 `geometry_epoch` 随部分 batch 返回，但 summary/diagnostics、projection ID、选择和 query 的生命周期尚无统一跨 session token。`design_diagnostics` 的 once cache 和构造期 CoarseOverview/计数在只读 session 下可用；接入修改后必须明确失效，不能只更新 DB 的几何 epoch。

搜索目前由 C++ 遍历 DB 对象，Rust matcher 回调判定名称与取消。这是可以保留的分工；判定是否迁移应看结果、取消延迟和热路径成本。现 ref/render 没有预算、分页或取消参数，应先补明确合同再在 routed test10 上测极端视口。

`build.rs` 当前查找 `libeccdb_core.so` 并设置 Linux rpath，CXX 实现通过 `cxx_build` 与 Rust 一起编译。现有 Linux 构建不能代表 macOS/Windows 已覆盖；正式产品还需依赖布局、动态库定位及三平台构建验证。测试依赖下载继续使用镜像/已缓存依赖。

## 5. 63 个原版文件的覆盖登记

下列路径相对原版 `ecos/chip-viewer/`。测试/示例列入审计范围，但不等于新 backend 已运行同样的测试；原版断言可作为迁移合同和 fixture 来源。

| # | 源文件 | 审计到的行为与归属 |
|---:|---|---|
| 1 | `apps/chipgeom-probe-cli/src/main.rs` | 自动/显式 v3 打开；目录、统计、shape/owner/name/Net/Instance/Pin/Bus/Group、bbox/point/nearest 查询；bench JSON；CLI 保留 Rust，查询改 session |
| 2 | `apps/chipgeom-probe-cli/tests/eccdb_cli.rs` | v3 query/benchmark 模式与输出测试；新增原生入口同源 parity 后迁移 |
| 3 | `crates/chip-model/src/clock_tree.rs` | clock POD/枚举/有效位、snapshot 与字符串访问；DTO 不使分析归属 DB |
| 4 | `crates/chip-model/src/edit.rs` | 编辑命令/四种结果状态和 source/staging revision；与新 backend 事务、Studio 协议逐项映射 |
| 5 | `crates/chip-model/src/geometry.rs` | ShapeRecord/OwnerRef/name/payload、OwnerType、坐标和详情；新 UI 使用投影 DTO，保留必要显示模型 |
| 6 | `crates/chip-model/src/lib.rs` | 公共模型 re-export；逐消费者移除旧全量存储依赖 |
| 7 | `crates/chip-model/src/metadata.rs` | 设计/层/Site/Master/Via/Grid/连接/Net/Bus/Group、DRC source；权威事实 DB，目录/分析 DTO backend |
| 8 | `crates/chip-model/src/query.rs` | exact prefix 双预算、sample 候选数、bounded search truncated；新 CXX 需要明确对应结果状态 |
| 9 | `crates/chip-model/src/shape_geometry.rs` | packed payload/provider 解码，坏/缺 payload 回退 bbox；新 backend 返回准确 typed payload并显式错误 |
| 10 | `crates/chip-model/src/stats.rs` | mapped/index bytes、open phases、delta 和 snapshot stats；backend/UI 分别报归属内存，RSS 单独测 |
| 11 | `crates/chip-view-db/examples/layer_query_bench.rs` | 五档 zoom、多层稳定顺序、校验和与 p50/p95；原生 probe 使用相同视口/结果口径 |
| 12 | `crates/chip-view-db/src/backend/eccdb.rs` | v3 open、目录、投影 shape/geometry、watch、lazy owners/clock/instance/endpoint；由 backend session/provider 逐项替代 |
| 13 | `crates/chip-view-db/src/backend/eccdb_catalog.rs` | 层/Site/Master/Via/Grid/Group/Net/端点/Bus 投影；需补有界目录，不能只有几个统计数字 |
| 14 | `crates/chip-view-db/src/backend/eccdb_instancing.rs` | 实例 R-tree、视口 Pin/OBS 展开、端点批量定位、Via 变换；算法和缓存到 backend |
| 15 | `crates/chip-view-db/src/backend/eccdb_owners.rs` | 原始 owner 到 Via/Halo/Base 变体、名称与来源关系；backend 统一解析，Rust 不重建全 owner 表 |
| 16 | `crates/chip-view-db/src/backend/eccdb_packs.rs` | v3 Overview/large shape/occupancy、DRC 与 clock pack 投影；backend LOD/analysis provider |
| 17 | `crates/chip-view-db/src/backend/legacy_ecgeom.rs` | legacy snapshot 适配和最新 delta 统计；保留为旧基线/转换，不要求新产品沿此通信 |
| 18 | `crates/chip-view-db/src/backend/mod.rs` | 稳定 shape/owner 切片合同、目录/端点/查询委托；不能用它作为新 native 查询合同 |
| 19 | `crates/chip-view-db/src/backend/tests.rs` | MemoryBackend/provider parity；为原生有界接口另建语义用例 |
| 20 | `crates/chip-view-db/src/clock_tree.rs` | 图引用、父子/Net 索引、路径/子树统计、corner/timing；analysis provider 关联，Rust 图显示相关算法按消费者保留 |
| 21 | `crates/chip-view-db/src/endpoint_shapes.rs` | Pin 名称+实例 path 消歧，去重后保持原 shape-table 顺序；backend 端点 resolver |
| 22 | `crates/chip-view-db/src/layer_query_tests.rs` | 多层顺序对独立参考实现；迁移按可比语义及绘制顺序对照 |
| 23 | `crates/chip-view-db/src/layer_ranges.rs` | contiguous range 与 sparse layer indices，懒展开共享数组；新 backend 无须向 Rust 输出全层索引 |
| 24 | `crates/chip-view-db/src/lib.rs` | open/index、详情、目录、连接、名称和空间查询、guides、memory；上述 ST-01 至 ST-29 分项替代 |
| 25 | `crates/chip-view-db/src/query_prefix.rs` | exact sorted prefix；候选超限/取消返回 None；backend 保留可区分状态 |
| 26 | `crates/chip-view-db/src/query_sample.rs` | 冷目录分层采样/热树采样、不预热全层树；backend 定义 approximate preview |
| 27 | `crates/chip-view-db/src/query_window.rs` | 同窗口 Arc 复用、包含过滤、小 pan 只查暴露条带、稳定合并；backend viewport cache |
| 28 | `crates/chip-view-db/src/search.rs` | bounded regex、Pin/Bus/Group 扩展、aliases/fallback、去重与取消；backend 实体关联，matcher 可留 Rust |
| 29 | `crates/chip-view-db/src/shape_lookup.rs` | 连续 ID 直接查或稀疏表，重复 ID 第一个优先；backend handle resolver 替代旧 offset 假设 |
| 30 | `crates/chip-view-db/src/view_tiles.rs` | 按 LOD/层 R-tree、large bbox 裁剪、保留文件顺序；backend LOD query/cache |
| 31 | `crates/chip-view-db/tests/eccdb_backend.rs` | codec parity、viewport Pin/OBS、polygon 顶点、owner 变体与 Via source；原生测试应保留可比断言 |
| 32 | `crates/chip-view-db/tests/support/bundle.rs` | 自包含 v3 合成 fixture；用于旧参照，不是原生 DB 写入器 |
| 33 | `crates/chipgeom-format/src/display.rs` | display magic/version、cell/records 编码与大小限额；独立 backend analysis storage |
| 34 | `crates/chipgeom-format/src/lib.rs` | legacy 文件 header/kind、shape/delta/sidmap/view；格式仅供旧基线及输入适配 |
| 35 | `crates/chipgeom-format/src/replay.rs` | v1/v2 schema、Manifest/Frame/Object、shared fingerprint、delta 和校验；backend frame provider，UI 播放合同继续保留 |
| 36 | `crates/chipgeom-format/src/replay_analysis.rs` | completion-only analysis、Net/Instance 引用、bounds/positions/segments/value/details；backend 绑定 authoritative final scene |
| 37 | `crates/chipgeom-format/src/replay_object.rs` | 无 flatten 中间树的可扩展对象解析、known key 去重/必填、未知属性保留；迁移保留可扩展性和错误语义 |
| 38 | `crates/chipgeom-reader/src/clock_tree.rs` | 一 epoch 五文件、POD/枚举/引用/字符串校验；lazy 扩展错误不破坏布局；backend provider |
| 39 | `crates/chipgeom-reader/src/display.rs` | mmap catalog、惰性 record、cell 值/坐标/offset/限额；backend 持有数据，Rust 样式/图表 |
| 40 | `crates/chipgeom-reader/src/display_tests.rs` | signed coordinate/full precision、坏 offsets/truncation、目录重复/越界、百万 cell 基准；保留为格式语义参照 |
| 41 | `crates/chipgeom-reader/src/lib.rs` | manifest/side files、路径/计数校验、并行 TSV、display/clock 发现、兼容无 delta；新 product manifest/provider 覆盖 |
| 42 | `crates/eccdb-format/src/container.rs` | v3 header/TOC/POD table/range 与 flags；native 序列独立，backend sidecar 另有版本 |
| 43 | `crates/eccdb-format/src/design.rs` | 设计/实例/Net/端子/CSR/Bus/floorplan/compact routing/原始 geometry POD；新 UI 不再直接解析这些全表 |
| 44 | `crates/eccdb-format/src/enums.rs` | domain/codec/category/chunk type，未知 optional/opaque 规则；新合同明确 enum 扩展与错误 |
| 45 | `crates/eccdb-format/src/lib.rs` | v3 magic、flags 和 schema re-export；不得把 native v2 与 snapshot v3 混为一个版本 |
| 46 | `crates/eccdb-format/src/library.rs` | symbol/TechLayer/TechVia/Site/Master/Pin/OBS POD；核心定义仍由 DB 保存 |
| 47 | `crates/eccdb-format/src/packs.rs` | DRC 和 clock POD/字符串引用；backend analysis source，不进入 DB 最小 schema |
| 48 | `crates/eccdb-format/src/render.rs` | render 目录/owner/shape、source Via/投影 tag、LOD tile/occupancy；属于 backend 派生产物 |
| 49 | `crates/eccdb-reader/src/codec.rs` | Zlib/Zstd 惰性对齐解压、长度/尾字节/checksum/分配失败；新版无压缩路径单独量成本 |
| 50 | `crates/eccdb-reader/src/container.rs` | mmap、header/TOC 结构与分域依赖校验、optional skip；新发布/输入合同保留必要验证 |
| 51 | `crates/eccdb-reader/src/design.rs` | typed table 及 CSR/Wire 范围访问；backend 直接读 DB 原始关系而非 Rust 解码快照 |
| 52 | `crates/eccdb-reader/src/error.rs` | I/O/version/magic/dependency/codec/table/coordinate 错误分类；新 CXX 错误需可恢复且可定位来源 |
| 53 | `crates/eccdb-reader/src/lib.rs` | 公开 reader/table/transform API；新产品消费者应依赖 session DTO |
| 54 | `crates/eccdb-reader/src/overview.rs` | base size 验证、group key 有序、tile/layer/large-shape 子范围；backend sidecar 格式与查询 |
| 55 | `crates/eccdb-reader/src/packs.rs` | DRC Net refs、clock 段与字符串、schema 校验；backend 懒加载 analysis provider |
| 56 | `crates/eccdb-reader/src/render.rs` | O(layers) 目录、Morton sample、lazy R-tree、prefix/cancel 和 line/polygon points；backend 按需 query |
| 57 | `crates/eccdb-reader/src/symbols.rs` | 无符号/范围/UTF-8 校验和 1-based ID；DB SymbolTable 保留，新 DTO 不暴露字节 offset |
| 58 | `crates/eccdb-reader/src/table.rs` | offset/overflow/stride/alignment/已知前缀、零拷贝切片/宽 stride；若新 sidecar 用 POD 应重做相应测试 |
| 59 | `crates/eccdb-reader/src/transform.rs` | 八朝向/平移、Master 尺寸偏移、Via/Pin/OBS/Polygon 与坐标越界；backend 投影算法 |
| 60 | `crates/eccdb-reader/tests/golden_cpp_parity.rs` | C++ fixture、codecs、GCD、render timing；需要显式 fixture，跳过不算新 parity |
| 61 | `crates/eccdb-reader/tests/layout_parity.rs` | v3 POD sizeof/align/offset parity；新 CXX DTO 编译边界与 native binary schema分别验证 |
| 62 | `crates/eccdb-reader/tests/support/mod.rs` | 合成容器/校验和/临时文件辅助；旧损坏输入的参照来源 |
| 63 | `crates/eccdb-reader/tests/support/synthetic.rs` | 宽 stride、codec、忽略旧 CRC/整包摘要、未知 optional/required、坏表、取消与八朝向；新 manifest/cache/native 每系列分别验证 |

## 6. 待执行的验证与交付顺序

| 验证 ID | 必须覆盖的输入与操作 | 判定与证据 | 对应主任务 |
|---|---|---|---|
| SV-01 | 小设计+完整 routed test10；只给原生三域打开；缺域、wrong kind/schema/entity width、三域混用；reload 成功/失败 | session 打开次数、格式版本和来源身份；旧设计在失败后可用；正常入口不构造旧 ShapeRecord/Owner 表 | CV-01/04 |
| SV-02 | 同源路线：Segment/Via/Patch/lone point、DEF cold 属性、普通/特殊网；Pin/OBS polygon、8 朝向、非零 origin、多个端口 | typed payload/source owner/层/宽度/端点/flags 对照；用一致绘图规则比较截图。差异按原因解释，不能只比较 shape 数 | CV-02/03 |
| SV-03 | 多层/类别查询、重叠边界、长线穿过视口、斜线/多边形、Via 任一层、负/大坐标、nearest tie-break | exact 与 broad phase 明确；稳定排序，预算/截断/取消结果可区分；记录候选和返回量、cold/warm 延迟 | CV-02/03/08 |
| SV-04 | 六类搜索、别名、重名局部 Pin、Bus/Group、普通/特殊双连接、空网/大网、无结果、regex/上限/取消 | 结果对象/高亮并集/Locate bounds/截断对照；点击后详情查询有界，revision 变化不使用旧句柄 | CV-03/07 |
| SV-05 | 冷/热 LOD/cache，层/类别开关、far pan、跨 exact/overview；损坏/过期/别源 sidecar；无 sidecar 启动 | occupancy/大 shape 与过滤一致；sidecar 失效可重建；记录 cache version/key/hit/miss/bytes/query time | CV-02/04/08 |
| SV-06 | 宏放置/朝向改变、Wire/Via 增删改、连接变化、undo/redo、保存重开；故意中断保存 | DB revision、投影/选择/Pin/guide/LOD 一致；无混合三域；先前有效快照保留；拒绝/冲突不产生半更新 | CV-05 |
| SV-07 | 内嵌及外部 DRC/STA/LVS/clock/IR/RCX 与 display cells/records，同源双输入优先级、缺失/损坏、analysis 更换 | 来源目录、错误隔离、空间/实体/阶段绑定；能给 Rust 所需 overlay/详情/bounds；不复制到 DB 核心 | CV-06/07 |
| SV-08 | 历史帧顺播、快跳、checkpoint/delta、attempt 切换、冻结分析/shared fingerprint、跨 2D/3D | 无过期查询覆盖新帧；来源/帧 revision 一致；预取有界；控件仍由 Rust 驱动 | CV-06 |
| SV-09 | 普通和 Replay 窗口无标题栏 headless；真实鼠标/键盘输入、诊断、层/类别、搜索、选择、编辑与 reload | AppImage 流程面板已通过预布局查看、三域宏编辑保存重开、Replay 综合到预布局切帧。已逐张核对关键截图，选框、报告、重载等其他场景继续集中验收。 | CV-07 |
| SV-10 | 同一 LEF/DEF 生成旧 v3 compressed、旧 v3 None、原生三域。小中大设计分别用旧新 Release 正常入口 | 完整 routed test10 已完成旧 v3 None 与 AppImage 三域直接入口的首帧、远景平移和 RSS 对照。补齐小中设计及其余操作，单独记录载入、投影、缓存条件与画面差异。 | CV-08 |
| SV-11 | Linux/macOS/Windows 的 CXX 构建、运行时库定位、无 parser build、正常与旧版本产品启动参数 | Linux 已验证相对 RUNPATH 与隔离目录实际启动。CI/Release 检查 AppImage 内 libeccdb_core.so.1、libxxhash.so.0 与 libzstd.so.1，完整远程跑包待执行。macOS/Windows 仍须接原生 SDK 构建和运行库 staging。无 parser 及旧版 startup 需要同版本复核 | CV-01/07 |

先完成 ST-01/ST-02 的 session 与格式合同，再逐消费者移除全表依赖；同时把投影服务迁入 backend 并为每一种修改接好失效。分析/Replay 的来源合同不能等到删除旧快照后才补。所有行都需分别登记“CXX 接口存在”“生产调用已切换”“实际交互通过”和“新旧性能证据”，不以某个 probe 通过替代完整迁移。

本审计交付：63 文件登记、29 项功能矩阵、三系列版本区分、当前 CXX 的派生服务依赖，以及 11 组验收。运行时和 GUI 的未完成项如上；本次没有新增性能数字，也未运行新的测试。

## Probe JSON 字段合同与限制

- `schema_version` 对 v3 为 3，对三域是 Design schema version。Tech/Library/Design 三个 schema 分别还应作为独立字段返回，当前 CLI 未提供完整三域版本集合。
- `shape_count` 表示 CXX renderer projection count，不等价于旧 reader 的 materialized shape row count。projection IDs 由当前 ECCDB session 产生，禁止跨旧 v3 ID 集比较身份，只比较实体语义与几何。
- `cold_sample.approximate=true` 表示调用 ECCDB stratified sample。`limit_reached` 表示返回记录达到返回上限，无法证明还有未返回结果。`trees_built` 来自 backend 当前物理空间索引状态。layer 0 的 instance/boundary refs 为 viewport query。
- `bench_viewport.p50_ns/p95_ns` 包括 CXX 视口查询和 Rust shape ID 排序、去重。JSON 序列化在计时窗口外。Probe full-process wall/RSS 单独记录。候选访问数目前未提供。
- `memory.peak_rss_bytes` 在 Linux 从 `/proc/self/status` 的 VmHWM 取得，其他平台为 null。它是进程峰值 RSS，不与旧 mmap-plus-index bytes 互换。
- 历史 Probe 通过 `legacy-comparison` Cargo feature 编译，并由同名 CLI 参数启动，用于同源 Binary v3 语义比较。普通可执行 target dependency tree 不含 `chip-view-db`。

### ST-01／29 默认构建与旧版对照

Viewer 和 Probe 的 Cargo normal 依赖图均已排除 `chip-view-db`，旧版对照通过 `legacy-comparison` 显式启用。ST-13 搜索 worker 的默认单测也已改用原生会话或缺失会话，覆盖去抖、代际取消及 Pin、Group 和 Bus。其他 Viewer 单测仍有旧行为夹具。退役前需要迁移这些夹具，冻结原版 Release 构建方法及输入，并复核实际打包二进制、错误回退及旧索引构造探针。

### 上游 v2 的阶段快照与附件调用（2026-12-10）

以 Studio 81250823 锁定的 ecc 16e31ca9 与 ecc-tools 7cab97485 为基准。ecc 的 DRC 发布代码使用 Python Packs 写入违规；零违规写入存在的空包，非 DRC 快照重写时可移除继承的包。post-floorplan、CTS 和 filler/STA 阶段在请求时捕获时钟树。后续若迁移附件，需要保留阶段写入、清理与读取语义。Rust/C++ 对 C Pack ABI 有包装，C11 和 v3 归档有测试；本轮没有发现使用这些 C 符号的独立生产工具。DreamPlace 使用另一项 Python PlaceSession 接口。

合并上游 snapshot.py 时，保留其复用/发布回滚逻辑，分别核对复用所要求的 Render/Overview 块，以及无法复用缩略图时的 Python render_thumbnail_png 回退，将两处与当前无 Viewer 块的核心归档和 CXX 缩略图接线对齐。尚未合并或运行该组合。

### 几何目录清理后的文件归属

按数据跟踪 LEF/DEF 导入、`GeometryEntity` 和紧凑 Wire、归档及 CXX 投影，见 [ECCDB 当前几何存储调研](ECCDB_Geometry_Storage_Survey.zh-CN.md)。

两目录从 28 个文件、4,500 行收缩至 25 个文件、3,358 行。`GeometryBounds.h` 位于 `storage/common`，也随之删除。归档中没有写出的 Bounds 组件。v3 已有的格式字段沿用原格式。

| 目录 | 仍在使用的文件 | 入口 |
|---|---|---|
| storage | GeometryEntity、GeometryRegistry、ShapeHandle、DomainGeometryComponents | Design 非 Wire 源记录和紧凑 Wire 句柄。Tech Via、Library Pin/OBS 的历史几何池只在归档恢复时使用 |
| storage | DesignGeometryStorage、DesignGeometryValidation | 源记录访问、变换后的范围、归档完整性检查、DEF 正交边界，由导入导出、iMJ、CXX、Python 原生模型使用 |
| storage | GeneratedViaGeometry、GeometryTransform | 生成 Via 和 DEF 放置变换。正交多边形分解已进入 `storage/common`，继续供 DRC、RCX、RT 和 iMJ 使用 |
| storage | DesignInstanceSpatialIndex、SpatialQuery、SpatialRTree | 天线修复实例碰撞、C/Python 实例范围查询，以及 Viewer 候选访问所用的基础类型 |
| service | PhysicalDesignService、RouteViaArray | iRT、iRCX、iDRC、iMJ、LVS、EMIR 等的 Net/Wire、Pin、Via、Blockage 和规则读取 |
| service | RoutingService、FillService | 通用 GeometryEditService 和 GeometryMutation 已删除。SPECIALNET 与 Wire 由 Routing 处理，Fill 增删改及通知归 FillService |

旧通用 Shape 平移、整网/owner 图形收集、Wire 重排和两项 Route 转发入口均已按调用审计移除。SPECIALNET 的矩形、多边形和 Via 直接用 Routing 的权威类型，追加实现共用校验与回滚。CXX 从 Routing 逐层 Via 范围建自己的包络。实例索引继续由天线修复和 SDK 实例查询使用。紧凑 Wire 的旧 permutation 读路径尚在，重排生成入口已移除。
