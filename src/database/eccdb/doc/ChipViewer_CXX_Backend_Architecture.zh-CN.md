# ChipViewer CXX Backend 架构

## 2026-12-12 画布拖动编辑

Rust 负责区分平移、标尺、显式框选、已选布线及宏手势。左键按下点作为固定原点，每帧和松手时由当前鼠标位置换算总 DBU 位移，拖动编辑期间暂停滚轮变焦。宏按 CXX 预览结果显示吸附、整组夹紧或碰撞。普通网和特殊网的线段、Via 只有在独立编辑有有效保存目标、没有并发编辑、未按修饰键且当前可见命中与选择一致时才能起拖。CXX 按源 ID 和 revision 预览及提交。Rust 在松手前重新核对来源及版本，Esc 或布线在画布外释放时清除预览。提交成功才刷新投影、拾取和脏标记。ECCDB 沿用已有紧凑布线，无新增拖动状态。

## 2026-12-12 可见性、截层与录制日志

CXX 的 nearest_shape_filtered 对 Die/Core 使用源轮廓边距离，内部点不再遮住金属层。点按、悬停的候选优先级各自独立。Rust 普通 3D 与 CXX Replay 拾取用截断高度构造射线包围盒，公共 WGSL 顶点阶段同样截短顶面和侧面。Rust 日志 worker 先读带时间索引的 attempt，随后尝试 manifest 登记的冻结日志，最后才在标准工作区查找相邻 step 日志。无时间索引的日志只供浏览。以上均不需要 ECCDB 新增状态。

## 2026-12-12 入口调整

Studio 的 `Session::Impl` 仅持有一个 ChipSession。文本和三文件走 Database::open 后移交会话，v3 直接加载会话。SnapshotFormat 只决定保存路径。层次、时钟和分析包按实际存在性读取。Electron 的 eccdbSnapshotReader 只解析容器及块元数据，不再解压实例和宏表。原点暂存与未放置标准单元计数由 CXX 处理。Electron 仍负责保存的 TCL 和应用调度。跨语言借用只在所属会话存活期间有效。

本文记录目标架构与当前实现之间的差距。静态审计基线为 2026-12-07 的 ECCDB `4b600f87e`、Studio 原版 `2f1a33fc`，当前 CXX 接入按各自工作树核对。功能覆盖表和验收状态由主计划维护。[ECCDB 核心与 ChipViewer CXX Backend 迁移计划](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md)

## 设计边界

CXX backend 负责 Replay 的历史帧、checkpoint/delta 恢复、几何投影、索引、报告关联和查询。ECC 工具层的 `src/replay` 负责采样实际运行的 iRT、iCTS、iFP 及分析工具，生成原有录像格式；录制目标 `ecc_replay_capture` 消费 ECCDB 的物理设计接口。Viewer backend 编译共享的投影遍历以复用历史对象键。ECCDB core 构建与安装独立于录制和 Viewer。Rust 驱动播放、相机和绘制。


ECCDB 的通用空间索引同时保存 canonical Via bounds 和物理层目录。引用查询按 canonical bounds 初筛，再以层目录确认 Via 归属，保留宽相统计和稳定句柄。面向屏幕的实际矩形、多边形、LOD 和交互命中均在 Viewer backend 中生成。ECC 流程读写权威设计，Python 归档加载可选择 `native_design` 或仅查询元数据的 `global_only`。

ECCDB 保存可编辑、可交换的核心 EDA 数据、稳定 ID、关系和恢复设计所必需的属性。C++ backend 持有 ECCDB session，负责显示所需的空间索引、几何投影、LOD、render batch、选择与搜索、编辑会话、分析关联及 Replay frame 数据访问。Rust ChipViewer 负责窗口、相机和输入、GPU/software 绘制及播放 presentation。目标核心归档保存设计事实，backend 单独存取可重建的显示投影和缓存。

ECCDB 可以提供数据库语义所必需的实体关系、通用查询能力和最小权威索引。Viewer 专用空间树、投影 Shape、LOD、tile/render cache 与可选 sidecar 由 C++ backend 拥有。backend sidecar 可删除重建，并通过 source identity/revision、schema 和 projection/cache algorithm version 校验。

Studio Electron 从阶段产物定位并预检权威设计。查看和宏编辑传 v3 或三域入口，随附的 geometry companion 可提供 Bus、DRC、时钟和 display 目录。预检缺少权威设计时直接返回工程步骤错误。编辑 Sync 复用这套预检，完成后将来源写入同步响应，由 CXX 准备并原子替换当前会话。旧的投影及布局 RPC 由显式对照夹具启用。

ChipViewer 和 Probe 的默认生产依赖通过 `chip-view-backend` 到 ECCDB。普通 2D 的 GPU 与软件绘制共用同一原生设计会话。旧 Rust DB 及其索引、tile worker 和软件场景保留在显式 `legacy-comparison` 及旧行为测试中，供退役前核对和性能复现。

```mermaid
flowchart LR
  Input[LEF/DEF 或 ECCDB binary] --> DB[ECCDB Core C++]
  DB --> Session[Viewer Backend Session]
  Session --> Query[Viewport / Hit-test / Edit / Replay Query]
  Query --> Cache[Viewer Index 与 LOD Cache]
  Query --> DTO[有界拥有型 CXX Batch]
  Cache --> DTO
  DTO --> Rust[Rust ChipViewer UI / Renderer]
  Rust -->|viewport、layer mask、点击、编辑| Session
  Analysis[DRC / STA / LVS / IR / Replay 产物] --> Providers[Backend 分析与 Replay 加载模块]
  Providers --> Session
  Studio[Studio 工程生命周期与发布] -->|输入与来源| Session
  Session -->|提交结果与工程发布请求| Studio
```

## 数据所有权与生命周期

源几何属于设计数据。Library PORT/OBS、IO Pin、Blockage、Fill、Via 定义以及 DEF 中显式的 RECT/POLYGON，需要保存其局部坐标、属性和 owner 关系。实例 Pin 的世界坐标、Via 每层展开和线段扩宽轮廓由 backend 计算。拆分现有 `GeometryRegistry` 时按 payload 的来源逐项迁移。

| 数据 | 所有者与生命周期 | 持久化与更新来源 |
|---|---|---|
| Tech layer/rules、Via master/生成参数 | ECCDB Tech | 核心归档，保留真实层关系和源矩形/多边形 |
| Library master、PORT/OBS 局部几何、Site | ECCDB Library | 核心归档，实例投影读取局部定义 |
| Instance master、位置、朝向、placement status、Halo 参数 | ECCDB Design | 核心归档，经原生修改接口提交 |
| Net、Term、Pin、连接、名称与别名 | ECCDB Design | 核心归档，基础精确名称与关系查询由 DB 提供 |
| Group 及成员 Instance/Region 关系 | ECCDB Design | 核心归档保存声明和成员关系；CXX 查询按成员映射到当前 session 的实体 ID |
| Wire/Path 点序、线宽/端部属性、Via 引用与位置、Patch、DEF 稀疏属性 | ECCDB Design | 核心归档，保存恢复和导出所需的来源及顺序 |
| Die、Row、Track/GCell、Region、Blockage、Fill、IO Pin 源几何 | ECCDB Design | 核心归档，编辑改变设计事实 |
| Net→Term、Net→Wire、实体 ID 和精确名称查找等必要索引 | ECCDB | 跟随权威关系更新，运行时可重建 |
| 线段轮廓、Via 各层 cuts/enclosures、实例 Pin/OBS 世界坐标 | Backend 投影模块 | 根据源对象生成，按 owner 和源 revision 失效 |
| 实例/Halo bbox、Row/Track 显示几何、端点 bbox 与飞线 | Backend 投影模块 | 从实例、库定义、连接与 floorplan 计算，可重建 |
| 可查询投影 bbox、逐层空间树、owner→投影目录 | Backend 查询模块 | 以设计和投影版本为依赖，编辑后更新影响对象 |
| Projection ID→DB owner/source-path/subshape 映射 | Backend session | 会话作用域，重载后重新生成，删除和 owner replacement 使相关引用失效 |
| LOD tile、occupancy、逐层/类别统计、视口结果和 render batch | Backend 缓存模块 | 可选独立 cache，查询依赖可见层、类别、比例尺和设计 revision |
| 有序选择集、primary selection、搜索结果、高亮关联 | Backend session | 会话状态，重载时清空，编辑后重新解析受影响对象 |
| 编辑计划、preview、暂存位置、dirty、undo/redo、pending command | Backend 编辑会话 | 与起始 revision 绑定，提交后写回 DB，可选会话恢复文件独立版本化 |
| Staged 宏显示槽位、未放置对象的编辑器位置 | Backend 编辑会话 | 属于编辑展示状态，正式放置位置提交至 DB |
| 报告身份/来源/阶段、DRC/LVS/STA/天线记录、Map/IR/Power 数值 | Backend 分析会话 | 流程产物是源，backend 解析并维护独立数据集与缓存 |
| Pin/Net 报告关联、STA 支路图、时钟拓扑索引、地图峰值与覆盖层 | Backend 分析模块 | 同时依赖设计和报告身份，受影响对象编辑后失效 |
| Replay attempt、帧表、checkpoint/delta、历史场景、预取状态 | Backend Replay 会话 | 历史产物是源，独立于可编辑设计，按 attempt/frame sequence 标识 |
| 3D 层高、局部原点/缩放、简化几何、运动 swept bounds | Backend 场景模块 | Replay 的局部原点和缩放来自冻结 Die，CXX 按当前帧范围构建 tile，并返回精确及合并矩形。CXX 冻结层目录统一解析 Replay 3D、DRC 标记与 2D 布线索引的历史层别名，精确名优先于忽略大小写匹配和文本 ID。 Recording 验证快照来源后缓存 CXX 返回的布局元数据，3D、DRC 和展示副本共享同一份冻结结果。Rust 使用冻结层目录计算显示层高和材质，CXX 合并实际可绘制对象的活动层区间。2D/3D 使用同一帧版本 |
| 相机、按键、屏幕拖框、主题、面板、播放控制与动画进度 | Rust UI | UI 生命周期，将查询所需的当前参数传给 backend |
| 字体测量、像素文字布局、GPU buffer/texture/shader、draw submission | Rust UI | 跟随字体与设备生命周期，backend 提供标签候选和绘制数据 |
| Workspace revision、工程参数、产物发布、下游流程失效、进程管理 | Studio 工程层 | 工程锁和发布事务管理，接收 backend 编辑结果 |

原版 `ChipViewDb` 的 `shape_index`、`layer_index`、`name_index`、`net_index`、`connectivity_index`、`endpoint_shapes`、`net_guides`、`view_index` 与 `window_queries` 是 backend 数据迁移的直接清单。当前 `NativeCanvasScene` 仍在 Rust 保存 exact/overview/highlight cache、选择详情和框选集合，这些会话数据需逐项迁入 C++。原版查询层（`ecos-studio/ecos/chip-viewer/crates/chip-view-db/src/lib.rs`） · 当前 Rust 会话数据（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/native_canvas.rs`） · [DB 源几何](ECCDB_Public_Geometry_UML.zh-CN.md)

普通选择详情从会话按实体句柄解析。路由的显示名来自所属 Net；实例、Halo 及实例 Pin 的 master 与 Site 来自 Library，Row 的 Site 来自其原生引用。CXX 返回当前 geometry epoch、可读 owner 类型、可取得的 owner flags 与实际 Pin 的名称和端子／端口句柄。Net 别名来自 ECCDB 的显式 alias 记录，Selection、Probe 和 Net 搜索共用这些记录。Rust 显示返回字段。当前活动对象标为 alive，旧投影的逐条版本字段在原生几何里没有对应值。

Replay 切帧后，backend 比较前后捕获帧，派生位移或分组展开计划。CXX 采样位移轨迹，并按类型、层、Net 名、包围盒及记录次数匹配重布线改号后的记录。Rust 适配层依捕获对象模型识别同 ID 对象并整理显示组。GUI 使用返回的起点、对象组及旧对象引用，按播放进度插值和绘制。

Replay 3D 随每帧精细绘制批次建立独立 CXX 拾取数据，简化合并项没有可选对象 ID。点击时 Rust 传相机射线、当前进度、截层及显隐参数。CXX 按同一动画参数计算包围盒并比较命中距离。

## 算法归属与复用

| 能力 | ECCDB/共享原生算法 | Backend 算法与调用入口 |
|---|---|---|
| 对象增删改 | 原生业务服务维护引用、owner、连接、属性合法性和变更通知 | 编辑事务组合这些操作，产生预览、批量提交与撤销记录 |
| 基础几何 | 无状态坐标变换、相交、距离等可共享实现 | 线宽扩张/端帽、Via 阵列展开、实例 Pin/OBS 投影、显示分类 |
| 视口查询 | 提供原始对象遍历和必要通用查询 | 逐层空间索引、whole-layer 快路、候选裁剪、平移增量查询、稳定排序与去重 |
| 可见性/LOD | 提供层与原始对象属性 | 可见层/类别/context 过滤、像素尺度选级、预算与级别回退、tile 聚合 |
| 绘制准备 | 提供原始几何与真实层关系 | 三角化、primitive/vertex batch、3D extrusion/简化、标签候选和优先级 |
| 选择/吸附 | 提供对象关系与几何字段 | topmost、精确 hit-test、容差 nearest、3D ray hit、框选 Replace/Add/Toggle、有序 primary selection、尺子/编辑吸附 |
| 搜索/连接 | 精确名称、别名和 Net/Term 关系查询 | 正则/通配、Pin 名称解析、All/Bus/Group 展开、结果截断/取消、连接高亮和聚焦范围 |
| 宏编辑 | 提交实例位置/朝向/状态并维护权威关系 | Core/Halo 约束、碰撞、symmetry、对齐/间距/分布/swap/pack/array/status 计划和预览 |
| 路由显示 | 提供 Net 路由及端点 | 未布线飞线、source–sink 支路提取、显示网络分类 |
| 分析 | 提供稳定对象身份、层、DBU、连接和位置 | 报告解析与阶段归属、对象消歧、STA 路线、地图/IR 聚合、峰值定位、时钟图及子树统计 |
| Replay | 读取某个原生设计快照 | checkpoint/delta 重建、随机 seek、attempt 校验、latest-request-wins、预取、对象差分和运动范围索引 |
| 后台任务 | DB 原生读写同步和引用有效性 | 任务代际、取消、缓存预算/淘汰、失效与结果发布 |

原版视口窗口缓存最多保留 64 MiB/256 层，平移时保留仍命中的对象，仅查询新露出的最多四条区域，再归并去重。迁移时先复现此语义，再通过 test10 冷热查询数据调整预算。原版宏工具以有序选择的首个对象作为对齐参考。文字实际测量和屏幕文本碰撞依赖 egui 字体，Rust 消费 backend 的名称、标签候选与优先级后完成布局。窗口增量查询（`ecos-studio/ecos/chip-viewer/crates/chip-view-db/src/query_window.rs`） · 宏操作（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/macros/macro_ops.rs`） · 标签布局（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/labels/label_layout.rs`）

算法迁移复用现有正确实现与 fixture。普通 STA 的 `timing_route_shapes_connect` 与 Replay 的 `Shape::connects` 有跨层判据差异，目标采用同层接触或真实 Via 来源及其连接层的规则，并用分叉、跨层、断路和重叠但不同 Via 的输入验证。时钟缺失 arrival/skew 保留 unknown。IR 保留原始 solver sample、V→mV 与分层/全层聚合语义。普通 STA（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/analysis/timing.rs`） · Replay 路线解析（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/timing_route.rs`）

### 按功能拆分 Rust 与原生查询

保留已有 Rust 实现的判断依据是其输入。当一项操作只读取屏幕坐标、字体、设备、时钟、用户设置或当前展示批次时，Rust 可以独立完成。例如从已返回的路径表格折叠一行、暂停播放、移动相机、换热图颜色、重排标签，无须发起 DB 查询。涉及设计坐标、跨对象关联、空间命中、批次缺页、重新解析报告、变更一致性时，由 Rust 提交用户意图及视口参数，C++ 返回有界结果和对应身份。批次应提供完整的对象/图层/样式字段，让一帧内的像素绘制和着色可以在 Rust 完成。

几类容易产生双重状态的操作按以下方式拆分。

| 操作 | Rust 持有 | C++ backend 持有 |
|---|---|---|
| 缩放与 LOD | 输入节奏、相机和像素尺度、显示预算、过渡期间的呈现 | 据请求选取可用 LOD 与 exact/overview 批次、版本化的空间目录和缓存 |
| 时钟树与报告表格 | 面板展开、文本过滤输入、列宽、排序控件、滚动位置、屏幕行的布局 | 源报告、拓扑/子树统计、对象关联、按当前资料返回可展示数据与布局上的高亮 |
| Replay | 播放时钟、倍速、镜头与动画、GPU 资源、HUD 与签核卡片呈现 | 按 attempt/frame 准备完整的历史场景、指标、关联覆盖层及取消失效。已返回的信息可由 Rust 重复绘制 |
| 搜索与区域选择 | 正则输入、拖框像素、修饰键、弹窗、用户正在操作的控件 | 跨对象匹配、拥有稳定次序的结果和选择集、按来源合并的高亮、可定位范围 |
| 分析热图 | 色表、图例、文本格式、光标及屏幕绘制 | 发布数据来源、单位和物理格网、有效数值、峰值与坐标定位；设计或报告变更时刷新 |

具体调用方、旧算法和可复用 Rust 测试见[分域审计入口](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md)。

## Session 生命周期和请求流

Rust `chip-view-backend::DesignAuthority` 负责文件签名、三域路径和 manifest 对应权威布局的识别，GUI、CLI 共用 resolver 和 session 打开接口。manifest 的 Bus、报告等伴随数据由调用方传给对应 provider。独立 Probe 和 workspace smoke 默认调用这个 CXX session。其 Site/Master/Via 目录从 ECCDB 查询，由 Rust 输出 JSON 或文本。Probe 的物理层冷抽样经 ECCDB 空间索引执行，同时返回抽样标志与命中数。 Viewer 后台打开路径同样使用此识别逻辑，直接输入三域目录或其 design.edb 时将 tech、library、design 三个文件都纳入快照监测。显式 companion 在权威来源确定后附着。

下图记录当前只读垂直切片。目标查询将投影、空间索引和精确命中迁入 backend 模块，DB 返回原始设计对象和几何。跨 CXX 的 projection ID 按 session generation 校验，并在详情中附带 DB owner 身份。

```mermaid
sequenceDiagram
  participant UI as Rust ChipViewer
  participant FFI as CXX Bridge
  participant B as C++ Viewer Backend
  participant DB as ECCDB Database/Services

  UI->>FFI: open_binary(paths)
  FFI->>B: 创建 BackendSession
  B->>DB: Database::open(BinaryInput)
  DB-->>B: 原生 Tech/Library/Design stores + Context
  B-->>UI: bounds / geometry epoch
  UI->>FFI: query_refs(viewport, visible layers)
  FFI->>B: batch query
  B->>DB: GeometryQueryService::queryRefs
  DB-->>B: 物理层引用与宽相候选数
  B-->>UI: 拥有型 ShapeRef batch
  UI->>FFI: hit_test(point, tolerance, layers)
  FFI->>B: hit test
  B->>DB: 读取命中候选与权威几何
  DB-->>B: 源实体与 Via 定义
  B->>B: 展开当前批次并精确拾取
  B-->>UI: session projection ID / no-hit sentinel
```

普通原生画布向 CXX 提交精细视口及顶点预算，CXX 给 ECCDB 候选枚举和几何展开传递同一个取消状态。Rust 每次保留一个精细视口 worker。相机、可见性或 revision 变化时取消旧请求，随后处理新请求。切至概览或 3D、提交编辑、撤销或重做、丢弃草稿和销毁画布时也发出取消。精细结果按视口、可见性和 revision 检查后发布。空间树的首次构建仍会运行到完成，之后的请求复用已建树。大设计的同一 worker 按可见物理层与启用的逻辑层实例分配抽样配额。物理层调用 ECCDB 的有界形状抽样。逻辑层按 4×4 网格在实例索引取有限的已放置实例和其 Halo；Row 按现有 floorplan 顺序分层取样。三者沿用精细批次的投影 ID 和显示类别。CXX 去重并展开有界预览批次，Rust 在精细批次到达前与当前概览一同绘制。抽样批次沿用精细请求的视口与取消状态。

大设计的精细查询持有同一会话读锁，CXX 按请求图层顺序读取单层 ECCDB payload，随后按画布现用顺序分块转换为 RenderBatch。达到 512 个图元或 2,048 个顶点时在图元边界发布，单个大多边形保持完整。物理层批次使用实际投影的 layer 归属，Via 在各自层输出对应部件。候选数和顶点数按全视口累计。候选数包括进入展开前的索引命中，同一 Via 在多个层请求中分别计入。Rust 累积匹配当前视口、可见性和 revision 的绘制块，每帧最多合并八块并重定位顶点下标。首块替换样本并保留概览，完成消息将前缀提升为完整帧。多层重叠和选择高亮的旧新版像素对照仍开放。

正式 2D 精细查询在 CXX 会话保存最多 256 个按图层集合和版本索引的查询窗口，缓存的候选数组占用上限为 64 MiB。相同窗口共享候选，包含窗口按 DBU 包围盒过滤，小幅重叠平移只扫描暴露条带。大比例缩小和不相交窗口重新查询。Via 使用空间索引中的规范包围盒，合并结果按句柄去重并排序。ECCDB 继续根据当前图层展开实际几何。设计 revision 或 geometry epoch 变化时清除缓存，已打开的会话也各自持有缓存。

点选和 STA 按对象读取端子连接。Probe 的 Net、Instance、Pin 名称先解析 ECCDB 对象，再复用同一端点构建逻辑。逻辑查询覆盖未放置实例和无几何 IO，普通及特殊网用 Net ID 区分，Net 用途与端点类型来自各自的数据库记录。Probe 的可选全量输出持同一个会话读锁，每批最多发送 1,024 个端点。Rust 负责流式 JSON 写出，兼容记录中的 kind 取 ECCDB net use（signal、power、clock 等），另以 special_net 标出普通与特殊存储表。

Probe 的精确视口从 CXX ShapeRef 批次获得 ECCDB 规范空间索引与 DEF 扩展索引返回的候选记录数。图层精筛后的投影 ID 由 CLI 去重并计为命中。物理层冷抽样单列实际检查的记录数，达到记录预算即结束；冷数组以跨段抽取为主，已建树的小范围可用相交候选。候选数不包含 Halo／Row 等逻辑层投影或索引内部节点访问。Probe 通过已验证权威文件头报告容器版本和域 schema，使用同一 CXX 时钟扩展入口。伴随 manifest 写入计数及历史 delta 仅用于诊断，读取 delta 时只读取声明的历史文件，摆放 undo/redo 由当前 CXX 会话另外报告。

Via 详情从 ECCDB 的权威 Tech/Design Via 定义和当前放置记录分别取得属性。定义目录返回定义属性，选择详情额外返回放置朝向、top/cut/bottom mask、阵列行列与 DBU 步距。路由 Via 阵列的多层几何共用源 projection ID，Viewer 与 Probe 使用同一 CXX 详情。

Selection 和 Probe 按选中句柄向 CXX 请求路由详情。CXX 访问所属 Wire 的状态、shield net 和可选 DEF 路径记录。特殊网独立矩形、多边形和 Via 使用原始对象字段。Rust 使用存在标记呈现宽度、mask 和 style。

未布线引导线由 CXX 读取普通网连接、排除存在布线的网并合并已定位端点范围。未放置实例不参与几何展开，IO Pin Via 与矩形、多边形共同参与端点范围计算。每网以去重后端点中心的质心作为引导线中心。Rust 消费引导线批次并绘制。

普通近景 2D/3D Pin 和 OBS 由 CXX query_instance_details 从视口相交实例展开。Pin 组件保留端子对应的普通或特殊 Net ID，OBS 保留图层、变换后多边形及 flags。会话按实例 packed ID 和未裁剪源序号分配 OBS 投影句柄，按需重展开用于详情与高亮。布局编辑保持源句柄，更新坐标；会话重开时按新会话解析。2D 只有启用实例近景细节时才将实例 OBS 纳入拾取，设计本身的 blockage 一直按现有显隐参与。实例的位置和原始 Master 几何来自 ECCDB，PhysicalDesignService 执行底层变换。

默认构建中的 STA、时钟树、嵌入式 DRC、搜索及后台图元分类与引导线准备以 CXX 会话或报告接口为数据源。时钟端点返回当前会话的实例 Pin 或 IO Pin 图形标识，时钟网从 ECCDB 按名称查两类网及其连接，返回预算内去重的已放置端口与布线实体。Rust 按节点邻接关系应用高亮及相机联动。普通功耗报告目录绑定当前 CXX 几何 epoch，报告工作线程仍可返回数据，UI 只发布同 epoch 的功耗叠图。旧 DB 对应分支与 Rust 设计索引预热仅在测试或 legacy-comparison 构建编译。 Replay 完成帧为时钟报告引用建立 CXX 定位索引，随本次结果批次发布。Rust 根据当前场景版次提交点击并消费对象和范围。

普通 STA 由 Rust 收集单条路径的有序 (instance, pin) 请求，通过一次 CXX timing_endpoints 调用查询。CXX 保持输入次序和重复端点对应关系，并复用现有实例 Pin 几何与 net resolver。Rust 按单路径缓存已查询端点并过滤重复请求。Rust 继续处理 report schema、corners 和路径呈现。

Replay 的时钟分层在 CXX 从当前冻结记录的 roots 计算。Net 边增加一级，Cell arc 保持层级，多根与环路按最短层级求值。阶段统计由 CXX 按记录的有效标记和有限值计算，Rust 根据步骤显示已到达的阶段，用原顺序的有效 sink samples 绘制直方图。

## 修改、缓存和异步结果的一致性

`DatabaseContext` 已提供 `revision()`、`DatabaseChange` 和 `DatabaseObserver`，并能报告 instances、nets、shapes、owner replacement 和永久删除。后端以这些接口作为权威修改通知来源，复用 `freezeReads()`/`writeGuard()` 的原生同步边界。Observer 回调只记录失效和必要的旧对象身份/范围，耗时投影或索引重建在回调外完成。[变更接口](../service/context/DatabaseContext.h)

| 状态/身份 | 产生与作用 | 发布规则 |
|---|---|---|
| Session generation | 每次打开、重载成功交换或更换 Tech/Library 分配 | 投影 ID、查询、详情、编辑预览和 worker 结果均携带，不同会话结果丢弃 |
| DB revision | 原生服务提交后由 `DatabaseContext` 演进 | Backend 根据 change domains 和对象 ID 失效相关缓存，读取结果带观察到的 revision |
| Geometry/instance epoch | 当前存储的细粒度变更计数 | 缩小重建范围，发现 epoch 改变但缺失对应 change 记录时执行全失效 |
| Request generation | 搜索、视口或 Replay seek 的最新请求编号 | latest-request-wins，取消或过期任务可以结束但无法覆盖当前结果 |
| Report identity | 报告来源、阶段和 corner | 分析关联同时匹配设计身份和报告身份 |
| Replay attempt/frame sequence | 一次录制与精确帧身份 | 当前 scene、2D/3D、分析一次交换，同时间戳不同帧保留不同 sequence |
| Edit/staging revision | 暂存计划、preview、dirty、undo/redo 的版本 | 提交前验证预览起始 DB revision，失败保留已提交设计及可继续编辑的会话 |
| Workspace revision | Studio 工程参数和发布产物的版本 | 发布使用工程层 expected revision 与幂等 command ID |

编辑流程采用 backend 内受控写入边界。预览读取当前 DB 和暂存状态，计算新位置、碰撞和预览投影。提交时先检查 base revision，再通过原生业务服务应用变更。涉及多个对象时，backend 负责计划完整校验、失败恢复和一次结果发布。DB 内部服务若产生多个通知，backend 在事务结束前暂缓发布场景，期间按原生读写同步保护读者。提交成功后同步更新/失效命中、Pin occurrence、owner 投影目录、飞线、LOD、统计、分析定位和选择详情，再发布新版本。后台重建期间，只提交版本一致的完整结果。

Runtime cache 键由 session generation、相关源对象/epoch、查询条件与投影版本组成。精确 batch 缓存还区分 viewport、layers、category mask，LOD cache 区分层级、tile、类别和算法版本。Tech/Library 在 session 内作为固定依赖，更换它们创建新 session。持久化缓存计划按设计发布代次、DB schema、backend cache schema 和投影算法版本识别；当前内存缓存按 session 生命周期失效。当前 C++ session 缓存（`ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/chip_view_backend.cpp`）

当前实现尚未满足上述写入合同。`category_counts`、`layer_counts` 和 `CoarseOverview` 在构造时生成，`design_diagnostics` 使用 `once_flag`，`pin_ids`/`pin_keys` 按实例端子、master pin、kind、ordinal 建立映射。接入编辑前，需将这些缓存改为可失效结构，处理实例 master/PORT 替换和删除。当前只读使用保持现有生命周期。

## 现有垂直切片

原生窗口的启动和重载复用 `PreparedViewer::prepare_native`。默认 `--eccdb` 恢复自包含 v3 权威对象，三域与 LEF/DEF 可独立启动。文件监视器根据最后一次成功准备的源文件触发重载。Unix 同时比较文件的 device 与 inode，以识别大小和修改时间均相同的原子换档。UI 原子替换会话并保留相机和仍存在的图层可见性。打开失败沿用原会话。成功换入会话后重启报告加载，替换旧加载的结果通道，并清除 DRC、天线和 LVS 中仅对旧报告有效的行号。三域或 v3 直接打开和 companion 打开共用权威路径的旁置 `display.manifest`，首次打开时尚未生成也登记为可观察来源；ECC 原子发布报告目录后，监视器会采用更新。只有旁置目录变化时重启分析、地图和 STA worker，并保留设计会话、时钟树和画布。存在未保存的布局修改时延后加载。设计或 companion 变化继续通过完整会话重载绑定报告。手动重载可以重新读显式报告和统计路径。STA、Clock、选择、3D、诊断和原生类别／引导线 worker 随当前会话接线。`--manifest` 可从输出目录解析权威来源，并保留旧清单的附属报告和 Bus 关系。缺少权威来源时提示重新生成；旧 viewer 基线独立运行。

`crates/chip-view-backend` 是 ChipViewer workspace 的独立 CXX crate，并已作为 native app 依赖编译。当前能力为三文件 ECCDB binary 与原生 LEF/DEF session 打开、design bounds/geometry epoch、viewport shape-reference batch、primitive/vertex render batch、overview tile batch 和原生命中测试。`--native-backend-probe` 提供无窗口查询计时，`--native-backend-view` 用 eframe 绘制 exact batch，并在 overview zoom 使用 ECCDB overview projection。`native_backend_interaction_e2e.py` 在 Xvfb 下重放真实滚轮、拖拽和点击并检查稳定 zoom、pan center、selected ID、高亮像素、帧和 overview/exact 切换。overview 数据复用 ECCDB 原生服务，独立 Viewer sidecar/cache 尚未接入。

Rust DTO 使用拥有型向量和稳定 ID。C++ 内部 `Database`、`DatabaseContext` 和 service 指针由 session 独占管理，不能暴露 CXX 生命周期之外的 EnTT 指针、引用或 span。

Render primitive 当前携带 entity ID、layer、owner domain/ID、net/wire/source path、DrawingCategory、kind、vertex range、width、flags 和 batch epoch。placed instance 通过 ECCDB `queryInstances` 投影 bbox/halo，采用稳定 tagged ID。点选优先处理 instance bbox，避免 DIEAREA/CoreArea 吞掉 cell 选择。实例类别依据 filler flags/name 与 master type 映射 macro/stdcell/filler。

test10 全量签名首轮暴露缺口：1,281 个 Rows 投影缺失，78,404 个 Via-expanded rectangle 类别不一致。backend 增加基于 floorplan row bounds 的 layer-0 viewport projection，并用 `GeometryPayloadVia.header_index` 将展开几何映射为 Vias 类别。修复后旧、新各 984,013 primitives，old-only=0、new-only=0。点选坐标重叠 PDN shape 与 instance bbox 时，hit-test 将 DIEAREA/CoreArea 和 PDN geometry 识别为覆盖绘图，返回 instance projection ID。test10 的集成断言通过。该签名只证明当前输入的全 bounds primitive geometry/category/vertex parity，不证明所有 UI 行为相同。

构建使用以下环境变量。

- `ECCDB_SOURCE_DIR` 指向 `ecc-tools/src/database/eccdb`。未设置时，构建脚本从相邻 ecc-tools 仓库或上游检出 ecc-tools.rev 指定的提交。可用 ECC_TOOLS_REPOSITORY 指定离线仓库。
- `ECCDB_BUILD_DIR` 指向原生库构建目录。默认在 Studio 的 `ecos/chip-viewer/target/native/<提交>/build`，与锁定源码目录 source 并列。手动指定外部源码时应同时指定独立的构建目录。
- Cargo `build.rs` 用 `cxx-build` 编译 backend C++ 并链接 ECCDB core。运行时动态加载器也必须能定位 `libeccdb_core.so.1`。开发可设置 `LD_LIBRARY_PATH=$ECCDB_BUILD_DIR`。Release 打包使用相对 RUNPATH。通过 wrapper 的 `--build-only` 构建后，需在隔离环境验证打包程序可以找到动态库。

Studio 的开发脚本与打包脚本共用 `chip-viewer-eccdb.sh`，从独立检出的源码构建 `eccdb_core_shared`。Windows 使用 MinGW 与 Rust GNU 工具链，macOS 使用动态库，两者都需要随 Viewer 分发原生依赖。Linux 打包调用 `stage-chip-viewer-linux.sh`，将主库以 SONAME `libeccdb_core.so.1` 复制到 `resources/binaries/eccdb/`，同目录分发 xxHash 和 Zstd。ChipViewer RUNPATH 设为 `$ORIGIN/eccdb`，core RUNPATH 设为 `$ORIGIN`。CI 和 Release 共用 ECCDB 源码与 Boost 1.91 依赖准备，上传 AppImage 前核对完整库文件名。锁定的 Agent 依赖经 USTC 镜像构建后，Linux AppImage 和 deb 已生成。AppImage 的正常流程面板入口已启动包内 Viewer。预布局查看传入 `--eccdb`，宏编辑传入三域和命令、结果目录，Replay 传入 catalog 和进度文件。

## 持有关系

此图描述当前切片。数据所有权表给出目标 backend 模块边界，迁移时逐步替换 `GeometryQueryService` 对 DB 内部显示缓存的访问。

```mermaid
classDiagram
  class BackendSession {
    -UniquePtr~Session~ native
    +open_binary(tech, library, design)
    +summary() DesignSummary
    +query_refs(rect, layers) ShapeBatch
    +hit_test(x, y, tolerance, layers) EntityId
  }
  class NativeSession {
    -Database database
    -GeometryQueryService query
  }
  class GeometryQueryService {
    +designBounds()
    +queryRefs(rect, filter)
    +hitTest(point, tolerance, filter)
  }
  class RustViewer {
    +camera and UI state
    +GPU/software renderer
  }
  BackendSession --> NativeSession : CXX owns
  NativeSession --> GeometryQueryService : borrows DatabaseContext
  NativeSession --> Database : owns
  RustViewer --> BackendSession : invokes batch API
```

## ECCDB Binary 与 Viewer Backend 的持久化边界

CXX backend 把首屏所需的粗 Overview、图层及类别计数保存为可重建的二进制。Linux 默认使用 `$XDG_CACHE_HOME/ecos-chip-viewer` 或用户缓存目录，macOS 使用用户 Library/Caches。可用 `ECOS_CHIP_VIEWER_CACHE_DIR` 指定目录，设为空可关闭。缓存按归一化源路径选文件，并在读写时检查完整源身份。源身份包含各权威文件的设备、inode、大小、修改和状态变更时间，以及投影格式版本。首个实现支持三域和 v3；LEF/DEF 使用会话存储。源文件变化、格式不兼容、缓存损坏或目录不可写时，CXX 从 ECCDB 重建。缓存单文件上限 64 MiB，以后台写入及同目录 rename 发布。只有未发生权威编辑的会话能使用启动时的磁盘键。Probe 提供 `disk_hits`、`disk_misses`。

独立三域另存在临时目录写入三个 ECCDB 文件和已加载外部 Bus 的 `design.edb.viewer-buses.json`，再发布整个目录。v3 另存使用同名后缀附件，先无覆盖发布附件，再发布权威文件，归档发布失败时移除本次附件。v3 带附件的另存需要目标文件系统支持硬链接。Viewer／Probe 自动发现附件，显式输入优先。外部 Bus 附件属于 Viewer 来源数据。

CXX 打开现行 v3 时校验头、TOC、依赖与权威源布局。Netlist 1.2 直接保存端点 flags。核心不写 Render 或 Overview。旧布局从源文件重建。Viewer 的 Overview 网格、显示统计和缓存由 CXX 管理。

ECCDB native binary 的目标 canonical payload 包含恢复设计和跨 EDA 调用方操作所需的 Tech/Library/Design 权威实体、稳定 ID、关系、源几何与业务属性，按数据库语义、完整性和权威查询保留必要通用索引。显示投影、tile、LOD 和 render batch 归 backend cache。当前 native container format version 为 2，Tech/Library/Design schema version 分别为 12/6/19。Viewer cache 使用独立版本，并按 ECCDB 来源 revision 失效重建。

Viewer backend 管理独立、可删除重建的派生 cache。缓存按数据源和 revision、cache schema、投影算法版本校验。首轮用现有独立 Tech/Library/Design 文件测量保存和恢复。product manifest 只组织现有三域、companion 和 backend cache 引用，各自 schema 独立。DB 文件、产品入口和缓存各自版本化，具体布局由 test10 的加载、保存、首帧和查询数据决定。

当前代码有两条实际归档路径，性能记录必须标明调用入口和 payload。

| 路径 | 当前内容与版本 | 目标与验收 |
|---|---|---|
| CXX `open_binary` → `Database::open(BinaryInput)` → `BinaryDatabaseImporter` | 原生三文件，Tech 13、Library 7、Design 23 | 直接恢复到候选会话，过期版本拒绝 |
| `BinaryV3Archive` → `ChipSession` | C++、C SDK 与 Python 均写权威设计，用 `kNativeDesignOnly` 标记。已移除旧 Render／Overview 写入器与归档首帧 API | 原生恢复检查头、TOC、依赖约束与权威数据块，跳过历史显示块 |
| Backend cache archive | 原生三域和 v3 已有 CXX 粗 Overview 独立缓存格式 | 单独 cache schema 和投影算法版本，缺失/损坏/来源变化时重建，再验证视图与冷查询一致 |
| 产品入口清单 | v4 为沿用产品 v3 序列的候选 | 组织三域依赖、报告及可选 cache，明确适用格式和错误，正式 UI 入口按同源输入验收 |

ECCDB Binary v3 与 native container v2 保持现有格式。CXX backend 打开权威对象后计算 Viewer 投影、LOD、空间索引与 report binding，并通过自有、可重建 cache 管理。编辑保存使用 ECCDB 现有 DB 写入路径，不在权威格式中加入 Viewer 字段。[原生三域入口](../database/Database.cpp) · [schema](../io/binary/BinarySchema.h) · [v3 写出与恢复](../io/binary/v3/BinaryV3Archive.cpp)

### 阶段缩略图和数据库索引

Studio 阶段发布将权威 v3 写入暂存路径，再通过已打包的 `chip-viewer-native` 启动一次无窗口 PNG 请求。CXX 会话从该权威包计算 Overview，按占用格绘制 PNG。Studio 在 PNG 生成成功后发布快照与图片。独立 CLI 可通过 `PATH` 或 `ECOS_CHIP_VIEWER_BIN` 发现同一个 Viewer。旧 C SDK、C++、Rust 与 Python 的缩略图和 Overview 入口已移除。

数据库空间索引保存用于物理查询的候选 bounds 和源引用。记录使用 32 位 Tech 层号和独立的 owner 标签、ID，并从 Wire owner 取得 Wire ID，64 位 Design 配置下单条记录从 72 B 减为 48 B。Net 过滤和逐层 Via 查询沿用现有候选与编辑更新策略。生成式 Design Via 的局部 cut、金属包围盒和偏移共用同一计算，索引直接取得整组 cut 的包围盒，精确物理消费方逐个枚举。

## 外部报告、Replay 与工程发布

ECC CLI 和 Studio DEF View 从阶段输出发现权威 ECCDB。优先采用 `design.edb`，也接受唯一具有其他名称的设计文件。三域启动验证 Tech／Library／Design 头并依序传入。报告 companion 仍作为附件。只有旧投影的 DEF View 要求重新生成。

原生 DEF importer 通过 SI2 VERSION 字符串回调保存源声明。三域 Design 23 保留 DEF 源版本。v3 的 Global 1.1 延续 POD 大小和 version symbol，写实际来源；读取 1.0 时将固定版本值视为未知。Viewer Diagnostics 与 Probe 优先读取当前 CXX 会话的版本，缺省时采用显式 companion。

ECC 发布者把新的 `.gdisplay` 文件放入唯一目录并原子提交 `display.manifest`。普通 Viewer 根据设计会话的几何 epoch 拒绝编辑前发出的迟到结果，跨独立发布沿用现有报告路径及阶段合同。Replay 根据 attempt、路径清单和文件大小重开历史布局，支持单文件 v3 和登记完整的三个原生域。

正式 Replay 启动由 CXX 有界读取 catalog 并校验 schema、非空阶段和有限非负阶段时长。Rust 解码界面字段并安排准备与播放。CXX 请求队列保存一个最新前台请求和一个预取请求，前台优先。取消清空待处理项并让旧代次失效。帧请求、预取键和录制复用使用 manifest 路径、attempt 和 CXX 读取的发布身份。Unix 身份包含设备、inode、大小及纳秒修改和状态更改时间。Windows 路径使用大小及修改时间，目前仅验证 Linux 构建。打开、准备与接收结果时比较该身份；指针含 manifest 路径时校验它仍指向同一文件。首次进入阶段时，由后台打开该录制、调用 CXX 核对 Flow Step 是否可用，再随首个有效帧交付绘制用录制视图。前台发布时复查流程和录制身份，准备期间保留原阶段画面。Filler 覆盖层复用已打开录制，日志与完成指标借用同一发布身份。侧车结果按阶段和 attempt 接收。普通窗口的 clock companion 和 Replay 的历史录制共享 CXX sidecar 读取。CXX 检查目录、schema、记录宽度和数量，Rust 从相同 ClockTreeSnapshot DTO 验证兼容归档的节点索引与字符串引用。

普通 DRC 和天线通过 `load_findings` 合并外部数据与 CSV 统计。DRC 的显式报告提供规则和层计数，显式报告没有落点时从当前阶段 companion 补充定位。CXX 统一构建最终空间索引。报告记录按源顺序保留，下标同时用于 CXX 不可变空间索引和 Rust 展示 DTO。外部数据缺失或损坏时，原有可用记录及独立统计继续提供。Replay 对冻结的 DRC/天线 display 资产使用同一 CXX 记录解码，保留原始详情字段和既有阶段过滤；各窗口仍分别管理报告加载任务和可见性。

Studio 预检权威设计和分域依赖，并传入现有统计和可用报告路径。Viewer 分析 worker 按阶段解析 companion 和旁置 display 目录，CXX 根据报告类型解码数据并构建落点索引。没有报告及统计的 DRC 阶段保留布局和查询，分析侧栏显示未发布。损坏目录保留解析错误。

LVS 普通窗口通过 CXX `load_lvs` 读取 JSON／display。CXX 按故障类型和 Net 建组，保留计数、显示例子、组和全报告范围，并按组保存报告的局部矩形。画布按视口和组查询该索引，结果沿用原有绘制次序。冻结 Replay display 由 CXX 返回逐条记录、64 位原坐标、对象名称和详情，供现有动画使用。DRC 的时间轴摘要和完成帧共用已验证来源及回退顺序。时间轴只核对内嵌 DRC chunk 的记录表长度，详细记录和 Net 关联在完成帧加载。设计实体关联与报告来源验收继续按 CV-04/CV-06 跟踪。

STA 普通窗口将发现的报告来源交给 CXX `load_timing_report`。普通路径分支将每个 PORT 的范围和层交给 CXX 走线图，缺少 PORT 时以实例或走线范围回退。Backend 校验 JSON 或索引式 display 的格式、有限数值及规模，保留逐文件诊断，对跨文件路径去重、排序并计算角点统计。Rust 持有面板所需的路径与阶段 DTO。冻结 Replay 由 CXX 从同一 display 容器读取逐条记录，再由 Rust 构建 setup/hold 视图及其时间轴。普通 STA 与 Replay STA/Filler 使用相同的 CXX 连接图。普通窗口传入范围吸附的候选，返回分支图形 ID；Replay 传入带物理层的 Pin 图形，由 backend 计算吸附点和金属内正交线段。同一图用真实 Via 身份判断跨层连接，旧对照模式可沿用只有 Via 类别的规则。

普通地图与 Replay 对原始 IR 样本调用 CXX 聚合。计算使用包含全部有效节点的半开 DBU 边界、上限 32×32 的网格和共享全网色阶。已有 display 栅格以映射字节切片传给 CXX 校验，不复制输入文件；返回稀疏单元、数值范围和色阶，用于 Rust GPU／软件渲染。普通窗口和 Replay 的历史 CSV／layout 使用同一个 CXX parser。CXX 返回稠密数值和独立的矩形表、色阶及功耗定位数。普通窗口地图 worker 构建只读 R-tree，按世界坐标命中并返回行列。索引在创建时计算内部网格 pitch，处理闭合格、IR 半开格和重叠格的行列顺序。Rust 从展示数据取出命中格的数值并绘制。CXX 枚举历史 CSV 目录，返回按原顺序排列的类别、文件名、布局可用性及逐类别错误。发现时验证目录约束，读取时再次校验实际路径和大小。冻结 display 复用 Rust 清单路径解析和文件映射，向 CXX 提交有序资产元数据。CXX 校验 DBU 单位，按数据集键确定优先级，由工作区 companion 覆盖同键归档资产，并返回普通或 Replay 所需的地图分组。Replay 分层 IR 在同次加载内复用冻结资产映射，各电源网的选定栅格直接从已映射字节提交给 CXX。Rust 保留原生文件名作为选择键，并管理录制关联、预载预算和播放动画。普通窗口成功替换设计会话时，Rust 同步清除当前和上一地图键、旧地图错误及选区，由新目录重新选默认项。

Backend 分析模块接受 Studio 解析好的来源描述，加载原始报告和现有 display assets，返回 catalog、统计、错误、详情、定位 bbox 和视口覆盖层。DRC/天线维护 findings 与空间索引，LVS 维护故障组，STA 维护 corners/path、Pin/Net 解析及 source–sink 路线，Map/IR 维护原始数值、范围、采样和峰值，Clock 维护拓扑和布局关联。报告阶段归属、来源路径、unknown/missing 值和格式错误需保留原版语义。Rust 负责面板、图例、图表和当前交互呈现。原版分析加载（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/analysis/analysis_loader.rs`） · 流程分析发布（`ecos-studio/ecc/chipcompiler/replay/analysis.py`）

普通地图目录和 Replay 共享 backend `DisplayAsset`。Rust 适配层保持只读文件映射。CXX 使用同一套 `.gdisplay` 头解析验证版本、元数据和格网或记录索引的边界。目录读取只返回元数据和记录数，选中视图后由同一后端解码有效数据。普通报告与 STA 用当前会话的实际设计路径发现旁置目录，显式 companion 中的同键数据优先。Replay 使用录制清单限定的冻结产物。

普通 IR JSON 的 backend 入口 `ir_drop::load_ir` 检查文件范围和 64 MiB 限额。CXX 解码 schema、network、layer、点坐标和电压，返回 `IrNetwork`，包含共享坐标格网、各层及全层数值、采样计数和全网最大 mV。Replay 的已反序列化 View 经同一 backend 聚合。Viewer 将格网转成 `HeatmapData` 绘制，按时间进度控制显露，并保持数值与色阶。

普通 EM 通过 `map_grid::read_em_map` 从求解器的 display bbox 和 segment 返回 `MapGrid`。CXX 决定格网范围、容量、有效值和全局 extrema，Viewer 复用 `HeatmapData` 的显示与交互模型。Replay 使用原始空间记录保持线段及矩形的画面语义。

RCX 普通地图调用 `BackendSession::read_rcx_map`，持有会话读锁完成 display 解码、Net alias 解析、几何收集以及与每条电容记录的格网关联。同一 Net 在一次请求内仅收集一次几何。Replay 使用历史会话已有的批量解析能力，多个 corner 共享路由几何。

Replay DRC 的 CXX 标记索引以报告视图为单位构建，由冻结层目录解析关联层。2D 传世界视口，3D 传各标记平面对应的世界视口。两种投影都把选中项和扫描层交给 CXX。Replay 常规 2D 的可见几何由 CXX 分绘制组批量返回，电源条带在信号布线之后绘制。Rust 在屏幕空间按实际线宽给亚像素电源线着色。DRC 扫描的截断继续优先保留电源网。路由观察索引按帧组织分区、逐层拥塞和热点中心，索引返回按绘制顺序排列的候选下标。2D 提交画布世界范围。3D 将相机视野投到地面和当前拥塞层，使用同一索引查询分区及拥塞。相机视野跨平面地平线时使用全帧候选。3D 热点复用同帧的有界采样。普通 3D 由 Rust 组合 CXX Overview tile 和有界高亮批次，精确高亮先提交以保留共面的显示。精细 3D 视口即使未到显示全部 Pin 的缩放阈值，CXX 也可按所选或高亮的实例 Pin 句柄展开几何。普通未布线引导线按设计 revision 与几何 epoch 缓存在 CXX 会话内，Rust 通过当前视口、Net 类别和全局分类计数接口消费结果。

Replay RCX 通过 backend `RcxGeometry` 发布跨 corner 的共享 Net 几何、缺失计数和定位范围。两种历史会话都在 CXX 返回实际几何和合并 bbox，Rust Viewer 用当前报告项及时间进度绘制对应的共享批次。

Replay 的 STA 数据路径使用每层包围盒查询 CXX 索引，保留跨层路径影响和播放次序。RCX 将共享 Net 几何转成按层描边并在 CXX 树中筛选。

Replay 3D 布线热点由 CXX 按标高裁剪，保持整帧抽样索引和脉冲次序。EM、LVS、天线与功耗报告的已解析范围用 CXX 空间树在当前平面筛选。Rust 保持相机计算、动画和描边像素余量。

Replay IR 用同一 CXX 地图索引筛选各网络、各层上已揭幕的格网单元。原始 mV 的峰值和全图揭幕顺序在载入时计算。2D 视口与 3D 底平面使用同一查询，Rust 执行色阶映射、图例、交叉淡入和绘制。

Replay 热图与普通地图共用 CXX 地图索引。该索引以完整单元几何查询视口，点击候选继续遵循半开边界和不规则网格外沿规则。Replay 加载时把索引计入预加载预算，Rust 只对当前绘制单元执行混色和形变。

Replay 维护独立历史场景。Backend 读取 catalog、attempt、manifest 和 checkpoint/delta，按 frame sequence 重建，并为同一帧提供 2D/3D、地图、时序、时钟及日志/汇总数据。`shared_geometry`、`physical_bounds`、`report_only` 阶段的能力分别返回。普通设计查询、Replay STA、RCX、时钟和 3D 元数据通过对应 backend session 复用已打开的原生对象，迁移现有 worker 内部重复 `ChipViewDb::open` 的调用。当前工作设计的编辑状态与历史 seek 分别持有。 ECC 的录制发布在前后数据库快照之间保留实际 iRT 中间帧，Studio 从正式 attempt 生成含精确 sequence 的路由时间轴节点。iRT 在详细布线的已有正常迭代采样点，汇合 worker 后将分区矩形及 dirty 状态转为 `route_region`，释放分区表后按既有节奏发布走线、违规及观察层。完成帧沿用权威设计。EM 报告层从冻结设计的 CXX 层目录解析，3D 使用该物理层投影；STA 点击使用 CXX 路由解析返回的实际线段和 Pin 区域合并取景范围。当前 Replay 的正式 Recording 在 CXX 校验 sequence、时间和 checkpoint，并复用不可变 checkpoint 索引。CXX 负责 delta 文件读入与 gzip 解码、决定恢复区间、验证并计算平移、调度变更应用及缓存淘汰。Rust FFI 层反序列化字节并持有 Arc 共享对象及渲染 Scene，避免全量跨语言复制。旧 gzip 帧和日志经 CXX zlib 解码，忽略 CRC 值。解码仍须读到完整 trailer，帧与日志分别保留 256 MiB 和 64 MiB 上限，日志保留加载取消。Recording 校验登记路径及文件大小，CXX 读取 current pointer 并验证状态和 attempt，loader 与界面在发布前复用该校验。Replay 2D 和 DRC Review 用 CXX R-tree 查询运动前后联合范围，2D 视口候选以 floorplan 与电源背景、摆放、约束、信号布线和标记的顺序返回，同组保持捕获对象键顺序，Rust 用返回的局部下标取共享渲染对象。2D 空间索引保存每个对象的扫掠范围及可选标记，点击时按候选从 Rust 借用当前展示范围和捕获尺寸，以捕获面积精确排序。3D 构建向 CXX 提交本帧对象及状态，CXX 筛选可绘制对象、合并活动层区间、按实体、动画和背景分配精细绘制预算并合并溢出 tile。Rust 维护相机、展示范围、材质和 GPU 批次。3D 点击向本帧的 CXX 拾取数据提交相机射线和当前显示参数，由 CXX 计算可见对象的插值包围盒，将上界裁到当前截层后返回最近对象。后台在预取命中或重建完成后，经 CXX 校验 step、attempt、sequence 与资源构成，前台安装前再校验，并保证只更新分析时仍显示该版本的几何。CXX 为帧内路由观察快照计算分层指标、统计和有界热点采样，供两个视图共同使用。独立 Replay 分析 JSON 经 CXX 读取和验证紧凑引用，Rust FFI 解码共享 schema。STA 按 corner 归并及 setup/hold、slack 稳定排序由 CXX 返回来源组和路径顺序。Rust 组装原报告对象和播放视图，目录规划沿用相同角点名。目录、冻结视图与内嵌回退共用 CXX 阶段规则。EM、RCX 和功耗实例名消费 CXX 索引式 display 解码，功耗数值和范围按录制记录顺序返回。帧分析只将报告涉及的对象送入 CXX 名称索引，后端返回定位结果及缺失计数。报告准备阶段调用 CXX 汇总位置、矩形和路径端点的取景范围及有效记录的数值范围，Rust 按当前选中行消费已准备的范围。DRC 依据同批已解析矩形构建标记索引。功耗色阶与峰值、RCX 各角点的电容范围都在准备阶段计算。IR provider 复用一次冻结地图目录读取，每个网络独立组装，错误随对应视图返回。原生和旧录制的共享 checkpoint 使用 CXX 对象批次，包含坐标、层、Pin、线段和可选属性。CXX 内部仍沿用录制端及旧兼容投影以保留原始对象键。CXX 恢复会话拥有最近成功恢复的对象表，复核 attempt 和取消后原子替换。Rust 负责共享 schema 反序列化、worker 调度及前台显示，显示快照用 Arc 共享表和对象，DRC 2D 分层审阅从 CXX 取当前视口和物理层的有限绘制批次。常规 Replay 2D 通过 CXX `ReplaySpatialIndex::visit_paint` 借用按绘制顺序排列的几何切片。切片含对象下标、DBU 包围盒、线段端点及线宽。整图顺序遍历，局部视口查询扫掠范围的空间树。CXX 按专用观察层和轨道线条件过滤。Rust 处理坐标变换、颜色、Via 像素覆盖和动画，静态与动画几何取自同一批次。常规 3D 的视口交接和部分 sidecar 仍开放。Replay 帧准备（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/loader.rs`） · 历史共享几何展开（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/shared_scene.rs`）

宏工具栏和快捷键将有序选择的 DBU 矩形、暂存标记、Core/Die 与网格定义提交给 CXX 规划器。宏工具的移动、间距、对齐、方向变换及编排由 CXX 返回目标矩形、DEF 朝向与跳过原因，Rust 用选择下标恢复实例身份并提交现有 CXX/ECCDB 批量事务。居中使用包围盒中心，对齐可用首个选中且可操作的宏作参考，吸附保持原入口的整数舍入规则。方向变换以 master symmetry 校验目标朝向，按单宏或组包围盒中心定位。Swap 交换中心并保留当前朝向及其摆放尺寸。宏画布拖动将起始矩形与指针 DBU 增量交给 CXX。CXX 按组包围盒吸附，已摆放组可夹紧到 Core，包含暂存宏时须拖入 Core 才能提交。Rust 在手势开始时捕获 CXX 会话和 revision。目标变化后用同会话的只读校验生成预览结果，CXX 在正式提交时复用尺寸、边界、组内和静止实例碰撞规则，并在写锁下复核 revision。Rust 显示预览并处理手势、取消与释放，暂存画布的槽位、保存位置矩形和标准单元面积占位投影由 CXX 计算。打开、重载与 Sync 在后台调用 CXX 读取 Studio schema 1 暂存清单。CXX 转交有类型的配置，Rust 按清单顺序组装初始槽位，交给 CXX 会话。预览和写锁内的提交使用 CXX 当前槽位，和 ECCDB 的实际摆放一起校验。CXX 会话事务记录暂存位置和朝向，应用、撤销、重做与丢弃推进会话 revision。仅改变暂存时，ECCDB 的设计 revision 保持原值。Rust 读取当前可见的槽位，用于绘制和保持选中对象。标准单元占位只用于显示。 三域、Binary v3 及直接打开由 CXX 从 ECCDB 查询宏目录，以及未放置的非宏实例数量和 master 面积。Studio 原生编辑传工作区 Tcl 坐标，旧清单仍可为历史工作流提供既有聚合值。Studio 工程保存提交 Tcl 和宏参数，阶段 ECCDB 文件可继续保留发布前的位置。从 Pre Floorplan 保存时登记下一步的手工宏位置，从已成功 Macro Placement 保存时确认该阶段的已发布宏位置。编辑入口将工作区 Tcl 的微米坐标随暂存数据交给 CXX。CXX 以原生 DBU 换算，使用工作区已保存的位置和朝向初始化对应宏，旧暂存清单的 DBU 位置只补齐未放置的宏。初始化校验批次并作为撤销和丢弃的基线。保存获工程确认时 Studio 刷新来源文件，后续重载在后台准备新会话。

独立打开时，backend 提交至持有的 ECCDB，并调用 DB 原生归档保存。独立三域保存生成的目录可用 `--eccdb <目录>` 直接重开，入口展开三个原生域并使用同一 CXX 会话；单文件继续走归档读取。Studio 模式下，backend 仍管理编辑与预览，工程层负责锁、expected workspace revision、幂等 command ID、`macro.placements`/Tcl 发布和下游阶段失效。现有 CLI staging 保存主要提交工程参数和 Tcl，legacy RPC 保存还核对 DEF/IDB/GDS/geometry 产物。因此验收分别检查 DB 保存重开和工程发布完成，并覆盖旧 workspace revision 的冲突与失败恢复。Studio 两条编辑/保存路径（`ecos-studio/ecos/gui/apps/desktop-electron/electron/services/chipViewerService.ts`） · 工程提交边界（`ecos-studio/ecc/chipcompiler/cli/command_handlers/macro.py`）

Studio 原生宏编辑的 Sync 命令经既有窗口通道发给宿主。宿主比对解析前后的 workspace revision，并返回已发布 ECCDB 路径、可选 companion 和本次专用宏位置文件。Viewer 后台打开新 CXX 会话并核对来源与 staging，成功后才切换并保存同步编号。同步失败或用户停止等待时，已有会话、草稿和已采用编号保留。后续保存携带当前会话的编号，宿主查该编号对应的 workspace revision，再交 ECC CLI 校验。新的候选响应在保存前独立记录，成功提交会清理已过期的候选。

C／Python 事务回滚快照复用 v3 的权威对象序列化，保留报告 pack 与显式配置的基础瓦片大小，跳过生成 Viewer Render 和 Overview。回滚后旧兼容查询仍可按需重建派生瓦片。

## 主 Viewer 接线合同

三域 native 文件可通过主窗口的 `--native-canvas-binary TECH LIBRARY DESIGN` 交给 CXX。同一入口执行 CXX 目录准备、视口几何与重载，只需传三域路径。workspace 快照使用 ECCDB 既有写入配置。Viewer backend 独立管理投影 cache，Studio 显式传递现有三域及 geometry companion。

完整 routed test10 的三域写出和 C++ 恢复验证已通过。下一步以现有三域文件作为权威输入基线，CXX backend 持有恢复后的设计并独立构建 Viewer 投影。产品清单、缓存文件和启用默认原生入口分别由主计划 CV-01、CV-02 和 CV-07 跟踪。

普通 2D 的精细批次和 Overview 均由 CXX 提供，再交给 Rust 的 egui Painter。GPU 以 WGPU 提交，Software／EguiOnly 以 Glow 提交；WGPU 初始化失败复用既有的 EguiOnly 重启路径。关闭窗口先发 CXX 查询取消，再释放 Glow 资源。

原生 2D 画布从 CXX `DesignSummary` 取得设计范围和 DBU。Rust 复用该范围初始化相机和网格，以同一个 DBU 值绘制坐标尺、比例尺与测量读数。Pin 搜索也已移除启动目录，搜索 worker 在只读 session 上提交有界查询。

普通标尺将锚点、指针 DBU、屏幕容差换算值及可见性传给 CXX。精细视口就绪时，后端从 ECCDB 枚举邻域基础矩形，并使用同视口已经绘制的实例 Pin／OBS 投影选择最近的正交边。当前地图选区也参与比较。Rust 管理点击、正交折线和单位显示。

Rust 用 `grid_catalog` 的源 ID、关联层和步长选择需要绘制的 TRACKS 与 GCELLGRID，并提交视口。`Session::query_grid_lines` 从当前 ECCDB Floorplan 定义展开网格，以设计范围裁剪，按可见序号均匀抽样，每组至多返回 4096 条 DBU 线段。返回线段带源 ID，Rust 依此选择描边样式并变换到屏幕坐标。

现有 `ChipViewBackend` 面向不可变快照，要求 `shapes()`/`owners()` 全量切片，`ChipViewDb::build` 据此构造图层和 ShapeId 索引。默认 Viewer 的 `PreparedViewer` 和 `LoadedViewer` 持有原生 session，旧 DB 字段只编入测试和显式对照构建。旧 CPU 场景 worker 收到首个对照请求才启动。普通窗口和 Replay 共用 CXX 时钟拓扑计算。Rust 将既有时钟报告记录转成局部节点、边和根的批次，CXX 返回父子邻接、深度、环状态和子树统计。Rust 持有屏幕图、文本搜索索引和当前选择。

普通 `--eccdb`、三域、LEF/DEF、manifest companion 均通过 native session。当前 CXX 提供 category-filtered exact render/hit-test、详情、Instance/Net/Pin 按需搜索、连接查询、marquee 和分类粗粒度 overview。`U0/A` 的实例 Pin 高亮、关联 Net 和联合范围聚焦已有小型 GUI 回放记录。原生 2D 的 All、Group 和 Shape ID 已接线。Bus、3D/部分覆盖和宏编辑已接原生会话。完整 owner-local attributes、Replay frame session、旧清单兼容以及剩余分析与编辑能力继续按主计划迁移。接口存在、生产入口调用和交互验收分别由主计划维护。

普通 `ChipViewerApp` 三域、LEF/DEF 和 v3 使用同一个 CXX 会话。CXX 从 Tech 读取物理层目录与规则摘要，从 Design 取得 TRACKS、GCELLGRID 和逐层计数。面积以 64 位 DBU² 贯穿 CXX 与 Rust，cut enclosure 按所属侧和声明顺序返回。Rust 根据当前层重算主题样式和可见性。普通 exact 视图按当前相机将 CXX 返回的布线宽度和两端延伸量从 DBU 换算成屏幕坐标，并将投影后的凹多边形轮廓转成绘制网格。普通矩形通过共享绘制规则选择填充、图案、尺寸下限和边框。对象范围、层和命中继续按同一 CXX 设计会话查询。历史混合输入的 XTest 已覆盖多层 TRACKS、X/Y GCELLGRID、缩放和隐藏／恢复。新的正式入口需要重复这些操作并记录单会话 trace。

### 原生名称查询接线

主窗口的 Instance、Pin 和 Net 通过 CXX 会话执行有界请求。Instance 查询匹配名称后读取放置状态，并返回实例及 Halo 的投影句柄。Locate 和 trace 按返回句柄读取范围。主计划 CV-03 继续跟踪其余模式和正式产品入口。

原生 Diagnostics 从 CXX `DesignSummary` 读取 DBU 和各实体计数。`via definitions` 对应 Tech 库的 Via 定义，Design 域的 DEF Via 单独显示。第一次打开弹窗时，CXX session 扫描实例端子和顶层逻辑端子，以 `(端子, Net)` 为单位计算连接数，并缓存设计名称、制造网格、Group 数和连接数。缓存属于当前只读会话，重载的 CXX session 独立计算。后续接通原生编辑时，改变诊断数据的提交须使缓存随 revision 失效。Rust 显示摘要和仍由 Viewer 与旧快照提供的 memory/cache/delta 统计。模块级 bus 由 CV-03 继续承接。

native canvas 也使用 CXX entity/detail 和 render batch 绘制搜索、selection 和 clock-tree layout highlight。Clock-tree 的拓扑及时序仍来自当前 sidecar，backend 通过 Net 搜索和实例 Pin 搜索解析布局句柄及范围，Rust 保留图中选择、父子角色和节点 marker。存在 clock-tree layout highlight 时使用 exact batch。paint 阶段跳过 legacy ShapeId overlay，避免 CXX ID 被旧表中的相同整数意外命中。

Net 查询由 Rust worker 提供编译后的匹配条件和任务取消检查。CXX session 应用搜索上限，为匹配 Net 查找可高亮的路由及 standalone geometry 句柄。Rust 用当前会话的查询结果处理高亮、详情和相机 Locate。搜索 worker 发布前检查任务代际，重载时取消搜索。行为和性能验收见 UC-04a、UC-07。

Xvfb 集成 harness 的 `--main-manifest` 模式启动普通 ChipViewerApp，并附加同一用户传入的 LEF/DEF backend session，实际回放 zoom/pan/selection。部分早期小设计输入用于主 app 接线路径验证，严格语义 parity 使用同源 fixture。主计划分别跟踪投影签名、交互和视觉一致性。

混合入口打开旧 v3 时校验 CSR 范围和 pin 索引。旧快照的 `ConnectivityMetadata` 字符串记录由该快照的首次连接查询展开并缓存，供旧搜索、详情和 Replay 消费。原生 Diagnostics 读取 CXX 聚合值，启动原生画布无需展开旧连接记录。

CXX 在会话内按需维护 Halo 和 Row 的逻辑层空间索引。Halo 使用扩张后的实例范围，Row 使用所在 Site 和阵列得到的范围。精细绘制、渐进样本、Probe、点选及框选复用该索引。布局改版后重建有关索引，并保留同一会话的投影句柄。录制端和原生 Replay 的共享快照恢复复用 C++ ReplayGeometry。录制写既有 JSON，Viewer CXX 逐条生成帧记录，沿用同一历史对象键。Slot、Fill 和多边形 blockage 的帧记录保存原始投影坐标，2D 使用多边形顶点，3D Fill 使用 LOD 盒。DEF Slot、独立及混合 Polygon Fill、Via Fill 从 floorplan 扩展和 Fill owner 按需投影。CXX 会话按 revision 保存派生索引，复用矩形、多边形和 Via 展开。三域 Design 18 归档原始权威组件；v3 Floorplan chunk 1.1 保存混合 Fill 多边形，保留 1.0 读取路径。

原生 Selection 在点选变化时通过 CXX session 读取实体详情及连接。普通 3D 以视图的细节条件查询 PORT/OBS 候选，Rust 传入相机射线和截层后的显示范围，CXX 返回最近命中。布线、Net 与 IO Pin 的逻辑 Via 通过原始句柄解析 Tech 或 Design 定义。实例 Pin 汇总通过 occurrence 读取 Via 定义。单个子图元的详情请求同时索取每颗 Via 生成的矩形和多边形范围，CXX 由命中的批次下标找到来源。Rust 呈现固定或生成类型、层、生成参数和布线数组。Net 查询直接读取端子范围长度，只生成面板要展示的明细。Instance/Halo 扫描所属端子，Pin 读取端子自己的普通网及特殊网关系。Rust 缓存当前选择的显示结果，会话替换时丢弃。今后原生编辑更新连接时按提交 revision 刷新当前详情。

Selection 连接行显示会话内 Net ID 对应的可切换高亮。Rust 用该 ID 对 CXX exact 绘制批次着色，尊重视口和可见性，并保留独立的点选和搜索状态。粗略 Overview 在聚合批次上绘制高亮。CXX 使用局部视口、可见层、类别及选择句柄或 Net 查找投影，普通视图为该批次设 4096 图元预算。缓存键包含视口、可见性、句柄、连接 Net 和 revision。

普通 Canvas 区域选择由 Rust 管理拖动预览，CXX 在释放后按 DBU 矩形查询现有空间索引，并在当前 Session 保存 primary、area IDs、Replace/Add/Toggle/Clear 结果、截断状态和 revision。原生几何先限制候选，再验证可见层、类别及精确相交，Instance/Halo/Row 返回对应的布局投影句柄。Rust 读取版本化选择快照，维护 Selection 面板内容并给视口批次着色。宏编辑使用另一份 CXX staging 状态，框选命中按已摆放、暂存及名称稳定排序，工具栏继续以编辑选择的首项作为对齐参考。

## 几何服务的归属

二维原生标签根据当前 `RenderBatch` 的锚点、可见层和屏幕尺寸筛选候选。CXX 批量解析名称、类别和 owner，按当前几何 epoch 检查批次。Rust 复用已有标签排版、字体和冲突规则。当前每批查询最多 4,096 项，静止视口跨帧复用候选的策略待实现。

较细层级的 Overview 由同一 CXX session 使用 ECCDB 规范几何的空间索引，逐个投影视口内的类别、Via 分层范围和占用格。请求受 tile 数量上限限制，放大到能够使用细层级时才做视口聚合。CXX 粗摘要另按图层和类别统计每个投影的首个 tile，Rust 在生成精细批次前检查视口内可见投影是否超过绘制预算。过密时复用粗层级并暂缓自动 hover。大型设计的精细 2D 批次在后台请求，Rust 持有一个在途请求并按视口、可见性和 revision 校验结果。待处理期间绘制粗摘要。索引仍由现有 ECCDB 只读查询目录提供。CXX 的粗 tile DTO 按升序返回层 ID、占用和形状计数。Rust 用每层密度调节 alpha，在粗格中按图层 ID 合成所有可见图层，每格只提交一种合成颜色。三域 Design 的全量 Wire 独立校验最多用八线程，完成校验后发布会话。

当前 CXX backend 从自己的索引取 Shape 候选，通过 ECCDB 读取几何代次和实例范围，Viewer exact geometry batch 与 hit-test 在 backend 的 `geometry_projection.*` 按需计算。该投影读取 ECCDB canonical Design/Tech/Library 记录，并保留 Segment 端帽、Route 属性、Via 阵列层展开、Rect/Polygon/Point、owner/source-path 元数据。`PinProjection` 同样在 backend 直接消费 `PhysicalDesignService` 回调。普通 2D/3D、点击详情、STA、时钟和未布线引导线共用 backend 计算结果；ECCDB 原有 payload/occurrence API 供兼容调用保留。投影目前从原 ECCDB payload 算法迁入，后续以旧新字段和画面复核收敛共同几何基础。Overview 由 CXX 实现。Overview 使用 backend 的 layer/category 占用缓存，以保留跨 tile large shape 的计数和显示。`Session::summary()` 会惰性构建该缓存后提供精确 projection/category/layer count；大设计按 Wire 动态分配批次，每个 worker 持有独立的 tile／layer／category 累积器。汇总合并整数计数、包络与 occupancy 位图。小设计串行累积。直接改走 ECCDB 原生 viewport tile 查询曾把 test10 首屏推至约 73 s，且 Overview 只统计 47,118,047 个 shape（backend 完整计数为 76,956,232），此分支已撤回。其余旧 geometry API 按方法梳理用途。复核入口包括 ECCDB 实例查询、`adapters/imj/` 以及 Studio 的 CXX backend。

未布线引导线由 backend 读取 Net 连接及实际端口范围，返回端点中心、Hub、联合范围和网的显示类别。原生画布的后台任务持有当前会话，发布本次准备的引导线与统计。Rust 应用视口、显示开关和画面绘制预算。权威几何和引导线分别记录，侧栏总数同时计入两者。

| 现有能力 | ECCDB 最小合同 | ChipViewer backend 合同 |
|---|---|---|
| 实体、范围、连接、坐标变换 | 读取 canonical wire、via definition、master pin 局部几何、instance placement 和 layer，提供关系与必要通用索引 | 计算显示投影和 bbox，分配会话内高亮及命中句柄 |
| `GeometryQueryService` 空间查询、层前缀 | 为 EDA 消费者保留确需的原生查询合同，将显示专用能力迁出 DesignStore | 管理投影空间树、命中优先级、类别统计、全部 LOD、预热和取消 |
| 物理展开及批次适配 | 提供原始几何、实例变换和物理 Via 遍历。旧 Payload／Occurrence 批次已经退役 | backend `geometry_projection.*` 展开 Segment、Via、Rect、Polygon、Point，`geometry_hit_test.cpp` 执行交互拾取，`pin_projection.*` 消费放置后物理回调并维护投影缓存 |
| 权威编辑 | Instance、Routing、Fill 等业务入口负责源数据校验、修改和变更通知 | 管宏暂存、事务、撤销/重做、碰撞、预览、选择与派生缓存失效，承接交互 journal |
| 权威归档和 Viewer 产物 | 保存与恢复三域设计数据，按 ECCDB container/schema 校验 | 可重建的投影、LOD 和 cache 由 backend 单独存取，按来源、revision 和投影算法版本校验 |

按 CV-01 至 CV-07 替换 Viewer 消费者。精确查询或编辑服务有其他调用方时，保留其所需的通用合同。删除 demo 专用 API 和旧 Viewer 派生序列化前，先列出引用，验证 C++ API、C bindings、Studio 构建及相应 headless 用例。

Netlist 保存逻辑端子连接及 Net 元数据。Routing 保存 Wire 与唯一的 Wire 到 Net 归属，并维护可重建反查。`ConnectivityService::deleteNet` 统一处理连接、Wire、独立 SPECIALNET 几何、Guide 和 Track Assignment。几何门面可直接读取现有 `DesignRegistry` 的几何 registry、锁和 epoch，Wire 查询继续经 Routing。Wire 公开可写引用与跨格式顺序的已复现问题见 [存储审计](ChipViewer_Audit_Storage.zh-CN.md#几何服务与-netwire-的调用审计2026-12-10)。

ECCDB 从源记录计算范围，三域均已退役 EnTT GeometryBounds。Viewer 使用核心实例索引，视口拟合的 DIEAREA 与 core/row 回退策略由 backend 执行。逐层 Via 物理范围由 Routing 提供，CXX 在会话索引中按层合并范围。Viewer Shape 分层目录、R-tree 及抽样由 CXX 会话持有，普通画布、拾取、LOD 细化和 Probe 共用该实例。`DesignGeometrySpatialIndex` 实现位于 CXX backend，通过 ECCDB geometry epoch 发现变化后按需重建。MetalFill 直接枚举物理源记录并建立工具自己的按层障碍物索引。DesignStore 已去除 Shape 索引及其编辑更新链。实例 R-tree 继续服务天线修复的摆放碰撞查询。[迁移边界](ChipViewer_Audit_Storage.zh-CN.md#viewer-几何索引迁移边界)

Studio 的 Linux CI 和打包直接构建 `eccdb_core_shared`。CXX 链接和打包均取 `libeccdb_core.so.1`，打包脚本按 SONAME 复制依赖并设置相对 RPATH。ECCDB SDK 已移除 `EccDB::viewer`，`db.model()` 和 Python 技术层描述在 `py_eccdb` 中组装。旧 SDK 的逐层 Shape 查询、投影批次、Python occurrence 与图形编辑门面已退役。实例范围查询、放置、原生工具几何修改和核心归档继续可用。

公共几何值和多边形算法位于 `storage/common`，Library Port/OBS 和 Tech Via 定义持有自身轮廓。Design 的边界、Pin、Fill、Blockage、Guide 和独立 SPECIALNET 几何均由所属对象持有。CXX 分别读取这些源值和紧凑 Wire，历史几何池仅存在于旧档解码。点集包围盒使用 `pointBounds`，DEF 八向变换使用宽坐标 `orientCoordinates`。路由、Block Pin、物理服务和 Viewer 共用变换规则。Master 放置另含尺寸及原点修正。生成式 Design Via 的尺寸与偏移已收敛，阶段缩略图由 CXX backend 生成。[公共几何 UML](ECCDB_Public_Geometry_UML.zh-CN.md)

### 现有反向耦合与迁移落点

| 现有代码 | 当前耦合 | 迁移落点与验证 |
|---|---|---|
| 空间索引 | Store 持有实例索引，CXX 会话持有 Shape 索引 | 实例碰撞由天线修复消费。Viewer 的 Shape 查询和索引失效由会话管理 |
| `DesignRegistry::markInstanceChanged` | Registry 直接调用 instance index | DB 发布 instance 变更，backend 更新实例/Pin/OBS 投影与索引 |
| 几何修改通知 | 原始写入推进几何代次，并发布原有 change event | CXX 查询索引按代次失效，Viewer 缓存依旧由会话管理 |
| 编辑历史 | ECCDB 提供业务修改和变更通知 | 宏摆放由 CXX 管理逐步 undo/redo。Wire 线段及 Via 平移保留首次修改的源值，支持整批 Discard 和保存；校验源句柄、revision、保护状态与坐标范围 |
| `AntennaRepairEccdb` | 原生天线修复直接查 instance index | 保留原生算法可独立创建的空间查询对象，测试邻居结果与修复行为 |
| `MetalFillEccdb`、`DefCutEccdb`、`DefFlattenEccdb` | 使用 FillService 和 Routing 的 owner 写入口 | G5 定向覆盖删除、替换和归档，真实工具留给集中验收 |

[DesignStore](../storage/design/DesignStore.h) · [RoutingService](../service/routing/RoutingService.cpp) · [FillService](../service/fill/FillService.cpp)

### CXX 调用合同

UI 提交用户意图和显示参数，backend 返回有界拥有型结果。目标接口组包括 session 打开/关闭/重载、视口 2D/3D/LOD 查询、搜索/选择/详情、编辑 plan/preview/apply/undo/redo/save/discard、analysis attach/query/detail、Replay open/seek/prefetch/query。请求携带对应的 session/request generation 和 base revision，结果包含版本、状态、必要的绘制 batch、详情或影响范围。批量提交和查询采用一次跨界调用处理一组对象。

当前 `NameMatcher`/`PinMatcher` 由 CXX 回调 Rust 匹配名称。后续迁移搜索算法时保留原版正则和转义语义，使用批量协议或 backend 原生匹配，性能验收记录跨界调用次数。当前 CXX header 已为 Replay 提供只读的 Binary v3 布局元数据入口，供 3D 和 DRC 层扫描复用。冻结 v3 的 RCX/STA/Filler 时钟设计关联复用 Recording 验证后的 ECCDB session。时钟包和内嵌 DRC 使用单独的按需 chunk 查询，无需构造旧设计 DB。正式 Replay 帧恢复、主要分析 provider、宏编辑及保存均已有 CXX 会话入口，具体未接行为和待验条件沿各审计编号维护。CXX interface（`ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/chip_view_backend.h`）

## 后续扩展顺序

1. 先建立 backend-owned 空间/LOD/render cache 的 revision 失效，处理统计、diagnostics、Pin ID 和 owner replacement，覆盖 cold/warm、取消与全失效重建。
2. 以原生输入打通单会话普通启动与重载，逐个替换侧栏、3D、分析和 Replay 内部重复打开旧 `ChipViewDb` 的调用。格式版本沿现有序列演进。
3. 补齐搜索与有序选择。普通 Canvas selection 所有权已迁至 CXX Session，Instance/Net/Pin、连接详情、框选和粗 overview 已有 CXX 接口。Bus/Group/All 已接搜索和 Locate，继续验证选择过滤、隐藏类别、重载失效及新旧 GUI parity。
4. 迁移 3D、标签候选、backend 分析加载、编辑 transaction 与 Offline Replay frame access。Rust 保留 UI、相机/动画、字体与 overlay presentation，Studio 保留工程发布事务。
5. 整批功能及产品接线实现后，集中运行真实 headless Rust GUI/XTest 操作，逐张检查关键截图并按功能登记旧新 parity。全功能迁移后，在最大设计 release build 上执行至少五轮新旧性能比较，报告 median/p95、阶段耗时和 RSS。
6. 对应消费者完成新路径、workspace/build/package 验证后，再删除旧 reader、full shape/owner 索引和旧编辑 transport。

## 当前限制

- `open_binary` 接收 ECCDB 三域原生 binary，`open_snapshot` 使用现有 ECCDB reader，`open_lef_def` 直接导入权威文本。旧清单可作为权威设计的附属来源。只含旧投影的清单缺少可无损恢复的设计，默认产品构建提示重新生成，迁移工具继续单列。
- 粗概览与细视口概览都以 CXX 投影为来源。粗摘要将实例、Halo 和 Row 的矩形填入逻辑层占用格。细概览使用实例及 floorplan 投影索引，并合并与视口相交的 DEF Slot 和 Fill。形状依类别统计，物理层 Via Fill 保持各自的层。
- CXX `DefFloorplanProjection` 直接消费统一的 `DesignFillId`。Rect、Polygon 及 Via 展开的各层轮廓进入 Fill 类别，选区通过同一 owner domain 返回源 Fill ID。Via 名称及分层 MASK 从定义和 Fill 条款读取。Wire 的坐标修改与 Discard 调用 Routing Store 的批量坐标接口，由 Store 发布 geometry epoch。

- 当前 render batch 已返回 segments、rectangles、polygons、points 的 primitive/vertex DTO。Via 在 ECCDB payload service 中展开成 layer geometry，backend 按 payload header 标记为 Vias。Session 在 open 时缓存 32 项 category counts。主 2D exact query、hit-test 和粗 overview 在 CXX 端应用 category mask，细层级 overview 仍访问 DB。route attributes、完整 layer/catalog UI parity 和编辑后更新继续按主计划验收。
- 普通主 app 的权威设计入口使用 CXX session。远缩放从 backend 获取带 layer occupancy 的 overview。Rust 对所有可见层使用按层密度调节的透明度，按层 ID 将各 cell 的颜色合成为单次 painter 绘制。test10 的青、红、橙分布已通过真实窗口复核，细部纹理仍与原版不同。overview 最多返回 4,096 个 tile，构建完整粗 summary 仍扫描全设计几何。粗 Overview 已写入独立 backend sidecar，编辑后按会话 revision 和 geometry epoch 失效。
- CXX test10 粗 overview Release 回放同源旧版 Binary v3，旧版像素稳定视图约 6.72 s，RSS 11,951,616 KiB。当前新版首个有效 Overview 约 24.8 s，pan 后 trace 约 1.3 ms，画布 paint 约 3.2 ms。截图主体可见且平移正常，颜色/密度尚未 parity，单次样本不作为最终性能结果。
- `open_replay_snapshot` 调用 `BinaryV3Archive::load(reader)`。三文件通过 `Database::writeBinary(*session, files)` 写入暂存目录后同卷发布，v3 另存权威设计与附件。
- 全功能迁移以矩阵中的每项完成正常产品入口调用、旧新行为 parity 与 headless GUI 输入回放为验收条件。CXX 符号、单测、隔离 demo、几何签名与当前图像 parity 分别记录。剩余搜索模式、连续 Shift/Ctrl 框选、GPU/software/egui-only 模式对照、Labels、clock-tree overlay 和分析／Replay 完整迁移仍按主计划逐项验收。

## 架构边界验收

- 删除 backend cache 后，用同一 ECCDB 和报告来源恢复相同视图、命中、统计与分析定位。核心 DB 打开/保存分别记录投影与 LOD 构建次数，目标核心归档路径无显示准备成本。
- 以一次宏移动覆盖预览、提交、撤销、保存和重开。核对旧/新位置命中、placed Pin、关联 Net、飞线、LOD、高亮和统计，验证缓存与 DB 一致。
- 使后台查询、搜索或 Replay seek 跨越编辑/重载，确认过期 generation/revision 无法覆盖当前 scene。加载失败保留上次可用画面与可继续操作的会话。
- 用跨层 Via/分叉网验证普通 STA 与 Replay 路线一致，用缺失时序、稀疏 IR、仅报告阶段和同时间戳多帧验证原版数据语义。
- 独立保存重开与 Studio 发布分别验收。后者覆盖 workspace 冲突、幂等重试、宏参数/Tcl、下游阶段失效和失败恢复。
- 同一 release 配置、同源 test10 及含真实报告/多帧产物的输入分别记录 DB open、backend prepare、首帧、冷热查询、选择、编辑刷新、Replay seek 和峰值 RSS。Headless 运行真实 Rust GUI，回放鼠标键盘并审查截图，证据登记 daily。

### 2026-12-12 源编辑边界

线段和 Via 预览及写入通过 ECCDB RoutingService。CXX 按源句柄累计 64 位逆位移，管理组合版本、放弃与保存，提交检查和通知由 ECCDB 完成。紧凑分表和冷属性下标不再参与撤销。
