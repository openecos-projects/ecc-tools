# ChipViewer 原版 Replay 功能审计与迁移清单

**维护约定。** 接手本域任务先读对应功能行并核对当前代码。每次实现、修复或验收后更新受影响行的现状、证据和缺口，同时同步[主计划](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md)与当日 daily。原版行为按注明的提交复核，出现误读时补上源码依据。

审计日期：2026-12-07。原版为 Studio `2f1a33fc75436b6ef737dcd5b418c92dc362d794`，目录为 `ecos/chip-viewer/apps/chip-viewer-native/src/replay/`。该目录的 Rust/WGSL 文件与当前工作树之间 `git diff 2f1a33fc -- <目录>` 为空；本次按这份原版实现核查入口、数据、算法、调用者和参考测试。范围包含 98 个 Rust/WGSL 文件及 `signoff_metric_rules.json`，另核查 `chipgeom-format` 的三个 Replay 合同文件。文件行数和声明索引见[源码索引](ChipViewer_Source_Inventory.zh-CN.md)。

本文记录原版功能及新版接线进度。CXX 已管理 Replay 请求、恢复顺序、历史空间查询和共享 checkpoint 投影。CXX 会话持有已恢复帧的共享对象表并原子发布。普通界面仍接收整帧共享表，有界视口交接、部分 sidecar 和最终产品验收仍开放。各功能行区分定向用例和真实窗口证据。

## 1. 数据模型必须保留的区别

流程采样由 ECC 顶层构建的 `ecc_replay_capture` 提供，源码归 `src/replay`。CXX backend 编入共同的投影和历史对象键逻辑，从录制或 ECCDB 快照恢复帧，维护查询状态。ECCDB core 的构建不包含录制源文件。


原版并不是每帧打开一个数据库。`Recording` 从 manifest 还原 `Scene`，后者包含有序对象表、当前 `sequence`、累计 touched、deleted 和 restored 状态。对象可能来自算法观察、原生提交结果或分析阶段，`Frame.state_domain` 保留来源。物理帧可包含 instance/macro、pin、wire、via、pdn、row、track_grid、route_patch、access_point、access_candidate，以及 route_region、route_congestion、route_violation。逻辑综合帧和 report-only 阶段可以完全没有物理设计。

因此目标 backend 需要独立 `ReplaySceneState`，同时允许持有对应的原生 ECCDB 快照和对象映射。算法过程、被删除对象的显示轮廓和拥塞采样由 backend 管理；它们不应被写成 ECCDB 的权威设计事实。已有 bbox 录制也不能凭空恢复完整的 Wire、Via master、连接和精确金属轮廓。

| 层级 | 保存内容 | 所有者及迁移规则 |
|---|---|---|
| 录制目录 | catalog、workspace、step、attempt、帧 `sequence`、真实 elapsed、phase/subflow/state_domain、能力与来源指纹 | Backend Replay reader 校验并返回目录；Studio 继续生成、发现和发布录制 |
| 历史场景 | checkpoint/delta、对象表、translate、upsert/remove、touched/deleted/restored、过程观察和帧关联 | Backend ReplaySceneState；历史对象 ID 保留录制命名空间 |
| 原生设计 | Tech/Library/Design 事实、真实 Net/Term/Wire/Via、稳定 DB ID | ECCDB；只有输入确实包含的状态才能恢复为原生数据库 |
| 几何和分析派生 | 帧对象空间树、投影、LOD、3D 层映射、支路解析、分析关联、运动扫描范围 | C++ backend；依赖 attempt、帧、快照指纹和算法版本 |
| 播放呈现 | Cinema/Inspect、播放时钟、倍速、章节、镜头、过渡曲线、光晕、屏幕文字、GPU 资源 | Rust；消费有界的帧/过渡批次，可重复绘制而不查 DB |
| 日志与签核呈现 | 冻结日志的可见行、滚动、QoR/checklist 卡片、未知值格式和入场动效 | 纯文本/JSON 展示可保留 Rust；历史文件的允许来源、attempt 和过期状态由 Replay session 提供 |

原版 `shared_scene::hydrate` 扫描旧 `shape_records()`，展开连接表并计算实例 Pin 平均位置。当前 Binary v3 共享场景由 CXX 原生会话投影；legacy ecgeom v1 则由 backend 的 `replay_legacy.cpp` 直接校验并读取历史表和 TSV/MsgPack connectivity，CXX 向 Rust 交付对象、Pin、朝向及线段的结构化批次，Rust 将结果存为当前渲染使用的共享对象表。此兼容输入缺少完整原生设计事实，不能冒充恢复后的 ECCDB。原版 `g:<kind>:<FNV-1a>:<ordinal>` 来自 canonical JSON 及重复序号，不是 ECCDB 对象 ID；C++ 适配器复用录制端 ShapeKeys，保留历史命名空间。新录制如改为原生 owner/path 引用，必须演进 Replay schema 并保留旧格式读取和语义对照。

## 2. 原版功能逐项盘点

状态“待迁移”指当前生产 Replay 仍走原版 Rust 数据路径；“保留 Rust”指目标职责已经确定，仍须在新数据源接线后回归。

| ID | 原版功能、入口与必须保留的行为 | Rust / CXX / DB 分工 | 当前覆盖和验收差额 |
|---|---|---|---|
| RP-01 | `ReplayApp::open` 校验非空 `ecos.replay.catalog.v1`、有限非负时长；缺少录制的 step 保留 reason，而非伪造物理帧 | Rust 窗口和错误呈现；CXX 录制目录、能力和来源；DB 可选 | 正式打开调用 CXX 有界文件读取和目录版本、空目录、时长校验。Rust 按共享 schema 反序列化 UI 字段，保留缺失录制的阶段和 reason。Release 已回放同源 TinyRocket 的 End、LVS 定位和返回起始帧。无效 schema、空步骤、负时长和缺文件均在正式入口稳定报错。真实 Studio Replay 已打开 ECC 生成的综合与预布局目录，End/Home 的 attempt 和 sequence 与发布结果一致 |
| RP-02 | `Recording::open/check_current` 读取 complete 或符合条件的 diagnostic_only；核对当前 pointer 的 status/attempt，支持 manifest digest；流程运行或 rerun 后拒绝旧数据 | Studio 发布/current pointer；CXX 验证状态和 attempt；Rust 显示可识别错误 | 正式 Recording 由 CXX 读 current pointer，验证 status、attempt、显式 manifest 目标和已打开文件的发布身份。旧清单允许省略目标。新增同 ID 原子替换预取夹具，真实发布中断及窗口清除待集中验收 |
| RP-03 | `data::read/within/integrity` 校验普通文件、256 MiB JSON/解压上限、root 内路径、size/SHA-256；shared/frozen geometry 的各 side file 都受指纹约束 | CXX reader 统一执行；Rust 不再另开 Recording 以取得分析文件 | 帧文件读取和 gzip 日志解压走 CXX。gzip 内容 CRC 无须匹配，截断和超过各自解压上限仍会报错。Rust 校验相对路径、工作区边界、登记的文件大小与旧 JSON 解码。启动、seek 和后台发布以 current pointer 状态及 attempt 为准。移除 SHA-256 后依靠文件清单和大小识别共享产物，帧截断仍会报错 |
| RP-04 | 帧 sequence 连续、elapsed 非递减、首帧 checkpoint、末帧 native_committed 或 analysis_complete；同时间戳帧按 sequence 区分 | CXX 帧身份/目录；Rust 时间轴选中精确 sequence | 正式 Recording 打开时调用 CXX 验证帧顺序、首 checkpoint、末帧状态与时长，并保存逐 sequence 的 checkpoint 索引。fixture 验证同时间戳不同帧；真实目录切帧待验 |
| RP-05 | `raw_delta/delta/Scene::apply` 支持 JSON、gzip+JSON 及 v2 `+base` anchor；按 base_revision 应用 upsert/remove/translate，累计变更标记，检查 bbox/溢出/非法翻译 | CXX 恢复历史对象；ECCDB 只读取实际原生快照 | CXX 读取有上限的 JSON／gzip 字节，校验 base revision、平移顺序与坐标、Pin 溢出，并控制对象与变更标记的应用。Rust 反序列化录制 schema 和 +base anchor。CXX 会话持有上次恢复帧，完整应用目标序列并复核来源及取消后才替换，界面借用共享快照。普通 seek、旧录制 clip 分类和 Cinema 判定复用该入口。逐帧 GUI 与 RSS 待验 |
| RP-06 | `seek_frame_if` 从最近 checkpoint 重放；已有场景位于同一 checkpoint 与 target 之间时增量前进，反向跳转重新恢复 | CXX seek、checkpoint/delta cache 和取消；Rust 提交 target | CXX 根据当前 revision 和目标 checkpoint 决定恢复区间，每个 delta 前及整个事务结束均检查取消。Rust 持有写时复制场景，核对 attempt 后发布。fixture 覆盖正反、缺帧、同时间戳与损坏数据；真实 GUI 待验 |
| RP-07 | `scene_delta/shared_scene::hydrate` 对 shared_geometry 的空 checkpoint 只还原一次静态场景，非 checkpoint 的修改继续保留 | CXX 原生 snapshot adapter 和历史映射；DB 读取数据事实 | 部分。冻结 v3 复用录制端投影；原生三域登记并核对三个域文件，从 CXX 会话获取层、Die 和场景，定向回归覆盖缺少 Library 登记、成功恢复及 Library 大小变化；legacy 通过 Recording 缓存的 CXX `LegacyReplaySession::scene_objects` 读取历史表并保持 ShapeKeys、宏类型、Pin 均值/net 与重复序号，该生产分支不再构造旧 DB。同一历史来源的场景、RCX 和 STA/Filler 路由共用会话；层/宏/连接 sidecar 在会话打开时持有，后续投影不再重读。最新共享恢复、坏表、路径约束与大坐标批次 27 通过/2 跳过。完整帧会话、正式 Replay 与多图层视觉待验 |
| RP-08 | `DeltaCache` 默认 128 MiB、环境上限 512 MiB；超大 checkpoint 单独最多两份及额外上限，anchor/活动 Scene 另计 | CXX 解码和恢复 cache；Rust 只保留前台渲染批次/GPU 资源 | CXX 按字节预算和 LRU 淘汰，独立保留最多两份超限 checkpoint。后端的 Rust FFI 层持有 Arc delta 并估算其内存。fixture 覆盖预算 0、逐项淘汰和共享对象；运行期 RSS 待验 |
| RP-09 | `Loader` 后台 latest-request-wins；最多缓存两份 Recording、一份完整预取结果；foreground 打断 prefetch，接受预取前再查 attempt | CXX 请求代际、worker、缓存和原子发布；Rust 轮询状态 | 在恢复结束、后台数据包完成、界面接收结果时核对 attempt 或请求世代。已验证恢复事务被撤销时场景不变。正式 Loader 改用 CXX 双槽请求队列。前台请求推进代次并优先，取消立即使旧代次和预取失效。Rust worker 执行帧准备并消费完成批次。TinyRocket 真实窗口连续 End、Home、End 后只发布最新帧，期间保留已显示布局。跨阶段时后台打开录制并核对 Flow Step，窗口完成收包才接入 Recording。录制来源移交及失败路径已通过定向用例。其余帧资源与真实工具录制继续迁移、验收 |
| RP-10 | `Prepared` 将 frame、maps、analysis、clock/tree、3D 一起准备；`reuse_frame` 可只更新结果，3D 失败独立返回错误 | CXX 返回完整 FrameAssets 身份及分项状态；Rust 整体交换前台数据 | 后台取预取或重建包后，前台发布前，均经 CXX 核对 step、attempt、sequence、分项及几何 revision。时间轴计划、预取键、帧和结果同时绑定 manifest 发布身份，同 attempt ID 的重新发布使旧场景失效。日志、完成指标和时钟阶段比较使用同一身份。结果复用要求可见 revision 一致；仅结果预取命中会丢弃备用几何。已定向复现并修复原替换行为。3D 独立报错仍随有效帧发布。实际窗口已用合成 Placement 和归档 TinyRocket Routing 的组合录制完成跨阶段替换和 LVS 联动。工具原生发布的多阶段录制待验 |
| RP-11 | `retained` 在跨 step 准备期间保留上一份可显示场景、相机和 phase，过期/error 时清除；逻辑或无 DIE 的结果也能完成替换 | CXX 旧/新帧资源及有效性；Rust 保留前台 batch 和镜头直到新帧就绪 | 跨阶段打开录制、验证阶段状态及准备帧共用后台请求；窗口持有上一批有效画布，目标有效后逐批发布。运行中或已失效的阶段拒绝发布并清除前台。定向覆盖不含 DIE 的过渡帧、上一画布及 3D epoch 保留、目标帧后替换和故障回退。 |
| RP-12 | `startup/loading` 支持独立窗口进度与 Studio 外部进度文件。准备第一帧后建窗，至少完整绘制一帧再发 ready | Rust 保留窗口、进度文件原子发布及 Studio 生命周期。CXX 恢复首批历史数据 | 已接通 Studio 与独立入口。定向用例覆盖首帧前保持 `loading`、下一帧发布 `ready`、进度文件发布失败时关闭窗口。AppImage Replay 目视确认启动后综合视图已可用，流程面板的准备对话框已关闭。 |
| RP-13 | `plan::StepPlan` 使用可信 clip hint，hint 不完整/畸形时整步回退到实际帧分类；折叠重复 checkpoint，保留 metric/subflow/final-change | CXX 提供帧/变更摘要；Rust 保留 clip 分类、显示时间和章节安排 | 保留 Rust；新摘要与旧 fallback 产生同一源帧边界 |
| RP-14 | Cinema/Inspect 分离源时间与展示时间；所有适用结果仍有顺序，短 reel 缺少地图家族时用已有项；filler 快速 sweep 保留精确 node seek | Rust 播放策略；CXX 返回真实可用数据和数量，不能为节奏补帧/补指标 | 保留 Rust；Cinema 切换前后源节点及 Inspect 时长一致 |
| RP-15 | timeline、step/subflow/completion 节点、play/pause/restart、0.25/0.5/1/2/4/8/32/64 倍速；键盘包含左右、Shift+左右、Space、Home/End、C、+/−、R | Rust 时钟/控件/快捷键；CXX 只接受明确帧目标 | 保留 Rust；正反 node、末尾重启、加载失败仍暂停、输入框不吞快捷键边界 |
| RP-16 | `focus/viewport2d/viewport3d_controls` 2D pan/zoom/fit、2D→3D Locate、自动/手动 orbit/pan/zoom/Z scale、镜头过渡和旋转 | Rust 相机/屏幕变换；CXX 返回一致世界范围/DBU/3D origin | 保留 Rust；双视图相同选中范围、极端坐标、暂停时相机/几何进度固定 |
| RP-17 | `SceneIndex` 按对象最终 bbox 与运动起点联合扫描范围建 RTree，排除未放置对象；2D 点击在当前 motion/reveal 状态按可见 bbox/最小面积选中限定种类 | CXX 空间树、精确帧 query/pick、当前选择身份；Rust 传世界点/展示进度并画选框 | 2D 画布从 CXX 空间树取得视口几何和拾取结果。Rust 按命中候选提供当前展示范围和捕获尺寸，CXX 过滤种类、精确判断相交并比较最小面积，面积计算覆盖 int64 坐标范围，等面积按下标稳定决胜。定向验证覆盖扫掠、未放置、隐藏、不可选种类和坐标极值 |
| RP-18 | `CanvasCache` 分 base/dynamic/highlight/ghost/deleted；低比例省略 track_grid；亚像素 Via 累积像素覆盖并按像素排序 | CXX 返回有界几何、分类和差分；Rust 保留像素级聚合、egui mesh/GPU cache | 普通 2D `CanvasCache::prepare` 接收 CXX 流式几何切片。条目含对象下标、DBU 包围盒、线段端点和线宽。正式录制与共享快照恢复共用 C++ 投影，保留 Slot、Fill 以及多边形 blockage；原生恢复的多边形顶点经 CXX 传入 2D mesh。3D Fill 沿现有 LOD 的 bbox 表达，Slot 继续属于 2D 平面辅助。无层 TRACKS 录为布局层 0。CXX 排除专用路由观察对象，按传入的开关过滤轨道线。Rust 将坐标投到屏幕并生成静态与动画 mesh。DRC Review 通过独立层查询获得有界范围。TinyRocket 首尾帧的旧新候选集合相同，原 R-tree 遍历顺序使 blockage、宏和布线相互遮挡。CXX 对常规 2D 按 floorplan、摆放、约束、信号布线、电源条带、标记分组，同组沿捕获对象键顺序。DRC Review 的限额仍优先保留 PDN。Rust 对被最小显示线宽放大的亚像素电源线按屏幕覆盖率调节透明度，并以全景、局部几何及报告高亮复核。定向用例核对全图、局部、空视口、轨道线和观察层过滤。TinyRocket Release 按 End 到完成帧、实际点击第三条 LVS RoutingOpen 并按 Home，截图已复核两类线路和粉色定位。TinyRocket 3D 全报告与同一单条选择已另行回放，预期高亮均出现。 |
| RP-19 | `Motion` 只对相邻兼容 Place 算法帧中相同 kind/master/orient/尺寸的对象平移动画；最多 128 trails；不改变捕获 Scene | backend 判定兼容帧和对象、输出起点；CXX 采样轨迹；Rust 计算插值与绘制 | 正式 loader 消费 backend 位移计划。Rust 适配层通过两份不可变捕获帧筛选实际位移，CXX 按距离及源顺序选最多 128 条轨迹。原有定向用例覆盖结构变化、正反帧及 int64 极值。缩放、暂停、倍速和真实画面待集中验收 |
| RP-20 | `Reveal` 按层、类型、位置稳定展开，filler 对角 tile sweep，reroute 只动画实际 net 几何变化；ghosts 表示被替换对象 | backend 输出新增、删除、替换及分组；Rust 分配展示间隔、渐变和生长曲线 | 正式 loader 消费 backend 展开计划。backend Rust 适配层匹配稳定 ID、排除路由观测、构建按层与位置排序的对象组；重布线改号后的等形状匹配和重复数由 CXX 处理。定向覆盖重复路线、Filler 对角次序、数字层序和负坐标。真实录制和画面待集中验收 |
| RP-21 | `gpu_animation/gpu_mesh` 每个场景编译一次 mesh/motion，逐帧仅改 uniform；六个 GPU slot 各仅持有当前 mesh；超设备预算回退 CPU | Rust GPU/software renderer 及设备预算；CXX DTO 不绑定 egui/wgpu | 保留 Rust；buffer 上限、禁 GPU、销毁/切帧不积累历史资源 |
| RP-22 | `scene3d::Metadata` 从本帧冻结层目录取 DBU/层 ID；legacy 全录制层词汇保证 Z 不跳，局部 origin/divisor 避免大坐标溢出 | CXX 同一帧 layer stack/3D 投影/简化；Rust camera/Z-scale/material 展示 | 部分：Binary v3 的层目录、单位和 die 走 CXX，legacy 由 Recording 复用的 LegacyReplaySession 在打开时持有同类目录。scene3d 不再通过 Rust reader 取设计目录。legacy 定向测试覆盖 DBU、首个存活 DIE、层顺序/类型/默认名称，以及打开后 sidecar 被移走仍复用会话。正式 3D 场景随帧建立 CXX 拾取数据，仅登记有稳定对象 ID 的精细项。Rust 发送相机射线、显隐、截层和播放进度，CXX 在有界对象集上执行同画面插值与最近命中。定向覆盖遮挡、显隐、渐入、图层过渡及斜向射线经过截层裁掉的上半部。普通 Replay 已由 CXX 决定局部原点和比例，并用同一投影处理图元、边界和覆盖层。3D 与 DRC 复用 CXX 历史层名解析。CXX 优先查精确名称，再匹配 ASCII 大小写，最后解读数字字符串。Rust 构建相机和材质使用的显示层高表。 3D、DRC 和展示副本复用 Recording 已验证来源的布局元数据，同一快照无需重复打开元数据块。已在真实 ECC 预布局与 TinyRocket 归档中目视复核本次投影 |
| RP-23 | `Scene3d::build` 按物理/动画/背景优先分预算，按 kind/layer/tile 合并溢出项；重要对象、active band、边界及 pin 到达单独保留 | CXX 3D geometry/budget/LOD 和简化状态；Rust GPU upload、屏幕提示和相机 | 正式 3D 场景构建调用 CXX 投影本帧范围和候选矩形，按预算返回精确对象与合并矩形。CXX 用局部坐标、原始 kind 和 layer 计算 tile key。CXX 决定可绘制类型、优先级、精细预算和活动层区间。Rust 提供本帧输入和显示层高，处理边界、Pin 动画、材质与 GPU 数据。定向验证重要对象优先、合并范围、上限及简化项无可选 ID。预算恰好容纳实际可绘制对象时保留全部精细几何。TinyRocket 末帧进入简化模式，LVS 定位及末帧截图与上次新版逐字节一致。现场布线录制与正式同源性能对照仍待验 |
| RP-24 | `route::RouteOverlay` 从当前帧提取分区/active 区域、逐层 congestion、overflow/demand/capacity、blocked 样本及 violation hotspots；跨帧保留仍适用的手动选择 | CXX 帧观察数据/空间查询/统计；Rust metric/layer 控件、颜色和热点 pulse | 正式帧准备将本帧路由观察值传给 CXX 按层归组，选默认 metric 和 layer，计算归一化数值、活动分区数、原始 violation 总数及有界热点。2D／3D 消费同一结果，Rust 保留显示样式、视口剪裁和跨帧手动选择。合成路由 Xvfb 已核对 Views、Capacity、隐藏和跨帧恢复。当前帧的 CXX 空间索引已接 2D 分区、逐层拥塞和热点查询，保留来源顺序、全帧计数和默认指标；热点视口留 12 px 边缘。iRT 在每次已有正常迭代采样点保存实际详细布线 box 和 dirty 状态，仍以汇合后的走线和违规组成该帧。录制发布定向用例核对从拥塞切到分区以及完成帧清除观察层。3D 的分区与当前层拥塞共用 CXX 索引。Rust 将相机视野分别投到地面和拥塞层，提交 DBU 查询范围。视野跨平面地平线或射线无有效交点时保留全帧候选。3D 热点继续使用 CXX 每帧最多 512 项的采样并作屏幕裁剪。ISPD18 sample3 真实布线由 ECC 发布录制，Studio 主进程启动服务已收到 ready。独立 Xvfb 通过时间轴节点查全局拥塞与详细迭代 1／4，核对 Capacity 跨帧保留、2D/3D 分区及热点一同隐藏和恢复、完成帧清除。打包 Studio 按钮和 CLI 同源新录制已通过真实窗口回放。真实录制的摄像机边缘和正式 Release 配对待验 |
| RP-25 | `analysis_data/geometry_analysis` 分析 v1/v2、compact net/instance 引用展开；原始 views/display assets/内嵌 DRC 回退；天线仅 antenna_check，RCX/DRC 仅本 step | CXX provider 加载、指纹、阶段过滤、去重和对象关联；Rust 列表、控件和标签 | 部分。冻结 v3 内嵌 DRC 和外部 DRC/天线/LVS/STA display rows 走 CXX。冻结 IR display 使用同一地图 cell 解码，内嵌 IR 样本复用 CXX IR 聚合。LVS 和 STA 保留逐条顺序与原始详情。Replay 继续按 Recording 校验来源和筛选 stage。独立 v1/v2 分析 JSON 由 backend 的有界 reader 读取，CXX 校验 schema 及紧凑引用，Rust FFI 用共享 schema 反序列化并填名称；目录、冻结视图和内嵌回退共用 CXX 阶段筛选。时间轴和完成帧先考虑冻结外部 DRC 记录，仅在没有显式明细时使用归档内嵌 DRC。时间轴从 CXX 读取内嵌记录数，不加载符号表、Net 表或逐条记录。含两种来源及仅计数报告的定向回归覆盖条目匹配和实际选中。EM、RCX 和功耗名称经共享 CXX 索引式 display 解码，功耗单元复用地图头和单元解码，按录制记录顺序配对名称。定向覆盖功耗单位、坐标、顺序与 RCX 阶段隔离。真实工具录像联动待验 |
| RP-26 | DRC/天线/LVS/EM/power 普通报告条目与 bbox/net/instance 关联；缺失对象有数量及本地诊断 bbox；power peak 来自最大有效记录 | CXX 与普通窗口共享分析 provider/关联算法；Rust 文本、颜色/图例和选择控件 | 正式 Replay 完成帧调用 CXX 名称索引解析实例、Net 与 Pin。保持局部报告矩形、缺失计数、原名优先及 Pin 最后一个冒号别名。后端适配层从历史帧选择报告实际引用的对象，避免把整帧跨桥复制。TinyRocket 实际 LVS 附加到同源归档录制，Xvfb 旧新均显示 131 条 RoutingOpen，并定位同一局部几何。12 月 10 日复验全报告与第三条 finding 两种同状态截图，3D 两次均出现相应高亮。普通窗口继续使用独立原生报告 provider，同一归档与 LVS 报告完成五轮旧新配对，归档为三个真实 DEF 阶段的重建。EM 3D 通过 CXX 冻结层目录将 bbox、segment 和点投影到记录的金属或 Cut 层，未解析层维持平面诊断。完成帧解析时由 CXX 合并已解析标记、位置、端点和线段的取景范围，并返回每个功耗视图的峰值记录下标。Rust 保存点击需要的范围及峰值提示。新版 Release 已用 GCD 实际布局的 iEMIR 测试工况，在同源两帧 Replay 中切换 VDD／VSS EM、单项定位、查看 VDD IR 和返回起始帧。功耗和正式 CLI 发布的同源覆盖待验。正式目录与选中数据共用 CXX `.gdisplay` 容器解析。目录只读元数据、记录数和索引边界，完整解码延至选中视图。记录损坏与索引损坏的区别待集中回归 |
| RP-27 | `drc_review` 依据物理 routing 层顺序逐层扫描/恢复，item 使用记录层，扫描时抑制背景眩光；无关联层不臆造 | CXX 层/违规空间数据和匹配；Rust review 时序、scan plane、glare 和 strip | 部分：DRC 层扫描的 v3 和 legacy 层目录均走 CXX。2D 切层按世界视口和目录中的物理层 ID 查 CXX 空间索引。DRC 标记在同一 CXX 目录中解析记录层，接受按名称、数字字符串或整数表达的层 ID。未知层不挂到 3D 金属层。空间查询保留布线和电源形状，每批最多 80,000 个，按底图顺序截断。定向覆盖带前导零和正号的数字别名、越界、筛选、绘制顺序和截断。违规标记按报告视图使用已解析的几何建立 CXX 索引。显式局部违规框优先，缺框时复用已解析参考对象的矩形，点击范围与标记来源一致。2D 用单一世界视口，3D 按层传入相机在标记绘制平面的范围；两者共用 CXX 标记索引、选中项及扫描层过滤。相机遇到地平线而无法界定平面时回退到该层标记；未分配层仅在 2D 显示。Replay 定向测试覆盖边缘相交、未知层及层扫描。真实逐层正反 seek、缺层和 2D/3D 同步扫描待验 |
| RP-28 | `timing` 合并同源 corner 的 setup/hold，按 analysis type/slack 排序；真实 net_arc 路径和 cell_arc Pin 区域分别表示，未解析保持缺失计数 | CXX 共享 STA provider、Pin 解析、Via 连通及路线；Rust 表格、播放与标签 | 部分。冻结 v3 和 legacy 的 Pin 与实际 Net/Via 范围均由 Recording 复用的 CXX 会话查询，STA/Filler 路由不再打开旧 DB。legacy 以 owner ID/path0/path1/path2 确定真实 Via 身份，跨层同 Via 连通/不同 Via 断路 fixture 通过。冻结 display 从 CXX 读取按类型标记的条目，保留原始详情和顺序。CXX 按 corner 归并 setup/hold，保留源顺序稳定处理等 slack 路径，缺 slack 项排在同类型末尾。Rust 用返回顺序移动原报告记录，时间轴仍只读取目录，按同一 backend corner 规则定名。Replay/Filler 缓存每 Net CXX graph，使用共享 BFS 和 backend 正交路径几何。报告点击的布局焦点包含解析后的信号绕行与 cell arc Pin 范围，定向覆盖端点连线以外的绕行。实际录制的分叉和跨视图联动待验 |
| RP-29 | `rcx` 不同 corner 共享同一实际 Net 几何；原名优先，SPEF 反斜线别名只接受唯一映射；电容值范围按当前 view | CXX 名称映射、Net 几何和缺失统计；Rust 扫光、色条和列表 | 冻结 v3 和 legacy 的 Net 解析及合并范围由 CXX 返回，backend 的 `RcxGeometry` 负责跨 corner 共享几何、范围和缺失计数。Viewer 消费该结果作动画和定位。CXX 为当前角点计算电容最小值和最大值，色条与画布共用范围；忽略缺失及非有限值。定向用例覆盖两种来源的跨 corner 共享、缺失、定位范围和 2D/3D 层 ID。新版 Release 已显示同一 GCD 实际布局 iRCX 的 25°C／80°C 输出，实际鼠标切换两个角点后各解析 325 个 Net，0 个未匹配，2D／3D 可见覆盖。大网与报告生命周期待验 |
| RP-30 | `ir/maps` 优先 frozen native display maps，否则录制 CSV；256 MiB preload budget，按项记录错误；IR 保留 network/layer/solver 数值/峰值 | CXX 地图输入、有效数值和采样、空间/层查询、缓存；Rust 0.18 s morph、色表/图例、自动或手动切图 | 部分。Replay CSV/layout 和 frozen display 均由 CXX 解码，IR 运算走共享 CXX 模块。CXX 枚举历史 CSV 目录并返回布局可用性。CXX 按数据集键合并冻结 display，校验单位并返回 Replay 地图序列。冻结地图可用时先选冻结地图，其余录制用 CSV。Rust 保留清单路径及大小检查、预载预算和 morph。Xvfb Placement 已分别回放冻结与 CSV 两种来源，并确认冻结地图覆盖同键归档后 2D/3D 热区和数值范围同时更新。IR 层网格从同批冻结资产映射提交给 CXX，合成 VDD/VSS 已在 Xvfb 验证 M1 峰值和全网色阶。IR 分析记录按网络隔离加载错误，失败的网络在自己的面板提示并保留正常亮度，成功网络继续显示。正反 map seek 和真实录制的正式配对待验。正式目录与选中数据共用 CXX `.gdisplay` 容器解析。目录只读元数据、记录数和索引边界，完整解码延至选中视图。记录损坏与索引损坏的区别待集中回归 |
| RP-31 | `clock` PostFloorplan/CTS 使用冻结 topology 的位置飞线，Filler 使用冻结实际路由；只消费 Net edges，保留 missing/error；2D/3D 同进度 | CXX 时钟 provider、拓扑、分支及真实路径；Rust 时序、枝级着色和演出 | 部分。冻结 v3 拓扑包由 CXX 按需解码，Filler 通过 Recording::timing_resolver 复用原生或 legacy CXX 端点和 Net/Via 查询。legacy 五个拓扑 sidecar 由 CXX 在同目录按表读取，将字节交由兼容 DTO 校验索引和 UTF-8。GCD20 CTS 归档和原版逐字节一致，覆盖损坏元数据、散列错误和越界 owner。Net／Cell 边的动画层级已由 CXX 按 Net 权重 1、Cell arc 权重 0 计算，飞线与冻结路线共用。阶段与 2D/3D 联动待集中验收。完成帧后台为时钟引用建立 CXX 定位索引。点击节点按冻结版次查询实例、IO Pin、线段、Via 和 Patch；返回去重对象与合并范围。TinyRocket 真实 post-CTS 布局经 iSTA 计算到达值，写入冻结时钟包。新版 Release 的两帧 Replay 已显示 Real delay、4,979 节点、3,828 sinks 和 0.016 ns skew，可折叠树及回到根；Home 后恢复早期几何。TinyRocket iCTS 重跑受 SRAM Liberty 引脚匹配阻塞。ICS55 GCD 用参考 PDK 的 N551P6M_ecos 和真实 TYP Liberty 成功执行原生 iCTS，工具四事件经 ECC publisher 生成五帧。新版 Replay 显示 41 节点、34 sinks、3 buffers 和 0.027 ns skew，End／Home 已复验。 |
| RP-32 | `clock_loader` Filler 路由异步可取消，只有 step+attempt 符合才接受；`clock_evolution` 比较到当前 step 为止的阶段，未知 arrival/skew 不补值 | CXX worker、拓扑汇总、历史来源及请求校验；Rust 树 UI、直方图和比较卡片 | 部分。Filler 复用已校验的 Recording 和 CXX 设计会话，Rust 管理取消和接收。前台按 step 与 attempt 接受结果，定向拒绝其他 attempt、其他步骤及已取消的覆盖层。正式阶段比较调用 CXX 汇总唯一 sink、buffer、有效 arrival、skew、max slew 和动画分层。Buffer 按实例名、owner、节点 ID 回退去重。Rust 保留按当前步骤截断的显示范围、直方图和卡片。TinyRocket 两帧真实布局已目视确认完成帧显示 iSTA 的 Real delay 树与直方图，Home 回到早期帧后完成结果消失。阶段间的延迟覆盖和 topology-only 比较待补 |
| RP-33 | `logic/report_stage` 从截至当前 frame 的最新 logical 文件显示 cell/net/port/area、类型和 interconnect family；formal 可显示 proven/not-equivalent/unknown 且无物理画布 | CXX 统一历史来源/帧 DTO；Rust 纯逻辑/报告 JSON 展示与动画，不要求原生 DB 存在 | Rust 保留呈现。真实 Yosys 综合与 Kepler Formal 的两阶段录制已从 Studio 打开，经 End/Home 验证综合卡片、等价证明及返回初始截图。诊断录制已通过 Studio 目录读取。物理阶段切换及缺值显示仍待验 |
| RP-34 | `ReplayLog` 冻结 attempt 日志，最多 64 MiB，gzip/index/time_basis、单调观测点及取消；按行末字节匹配观测点，UTF-8 lossy 解码；按播放时间二分截断，不泄露未来行；All/Key/follow 滚动 | Rust 可保留纯日志解析/展示；CXX 提供 verified log asset/attempt 生命周期，日志 worker 使用同一来源 token | 正式预取和播放按计划或已打开 Recording 的 attempt 读取。gzip 日志由 CXX 流式解码，忽略历史 CRC，保留 64 MiB 上限与取消检查。日志解析和绘制保留 Rust。反向 seek、缺 index/无同步说明、truncated、丢失/过期/取消 12 月 12 日补齐无索引冻结日志优先和未录制空状态。显式索引损坏仍报错。12 项定向测试和真实窗口通过。 |
| RP-35 | `step_metrics/metrics` 冻结 result_metrics 优先，legacy feature 只取本 attempt capture window；缺失值非零，comparison 仅依据明确 bound source | CXX 给冻结来源/原始值；Rust 按 step 选取和格式化。无需查询设计的汇总保留 Rust | 完成指标的 worker 与缓存按 step、attempt 绑定，筛选与格式化保留 Rust。canonical 优先、时间窗过期、非法值、未知基准不能合成 delta |
| RP-36 | `Dashboard/checklist` flow/QoR/checklist/engineering snapshot 和每步 frozen checklist 归并；custom flow 顺序和 exact step 过滤；watch 变化即 stale；旧 report 与 flow 不符清掉分数 | Studio 工程产物；Rust 可保留纯报告聚合和卡片；CXX 提供历史来源/attempt 状态与分项错误 | 保留 Rust；未来 step 隐藏、workspace-only check 保留、失败/unknown/advisory 区分 |
| RP-37 | `signoff_design/signoff_metrics/signoff_sources` 只读构造 Design 报告，按别名和优先级补已有参数/feature/corner/QoR/IPW；Unicode µW 归一化，未知结果不造值；不运行 EDA 工具 | Rust 可保留纯报告转换/单位与屏幕表格；文件允许来源由 Studio/backend 描述，不塞进 ECCDB | 保留 Rust；corner 配置、unit、缺源/畸形单源不掩盖其他可用 section |
| RP-38 | `signoff_cards/content/widgets/completion_results` Harden 完成且数据当前才显示；Design/QoR/Checklist 分卡、展开和滚动、顺序 reveal/slide、狭窗及播放控件可用 | Rust UI、屏幕测量、动效/滚动；CXX 仅提供报告/当前状态 | 保留 Rust；离开完成页后重进重启动画，过期/seek error 关闭成功签核 |
| RP-39 | `caption/events/sidebar/telemetry_drawer` 真实 phase/metric badge、阶段结果、分析导航、日志/dashboard 抽屉、紧凑 HUD；禁止无来源比较/漏出未来值 | Rust 布局/文案/格式；CXX 提供帧摘要和有效来源；不依赖旧 shape 表 | 保留 Rust；窄/宽布局、滚动、快捷键、完成卡与 HUD 互斥、数据可定位 |

### 容易继续二次开库的调用点

迁移时必须逐项替换，而不是仅改 `loader` 一个入口。

| 原版调用点 | 实际用途 | 目标依赖 |
|---|---|---|
| `data::scene_delta` → 原生 `replay_scene_objects` / legacy `scene_objects` | 从 Recording 缓存的 CXX 会话生成静态场景、Pin 平均值、连接和名称。原生 checkpoint 从共享投影逐对象转入 CXX 帧记录。旧录制仍由兼容 adapter 读取 | 下一步迁移帧对象持有及有界批次，保持各自历史对象键 |
| `data::shared_clock_tree/clock_tree` | 读取冻结或同次捕获的 clock tree | Replay verified source + clock provider，不借当前工程的后续树 |
| `scene3d::Metadata::open` | 层、DBU、DIE 与 native metadata | 当前帧 session 的目录；legacy 录制层词汇单独缓存 |
| `layer_focus::routing_layers` | DRC 扫描及 3D 焦点的物理层顺序 | 同一 frame 的 layer catalog |
| `analysis::resolve_routes` | timing_route Resolver 打开最终冻结几何 | 同帧共享原生几何/STA provider |
| `clock::load_until_cancelled` | Filler clock 实际布线支路 | 同帧共享 route resolver；可以异步、必须携带请求身份 |
| `rcx::RcxOverlay::load` | SPEF Net 名称与 wire/via 几何 | 同帧共享 Net 查询/别名目录 |
| `geometry_analysis::append_embedded_drc` | 从旧快照内嵌 DRC 回退 | backend legacy analysis adapter，替换数据源后保留回退语义 |
| `geometry_maps::discover/load_records` 的 Replay 调用 | native display/map/report sidecar | 共享分析 provider + 已登记来源，不创建新的物理设计会话 |

同一 attempt 的物理快照可被多个 provider 共享；一个 recording session 允许有不同 stage/source snapshot。约束是“一个来源只打开一次并复用”，不是全时间线强制共用一个不变 DB。

## 3. 待实施的 backend 合同

以下为目标合同，名称可随实现调整，当前不宣称已有这些 CXX API。

```cpp
struct ReplayFrameKey {
  uint64_t recording_generation;
  uint64_t request_generation;
  std::string attempt_id;
  uint32_t step;
  uint64_t sequence;
};

struct ReplayCapabilities {
  bool physical_bounds;
  bool native_design;
  bool exact_route_geometry;
  bool logical;
  bool report_only;
  bool clock;
  bool maps;
};

// 目录与恢复的数据归 C++；时长、相机、显示节奏归 Rust。
class ReplaySession {
 public:
  ReplayCatalog catalog() const;
  ReplayRequestId prepare(ReplayFrameKey, ReplayPrepareOptions);
  ReplayPollResult poll(ReplayRequestId);
  void prefetch(ReplayFrameKey, ReplayPrepareOptions);
  void cancel(ReplayRequestId);
  ReplayRenderBatch query(ReplayFrameKey, ViewportRequest);
  ReplayHit pick(ReplayFrameKey, ReplayPickRequest);
  ReplayOverlayBatch overlays(ReplayFrameKey, ReplayOverlayRequest);
  ReplayTransitionBatch transition(ReplayFrameKey, ViewportRequest);
  VerifiedAssetDescriptor asset(ReplayFrameKey, ReplayAssetKind);
};
```

`prepare` 的结果包含能力、帧摘要、设计来源、可选原生 session 引用、逻辑/分析/地图/clock/3D 的可用状态和错误。结果只在身份校验后整体发布。`query/overlays/transition` 返回的 batch 必须携带对应 `ReplayFrameKey`；纯报告阶段返回合法空物理批次和可用报告，不能判成开库失败。分析请求可再带 report/corner identity；3D 参数和预算是缓存 key 的一部分。

`transition` 返回已验证的前后对象引用、起终几何、变化类别和 swept bounds。Rust 可以使用这些已返回数据执行 easing/reveal、更新 GPU uniform。运动中 pick 必须使用相同 transition identity 和当前 progress；只对最终 bbox 命中会导致画面与点击不一致。旧框形录制按真实能力标记 bounds，不能声称已具备精确金属选择。

`VerifiedAssetDescriptor` 不是可任意复用的裸路径：至少包含来源类型、attempt、路径及大小清单和 session generation。日志、签核等 Rust provider 在发布结果时仍检查来源代际；也可以由 backend 返回已验证的只读内容。普通 Viewer 与 Replay 的分析 provider 共用解析/几何关联，Replay 再增加 stage/attempt/frame 过滤。

版本分别延续：核心三域 schema、Replay catalog/manifest/frame schema、分析/display source schema、backend cache schema/algorithm、CXX batch contract。改 replay frame 编码不应复用旧 `ecos.replay.v2` 名称；显示 sidecar 可重新构建，历史捕获原始数据不能用清 cache 恢复。兼容范围和转换工具在实际改版本前登记。

```mermaid
sequenceDiagram
  participant R as Rust Playback/UI
  participant B as C++ ReplaySession
  participant F as Verified Capture Sources
  participant D as Optional ECCDB Snapshot
  R->>B: prepare(attempt, sequence, generation)
  B->>F: 核对目录、attempt 和大小，恢复 checkpoint + deltas
  opt 录制包含原生快照
    B->>D: 打开或复用匹配来源的数据库
    D-->>B: 原始对象/连接/层目录
  end
  B->>B: 帧索引、分析关联、3D、过渡/预取
  B-->>R: 完整帧状态及身份、能力、分项错误
  R->>R: 验证身份，整体交换前台批次
  R->>B: query(viewport, layers, budget, frame key)
  B-->>R: 同帧有界 batch + transition data
  R->>R: 播放时间/镜头/屏幕动画/GPU 绘制
```

## 4. 全目录文件归属与参考测试

下列文件名均相对 `apps/chip-viewer-native/src/replay/`，每个原版 Rust/WGSL 文件应恰好出现一次。含内联测试的产品模块仍按产品主职责列出；测试和 shader 不是应搬入 C++ 的业务实现。

| 文件 | 阅读结论与目标去向 |
|---|---|
| `mod.rs` | ReplayApp 会话装配、每秒 current 检查、renderer 配置、更新循环；拆开 CXX 数据会话和 Rust presentation state |
| `data.rs` | catalog/Recording、验证、frame decode、seek、shared source；数据主体迁 CXX |
| `loader.rs` | worker、完整 Prepared、代际/预取及两份 recording cache；迁 CXX，Rust 保留轮询接线 |
| `cache.rs` | 解码 delta/checkpoint 预算和 LRU；迁 CXX |
| `integrity.rs` | 当前检查普通文件及登记大小；CXX 负责有上限的帧文件读取和解码 |
| `index.rs` | 当前对象及 swept bounds RTree；迁 CXX |
| `prefetch.rs` | 根据播放下一 clip 提出 speculative 请求；策略可留 Rust，执行/预算/取消归 CXX |
| `shared_scene.rs` | 旧 snapshot 全表展开、capture ID/Pin 关联；改 CXX adapter，有界服务 |
| `retained.rs` | 前台过渡和 frame current；Rust 留呈现，CXX 持有帧资源/有效性 |
| `startup.rs` | Studio readiness 握手和首帧窗口交接；留 Rust |
| `loading.rs` | 加载进度 UI、原子 status 写入；留 Rust，阶段来自 CXX |
| `plan.rs` | frame 摘要、fallback 分类、clip 源/显示映射；读取/摘要 CXX，显示计划 Rust |
| `cinema.rs` | Cinema/Inspect 策略、阶段节奏、地图家族/结果 reel；留 Rust |
| `playback.rs` | 时间与选择、pending request、完整结果交换；Rust 留播放，CXX 留 prepare/poll |
| `navigation.rs` | 键盘、step/subflow 前后与重启；留 Rust |
| `transport.rs` | timeline/log strip/playback 控件、时间码；留 Rust |
| `flow_stepper.rs` | 章节、标题、命令控件、stage 名称；留 Rust |
| `camera_plan.rs` | phase 镜头 preset、自动高度和 blend；留 Rust |
| `focus.rs` | backend 提供范围，Rust 设置 focus/fit/Locate 相机 |
| `caption.rs` | phase/headline、来源 badge、caption/HUD；留 Rust |
| `caption_metrics.rs` | metric 文本/高度/绘制；留 Rust |
| `step_metrics.rs` | frozen/legacy feature 选择和 current 绑定；来源 CXX，纯 metric 取舍/格式可留 Rust |
| `events.rs` | frame metric 事件控件；留 Rust |
| `canvas.rs` | Rust 画布、相机和绘制；将 SceneIndex、Scene 全表及 pick 改 CXX batch |
| `canvas3d.rs` | Rust 3D view、GPU/camera/同步进度；源 scene 改 CXX |
| `scene3d.rs` | layer metadata/origin、3D 简化/预算/几何投影；迁 CXX，DTO 与 GPU 类型解耦 |
| `batch.rs` | 场景遍历迁 CXX；像素 Via coverage、egui mesh 和屏幕样式留 Rust |
| `gpu_animation.rs` | 屏幕 mesh/motion 编译；留 Rust，消费 transition DTO |
| `gpu_mesh.rs` | GPU slots、buffer、uniform、设备限额/software fallback；留 Rust |
| `gpu_mesh.wgsl` | mesh/动画/色域 shader；留 Rust 渲染侧 |
| `motion.rs` | 对象差分/swept 信息 CXX；兼容规则以 fixture 保留；插值/trail 呈现 Rust |
| `reveal.rs` | capture 变化/分组字段 CXX；reveal/grow 时间和 ghost 呈现 Rust |
| `layer_focus.rs` | routing_layers 查询 CXX；phase/result style、过渡和 shader uniform 留 Rust |
| `layout.rs` | 2D/Split/3D 布局和 clock dock；留 Rust |
| `viewport2d.rs` | 2D 屏幕投影、pan、pick 坐标换算；留 Rust；世界点发 CXX |
| `viewport3d_controls.rs` | orbit/fit/Z-scale/Locate 控件；留 Rust |
| `verification_effects.rs` | pin arrival 与 verification sweep 屏幕特效；留 Rust |
| `overlays3d.rs` | overlay 投影到 renderer、mesh/legend/caption；几何/采样 CXX，屏幕绘制 Rust |
| `analysis.rs` | views/selection 和控制 UI Rust；报告解析、geometry resolve/route/peak 数据 CXX |
| `analysis_data.rs` | analysis schema/compact 引用/stage 归属 CXX；view 展示秒数 Rust |
| `analysis_overlay.rs` | 样式、投影、标签/动效 Rust；原始 geometry/route/map CXX |
| `geometry_analysis.rs` | native display/legacy DRC 到规范分析记录；迁 CXX provider |
| `maps.rs` | source discovery/preload/cache/采样 CXX；选择、图例/morph/paint Rust |
| `ir.rs` | IR source/network/layer 关联 CXX；控件/色带/绘制 Rust |
| `timing.rs` | corner 与真实 source–sink route/Pin 关联 CXX；path 动效/屏幕标签/配色 Rust |
| `timing_effects.rs` | 真实 clock route 解析 CXX；anchors/comet/bead 绘制 Rust |
| `rcx.rs` | SPEF 别名/几何成员/共享 Net 范围 CXX；电容着色/扫光 Rust |
| `clock.rs` | frozen clock 拓扑/实际 route CXX；枝级样式/paint Rust |
| `clock_loader.rs` | 可取消 provider worker、step/attempt 结果校验迁 CXX |
| `clock_evolution.rs` | 历史 clock 读取/统计 CXX；比较视图、直方图布局 Rust |
| `clock_evolution_card.rs` | clock 结果卡片与文本/布局；留 Rust |
| `drc_review.rs` | physical layer/item 关联 CXX；scan 时序、caption、glare 和绘制 Rust |
| `route.rs` | router process objects/范围/统计 CXX；overlay 控件/颜色/pulse/paint Rust |
| `dashboard.rs` | 纯流程报告/卡片可留 Rust；recording/current 访问改会话来源描述 |
| `checklist.rs` | frozen checklist/legacy 精确 step 过滤；纯 JSON 留 Rust，来源校验由会话统一 |
| `completion_results.rs` | completion clock/analysis 更新、播放呈现；留 Rust，数据请求 CXX |
| `log.rs` | 纯冻结日志解码/检索/异步/展示可留 Rust；去掉独立 Recording，通过验证资产取源 |
| `log_scroll.rs` | 手动/跟随/反向日志滚动；留 Rust |
| `logic.rs` | latest logical source 由 CXX 帧描述提供；纯逻辑报告画面留 Rust |
| `report_stage.rs` | report-only、formal/logic/raw report 渲染；留 Rust |
| `signoff_cards.rs` | 三卡、入场/顺序/完成呈现；留 Rust |
| `signoff_content.rs` | Design/QoR/Checklist 屏幕内容和表格；留 Rust |
| `signoff_design.rs` | 无设计查询的现有报告汇总/格式可留 Rust；读取来源走已验证描述 |
| `signoff_metrics.rs` | 纯报告 metric alias/priority/source 归一化可留 Rust；不成为 DB 字段 |
| `signoff_report.rs` | QoR/checklist 纯 JSON→UI 记录转换；留 Rust |
| `signoff_sources.rs` | 已有 STA/IPW 报告只读补值、单位；可留 Rust，读文件受 session/source 合同约束 |
| `signoff_widgets.rs` | 字体/颜色/row/notice/badge；留 Rust |
| `sidebar.rs` | analysis/map 控件和阶段指标；留 Rust |
| `telemetry_drawer.rs` | results/flow/log 视图及布局；留 Rust |
| `widgets.rs` | selection follow、状态勾选、格式化；留 Rust |
| `console_style.rs` | 面板/控件主题；留 Rust |
| `metrics.rs` | 基于明确来源的 comparison/格式；留 Rust |
| `analysis_tests.rs` | 复用 settle、corner、peak、局部 bbox/缺失关联；数据断言需再经 CXX |
| `choreography_visual_test.rs` | 保留 Rust choreography 视觉 fixture；新源须实际重跑并审图 |
| `cinema_pacing_tests.rs` | 保留 Cinema 时长/地图家族/路由节奏策略断言 |
| `cinema_visual_test.rs` | Cinema 布局/过程视觉基线；新源实际回放 |
| `clock_evolution_visual_test.rs` | clock 比较/历史演化视觉基线 |
| `clock_tests.rs` | 分枝、Pin 身份和 Via 层数据移植为 CXX 对照；Rust 保留绘制断言 |
| `console_visual_test.rs` | Replay console/HUD 视觉基线 |
| `dashboard_tests.rs` | QoR 权威值、custom flow、frozen 覆盖、stale/unknown/watch；保留 Rust |
| `data_tests.rs` | decode/restore/attempt/current/相同时间戳；新 CXX reader 必须重建相同 fixture |
| `drc_review_tests.rs` | 物理层顺序、缺失关联和 glare；数据 CXX/UI Rust 分开验收 |
| `hud_tests.rs` | HUD/抽屉/签核互斥与布局；保留 Rust |
| `ir_validation.rs` | 真实 IR 输入、solver 数值、2D/3D 图像；新 provider 重跑 |
| `layer_focus_tests.rs` | phase/result focus 风格/层行为；保留 Rust，数据源接 CXX |
| `layer_validation.rs` | 真实层高/交互视觉验收；新 provider 重跑 |
| `playback_tests.rs` | 时间/导航/双视图/retain/请求替换等完整状态机回归；接线后重跑 |
| `shared_geometry_tests.rs` | 指纹/side files/shared clock/map/current 和 native binary 兼容；新 reader 重跑 |
| `shared_scene_tests.rs` | 静态 hydrate/分析以及 delta 修改保持；CXX parity fixture |
| `signoff_cards_tests.rs` | 控件可点击、逐卡 reveal/scroll/窄窗和极小边界；保留 Rust |
| `signoff_design_tests.rs` | metric/corner/unit/source 优先级、畸形/缺源和只读汇总；保留 Rust |
| `signoff_effects_visual_test.rs` | 签核动效截图基线；保留 Rust |
| `signoff_report_tests.rs` | unknown/advisory 与 failure 分离；保留 Rust |
| `signoff_visual_test.rs` | 完成卡片视觉基线；保留 Rust |
| `timing_validation.rs` | 真实 STA routed geometry、端点和图像；新 provider 必跑 |
| `transition_visual_test.rs` | 跨阶段/保留前台/动画过渡视觉基线 |
| `ui_validation.rs` | 真实 Replay GUI 控件/呈现验收，不能由退出码代替图像核查 |
| `validation_tests.rs` | 真实 workspace 随机 seek/frozen 数据签名及 decode profile；新后端对照 |

`signoff_metric_rules.json` 是纯报告别名/优先级规则输入，当前由 Rust 汇总使用，继续版本化随 Viewer 分发；修改规则要验证已知值/未知值和 alias 优先级。`chipgeom-format/src/replay.rs`、`replay_object.rs`、`replay_analysis.rs` 是已有持久化合同及参考解码/状态机；Rust 兼容 reader 可保留作基线，CXX 以 fixture 验证同等解析，不把它们整体移入 ECCDB。

## 5. 实施和验收任务

依赖主计划 CV-01 的 native session/source、CV-02/03 的 query/pick/身份，以及 CV-04 的共享 provider。可先独立实现历史 reader/恢复 fixture，然后接实际 Viewer。

| 任务 | 验收输入/操作 | 必须记录的断言和产物 |
|---|---|---|
| RPT-01 录制 reader/版本 | v1/v2、JSON/gzip、base checkpoint、shared/frozen geometry、diagnostic/report-only/logical | 完整目录/能力/身份、坏文件错误来源；旧 schema 兼容和新 schema 明确版本 |
| RPT-02 恢复及缓存 | 同一录制按顺序、反向、固定随机种子及同 timestamp 的精确 sequence 恢复 | Scene 完整对象/touched/deleted/restored 签名相等；取消不发布半场景，cache hit/bytes/淘汰 |
| RPT-03 native snapshot 复用 | 同帧 STA/RCX/clock/map/3D 都请求设计数据 | 原生开库计数按 source 限制；Rust 全量 shape、connectivity hydrate 和 SceneIndex 构建计数为 0 |
| RPT-04 异步与前台交换 | 延迟 A 请求，提交 B/C；prefetch 再 foreground；rerun 改 pointer；关 3D/结果时切帧 | 2D/3D/分析/clock/map/selected 的同帧身份；旧请求不覆盖，前台保留到整体交换，错误清楚 |
| RPT-05 世界几何/LOD/pick | 小型 motion/reveal/reroute/filler fixture，运动中 pan/zoom/pick；同源最大实际录制 | swept bounds 查询、对象次序/ID、动态命中及原始末帧一致；简化能力和 exact 能力显式 |
| RPT-06 分析/阶段 | 同 snapshot 普通窗口与 Replay，跨 corner、DRC layer scan、天线、RCX 别名、IR/clock 演化 | 共享 provider 结果一致；局部错误范围、真实 Via、missing/unknown、无未来数据 |
| RPT-07 Rust 全交互 | Xvfb+真实输入：播放暂停/倍速、拖 timeline、前后节点、Cinema/Inspect、2D/Split/3D、pan/zoom/fit/Locate、选择/图层/overlay、日志/卡片滚动 | 无标题栏关键帧 PNG、trace+帧身份；逐张视觉复核画布、面板、选中、标尺/图例和错误状态 |
| RPT-08 外部生命周期 | Studio 进度握手、打开失败/首帧、flow Running/rerun、frozen 缺失、关闭/再打开、report-only | 一次 ready 在首帧之后；失败不悬挂；没有 DB 的阶段可用；不写工程报告/不运行 EDA |
| RPT-09 Release 性能 | 正式原版/新入口，同一 catalog/checksum/trace，至少五轮，缓存状态明确 | prepare/verify/decode/restore/index/3D/provider/marshal/首帧/seek P50/P95、wall/CPU、峰值 RSS、cache 命中及语义签名；格式转换单列 |

原版现成的高价值回归包括 `latest_seek_restores_exact_target_without_accepting_old_work`、`cross_step_seek_retains_front_buffer_until_atomic_swap_and_clears_it_on_error`、`frame_sequence_takes_priority_over_ambiguous_node_timestamp`、`dual_view_loads_one_revision_and_pause_keeps_camera_and_geometry_progress`、`shared_checkpoint_mutations_survive_empty_non_checkpoint_frames`、`configured_corners_roll_up_and_ipw_units_match_cli`。必须通过新 CXX 路径运行相关断言，不能只运行未改动的旧 Rust 实现后标完成。

完整 routed ISPD2019 test10 只有设计几何时，可以验收最大规模恢复/投影与模拟编辑过渡；它不能代替真实多阶段 Replay、STA/IR/clock 来源或 EDA 算法过程录制。需要另登记真实 catalog/attempt/checksum、包含的阶段/能力和缺少的输入。原版 `#[ignore]` 的 real-workspace/visual validation 需要所要求的 fixture 和显示环境；未提供时必须保留“未执行”，不以 workspace 普通单测通过代替。

本轮交付到这里属于审计补全。后续主计划、架构和用例应按本表 RP/RPT 编号逐项登记“原生接口完成 / 产品接线完成 / GUI 与性能验收完成”，三种状态分别更新。

## 6. 关键源码定位

下表按 Studio 仓库路径标注源码位置；本目录与审计基线没有差异。后续实现导致行号变化时仍以对应声明及基线提交为审计证据。

| 核查内容 | 源码入口 |
|---|---|
| Replay 窗口、flow/current 和 presentation state | ReplayApp（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/mod.rs:105`） |
| 录制校验与恢复 | Recording::open（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/data.rs:441`）、scene_delta/seek_frame_if（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/data.rs:528`） |
| 后台 latest-request-wins、预取与完整结果 | Loader worker（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/loader.rs:136`）、prepare（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/loader.rs:247`） |
| 旧全量 shape/连接表展开 | shared_scene::hydrate（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/shared_scene.rs:31`） |
| 历史场景、delta 与帧合同 | chipgeom-format Replay（`ecos-studio/ecos/chip-viewer/crates/chipgeom-format/src/replay.rs:128`） |
| 带 swept bounds 的空间树 | SceneIndex::build（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/index.rs:29`） |
| 3D metadata、层目录与简化 | Metadata::open（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/scene3d.rs:22`）、Scene3d::build（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/scene3d.rs:167`） |
| 路由过程观察与 overlay | RouteOverlay::from_scene（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/route.rs:29`） |
| 阶段过滤及 compact 分析引用 | analysis_data::load/expand_references（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/analysis_data.rs:15`） |
| 地图及 frozen source 选择 | ReplayMaps::from_record（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/maps.rs:76`） |
| 纯日志/签核展示 | ReplayLog（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/log.rs:122`）、Dashboard::load（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/dashboard.rs:107`） |
| Studio 首帧 readiness | prepare_for_launch/finish_startup（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/startup.rs:25`） |

真实 writer 生成的 v3 权威夹具覆盖冻结设计范围、内嵌 DRC 和时钟，以及未登记 display 附件和大小变动的拒绝。该定向测试由 `Recording` 和 CXX 元数据／报告入口执行。完整 GCD 探针还需要其 21 阶段录制。

### RP-24、RP-30 生产调用复核

现场布线的生产者为 iRT 原生采样，ECC 发布实际中间帧及权威完成帧。Studio 时间轴按 sequence 选择。sample3 由真实 ECC CLI 生成九帧录制，AppImage 的 Replay 按钮读取这份工作区。Xvfb 鼠标选择全局布线和详细迭代，End／Home 切到完成／输入帧。回到输入帧后按空格连续播放，按同一 attempt 检查 0 至 8 所有帧，并等异步完成再核对最终布局。2D／3D 实际画面、选中帧与旧 DB 零调用已复核。RP-30 的放置热图已由默认 2D 和 3D 绘制入口向 CXX 地图索引请求视口内单元，保持输入的稳定行列顺序、归一化值及原有渐变。3D 以色阶最低和最高两个标高界定保守查询范围，过地平线时保留全图行为。

RP-30 的 IR 动画在后台载入后把网络的各层和全层格网交给 CXX 显露索引。揭幕对应同一全图顺序，改变视角时只裁剪返回的已揭幕单元。最大原始 mV 的最后一个并列单元为峰值，在其揭幕且进入当前视口时显示。2D 使用平面视口，3D 使用相机在底平面的投影，跨地平线沿用全图。Rust 负责色阶、图例、标注和网络交叉淡入。

RP-25 的报告错误按来源显示。有效的 inline view 与时间轴在可选冻结目录读取失败时保持，单一资产的头、单位或载荷错误均显示来源，并继续加载其它资产。按数据集键选取最后一份可用资产，录制身份和已登记文件检查保持。功耗实例名表损坏时保留单元值及位置。整份主报告索引与核心帧数据继续按既有合同校验。


### RP-24／26 布线热点和报告覆盖层的视口

详细布线热点按本帧标高层分组，用对应画面平面与 12 pt 脉冲边距从 CXX 查询。候选最终按全帧抽样顺序返回。未知层沿用场景默认标高，各层无法计算有限视口时用该层整个样本。索引与绘制共用负坐标中点语义。

EM 的每条记录沿其冻结物理层查询，未知层以及 LVS、天线和功耗的平面报告使用底平面。CXX 查询候选后按稳定报告顺序提交 Rust。保持单条选择直接绘制和原有功耗峰值；STA 和 RCX 保持各自的绘制语义。STA 数据路径使用一份分层索引筛选，时钟、单条详情和跨层 Via 保守显示。RCX 各角点复用按 Net 生成的 CXX 描边及其分层索引。实际录像和旧新版画面对照仍待集中验收。
