# 原版 ChipViewer 画布、渲染与会话审计

**维护约定。** 接手本域任务先读对应功能行并核对当前代码。每次实现、修复或验收后更新受影响行的现状、证据和缺口，同时同步[主计划](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md)与当日 daily。原版行为按注明的提交复核，出现误读时补上源码依据。

审计日期：2026-12-07。原版行为以 Studio `2f1a33fc75436b6ef737dcd5b418c92dc362d794` 的 Git 对象为准；CXX 现状按 Studio 工作树中的 `chip-view-backend`、`app/native_canvas.rs` 和主窗口接线核对。原版文件范围见[逐文件索引](ChipViewer_Source_Inventory.zh-CN.md)，其中 134 个 Rust 文件归入本域，包含参考测试。报告解析、搜索算法、宏工具及 Replay 的详细审计分别见[分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md)、[Replay](ChipViewer_Audit_Replay.zh-CN.md)和[存储](ChipViewer_Audit_Storage.zh-CN.md)。本次为静态审计，没有新增产品 GUI、RSS 或耗时测量；不把源码存在或接口存在记为交互验收通过。

## 1. 分工结论

ECCDB 保存权威坐标、路由、实例放置、库端口/OBS、Via 定义、连接关系和必要核心索引。C++ backend 将这些内容展开为世界坐标几何，维护空间查询、LOD、设计分类、对象关联、选择集、编辑后失效和可重建 cache。Rust 保留设备与窗口、用户输入、相机、屏幕拖框、主题/显示开关、字体测量、文字避让、GPU/GL 资源和实际画面提交。

“保留 Rust 渲染”意味着绘制已经返回的有界批次。Rust 不应因此继续拥有全设计 `ShapeRecord`/`ChipViewDb` 或自行重建 Net/Pin/owner/空间索引。GPU buffer、已完成 RGBA、字体 atlas 和当前展示批次可以留在 Rust；它们必须用 backend 返回的 session/frame/revision 身份判断是否可复用。

```mermaid
flowchart LR
  DB["ECCDB：源对象、连接、核心归档"] --> B["C++ backend：投影、查询、LOD、关联、失效"]
  B -->|"版本化 viewport / overlay / label 批次"| R["Rust：相机、字体、GPU/软件绘制"]
  R -->|"视口、显示参数、点击/框选/编辑意图"| B
  B -->|"详情、选择摘要、影响范围与 revision"| R
```

CV-01／02、CAN-04／18。默认构建中的普通 2D GPU 和软件模式共用 CXX 会话提交的 exact、overview 和高亮几何。旧 Rust CPU scene、旧 GPU tile worker、旧 heatmap composition 及相关缓存和索引由 `legacy-comparison` 或旧行为测试编入。默认依赖图及对照构建已检查。设备回退、软件模式画面、回退后的缩放和选中仍按集中 GUI 用例验收。

## 2. 普通画布的逐项行为

下表中的源码均为 `apps/chip-viewer-native/src/` 下的原版文件。方法名用于定位；同一文件内的数据查询和纯界面代码分别迁移。

| 编号 | 原版功能和调用链 | Rust 保留 | C++ backend 需要提供 | 当前 CXX 接入与剩余验收 |
|---|---|---|---|---|
| CAN-01 | `app.rs::open/poll_loading`；后台 `ChipViewDb::open_auto/open_eccdb`，随后生成 `PreparedViewer`，呈现 Loading/Loaded/Error | 启动参数、加载 spinner、错误文案、窗口状态和结果接收 | 原生 open 结果、来源身份、bounds/DBU、层与摘要；取消/关闭时不发布过期会话 | `--eccdb`、三域和 LEF/DEF 主窗口已直接创建 CXX 会话；`--manifest` 以相邻权威归档启动同一会话，附属源单独发现和监测。只含旧投影的输入需要重新生成权威文件或在对照构建打开。须验收正式入口、空设计、损坏/版本/依赖错误、关闭时任务回收 |
| CAN-02 | `viewer/mod.rs::new` 创建图层状态、阶段过滤、时钟树、宏暂存、分析 loader，启动索引/类别/引导线后台准备 | 面板选择、主题、用户显示偏好、渲染设备创建 | 类别/逐层计数、阶段可用层、引导线和分析目录，均绑定同一会话 | 普通窗口以原生会话初始化类别、层及引导线。分析 loader 与宏暂存已有原生分支，规则详情与暂存协调仍有缺项 |
| CAN-03 | `canvas`、`wheel_camera.rs`、`render_support`：鼠标锚点缩放、左/中/右键拖动、按键平移、Fit、Locate、平滑聚焦、reduced motion | 相机、屏幕/世界换算、拖动节奏、动画和修饰键 | 设计范围、待聚焦对象的合并范围、数据与查询身份 | 普通 CXX 主画布已有缩放/拖动/Locate 回放。TinyRocket Hold 定位发现窄画布使用了不同的聚焦比例，现与绘制共用世界到屏幕比例。继续覆盖窗口 resize、DPR、重复滚轮往返及侧栏隔离 |
| CAN-04 | `viewer/mod.rs::canvas` 的 exact 路径；`RenderPlanCache`、GPU tile worker 或 CPU scene 从旧 DB 查记录后绘制 | 已返回批次的屏幕裁剪、tessellation/渲染提交、设备 buffer | 有序 primitive/vertex 批次、owner/layer/category/context/flags/width/source，包含非矩形源数据 | `geometry_projection.*` 在 CXX backend 从 ECCDB canonical 记录展开 Segment、Via、Patch、Rect、Polygon、Point 并生成 exact RenderBatch；查询索引提供候选 ID。普通 Viewer 已不调用 ECCDB `GeometryPayloadService`。精细批次仍受顶点预算和取消标志约束。native session 40 项 Debug 与 ASan/UBSan 回归通过；同源字段/像素 parity 和旧 GPU/software/egui-only 三种路径待验收。DEF Slot、polygon fill、Via fill 已接普通精细绘制、渐进预览、拾取和 3D 配合现有类别规则 |
| CAN-05 | `viewer/instance_geometry.rs` 高缩放时额外 `visit_visible_instance_geometry` 展开库 PORT/OBS；2D 要求 zoom≥4、≥8 px/µm，3D 要求局部视口 | 像素尺度与细节预算、已返回几何绘制 | 对视口内实例变换库 PORT/OBS，含八种朝向、多 PORT、矩形/多边形/Via 与稳定 owner | 部分。普通原生 2D 高缩放和 3D 局部视口已接入 CXX PORT/OBS 批次，使用层和类别过滤及预算。需验收八向、像素、连续缩放和编辑刷新 |
| CAN-06 | `gpu_overview.rs` 的像素尺度、密度、阈值滞回；`ViewTilePlaneCache`；overview/exact 切换时还可叠加选中对象 | 当前交互状态、相机像素参数、过渡呈现 | LOD 可用层级、tile/occupancy/类别计数、exact 回退和可取消的后台准备 | CXX 粗 Overview 使用会话缓存，大设计按 Wire 并行构建，合并 tile／layer／category 的包络、计数和 occupancy。完整 test10 同像素版首屏 P50 旧 5.52 s、新 9.94 s，按住拖动画面响应旧 27.99 s、新 18.86 ms。旧版拖动临时进入 exact，新版继续粗 Overview。Rust 按 CXX 返回的图层 ID 顺序对所有可见层的 16×16 occupancy 着色，采用按层密度分配的 alpha 并合成为单个屏幕格。去除原先每 tile 四层的限制后，完整 test10 的稳定远景恢复青、橙、红分布，较粗摘要的纹理仍与原版有差异。细粒度请求按实际视口投影，每一级都应用类别筛选。`native_fine_overview_filters_categories_and_includes_spanning_shapes` 覆盖两相邻 tile、跨 tile M1 路线、掩码和视口裁剪。用相同 CXX 摘要完成修复前后 Release 的真实拖动对照，层级、tile 数、引用数及芯片屏幕范围一致。CXX 根据视口中可见投影的粗摘要计数提前识别过密视口，2D 窗口直接使用缓存的粗层级。实际顶点数超预算时也回退至该层级。完整 test10 已验证首次滚轮放大与回缩，以及冷索引构建期间连续缩放，精细结果仅发布给最新视口。完整 routed test10 六次实际滚轮后，普通 2D 从概览叠加 140 个物理层抽样 primitive，随后在同一视口绘制 23,856 个精细 primitive 并清除抽样。双阶段截图已目视复核。可见逻辑层的实例抽样及逐层有序精细前缀已在 routed test10 Release 六次滚轮回放中目视核验，268 个样本随后渐进至 23,856 个完整 primitive。已接入层内绘制分块并通过同层绘制顺序的定向回归。仍需验收着色、取消、2D/3D 一致性与编辑失效 粗细两档按类别包含已摆放实例、Halo 和 Row；细档还通过 CXX 视口查询保留 DEF Slot 以及 polygon／Via Fill。 |
| CAN-07 | 物理层显示/隐藏/反选、Drawing Data、Instances/Net/PDN 树、theme/preset、独立 Halo、层规则 tooltip | 控件、主题颜色、填充样式、可见性 mask 和用户优先级 | 完整层目录、对象分类、逐层/类别统计、按 mask 查询；原生事实不能用默认零替代 | 普通窗口层目录已接 CXX 返回的面积、最小步长、cut 宽度、间距和分侧 enclosure。定向覆盖提示文本。集中验证鼠标悬停及各实例类、PDN/clock/signal、Via、边界/Row/Region/Fill/Blockage、布局层 0 的例外行为 |
| CAN-08 | `paint_parameterized_grid_overlay` 使用 TRACKS/GCELL 定义计算视口线段，限制每组最多 4096 条，服从类别、关联层及缩放规则 | 线条颜色、屏幕密度、缩放阈值、类别和图层开关 | 原生定义、设计裁剪范围、由源 ID 查询有界 DBU 线段。空间吸附由 CXX 摆放规划处理 | 正式 `paint_native_grid_overlay` 调用 CXX `query_grid_lines` 按视口裁剪与抽样。`grid_catalog` 用于诊断、定义和样式。旧像素回放作为基线；新端点断言、真实 no-header 画面、重载及负坐标场景随批次统一验收 |
| CAN-09 | `paint_unrouted_net_guides`：未布线 Net 的中心 Hub→端点虚线，依网类过滤，视口裁剪，低于 6 px 跳过；每帧 48,000 线/128,000 虚线段预算 | 虚线、Hub 点、屏幕抽样和帧预算 | 从实际 Net/Term/Pin 生成引导线及范围，按设计变化维护；后续支持有界视口结果 | CXX 会话按设计 revision 和 geometry epoch 缓存引导线，后台只向 Rust 返回全局分类数量，正式画布按视口与网类别取批次。原版 6 px 过滤、抽样和线段预算保留。数据库候选使用缓存上的稳定筛选。需大规模未布线 test10、多端口、实例移动和重载验收 |
| CAN-10 | `nearest_shape`、`pick_shape_at`、`pick_editable_instance_bbox_at`；hover 8 px，编辑 bbox 容差 6 px；受层/类别/context 和绘制状态影响 | 指针坐标、px→DBU 容差、状态栏、光标 | 与可见几何同 revision 的 topmost/nearest、精确命中、可编辑 owner 优先级 | 精确几何 hit-test 已迁入 backend `geometry_projection.*`。普通拾取由已展开图形的头记录确定边界与电源 Net 的优先级，查询候选沿用 ECCDB 空间索引。普通 Halo／Row 的 exact 绘制、近点查询、点击及框选共享 CXX 逻辑层索引。点击保留实例本体优先，Halo 和 Row 可在 Die/Core 背景上选中。隐藏类别、复杂重叠及远缩放 parity 待集中验收 12 月 12 日修复 Die/Core 内部误抢悬停，ILVS 真实隐藏与恢复 M1 后复验。普通 3D 同步修复截层后可拾取但顶面消失的问题。 |
| CAN-11 | Selection 面板显示 Shape kind/state/version/flags、owner ID/name/local-info/path、Via 层/规则/cut/enclosure/rowcol、最多六个连接端点 | 弹窗、滚动、文本格式及反馈 | CXX session 持有普通 Canvas primary 和 area selection 状态，并返回有类型的对象/源路径/Via/连接详情和总数。Rust 显示面板、保留详情呈现快照，避免逐帧重查 | CXX `entity_detail`、`selection_connectivity` 及新增 `apply_canvas_selection/canvas_selection/clear_canvas_selection` 已接入。普通点选 U1 返回同一 entity ID、owner name 和 bounds；两宏及三组件 Release 回放验证 Replace/Add/Toggle/Clear。关闭 Instances 显示类后画布不绘制 U1，但面板仍显示 U1 详情，符合原版按 selected ID 读详情的行为。选中 U_N 并经 CXX 移动后调用画布失效流程，primary ID 保持且 Selection bounds 更新。布线、Net 和 IO Pin 逻辑 Via 及实例 Pin 汇总已有结构化 DTO。普通面板已显示可读类型、活动状态、当前几何 epoch、源路径、真实 Net 名、可取得的 owner flags 及实例 master／Site。路由 Via 和实例移动后详情刷新已有增量回归。普通 Selection 和 Probe 已从 ECCDB 原布线记录接入 route status、shield net、显式 width、mask、TAPER、TAPERRULE、SHAPE 与 STYLE；特殊网独立几何也提供可用的状态、shield、SHAPE 和矩形／多边形 mask。面板已显示可读 owner 类型、实际 Pin 局部名、端子／端口来源与 Net 别名。近景 OBS 点选返回对应的实例 OBS、层和范围，3D 高亮及 Probe 使用同一会话句柄。旧投影的逐 Shape version 和删除记录无原生对应字段。其他 owner 的详情和真实窗口反馈继续验收 |
| CAN-12 | Search/Clock 高亮并集；独立 Locate 范围；选中对象与 clock 父子、search 双描边的优先级；选中 Pin 标签提升 | 色彩、描边、marker 和相机动画 | backend session 返回普通 Canvas selection，Rust 合并搜索、时钟、连接 Net 等显示来源并绘制有界 overlay | CXX session 已持有 primary 与框选 IDs，普通 2D Overview 已接点选、搜索、框选、时钟及连接 Net 的有界高亮。Rust 仍管理搜索/时钟显示状态和高亮优先级。Xvfb 已确认隐藏 Instances 后选择详情保留、画布高亮随可见类别消失；普通 3D 远景概览已接 CXX 有界高亮批次，保留点选、框选、搜索、时钟和连接 Net，并将选择与关联 Net 纳入 3D 缓存键。CXX 概览和精细批次都能展开选中的实例 Pin 及搜索/时钟产生的 Pin 句柄。打包 Release 真实窗口已验证 M1 隐藏和 Z-Cut 100% 时拾取其下方 U0 实例、恢复层后重新拾取 MID；跨层 Via、旋转遮挡、候选预算耗尽和搜索/时钟高亮并集的跨视图 GUI 仍待验，搜索细节见分析审计 |
| CAN-13 | `ruler_edge_snap` 查询指针邻域矩形、筛除不可见/未绘制对象；右键开始/结束量测，左键加点，K/R 切换、Escape 清空；显示分段和总距离 | 尺子折线、正交方向、屏幕标尺、DBU/µm 格式 | 有界可见边吸附或原生邻域候选、设计 DBU；报告选区 bbox 可参与吸附 | 正式窗口将两点、容差、当前可见层、精细画面身份及地图选中范围交给 CXX。后端从指针邻域的基础矩形和高倍视图当前已显示的 Pin／OBS 矩形选边；概览或等待精细画面时仍可吸附地图选区。原版正交方向、最近距离及等距先后保留。夹具覆盖 Pin Via cut、隐去细节和地图范围；真实鼠标与单位切换待集中验收 |
| CAN-14 | `canvas_info_overlay`、Selection/Diagnostics、状态栏、快捷键提示，overlay 不应偷走画布缩放/拖动 | 布局、开关、滚动、可读性、反馈和快捷键 | 原生诊断/缓存/选择摘要，结构化而非拼接旧 owner 字符串 | 部分 Diagnostics/Selection 已回放。backend cache/内存/失效统计尚不能用旧 DB 数值充当原生指标 原生窗口已从同一 CXX 诊断摘要显示 ECCDB 保存的 DEF 版本。 |
| CAN-15 | `StepView::prepare` 按流程阶段配置类别和物理层，CTS 自动开树；只在只读首次打开生效，用户后续更改保留 | 阶段别名归一化、产品预设与用户偏好可保留 | 当前阶段类别与实际可用物理层的摘要，避免 Rust 扫全 shape 表 | 原生入口从 backend 层目录选择，无需扫描旧 shape；旧入口仍使用旧算法。须验证 floorplan/macro/place/CTS/filler/route/DRC/STA/EMIR 等阶段及 all-visible override |
| CAN-16 | `snapshot_reload` 与 `replace_db`：后台重开、旧画面继续、成功原子替换；保留层可见性，重做搜索、清失效选择/缓存，刷新分析与 staging | 手动/轮询触发、进度和失败提示、原子 UI 交接 | 新会话准备、来源校验、取消、代际；提交后所有查询与分析绑定同一 revision | LEF/DEF opt-in 已有成功/失败保留场景记录；原生重载通过实际来源准备 CXX 会话及摘要。LEF/DEF 无旧快照的定向测试覆盖重载失败保留与恢复，未保存原生编辑暂时阻止重载。三域产品重载、编辑触发、相同整数旧 ID、分析晚到和预取任务需要验证 |
| CAN-17 | `session_close`：dirty 时 Keep editing/Save/Discard，host 消失允许停止等待及 Close without saving；命令/结果带 command ID 和动作 | 关闭对话框、进度呈现、重试/停止等待和退出清理 | 编辑 dirty/事务状态、保存/丢弃结果；工程发布继续由 Studio 完成 | 原生摆放会话已支持提交、保存与重开。关闭交互仍须完整复现 source revision 与 staging revision、15 s queue timeout、重载失败不误报保存完成；见编辑审计 |
| CAN-18 | 图形设备、GPU 创建失败的 CPU fallback、GL 出错降级网格、on_exit 销毁资源，平台 safe-mode/X11 重启 | 全部设备与窗口恢复逻辑、GL/WGPU lifetime | 与图形设备无关的同一份批次，取消后安全释放原生结果 | 普通 2D GPU、Software 和 EguiOnly 共用 CXX 视口批次与 egui Painter。窗口退出先取消 CXX 精细查询，再释放 Glow 资源。Xvfb 回放可指定模式、检查实际 WGPU／Glow 与 WGPU 初始化失败后重启。小设计 Debug Xvfb 已核对 GPU、Software、EguiOnly 和 WGPU 故障回退的缩放、拖动、点选与相同选择 ID；回退进程收到窗口关闭消息后退出 0。GL 故障、平台窗口恢复和带在途查询的关闭仍待集中验收 |

统一 Fill owner 的源码和窗口复验涵盖 CAN-06/07 的 Fill 路径。普通窗口拾取混合条款里的矩形与多边形时返回同一 Fill ID。两处 Via 落点返回同一条款 ID，并显示 Via 名字。图层及 Fill 类别由 CXX 投影返回。

## 3. 渲染与后台计算的逐组审计

原版软件渲染的文件数量多，是因为其包含有序并发、渐进图像、像素一致性和若干受条件限制的快路。迁移的目标是保留这些用户可见行为，将读取设计和维护设计派生数据的部分替换为 backend。无需把 framebuffer、字体库或 GL 调用搬进 C++。

| 原版文件组 | 已实现的行为/不变量 | 迁移处理与参考测试 |
|---|---|---|
| `app/state.rs`、`app/render/render_support.rs`、`app/step_view.rs` | Viewer 状态、18 类 DrawingCategory、owner 风格/context 规则、选择/诊断格式、坐标/标尺、hotkey 支持与阶段初始可见性 | 纯屏幕和控件保留 Rust；类别事实、对象详情、阶段实际可用层归 backend。不能根据同属一个文件整包迁移或整包保留 |
| `app/display_data.rs` | 读取 DRC/天线 JSON 或 gdisplay；map 单 decoder 合并最新请求，每个请求独立 reply，过期结果不会覆盖当前选择 | 解析与报告/设计关联归分析 backend；Rust 保留选择与错误反馈。`app/session/viewer_support.rs` 继续负责每帧 poll 顺序、面板和资源退出清理；旧 `ChipViewDb` 访问逐个替换 |
| `cpu_scene.rs`、`cpu_scene_worker.rs`、`cpu_scene_builder.rs` | SceneKey 含 epoch、层、类别、world/viewport、canvas、zoom/pan、DPR、字体/selection/背景；latest request wins，旧工作取消，不在 UI 等待；几何与标签可分别完成 | CXX 负责有序数据批次及请求 generation；Rust 继续调度像素制作与呈现。去掉 `SceneRequest.db: Arc<ChipViewDb>`，不能以另一份全量 Shape 表替代。参考 `cpu_scene_tests`、`cpu_camera_tests` |
| `cpu_layer_query.rs`、`cpu_layer_schedule.rs`、`cpu_layer_baseline.rs`、`cpu_ordered_stream.rs`、`cpu_scene_stream.rs` | 查询 lookahead 与 build credits 有界，优先准备当前可发布层，乱序计算按层/源次序消费；取消/失败唤醒阻塞 producer | 数据查询/分块由 backend 提供，Rust 的 mesh/raster 有序调度可留。稳定次序应在契约中可验证。参考 `cpu_layer_schedule_tests`、`cpu_scene_stream_tests`、`cpu_pipeline_tests` |
| `cpu_initial_progress.rs`、`cpu_initial_presentation.rs`、`cpu_initial_pixels.rs`、`cpu_progress.rs`、`cpu_raster_stream.rs` | 当前相机先出有界真实几何 seed，之后有序 refinement；每层先准备首块，时间预算到期保留已完成内容；过期相机全部丢弃，初始保护记录不被后续前缀抹除 | Backend 支持有界预览/分块和取消，Rust 负责实际 RGBA/发布时机。区分 current-camera exact prefix、旧相机预览与完整结果。参考 `cpu_initial_*_tests`、`cpu_progress_tests`、`cpu_seed_same_scene_tests` |
| `cpu_preview_priority.rs`、`cpu_world_source.rs` | 优先预览缓存和世界矩形 source 缓存避免再次查旧 DB；source 按完整原始流记录，保留风格/顺序，完整流成功后才可用，64 MiB 上限 | world/source/候选空间数据归 backend；Rust 可缓存已返回视口批次。现有 DB 指针身份改成 session/revision/policy 身份。参考 `cpu_preview_priority_tests`、`cpu_world_source_tests` 和 cost/corpus 测试 |
| `cpu_history.rs`、`cpu_retained_regions.rs`、`cpu_retained_plan.rs`、`cpu_retained_worker.rs`、`cpu_pan_presentation.rs` | 复用同尺度图像/场景、平移旧画面并修补暴露区，严格验证 camera/内容/目标尺寸；取消不得发布半成品；仅 selection 改变时不重做基础几何 | 世界几何、影响范围与 invalidation 由 backend；RGBA/mesh history、损伤像素、GL blit 留 Rust。参考 `cpu_retained_*_tests`、`cpu_interaction_tests` |
| `cpu_raster.rs`、`cpu_raster_target.rs`、`cpu_present_targets.rs`、`cpu_offscreen.rs`、`cpu_canvas_background.rs` | UI 持有 target、离屏 worker 持有独立 context，target pool 可复用；背景 clear 和 draw 顺序保持；渲染失败退回 meshes | 全部保留 Rust 图形生命周期，输入改用版本化 batch。参考 `cpu_present_targets_tests`、`cpu_canvas_background_tests`、`cpu_initial_presentation_tests` |
| `cpu_geometry.rs`、`cpu_command_stream.rs`、`cpu_geometry_pack.rs`、`cpu_compact_mesh.rs`、`cpu_compact_solid.rs` | 几何→有序 paint command/mesh，紧凑顶点/索引不损失浮点、颜色和三角顺序；不支持纹理/超限时退回原路径 | DB 源投影、轮廓和三角化由 backend；屏幕 tessellation、像素羽化、mesh 打包可留 Rust。参考 `cpu_geometry_tests`、`cpu_compact_mesh_tests` |
| `cpu_pixel_rect.rs`、`cpu_axis_grid.rs`、`cpu_axis_raster.rs`、`cpu_ordered_coverage.rs` | 矩形/轴线特化保留原 GL 的像素中心、gamma、alpha 和命令次序；输入不满足 DPI/坐标/笔画条件就退回 | 属于屏幕/栅格算法，保留 Rust；不能放宽认证条件来掩盖迁移像素差异。参考 `cpu_pixel_rect_tests`、`cpu_axis_*_tests`、`cpu_ordered_coverage_tests` |
| `cpu_sparse_rects.rs`、`cpu_sparse_stream.rs`、`cpu_sparse_coverage.rs`、`cpu_sparse_budget.rs`、`cpu_sparse_repairs.rs`、`cpu_sparse_grid.rs` | 稀疏像素块、残余 mesh 修补、虚线/格网快路；覆盖次序和半透明逐字节保持；特定 llvmpipe/Mesa 快路有明确 profile gate | 保留 Rust 屏幕实现与原 guard，CXX 提供完整有序数据。参考 `cpu_sparse_*_tests`、`cpu_coverage_blend_tests`、`cpu_coverage_corpus_tests` |
| `cpu_pattern_texture.rs`、`cpu_texture_batch.rs`、`cpu_texture_batch_shader.rs`、`cpu_raster_font.rs` | pattern 和文字 atlas 的纹理采样、变化检测、分批与 GPU shader；非认证设备使用保守路径 | 字体 atlas/纹理/着色保留 Rust。参考 `cpu_texture_batch_tests`、`cpu_sparse_pattern_tests`、`cpu_raster_font_tests` |
| `cpu_overlays.rs`、`cpu_selection_refresh.rs` | 原生几何之外的 grid/flyline 叠加；selection/highlight 改变时重查提升标签但复用已完成基础图 | Backend 产出 grid/guide/overlay/提升候选，Rust 复用自己的像素与排版。参考 `cpu_overlay_tests`、`cpu_interaction_tests` |
| `cpu_present_trace.rs`、`cpu_raster_trace.rs`、`cpu_presentation_stats.rs`、`cpu_seed_evidence.rs`、`cpu_progress_evidence.rs` | 分别记录查询、pipeline、upload/readback、初始/进度/完成呈现、buffer 复用、真实像素和未呈现结果 | 继续作为 Rust 观测；新增 backend 阶段与 request/revision 字段，避免把旧图预览计入 exact latency。参考 trace/progress 相关测试；不将 trace 开销混入普通性能轮次 |
| `gpu_tile_worker.rs` | 2–4 worker，有界队列，视口中心优先；active tiles/epoch/layer 改变时取消；结果含类别/context 计数和标签 | Backend 负责世界投影与空间批次；Rust 留 buffer upload、设备 cache 和着色。复用 `gpu_tile_worker_returns_current_geometry_without_blocking_ui`，另验跨 CXX 取消与线程安全 |
| `render/canvas_gpu.rs`、`gpu_overview.rs` | GPU instance 格式、shader category/context mask、pattern、interaction uniform；LOD 绘制；对象开关可仅改 uniform 而不重建几何 | GPU pipeline 留 Rust。Backend 可按粗粒度批次返回数据，需分别测按 mask 重新查询和复用 superset 的成本。参考 `canvas_gpu_tests::interaction_preserves_every_fill_pattern_pixel`、`gpu_overview` 测试 |
| `render/heatmap_composition.rs`、`popup_heatmap.rs`、`world_heatmap.rs` | 热图 popup 分 texture-limit 切片、孔洞/重叠矩形顺序、相机不变时纹理复用；阈值换色而不重解原数据；与底图复合/平移 | 原始数据、格网和空间关联归分析 backend；色表、透明度、纹理和 framebuffer 合成留 Rust。参考本组内嵌测试与 `cpu_canvas_background_tests` |
| `crates/chip-render/src/lib.rs` | RenderPlanCache/ViewTilePlaneCache 缓存旧 shape IDs/tiles，viewport 外扩量化、LRU 淘汰、统计 | 设计查询 cache 移 backend；不得在 Rust 重建 shape ID 目录。保留统计语义并分别报 backend query cache 与 UI GPU cache |
| `crates/chip-render/src/geometry2d.rs`、`geometry2d_patterns.rs` | 世界坐标投影到 screen primitive，最小尺寸、pattern 缩小退化、描边和裁剪 | 已返回几何的屏幕处理留 Rust。Backend 提供已正确展开的世界几何，需保持 point/line payload，不用 bbox 代替实际线端点。参考 `geometry2d_tests` |
| `crates/chip-display/src/lib.rs` | theme、LayerRole、FillPattern、颜色/材质，以及启发式 layer stack | theme/颜色/材质留 Rust；数据层目录与 backend 3D 查询共用同一层高约定，不能各计算一份用于命中的层高 |

测试辅助 `cpu_presentation_test_support.rs`、cost/profile/corpus 文件不新增产品功能；其断言是迁移时复用的行为要求。`app/tests/general.rs` 与坐标尺测试跨越画布/编辑/分析，主计划单列；`app/viewer/snapshot_analysis_tests.rs` 明确验证层隐藏影响报告拾取、替换 DB 重新绑定 clock tree、显式报告覆盖 embedded pack（含空 pack）。各域不能以文件划分遗漏这些调用。

## 4. 标签的明确边界

`label_layout.rs` 把标签分为 IO Pin、实例 Pin、Net、PDN、Instance；矩形端口/实例/线路才生成候选，名称与 owner 决定去重 key。IO Pin/Net/PDN 以名称去重，实例/实例 Pin 以 owner 去重；同 key 的多个矩形选择可见面积更大的锚点，同面积保留源次序。选中和高亮候选会提升优先级，选中 Pin 可突破普通尺寸阈值。`label_measurement.rs` 和 `label_preparation.rs` 保证字体/DPR 下的实际 fit 决策及并行测量后的稳定碰撞顺序；`cpu_labels.rs` 提供各 worker 的独立字体上下文。

`label_compaction.rs`、`cpu_label_collection.rs` 还保存不适合当前屏幕的 dormant 候选信息，避免压缩/并行合并改变同面积获胜者。`cpu_label_candidates.rs` 在完成后释放原始 collector，但保留受预算约束的可复用候选。`cpu_label_worker.rs` 与 `cpu_label_result_cache.rs` 分离几何与标签完成状态，过期任务不能覆盖新字体、相机或选择结果。

| 数据/算法 | 所有者 | 必须保留的行为 |
|---|---|---|
| 名称、owner、label kind、局部 Pin 名、原生锚点、来源次序、设计关联 | C++ backend | 一次视口/标签请求批量返回；无需 Rust 对每条 Shape 查 owner/name。不要发送全芯片候选让 Rust 再做空间查询 |
| 与像素无关的候选复用、同一 owner/source-path 的关联与失效 | C++ backend | 依 geometry revision 更新；编辑/owner replacement 后不得沿用旧锚点或旧名称 |
| 当前 viewport 裁剪后的面积、字体测量、横/竖排、ellipsis、字体/DPR 上下文、屏幕碰撞与最终文字位置 | Rust | 使用现有字体和稳定决策顺序；候选可由 backend 先粗筛，最终实际字体适配留 Rust |
| selected/highlighted 语义集合 | C++ backend | 来源独立、按版本给出提升标记；Rust 可保存当前渲染快照并控制颜色 |
| 字体 atlas、排版结果、选中 label 最上层绘制 | Rust | 缓存 key 含候选身份、camera/DPR/font、选择版本；拖动时暂隐藏标签不触发 geometry rebuild |

正式原生画布已接 `Session::render_labels`。Rust 从当前可见绘制批次筛出达到屏幕尺寸的锚点，并优先处理选中和高亮图形。一次 CXX 请求解析该批候选的本地 Pin 名、I/O、Instance、Net、PDN 和 owner；过期 geometry epoch 返回空。Rust 用原 `ShapeLabelCollector` 去重、测量、处理冲突和绘制。暂按每批 4,096 个候选限制。高密度图的候选排序、重复帧缓存及与旧版横竖排、字体和显隐的一致性继续验收。

## 5. 3D 的逐项行为

| 原版链路 | 原版行为 | C++ backend 与 Rust 分工 | 未完成验收 |
|---|---|---|---|
| `switch_to_3d_mode/ensure_3d_view`、`rebuild_layer_stack` | 首次 3D 打开默认全对象/层、重拟合，层按 role/order 建高度；2D 相机保留，回去可继续 | Rust 决定 UI 模式/相机，backend 返回同 revision 场景及用于拾取的相同层高数据 | 切换后的用户图层规则、重载重拟合和同一选中 owner |
| `build_3d_instances` | 选中/高亮优先，再按层取视口几何，超预算按 stride 采样；过滤 Grid/Die/Core/Row/Halo/Region/Slot，细视口追加实例端口/OBS | 世界投影、层/owner 过滤和几何预算归 backend；GPU instance 打包、材质与绘制留 Rust | 全部 source 类型、预算耗尽时高亮保留、空层与 Via 上下层几何 |
| `build_3d_overview_instances` | 根据实际 tile 构建空间分布，fallback 可用 LOD；禁止用整芯片面板替代真实 tile；ground grid 单独显示 | Backend 提供 tile/简化场景，Rust extrusion/shader 可消费通用 batch；数据查询层高与拾取必须一致 | 全芯片、局部、远缩放、过滤后的 occupancy 与 2D 同源 |
| `pick_shape_at_3d`、`hover_world_point_3d` | 相机生成 ray，旧 DB 查当前视口的候选，用层高 AABB 比较最近 ray t；ground hover 映射回 DBU | Rust 负责生成屏幕 ray；backend 查询候选/命中并返回稳定 ID，不让 Rust 扫设计 | 前后遮挡、z scale/z cut、禁用层、旋转后命中和 2D↔3D 同步 |
| `camera3d.rs`、`nav3d.rs`、`controls3d.rs` | orbit/pan/dolly、光标 pivot、阻尼/惯性、Top/Iso/Front、方向 cube、Grid、z-scale/z-cut、shading/lighting/theme | 相机、控件和屏幕反馈保留 Rust；backend 接受空间/细节参数并返回对应场景 | XTest 回放模式键、方向 cube、缩放 pivot、移动、截层，截图复核 |
| `canvas_gpu3d.rs` | GPU shader/材质、实例 buffer cache、z cut、grid 和回调；后台 geometry、renderer 能力回退 | GPU/设备实现保留 Rust；原始 scene cache/影响范围归 backend | 设备不支持、资源重建、Replay 帧/报告高亮和选择 parity |

原生画布的 3D 使用 CXX 层过滤与有界几何，概览复用同一 session 的 tile。Rust 用共享层栈完成着色和挤出，生成射线并提供当前截层。普通 3D 近景拾取向 CXX 查询同类 PORT/OBS 候选，并复用 CXX 的最近射线命中和 2D 实体详情。定向覆盖放置 Pin Via、远景限制、隐藏层和截层。12 月 10 日修复普通 3D 在空可见层列表下复用全层 Pin/OBS 查询的问题，绘制和拾取共用过滤入口。同日打包 Release 的真实窗口回放验证 M1 隐藏后点击下方实例、恢复 M1 后点击 MID 路由、Z-Cut 100% 后点击实例。跨层 Via、旋转相机遮挡和候选预算耗尽仍待集中 GUI 验收。

## 6. 当前实现需要明确登记的差额

这些是可定位的源码差额和证据限制。是否导致具体画面/命中错误，需要用对应 fixture 与实际输入验证，不用计数匹配代替。

1. **普通窗口物理层规则已接线。** `Session::layer_catalog` 读取 ECCDB Tech，将 routing 面积、最小正步长、cut 宽度和分侧 enclosure 返回给提示。缺省规则仍省略。定向测试以真实 LEF/DEF 数据经 `PreparedViewer::from_native` 到提示文本。鼠标悬停截图待集中回放。
2. **实体详情。** `EntityDetail` 返回几何类型描述、对象名称、当前几何 epoch、源路径、可取得的 owner flags，以及实例／Pin 的 master 和 Site。原生只对当前存在的对象生成详情，面板显示 alive。旧 Binary v3 投影读取器默认填逐条 version；新版面板使用明确标注的会话几何 epoch，旧格式中有实际版本或删除状态的记录仍须单独核对。Via 定义保持结构化，实例 Pin 展开的矩形或多边形通过来源范围绑定具体 Via。
3. **普通 exact 绘制。** Rust 按屏幕比例绘制 CXX 返回的 DBU 线宽，普通、选择与时钟高亮共用规则。Rust 对凹多边形进行绘制所需的三角化，凸多边形走 egui 原路径。CXX 已传递解析后的端帽延伸量，Rust 按屏幕比例延伸描边端点。普通矩形复用共享绘制规则与 owner 样式，空心矩形已有定向覆盖。继续核对多边形和高亮样式、端帽及实际像素。
4. **signature 比对仅覆盖一部分。** `compare_old_and_native` 按 primitive 的顶点集合排序，再比较 layer/category/kind/坐标，未比较 width、flags、owner/net/wire/source_path、polygon 绕序、primitive 绘制顺序与风格。全 bounds signature 匹配可证明这部分字段匹配，不能证明完整几何合同或像素 parity。补充有向线段/凹多边形/半透明重叠/大 Via 等 fixture。
5. **缓存与版本。** 大设计 exact 后台结果按视口 key 和 session revision 发布，编辑刷新清理 exact、overview、PORT/OBS 与 Pin 缓存。待核对全部异步消费者在编辑和重载时丢弃过期结果。
6. **视口调度。** 大设计 exact 已有后台查询。缩放与拖动期间的取消、有序分块及最大延迟仍需集中验收。
7. **普通 2D 跨 LOD 高亮。** Overview 与等待 exact 时可叠加有界高亮。Rust 复用已有 Pin batch，并将选中、时钟、框选和搜索句柄以及连接 Net 送给 CXX。CXX 按视口和可见性取投影。大网、实例和时钟的真实交互与 3D 仍待核对。
8. **会话状态仍分散。** 普通 Canvas primary 与 area selection IDs 已由 CXX Session 持有。`NativeCanvasScene` 在 Rust 保留选择详情/连接的呈现快照、connected Net、拖框过程和 exact/overview 批次缓存；旧 `LoadedViewer` 同时保存 legacy selected/search/clock/highlight，仅留测试或对照构建。分析、Replay、宏 staging 等消费者及异步失效仍需继续收敛到 backend，避免 native ID 进入旧 ShapeId API。
9. **画布索引和投影归 CXX。** 分层 Shape 索引、精确布线投影、点选／框选、Pin 投影和 Overview 均在 CXX backend。框选按实际绘制的 Die/Core 轮廓求交，完全位于轮廓内部的框只返回其他命中的对象。ECCDB 提供权威记录、物理计算、实例查询和几何代次。旧 SDK 的画布查询和展示批次已退役。
10. **生产旧 DB 审查。** 普通窗口的 `PreparedViewer::prepare_native` 设 `db: None`。逐项核对后台、错误回退和比较构建的边界，再以正式构建完成整条交互 trace。

## 7. 后续接口与实施检查点

下列为能力合同，不声称当前 CXX 已有这些方法名。请求一次处理一批对象，响应携带 `session_generation`、`geometry_revision`、`projection_version`、`request_generation`；Replay 另带 attempt/frame。异步完成时仅当前身份可发布。DB owner ID 和投影 ID 分开，不让跨会话相同整数误认成同一个对象。

| 检查点 | Backend 合同 | Rust 消费与验证 |
|---|---|---|
| C-01 session/catalog | open/reload、完整层/类别/阶段摘要、diagnostics；重载原子替换 | 去除 `PreparedViewer` 的必经 full shape 扫描；小设计/空设计/错误/重载/host 关闭验收 |
| C-02 viewport batches | 2D exact/overview、instance PORT/OBS、grid/guide、label 候选、取消与分块；返回完整风格来源和稳定次序 | 三种 renderer 都消费同一数据合同；已完成 UI buffer/像素允许独立复用 |
| C-03 query/selection | precise hit/nearest、ruler/edit snap、source-scoped highlight、ordered selection、批量 detail/union bounds | 真点击/连续 Shift/Ctrl 框选、Escape、Locate、遮挡/隐藏、跨 LOD 和重载 |
| C-04 cache/revision | 空间/投影/LOD/统计/标签/guide/详情依赖与变更影响范围；可重建 sidecar 与版本 | 同一 viewport 修改后旧缓存消失、新缓存出现；主题/相机纯变化不误作设计编辑 |
| C-05 3D scene | 层高、视口 scene、预算/简化、ray hit 与 2D 同 owner/revision | orbit/pan/dolly、z cut、方向 cube、选择同步和 GPU fallback |
| C-06 analysis/edit/replay | 各 provider 关联与统一 scene identity、事务结果；详见其它分域文档 | 普通与 Replay 视图切换、overlay 层次、dirty/save/discard、延迟结果不覆盖新帧 |

## 8. 验收矩阵与测量口径

每个功能先用可手工核对的小设计验证，再用完整 routed test10 测大规模路径，未布线引导线另使用大规模未布线输入。所有 GUI 用例以 XTest 等真实输入操作无标题栏窗口，同时采集 trace 和 PNG；必须查看截图实际确认文字、图形、高亮、颜色与位置。进程退出码 0、trace 帧数量或 backend probe 通过不能替代图像与真实交互验收。

| 场景 | 语义/图像断言 | 性能记录 |
|---|---|---|
| 打开→Fit→zoom/pan→resize→恢复 | current-camera 几何无缺页、滚轮往返无漂移、标尺对齐、无过期帧覆盖 | 首个有效帧、完整几何/标签就绪分开；反馈 p95、query/生成/upload/raster 分段、RSS |
| 密集矩形/凹 polygon/斜线/Point/Via/八朝向 PORT/OBS | 全字段、端点/线宽/顶点次序、重叠 alpha、pattern 和层 mask | cold/warm exact、batch 大小、跨 CXX 次数、每帧分配 |
| 逐类别和逐层开关、theme、overview↔exact | draw count、隐藏时 hit/hover 消失、恢复后像素一致；context 规则明确 | cache 命中、重查询/重 upload 次数、切换 p95 |
| Search/Clock/Selection/connected Net/框选叠加 | 高亮来源优先级、独立 Locate 范围、连续 Add/Toggle、有序 primary、Escape 清理 | 搜索/框选/详情及大 Net 高亮 p95、结果数/截断、RSS |
| ruler、grid、flyline | 正确边吸附/距离/单位、定义裁剪、引导线位置与预算、reload 后更新 | 邻域查询耗时、guide prepare/viewport 耗时、帧预算 |
| 宏移动/旋转与撤销 | bounds、Pin/OBS/Via/guide/LOD/计数/详情都与同次提交一致；旧坐标不能命中 | commit、cache invalidation、首个有效新帧和后续 warm 帧 |
| 3D 与 2D 互切、层/z cut 与分析叠加 | 同一 owner/frame/revision，遮挡拾取与颜色正确 | scene prepare、ray query、GPU upload、交互帧 p95 |
| 取消、快速请求、reload 失败、设备/host 失败 | 旧会话可继续、过期任务丢弃、未完成进度与最终图分开、关闭可恢复 | cancel 响应、后台残留、failure 原因、峰值 RSS |

原版 `tests/README.md` 记录了不同阶段的通过和失败，包含严格 zoom/完整恢复延迟尚未达标的情形。正式性能比较必须固定原版/新版可执行文件、同源输入及其路径、字节数、可见性、相机轨迹、窗口/DPR、GPU/软件驱动和 cache 状态，至少五组交错运行，报告 median/p95 和每个原始 run。图像正确性与速度分别给出结论，不把原版历史瓶颈写成新 backend 的已解决事项。

## 9. 本轮交接

本轮产物仅为审计文档，未修改产品实现，未新增 runtime 性能数据。优先实施 C-04 的 revision/cache 一致性和 C-01 的必经消费者拆分，再按 C-02/C-03 补完整绘制与选择。3D、标签、尺子吸附、阶段过滤、关闭/发布和分析 late-result 都是单会话入口的验收项。总状态继续由[迁移主计划](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md)维护，不以本文件的枚举完成表示产品迁移完成。
