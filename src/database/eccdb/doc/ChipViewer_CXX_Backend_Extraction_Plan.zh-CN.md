# ECCDB 核心与 ChipViewer CXX Backend 设计和迁移计划

## 当前入口与退役范围

Viewer、Probe 和单测均使用 CXX backend 与 ECCDB。Studio 集成分支的 R1 移除了旧库打开回退，R2–R4 移除了旧 crate、构建开关、分析与渲染支路和专属夹具。宏预览与整组提交、布线源记录平移通过会话执行。Rust 不再发送逐图形编辑 JSON，工程保存、放弃、同步仍通过控制目录与 Studio 协作。外部报告、录制及 Bus 等 companion 数据继续独立读取。历史版本仅从独立检出构建。下方带日期的旧基线描述用于追溯，接手以本节和 R0–R5 表为准。

R5 已完成 Linux Viewer 编译、原生 Probe 查询、安装包内 Viewer 的真实拖动保存重开、普通 3D 拾取、软件渲染、外部 DRC 刷新、查询与 Replay 对照。远景纹理和 Replay 布线遮挡仍有差异。Electron 已删除旧布局 RPC、只读投影启动分支、逐图形命令接收端及重复的 DEF 和 masters 解析，保留工程版本校验、控制命令和报告联动。已用当前 Linux 包从 Studio 打开 ECC CLI 现场生成的 sample3 录制，并在两个编辑窗口验证冲突、同步、再次发布和重开。ICS55 已经接通 iPW 至 iEMIR，验证功耗、EM、IR 和 Replay 地图。仍待补齐可比的旧版编辑保存测量。结果、截图和环境只记录在工作区 daily。

## 2026-12-12 ECCDB 上游选取后的接入

[公共几何计划](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md#上游选取的实施结果)记录 GDS SDK 标志、LEF/DEF 和适配器拆分及 Replay 采集缓存。ChipViewer 继续通过 CXX 会话读取现行格式，CXX 持有 Overview、Shape 索引和 LOD。真实窗口已复验查询、布线拖动并保存重开，以及 Replay 报告定位和帧切换。

## 阶段快照交付边界

Studio 独立锁定原生 Viewer 源码。ECC 的阶段发布端通过新版 ecc-tools Python 绑定转交暂存包给同版 Viewer。几何、LOD 和 PNG 绘制仍归 CXX backend。若单独安装的 ECC 仍携带旧工具，输出的历史 Tech 与 Netlist 块无法打开。ECC 的并行 STA 入口在派发前读取 bundle 的 64 字节头。仅在写 bundle 时填入前 60 字节的 CRC 字段，满足这一入口。ECCDB 与 Viewer 不做 CRC 校验，数据块 CRC 保持为零。旧工作流可选的快照复用要求历史显示块，现行格式走重新发布路径。需由 ECC 的发行流程升级依赖，验证完整流程后再分发。仓库内不增加旧格式读取路径。

## 2026-12-12 两仓维护范围

本任务维护 ecc-tools 和 ecos-studio。独立的 ecc 工作流仓库仅用于核对调用契约与依赖版本，其 Python 改动、合并及发布交给上游维护。保留 ecc 子模块工作树既有改动，当前不推进子模块指针。Viewer 的 CXX 接口和构建接线归 Studio。Studio 用 ecos/chip-viewer/ecc-tools.rev 单独锁定 Viewer 所用源码。开发构建、CI 与打包须使用同一份提交，先验证本地干净检出，再分别验证各平台打包。分发前必须确保该提交可从 ecc-tools 上游取得。外部 ECC 运行时仍按其自身版本配套，不能把新版 SDK 单独替换进旧 CLI。依赖本机 ecc 未提交修改才成立的结果，不计为两仓独立接通。

## 2026-12-12 读档职责调整

三域和 v3 的常规打开以可信的工具产物为输入，只恢复数据、派生状态和索引，保留格式与寻址边界检查。全量业务检查由诊断或测试显式调用。保持布线布局、文件格式、编辑时校验和 CXX 的 LOD 边界不变。

## 2026-12-12 真实拖动编辑

独立编辑支持宏拖动、框选、暂存拖入、保护对象、取消与放弃修改。选中线段或 Via 再拖动，松手走 CXX 提交。范围限于源记录平移，不保证相邻布线连通。工程写回与旧版提交速度未验证。

## 2026-12-12 原生窗口 Release 对照

窗口验收覆盖普通 2D/3D、选中及搜索、布线与宏编辑、报告刷新、LVS 回放和两种渲染后端。已修复 CAN-10 轮廓悬停、3D 截层顶面及 RP-34 无索引日志来源。默认 Release 在本批普通、查询、Replay 对照中旧库 trace 为空。在这一历史基线中仍有对照 crate，已于 R4 移除。

test10 远景首屏回退，主耗时为打开会话。远景拖动响应和峰值内存改善。后续分开处理开库耗时、远景纹理与 Replay 遮挡差异。当前结果不覆盖最终 AppImage、全部 Electron 操作及等价编辑性能，不能据此关闭整个迁移计划。

## 2026-12-12 公共头与 Studio 接入

[目录收敛](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md#22-公共目录和依赖收敛)已迁移 Studio CXX 的逻辑端点、设计 ID、空间查询和工艺规则引用。Cargo 跟踪 ECCDB 的 index 目录。CXX 的源对象投影和选择键继续留在 Studio。旧头路径和原生同义接口已取消，两仓需要配套构建。

## 2026-12-12 现行会话与归档

当前接手先查[全库精简实施](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md#21-2026-12-12-全库精简实施)。文本、三文件和 v3 的完整设计统一交给 CXX 持有的 ChipSession。归档要求调整为三文件 13/7/23 和 v3 Netlist 1.2。旧格式接入从范围中移除。Electron 检查容器与块头，CXX 负责宏暂存、按源记录投影、拾取与布线编辑。Rust 管理手势、选择面板及 Escape。旧章节所述格式与兼容要求仅作历史记录。

本批已重建 Release Viewer，对 Slot、Fill、Via 和布线修改进行了 Xvfb 真实操作与截图复核。三段 trace 的旧库记录均为空。此结果仅覆盖这些入口，大设计性能、AppImage 及全矩阵对比未随本批重测。

## 迁移总览（2026-12-10）

**当前处在正式入口替换阶段。** 独立 Probe 已默认通过 CXX backend 和 ECCDB 访问，workspace smoke 使用新版查询及进程 RSS。Probe 已对 test10 v3 完成单版本 Release 测量。普通窗口已能直接打开 ECCDB，用 CXX 会话绘制、查询、选中和编辑设计。宏保存、实际 ECC 重跑后的 Studio Replay、ECC 预布局原生录制及 TinyRocket 归档报告定位已有真实窗口证据。默认构建的 Viewer 状态已移除旧 DB 句柄。Linux Release 的未裁剪符号表中有零个 `ChipViewDb` 方法实现。普通窗口和 Replay 的时钟树把父子邻接、深度和子树统计交由 CXX。Rust 继续适配既有报告记录和界面图。剩余接线集中在画布细节、报告联动、编辑失败恢复与 Replay 2D／3D 覆盖层。实际 iRT 中间帧已接发布和 Studio 时间轴，sample3 的 Xvfb 回放已有证据。所有生产入口的旧 DB 调用审计、安装包和最终性能对照仍待验收。

本次核对的是两仓工作树，包含未提交实现。ECCDB 为 `refactor/eccdb-v2@4b600f87e`，Studio 为 `yell/eccdb_v2@2f1a33fc`。C++ 实现在 Studio 的 `ecos/chip-viewer/crates/chip-view-backend/cpp/`，该 crate 当前仍是未跟踪目录。ECCDB 三域容器为 v2，Tech/Library/Design schema 为 12/6/19。Viewer Binary v3 归档按独立版本序列兼容。

### 2026-12-09 源码复核与剩余工作分组

本次复核直接沿 Studio service、`ChipViewerApp::open`、`PreparedViewer::prepare_native`、`NativeCanvasScene::open`、`LoadedViewer` 及 CXX `BackendSession` 查询调用链核对，没有把 bridge 声明或审计表单独算作已接通。

- **已形成的主干。** 普通 2D/3D、精确视口、概览、选择、搜索、连接、布线投影、宏放置及多类报告查询使用 CXX 会话。分析 loader 和报告后台测试使用原生 fixture。

- **旁置报告晚发布已接线（CV-04、AE-01／02、ST-01／02）。** 直接打开三域或单文件 v3，以及带 geometry companion 打开时，都把设计旁的 `display.manifest` 登记到同一份监视清单。读取时沿已识别的权威路径，支持非标准 v3 后缀。新增回归检查晚发布后收到实际 DRC finding。仅旁置目录变化会刷新分析及报告状态，并保留现有 CXX 会话。设计文件或 companion 同时变化仍触发完整重载。12 月 10 日在同一个 AppImage Release 以裸三域、非标准后缀 v3、三域加 companion 分别完成 Xvfb，核对 GCD MET1 finding 发布、损坏、移除与相机和 epoch 保持。

- **仍需实现的主批次。** 在已完成的报告自动刷新、软件绘制隔离及宏编辑 Sync 恢复之上，继续关闭普通画布和编辑的剩余行为，核对剩余报告定位与 Replay 2D／3D 覆盖层。已接通的现场布线录制需要在集中验收补完整 ECC CLI 和桌面入口。界面布局、交互状态、相机、时间轴和像素绘制继续由 Rust 持有，设计访问、几何投影、命中/定位和派生数据查询进入 CXX。

- **测试状态。** 之前完成的 Electron 服务 105 项与类型检查、ECC CLI 18 项、部分 Studio/Release/Xvfb 交互记录仍有效。旁置报告监视定向已通过。真实 v3（非标准后缀）、裸三域和 companion 三种入口均验证了晚发布、损坏、移除及保持同一个 CXX 会话。所有剩余功能接线后再统一执行完整回归、真实 headless 交互/视觉审查及同源旧新 Release/RSS 对照。

- **旧 DB 退役进展。** 图形 DTO 与 owner 类型标签由 chip-model 提供，普通窗口与 Replay 的时钟图由 Rust 适配记录及 CXX 拓扑。v3 测试夹具归 eccdb-reader/tests/support，Viewer 和 Probe 已移除旧 crate。

### ChipViewer 旧 ChipViewDb 实现彻底退役计划（2026-12-13）

目标是新版 ChipViewer 的源码、所有 Cargo feature、单测和打包图均不含旧库。历史对照由独立检出提供。

| 阶段 | 工作范围 | 完成条件 |
|---|---|---|
| R0 调用面冻结 | 以 Studio 集成分支为准，按正式窗口、默认/可选渲染器、重载与错误回退、后台 worker、宏编辑、报告、Replay、Probe、测试/基准区分引用。逐条登记 `chip_view_db`/`ChipViewDb` 消费者和当前触发条件 | 清单覆盖 `ecos/chip-viewer` 全仓源码、构建脚本和正常入口；明确每项是迁移、删弃或独立基线工具；不把 isolated test 或零 trace 记成删除 |
| R1 唯一原生打开路径 | 删除 `app.rs` 在原生来源缺失时的 `ChipViewDb::open_auto` 回退。整理 `snapshot_reload.rs` 的成功/失败、dirty 草稿和错误状态，使其只打开 CXX session。`native_canvas.rs` 中旧快照对照逻辑转成独立比较程序/旧分支，不进入 native app | 正常打开、重载、后台加载和失败回退均接受当前 ECCDB 输入并保持既有状态语义；默认程序不再包含旧 DB 打开路径 |
| R2 原生宏与渲染保留、旧支路删除 | 宏打开、选取、放置、碰撞和重载已有 CXX `NativeMacroPlacement`/`BackendSession` 实现；删除 `macro_staging.rs` 里仅供 test/legacy-comparison 的 ChipViewDb helper。旧 `app/cpu`、`gpu_tile_worker`、`heatmap_composition` 按 module gate 只在测试/对照编译；正式 `Software`/`EguiOnly` 使用原生 CanvasScene，故删除旧数据库渲染实现和专属回归。保留几何算法、绘制策略等不依赖旧 DB 的纯单测 | 宏编辑和安全渲染模式继续使用 native session；以原生 fixture 覆盖宏选择、编辑、碰撞和 Software/EguiOnly 启动，确认不需要旧 shape index |
| R3 原生分析保留、Legacy 数据源删除 | `analysis_loader.rs`、`search_worker.rs`、`timing.rs`、`clock_tree` 和 diagnostics 已有 native `BackendSession`/外部报告路径。移除 `AnalysisDesign::Legacy`、`TimingSource::Legacy`、旧 ClockTree 查询、旧搜索请求字段和所有 `cfg(test)` 的 ChipViewDb 分支。保留 JSON/CSV/manifest 报告解析，它们不是旧 DB | 原生入口继续覆盖 DRC、天线、LVS、STA、时钟、搜索与地图，既有对应功能测试继续由原生 session 或报告 fixture 验证 |
| R4 测试与依赖图退役 | 将保留的 CPU/宏/时钟用例改为原生会话 fixture；删除不可迁移的旧实现专属测试、`legacy-comparison` feature、native app/probe 对 `chip-view-db` 的依赖及 workspace 成员；清理仅服务旧 crate 的文件和 Cargo.lock | `rg`/Cargo metadata 确认 ChipViewer workspace、Studio 正常构建、测试与打包图不含 `chip-view-db` 源码或依赖。旧版性能基线从独立旧 commit/worktree 生成，不从新版保留旧实现 |
| R5 集中验收 | 在新默认构建和最终安装包验证所有正式入口，包括 GPU/CPU 如仍受支持、3D、报告、Replay、重载、宏/布线编辑、失败回退与后台任务。对比独立旧版同源 Release 的功能结果、耗时和 RSS | 功能矩阵通过；生产二进制静态依赖和动态 trace 均无旧 DB 构造、打开、查询、索引或全量 shape/owner 重建；旧新 Release 数据和环境配对，证据归 workspace daily |

**实施顺序与边界。** 先做 R0 源码审计并更新调用清单，再按 R1–R4 连续迁移与删除，最后统一执行 R5。旧版本只允许在独立旧 commit/worktree 中用于对照，不可通过 feature 或旧 crate 留在新版产品仓库。Probe 若是新版工具，也迁移到 CXX backend；旧 Probe 性能基线同样由独立旧 commit 运行。SDK、报告数据文件和 Replay 输入不是 `ChipViewDb`，不因退役旧数据库而删除。开始时不扩大到 ECCDB 非 Viewer 服务清理。

**R0 消费者审计。** Studio `19e1151d` 的 Viewer 和 Probe 源码有 37 个文件、112 行旧类型或模块引用。逐点查看 `app.rs` 模块 gate、宏暂存与 placement API、Analysis/Search/Timing/ClockTree source enum 后确认：这些主要是 `cfg(test)` 或 `legacy-comparison` 下的旧参考实现。正式宏、报告/搜索和时钟路径已有 CXX backend/native-session 实现；`app/cpu` 旧 scene/raster 只由对应测试/对照 gate 装载，普通 Software/EguiOnly 安全模式使用 native canvas。正常启动和 snapshot reload 的回退已在 Studio 本地提交 `a7ff02aa` 删除。原生能力已有产品调用。R2–R4 已完成，R5 由当前接手说明跟踪。

| 范围 | 退役内容 | 保留行为 |
|---|---|---|
| R1 打开、重载与对照 | app.rs、snapshot_reload.rs 的 open_auto 和 native_canvas.rs 的双库比较 | 原生输入解析、失败保留原会话、独立旧提交对照 |
| R2 渲染、编辑 | app/cpu 测试/对照实现、旧 tile worker、macro_staging 的 ChipViewDb helper | 原生画布、安全渲染、宏事务及摆放查询已是正式路径，按原生 fixture 保留测试 |
| R3 分析 | analysis_loader、search_worker、timing、clock_tree 的 Legacy enum/cases 和旧 DB 测试 fixture | CXX 几何查询及独立 JSON/CSV 报告读取；外部报告格式不属于 ChipViewDb |
| R4 测试与依赖 | general、geometry_maps 和旧渲染夹具、Probe legacy 模块与 Cargo 依赖 | 用原生会话覆盖产品行为，保留独立格式与报告消费者 |

- **ME-11／13 同窗口 Sync 失败恢复。** Studio 按同步编号保留候选发布版本。Viewer 后台打开失败或停止等待时保留旧会话与已采用编号。保存以已采用编号的工程版本提交，从而保留 ECC CLI 的冲突判定。

- **ECCDB 回滚快照精简。** C 与 Python 事务的内存克隆保存权威设计、报告 pack 和显式概览网格配置。事务开始时跳过 Render 与 Overview 投影的生成，兼容调用可稍后按需生成派生瓦片。

### 本轮功能接线（2026-12-10）

- RP-28／29 Replay STA 按冻结路径的物理层及底平面范围查询 CXX 索引。播放顺序、时钟描边、单条详情和跨层保守范围保持。RCX 的路由描边端点在 CXX 生成，Net 与按层索引由各角点共享。
- 已为旧 DB 退役验收增加打开、几何查询、索引构建及构造事件。用显式旧 Probe 验证四类事件均会记录，同源的默认 Probe 四项均为零。真实窗口验收工具按相同口径记录。

### 本轮功能接线（2026-12-09）

- RP-24 的布线过程热点由 CXX 按每个物理标高的视口取得。保留整帧抽样及脉冲序号，视口跨地平线时对应层回退。RP-26 的天线、LVS、EM 和功耗报告绘制按当前世界视口或 3D 报告平面查询 CXX 索引，保留原报告行序、显露和单条定位。


- RP-25 冻结报告的索引或内嵌 DRC 读取失败时，Replay 保留已加载的独立报告及其时间轴，在结果面板显示来源错误。单个归档资产的头、单位或载荷失败后继续加载其余报告。功耗实例名表损坏时保留位置、值和绘制，使用单元编号标注。


- RP-07 原生三域与 v3 的共享 checkpoint 使用录制端同一个 C++ 投影遍历。Viewer 将每个历史对象直接转换为 CXX 记录，录制端将相同对象写入既有 JSON 合同。对象键继续对历史 delta 稳定。


- ST-07／20／29 的按层引用从 ECCDB 物理层目录判断 Via 层归属。返回稳定的源句柄、整形 bounds、epoch 和二次过滤前的候选数。Viewer 的精确几何仍由 CXX backend 根据原始实体展开。iMJ 与 C／Python 通用几何调用沿用兼容 payload。
- ECC 工作流的可编辑 v3 输入请求 `native_design`，跳过历史 Render 与 Overview。旁置报告发布缺少阶段元数据时，使用 `global_only` 查询 DBU。Python `full` 和 `viewer_first_frame` 继续为需要旧归档投影的调用方提供兼容模式。


- RP-30 Replay IR 的具值格网、稳定揭幕次序和峰值由 CXX 在载入时索引。普通 2D 与 3D 底平面按视口、选中层或全层及播放进度查询格网。保留全网色阶、切换淡入和有界视口缺失时的全图行为。

- RP-30 普通 Replay 2D／3D 热图按视口向 CXX 地图索引请求格网。保留已有稳定行列顺序、色阶、渐变和地图缓存预算。3D 跨地平线时回退全图。集中回放核对显示、平移及切图。

- CV-07 的 `ecc chipview` 和 Studio DEF View 以实际发布的 ECCDB 为入口。CLI 找不到 `design.edb` 时识别唯一非标准设计名，三域显式传 Tech／Library／Design。DEF View 不再以旧投影清单报告成功。

- CV-01／04／05 的 Studio 普通阶段查看、宏编辑与编辑 Sync 共享权威设计预检。仅发布旧投影时，Electron 在准备 Viewer 或打开编辑 workspace 前提示重新生成。只有 companion 路径的阶段仍可发现旁置设计。普通 DRC 由分析 worker 读取内嵌结果、阶段 JSON、companion 声明或旁置 display 目录。缺少报告时布局保持可用，分析侧栏显示原因。

- CV-04 的旁置报告刷新覆盖直接打开三域、单文件 v3 和 companion 启动。缺少 DRC 时显示未发布，损坏的 catalog 显示读取错误。

- ST-03／CAN-14 从 ECCDB 返回实际 DEF VERSION，Viewer Diagnostics 和 Probe 使用同一字段。三域 Design 19 保存该可选属性并读取 15／16／17／18；v3 Global 1.1 使用现有 version symbol 位置。旧文件可由显式 companion 提供版本。

- CAN-06／ST-22 的粗细两档概览均纳入已摆放实例、Halo 与 Row。精细概览也从 CXX 侧的空间查询加入 Slot、polygon Fill 和跨层 Via Fill。摆放编辑延续当前会话概览与范围失效。

- CAN-13 普通标尺由 CXX 返回正交吸附点。精细视口允许基础矩形和本视口已画出的实例 Pin／OBS 参加吸附；等待精细批次、概览和隐藏细节时按当前画面退化。地图的选中单元仍可吸附。

- RP-02／10 的时间轴、缓存和帧发布已接入同一 manifest 发布身份。同 attempt ID 原子换档后，CXX 拒绝旧录制，普通切帧和仅结果更新均不能消费旧预取。日志、完成指标及时钟阶段比较沿用同一身份。

- ST-14/18/19/20/21 已接普通 Viewer 的已放置 Pin 展开。ECCDB 提供实例端子与 LEF PORT 的归属、坐标变换和分层 Via 遍历，CXX backend 直接构建按类型排序的 Pin 图形及 Via 来源，供拾取、STA、时钟、引导线和 2D/3D 使用。旧 Python payload 保留既有接口。
- CAN-04/10 普通画布的 Segment、Via、Patch、Polygon、Rect 和 Point exact payload 展开及精确 hit-test 已迁入 `chip-view-backend/cpp/geometry_projection.*`。CXX 从 ECCDB 权威存储读取源记录并维护自己的 Shape 索引，ECCDB 旧展示服务已退役。native session 40 项 Debug 回归和 ASan/UBSan 回归通过；同源 GUI 字段/像素复核待集中验收。

- CV-01/02 的 Binary v3 原生打开已跳过历史 Render 与 Overview 块，普通画布、Probe 和 Replay 使用同一 CXX 会话恢复权威设计。CXX 生成自己的 LOD。独立 v3 另存和 ECC 流程发布均写出无旧投影的原生归档，Tech/Library schema 保持 12/6，Design schema 18 补齐 DEF 扩展。旧新版交互及性能仍按集中验收执行。
- CV-06 已接三域共享 checkpoint。ECC 登记 Tech、Library、Design 三个文件及大小，Replay 通过 CXX 会话打开并查询层和 Die，三域报告从登记的 sidecar 读取。v3 继续支持内嵌 DRC、时钟和轻量元数据。

- 先合并剩余功能接线，真实 GUI、视觉和性能集中验收后置。CXX Replay DRC 违规标记已接报告视图索引，按视口、物理层和选中项返回标记。两视图共用层解析。RP-27 的正式 3D 渲染也按各物理层的标记平面查询视口范围，无法界定平面时对该层回退。
- RP-19/20 的普通 Replay loader 已消费 backend 摆放位移与逐组展开计划。CXX 负责轨迹采样和重布线等价记录匹配，backend Rust 适配捕获对象与组序，Rust GUI 按播放时钟绘制。定向验证通过，真实录像回放待做。
- RP-22 正式 Replay 3D 点击使用当前帧的 CXX 拾取数据。CXX 按播放进度和可见性查询并返回最近的对象。Rust 提供相机射线及显示状态。定向测试覆盖斜向点击和截层裁掉的上半部，真实窗口复验待做。
- RP-26／27／28／29 Replay 完成帧的报告取景范围、功耗峰值和 RCX 色阶由 CXX 返回。缺显式违规框的 DRC 条目，把 CXX 已解析的历史几何同时用于标记索引和点击定位。RP-30 单个 IR 网络加载失败时仅该视图显示原因，其余网络继续使用可用数据。
- RP-31/32 Replay 的飞线和冻结时钟路由复用 CXX 动画分层，阶段卡片从 CXX 接收去重计数、有效 arrival、skew 与 slew。阶段限制、直方图和屏幕卡片由 Rust 保留。
- ST-09/29 原生 Probe 接入实际候选计数、容器版本及分域 schema、历史 delta 和兼容时钟目录。普通画布的逻辑层渐进预览已接 Halo 和 Row。
- RP-28 Replay 完成帧的 STA provider 已经由 CXX 按 corner 归并 setup/hold 并稳定排序，仅返回原报告条目的顺序。Rust 保留报告条目适配、时间轴和绘制。
- ST-25／RP-26／RP-30 的正式地图目录、Replay 时间轴和完成帧共用 CXX display 容器头与索引解析。后端适配层只映射原文件，目录读取元数据和记录数，选中后才解码格网或记录。普通报告和 STA 按当前会话权威路径找旁置 `display.manifest`，合并显式 companion。Replay 继续使用已登记的冻结目录。
- CAN-18 普通窗口在释放渲染资源前通知在途 CXX 视口查询取消。Xvfb 回放可指定 GPU、Software 或 EguiOnly，读取 eframe 实际启动的 renderer，并验证 WGPU 启动失败后的安全模式重启。已在小设计 Debug GUI 核对四组模式及回退后正常关闭。
- RP-23 正式 Replay 3D 的对象筛选、精细预算、优先级、合并 tile 和活动层区间均由 CXX 决定。Rust 提供本帧输入及显示层高，保留材质、动画和 GPU 提交。恰好达到预算时，边界或未放置实例不占精细槽位。
- CXX Replay 布线观察层提供 2D 分区、拥塞和热点视口查询。3D 的分区与当前层拥塞也使用同一索引，3D 热点使用有界采样。iRT 正常详细布线采样保留真实分区和该轮 dirty 状态，由既有 scope 更新进 Replay。现场录制的产品回放留在验收批次。
- 普通 3D 远景保留 CXX 概览并叠加有界高亮，选择及关联 Net 的变更参与缓存失效。普通 STA 卡片按当前角点与筛选分页；报告解码和全局排序仍由 CXX 执行。
- 普通 DRC、天线、LVS 的在途加载已绑定 CXX 几何 epoch。布局变更后拒绝迟到结果并清除旧版定位，保留已经加载的统计。普通报告继续按步骤、声明路径、数据单位和会话几何 epoch 处理。按用户要求撤销跨发布设计 SHA-256 绑定，并移除 Viewer、Replay、Studio 及 ECCDB 归档的内容校验。两份 Rust reader、C++ ECCDB、Studio 和 ECC 并行 STA 预检均忽略 v3 历史 CRC 与整包摘要，归档继续校验结构、解码长度及分域依赖。录制继续校验 attempt、文件大小和格式。旧 Replay gzip 帧和日志使用 CXX 流式解码，忽略 CRC trailer 值并保留截断、长度上限及取消检查。签核包登记路径及大小，Replay 的 LEC 卡片保留文件名和大小。未布线引导线在 CXX 会话内缓存，普通画布按视口和 Net 类别查询。
- ST-17 连接分页、ST-22 持久 LOD 缓存作为大设计与启动优化单列。原版及当前 Selection 面板均只显示六条连接预览。
- CAN-11 普通 Selection 面板已从 CXX 显示实际路由 Net 名、类型、几何 epoch、master／Site 与可用的 owner flags。切层选择 Via、实例移动后刷新详情的定向回归通过。布线路径的可选 DEF 字段、可读 owner 类型、实际 Pin 局部名和来源句柄已接正式 Selection 和 Probe。All 和 Net 搜索读取 ECCDB 别名，Pin 搜索包含仅有 Via 的顶层端口和两类连接。近景 OBS 按实例及源序号使用独立会话句柄，已接 2D/3D、详情、高亮与 Probe。Halo 与 Row 的直接拾取及按实际范围绘制已接入。DEF Slot、polygon fill、Via fill 已从 ECCDB 接入画布和 Probe；三域 Design 18 及 v3 Floorplan chunk 1.1 保留相应权威字段。Replay 同批接入原生 Slot、Fill、polygon blockage 和无层 TRACKS；Probe 网格目录返回 ECCDB 源 ID、层 ID、mask 与 SAMEMASK。继续核对普通视口的网格展开、真实图形和帧行为。
- ME-01 的 Studio 宏暂存清单由 CXX 读取及验证 schema。普通打开和重载共用解析入口；Sync 收到坏清单时保留当前会话及草稿。已通过宏编辑定向回归，集中回放待验。
- ME-11/13 已接同窗口 Sync。Studio 提供当前发布设计和独立宏位置文件，Viewer 仅在 CXX 会话完整打开后提交新会话并采用编号，后续保存按该编号使用对应工程 revision。失败保留当前草稿。已复验同一工程两个原生编辑窗口的版本冲突与同步恢复。普通和 Probe 的默认构建已通过编译检查，生产调用零使用仍需按最终标准运行审计。

### 已经接通到哪里

| 范围 | 正式入口及已有证据 | 剩余工作 |
|---|---|---|
| CV-01 打开与重载 | 三域、v3、LEF/DEF 及带权威文件的 manifest 进入原生会话。打开失败保留原会话，已删除旧库句柄。已有 test10 打开、三域原子重载和宏保存重开记录 | 逐条覆盖错误、重载、后台和回退路径，汇总默认构建旧 DB 调用点与运行计数 |
| CV-02/03 画布与查询 | CXX 供应视口图形、LOD、层目录、搜索、点击和框选结果。当前 CXX Session 拥有普通画布的 primary 和有序框选 ID、Replace/Add/Toggle/Clear 状态及截断标记。当前 Release 两宏 manifest 正常入口已用鼠标验证 U1 点选、owner/bounds 详情、Replace/Add/Toggle 框选与 Escape 清空；三组件 GUI fixture 中 U0 宏及 Halo、U1、U_UNPLACED 加选为四个唯一句柄，Toggle 原区域后清空，视觉及旧 DB trace 均通过。异步重载回归确认失败时保留旧 session 选择，成功替换后新 session 为空选择。当前 AppImage 还验证关闭 Instances 显示类后拖框返回空集合；先选 U1 再隐藏后，详情仍保留且画布不绘制对象，符合原版行为。`invalidate_after_edit` 定向测试确认移动被选中的实例后 primary ID 保持、CXX 详情 bounds 更新到新位置。物理层规则已由 CXX 接入普通窗口提示。布线 Via 的名称、层序与默认标记已通过普通选择链路的定向用例。普通 2D exact 已使用设计线宽和端帽延伸量，并保留凹多边形缺口。实例 Pin 过孔命中、矩形空心填充和普通 3D 近景拾取已有定向证据 | 普通 Canvas selection 状态已迁至 CXX。继续验证编辑后真实 GUI 刷新、复杂对象、隐藏状态下 Search/Clock overlay、Overview/3D 高亮及像素 parity。宏编辑暂存工具选择仍由其独立编辑会话维护 |
| CV-04 报告与地图 | 普通窗口已接 CXX DRC/天线/LVS finding 解码和位置索引，STA、IR/功耗及 3D 有产品入口。旧 IR JSON 的读取、校验和采样聚合已移入 backend。EM 和 RCX 普通地图已调用 CXX 格网接口，RCX 复用当前会话解析 Net。普通功耗图和 Replay 可显示 iPW 报告中的未匹配实例数。TinyRocket 的 131 条 RoutingOpen 有定位截图。2026-12-09 Release GUI 以原始 GCD `output.def` 和 ICsprout55 PDK 重新生成当前 schema 三域，并加载来自同一 GCD run 的 15 条 `metal_short` finding；稳定帧绘制 9,741 个 primitive，侧栏 15/15，双击 finding 显示原始 bounds 和 nets。ECC CLI `chipview` 入口已有真实 Viewer 回放。Studio AppImage 正常打开 workspace 的 DRC 流程卡，并由 `chipViewerService` 按快照中的已提交 step 传入原生三域和 DRC JSON/CSV；Xvfb 中用 None/All 清除并恢复 15 条 finding，旧 DB trace 为零 | Studio workspace 是用 ECC `commit_engineering_snapshot` 从 ledger 发布的完成态 DRC 快照；三域设计与 finding 来自同一归档 GCD run，provider JSON/CSV 为临时标准化产物，未重新运行 DRC solver。普通 DRC 已回放手动重载、损坏 JSON 保留统计及修复恢复。原生重载清除上份天线和 LVS 的选中行，LVS 已经修复前后 Release 视觉对照。仍需真实报告发布换版、晚到结果、端点歧义、缺失来源、IR/EM/RCX 跨视图定位及同源报告旧版 parity 与性能 |
| CV-05 宏编辑 | CXX 已处理拖动、组吸附、摆放规划、提交及历史。三域和 v3 经真实 CLI 发布、冲突拒绝和重开已有记录 | 普通窗口的暂存状态、碰撞和历史已由 CXX 管理。宏点选和框选已接 CXX，Rust 合并有序选择。继续核对编辑后投影失效与关闭错误路径 |
| CV-06 Replay | CXX 已接 checkpoint/delta、请求取消、帧身份校验、历史空间查询。TinyRocket 组合录制已验证跨阶段和 LVS 定位。冻结地图与工作区同名资产的隔离有定向回归 | 原生和旧录制的共享 checkpoint 已改为 CXX 结构化批次。CXX 恢复会话已持有最近成功恢复的帧，Rust 消费共享对象表并准备部分侧车批次。已用真实综合和 LEC 录制验证 ECC 重跑后 Studio Replay 按钮打开新版。此前 Release 已复跑 TinyRocket 物理归档和 LVS 定位。常规 2D 已从 CXX 接收有序几何，定向用例覆盖 track、路由观察和局部视口。ECC 现场生成的四帧预布局录制经 Studio Replay 完成合成到物理布局切换及返回，旧 DB 构造为零。3D 世界范围、精确矩形和溢出 tile 已接到 CXX。Replay 3D 和 DRC 已共用 CXX 历史层别名解析。剩余报告定位、现场布线录制和集中验收仍开放 |
| CV-07/08 交付与验收 | 当前工作树 Release Viewer 与 Release ECCDB core 已打入本地 AppImage。Xvfb 从 Studio 阶段入口打开布局并通过真实 Replay 按钮切换到 749 对象的预布局帧，关闭 Viewer 和两个 Studio 窗口后退出 0，legacy trace 为零。提取该包的 Viewer 后通过真实点选与 Replace/Add/Toggle/Clear 鼠标验收，legacy trace 为零。当前 Release routed test10 完成五组旧新版首屏、平移和 RSS 对照。 | 当前 AppImage 上的宏拖动保存、报告定位与 Replay 全行为复验。精细 LOD、搜索、选择边界失效、编辑刷新及报告/Replay 的同源旧新版测量和全生产调用 trace 仍开放 |

[画布审计](ChipViewer_Audit_Canvas.zh-CN.md) · [分析与编辑审计](ChipViewer_Audit_Analysis_Edit.zh-CN.md) · [Replay 审计](ChipViewer_Audit_Replay.zh-CN.md) · [存储审计](ChipViewer_Audit_Storage.zh-CN.md)

### Rust、CXX 与 ECCDB 的职责

| 层 | 应持有的数据与行为 | 以“点击报告定位”为例 |
|---|---|---|
| Studio / ECC 工具 | Studio 发现工作区的设计与报告、启动窗口。工具生成报告，ECC CLI 校验工程 revision、发布和通知下游 | Studio 将当前阶段的权威布局和报告来源传给 Viewer |
| Rust Viewer | 窗口、手势、相机、面板、时间轴、加载提示、GPU 资源和绘制。可持有当前屏幕需要的返回批次 | 传出报告项和视口，按返回范围移动相机并绘制高亮 |
| C++ backend，经 CXX 调用 | 持有 ECCDB 会话，将对象投影为 shape/LOD，管理 Viewer 空间索引、报告解析与对象关联、编辑草稿、派生缓存失效和历史帧查询 | 按当前设计 revision 或录制 attempt/frame 解出对象、矩形与缺失项 |
| ECCDB core | 持有 Tech/Library/Design、网线/Via/实例的原始记录、权威修改和必要索引，负责三域持久化 | 供应被关联的原始对象、设计单位和通用空间候选查询。Viewer exact payload 与 hit-test 已转入 backend；旧 payload API 保留兼容 |

### 接下来按什么顺序做

1. **CV-07/CV-04 DRC 来源接线已完成。** CXX 保留 ECC 统计 JSON 的规则和层计数，按需从 display 补充可定位矩形。普通窗口提示仅有计数的情况。已有定向测试覆盖仅统计、统计与 display 并存、损坏 display 和 v3 内嵌读取。2026-12-09 Release GUI 以原始 GCD 布局和真实 finding 记录完成点击、All/None 与物理层显隐回放，ECC CLI 与 Studio AppImage flow card 的正常 Viewer 入口均完成 Xvfb 回放，旧 DB trace 为零。回放使用临时标准化的报告 JSON/CSV，solver 未重跑。普通窗口的 DRC 手动重载已验证新增报告、损坏报告和恢复。LVS 与天线的报告行选择随重载清除。真实发布换版与同源旧版 parity 待验。
2. **补普通窗口剩余语义。** 层规则、布线 Via 详情、2D 线宽、端帽数据和凹多边形已接线。实例 Pin Via 来源和普通矩形填充已接通。普通 3D 已接近景 Pin 拾取。普通 2D 跨 LOD 高亮已接线。普通 STA 的数据和时钟路径已用实际 Pin PORT 层限定支路入口。宏暂存碰撞、撤销、重做和丢弃已接 CXX。连续加框选保留首个对齐参考。编辑后 Pin、OBS、Halo、STA 端点和未布线引导线已有定向证据。12 月 10 日打包 Release 的真实窗口回放验证隐藏全部物理层时拾取 M1 下方实例、恢复图层后重新选中 MID 路由，以及 Z-Cut 100% 后命中实例；跨层 Via、旋转视角遮挡与预算耗尽组合仍待集中 GUI 验收。AE-24 至 AE-26 已通过同一物理输入的双时钟夹具验证树与布局双向定位及关图失效，已接通未布线时钟网按端口定位，真实 TinyRocket CTS 同源布局也通过 Xvfb 树节点定位和关图复核。继续覆盖带时序的 CTS Replay 及编辑后的重定位。AE-20 已按 CXX geometry epoch 拒绝本会话编辑后的旧功耗叠图，跨产物报告版本留待实际工具重跑核对。每项对照原版正常入口，记录 CXX 返回字段、Rust 消费位置和已有证据。
3. **补 Replay 帧持有与产品流程。** 从 `replay_frames.rs::apply_delta`、Loader 和历史视口消费者向两端追踪，当前 CXX 已持有最近成功恢复的帧并处理取消。Replay 的 2D DRC 分层扫描已从 CXX 取得有限的可见形状。逻辑及签核流程已完成真实工具重跑和 Studio 打开。常规 2D 已接 CXX 的有序几何批次。真实 ECC 预布局录制已在 Studio 回放。Replay 3D 世界坐标和 tile 分组已接 CXX，3D 与 DRC 共用 CXX 层别名解析。Replay 的 DRC 时间轴和完成帧已统一冻结报告回退顺序。Replay EM 3D 使用冻结物理层，STA 报告点击范围包含实际绕行和 cell arc Pin 区域。继续核对其余报告投影，再推进 CV-07 正式构建和打包。ISPD18 sample3 已用 ECC Python 布线入口和正式 attempt 发布，Studio 主进程启动服务收到首画面 ready。独立 Xvfb 窗口点选真实路由节点，核对全局拥塞、详细布线分区及完成帧。使用当前 ECCDB Release Python 绑定，ECC CLI `--from routing --to routing` 已成功生成 sample3 九帧录制。打包 Studio 从该真实工作区的 Replay 按钮启动，鼠标点选全局与详细布线，End／Home 切到完成与输入帧。该录制的旧新 Release 配对仍待验。Replay 时钟图定位已接完成帧的 CXX 索引，TinyRocket CTS 拓扑回放已复核节点定位。
4. **继续完成 ST-29 / ST-08 / ST-09 Probe 与 CPU 渐进查询。** Probe 默认已走共用 DesignAuthority 和 CXX BackendSession，支持权威 v3、三域及 manifest。Site/Master/技术和设计 Via 摘要已从 ECCDB 经 CXX 返回；CLI point/viewport/nearest/name/owner 和 Linux RSS 可测。cold sample 已使用 ECCDB stratified query 并明确标 approximate。test10 结果详见 Probe JSON。ST-08 已在普通原生画布接入有界精细批次和取消，routed test10 连续缩放已通过实际回放。冷索引构建仍可继续供后继请求使用。ST-09 已在普通原生画布接入物理层和逻辑层实例抽样，等待精细查询时绘制当前视口的样本。物理层和逻辑层已放置实例样本经同一查询 worker 返回，routed test10 Release GUI 实测先显示 268 个预览 primitive。普通原生画布的大设计路径已接入按层及层内有序发布精细前缀，候选与顶点预算按全视口累计。单层 ECCDB payload 仍一次构建，逻辑层已接实例、Halo 和 Row 的抽样。ST-10 已接入 CXX 会话的精细视口候选复用，定向覆盖同窗口、缩小、重叠与不相交平移，以及摆放编辑失效。候选额度约束已命中的数据库实体，内部索引访问数仍未提供。ST-20 的 Via 放置朝向、mask、阵列行列与步距已由 CXX 接入选择详情和 Probe，三层阵列同源点选定向通过。ST-21 已修复未放置实例导致整个引导线批次丢失，以及 IO Via 未计入端点范围的问题。ST-18 普通 STA 路径端点通过 CXX 批量查询，真实 TinyRocket STA 报告已在 Release 窗口加载并操作第二条路径，修复卡片重绘与时钟端点文案，专用回放通过，旧 DB trace 为零；新旧逐路径 pin/shape parity 和 STA 性能对照仍开放。Probe 的按名连接和全量流式导出已接通，Release routed test10 导出 3,957,499 条端点、507 MiB JSON、15.87 s 和峰值 RSS 3,736,780 KiB，条数与同会话摘要一致。默认报告不生成连接明细，输出 I/O 错误会中止 CXX 遍历。Probe 已报告实际容器版本及各域 schema，精确视口增加 ECCDB 返回的空间候选数，历史 delta 与原生摆放历史分别报告，普通 Viewer、Replay 和 Probe 共用时钟扩展读取。物理层冷抽样报告实际检查的记录数，索引内部节点访问量、旧内存计量口径和集中对照仍开放。
5. **集中验收。** 用最终旧新 Release 回放相同操作，在 Xvfb 中逐张检查首帧、操作后和异步完成后的画面；核对旧 DB 构造及生产调用，汇总耗时和峰值 RSS。

## 1. 目标

### 2026-12-10 正式功能复核

本阶段以新版正式入口可完成用户操作为验收依据。截图用于确认布局、选中、红线、报告和错误提示是否可见。配色、网格纹理与原版有差异时记入结果。只有差异影响识别或操作时列为功能问题。集中性能对照按代表性工作流执行。

| 范围 | 正常产品入口及覆盖 | 仍开放 |
| --- | --- | --- |
| 普通画布、搜索与检查 | `ChipViewerApp` 原生加载和原子重载，`NativeCanvasScene` 的 2D、层／类开关、LOD、命中、框选、详情与连接，`native_scene_3d` 的 CXX 线射拾取，`search_worker` 的 All/Net/Instance/Pin/Bus/Group | 已在普通窗口复验 Pin 查找、定位、连接高亮、跨 LOD 和 3D 图层开关与截层下的拾取。跨层 Via 等组合仍待回放。独立三域和 v3 另存已发布当前 Bus 附件，重开可直接搜索 |
| 报告和地图 | `analysis_loader` 由原生会话启动，实际入口覆盖 DRC、天线、LVS、STA、时钟、IR、功耗、EM、RCX。裸 ECCDB 旁置报告晚发布、损坏、移除已有窗口证据。GCD iEMIR／iRCX 和 TinyRocket 多角 iSTA 报告已完成普通窗口交互；GCD 同源报告及 TinyRocket 时钟到达值已从原生 Replay 回放。ICS55 GCD 的 STA 和原生 iCTS Replay 已补验 | ICS55 测试副本补齐 CTS 电源连接、校正摆放后通过 iPW 至 iEMIR 严格接点检查。正式工艺提取参数及 TinyRocket iCTS 重跑仍开放。 |
| 宏编辑与保存 | Viewer 的原生摆放工具、预览、批量校验、提交与历史已接 CXX；独立快照及 Studio/ECC 发布、关闭与重开已接正式链路 | 三域宏编辑已在 Release 用键盘撤销、重做，点击保存后重开保留位置。两个窗口同时编辑时，旧版本保存被拒，Sync 后可保存并重开。随另存的外部来源仍有补验场景 |
| Replay | `--replay`、Studio Replay 按钮从 CXX 恢复帧，支持时间轴和 2D/3D 报告及路由观察。sample3 的 ECC CLI 录制、Studio 按钮、拥塞和详细布线已回放；TinyRocket LVS 的 3D 全报告和单条定位已确认 | 原版 Release 不能直接打开新 sample3 录制。该限制影响旧格式性能对照，已保存当前产品验收证据 |
| Backend 缓存与退役 | CXX 会话持有粗 LOD、投影和索引并在编辑后失效。Viewer／Probe 默认 normal 依赖树无旧 crate；真实运行探针已有零事件 | 三域及 v3 的粗 Overview、图层和类别统计已接 CXX 磁盘缓存。真实窗口、最终包与配对性能待集中验收。旧 crate 已从所有 Cargo 目标删除。ECCDB 的旧概览绑定已退役，阶段缩略图走原生 Viewer |

### 2026-12-10 退役与核心构建接手点

几何核心精简按[实施规划](ECCDB_Geometry_Storage_Survey.zh-CN.md#8-几何核心精简实施规划)推进。先完成 Library Port/OBS 源几何与直接消费者的纵向迁移，再转回 CXX Wire/PDN/Via 编辑，用实际寻址需求决定其余 Design 域的存储。

- **Viewer Shape 索引移交**。Viewer 和 Probe 的分层 Shape 索引实现位于 Studio CXX backend，按源几何代次懒重建。ECCDB 的 `DesignStore`、编辑收尾及 C/C++／Rust／Python SDK 移除了旧分层查询、抽样、点选和几何展示批次，Python occurrence 和通用图形编辑门面也已退役。ECCDB 保留实例索引、原始几何、物理枚举和工具使用的编辑。iMJ 直接遍历这些原始数据并在适配器建障碍物树。[迁移边界](ChipViewer_Audit_Storage.zh-CN.md#viewer-几何索引迁移边界)

- **几何核心收缩**。删除 `GeometryBounds` 组件、各域创建与读档预挂，Box 一律从原始数据按需计算。旧 Shape 撤销日志和剩余查询门面已退役。C 与 Python 直接查询核心实例索引，Viewer 拥有视口拟合策略以及 Shape 索引和投影。iMJ 的永久删除、Fill CRUD、实例索引、几何代次及变更通知继续使用。已删没有生产调用的通用 Shape 平移、Wire 重排、整网／owner Shape 收集和 PhysicalDesignService 的 abutment 查询。SPECIALNET 使用 Routing 权威类型，Viewer 在会话索引内合成逐层 Via 包络。剩余文件及实际消费见[存储审计](ChipViewer_Audit_Storage.zh-CN.md#几何目录清理后的文件归属)。

- **ECCDB 核心精简第一批**。C++／C SDK／Python 的 v3 写出统一保存权威数据和报告，删除旧 Render／Overview 序列化与归档恢复。读取历史包时跳过显示块并恢复权威数据。C／Python 的归档首帧模式退役。Net／Wire 的空 Bounds 已去除，布线仍用现有 `DesignWire`。运行时 Overview、旧缩略图入口及其绑定也已退役。
- **ECCDB Viewer 门面退役**。移除 `eccdb_viewer`、SDK 导出和 Studio 打包资源，Python 模型转换及 Pybind 归 Python 扩展。旧 demo 的独立 native Rust bridge 随旧接口退役。Studio 阶段缩略图已接 CXX backend。ECCDB 的旧 Overview、缩略图及其 C/C++／Python／Rust SDK API 已删除。见[存储审计](ChipViewer_Audit_Storage.zh-CN.md#eccdb-精简的第一批边界)。
- **几何目录收敛**。原 `storage/design/geometry` 已并入 `storage/geometry`，CMake、ECCDB 和 Studio CXX 引用已统一。Tech／Library／Design 共用几何存储实现，各域持有自己的数据。Design 门面统一查询非 Wire 记录与紧凑 Wire。已将点集范围、原点八向变换统一供存储、物理服务与 Viewer。生成式 Design Via 的逐 cut 与盒查询已复用同一公式。[存储审计](ChipViewer_Audit_Storage.zh-CN.md#两个几何目录的收敛) · [当前几何存储调研](ECCDB_Geometry_Storage_Survey.zh-CN.md)
- **公共几何重构接手点（2026-12-11）**。Tech、Library 和 Design 的几何由业务对象持有。当前 native 容器 v2 写 Tech/Library/Design schema 13/7/21，v3 的 geometry minor 2 保存 SPECIALNET 局部序号。Wire 使用紧凑句柄。CXX 已支持普通网和 PDN Wire 上的线段与 Via 平移，画布、保存和实际工具的验收见阶段表与 daily。[需求规格](ECCDB_Public_Geometry_Requirements.zh-CN.md) · [精简计划](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md#8-阶段计划和交接条件) · [UML](ECCDB_Public_Geometry_UML.zh-CN.md)
- **阶段缩略图和索引减重**。Studio 阶段保存通过 `chip-viewer-native --eccdb … --write-thumbnail …` 读取暂存的权威 v3，由现有 CXX 会话的 Overview 占用格生成 1024×1024 PNG。渲染成功才开始发布文件。空间候选记录从 72 B 减为 48 B，保留 Wire、Net、layer 筛选和增量维护。后续按实际编辑工作量判断反查表是否值得减重。
- 先解除可独立迁移的新版测试对旧 DB fixture 的依赖。搜索 worker、普通 DRC 显隐拾取、宏暂存清单解析与设计状态合并已使用原生会话。普通 v3 的报告覆盖、空 DRC pack、重载后 DRC 与时钟换源、STA display 损坏回退，以及 Replay 的冻结归档附件校验，改用当前 writer 产生的权威 v3 fixture。并发重载限制、恢复 dirty、关闭等待及 CPU 回退入口测试使用原生会话。旧 feature 已删除，独立渲染参考计算仅用于测试。对照 Release 继续取独立原版工作树。
- TinyRocket 常规 Replay 2D 已恢复可辨认的 PDN 条带及 LVS 点击定位。test10 远景配色已按层密度及图层顺序合成并完成新 Release 目视复核，纹理仍比原版细碎。Replay 3D 的 TinyRocket LVS 全报告与第三项结果定位均已通过真实窗口复核。最终打包继续验收。sample3 当前 CLI 录制在原版 Release 的旧摘要字段合同上被拒绝，登记为格式差异。用等价旧格式夹具补正式配对。

以 ChipViewer 的实际功能为需求来源，将 ECCDB 的权威设计数据、Viewer 的显示投影和 Rust 界面拆清楚。C++ backend 持有原生 ECCDB session，负责数据查询和 Viewer 派生数据。Rust Viewer 负责输入、界面和绘制。用新旧版本在同一数据和同一交互序列下的结果与性能对比验证拆分效果。

本计划优先降低启动、视口查询、选择和编辑刷新耗时。RSS 作为观测数据记录，不作为压过速度目标的限制。Viewer 派生投影不属于 ECCDB 权威格式。保持现有版本序列，不为 viewer cache 改动 native archive。

功能覆盖以迁移前的普通 ChipViewer 和 Studio 工作流为基线。每轮开始前更新调用方、职责、当前证据和剩余验收。实现后依据新旧结果、GUI 回放和测量修订本表，保留变更理由及运行记录于 daily。架构、UML 和用例引用同一功能编号。


同源 TinyRocket 归档三个 DEF 和实际 LVS 报告已完成 Xvfb 预验收。旧新均显示 131 条 RoutingOpen 并定位同一条，进度条返回恢复起点，五轮交错样本已归档。2D 远景布线纹理继续按 RP-18 复核。真实 ECC 预布局录制与 sample3 现场布线均已从 Studio 按钮回放，sample3 新旧 Release 配对仍开放。

### 最终完成标准（适用于主代理与全部子代理）

- **功能覆盖。** 原版审计矩阵中每项用户功能均已通过新版正式入口接通。所有设计读写、查询、几何投影及对象关联都走 CXX backend，由它直接访问 ECCDB。Rust 保留界面与渲染；外部报告及纯报告 Replay 由 backend 依其实际来源加载。
- **旧 DB 在新版产品路径使用次数为零。** 核查正式构建及其生产调用链，包括启动、重载、后台 worker、2D/3D、报告定位、编辑和 Replay 的延迟分支与错误回退。依赖／调用点检查与正式运行 trace 并用。旧源码退役后，旧事件写入器也已移除。空 trace 仅供历史对照。核对全部构建目标、锁文件和调用点，并核对包内 ECCDB 动态链接、原生查询、编辑 revision 与帧记录。另用仅提供新输入的真实运行确认旧 `ChipViewDb` 的构造、打开、查询以及 Rust 全量 shape/owner 索引重建均为零。旧程序和独立转换工具可用于对照，分开构建或运行。
- **开发与集中验收。** 连续完成整批功能；期间仅为当前改动做必要编译、定向检查或复现。接线完成后统一执行完整回归与真实 headless 操作，逐张目视审查关键截图。差异登记到对应功能行，修复并重跑受影响场景，最终以修复后的同一构建验收。
- **新旧性能交付。** 按第 8 节，用同源输入、相同操作和配置对照正式旧／新 Release，至少包含 routed test10 和真实报告／多帧录制。逐项列出冷／热打开、首个有效帧、平移缩放与 LOD、搜索／选择、编辑刷新、保存重开、分析定位、Replay 切帧的耗时，以及 CPU、峰值 RSS、归档及缓存大小。报告原始样本、P50/P95 和差值，解释退化及修复结果。全部功能、零旧 DB、视觉和性能证据齐备后才标记整体完成。

### 长期实施与验证节奏

按最新要求，当前连续补齐审计矩阵中的生产接线。实现过程中仅按需做增量编译，暂缓长时间回放和性能采样。整批功能接通后统一执行真实 headless 交互、视觉、修复复验和同源旧新 Release/RSS 对照。

每次接手先读本计划的当前功能行、对应分域审计和最近 daily，再核对实际入口。实现中遇到原版语义差异或用户目标调整，立即修订该条职责或验收条件；阶段结束后写回功能状态、证据及下一项可接手工作。两仓工作区的 AGENTS.md 同步这一约定；本节供其他 checkout 和后续会话直接使用。

#### 更换模型或会话时从这里接手

1. **确定目标和当前范围。** 先读本节和第 2 节的功能行，核对工作区最近一次 ChipViewer 交接和实际代码，区分当前缺口与早期记录。
2. **确定实现依据。** 从第 2 节链接进入本项对应的原版审计，读实际调用链；再读[架构](ChipViewer_CXX_Backend_Architecture.zh-CN.md)的职责与缓存合同、[UML](ChipViewer_CXX_Backend_UML.zh-CN.md)的相关时序和[用例](ChipViewer_CXX_Backend_Use_Cases.zh-CN.md)的预期结果。跨域操作同时读取涉及的两份审计。换子项时只复读相关条目。
3. **从现有工作树续做。** 查看 ecc-tools 和相邻 ecos-studio 两仓的分支、提交、已修改和未跟踪文件。Studio 的 CXX 实现在 `ecos/chip-viewer/crates/chip-view-backend/`。顺着正常窗口的调用方查到 CXX bridge、C++ 方法和已有 fixture。原版提交用于对照语义；开发基线包括当前工作树。保留前人的改动及可复用证据。
4. **选择最近的实际缺口。** 接口已存在而窗口仍走旧 DB，就接窗口；两端已接而只缺真实输入验收，就登记到集中回放列表，继续下一项实现。源码显示某项进度超过文档时，先纠正状态。旧截图、测试和性能数字标明当时输入、版本及适用入口。
5. **边做边更新同一套文档。** 每次完成接线或发现原假设有误，修改本计划对应功能行。职责或数据变动更新架构，调用顺序或版本约束变动更新 UML，用户可见行为变动更新用例。四份分域审计是持续维护的功能清单。领取子项先读对应编号；实现、修复或验收改变其状态时，直接更新该审计行，注明代码入口、已有证据和剩余缺口，并同步主计划。保留原版来源版本；发现漏项或误读时按原版源码纠正行为描述。当天 daily 只追加实际改动、证据、故障和下一步。多个 agent 由主代理合并状态。
6. **推进到验收闭环。** 按下面的实现与集中验收顺序推进。普通启动及相关消费者脱离旧全量 DB、功能矩阵逐项具备生产入口和真实交互证据、同源性能对照完成后，才登记整项迁移完成。某个任务受外部数据或环境阻塞时，记下具体条件并继续其余可执行项。

**子代理交接。** 主代理派工时给出功能编号、目标产品入口、代码范围和负责的审计条目。子代理开工先读该条、相关依赖条目和最新 daily，对照当前两仓工作树续做；发现跨域依赖、原假设失效或状态已变化时，重读受影响条目并随实现修订。独占条目由子代理直接更新，写明源码依据、已接通的调用方、验证结果及剩余项。若多个代理需要修改同一文件，由主代理指定一名写入者，其余代理提交带编号和依据的具体修改，由写入者合入。主代理收尾核对代码和条目，汇总主计划与 daily。文档按事实变化更新，集中 GUI 验收节奏沿用下文。

**架构决策与本次交接点（2026-12-07）。** CV-01 的普通 `--eccdb` 与直接三域／LEF-DEF 打开和重载已从主窗口移除旧 DB 的构造。Viewer 的 `--eccdb` 和 Probe 共用权威输入识别，支持三域目录和域内的 `design.edb`。三域重载故障及恢复已有 Release GUI 验证。Studio 三域打开、宏放置 CLI 发布和独立 ECCDB 保存均已接线。Electron 主进程的 Studio 服务、真实 ECC CLI 和 Release 查看器已完成三域与 v3 保存及关闭重开回放。已确认 Linux 安装目录布局下查看器通过相对 RPATH 加载 ECCDB 核心库并打开三域。普通 `--manifest` 已接权威文件识别、附属 Bus/DRC/display/Clock 和重载。仅有旧投影时，默认产品构建提示重新生成；旧 Rust 路径用于 legacy baseline。Studio 与 ecc CLI 已传 geometry companion。Replay 的旧几何 checkpoint 已切换到 CXX 只读兼容 reader，帧事务和剩余 sidecar 算法仍在迁移。CV-03 的 Bus 搜索和 Locate 已接入原生层级或显式成员文件。CV-07 按 ECCDB 现有三域文件和 DB 写入路径继续推进，Viewer 派生几何与缓存由 CXX backend 管理。后续正式验收须统计生产调用链的旧 DB 实际调用。

**当前实施顺序。** 按用户最新要求，先完成功能和正式入口替换。实现阶段只做相关编译、定向回归和问题复现。性能优化、旧新采样与集中验收安排在功能接线之后。

**执行顺序（2026-12-07 更新）。** 先按本计划连续完成新版 Viewer、CXX backend 与正常产品入口的全部约定接线。实现阶段用增量编译和解决具体问题所需的定向测试；单个功能接通后立即推进下一项。记录功能状态与已知问题，集中留到整批接线完成后执行系统验收。

**集中验收。** 在 Xvfb 等无物理显示器环境启动真实 Rust GUI，发送鼠标和键盘事件。依用例回放打开、缩放平移、搜索／Locate、点选与连续框选、编辑／保存／重载、报告定位、2D/3D 和 Replay 切帧。保存操作前后及异步结果稳定后的关键帧，执行者逐张打开检查画面，将动作、预期、实际视觉观察、trace 和截图路径对应记录。查明失败原因、修复并重跑受影响场景；同源旧新版 Release 性能与 RSS 按 CV-08 集中比较。最终按矩阵逐项登记验收结果。

## 2. 当前 ChipViewer 功能盘点与覆盖状态

以下盘点来自 `ecos-studio/ecos/chip-viewer/apps/chip-viewer-native`、ChipViewer workspace 中的 `chip-view-db`/reader/render/replay crates，以及 `ecos-studio/ecos/gui/apps/desktop-electron/electron/services/chipViewerService.ts`。覆盖状态按生产路径判定。隔离 demo、native probe、opt-in canvas、单个集成测试通过均不代表正常产品路径已替换。

状态含义：**已覆盖**表示普通产品入口的 backend/UI 行为及验收均完成；**部分**表示仅 opt-in/垂直切片或部分行为已接线；**未迁移**表示仍由旧 Rust/文件通道提供；**未验收**表示实现存在但缺少 parity、headless 或性能证据。

### 原版逐项审计的阅读入口

以 Studio 提交 `2f1a33fc` 为边界，从[逐文件索引](ChipViewer_Source_Inventory.zh-CN.md)可以定位原版全部 325 个 Rust/WGSL 文件及对应的功能审计。按用户操作安排工作；同一个源码文件内的纯 UI 与设计查询可以有不同归属。

| 原版功能审计 | 具体交付与实施原则 |
|---|---|
| [画布、渲染与会话](ChipViewer_Audit_Canvas.zh-CN.md) | Rust 保留设备、像素、字体、窗口反馈和画布调度。把逐形状的跨语言调用收敛为带版本的视口／覆盖批次；纯屏幕变化允许复用已有批次 |
| [报告、编辑与时钟](ChipViewer_Audit_Analysis_Edit.zh-CN.md) | C++ 解析报告、关联实体并计算工作坐标下的结果；Rust 负责控件、主动选择的页签、表格和屏幕布局。工程保存复用 Studio 发布语义 |
| [Replay](ChipViewer_Audit_Replay.zh-CN.md) | C++ 管历史场景、空间和报告关联、帧身份及异步加载一致性。媒体播放、镜头、签核卡片和展示动效保留 Rust；按资料可用性处理纯报告阶段 |
| [DB 查询、格式与工具](ChipViewer_Audit_Storage.zh-CN.md) | 权威对象和归档由 ECCDB 读写，原生查询结果按需通过 CXX 返回；历史 reader、格式工具和对照 probe 分别标明用途 |
| 启动入口与跨模块测试（下表） | 保留 CLI／图形后端选择、平台故障恢复和已有验收工具，把设计访问委托给原生会话 |

**实现范围的修正。** 原版宏操作审计未找到生产 undo/redo 接线。保留原版的暂存、取消和丢弃行为，另把事务级 undo/redo 标为新能力（ME-14），分别验收。旧快照还可提供 Bus hierarchy 及分析扩展数据；Group 与成员关系属于 ECCDB Design，并已通过 native 三域写出、重开和搜索验证。Bus 仍需显式成员 companion，独立报告仍按自己的数据源加载。三域文件逐个写出无法保证整组原子发布；产品保存应完成新一组文件及依赖校验后，再切换活动清单，失败保留旧版本（存储审计 SV 系列）。

#### 主程序和跨模块行为

| 基线源码或参考测试 | 原版行为与边界 | 接口或验收差额 |
|---|---|---|
| `src/main.rs` 普通、编辑、回放入口 | 普通窗口从 manifest 或 v3 打开，传递报告与编辑路径；Replay 使用独立窗口与 catalog，支持启动进度文件。Rust 继续负责参数、窗口和面向 Studio 的进度反馈，C++ 返回会话状态 | 普通打开与重载均须可只用 native 输入。验证 view/edit/replay 三入口、打开失败可见、重载失败保留旧场景；Replay 允许没有物理 DB 的阶段 |
| `GraphicsEnvironment`、`configure_linux_window_backend`、`finish_native` | Rust 检查 WSL/X11/Wayland 和适配器，处理命令行及环境变量，选择 GPU、Software、EguiOnly。GPU 窗口创建失败可重启到安全模式，Linux 满足条件时可重试 X11，用环境标记避免循环 | 三种模式消费同一份语义批次；检查无 WGPU 能力、窗口初始化失败与恢复行为。无需 CXX 图形设备探测接口 |
| `app/tests/coordinate_rulers.rs`、`general.rs` 的相机／显示断言 | 鼠标锚点缩放、反向 Y、DBU/微米换算、无比例尺时回退、1/2/5 标尺、reduced motion、不同 viewport size 的可读刻度是 Rust 行为。DBU、设计范围、吸附结果来自 C++ | 复用大坐标与小尺度测试；用户平移、改变单位或窗口大小后，标尺与实际物理图形仍对齐 |
| `app/tests/general.rs` 的对象和关闭流程 | 详情含 Via、连接与有界端点；失效 Shape ID、层过滤、网类与 Halo 开关影响选择；保存等待可停止，host 不可用时有关闭恢复路径。状态区分源版本、暂存版本、accepted/adjusted/rejected/conflict | UI 继续负责对话框与等待交互；C++ 负责选择与几何变更，Studio 确认工程发布。测试冲突后重载、拒绝时保留当前设计、关闭过程超时／恢复、命令重试 |
| `apps/chip-viewer-native/tests/` 独立 Python 工具 | static_render_e2e 做静态全屏；interaction_render_e2e 做 pan/zoom/selection；clock_tree_overlay_e2e 检查高亮生命周期；zoom_fidelity_e2e 对照连续缩放的实际像素。kernel/label A/B、latency、zoom content/gate、interaction evidence、x11_capture 及其 test 模块负责采样和判定 | 保留为外部验证；比较旧新时固定输入、可见层、驱动、显示和 capture 实现。分别报告当前相机的有效几何、旧图预览、完整标签、延迟与 RSS。对照原 tests/README 的参考驱动及历史失败范围 |

### CXX backend 的代码位置与交付责任

实现位于 `ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/`，`src/bridge.rs` 定义 Rust/CXX 契约，`build.rs` 编译 C++ 并链接 ECCDB core。该 crate 当前在 Studio 工作树中，尚未纳入分支提交。ECCDB 仓库的同名计划记录职责和验收证据。

以下各项均属于 C++ backend 的交付范围。随着功能增加，根据职责和测试边界拆分实现文件。CXX 接口以普通 ChipViewer 和 Studio 工作流调用到的能力为准。

| C++ 能力 | 当前原生覆盖 | 仍需迁移的产品调用 |
|---|---|---|
| 会话与归档 | Binary v3、三域、LEF/DEF 与权威来源 companion 已接正式打开和重载 | 保存重开、错误、report sources、Viewer cache sidecar 生命周期 |
| 场景与渲染数据 | 2D exact、概览、未布线引导线、网格目录 | 标签候选、持久 LOD/cache、原生 3D 场景、各渲染路径批次对照 |
| 查询与选择 | 六类名称搜索、Shape ID、点选详情、按对象连接和区域交集 | GUI 搜索／定位，名称与 ID 对照、剩余投影选择和跨 LOD 高亮 |
| 编辑事务 | 宏规划、拖动预览、应用、撤销／重做、丢弃及独立与工程保存已接原生入口 | 暂存协调、重复选择语义、完整编辑动作和发布回归 |
| Replay | CXX 持有恢复状态，提供请求队列、阶段与帧校验、恢复区间、delta 应用、常规 2D 视口几何和部分覆盖层。正式 Studio 已打开工具生成的综合、LEC 与预布局录制 | 剩余报告批次、现场布线录制及集中回放 |
| 分析关联 | DRC、天线、LVS、STA、IR/功耗、RCX 与时钟主要读取或设计查询已有 CXX 路径 | 各来源错误、拓扑汇总与跨视图关联、真实报告覆盖验收 |

Rust 负责窗口、工具栏和面板事件、相机、渲染与时间线交互。ECCDB 负责权威设计对象、必要核心索引和核心归档。backend 负责所有这些 UI 功能所需的数据查询、投影、事务及派生缓存。Electron 负责工作区发布及进程生命周期。

| 功能域 | 当前能力和数据来源 | 目标归属 | CXX 覆盖状态 | 剩余验收 |
|---|---|---|---|---|
| 产品入口与设计生命周期 | Binary/manifest 打开、技术/库/设计关联、最近设计/错误状态、DBU/bounds、手动及自动重载、正常启动和关闭 | ECCDB 提供权威读写。backend 管 session、摘要和会话代际。Rust 管文件选择、后台加载反馈和窗口 | **部分**。普通 `--eccdb`、三域、LEF/DEF 和 `--manifest` companion 可创建单一 native session。CXX 提供范围、DBU、层目录及重载；完整错误、保存和生命周期 trace 待验 | 三域文件错误、依赖不匹配、取消、关闭、保存重开和打包启动。普通产品入口只打开一个 native session |
| 2D 几何与对象绘制 | Segment、Via、Patch/Rect/Polygon/Point、Instance、Halo、Row、边界及其 owner/layer/category/style；全芯片与 viewport 绘制 | backend 按 viewport 投影并提供批次；Rust 负责屏幕/GPU/software 绘制 | **部分**。普通窗口 exact/overview 几何走 CXX；同源 test10 headless 首帧和拖动已过，primitive/category signature parity 已由独立对照验证 | 旧新同源 viewport 全字段 parity、完整 layer/style/属性 parity、正常入口接线 |
| 画布操作与辅助显示 | camera fit、zoom/pan、hover/status、背景/网格、标尺/坐标、选择高亮、标签和渲染模式 | backend 提供设计范围、DBU、可见数据与命中。Rust 处理相机、输入、屏幕辅助元素和绘制策略 | **部分**。wheel/pan/click、DBU/微米切换和 test10 far-pan 已在普通主窗口回放，原生范围用于 2D 相机和网格 | 对照旧 Viewer 验证适配设计、测量和标签。无 header 模式执行同等交互并截图复审 |
| Overview/LOD/缓存 | 全芯片稀疏概览、缩放层级切换、warmup、后台取消、cache 诊断及几何变化失效 | backend 拥有 Viewer 索引、LOD 和派生 cache | **部分**。test10 Release 阶段 trace 分出会话打开 9.36 s、分类摘要 15.08 s、首次视口查询 1.05 ms。粗层级走会话缓存，细层级按视口和相同类别规则聚合原生几何 | 减少摘要冷构建或复用结果并保持精确计数，验证细层级首次索引耗时、平移及类别开关、完整颜色/层顺序 parity、冷热启动、取消和编辑失效 |
| 图层/类别/显示控制 | layer catalog、可见开关、类别过滤、样式/颜色、标签规则和可见计数 | Rust 管显示状态，backend 按 mask 查询并提供 catalog/summary | **部分**。正式主窗口使用 CXX 物理层目录。test10 原始输入的 18 层元数据、逐层计数和 32 类计数匹配旧 v3。小设计 XTest 验证 M1 隐藏与恢复，走线绘制及 hover 随之更新 | 主题和点选回放、类别统计总数与占用口径、overview mask、样式和标签对照 |
| 搜索、选择与对象检查 | All/Net/Instance/Pin/Bus/Group regex 搜索、Shape ID 查询、点选、框选、选择集、高亮、owner/detail、Net/Wire/Layer 属性、连接追踪 | backend 按稳定 ID 查询并持有普通 Canvas selection，Rust 展示、聚焦相机和维护瞬态输入状态 | **部分**。当前 Release AppImage 随附的 Viewer 已从 CXX 返回普通 primary、area IDs 和 Replace/Add/Toggle/Clear 状态。两宏输入鼠标回放验证 U1 owner/bounds、连续框选、高亮和清空，运行旧 DB trace 为零。Bus 搜索使用 CXX ECCDB session 和显式 Bus companion 返回 6 个成员几何 ID；All 同表达式返回 4 个 Net geometry IDs；Group 查询 `pair` 返回 4 个实例、Halo 与 Region ID；三种模式均已 GUI Locate。正常 `--eccdb` 打开的原生三域中输入 Shape ID `1`，CXX 返回 Region kind/category/bounds，侧栏显示详情并高亮 Region；隐藏全部绘制类别后重查 `1` 返回 `shape 1 not found`、不保留选择。旧 DB trace 均为零 | 对照 Net Locate、特殊网、Pin alias 和大型设计交互。继续验证 layer mask 下的路由对象、重载失效、Overview 高亮及 owner 详情字段完整性。具体输入和断言见用例 UC-04、UC-04a |
| Hover 与状态反馈 | hover nearest、owner/name、layer、坐标/status bar、选择和命中状态 | backend 返回带类别过滤的 hit/detail。Rust 管 hover 节流与状态显示 | **部分**。CXX 返回 ID 和 bbox 距离。XTest 已验证实例悬停和移到侧栏后清除，M1 隐藏和恢复时检查了走线 hover | 路由对象在同源旧新版本的命中一致性、隐藏类别后的清除和状态文字截断 |
| GPU/software 与渲染模式 | GPU tile/render worker、CPU/software fallback、egui-only safe mode、画布交互一致性 | backend 提供 query batches；Rust 按当前 RenderMode 负责屏幕渲染与资源生命周期 | **部分/未验收**。native 2D 分支通过 egui Painter 绘制 DTO，普通旧 GPU/software path 仍在 | 三种模式分别进行视觉/交互 parity、设备缺失 fallback、最大设计帧时间和 RSS |
| Label 与 unrouted-net 辅助显示 | name/layer/net labels、拥挤隐藏规则、unrouted guides、clock-tree highlight | backend 提供可视候选和关联。Rust 保留排版和叠加绘制 | **部分**。原生主窗口已通过 CXX 批量解析当前视口绘制候选的标签语义。Rust 沿用原排版和绘制。原生未布线引导线的类别开关和统计通过小设计回放 | 标签密集视口的候选排序、帧缓存与旧版视觉对照、clock-tree 查询和关联高亮、引导线重载和大规模未布线输入 |
| 3D 与其它视图模式 | 3D 场景、相机/模式切换、与 2D 共享选中对象和视图状态 | backend 返回视口几何/对象查询；Rust 负责 3D presentation | **部分**。native 主窗口 3D 接入原生场景、LOD、局部 PORT/OBS 及拾取候选 | 3D 几何来源、选择同步、相机与 frame/revision 的 headless parity |
| 分析与结果 overlay | DRC、antenna、LVS、STA corners/timing、IR/power map、clock tree、route/signoff/feature sidecars | C++ backend 的 provider 读取和索引外部产物，关联设计对象与空间；Rust 绘制覆盖层和面板 | **部分**。普通 DRC、天线和 LVS 已接 CXX 数据读取、统计和视口索引，冻结 display 记录复用相应的 C++ reader。STA 设计查询和批量投影、RCX 关联、Clock pack 及内嵌 DRC 已有原生入口 | STA 普通报告聚合及冻结 display 解码已接 CXX。普通地图与 Replay 已接 CXX IR 网格聚合及 display 栅格解码，地图峰值与冷点搜索已接 CXX。继续接其余 provider 和跨分析设计关联。验证输入错误、revision 对齐、设计对象关联，以及 2D/3D 和 Replay 操作 |
| 编辑和暂存 | 宏摆放暂存、移动/方向/状态更改、应用、保存/丢弃、冲突和错误反馈；undo/redo 是原生编辑扩展 | backend 修改 ECCDB、保证 epoch/index/cache 同步；Studio 管 workspace revision 与发布 | **部分**。正常入口经 CXX 规划、预览、提交、撤销／重做，Studio CLI 发布与重开已有 Xvfb 证据。Electron 保留工程提交和窗口生命周期 | 暂存状态协调、连续框选与工具完整覆盖、冲突和关闭恢复验收 |
| Offline Replay | catalog/frame 列表、timeline、play/pause/speed/step、预取、相机 choreography、log/dashboard、2D/3D 与分析 overlay | backend 打开/恢复 frame 并按视口返回数据；Rust 保留 playback/presentation | **部分**。历史快照、帧恢复调度和多数报告已有 CXX 路径。混合录制已通过真实跨阶段切换和 LVS 定位 | 历史场景所有权、有界视口批次、其余覆盖层及工具原生多阶段录制验收 |
| Studio 集成与打包 | workspace/session/revision、macro staging manifest、分析结果目录、native 动态库分发 | Electron 管项目与发布生命周期；backend 管设计查询/编辑；Rust 管 viewer | **部分/未验收**。native library staging 已有实现和 loader smoke，完整 packaged app 尚未通过 | 完整国内镜像构建、Electron launch/edit/revision 生命周期、无 LD_LIBRARY_PATH 启动 |
| 性能/可复现 | 固定最大设计、真实 UI trace、阶段耗时、旧新结果签名、RSS、构建环境记录 | 两版本共用输入和回放。backend 输出查询阶段计时，Rust 输出渲染和交互帧 | **部分**。完整 routed test10 的 B1–B3 归档恢复已有 Release 多轮结果。新版正式 native test10 的 Xvfb 首帧/拖动已过单次诊断；旧版 binary reader 同一 GUI trace 未出帧 | 使用正式旧、新入口做同源 Release 成对回放，记录中位数、p95、RSS，分别比较启动、查询、选择、编辑和 Replay |

### 按产品调用方跟踪剩余工作

每项改代码前补齐现有调用方、目标接口、当前覆盖和验收场景。原版分析 provider 的解析、索引与设计关联迁入 C++ backend，沿用流程发布的原始格式。Rust 保留现有控件、交互和绘制行为。

| 工作项 | 当前调用方 | 下一项可验收交付 | 完成所需证据 |
|---|---|---|---|
| CV-01 打开与关闭 | `main.rs` 的 `--eccdb`、`--manifest` 和 `ChipViewerApp` loader | 所有设计入口打开单一 CXX session，检查 companion 并以该 session 做原子重载 | 代码与 Release 主窗口已有 native test10 回放；补齐保存/重载、缺失/损坏、report companion 和 call-count trace |
| CV-02 2D 绘制与 LOD | `app/viewer/mod.rs` 的 canvas、layers、drawing data、render mode | 用同一 viewport 请求承接图层、类别、LOD、标签和 unrouted guides。保留图层可见性和主题行为 | 同源视口签名、跨 LOD 轨迹、GPU/software/egui-only、无 header 关键帧与帧耗时 |
| CV-03 搜索与检查 | `app/analysis/search_worker.rs`、Selection 面板、点击与框选、侧栏对象树 | 补齐 All/Net/Instance/Pin/Bus/Group、ID、hover、框选、详情和连接追踪 | 范围、顺序、去重、上限、取消、错误、Locate、关联高亮与详情对照。记录小设计和最大设计搜索时间 |
| CV-04 分析与 3D | 主窗口 DRC、antenna、LVS、STA、IR/power map 和 Replay overlays、3D canvas、layer stack | DRC/天线/LVS 普通窗口接入 CXX 读取、统计与视口索引，冻结 Replay display 已接对应解码。普通 STA 报告解析、排序和角点汇总已接 CXX。继续接设计 ID 与其余 provider，按同一 revision 提供 2D/3D 场景 | 各报告正常、缺失和 revision 冲突时的行为，2D/3D 切换后对象选中、图层和覆盖颜色截图 |
| CV-05 保存和宏摆放 | `macro_staging`、`apply_macro_moves`、`poll_edit_result`、Electron edit command/result | Backend 管编辑 session，预览和提交返回影响范围、revision 和新几何。Studio 管 workspace 发布 | 试放、旋转、冲突、撤销/重做、应用、丢弃、保存重开，验证影响范围及缓存失效 |
| CV-06 Offline Replay | `--replay`、`replay/loader.rs`、`shared_scene.rs`、`cache.rs` 和 transport | 按 catalog/frame 恢复原生设计并提供视口数据。保留 timeline、传输控件、相机、log/dashboard 和分析展示 | 顺序/随机切帧、播放速度、预取取消、缺帧、2D/3D 与分析同步，记录首帧和切帧时间并审查截图 |
| CV-07 Studio 交付 | `chipViewerService.ts` 与 packaged wrapper | 正式入口发布 native 权威输入，分发 core 动态库，处理 workspace 打开/编辑/发布及失败 | 完整 Electron 宿主回放，打包环境无需手工配置库路径，关闭重开与重新发布 |
| CV-08 新旧性能 | 当前以 backend probe 和 opt-in XTest 为主 | 基于两个正式 release 入口运行同一交互轨迹 | 每项语义对照通过后报告旧版、新版、差值、倍数及原始 run |

### Studio 流程接入剩余范围

| 入口 | 已接线与已有证据 | 剩余工作 |
|---|---|---|
| 阶段详情打开布局或宏编辑 | Vue 根据当前工程与阶段调用 Electron，Electron 发现权威 ECCDB、三域文件和 companion 后启动原生窗口。三域和 v3 的宏编辑已实测 Electron 主进程服务、ECC CLI 与 Rust 窗口 | 从完整 Studio 安装包进入真实阶段详情，逐个验证 View、Edit、DEF View、打开错误和关闭重开。核对仅有旧投影的工作区，当前产品要求重新生成权威布局 |
| 交付宏摆放 | CXX 提交当前会话草稿，Studio/ECC CLI 校验工程 revision、写 Tcl 和发布。Pre Floorplan 与 Macro Placement 的阶段语义、修订冲突、重复命令和重开位置已分别验证 | 联验保存后 Studio 主窗口约定的刷新和下游状态、同一窗口与外部更改同步。剩余宏暂存和选择规则按 ME 审计 |
| 分析产物 | Studio 按阶段发现文件和目录，CXX 消费报告并关联设计。三域阶段没有 v3 内嵌 DRC 时，当前 Studio 开门校验要求 `feature/drc.step.json` | ECC 成功发布的 DRC 阶段生成统计 JSON。普通窗口已接通统计与 companion display 的合并。用真实 DRC 阶段验收点击定位，继续核对 STA、LVS、地图及重新运行后的来源版本 |
| Replay | Studio 已有按钮、工作区 catalog 生成和进度查询。新版窗口用归档和组合录制实测跨阶段、两视图与 LVS 定位 | 从 ECC 工具真实采集、发布与 rerun，经 Studio 的 Replay 按钮到窗口。核对成功、诊断、无布局阶段及报告、日志和几何属于同一 attempt。继续完成 CXX 历史场景及视口批次 |
| Linux 安装交付 | CI 资源布局已配置本地 CXX 库及相对 RPATH。Linux AppImage 和 deb 本地构建成功，AppImage 资源检查和首页启动通过。直接运行同包的 Viewer 已在无 `LD_LIBRARY_PATH` 的 Xvfb 环境复验 CTS Replay | 配置已验证的 ECC CLI，通过桌面菜单打开真实工作区并验证查看、编辑、Replay 与启动失败反馈 |

CV-01 的设计范围、DBU 和物理层目录已接入普通 native Viewer，并在 test10 headless 通过。CV-02 的图层开关和走线 hover 已通过小设计回放。CV-03 六类搜索和 entity 查询已接原生入口；All、Bus 和 Group 已通过小设计 Release GUI 搜索与 Locate，统一旧版 parity、复杂别名与大型设计交互待集中验收。CV-04 分析、CV-05 编辑、CV-06 Replay、CV-07 产品发布仍有未接消费者。

### 原版调用链审计与迁移检查点（2026-12-07）

调查范围包括原版 Viewer、ECCDB、分析／Replay、Studio 发布四条链。下表以原版提交定位行为，以工作树 CXX 接口和既有 daily 判定当前覆盖。性能对比采用第 8 节规程。详细数据所有者、失效触发条件及接口合同见[架构](ChipViewer_CXX_Backend_Architecture.zh-CN.md)，跨进程序列见[UML](ChipViewer_CXX_Backend_UML.zh-CN.md)，操作与期望见[用例](ChipViewer_CXX_Backend_Use_Cases.zh-CN.md)。

| 工作项与原版入口 | 待交付的 CXX 行为 | 现有 C++ / GUI 接线 | 交互验收与剩余工作 |
|---|---|---|---|
| CV-01/02，打开、视口平移、重载。入口为 `ChipViewerApp`、`PendingReload::start`、`query_window.rs` | 同一设计使用同一 session。视口移动查询新露出的条带并去重；取消旧视口请求 | `--eccdb`、三域、LEF/DEF、manifest companion 均创建单个 native session；成功后重载原子替换，缺文件保持当前场景 | 已有 opt-in 拖动验证。正式启动与重载分别统计 DB 打开次数；核对增量和整窗查询结果 |
| CV-02/03，图层、尺子、标签、点选。入口为 `app/viewer/mod.rs`、`app/labels/label_layout.rs`、`search_worker.rs` | 按可见层和优先级命中，返回吸附点、标签候选、有序选择与六种搜索的高亮 | 正式 CXX 窗口接入点选、区域查询、六种搜索和 Shape ID 查询。普通 Canvas selection 转换由 CXX Session 持有；Rust 保留搜索 matcher、瞬态拖框和显示缓存 | 当前 Release 已通过小图鼠标点选与 Replace/Add/Toggle/Clear。继续验隐藏/重载失效、复杂对象、跨 LOD、Overview 和旧版 parity；字体测量与排版由 UI 执行 |
| CV-04，DRC/天线/LVS/STA/IR/时钟。入口为 `AnalysisData::load`、`timing_route::Resolver`、`geometry_maps::load_records` | 按报告来源和设计版本解析、索引、消歧、查询与定位。普通 STA 和 Replay 共用实际 Via 身份与层范围判断 | 内嵌 DRC/时钟包和 DRC、天线、LVS 外部报告接入。native session 的 STA 端点、Net/Via 范围、走线绘制批次和 RCX 关联已接线。普通 STA 报告和冻结 STA display 读取已接线。普通 STA 与 Replay 已共用 CXX 分支图。普通与 Replay 地图共享 CXX 的 CSV/layout、display 和 IR 解码。普通窗口地图 worker 已构建 CXX 世界坐标索引，供悬停和 pitch 查询。CXX 枚举历史 CSV 目录，并处理冻结 display 的单位校验、同键覆盖、普通与 Replay 地图分组。普通窗口成功重载时按新目录重置地图选择及选区，已用 Xvfb 验证移除清单项后 Space 保持默认项。Replay 分层 IR 已复用同批资产映射，继续补齐报告与设计关联、真实分层 IR 验收和其余 provider | 核对多层分叉网、断路、未知 skew、IR 分层峰值、报告阶段归属和缺失报告反馈 |
| CV-05/07，宏工具和保存。入口为 `plan_macro_op_with_snap`、`apply_macro_moves`、Electron `handleSessionControlCommand` | 有序选择决定对齐参考；按组预览、提交与撤销，调用 DB 原生变更服务。项目保存交给 Studio 的锁、expected revision 和 command ID 协议 | CXX/ECCDB 已有宏批量校验、提交、历史及丢弃原型。Studio workspace save handshake 已接。独立保存继续使用 ECCDB 当前写入 contract，已用 `--eccdb` 直接重开原生三域目录。Studio 三域和 v3 会话传当前宏位置并校验确认 revision，Shift、Core/Die 贴边／间距、居中及六向／四角对齐经 CXX 规划并接真实工具栏与快捷键。中心对称间距、分布、方向变换、swap、pack、refine 和 array 也已接 CXX。宏画布拖动预览的坐标、组吸附与 Core 校验已接 CXX。原生组拖动用起始会话与 revision 校验，CXX 预览和释放共享权威摆放校验。暂存槽、保存位置和标准单元占位的矩形投影已接 CXX，Studio 三域和 Binary v3 编辑入口已传工作区 Tcl，CXX 在打开及重载时应用到会话并作为丢弃基线。三域和 v3 的 Xvfb 回放验证真实 CLI 提交、下游失效和重开恢复位置。旧 revision 保存被拒且保留草稿，丢弃重开后读取外部发布。实际 CLI 重试同一命令 ID 保持 revision。三域、v3 及直接打开由 CXX 查询标准单元统计，v3 编辑入口已移除 Studio 对设计实例和 master 的 payload 解码。继续接暂存状态协调及其他编辑草稿 | 分别验收独立 ECCDB 保存重开、工程提交参数与 Tcl 后的下游失效。冲突时保留草稿与错误反馈 |
| CV-04/06，Replay 的 `Recording`、`Loader`、`SceneIndex`、`scene3d::Metadata` | 用 attempt 和帧序号重建历史状态，取消旧请求，完整交换匹配帧的场景、分析及 3D 数据。支持 report-only 阶段 | 冻结 v3 和旧 ECGEOM 共享基线、时钟、RCX、STA 与 3D 元数据已有 CXX 路径。CXX 已校验帧身份、读取和应用 delta，管理恢复区间与缓存预算。Rust FFI 持有共享对象。CXX 历史空间树提供 2D 视口和精确拾取，3D 批次调用 CXX 分配预算、合并溢出并查询射线命中。后台和前台均调用 CXX 校验帧包身份与内容。路由过程分层指标由 CXX 计算，供应两个视图。独立分析 JSON 已使用 CXX 有界读取与紧凑引用校验，报告对象由 CXX 关联当前完成帧。CXX 管理前台／预取请求队列、取消代次与录制所属 Flow Step 校验。跨阶段由后台打开录制，与目标帧一起发布，保留上一有效画布直至切换完成。组合录制的真实窗口操作已核对跨阶段切换和 LVS 定位，日志、完成指标与 Filler 覆盖层按发布身份绑定。五张历史时钟表经 CXX 读取，普通 clock companion 同步接入。Replay 目录和报告共用 CXX 阶段规则，EM/RCX/功耗冻结 display 经 CXX 解码。Rust 继续执行共享对象和 sidecar 批次准备、界面状态交换和 GPU 绘制 | 正反 seek 到同一帧比较对象集，同时间戳多帧分别验证。跨阶段快跳、预取取消及 rerun 时校验前台版本 |

**实施依赖。** 先用现有 `DatabaseContext::revision()` 和 `DatabaseObserver` 接收权威修改，给投影句柄和异步结果加会话作用域。用宏移动覆盖细／粗 LOD、空间索引、类别计数、Pin 映射与诊断缓存的共同失效。随后替换普通打开与重载的旧表依赖，再迁移分析和 Replay 中的二次开库。对无完整 change 记录的更新清空相关缓存；更换 Tech 或 Library 时创建新会话。

**格式与发布。** CXX 三域入口和旧 v3 归档分别测量。前者读 native container v2，后者写入 render/overview chunks，压缩和投影准备均需单列。新 backend sidecar 使用输入发布代次、缓存版本和投影算法版本校验；删除 sidecar 后重开是正确性用例。当前 v3 作为旧版测试输入保留。独立 DB 保存验证权威对象；工程发布还需检查 workspace revision、参数及产物，两个结果分别记录。

### 外部分析产物如何进入原生 session

[原版源码范围索引](ChipViewer_Source_Inventory.zh-CN.md)列出提交中的 Rust/WGSL 文件。普通窗口以 Studio `chipViewerService.ts` 的 workspace 输入发现、CLI 参数和 Viewer `app/analysis/analysis_loader.rs` 为准；录制发布另走 ECC `chipcompiler/replay/analysis.py`。同一个分析工具可以有多种产品输入格式。

| 普通窗口功能 | 原版入口、优先级及消费 | C++ backend 接管后的验证 |
|---|---|---|
| DRC | Studio 可传 `--drc-data` 及 `--drc-statis`（阶段目录的 `analysis/drc_statis.csv`）。原版优先采用属于当前阶段的 manifest DRC sidecar；无数据路径时也支持快照内嵌 violations。`DrcOverlay::load` 合并统计并建空间树 | 分别测试仅 CSV、有明细、内嵌明细、两个候选源同时存在。核对规则计数和矩形命中；仅统计时地图不能凭空产生标记 |
| 天线／LVS | Studio 按 step 选 `--antenna-data` 或 `--lvs-data`；如 `feature/antenna_check.step.json`、`feature/lvs.step.json`。属于当前阶段的 display asset 可覆盖对应路径 | 按原版 step 过滤加载；测试后续阶段携带旧 asset、选中故障组后的联合范围 |
| STA | Studio 在 STA step 传 `--sta-feature-dir`，主窗口通过 `attach_timing_feature_dir` 加载目录。manifest timing asset 也可提供目录；已有 timing 或任务加载中时不重复 attach | 保留 corner、setup/hold 和来源路径。用目录及 display asset 两条路径定位同一支路；快速重载时拒收过期结果 |
| 地图／IR／功耗 | `--map-root` 指向 feature；优先使用快照的有效 native map categories，其次显式根，再查快照旁的 IR 与推导的 power 根。遍历到首个非空 catalog 即返回 | 保留选择次序、空目录与读取警告；核对峰值、采样单位、对象定位，覆盖地图缺失时的几何浏览 |
| Replay 发布 | 生产者可复用已发布 display assets，也可从 DRC violation_map.json、LVS ilvs.json、STA timing_paths.json、功耗 TSV、RCX SPEF、EMIR JSON、LEC JSON 或 Harden LEF/Liberty 生成自包含分析视图 | backend 读对应 attempt 的发布产物及其来源描述。用只有发布产物的录制回放，检查阶段过滤、帧切换、丢失来源与过期结果 |

**接口与生命周期。** Studio 继续按现有工程路径约束发现文件，给 session 一组来源描述，包含分析类型、所属阶段、文件／目录或内嵌来源；有 corner、attempt 或内容指纹时保留它们。Backend 负责加载、解析、按源报告错误、关联当前 DB 或历史帧；Rust 请求目录、覆盖批次、详情及定位范围。设计重载使旧几何关联失效，清除原版会清除的选中违规与活动地图；报告变化重新加载对应来源。用同源双输入 fixture 验证来源优先级，避免把同一违规重复计数。接口、生产 GUI 接线与实际回放分别验收。

### 跨功能联动验收

| 原版操作与调用证据（Studio 2f1a33fc） | 跨模块共享的数据 | 迁移后的联合断言 |
|---|---|---|
| 搜索后从时钟树定位节点。`rebuild_highlights` 明确对 `search_highlighted` 和 `clock_tree_overlay.shape_ids()` 取并集；时钟树另存父子角色、marker，并用自己的 shapes 计算 focus | 同一会话的对象引用；分别保存搜索和时钟来源；本次 Locate 的范围 | 先搜 A，再定位不相交的时钟对象 B，同时看见两组高亮，相机定位 B。清除时钟来源后 A 仍高亮；清除搜索时也要保留有效的时钟高亮 |
| 普通 STA 选择路径。`resolve_timing_path_geometry(db, path)` 把报告路径与布局几何关联；Replay 的 `analysis.resolve_routes(record)` 另有入口 | 报告路径、角点、Pin/Net 引用和当前设计／帧的几何 | 用同一报告和同一快照从普通窗口、Replay 分别定位，比较端点与分支；未解析端点仍可查看报告值 |
| 快速切 Replay 帧。`loader::prepare` 重建 scene，按请求准备帧和地图、分析、时钟结果；Filler 时钟还可异步加载 | attempt、帧序号、请求代际，供场景、面板和覆盖层共同使用 | 延迟旧帧的结果，再切到另一阶段。地图、时钟、路径、高亮和 3D 只能展示当前帧适用的数据；待加载项显示对应状态 |
| 编辑后重载。原版 viewer 调 `MacroStagingState::apply_staged_moves`，重载流程再次调用 `reload_snapshot_analysis` | 暂存状态、已发布设计、报告来源和视图缓存有各自生命周期 | 宏位置提交后核对 Pin 和命中；加载上一版报告时保留来源版本。工程发布失败保留草稿，成功切换快照后丢弃旧视图结果 |

### 移除旧快照依赖的顺序

对应路径以 `ecos/chip-viewer/apps/chip-viewer-native` 为根。原生启动和重载共用 `PreparedViewer::from_native`。旧 DB 字段仅供旧入口使用。Net、Pin 和 Instance 已走按需 CXX 查询。

| 调用阶段 | 当前依赖 | 迁移后需要的数据或操作 | 验收 |
|---|---|---|---|
| 启动与重载 | `src/main.rs`、`src/app/state.rs`、`src/app/session/snapshot_reload.rs` | CV-01 会话打开、摘要、层目录、来源文件监视和错误。CV-03 收到查询时才遍历所需对象 | 仅提供三域文件启动，比较首个含有效几何的帧。重载成功后丢弃旧会话产生的搜索和选择结果 |
| 2D 每帧及显示控制 | `app/viewer/mod.rs`、`app/cpu/`、`app/render/` | CV-02 exact/LOD 批次、label 候选、unrouted guides、边界和样式所需字段 | 逐图层和类别比对，GPU/software/egui-only，带截图的无标题栏交互回放 |
| 侧栏和选择 | `app/analysis/search_worker.rs`、`app/viewer/mod.rs` | CV-03 有界名称及 ID 查询、区域选择、连接、细节和关联高亮 | 切换各搜索模式、Locate、框选、取消和重载。覆盖结果去重、上限、空结果及错误 |
| 3D、时钟树和分析 | `app/viewer/`、`app/analysis/`、`app/cpu/` | CV-04 同 revision 的场景查询、稳定对象关系和分析定位 | 2D/3D 切换、各类现有报告定位，并核对高亮和图层 |
| 编辑、保存及 Replay | `app/viewer/mod.rs`、`src/replay/`、Studio `chipViewerService.ts` | CV-05 权威变更和持久化、CV-06 frame session。Studio 接收提交和发布结果 | 保存重开和失败恢复。固定时间线回放，检查切帧、预取和分析 overlay 的 revision |

启动时的 Net、Pin 和 Instance 搜索目录均已移除。正式原生入口的发布条件是完整产品功能覆盖、同源交互通过及成对性能结果。独立验证入口可先检查 DB 打开和查询。

### CV-01 原生阶段可见性与 CV-03 All 搜索

- 原生画布启动用同一 C++ session 的逐层类别掩码选择阶段预设的物理层。类别事实在已存在的统计遍历中累积；Rust 继续解释阶段名称和用户显示偏好。重载保留用户层选择。`--eccdb`、三域、LEF/DEF 和 companion manifest 正式启动直接创建单一 CXX session；旧 `ChipViewDb` 仅用于独立 legacy baseline/build 与尚未接线测试。
- 原生 All 走 `Session::search_all`，覆盖放置实例/Halo、Net 布线（含 Via/Patch）、匹配的 I/O、Region 和 Row，保留有界结果与取消。已接入普通窗口原生搜索 worker、着色和 Locate。2026-12-09 Release headless GUI 在 Bus fixture 输入 `BUS` 返回 4 个 Net geometry IDs，Locate 到 `[450,940,2560,2050]`；视觉确认两条 Bus 路由及 Via 高亮，旧 DB trace 为零。与 Bus 模式返回的 6 个成员 IDs 有意区别，Bus 另包含成员 Pin。原版结果对照、更多对象类别及大型设计仍待集中验收。
- Bus 搜索/Locate 已接 CXX。层级 `DesignBus` 从 CXX session hierarchy 读取位序和 occurrence 绑定，显式 Bus companion 由 CXX 读取成员 Net/Pin 名，再映射到当前 session 的 Net、Pin 和几何 ID。2026-12-09 Release headless GUI 通过 `--eccdb` 与 geometry companion 打开 Bus fixture，`BUS` 搜索返回 6 个 ID，Locate 后镜头聚焦在 `[450,940,2560,2050]`；截图确认成员线段、Via 和 Pin 高亮，legacy DB trace 为零。三域 hierarchy 与扁平对象的真实生产 companion 仍需与 Studio 工作区联验。All、Group 的小设计搜索和 Locate 已完成，Studio 三域联验与旧版对照由 UC-04a 跟踪。

### CV-03 原生 Shape ID 与 CV-06 Replay 布局元数据

- 二维原生窗口的 Shape ID 查询使用当前 session 的 entity detail，按可见层与类别过滤并同步选中、连接详情和相机。Via 按展开层检查，伪造的无 Halo 句柄会被拒绝。CXX query 已接正式窗口。2026-12-09 原生三域 Release GUI 输入 Region ID `1`，返回 kind `5`、category `15` 和 bounds `[1500,500,7500,3000]`，Selection 面板及橙色 Region 高亮通过截图复核；隐藏全部 drawing categories 后重输 ID 返回 `shape 1 not found`、selection 保持空。两次 legacy DB trace 为零。定向测试验证有效路由、隐藏层／类别与无效句柄；路由/实例/Via 的三域 GUI 详情、普通 3D 和旧版 parity 继续验收。
- Replay 的 `scene3d::Metadata` 和 DRC review 的 `layer_focus::routing_layers` 使用 CXX 读取冻结 Binary v3 的布局元数据。读取 global、层目录和符号；Rust 保留层渲染角色和显示栈。保持 Recording 的路径、大小及旧文本 manifest 处理。冻结 v3 静态共享 checkpoint 已经由 CXX 投影。核心设计会话按 Recording 复用。

### CV-06 冻结 v3 的报告与时钟设计查询

- `Recording` 验证当前 attempt、文件清单与大小后，在本次帧请求中缓存冻结设计的 CXX session。RCX 批量消歧，并对每个规范 Net 只返回一次几何。STA 及 Filler 时钟从同一 session 获取端点和路由范围，区分实际 Via 身份，普通 STA 与 Replay 的路径图遍历已共用 CXX；坐标吸附与报告可用性仍需对照。
- Clock v3 包和内嵌 DRC 经 CXX 按需读取。时钟拓扑的表顺序、未知时序和现有阶段行为保持，DRC 保留外部输入优先级与冻结表中的 Net 行序号。冻结 v3 的共享 checkpoint 复用录制端投影，保留稳定对象键。旧文本 manifest、完整帧恢复、统一 provider 和真实 Replay 用例仍需推进。

### CV-03 Group 搜索按需查询

原生画布模式的搜索 worker 将 Group 名称匹配交给 C++ session，按 ECCDB Group 成员取已放置实例、Halo 和关联 Region，跨匹配组去重并限制返回条数。Locate 使用 native entity bounds。定向测试覆盖重叠组、区域、Halo、截断、无匹配及取消。2026-12-09 Release GUI 以正常 `--eccdb design.edb` 入口打开 ECCDB 原生 `IEDAEDB` Tech/Library/Design 三域，输入 `pair` 返回 4 个唯一 ID，与后端测试 bounds `[1500,500,7500,3000]`、`[1900,800,4300,2400]`、`[2000,1000,4000,2000]`、`[5000,1000,7000,2000]` 一致。Locate 后中心为 `[4500,1750]`，截图确认两个实例、Halo 和 Region 均高亮；旧 DB trace 为零。All 的原生进展见前一节。Bus 由同一 worker 调用 CXX session，Release GUI 搜索和 Locate 已验，详见本计划 CV-01/03。

### CV-03 Net 搜索按需查询

- `Session::search_nets` 按名称筛选 regular 和 special Net，对匹配网遍历紧凑路由 Segment ID 和可搜索的 standalone geometry ID。该路径使用原有顺序，最多返回 1,000 个去重句柄及截断标记。Rust worker 保留 regex、取消和错误反馈。启动与重载无需准备 Net 目录。
- 集成测试覆盖小设计 `MID` 的几何引用、空结果、截断和取消。XTest 已验证自动聚焦、平移后 Locate、橙色高亮及相机恢复。完整 routed test10 的 `VDD` 返回 851 项，宽泛匹配在 1,000 项截断。旧版 regex、特殊网逐对象结果、长 Wire 遍历中的取消及跨 LOD 高亮仍须按 UC-04a 验收。
- routed test10 使用相同输入回放 CXX Overview 首帧及拖动、平移和 Nets 开关，移除目录前后记录于 daily。独立 Release 探针测匹配、无匹配、上限和取消，使用字面名称匹配。正式旧、新入口的端到端对照按 CV-08 执行。

### CV-03 Instance 搜索按需查询

- 已移除 `PreparedViewer` 在打开及重载时请求的全量 Instance 目录。CXX 收到查询后为匹配的 placed Instance 生成实例及可用 Halo 的投影句柄，保留原顺序和 1,000 项上限。
- Rust 保留 regex 和取消。Locate 及 trace 按命中句柄从同一会话取得范围。仓库 fixture 已验证实例、Halo、未放置过滤、上限和取消。同源 ILVS 的 XTest 已验证 `U0` 高亮与 Locate。
- 完整 routed test10 的 CXX 原生 Overview 首个有效帧为 27.71 s（保留 Instance 目录）和 27.77 s（移除目录）。两次均通过远缩放拖动与 Nets 开关。正式产品的重复测量与大型设计 Instance 搜索耗时待验收。

### CV-02 未布线引导线

- 原生画布的后台准备从 CXX 请求引导线。CXX 遍历 ECCDB Net 的连接端点，先排除端点不足和已有非 Via 布线几何的网，再为剩余网解析数据库中的 I/O 和实例端口范围。按端口范围去重，使用旧绘制规则计算各中心、平均中心和联合范围。Rust 沿用虚线、类别开关、视口裁剪和每帧绘制预算。
- 旧 v3 Render 表不包含实例端口投影，旧引导线分析又直接扫描该表。原生路径按实际连接 ID 展开实例端口，不复用旧表缺失时的名称回退。已布线的特殊网也排除，避免额外引导线覆盖 PDN。验收分别核对与旧公式一致的 I/O 网、实例多端口，以及有布线时无引导线。
- 引导线和类别数由当前原生会话后台生成，重载时创建独立结果槽。同源小设计的 XTest 验证三条引导线隐藏和恢复，侧栏显示 10 / 10。完整 routed test10 的探针生成中位数为 194.310 ms，结果为空。重载和未布线 test10 的开销待补测。

### CV-02 原生网格定义

- CXX 从 ECCDB Floorplan 读取 TRACKS 和 GCELLGRID 的轴、起点、步长、数量及关联层名。普通画布把视口与需绘制的网格源 ID 传给 CXX。后端按设计范围求交，按定义生成最多 4096 条 DBU 线段。Rust 按缩放、屏幕间距和可见性选择网格，按原样式绘制。
- 用旧快照内无网格、原生三域含两条多层/单层 TRACKS 和两轴 GCELLGRID 的输入核对 CXX 字段和 GUI source。XTest 放大后确认网格出现，关闭物理层后关联 TRACKS 隐藏、GCell 保留，恢复后画面 hash 相同。截图已检查。
- 网格目录随 CXX session 加载和重载。正式窗口的精细、概览和软件绘制使用同一原生覆盖层入口。旧画面证据沿用作基线。新端点查询和正式窗口画面随功能批次统一验收。
- Studio 阶段入口发现非标准名称的 Design 文件时，与普通 Viewer 和 Probe 一样排除 `tech.edb` 和 `library.edb` 候选。确认设计为三域后仍按入口合同验证并传入这两个依赖文件。

### CV-01 原生画布跳过旧渲染索引预热

- `LoadedViewer::new` 和 `reload_snapshot_at` 目前无条件调用 `ChipViewDb::prewarm_render_indexes`，并行构造 Name、Net、ViewTile、Connectivity 索引。原生画布已从 CXX 取得网格、引导线、类别统计和按需搜索，普通 exact/overview 绘制走 backend。
- 对有原生 CXX session 的读取路径跳过这次全量预热；旧渲染器路径保留原初始化。验证第一次原生 viewport 前这些索引仍未建立，并以 routed test10 同源输入对比启动、首个有效帧和 RSS。侧栏或切换到 legacy renderer 的消费者若首次访问索引，仍可惰性建立。
- 条件预热已接入主窗口创建和重载路径。routed test10 原生入口单次回放通过；首个有效帧 28.53 s、RSS 12,668,628 KiB。之前保留预热的相同工作树配置为 27.85 s、13,617,708 KiB。首次 Overview 多 0.68 s，RSS 少约 0.91 GiB。UI 首帧及 legacy consumer 对索引的需求继续审计。

### CV-01 原生诊断摘要

- CXX `DesignSummary` 提供 DBU、site、master、TRACKS/GCELLGRID、instance 和 Net 计数。普通窗口在原生画布模式下用该摘要填充 Diagnostics。`via definitions` 延续旧 v3 的 Technology Via 定义计数，DEF 的 Design Via 定义单独报告。旧设计名称、bus、group、端点计数列入同源诊断字段对照。
- session fixture 核对 DBU、master、instance、Net 和网格定义计数。无头 GUI 用 XTest 点击真实 Diagnostics 按钮，通过原生帧 trace 检查打开和关闭的面板身份，再检查弹窗截图。首选 CXX 有网格、旧快照无网格的固定输入。
- 小设计和完整 routed ISPD2019 test10 均通过弹窗回放。Technology Via 分别为 1 和 67，与同源 v3 `TechViasPod` 相同。Design Via 分别为 1 和 12，与对应 DEF 的 `VIAS` 数量相同。
- 将设计名称、制造网格、DEF Group 数和 connectivity endpoint 数放入独立的 CXX 诊断查询。端子同一 Net 去重，普通网与不同的特殊网各计一次，与旧 v3 CSR 定义一致。Rust 在打开面板时获取该会话的诊断值，重载更换会话后重新读取。模块级 bus 位于旧 v3 的 hierarchy，三域原生 `Database` 当前没有持有该数据，继续由 CV-03 处理。旧面板的 `design version` 来自 v3 writer 固定填入的 `5.8`，原生 store 未记录输入 DEF 版本。
- 双连接 fixture 和 routed test10 的 Diagnostics 显示 5 和 3,957,499 个连接端点，Group 为 1 和 0，逐项与同源旧 v3 对照。实际 XTest 打开和滚动弹窗时画布视口保持，关闭后恢复弹窗区域。routed test10 独立 Release 会话首次诊断读取 18.89 ms，之后复用 CXX 会话缓存。重载表单的实际回放待验收。
- 内存、cache、delta 和 Viewer tile 统计沿用当前 Viewer 数据和旧索引，由 CV-02/CV-08 迁移。
- 旧 v3 连接记录改为首次查询时展开，打开仍校验 CSR 范围和 pin index。旧版预热、Pin 搜索、选择详情、分析和 Replay 通过原接口读取。原生 2D 和 Diagnostics 使用 CXX 数据。mmap、Zlib、Zstd 和错误索引回归通过。完整 routed test10 同一 legacy 入口各三次回放，首次有效 Overview 中位数 29.35→24.50 s，峰值 RSS 中位数 12,624,376→11,339,980 KiB。独立完整旧快照首次连接查询 3.20 s。该项历史测量属于 mixed build；native test10 首帧已验证，正式成对性能对照仍需完成。

### CV-03 原生高亮不回查旧快照

- native canvas 已收到 CXX 返回的 selection、Net/Instance/Pin 搜索句柄和对应高亮批次，但主 paint 尾部仍通过 `ChipViewDb::find_shape` 为 selected/search/clock-tree ID 画旧快照 overlay。
- 当 native canvas 存在时跳过只适用于旧绘制 ID 的 overlay 循环。CXX canvas 已在自己的 render batch 上绘制选中和搜索高亮。legacy 路径保持原有 shape overlay。以 Net、Pin、Instance 搜索和鼠标选择的无旧选择截图确认高亮、范围与详情。
- 原生 Net `MID` 和 Pin `U0/A` XTest 回放在关闭该旧快照循环后仍通过高亮/Locate，结果为 396 和 1,103 个橙色像素。Clock-tree 报告继续使用原 sidecar，layout Net 和 instance Pin 句柄现通过 CXX 查询并按角色绘制到 native batch。原报告对接和完整 headless 场景尚待 clock-tree sidecar fixture。

### CV-03 点选连接详情

- CXX 按所选几何句柄定位 routing Net、Instance/Halo 或实例与顶层端子。线段及直接属于 Net 的几何从该 Net 的已有反向连接范围读取。Instance/Halo 遍历该实例的端子，Pin 查询只取命中端子。每条不同的普通网或特殊网连接均保留 Net 名，未连接的端子返回空记录。
- 接口返回连接总数和最多六条明细，数目超限时显示省略量。Rust 在选择变化时读取一次并在当前选中面板复用，原生路径不触发旧 v3 全量连接投影。验证双连接、未连接、无效句柄、有界路由 Net 和实际点选后的面板文本。连接高亮和通用框选单独验收。
- ILVS 用 XTest 搜索及 Locate `U0/A` 后实际点选，滚动 Selection 可见 `U0/A (BUF)` 连接到 `IN`，viewport 保持。routed test10 的 `pin1` 原生句柄返回总数 2,762，匹配旧 v3 CSR，CXX 返回六条明细。Release 单次冷查询 16.77 µs，五次后续查询 1.17–1.84 µs。probe 计时从已有实体句柄开始。
- 旧 Selection 连接行是文本。原生面板把每条连接的 Net 名变成可切换控件，以 CXX 返回的 Net ID 匹配当前 exact 视口批次并高亮，遵守可见层和类别。Overview 仍按聚合层级绘制，Net 高亮在回到 exact 时恢复。再次点击、改变选择或按 Escape 清除高亮。验证点击连接行改变画布像素和可见高亮数，清除后恢复。
- ILVS XTest 验证 `U0/A` 的 `IN` 高亮覆盖两个可见基元，关闭 M1 时为零，恢复图层后回到两个。进入 Overview 时高亮暂停，回到 exact 恢复。再次点击关闭后画布像素还原，Escape 清除原生选择。routed test10 继续通过远缩放拖动和 Nets 开关回归。

### CV-03 通用区域选择

- 工具栏 `Box select` 切换原生 2D 框选，普通拖动替换选择集，Shift 拖动追加，Ctrl 或 Cmd 拖动切换命中的对象。浏览模式和宏摆放各自保留现有交互。鼠标释放时 Rust 提交 DBU 矩形及可见层和类别，拖动过程中只显示矩形。Escape 清空选择或取消当前拖动，重载丢弃旧会话句柄。
- CXX 从原生空间索引按限量候选读取可绘图形句柄，并用精确几何相交过滤。选择集包含原生几何和布局投影 Instance、Halo、Row。选择框中的实例 Pin 端口展开单独验收。使用有界候选和结果，截断时在面板显示。返回值只包含句柄，Rust 以现有绘制批次高亮和显示所选数量。
- ILVS 的连续 XTest 回放已验证普通框选、Shift 追加、Ctrl 切换和 Escape 清空，视口保持。初次回放中 X11 持有 Shift，Viewer 却记录为 Replace。harness 在映射并完成首帧后重新转移输入焦点，同一 Release 构建收到正确修饰键。逐步截图核对选中数量和左右实例高亮。主选对象顺序、实例 Pin 和其它输入仍待验。
- 首次精确空间索引可能很慢。释放后在独立 worker 查询，每个画布同一时间接收一个请求。UI 保持当前视图，Escape 忽略在途结果。后续查询复用该会话的索引。

### 当前代码审计与 parity 结论

- ECCDB 提供实例范围查询、权威几何修改与原始物理数据。普通 Viewer 的 Shape 索引、精确投影和拾取在 `chip-view-backend/cpp`，从权威 Design／Tech／Library 记录构建展示批次。旧 SDK 的重复展示查询及投影已退役。
- ChipViewer 的 `ChipViewBackend` 是不可变记录切片接口，`ChipViewDb` 从 records/owners 构建层索引、shape ID 索引和额外查询结构。仅替换底层 snapshot reader、继续满足 `shapes()`/`owners()` 完整切片合同，不符合“Rust 只渲染”的目标。
- ChipViewer 的 GPU tile worker、绘制 cache、label 排版和 camera/presentation 目前都在 Rust。迁移首切片应只把数据库 viewport 查询、LOD 查询和 hit-test 移出 Rust，避免同时重写 GPU renderer。
- 原生 canvas 的 TRACKS/GCELLGRID、网格计数和 ZoomVisibilityRules 已从 CXX Floorplan 初始化，不再由旧 snapshot grid catalog 提供。legacy GPU/CPU workers 仍从 ChipViewDb 读取 context-grid metadata。
- Studio 的 workspace/session 生命周期仍属于 Electron。几何命令可逐步改成 viewer native session 操作，工作区 revision 通知、宏参数写回和已发布 artifact 校验仍由 Studio 集成负责。
- 新增 `chip-view-backend` CXX crate，作为 native app workspace dependency；提供三域 binary open、summary、viewport refs、exact render primitive batch、hit-test、LOD occupancy、编辑事务、headless probe 和普通主窗口 session。普通权威输入不再要求并行打开旧 `ChipViewDb`，未迁移消费者与延迟调用仍需逐项清除。
- 首轮 overview 切片曾由原生 session 调 `GeometryQueryService::queryOverview`，作为过渡验证 overview→exact→pan→hit-test。当前 Overview 改由 backend 缓存维护；exact route payload/hit-test 已迁入 backend，ECCDB 旧 Viewer API 仅作为兼容调用保留。
- headless 验收规则已写入 Ecos Studio `AGENTS.md`：需要回放真实 GUI 输入，并用图像工具检查截图，不以进程存活代替视觉验证。
- Xvfb headless interaction harness 使用 XTest 回放滚轮 zoom、拖拽 pan、点击选择；对 viewport、中心点、zoom、命中 ID 和截图差异做断言。实现时用图像工具检查初始/缩放/平移/高亮帧，后续 UI 替换也必须运行此视觉验收。
- 首轮独立 ECCDB core 构建已通过。视口/geometry 相关原生测试 18 项通过，包括百万实例视口和并发冻结查询。这只验证既有核心服务，不代表完整 ChipViewer CXX backend 已完成。
- 首轮 test10 parity 发现 Rows projection 缺失 1,281 个，Via-expanded rectangles 的 category 不一致 78,404 个。加入 floorplan row bounds viewport projection，并按 payload header 的 Via 关联修正展开图形 category 后，全 bounds signature rerun 通过：旧、新各 984,013 primitives，old-only=0，new-only=0。这个结果只覆盖 projection signature，不代表选择、渲染和其它功能整体等价。

### Replay 边界

ChipViewer 的 Offline Replay 是产品功能，必须纳入新架构需求。iRT、iCTS、iFP、签核工具和 Python 流程生产录像，录制与稳定对象键代码由 ECC 工具层的 `src/replay` 和 `ecc_replay_capture` 构建目标提供。CXX backend 拥有历史帧状态、恢复、索引和投影，按相同历史对象键读取录制结果。ECCDB core 提供权威数据库及通用查询。Playback UI、章节/进度、动画和相机呈现属于 Rust Viewer；C++ backend 负责为 Replay 当前帧提供/恢复 ECCDB 原生状态、按视口查询和更新派生索引。

### 实例 Pin 的按需投影

实例 Pin 搜索和检查使用以下 backend 合同。

- 普通视口保持旧版绘制范围。全 test10 视口实验证明，批量加入所有实例 Pin 会额外生成 26,176,694 个图形。搜索 worker 通过 CXX 取得有界结果，CXX 在结果高亮及局部点选时通过 occurrence API 展开几何。
- backend 将 occurrence rectangle/polygon/via component 展开成只属于 Viewer backend 的 projection records。每项至少保留投影 ID、instance/ITerm/master pin、pin 与 net 名、layer、kind、flags、bounds 和可绘制几何。它们不是 ECCDB authoritative shape，也不写回 ECCDB binary。
- 投影 ID 在同一只读 session 的 render、hit-test、search、selection detail 间稳定。backend 对 `(instance_term, master_pin, component_kind, component_ordinal)` 按需分配 session ID，保留完整的 EnTT index 和 generation。当前构建使用 64 位 DesignEntity，不能把 ITerm 当作 32 位字段。索引保存键和句柄，坐标随查询展开。加载新 DB/revision 时替换索引并更新 geometry epoch。编辑接入时需验证投影句柄失效规则。
- 搜索返回 ITerm 级别的投影句柄和关联 Net 几何 ID。高亮批次按 ITerm 展开各 PORT，定位框基于展开后的 Pin bounds 和关联 Net 几何 bounds 的并集。局部点选使用同一只读 session 的几何来源，按组件返回详情。
- 第一阶段限 placed 实例和 Pin 名称/几何查询。未放置实例、无 geometry 的 master pin、特殊 VIA component、隐藏 layer/category、旋转/镜像以及 transform overflow 必须有明确测试结果；不擅自将相同 master 的多个 instance 合并成一个屏幕对象。
- 仓库内 LEF/DEF 用例已验证两个 PORT、rect/polygon、三层 VIA、八种 DEF 朝向、聚合 bounds 和未放置实例排除。旧 `ShapeNameIndex`/legacy v3 的完整返回语义及 test10 实例采样仍待对照。
- test10 开发构建的原启动目录耗时 28.61 s，返回 5,756,862 项。当前搜索 worker 调用 CXX 执行有界搜索，最多返回 1,000 个去重结果，保留 Rust regex 和搜索取消。限定名探针启用实例预过滤后耗时 323.918 ms，显式使用实例名索引时耗时 0.054 ms。宽泛匹配在第 1,001 个候选停止，耗时 3.519 ms。该探针使用字面匹配回调。release、完整 GUI 启动和搜索期间帧响应仍待比较。

### 原生 2D 画布启动摘要

- CXX session 从 ECCDB 设计元数据读取 DBU，初始视口优先使用 DIEAREA，缺少 DIEAREA 时使用有效 core/row 范围。网格使用同一设计范围。构造摘要无需遍历投影表。
- 原生 2D 画布使用该摘要设置相机和坐标单位，标尺、鼠标坐标和测量读数使用同一个 DBU 值。3D、编辑、分析与旧快照入口继续按各自的迁移任务验收。
- 用原生三域文件和 LEF/DEF 检查摘要，再用缺少 DBU 的旧 manifest 与带 DBU 的原生设计一起启动主窗口。回放 DBU/微米切换，确认相机范围稳定并复核标尺截图。图层目录随后按物理层 ID、流程顺序、规则值和可见状态单独验收。

### 原生物理层目录

- CXX session 从 ECCDB Tech 读取物理层 ID、工艺顺序、名称、类型、方向、线宽、pitch、最小间距及 LEF58 规则数。使用与旧 v3 reader 一致的单位和空值约定。按物理层的图形计数复用现有分类遍历，包括 Via 的逐层展开计数。
- 原生 2D 使用目录初始化侧栏和渲染层，主题切换复用当前层元数据与可见状态。3D 仍使用旧几何入口，层 ID 与旧快照对照验证。
- 用含 routing/cut/无几何层的 LEF/DEF 验证目录，同时在 test10 对照旧 v3 各层字段与统计。XTest 操作图层开关，检查隐藏图层的绘制与命中，并复核侧栏与画布截图。
- 已完成同源 test10 原始输入的 18 层对照，字段及计数差异为零。小设计在同一视口隐藏 M1，图形数为 7→2→7，悬停回到相同走线 ID。主题切换和隐藏图层的实际点击验收仍待补齐。
- 原生 2D 的 Drawing Data 总数使用 CXX 投影摘要，类别计数来自同一会话。Unrouted guides 仍从旧路径取得，待按 CV-02 迁移。

### CV-01 原生会话重载

- 原先的 `PendingReload` 仅准备旧快照，重载后会退出原生 2D。现在启动和重载共用 session、目录与搜索数据的准备逻辑，并监视当前 LEF/DEF 及旧快照的依赖文件。
- 重载准备留在现有后台 worker。成功时 UI 一次发布新会话与目录，保留相机、单位及仍存在的层的可见性，同时重建依赖 session 的查询状态。失败时沿用当前会话，显示错误。
- XTest 使用独立的 DEF 副本，先点击工具栏 Reload 验证会话仍能查询，再替换 DEF 验证自动刷新后的设计范围，最后移除 DEF 验证错误提示和旧会话继续绘制。层开关行为另用测试验证。编辑命令和正式单 session 打开分别按 CV-05 和 CV-01 验收。
- 已验证上述 XTest 流程及两项自动刷新单测。刷新后缩放级别和图层可见性保留，当前相机在新设计范围内重新计算视口，已选中的原生会话句柄清空。正式单 session 与最大设计重载性能仍待验收。

### CV-01 三域文件接入主窗口

- 普通窗口几何输入支持 `--native-canvas-binary TECH LIBRARY DESIGN`，并与 LEF/DEF 输入互斥，由同一个正式加载和重载入口交给 CXX。三域均纳入文件监视。
- 普通 `--eccdb`、三域、LEF/DEF 和附带权威设计的 manifest 均使用 CXX session。全目标 Cargo 依赖图和正常运行时入口都要复核。
- 已用同源 ILVS 旧 v3 和三域文件跑通 Release 主窗口的 XTest 回放，覆盖 LOD、缩放、平移、点选、DBU/微米、M1 开关和 Pin 搜索高亮。结合小设计及完整 routed 基准的文件恢复结果验证后续格式选择。

### CV-02 原生 2D 的 LOD 输入

- CXX session 提供投影总数和原生 Overview 基础 tile 尺寸。主窗口的原生 2D 使用这些值决定 exact/overview 切换及层级，旧快照的预计算 tile 数不再限制原生 Overview。
- Rust 继续将相机尺度和交互状态用于渲染策略。保留缩放迟滞、类别过滤及编辑时的精确绘制。CXX 提供实际查询结果。重载后按新会话重新判断层级。
- 用不含旧 Overview 数据的快照启动相同原生设计，在 XTest 下验证实际缩放、Overview 与 exact 切换、图层开关和点选。类别聚合、backend 缓存和完整 routed 帧耗时继续单独验收。
- 已通过零旧 tile 的单测和同源 ILVS 三域文件的 Xvfb 回放。原生 Overview 的输入为当前会话的投影数和基础 tile 尺寸。完整 routed 在低缩放时的连续平移、滚轮输入及类别切换仍需独立测量，重点检查交互期间进入 exact 路径产生的批次大小和用户等待时间。

### CV-02 完整 routed 交互诊断

- 在 trace 开启时分别记录 CXX 批次查询和 Rust 绘制提交耗时。用真实主窗口在远缩放执行拖动，记录首次有效概览、输入后的第一个视口变化、返回图形数和 RSS，并复核截图。
- 若远缩放拖动触发全设计 exact 批次，原生画布在概览尺度的相机移动期间保留 Overview。近尺度仍走精确批次，旧版路径沿用现有相机策略。类别过滤和静态缓存另行验收。
- 基线已复现拖动导致超大精确批次及 wgpu 缓冲区超限。CXX 按原生网格计算视口 tile 数，逐级放粗直到覆盖网格不超过 4,096 个 tile。高度或宽度跨负坐标时仍按与 ECCDB 相同的向下取整规则计数。
- 完整 routed test10 在 0.25× 的实际拖动回放已通过。原生三域 session 的首次有效概览为 94.84 s，其中首次 CXX 概览请求 66.98 s。后续带视口更新的 CXX 概览查询为 0.37–0.40 ms，拖动期间没有生成 exact 批次。backend 需分别记录首次空间索引构建和 Overview 聚合耗时、迁移到独立可重建的 backend cache，并验证类别过滤及远近缩放切换。

### CV-02 首次 Overview 聚合

- 粗层级复用会话启动时的图形计数遍历，从布线、逐层 Via 和布局几何记录每个 tile 内各图层及类别的包络和计数。该路径无需先建立精确查询索引。
- 按视口和类别掩码筛选后合并同层记录，供 Rust 绘制。CXX 在类别过滤或请求落在粗层级时使用会话摘要，无类别过滤的细层级仍可查询 ECCDB Overview。聚合包络和计数反映候选投影，跨 tile 的图形可重复计入。大设计的 CXX 粗缓存最多用八个线程按 Wire 分批累积，合并保持同样的类别、图层、占用格与计数。编辑后按现有 revision 失效规则重建。
- 同一完整 routed test10 的 0.25× 回放中，首次有效概览从 94.84 s 降至 31.20 s，首次 CXX 提取摘要为 0.736 ms。关掉 Nets 再恢复的回放通过。进一步的验收覆盖精细缩放、独立缓存持久化、编辑失效、Replay 和正式单会话的端到端性能。见本日实验记录。

### CV-02 密集视口放大

- CXX 粗摘要按图层和类别记录每个投影分配到的首个 tile。只累计包络完全落入视口的摘要项，跨 tile 的线路只计一次，每一层 Via 投影独立计数。
- 普通 2D 窗口在安排精细绘制和自动 hover 查询前检查摘要。候选超过现有绘制预算时直接请求会话粗层级，精细绘制后的实际顶点预算仍有效。主动点击继续走原生拾取。
- 大设计首次进入精细视口时由单个后台任务请求 CXX 精细批次。窗口在等待时绘制粗层级并继续更新相机。收到结果时核对视口、图层、类别和设计 revision。过期结果丢弃，随后查询当前视口。自动 hover 和尺子吸附等当前精细批次可用再启用。主动点击仍可同步触发原生查询。
- 已回放完整 routed test10 的 0.25×→1.706×→0.25×。相同 0.653× 视口的查询从 49.47 s 降至 0.473 ms。Rust 按屏幕间距隐藏挤在一起的 TRACKS／GCELLGRID 描边，放大图可辨认原设计纹理。独立小设计验证了真实网格的图层开关以及概览切回精细绘制。归档深缩放首次精确拾取、索引构建及正式原版对照仍待验收。

## 3. 目标架构与职责

```text
LEF/DEF / ECCDB binary / Replay frame
                │
                ▼
ECCDB Core（C++）
权威 Tech/Library/Design 实体、ID、关系、真实几何、业务写入、binary IO
                │ 原生 API
                ▼
ChipViewer C++ Backend（CXX 接入）
持有 ECCDB session、视口查询、viewer spatial index、Shape 投影、LOD/cache、命中/编辑/replay 数据
                │ 批量 DTO
                ▼
Rust ChipViewer
UI、相机、输入、图层显示状态、GPU/software 绘制、Playback 控件和动画
```

### ECCDB 核心负责

- 权威设计实体和稳定 ID，包括 Technology、Library、Design、Net、Wire、Segment、Via、Patch、Pin、Instance、Layer、Via definition 等真实设计对象及其关系/属性。
- 面向多个 EDA 消费者的原生创建、查询、编辑、删除、校验和持久化能力。
- 保证编辑不变量所需的 owner/connection/name 关系及必要通用索引。索引应服务数据库语义和多调用方，不包含屏幕 camera、LOD 或 viewer cache 状态。
- LEF/DEF 导入导出和新的 ECCDB 权威二进制读写。
- 提供数据库 revision/geometry epoch 或等价变更通知，使调用方能正确使派生缓存失效。

### ChipViewer C++ backend 负责

- 持有 ECCDB 原生 session，并为 Rust 提供稳定的 CXX 调用边界。
- 建立面向 Viewer 的空间索引、tile/LOD 金字塔、viewport cache 和 render cache。可按需预热或从独立缓存恢复。
- 按 viewport、layer mask、category mask 和 LOD 生成渲染需要的 shape/primitive/vertex batch。屏幕 Shape 是由 Segment/Via/Rect 等权威几何计算的投影，不回写为 ECCDB 实体。
- 完成 hit-test、marquee selection、对象详情和关联对象/Net/Wire 查询，返回稳定数据库 ID 与所需高亮数据。
- 执行 Viewer 请求的编辑、revision 更新、受影响索引/cache 刷新，以及 Viewer replay frame 的数据库恢复与几何查询。
- 输出查询计时、cache hit、候选数、返回 shape/vertex 数等诊断数据，支持性能对比。

### Rust Viewer 负责

- UI、交互输入、相机、viewport 坐标换算、缩放/平移、图层/类别显示状态、选择面板、标签和 GPU/software/egui 绘制。
- Replay 的时间线、播放/暂停/速度、过渡动画、相机编排、日志/dashboard/分析面板和场景 presentation。Replay 当前 frame 的数据库和精确几何通过 CXX backend 获取。
- 通过 CXX 批量接口请求视口数据并传递用户事件，不重建权威几何数据库，不维护 ECCDB 几何的第二套空间索引。

### 独立分析 provider

流程继续发布 DRC、天线、LVS、STA、IR/power map 等产物。目标 C++ backend 按来源维护读取模块，提供分析记录、数值、bounds、source object references。Rust 绘制 UI overlay；需要与几何命中/筛选关联时由 backend 根据稳定 ID 和视口信息协助查询。新架构不要求这些分析结果成为 ECCDB 的核心实体。

## 4. CXX Backend 接口能力清单

具体 C++ 签名可在实现时按 CXX 限制落到 POD/Vector/opaque session；以下是稳定行为合同。

| 接口域 | 必须支持的行为 |
|---|---|
| Session | `open` 新 binary/LEF-DEF/Replay frame，关闭/取消加载，返回错误和基础加载统计；session 是原生 ECCDB 所有者，生命周期长于所有请求 |
| Summary/catalog | DBU、die/core bounds、layer catalog、绘制类别统计、design revision、可选 clock/connectivity metadata |
| Overview/LOD | 查询 viewport 对应 LOD tile/occupancy/layer summary；返回 level、bounds、tile revision；支持异步/取消长预热 |
| 精确几何 | 按 viewport、layer/category mask 查询 exact primitives；返回 segment、via-expanded shapes、rect、polygon、point、instance geometry 和绘制属性 |
| 命中和选择 | 点命中、容差命中、框选、可见层过滤、selected entity summary；高亮通过 ID 和/或批量绘制投影返回 |
| 名称和实体检查 | 按模式有界查找、取消和截断。按 ID 查询 entity kind/name/owner/net/wire/layer/parent/relations，以及连接和端点摘要 |
| 编辑 | 支持现有宏暂存和摆放操作，包含成组位移、朝向、状态、预览和应用。事务结果含 accepted/rejected/conflict、revision 和受影响 ID。由 backend session 提供 save/discard |
| Replay | 打开/切换已记录 frame 的 ECCDB 状态、取 frame metadata、恢复当前 frame revision、查询当前视口及对象变化；Rust 控制 playback timing 和 presentation |
| Cache/index | warmup 状态、cache hit/miss、epoch、局部失效或全量失效、缓存装载/保存；缓存不能跨 source revision 复用 |
| Diagnostics | 记录 backend 查询、projection、LOD/index、marshal 计时与计数，方便 UI 状态展示及基准报告 |

跨 CXX 边界使用拥有型批量 DTO。每个 primitive 至少包含稳定 `entity_id`、primitive kind、layer、owner/domain reference、viewport-local geometry、必要 flags 和 revision。避免借出 EnTT 指针/span 跨越 CXX 生命周期，避免逐 shape 调用。

## 5. 权威格式与 backend cache

ECCDB 权威文件沿用 native container v2 和数据库 Binary writer/reader，当前 Tech/Library/Design schema 为 13/7/19。Tech 12 和 Library 6 的历史几何池在读入时转换。带投影的旧 ChipViewer Binary v3 作为兼容和对照输入保留。独立编辑另存仍用 v3 容器，带 `kNativeDesignOnly` 标记。两种 v3 包都保留权威设计块。[版本规则](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md#7-归档和版本策略)

CXX backend 持有 ECCDB session，按视口及用户操作计算 renderer Shape、Via 投影、Owner relation、LOD tiles、搜索/命中辅助索引和报告关联。可重建 cache 独立于 ECCDB 权威文件，cache schema/algorithm 版本由 backend 管理，并绑定 ECCDB 来源、revision 与 Tech/Library。缺失、错误或 revision 不符时从同一 session 重建。Rust 仅持有 UI 状态、渲染资源和批次结果。

Studio product companion 负责关联现有 Tech/Library/Design、geometry companion、报告来源及 backend cache 路径。它不能改变 ECCDB 权威文件的语义。保存编辑时通过 ECCDB 既有 session/write API 写入当前三域格式，并以同一产品发布边界原子切换活动来源。

| 存储项 | 唯一责任方 | 持久化合同 |
|---|---|---|
| 设计实体、ID、Net/Wire/Segment/Via、Instance、源几何及必要核心索引 | ECCDB | 现有 native container/schema 与 Binary v3 reader/writer；schema evolution 依数据库 owner 的决定执行 |
| Viewer render/shape projection、空间 index、LOD、报告索引、命中/选择 cache | CXX backend | 独立可重建 cache；绑定 source/revision/cache schema/算法版本 |
| cache 路径和外部报告输入 | Studio/ecc 产品层 | 作为 companion/reference 传给 session；不复制为 ECCDB 权威字段 |
| UI 相机、主题、窗口、即时选择控件 | Rust Viewer | UI session 内状态，不进入 ECCDB |

性能测试使用同源现有三域文件，分别记录 database open、backend index/cache build、首帧、viewport query、UI submit 和 cache hit/miss；旧 Binary v3 作为 legacy baseline 单独报告，不对权威格式作 schema 实验。cache 冷启动、热启动和删除重建属于 backend 测量，不与 ECCDB archive write/read 混成一个阶段。
- 精确 Shape 作为视口投影优先即时计算并使用有界 LRU；只有性能测试证明全量持久化 projection 更快时才扩展 sidecar。
- 编辑后 backend 更新局部索引/tiles/cache；无法确认局部影响范围时使相关 revision cache 失效再重建，不能返回旧 epoch 的高亮或 viewport batch。

## 6. 迁移步骤和删除策略

1. **功能/消费者审计**：从 ChipViewer `main.rs`、`ReplayApp`、`ChipViewDb` 查询调用、渲染模块、Electron service 和 ECCDB service 建功能矩阵。区分生产功能、测试辅助、Rust 验证专用代码。
2. **稳定最小 ECCDB 核心**：确定 canonical entities/IDs/relationships、原生 CRUD 与 binary contracts；将仅由 Rust 验证需要但不属于 ChipViewer/EDA 核心的数据 DTO、geo path 和 binding 辅助列入删除清单。
3. **建立 Viewer C++ backend + CXX bridge**：在 ChipViewer workspace 加 backend crate，session 持有 ECCDB Database/Context，暴露批量查询/LOD/hit-test/edit/replay data API。
4. **替换读取和查询路径**：按可运行、可回归的垂直切片迁移，最终停用 full shape table、Rust-built shape spatial indexes 和旧 v3 reader。UI 显示、标签与绘制策略留在 Rust。
   - 4.1 扩展 CXX render DTO，使其携带现有 Viewer 过滤/着色必须的 layer、drawing category、owner domain/ID、net/wire/source-path、primitive flags 和 geometry epoch；为线段、矩形、多边形、点、Via 展开结果和 placed-instance 投影建立 Rust/C++ 同一 fixture 的稳定 ID/几何/属性测试。category 值遵循 ChipViewer `DrawingCategory` 顺序，无法归类时使用 uncategorized=31；所有 owner domain 的映射需要针对真实 fixture 逐步补齐。
   - 4.2 在主 `ChipViewerApp` 的 canvas scene 输入处接入 native viewport batch 和 overview batch。先保持旧 `ChipViewDb` 仅服务尚未迁移的搜索/详情/分析面板，不得再由旧全量 Shape table 提供已迁移 canvas 的几何；旧、新 scene 在相同 viewport 下对比 primitive ID、bounds、layer/category filter 和截图。
   - 4.3 将点选、框选、选择高亮和详情 ID 解析切换到 backend 查询。补齐 backend marquee、entity detail/owner lookup 合同后，移除这些操作对 Rust ShapeId/owner 索引的调用。
   - 4.4 按消费者迁移图层/类别统计、搜索、连接查询和编辑命中；每项都有 headless 输入回放和结果签名后，才删除对应 Rust 全量表/索引。
   - 现有独立产品参数、三域和 LEF/DEF 输入由正式 viewer CXX 会话读取。旧单文件快照属于旧 viewer 对照格式，不用于新增 ECCDB schema。
5. **迁移编辑与 replay 数据访问**：把共享文件命令对几何数据库的传输替换为 native session calls；Electron 保留 workspace revision、macro 参数和文件发布职责。Replay UI/playback 留 Rust，backend 提供当前 frame 原生数据。
6. **固定持久化边界**：ECCDB 使用现有 native container v2、Tech/Library/Design schema 和 Binary v3 reader/writer。backend 通过 CXX/现有 DB 写入接口访问权威状态；cache、索引、LOD 和 viewer projection 独立保存在 backend cache，不扩展 ECCDB 权威 schema。旧 Binary v3 只作为 compatibility input/legacy baseline。
7. **按消费者删除旧代码**：每个删除项需由 rg/build/tests 证明无生产调用。保留独立分析 provider 与 ChipViewer 的 Replay 表现模块，不因为“geo”或“replay”名称统一删除。
8. **集成、headless、perf gate**：新路径满足语义、无窗口 Rust GUI 测试与性能报告后，移除替代实现和旧专用验证代码。

### 执行进度

- 第 1 项已完成代码级首轮审计，但完整逐调用消费者清单仍需随主 Viewer 接线补齐。
- 第 2 项已确认可复用 ECCDB native `GeometryQueryService`、`GeometryPayloadService` 和 `GeometryEditService`，不更改 Binary V3 或 native container/schema。
- 第 3 项已完成第一版 `chip-view-backend` CXX session，支持三域 binary/LEF-DEF open、bounds、refs/render/overview batch、hit-test；Ecos wrapper/build-binaries 可构建并 stage `eccdb_core`。
- 已完成隔离 eframe native view 的 Xvfb 交互验收。主 Viewer 已接入该会话，按矩阵推进剩余功能。代码审计确认旧 `ChipViewBackend` 的完整切片合同和 `ChipViewDb` 启动期索引不能承载 native session，因此第 4 项拆为 DTO parity、主 canvas 接线、选择/详情迁移、再逐消费者删除旧表/索引四个检查点。隔离 view 不计作主 Viewer 替换。
- 第 4.1 的 DTO 与 placed-instance 首批实现已完成：reference/render primitive 携带 category 与 owner/net/wire/source-path 元数据；C++ 将 ECCDB owner/net/master 元数据映射到现有 DrawingCategory，并通过 `queryInstances` 加入 viewport-local instance bbox 与 halo 投影。projected refs/render 共用稳定 tagged ID，placed instance hit-test 返回该投影 ID。ECCDB test10 LEF/DEF 与小型 headless GUI fixture 均验证通过。
- 普通 `ChipViewerApp` 的权威打开入口现接入原生 2D exact/overview、设计范围、DBU、物理层目录、点选和 hover。搜索、部分选择、诊断、分析、3D、Replay 与编辑按矩阵逐项迁移，旧类型仍有剩余消费者。test10 全设计 primitive 签名 parity 已通过，但 LOD 颜色密度不同且首个 Overview 较慢，逐视口像素、功能 parity 和性能仍待完成。

后续按 CV-01 的打开/重载、CV-02/CV-03 的统计、原生查询和交互逐项替换。现有三域二进制作为 authority baseline。正式单 session 的 format 错误、保存/重载和所有消费者接线仍需验收；ECCDB 使用现有序列化格式。DB 保存继续使用现有三域写入格式。编辑、Replay、分析和 3D 各自验证 revision 一致性，再在 Studio 集成回放中验证它们之间的切换。

## 7. 测试矩阵

| 层次 | 场景与断言 |
|---|---|
| ECCDB core | Tech/Library/Design open/save/restore；Net/Wire/Segment/Via/Instance IDs 和关系；移动/删除/恢复后 owner/order/connectivity；未知/过期 ID；binary version/schema/截断/表范围错误 |
| CXX backend | Session 生命周期；CXX DTO 所有权；相同 viewport+mask 返回稳定 primitive；Via expansion、polygon/point、extension/shape attributes；LOD 与 exact bounds 一致；hit-test/框选/高亮 IDs 正确；编辑 revision 与 cache epoch 同步 |
| Cache/binary sidecar | cold build / warm open；source revision 变化、算法版本变化、文件损坏时拒绝 stale cache 并重建；原子发布/中途失败后旧缓存仍可安全忽略 |
| Rust GUI headless | Xvfb 启动真实 Rust Viewer，使用 XTest 回放鼠标和键盘。覆盖加载、首帧、pan/zoom、LOD、layer toggle、search、point hit、marquee/highlight、详情、edit/save/discard、Replay frame/play/step。无窗口管理器的运行保留窗口像素和 trace，复核截图中控件、画布和高亮。应用内部标题栏配置单独记录 |
| Replay | catalog schema/step 边界、缺帧/损坏 frame、预取取消、正反步进、2D/3D frame 对齐、clock/DRC/STA/IR overlays 和 signoff snapshot revision |
| 分析 provider | DRC、antenna、LVS、STA 多 corner、IR map 对应旧/新 geometry revision；缺失 sidecar 时 Viewer 其他功能正常 |
| 集成/打包 | Cargo+CXX+CMake native link，Studio packaged binary 能打开 ECCDB 并按保存/编辑工作流运行；Linux headless/真实图形路径均验证 |
| 删除验证 | 删除 Rust 验证专用 geo 功能前 rg 调用点、完整 workspace tests/build；保留功能有明确新 backend/headless 覆盖 |

## 8. 新旧版本性能对比规程

### 基线版本和输入

- **旧版**固定为迁移前 ChipViewer/ECCDB commit 和完整构建配置。记录 ECCDB 与 ecos-studio 两个 commit、Cargo.lock/CMake 配置、编译模式、编译器版本和渲染 backend。
- **新版**记录同样信息、Binary 主版本/schema、CXX backend revision 和 cache 设置。
- 大规模 routed 主测试使用本机 ISPD2019 `test10/def/12.t10.def`，2,641,862,207 bytes，配 `ispd19_test10.input.lef`。较快的功能回归使用 `ispd19_test10.input.def`，134,568,170 bytes。两份输入分别出结果。含实例、Pin、regular/special Net、routing/cut layer 的小设计用于交互和固定成本检查。
- 记录并固定输入 DB／LEF／DEF、map／Replay sidecars 的来源、文件清单、大小与录制 attempt。新旧版从语义等价的设计状态启动，不把文件生成时间混入 Viewer 查询；分开测旧 snapshot read、ECCDB three-domain restore 与 backend projection。

| 二进制阶段对照 | 入口与变量 | 用途 |
|---|---|---|
| B1 旧 snapshot v3 原有输出 | `snapshot.py::save_eccdb_snapshot` 按 workspace 的 `geometry.snapshot_codec` 发布。产品默认 zlib，归档 API 的默认 Zstd 单独区分 | 锁定真实旧版体积、写出分段与产品读取基线 |
| B2 旧 snapshot v3 无压缩 | 在同一 `ChipSession` 上用 `BinaryCodec::kNone` 写出和读取 | 比较 B1/B2，隔离 v3 的压缩与读取策略成本 |
| B3 三域 native container v2 | `Database::writeBinary` / `Database::open(BinaryInput)`，沿用 12/6/19 schema | 测权威数据存取、数据库恢复和 CXX 首次投影，记录文件数量与总大小 |
| 新版正式入口的 backend cache | ECCDB 现有三域格式，测冷启动构建、热启动、命中/失效/损坏重建 | 分别报告 DB open、backend index/LOD、首帧和 viewport query |

B1/B2 是旧 ChipViewer snapshot v3 baseline，B3 是既有 ECCDB 三域 authority。新版不增加或删除 ECCDB 投影块。LOD、空间查询和缓存落在独立的 backend。恢复及首帧分开计时。同一实验只变动明示变量，B1/B2/B3 archive 诊断单列；产品速度对照要求旧、新正式入口均能完成同一交互 trace。

### 原版 Release 复现

旧版固定在 Studio `2f1a33fc75436b6ef737dcd5b418c92dc362d794` 的干净 worktree。Linux x86-64 用 Rust 1.95.0，在该版本的 `ecos/chip-viewer` 运行以下命令。它使用该提交纳入版本控制的 Cargo.lock。用 `ldd` 确认旧版不依赖当前的 `eccdb_core`。

```bash
CARGO_TARGET_DIR="$(mktemp -d)" cargo +1.95.0 \
  --config 'source.crates-io.replace-with="rsproxy"' \
  --config 'source.rsproxy.registry="sparse+https://rsproxy.cn/index/"' \
  build --offline --locked --release -p chip-viewer-native
```

用同一个 routed test10 快照作起点。旧版使用带投影的 `none.edb`，新版使用同源三域 `design.edb`。启动参数均为 `--eccdb`。两版用同一 X11 画面和鼠标事件作为计时口径，旧版不支持新版的逐帧 trace。应用版本、渲染设备及原始输入记录沿用既有采样，最终对照在迁移完成后重新运行。

### 同源存取阶段基准

- 用 `LefCombinedImporter` 和 `DefDesignImporter` 构造一份 `ChipSession`。旧 `BinaryV3Archive` 读取作为 legacy baseline；ECCDB 三域 exporter 写出 authority input。生成的文件可留给旧 Viewer 和 CXX backend 做下一阶段的读取对照。
- 用独立进程恢复每种格式，记录 restore、文件字节数及数据库范围、DBU、图层、实例、Net、Wire、紧凑布线记录的计数。恢复签名跨格式一致后再报告数据。写入计时包括用户态编码和返回前的写出，进程 RSS 包含其持有的设计和编码缓冲。
- 原始输入先用于验证基准和生成两条 Viewer 路径的同源产物，完整 routed 输入用于大规模对照。分别记录文件页缓存状态和构建方式。C++ 权威状态恢复与旧 Rust mmap 查询是不同阶段，后续用产品首帧基准补齐。

以现有三域文件作为新版权威输入基线。产品附属数据与可重建缓存由 backend 管理。C++ 归档恢复与实际窗口可交互首帧分开计时。

### 工作负载

1. **Cold startup**：新进程首次打开，测 open 到第一张正确设计帧、初次 index/LOD 构建时间。
2. **Warm startup**：重复打开已有 OS page cache 和 backend sidecar cache，分别测首次打开与 cache hit。
3. **固定 viewport trace**：全芯片 overview、多层稀疏视口、Via/密集绕线区、连续 pan/zoom 跨多个 LOD，保存每一帧 viewport、layer mask、category mask。
4. **交互 trace**：固定坐标点选/框选、对象详情、Net/Instance/Pin/All/Bus/Group 搜索、Locate 和连接高亮。核对结果数量、逻辑对象和范围，并验证同一会话内句柄的一致性。
5. **编辑 trace**：同一宏移动/方向变更/保存/丢弃及编辑后查询，分开记 mutation、cache invalidation、刷新到正确帧的耗时。
6. **Replay trace**：固定 catalog 步骤和播放区间，测 frame restore、预取、逐步/连续播放和 overlay 更新。
7. **持久化**：binary save、close/reopen、schema/version 校验和数据库结果一致性。

### 指标、执行和报告

- 每个 trace 做至少 5 次独立运行；冷测每轮新进程并按统一方法处理 page cache，热测显式复用 cache。报告 median、p95 和 run-to-run 范围，不只报最好一次。
- 时间指标包含 wall time、CPU time 和阶段计时：parse/open、index/LOD build、viewport query、projection/DTO marshal、Rust render submit、hit-test、edit/cache update、replay restore。
- 内存记录峰值 RSS、启动后稳定 RSS、cache bytes、backend index bytes、返回 primitive/vertex 数、CXX batch bytes。用户以速度优先，RSS 用于解释速度变化。
- 新旧版本使用同一机器、图形 backend、分辨率、driver、design、相机 trace、层可见性和并行度。headless trace 作为可复现主基准，真实窗口渲染做补充。
- 冷热分别记录进程、OS page cache 和 Viewer cache 的状态。无法验证 OS cache 已冷时把该项记为新进程测量。每次交互从实际输入事件计时到首个符合断言的画面。小 fixture 与 test10 分开统计。对 Xvfb、无 header GUI、CLI probe 和 Electron 产品入口分别标记覆盖范围。
- 每项 perf run 同时校验语义签名，包括 geometry/revision、绘制对象和几何、命中对象、LOD level/tile summary、Replay frame ID、保存后 reopen 数据。旧快照记录 ID 与 CXX 投影句柄分别记录，跨入口按 owner/路径、图层和几何对应对象。同一会话验证句柄在搜索、命中、详情和高亮之间的一致性。语义通过后才将该项纳入性能结论。
- 按工作负载列出旧版、新版、绝对差、倍数、RSS 和正确性。原始数据、命令和环境信息随运行日志归档。
- 成功标准是新路径功能等价且关键交互的 median/p95 有明确改善；若启动、查询或编辑某项退化，定位到上述阶段计时后再决定调整 backend/cache，不用总耗时掩盖单项问题。

## 9. 主要参考实现

| 区域 | 参考路径（相对于对应仓库根） | 本计划用途 |
|---|---|---|
| 当前 ECCDB 原生入口/版本行为 | `src/database/eccdb/doc/Native_API.md`、`io/binary/v3/BinaryV3Schema.h`、`database/Database.*` | 核心实体、binary 读写与版本基线 |
| ECCDB 当前 Viewer geometry service | `src/database/eccdb/viewer/README.md`、`service/geometry/GeometryQueryService.h`、`GeometryPayloadService.h`、`GeometryEditService.h` | 盘点已有可复用服务及需迁移的 viewer-specific 派生能力 |
| ChipViewer 当前 Rust DB/view 查询 | `ecos/chip-viewer/crates/chip-view-db/src/backend/eccdb.rs`、`backend/mod.rs`、`lib.rs` | 旧路径、shape table、索引和 reader 替换目标 |
| ChipViewer UI/Replay | `ecos/chip-viewer/apps/chip-viewer-native/src/main.rs`、`app/viewer/`、`replay/`、`app/render/` | 当前产品功能与 Rust 展示职责 |
| Studio 编辑与启动集成 | `ecos/gui/apps/desktop-electron/electron/services/chipViewerService.ts` | workspace 会话、当前 JSON edit bridge、sidecar 来源 |
| 已有 CXX 先例 | `ecc-gui-demo/rust/eccdb-gui-rs/build.rs`、`src/bridge.rs`、`cpp/eccdb_rust_bridge.h` | Cargo/CXX 与 ECCDB native session 接入方式 |

## 10. 尚未实施的事项

- 普通 ChipViewer 已以单一 CXX ECCDB session 启动和绘制。Release test10 的 Xvfb pan 回放及视觉审查通过。需继续完成剩余报告消费者、编辑操作和 Replay 帧会话，使用已建成的旧版 Release 作正式配对。
- 全功能覆盖矩阵中标为“部分”或“未迁移”的行为尚未完成，尤其框选/详情/搜索、完整类别过滤、3D/overlay、edit/replay。
- 现有三域文件已用于 backend authority open/viewport。ECCDB native container 保持 v2。当前三域 schema 为 12/6/19。产品 companion 仅关联现有 domain、报告附件及 backend cache。剩余保存/reload lifecycle、cache schema、错误路径和 packaging 验证继续推进。
- test10 全 bounds primitive/category parity 的既有结果保留。旧新版 test10 远景启动和拖动已有五轮交错样本，首屏退化和远景颜色差异仍待修复。缓存冷热启动、其余操作及正式验收待完成。
- ECCDB `replay/` capture 对 ChipViewer Offline Replay 的直接消费者关系仍需调用点审计；两者先按不同子系统设计。

## 11. 文档交付与验收基线

- `ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md` 维护现有功能、ECCDB/backend/Rust/Electron/provider 职责、覆盖状态、任务顺序、headless 矩阵和旧新性能协议。
- `ChipViewer_CXX_Backend_Architecture.zh-CN.md` 维护 session 所有权、查询/编辑/Replay 数据流、缓存失效、binary 持久化边界和正常产品入口迁移状态。
- `ChipViewer_CXX_Backend_UML.zh-CN.md` 维护功能用例、组件边界、运行时 sequence 和编辑/Replay/cache 时序。
- `ChipViewer_CXX_Backend_Use_Cases.zh-CN.md` 为每个用户操作定义主流程、失败语义、当前覆盖和可复现验收步骤。
- 每日工作记录、测试结果、运行日志和截图按日期保存在仓库外的工作区，不提交到 Git。
- Rust GUI 的 headless/no-header/no-display 验收仍须运行实际 Viewer 程序并回放真实鼠标/键盘事件，保存 trace 和截图，再人工检查关键帧。Backend unit/integration test、CLI probe 或静态截图不能替代 GUI 交互验收。
- 新旧性能比较使用固定的产品二进制入口和同一用户 trace。先保证同设计几何/类别/选择/replay/save 结果等价，再记录至少五轮 release run 的 cold/warm startup、查询/选择/LOD、编辑、Replay、CPU/wall、RSS 和 P50/P95。binary 转换、backend cache build 与稳定查询耗时分开测量。
- 验收时按本文功能矩阵逐行记录旧路径、新路径、调用入口、自动化用例、headless trace/截图、性能结果和剩余缺口。所有用户可见功能进入正常产品入口且矩阵无未迁移项后，才可标记迁移完成。
