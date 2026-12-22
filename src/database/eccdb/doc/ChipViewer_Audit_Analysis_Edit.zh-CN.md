# 原版 ChipViewer 分析、搜索、时钟与编辑功能审计

## 2026-12-12 本批复验

ICS55 GCD 的 DRC 晚发布、损坏及移除，FAST/SLOW 时序、EM/IR 地图，ILVS 的 Pin 与连接网，四种布线平移、固定线拒绝以及宏撤销、重做、保存重开均有真实窗口记录。iEMIR 复用测试负载的求解输出。新旧小设计点击、输入高亮与定位分开计时。

**维护约定。** 接手本域任务先读对应功能行并核对当前代码。每次实现、修复或验收后更新受影响行的现状、证据和缺口，同时同步[主计划](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md)与当日 daily。原版行为按注明的提交复核，出现误读时补上源码依据。

审计日期：2026-12-07。原版边界：`ecos-studio` 提交 `2f1a33fc75436b6ef737dcd5b418c92dc362d794`，目录 `ecos/chip-viewer`。当前迁移状态另外核对同一工作树的 `chip-view-backend/src/bridge.rs`、native canvas 和普通窗口调用方。文件清单与[全源码索引](ChipViewer_Source_Inventory.zh-CN.md)的“分析与编辑”27 个文件对应；跨域调用方另列，避免把面板功能误算成独立解析器。

本文是源码审计和实施检查表，不代表这些功能已经迁移或验收。状态中“原版存在”仅说明参考行为，“部分”仅用于已接线的原生调用。普通原生入口已接 DRC/Clock pack、STA 和 RCX 几何、宏放置事务及保存。各行记录外部报告解析、分析计算及真实交互的剩余范围。

## 1. 职责结论

ECCDB 保存原始设计对象、实例位置/朝向/状态、Master/Pin 几何、连接、原始布线、Via 定义、单位和必要核心索引，提供原生读写及变更通知。它不需要把 DRC/STA/IR 文件解析、报告空间树、地图峰值、时钟分析图、宏工具计划、暂存槽和投影 LOD 放入核心归档。

C++ backend 持有设计 session，并维护外部报告数据集、来源/阶段/corner、名称消歧、与设计对象的关联、分析空间查询、STA 支路图、地图聚合、编辑计划和暂存事务。解析既有 JSON/CSV/`.gdisplay` 可逐 provider 替换，但实际产品调用不得退回到 Rust 全量 shape 表。

Rust 保留页签、表格、图例、快捷键、鼠标与相机、工具偏好、着色选项、屏幕排版、字体和 GPU/software 绘制。时钟树图的画布布局与 STA timeline 的屏幕布局是 UI 算法；它们消费 backend 拓扑/统计或阶段数值 DTO，不拥有另一份设计查询数据库。Studio/Electron 保留工作区锁、工程 revision、进程管理、产物发布和下游失效。

## 2. 27 个原版文件逐项归属

表中路径均相对于 `ecos/chip-viewer/apps/chip-viewer-native/src/`。行数和基线范围见源码索引；同一文件中的测试与生产代码不能混算迁移完成度。

| 原版文件 | 当前责任与关键入口 | C++ backend 接管 | Rust 保留 |
|---|---|---|---|
| `app/analysis/analysis_loader.rs` | `AnalysisPaths::start_for_scene`、阶段归属、报告/地图后台加载、重载后附着 | CXX session 输入发现、报告加载与版本校验、设计关联、数据集生命周期 | 加载指示、poll 唤醒、默认页签且尊重用户主动选择 |
| `app/analysis/analysis_overlays.rs` | DRC/antenna JSON/CSV 解析、计数合并、finding 表与 R-tree | 原始记录、类型/层统计、空间索引及过滤查询 | 可见类别选项和展示状态 |
| `app/analysis/clock_tree.rs` | 时钟节点到实例/Pin/Net 的高亮、父子角色、layout 联动 | 节点关联、父子 Net/Pin 查询、世界坐标标记和聚焦范围 | 树窗口、点击意图、相机聚焦动画和颜色角色映射 |
| `app/analysis/lvs.rs` | JSON/display 解析、异常过滤、故障组聚合与侧栏 | connectivity/entity 记录、按 `(type, net)` 聚合、组 bbox 与覆盖几何 | 卡片、Show/Hide All、Focus 按钮、截断摘要与 tooltip |
| `app/analysis/search_worker.rs` | 180 ms 防抖、单 worker/latest request、regex 搜索、1000 项上限 | 批量候选/关联查询、结果限额及取消检查 | 输入防抖、Rust regex 语义、调度与错误提示；需要批量接口避免逐名称往返 |
| `app/analysis/timing.rs` | timing panel、选择/过滤、Pin/Net 关联、普通视图路线、timeline 与 overlay | path/stage 详情、端点解析、真实支路、缺失/截断诊断、聚焦范围 | corner/filter/overlay 选择、列表、timeline 坐标轴、tooltips、屏幕绘制 |
| `clock_tree/embedded.rs` | 从 snapshot 构建嵌入 Replay 的树面板 | session 产出与普通窗口同契约的 clock view | 嵌入式面板、clock picker 与已有 presentation |
| `clock_tree/graph.rs` | 树图镜头、节点/边绘制、点击、延迟颜色/坐标轴、缩放视觉规则 | 提供节点/边与原始延迟/角色 | 图布局坐标到像素、命中树图行、叶子 dot/triangle、最小尺寸、字体、动画 |
| `clock_tree/layout.rs` | 展开/折叠、search 保留祖先、unit/real delay 树布局、显示行索引 | 拓扑搜索结果、祖先闭包与语义统计可由 C++ 提供 | 根据窗口、折叠状态和展示模式安排树图行；不把树图布局写进 ECCDB |
| `clock_tree/mod.rs` | 异步 clock 数据、clock/node 选择、名称匹配和 layout 反向联动 | clock catalog、拓扑/issue 索引、名字/实例/Net 关联与去重 | 展开状态、图搜索框、多个关联候选的 picker、镜头和当前选择 |
| `clock_tree/panel.rs` | clock 元信息、统计、diagnostics、布局定位控制 | 数据、unknown 状态、稳定节点身份、布局关联 | 文案、Open/Close/Retry 控件、详情与候选列表 |
| `geometry_maps.rs` | display assets catalog、key/单位校验、grid/IR 读取、EM/RCX records 展开 | 数据集 catalog、数值/空间表、RCX Net 投影与 aliases | Map 菜单结构与选中项 |
| `geometry_maps_tests.rs` | binary IR、稀疏/重复 cell、dataset key、真实 IR/RCX 对照 | fixture 与真值用于 provider 测试 | 旧 reader 对照仍保留；ignored 真实数据测试不能当成已执行 |
| `instance_visibility.rs` | Macro/StdCell/Filler 分类、可见状态、三态树控件 | 分类规则、逐类计数及查询过滤 | visible flags、三态 checkbox 和 tooltip |
| `ir_drop.rs` | solver sample 校验、V→mV、约 32×32 分层/全层最大值、IR 绘制 | solver 数据、单位、网格聚合、全层公共 scale、峰值/取值查询 | 分批 reveal、颜色、peak 标注避让和屏幕绘制 |
| `ir_drop_tests.rs` | 数值/稀疏/边界/零/单点、单位与 fingerprint、seekable reveal | 数据与来源约束回归 | projection/reveal/colormap 回归 |
| `ir_drop_ui_validation.rs` | opt-in 真实 solver Map 窗口与截图 | 供 native-only 测试 attach 输入与查询 | 真实窗口驱动和截图；此文件是测试工具 |
| `macros/macro_interaction.rs` | replace/add/toggle、marquee、group drag、snap/clamp preview | 世界坐标命中、吸附/约束、预览结果与选择实体关联 | 修饰键、pointer 状态、框线、临时 hover/拖拽意图 |
| `macros/macro_ops.rs` | 全套宏工具纯计划、碰撞检查、逐宏命令队列 | 计划、几何验证、批量事务、进度/失败/撤销数据 | 操作名及进度展示；不再每个宏等待整个 snapshot reload |
| `macros/macro_orient.rs` | 八朝向代数、旋转/镜像、bbox 尺寸和 master symmetry | 预览与提交共用 ECCDB 朝向及 Master 规则 | DTO 枚举标签、工具图标；不复制世界几何变换 |
| `macros/macro_staging.rs` | schema 1 manifest、未放置宏槽/StdCell blob、状态、选择顺序、reconcile | 编辑草稿、staging 投影和命中、权威位置/朝向、碰撞、保存阻挡条件 | 有序选择意图及 blob 样式/提示；blob 是纯视觉对象，永不保存为实例 |
| `macros/macro_toolbar.rs` | 六工具页、参数、快捷键、偏好 JSON、状态/错误反馈 | 提供能力/禁用原因、计划与校验结果 | toolbar、Alt+1…6/Ctrl+Arrow、µm 输入转换、用户偏好保存/重置、文字和图标 |
| `map_data.rs` | catalog、CSV/layout、heatmap、peak/cell 查询、colormaps | 来源读取、catalog、bounds/value、holes、range、pitch、峰值和世界坐标 hit | colormap、threshold/invert 控件及颜色采样可继续在 Rust |
| `map_source.rs` | Geometry/GeometryRecords/Csv/Ir 统一身份和 load 分派 | provider/data handle、来源 key 与按需加载 | 当前/前一个地图选择及快捷切换 |
| `power_map.rs` | 实例功耗专用 compact legend | 匹配实例数、W 数值范围和单位 | 图例大小/位置、渐变条、关闭按钮 |
| `timing.rs` | schema 1 parser、corner/path/stage、排序去重、限制与错误 | 原始文件解析、catalog/详情、排序/摘要、可分页过滤 | setup/hold 标签、显示格式 |
| `timing_route.rs` | Replay Pin resolver、每 Net 图、Via identity、source–sink BFS、路线缓存 | 统一解析与图/路线缓存，复用当前历史 session | 线条颜色、线宽和相机；不再自行打开另一份 DB |

## 3. 输入必须沿生产者和发布者追踪

分析产物由工具计算。迁移只是读取、关联和显示，不表示 C++ viewer backend 重新执行 DRC、STA、LVS 或 IR solver。

| 输入 | 已有生产/发布链 | 原版消费与必须保留的含义 |
|---|---|---|
| DRC | ECC 流程 `tools/ecc/drc_artifacts.py`；`tools/geometry_display.py` 发布 `.gdisplay`；Studio `--drc-data/--drc-statis` | 普通 JSON `drc.distribution`、`.gdisplay` records、`analysis/drc_statis.csv`，旧 DB 还可提供 embedded violations。CSV 总数可能大于可定位 records，须同时保留 reported 和 located counts |
| 天线 | `tools/ecc/antenna.py` 运行 iMJ；feature 的 `antenna_check.step.json`/`antennaCheck.step.json`，或 display assets | 类型/层/bbox/Net/实例列表，保留无规则、分析覆盖不足与真正零违规的差异；不能把执行成功显示成 verified |
| LVS | iLVS `LVSReporter` → `tools/ecc/lvs_artifacts.py` → `feature/lvs.step.json` 或 `.gdisplay` | connectivity 的 open/short、entity DEF/netlist 差额、violation shapes/terminals/components；干净报告与失败/无效报告分开 |
| STA | `src/operation/iSTA/source/module/timing_reporter/TimingJsonWriter.cpp`；`tools/ecc/sta_artifacts.py`，feature 的 corner 目录或 `.gdisplay` | setup/hold、slack/arrival/required/cppr、data stages、可选 launch/capture clock 路径、virtual clock 和 source/endpoint Pin |
| Density/EGR 等 maps | 各流程 `feature/*_map/*.csv` 与各目录 `layout.csv`；display grid 也可携带 cell bounds | rows/columns 不一定对应世界 x/y 方向。保留空值、转置 layout、不均匀边界环处理；不以 PNG 作为真值 |
| Power | iPW `PowerGeometry.cpp` → `tools/ecc/power_artifacts.py`，`power/power_map/layout.csv`、`*_power_w.csv`、metadata/TSV 或 `.gdisplay` | 按实例的 W，使用真实实例 bbox；不是单位面积功率。默认 total power，保留 internal/switching/leakage、覆盖/匹配数 |
| IR/EM | iEMIR `IRSpatial.cpp`、`tools/ecc/emir_artifacts.py`；`ir_drop.json` 或 `ir-*/em-*.gdisplay` | IR solver 节点位置与 V；EM 为 solver edge/segment/bbox，不是伪造的原生 wire。IR JSON 可绑定 `geometry_manifest_sha256` |
| RCX | ECCDB `replay/GeometrySpefDisplay.h` 与流程 `replay/reports/rcx.py`，display/replay records | 按 Net、corner 的真实 SPEF 数值/单位；名称可含 escape/alias。定位由同一设计 Net 投影产生 |
| Clock | 设计旁的 clock-tree extension，普通 `db.clock_tree()`；Replay clock snapshot | hierarchy、stage、analysis source、RC/liberty corner、temperature、issues 与 optional arrival/slew/skew；缺值保留 unknown |
| Macro staging | Studio `buildMacroStagingManifest` 从阶段 DEF 与 master metadata 生成 schema 1 `macro-staging.json` | 旧 snapshot 跳过 unplaced instances，故需此补充。原生 ECCDB 可直接读取 unplaced 实例，manifest 仅为过渡输入，不是新核心格式 |

Studio 当前根据 step 判定 DRC/LVS/STA/antenna 文件是否传入；`AnalysisPaths::owns_manifest_sidecar` 对无 step 的独立打开允许全部，带 step 的输入仅附着归属报告。`geometry_display.py::belongs_to_step` 还防止 Filler 的 clock helper extraction 被当作 RCX 阶段。backend 必须保留阶段/attempt 边界，不自动抓取同目录或“最后一个”报告。

AE-01／02／03 已接 Studio 及直接打开三域／v3 的旁置 DRC。首次打开时尚未生成的 `display.manifest` 也进入监视清单。单独发布、替换或移除旁置目录时只重启报告 worker，保留设计会话。缺失与损坏目录有独立提示。三个入口已在 2026-12-10 的 AppImage 经真实窗口发布、损坏、移除并目视复核。GCD 15 条 MET1 短路在同一会话出现和消失，平移后的相机和 epoch 保持。

普通地图输入优先级为：manifest display datasets（若有可用 Map 类别）→ 显式 map root → geometry 旁 IR → geometry 旁 power。默认先选 `total_power_w.csv`，其次 All layers/total power。保留此默认行为并由 UI 记录用户主动选择，加载晚到不能抢走其页签。

## 4. 逐功能覆盖、接口要求与验收

所有标为“待迁移”的行都需要正常产品入口、可观测 CXX 调用及同源旧新断言，不能用 bridge 声明或孤立 probe 代替。接口名是所需能力组，不冒充现有函数。

| ID | 原版功能与耦合 | 目标接口/数据所有者 | 当前覆盖与验收差额 |
|---|---|---|---|
| AE-01 | 后台加载、错误/空状态、重载重建、默认页签 | backend attach/catalog/status；Rust active tab | 普通窗口从 CXX 会话启动分析加载及重载。旧 ChipViewDb 的 DRC 入口已移除。普通 DRC 手动重载已实测更新、损坏与恢复。已修复新天线和 LVS 报告继承旧报告行号的问题，LVS 有修复前后 Release 视觉对照。按当前 CXX geometry epoch 拒绝迟到的原生加载结果。摆放造成实际几何变化后清除旧 DRC、天线、LVS 的定位索引和选中行，保留原报告统计，并显示来源过期提示。按最新范围保留 CXX 会话 epoch 和报告阶段判断，撤销跨独立发布的 SHA-256 校验。真实产品重跑及晚到 GUI 待验 普通层显隐的 DRC 绘制及拾取测试已迁到原生会话，覆盖报告小写层名与技术层 M1 的关联。 当前 ECCDB writer 生成的 v3 fixture 通过普通窗口的 CXX 会话验证了显式 DRC 覆盖非空／空内嵌 pack，以及重载后清空旧选中并加载另一份 pack。 |
| AE-02 | manifest/display 发现、key 唯一、单位和 stage 归属 | backend 输入描述与 dataset identity | 已接 companion 与阶段筛选。Studio AppImage 已从已提交 DRC 步骤发现无 manifest 的原生三域、外部 DRC 报告与统计 CSV。待补数据集来源版本和同名旧报告排除回放 |
| AE-03 | DRC 类型和逐层统计，CSV/记录计数合并 | backend reported/located summary | 已接普通窗口。CXX 读取 JSON/display/CSV，并把报告统计优先于推导计数；错误保留伴随来源。三域统计 JSON 与 companion display 共存时保留计数和落点。定向覆盖仅统计、损坏 display、视口索引和 v3 内嵌读取。2026-12-09 Release GUI 以真实 GCD finding 和对应统计显示 15/15、metal_short、met1 15；ECC CLI 与 Studio AppImage DRC 流程卡均已实际传入 feature JSON/统计 CSV，报告显示一致。legacy trace 零。provider 输入为临时转换产物，原始发布、换版和旧版 parity 待验 |
| AE-04 | DRC 类型 All/None、单类和可见层/viewport 过滤 | Rust filter state → backend marker batch/counts | 普通窗口使用 CXX 空间索引取得视口内的 finding 下标，Rust 对展示批次应用类别及图层条件。Release GUI XTest 验证 All 15/15、None 0/15、All 恢复。隐藏 MET1 使稳定帧 primitive 从 9,741 降到 9,597，恢复后回到 9,741；报告统计仍为 15/15。层级组合与 report reload 待验 |
| AE-05 | DRC 点选、5 px 扩展、重叠选最大 finding ID、详情框/Locate | backend world tolerance hit/detail/bbox；Rust popup/focus | 普通选取使用 CXX 空间候选，保持 Rust 屏幕容差、最大 ID 判定和弹窗。Release GUI 双击真实 GCD finding 后详情显示 metal_short/MET1 bounds `(13032,29920)-(14377,29932)` 与 nets `obs,VDD`，画布标记以选中色呈现。截图来自原始布局对应的原生三域，legacy DB trace 零。缩放后命中及旧版 parity 待验 |
| AE-06 | Antenna JSON/display/CSV、type/layer、bbox、Net/实例 | backend antenna provider/query/detail | 部分。普通窗口已接 CXX 读取、计数和视口索引，含仅统计来源与单值/列表。GCD 三域 Release 回放验证双击天线标记打开详情，替换报告并重载后关闭详情、绘制新标记。修复前后截图都关闭详情，旧下标问题由定向测试捕获。覆盖状态、原始发布报告和跨视图操作待验 |
| AE-07 | LVS run state、异常项、按 `(type, net)` 合并 | backend groups/summary/detail/overlay | 普通窗口通过 `load_lvs` 读取 JSON／display、过滤零差额、合并同键记录、去重 component，区分报告 shape 总数与有效矩形。CXX 返回组范围与全报告范围。坏文件沿用报告错误状态 |
| AE-08 | LVS Show All/单组 Focus、最多 8 个 component 和 3 个 terminal 例子 | backend 有界数据与聚焦范围；Rust cards/toggle | 普通窗口 Show All 和单组绘制调用 CXX 视口索引。CXX 提供范围及有界例子。空范围禁用 Focus。重载时清除旧 Focus 组下标。GCD 布线上的双版本 fixture 经 Release 鼠标回放，替换报告后新组保持未选中，相机维持原视口。原始发布报告的换版、错误提示和旧版视觉仍待验 |
| AE-09 | STA 多 corner/catalog、setup/hold/violations-only、最小 slack 默认 | backend timing catalog/page/detail | 普通窗口通过 CXX 读取路径与 corner 汇总，按 slack/corner/type/id 排序并跨文件去重。UI 继续负责 corner、setup/hold 与 violations-only 的选择。Rust STA 卡片列表对当前 corner/过滤结果每页显示 50 条，切换过滤时定位到当前有效选择所在页；CXX 仍一次读取报告并提供排序结果。新版 Release 已载入 TinyRocket iSTA 的真实 FAST/SLOW 各 10 条 Setup 和 Hold。鼠标切角、切 Hold、打开违例筛选后，FAST 为 +0.0322 ns，SLOW 首条为 −0.2924 ns，画布显示路径。同轮 ICS55 GCD 以实际 FAST/SLOW Liberty 验证切角，Hold 分别 +0.1106／+0.3054 ns。大报告分页待验 |
| AE-10 | STA schema/version/有限数值和规模限制 | backend parser/status diagnostics | 普通窗口的 JSON 和索引式 display 均由 CXX 校验，限制 128 文件、每文件 1024 paths、每路径各段列表 4096 stages。坏文件保留诊断且不影响其他有效文件。普通加载与 Replay 复用 display 容器解码，Replay 保留原始详情与已有生命周期 |
| AE-11 | stage Pin/instance bbox 和实际 Net 关联、层级/IO Pin | backend stable entity resolution | 普通窗口和 Replay 使用 CXX 会话查询实际 Pin、Net 及 Via 范围。普通 STA 的旧端点和投影查询已移除。Rust 组装 stage anchor，按普通窗口的 Pin、实例、走线顺序选 fallback。普通数据和时钟路径已保留实际 PORT 层。TinyRocket 实际报告已回放首条和下一条路径，验证 Pin 端点与路由标记。别名、歧义及同源旧新逐端点对照待联验 |
| AE-12 | 普通 STA routed/simplified/both、source–sink 裁剪、missing/untrimmed/truncated | backend shared route query + diagnostics | 普通窗口和 Replay 使用同一个 CXX 走线图与 BFS。普通窗口以实际 PORT 层及 2 DBU 范围吸附求分支图形 ID，保留无 PORT 的范围吸附和 untrimmed fallback。用同 XY 的 M1/M2 走线定向验证只接到实际 PORT 层。Replay 按实际同层 Pin PORT 相交吸附，CXX 生成金属内正交线段。截断的 native Net 不作连通真值。端点/分支跨视图及真实数据待验 |
| AE-13 | launch/capture clock 路径、virtual clock、legacy 推断 | backend timing endpoint/clock route details | CXX 报告包含 launch/capture clock 的路径可用性、virtual 标志和源／目标 Pin。空路径与未导出路径分别映射到 Rust。legacy 推断和实际时钟交互待验 |
| AE-14 | stage 选择聚焦、timeline 最大/负 delay、tooltips | backend stage 数值与 bbox；Rust timeline | 已接普通时间轴与路径聚焦。cell stage 对应前一个 incoming net，net stage 用自身。真实 TinyRocket 路径切换后时间线、端点和描边同步，修复 path selection 重绘及 endpoint 重复文案。stage 点击、展示范围回退及旧新版逐项对照待验 |
| AE-15 | 地图 catalog、默认 total power/All layers、上一个 Map 切换 | backend dataset catalog；Rust current/previous key | 部分。普通与 Replay 的 CSV 地图目录由 CXX 枚举，保留类别排序、layout 可用性和逐类别告警。Rust 根据原始路径识别数据集并维持默认项、当前项和上一项。冻结 display 的单位校验、同键覆盖及地图分组由 CXX 执行。Xvfb 已确认工作区伴随文件覆盖同键归档地图，并保留 total/leakage 默认项和切换。Xvfb 已复现移除清单项后 Space 仍能加载磁盘旧地图，修复后保持新目录的 total 项。原生重载回归覆盖成功后清空地图切换状态及失败时保留当前会话。其余来源变化待验 |
| AE-16 | 单 Map 解码 worker、快速切换只发布当前选中结果 | backend bounded async load/query；Rust request generation | 普通窗口已用单个 Rust worker 合并待处理请求，并由独立返回通道隔离过期结果。CXX 在该 worker 解析并建索引。Xvfb 快速交替切换后显示最后选中的 total，基准取样区域逐像素恢复。慢地图竞争和 Replay 预载调度仍待验收 |
| AE-17 | CSV/grid 数值、layout、稀疏 holes、pitch/边界环 | backend values/bounds/range/pitch query | 普通地图和 Replay 共享 CXX 的 display 与 CSV/layout 解码，保留缺省数值、无定位值、layout 的重复坐标覆盖及独立统计。普通窗口已回放 total/leakage 默认选择、图例和遮罩。CXX 计算内部网格 pitch 并为普通窗口构建不可变的空间索引。定向用例覆盖转置及坐标全范围。CSV 目录枚举也已接入 CXX。冻结 display 的同键优先级已用普通窗口和 Replay 回放。正式旧新配对继续验收 |
| AE-18 | 世界坐标 cell hit、tooltip、peak/coldspot 与 Next Peak | backend cell/peaks/focus bbox | 峰值／冷点的 7×7 权重、空间抑制和最多 10 项由 CXX 计算。只读展示数据按冷热方向复用结果，N／Shift+N 沿既有顺序跳转。普通窗口的世界坐标 hit 已接 CXX R-tree。重叠时按行列找首个格，IR 仍使用半开范围。Xvfb 已核对有限值、NaN 空格和 N 键定位。Shift+N、分层 IR 及大地图仍需实测 |
| AE-19 | colormap/threshold/invert、popup、GPU/software heatmap、legend | Rust 颜色/布局；backend 提供裁剪后的数值 batch | Rust 保留；迁移数据源后测 RGB/空值 alpha/threshold 和世界矩形对齐 |
| AE-20 | Power 真实实例 bbox/匹配计数和 W 范围 | backend power entity mapping/query | 部分。普通窗口由 CXX 读取 iPW 坐标表、功耗矩阵、有限值匹配数及 W 范围。Replay 由 CXX 读冻结 bbox，旧的仅实例名报告用 CXX 历史对象索引解析。CSV 元数据和新版 iPW display 的未匹配实例数已显示在普通功耗图例，Replay 同样展示冻结报告的计数。旧 display 缺少此字段时继续显示已有数据。普通窗口只在当前 CXX 几何 epoch 与目录打开时一致的情况下发布功耗叠图。实际点击编辑验证旧图消失，定向回归验证旧报告不能重新渲染。已验证同一窗口重载同名 iPW 报告时图例数值跟随重算更新，重载移除的地图无法通过 Space 恢复。独立设计间错配报告的识别仍需另验 |
| AE-21 | IR JSON/display、V→mV、层/全层 maxima、公共 scale、holes | backend solved samples/aggregation/query | 普通地图的旧 IR JSON 由 backend 限量读取并解码，CXX 生成网络及格网结果。Replay 的显式采样点由 backend 适配至同一 CXX 聚合。display cell 数值、稀疏与公共色阶也走 CXX。Replay 各电源网复用同批冻结资产映射。旧 JSON 的超范围点和层身份已回归。此前 Xvfb 合成 VDD/VSS 已核对全层、M1 峰值及公共色阶。同源真实报告及新构建 GUI 待集中验收 |
| AE-22 | IR/EM solver 空间结果与动画 reveal | backend 原始 sample/bounds + Rust presentation | 普通 EM 地图已接 CXX `read_em_map`，由求解器 bbox/segment 生成格网矩形，保留数值、范围和输入顺序。缺失数值跳过，零宽线段扩展至 1 DBU。Replay 已通过 CXX 解码冻结 display 并解析历史对象关联，Rust 负责显露动画和绘制。GCD 实际布局的 iEMIR 测试工况已在新版普通窗口切换 VDD／VSS EM 和定位 VSS IR 峰值。同源 Replay 的 2D／3D 显示 EM，点击条目可局部取景，VDD IR 已从 All layers 切到 MET1。ICS55 的 iPW 按 Liberty 电源与回流引脚配对归集功耗。GCD 测试副本补齐三个 CTS 缓冲器的 PG 连接并对齐空闲行站点后，iEMIR 严格模式接受真实功耗输出。普通窗口已验证电源网切换和峰值定位，冻结同源报告的 Replay 夹具已验证 EM 条目定位、IR 分层与返回首帧 |
| AE-23 | RCX aliases、Net geometry、corner/value、report-only | backend RCX mapping/overlay；复用已持有 session | 普通地图 worker 复用当前 CXX session 解码 RCX display、解析 Net 名称和别名、取几何并构造格网。相同 Net 的多条记录共享几何，各记录保留独立数值，未匹配 Net 不进入格网。Replay 历史会话已有批量 Net 解析和跨 corner 几何共享。GCD 实际布局经 iRCX 生成 25°C／80°C 两份报告，普通窗口与 Replay 已点击切角，显示 fF 数值。Replay 各角 325 个 Net 均关联，2D／3D 显示覆盖。report-only、错配诊断与大网待补 |
| AE-24 | 时钟 catalog/metadata、diagnostics、parents/children/path/subtree、layout 双向选择 | backend clock view/lookup/link/details | 部分。普通窗口用现有 CXX session 提供 Clock pack，树展示沿用 Rust。旧时钟树加载和布局查询已移除。普通原生窗口的 companion 和 Replay 共用 CXX 的五张历史时钟表读取；点选的名称及连接由原生画布提供。普通窗口和 Replay 已接 CXX 父子邻接、DAG 深度、环检测和子树统计。Rust 适配现有表及名称索引，并沿返回的父节点展示路径。GCD20 CTS 归档覆盖表内容和越界引用。同源 ILVS 夹具已用 XTest 复核节点定位以及从布局 OUT 切到第二棵时钟树。使用真实 TinyRocket CTS DEF 生成同源原生拓扑，Xvfb 已复核 4,107 节点的折叠、定位和清理。带时序的 CTS Replay 及编辑后重定位继续验收 普通 v3 快照走正式异步重载后，时钟面板重新从 CXX 会话取得输入端口坐标，定向验证从 120 到 360 DBU。 |
| AE-25 | 时钟 root fit、fold/search/issues、unit/real delay、tree dot/triangle | Rust graph layout/presentation，C++ topology stats | Rust 保留；postFloorplan 禁用后续真实时序、缺叶子 arrival/skew unknown、超大 fanout 不丢节点 |
| AE-26 | layout 时钟父/子/selected overlay、markers 和 stale 清除 | backend revision-tagged highlight batch；Rust colors | 普通窗口端点按 ECCDB 精确查找，支持只有 Via 的块端口、命名实例端点及当前投影中心。关闭图及编辑后清理高亮。时钟网查询合并普通和特殊同名网，返回去重后的端口及布线图形。未布线网可按已放置端口定位，Via-only IO Pin、未放置端口排除及同名网阵列 Via 已有后端证据。真实 CTS 打开、定位及关图通过 Xvfb，编辑后重定位仍待验 |
| AE-27 | 搜索 All/Net/Instance/Pin/Bus/Group、regex、cancel、truncated | backend 批量实体/投影查询；Rust regex/debounce | Net/Instance/Pin 部分；Group 已接原生 search worker 与 Locate，定向测试通过，实际 GUI 待验收；All 已由原生 worker 和 Locate 消费，定向用例通过；真实 GUI 与旧版结果对照待验收；Bus 从原生快照层级或显式成员文件查询，已接原生 worker 与 Locate；真实窗口待验。原生 regex callback 不能逐候选跨界成为最终高速路径，需量测 |
| AE-28 | Macro/StdCell/Filler 启发式分类、三态 tree | backend 分类/计数/filter + Rust controls | 正式窗口的分类计数和视口过滤共用 CXX 分类函数。保留旧命名优先级，另用 LEF 类识别名称无法判断的 spacer、welltap 和 endcap。宏编辑资格仍按 BLOCK master。三态控件与实际大设计交互留待集中验收 |
| ME-01 | 读取未放置宏/保存位置、已放置 macro reconcile、stdcell blob | backend staging catalog/projection/constraints | 部分。CXX 投影暂存槽、保存位置及标准单元占位框。Studio 三域及 v3 入口传工作区提交坐标，CXX 在打开及重载时应用到会话中的宏。旧 DBU 暂存位置用于未摆放的宏。普通编辑打开、重载和 Sync 由 CXX 解码 Studio schema 1 清单，返回有类型的保存坐标和暂存配置。Rust 用返回值更新界面暂存状态和选择。定向用例核对有效坐标、碰撞拒绝及坏清单保留同步前草稿。Xvfb 已核对丢弃、重载、独立保存和两种工程入口保存重开。三域、v3 及直接打开已接 CXX 标准单元数量及面积统计，无聚合清单时显示占位。Xvfb 三域核对 13 个标准单元的条纹占位及点击不选中 原生夹具验证保留 sidecar 顺序、忽略不存在的宏、从 ECCDB 恢复真实尺寸与摆放状态，以及未知 schema 时报告错误并保留设计里的暂存宏。2026-12-12 GPU 与 egui-only 均通过暂存槽 Esc、越界拒绝、落位和重开拾取 |
| ME-02 | 单选/Shift/Control toggle、marquee replace/add/toggle、first selected | Rust 意图/顺序 → backend ordered stable IDs/hits | 已接普通窗口。CXX 查询当前设计和暂存槽，返回命中和会话内 ID。Rust 解释修饰键并维护已有选择顺序。定向用例确认加选两次仍保留最先点选的宏，Toggle 可移除，Replace 按确定顺序重建。2026-12-12 两种渲染模式实测 Shift 加选、Ctrl 移除和恢复、快速切换目标及框选替换后整组移动。修饰键框选组合尚未在本批复跑 |
| ME-03 | 单/组拖动、snap、core clamp、取消与预览冲突 | backend preview/validate/batch + Rust pointer/preview draw | 部分。宏画布组拖动经 CXX 计算整体吸附、Core 夹紧、暂存与已摆放判定、溢出和预览矩形，Rust 管指针与显示。溢出保留上一预览且禁止提交。已目视核对 Xvfb 双宏拖动到 Core 右边、释放提交和保存。原生预览与提交共用 CXX 批量尺寸、Core 和碰撞校验，手势绑定起始会话及 revision。拖动预览和工具栏提交通过同一 CXX 校验静止槽位、同批次候选和实质重叠。CXX 会话持有暂存槽与朝向。Rust 通过返回批次更新画布和选中状态。2026-12-12 修复起拖丢位移，复验单宏、碰撞、Esc、多选夹紧、撤销重做和保存重开。自定义网格吸附未在本批回放。 |
| ME-04 | Shift 四方向、逐个/成组；贴 Core/Die 边和 CenterOnDie | backend macro plan | 部分。正式宏工具经 CXX 计算 Shift、Core/Die 贴边及居中，保留逐个贴边、组包围盒、无目标诊断和网格吸附。CXX 会话在提交时校验实际 core。已回放 Ctrl+Right、Core 右边与 DIE 居中。逐个贴边与工程模式待集中验收 |
| ME-05 | 边界间距、中心对称间距、X/Y 等分和固定 gap | backend macro plan | 部分。带间距的 Core/Die 四边定位、中心对称间距、X/Y 等分和固定间距均接 CXX。定向用例覆盖不同尺寸和原版排序，集中 GUI 验收待做 |
| ME-06 | X/Y min/center/max、first/selection reference、四角 XY inset | backend macro plan | 部分。六种轴向对齐与四角间距经 CXX 规划，保留选择顺序、整数中心舍入、暂存宏提示与 core 检查。已回放 Shift 加选后的左对齐，保留首项与共同 X。工程模式、其余轴与四角的真实操作待集中验收 |
| ME-07 | CW/CCW/180、水平/垂直 mirror、keep_relative | backend transform plan，ECCDB 权威朝向 | 已接 CXX 方向变换并通过全部 DEF 朝向与 symmetry 组合校验。保留单宏中心及组相对中心；Pin/OBS/Halo 随提交的一致性待集中验收 |
| ME-08 | 两宏 Swap、四方向 Pack、Refine 消重叠、row-major Array | backend macro plan/validate | 已接 CXX Swap、Pack、Refine 和 Array。保留选择与稳定排序、数组余项诊断及 Refine 候选顺序。Swap 修复旋转后尺寸与提交朝向不配对的问题。Xvfb 已核对旋转后 Swap、Pack left 和 Array。工程模式待集中验收 |
| ME-09 | Placed/Fixed/Unplaced、preserve、mixed status、status-only | backend transaction + ECCDB 原始状态 | 已接原生状态提交；须验收仅状态操作不吸附/移动位置，unplaced→placed 与保存 blocker 相符 |
| ME-10 | 整组预校验、静止对象碰撞、touching edges、命令队列与失败 | backend 原子 apply/progress | 已接 CXX 全组校验与 ECCDB placeBatch；定向覆盖边界相接成功、实质重叠拒绝、预览与提交一致、拒绝后不改变 revision 或撤销栈，以及移动后的命中更新。普通窗口另外覆盖静止暂存槽冲突、组内暂存冲突和边缘相接，错误批次未改变原始槽位。工程模式待集中验收 |
| ME-11 | accepted/adjusted/rejected/conflict、expected source version、staging revision | backend base revision/command id/result；Studio workspace revision | 部分接入；原生编辑校验 DB revision，Studio 保存确认使用提交时 revision；实际 CLI 重试同一命令 ID 时保持 revision。带旧 revision 的正式 GUI 保存被拒，审阅草稿、丢弃并重开后显示其他发布者的坐标。原生编辑窗口已接 Sync，明确确认丢弃草稿并在后台打开发布设计。加载失败或取消待装入的后台结果时保留原会话、草稿和已采用编号。Studio 宿主保留对应候选版本，成功保存后淘汰已被提交覆盖的候选。后一次候选发出但未装入时，旧编号仍能按原版本提交；宿主定向回归通过。实际 Electron 服务同时启动两个编辑窗口，旧版保存拒绝后工程快照和 Tcl 不变，窗口保留草稿。确认 Sync 后看到另一窗口的发布位置，再编辑、保存及重开成功 |
| ME-12 | 工具偏好 JSON、µm 参数、Alt+1…6、Ctrl+Arrow、reset | Rust | 保留 UI；操作禁用原因由 backend 能力返回，不将面板偏好写进 DB |
| ME-13 | 保存/丢弃/关闭、等待进度和失败恢复 | backend native archive/staging；Studio 工程发布；Rust dialogs | 已接原生丢弃、独立 v3 保存与 Studio 宏保存握手。CXX 定向测试实际写出并重开，Studio 服务测试核对三域编辑的 revision、DBU 和位置；已复验真实 Electron 主进程启动的三域编辑窗口，经 ECC CLI 发布、正常关闭并重新打开。宏参数与 Tcl 一致，下游失效，原先已摆放的宏显示最新位置。v3 工程发布及 Pre Floorplan 工程输入保存也经实际 GUI 和 CLI 复验。已回放关闭 pending、宿主进程失去响应、停止等待并无保存关闭 关闭等待停止、宿主不可用时结束窗口与恢复 dirty 的定向用例已在原生会话执行。新版 Release 四宏三域已键盘撤销和重做，点击另存再重开验证位置。 |
| ME-14 | 计划中要求 undo/redo | backend journal/apply/restore | 原版未发现生产 undo/redo 接线。新版原生会话已有事务栈和快捷键，定向验证纯暂存的移动和旋转、进 Core 后回退至上一次暂存位置、重做以及丢弃回到初始槽。暂存变化推进会话 revision，过期预览被拒绝。真实 GUI 快捷键回放待验。 |

ME-11／13 的 Studio 正式编辑和 Sync 都先解析并验证阶段 ECCDB。只发布旧投影时，服务在打开编辑 workspace 前提示重新生成。以 companion 为唯一阶段元数据、旁置三域设计的宏编辑及工程发布已通过服务回归。Studio 已移除旧布局 RPC 和对照开关。仅投影错误提示的实际窗口用例待验收。

## 5. 隐含调用链和已确认差额

### 5.1 分析加载并未与设计数据库解耦

`AnalysisPaths::start_for(&Arc<ChipViewDb>)` 读取 `source_path`、`display_paths`、`drc_source`，由此决定 manifest、embedded DRC、fallback IR/power 目录；`reload_snapshot_analysis` 重建 clock panel、清选中 finding/heatmap，重新启动 timing。`TimingPanelState::load` 又根据 `db.source_path()` 查找 `.gdisplay`。新入口若只提供三域 ECCDB，必须显式传入设计与报告来源，不依靠旧 DB 存在才能附着。

普通窗口的 DRC/天线在分析 worker 中生成不可变的 CXX finding 空间索引。Rust 持有同期 DTO，用于面板、可见类型和颜色筛选，以及保持既有 5 px 点选语义。LVS worker 通过 CXX 读取两种报告格式并建立按组的视口索引。普通 STA 通过 CXX 校验、排序和汇总两类报告来源。Replay 正常入口由 CXX 解码冻结 display；记录身份、关联与剩余工作沿 CV-04 各行跟踪。

### 5.2 STA 的两套连接判据并不相同

普通 `timing_route_shapes_connect` 只要求 bbox 相交且“任一对象是 Via 或同层”；因此 Via 与不属于它的层重叠也可能被连上。Replay `timing_route::Shape::connects` 要求同层或相同真实 Via identity，且用 source/sink Pin 的实际 layer rect 作 anchor。目标应以 ECCDB Via 定义和真实连接层/来源建立统一支路图，而不是以旧算法偶然一致作为正确性判断。

普通 STA 找不到裁剪路线时退回整个候选 Net，并累加 `untrimmed_net_count`；找不到 Pin bbox 可能退回实例 bbox 或第一条走线。迁移需要把 exact、fallback、missing、truncated 反馈出来，不能把 fallback 高亮说成真实 source–sink 路线。Replay `Resolver` 从原生 CXX 会话或兼容的 CXX 冻结会话获取真实设计关系，每 Net 图和路线缓存；新实现应绑定既有 backend 历史 session。

### 5.3 RCX、IR 身份存在额外旧入口

`geometry_maps::load_records(path, snapshot)` 在 RCX 分支执行 `ChipViewDb::open(snapshot)`，再按 SPEF alias 找全量 Net/Via shapes；这是隐藏的第二次设计打开。替换为同一 session 上的 Net 查找和投影查询，并计数断言 DB open 次数。

旧 IR JSON 可能保留 `geometry_manifest_sha256`，新版读取忽略该字段。普通报告按步骤、声明路径、单位和 CXX 几何 epoch 处理，Replay 按 attempt 和登记资产处理。签核打包登记路径和字节数，LEC 原始报告仍可浏览。

AE-21 的旧 IR JSON 迁移沿用已有格式。backend 负责受限文件读取、解码网络及采样点、计算层与全网的 mV 格网。CXX 负责报告 schema 与数据校验及聚合，Viewer 只消费结果并负责选择和绘制。

### 5.4 宏编辑并非仅有一个 move API

新版 Rust 从 CXX 获取预览和批量提交结果。逐图形文件队列已从 Viewer 移除。工程保存继续提交完整宏清单并处理工程 revision 冲突。

原版 `run_macro_op` → `plan_macro_op_with_snap` → 全组 validation → `MacroOpQueue` → `pump_macro_queue`，随后每个宏写 `command-*.json`；`poll_edit_result`/snapshot reload 再 reconcile 和推进下一项。完整覆盖应包含上述全部工具、暂存宏、顺序和状态，不止“移动实例”。

旧 staging 需要 `orient_by_name/status_by_name`，因为 snapshot 不足以表达这些权威属性；新 backend 应读取 ECCDB 真实属性。未提交草稿位置、选择/预览以及世界坐标 staging 槽由 backend 持有。拖动预览不得悄悄修改已提交设计。提交后 Instance bbox、Pin/OBS、Halo、hit、LOD、连接飞线、分类计数、analysis 关联和选择详情必须发布同一 revision。

CXX 会话持有编辑状态。Studio 不再维护逐图形的摆放副本。Save 通过 CLI 按工程版本提交宏参数和 Tcl，Sync 重新解析 ECCDB 来源并提供相应版本。只有保存成功后才能通知工程窗口采用新版本。

## 6. Backend 合同和数据生命周期

以下是接口评审需要填写的字段，尚不是已经实现的 CXX ABI：

| 能力 | 请求与结果的必要信息 |
|---|---|
| `analysis attach/status/catalog` | 输入路径/类型、来源 step/attempt、design identity/DBU、报告 fingerprint/corner、request generation；返回 dataset handle、summary、warning/error，缺失与合法空报告不同 |
| `analysis marker query/hit/detail` | dataset handle、session/design/report revision、viewport、layer/type mask、容差与上限；返回有界 markers、稳定 finding ID、reported/located/visible count、truncation、bbox/对象关联 |
| `timing catalog/path/route` | corner、setup/hold、violations filter、分页/路径与 stage ID、route 模式；返回 stages/clock paths、实体解析、分支 batch、focus bbox、missing/ambiguous/untrimmed/truncated |
| `map catalog/query/sample/peaks` | dataset、layer、viewport、threshold/invert（若由 backend 过滤）、sample point；返回物理 cell bounds、原始值/单位、holes、公共 range、peak ID 和 focus bbox。不得要求 Rust 全量 cell/shape 重建空间索引 |
| `clock catalog/graph/lookup/link` | clock/node 身份和查询条件；返回 topology/stats/issues、optional timing、layout candidates、父子角色和世界标记。presentation tree rows/字体/镜头不必跨 CXX |
| `macro plan/preview/apply` | 有序实体 IDs、操作参数、base DB/staging revision、snap/边界和 command id；返回变化计划、skipped/rejected reason、预览 batch、影响范围、新 revision 和 dirty/progress |
| `save/discard/undo/redo` | 明确 standalone 或 Studio session、expected revision、幂等 command id；返回提交/发布状态。DB 归档保存与 workspace 发布各自确认完成 |

数据集 handle 必须与 session generation/report fingerprint 绑定，finding 索引不能裸露成跨重载永久 ID。解析异步结果携带 generation，取消/重载/切帧后丢弃旧结果。仅报告阶段允许没有物理 DB，可显示有效表格/源坐标；对象关联不可用时返回 unavailable，不借用其它阶段设计。

设计编辑通常会使已有 DRC/STA/IR 分析过时。backend 可以重新计算“定位投影”和关联缓存，但不能把旧 solver 数值或违规报告标成重新分析过的当前结果。保留 report 的 source design revision，并返回 stale/linked/unavailable 状态；必要时关闭错误关联高亮，Rust 展示此状态。报告本身不可变，新工具结果以新 dataset identity attach。

## 7. 逐步验证与性能规程

本次仅执行源码和文档核对，没有新跑 Cargo、GUI 或 test10；不新增运行通过或性能数值。下面所有未执行项保持待验收，真实数据 ignored 测试需要显式环境和 `--ignored`。

| 验证项 | 原版测试/输入入口 | 新后端需要证明 |
|---|---|---|
| 报告发现与加载 | `analysis_loader` 的 `manifest_sidecars_are_scoped_to_their_steps_and_available_to_standalone`、fallback maps、background channel | native-only 输入、错误/空/取消与相同默认行为；报告不能跨阶段串用。2026-12-10 该组 5 项测试已用 CXX native fixture 通过 |
| DRC/antenna/LVS | `analysis_overlays` parser 与 `lvs` 的 fault aggregation/clean report/bounded summary 测试，`app/tests/general.rs` 的 selection/filter 测试 | 字段/顺序/数量和可见/选中集合 parity；大量 findings 只查 viewport，损坏仍显示错误 |
| STA parser | `timing.rs` 的两格式排序、corners、optional clock、port/net_arc、finite validation | 两种来源数据/身份一致；超限/坏文件有界处理与有效部分保留 |
| STA 路线 | `app/analysis/timing.rs` branch/via/disconnected fixtures，`timing_route.rs`、Replay timing validation | 以明确连通真值判定正确支路，普通/Replay 一致；无跨层伪连接；冷图构建与热查询分别计时 |
| 地图/IR | `map_data` ragged/layout/pitch/peak/path/size 测试，`ir_drop_tests.rs`、`geometry_maps_tests.rs` | 每 cell 原始值、V→mV、shared scale、holes/边界、zero/single point、取消，过期输入不覆盖 |
| 真实 IR/RCX | `real_geometry_ir_matches_retained_solver_json` 需 `ECOS_DISPLAY_MANIFEST/ECOS_DISPLAY_SOLVER_JSON`；`real_geometry_rcx_matches_structured_spef_values` 需 `ECOS_RCX_MANIFEST/ECOS_RCX_EXPECTED` | 与 solver/SPEF 真值比较，保留原测试容差；不能只截图判断数值 |
| Clock | `clock_tree/layout.rs`、`clock_tree/graph.rs`、`clock_tree/mod.rs` 和 `embedded.rs` 测试 | 稳定 topology/lookup 与 stats、unknown timing、postFloorplan/CTS/filler source，不丢大 fanout |
| 宏完整工具 | `macro_ops.rs` 每方向/轴/角/变换/pack/refine/array/status/snap 测试，`macro_orient` 八朝向与 symmetry | 原版计划逐字段 parity，记录修复原版溢出/约束问题的依据；批量失败完全回滚 |
| 宏实际交互 | `macro_interaction.rs`、`macro_staging.rs` 与普通 app macro/session tests | 点击/Shift/Control/连续框选→drag→工具操作→save/reopen/discard，全组影响对象及 revision 一致 |
| GUI 视觉审查 | 真实 IR standalone screenshots、clock-tree overlay e2e、普通 interaction harness，Xvfb/headless/no-header | 实际鼠标键盘驱动并查看关键截图：markers/tooltip、过滤/缩放、timeline/clock、暂存预览和提交后旧位置；GPU/software 分别核验 |

先建立小型、可手算真值的 analysis/edit fixture，再补真实含报告设计，最后对完整 routed ISPD2019 test10 做设计查询与可复现操作；test10 不自带的报告不能凭空当成已验证。每对旧新 Release 使用同一设计/报告指纹、可见层、相机、GUI trace、驱动、窗口和线程配置，明确 cold/warm。

分段至少记录：报告目录发现、读取/解析、实体关联、空间/route 图构建、viewport 查询、hover/hit/detail、首次及重复选择 path/map/clock、preview/validation、DB apply、cache 更新、首个新画面、工程保存、重开，以及 UI p50/p95/max、peak RSS、DB open 次数、CXX 调用次数与传输量。不得把旧版“打开全量 shapes”和新“已开会话热查询”放在一个指标比较。

## 8. 独立实施交付顺序

| 交付 | 代码边界和调用方 | 必须随交付关闭的审计项 |
|---|---|---|
| 输入/数据集与原生入口 | backend analysis source/dataset 模块；`AnalysisPaths`、`analysis_loader`、Studio 启动参数 | AE-01/02；无旧 DB/manifest 依赖、stage/revision 与结构化错误 |
| Findings 与 LVS | C++ DRC/antenna/LVS providers；普通侧栏和 overlay query/hit/detail | AE-03…08；两格式/统计/定位与真实 GUI |
| Maps/IR/Power/EM/RCX | C++ map providers、数值/空间查询；`geometry_maps/map_source/map_data` 与绘制消费者 | AE-15…23；原始数据 parity、取消、source identity、无重复 DB open |
| STA 与 Clock 语义 | C++ timing/route/clock query 模块；普通面板、Replay resolver、clock link | AE-09…14、AE-24…26；branch/Via 真值、unknown 和正常入口 |
| Search 与类别 parity | backend 批量 search/metadata；search_worker/classification consumers | AE-27/28；All/Bus/Group、取消、limit、性能及 UI |
| 宏编辑完整能力 | C++ staging、plan、preview、transaction；Rust toolbar/interaction/session | ME-01…14；所有工具 fixture、缓存一致性、undo/redo、独立保存和工程发布 |

主计划的 CV-03/04/05/06、架构、UML 和用例应引用这些审计编号。单项只有在调用方迁移、语义验证、headless 实际交互和相应性能证据均具备后，才可以更新为已覆盖。

## 9. 关键调用的源码定位

下表按 Studio 仓库路径标注源码位置；原版语义以开头指定的提交为准。当前 `clock_tree.rs` 与 `search_worker.rs` 已有 opt-in CXX 修改，审计已分别查看基线和工作树。

| 需要追踪的合同 | 源码定位 |
|---|---|
| 分析来源、阶段、重载与异步加载 | AnalysisPaths / AnalysisLoader（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/analysis/analysis_loader.rs:5`） |
| DRC/antenna 原始记录与空间树 | DrcOverlay / AntennaOverlay（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/analysis/analysis_overlays.rs:38`） |
| 旧报告仍绕过原生底图查询 | 普通窗口 overlay 与 timing.paint（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/viewer/mod.rs:2756`） |
| STA 端点/Net 查询与普通跨层判据 | resolve_timing_path_geometry（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/analysis/timing.rs:1094`）、timing_route_shapes_connect（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/analysis/timing.rs:1541`） |
| Replay 路线的真实 Via 身份 | ViaIdentity / Shape::connects / Resolver（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/timing_route.rs:33`） |
| RCX 内部重复打开 DB | geometry_maps::load_records（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/geometry_maps.rs:197`） |
| IR solver 聚合与旧 manifest 指纹 | IrDrop::from_view / load（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/ir_drop.rs:25`） |
| 图数据与树状图 presentation 的边界 | ClockTreePanel / 异步数据（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/clock_tree/mod.rs:106`）、visible_rows（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/clock_tree/layout.rs:95`） |
| 全部宏操作与计划验证 | MacroOp（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/macros/macro_ops.rs:307`）、run_macro_op / apply_macro_moves（`ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/viewer/mod.rs:5550`） |
| Studio 两种命令与保存契约 | handleGeometryEditCommand（`ecos-studio/ecos/gui/apps/desktop-electron/electron/services/chipViewerService.ts:1780`）、保存控制（`ecos-studio/ecos/gui/apps/desktop-electron/electron/services/chipViewerService.ts:1991`） |
| 原生产报告和 display 发布 | geometry_display.py（`ecos-studio/ecc/chipcompiler/tools/geometry_display.py:147`）、Replay analysis 收集（`ecos-studio/ecc/chipcompiler/replay/analysis.py:206`） |
| 当前真正存在的 CXX ABI | bridge.rs（`ecos-studio/ecos/chip-viewer/crates/chip-view-backend/src/bridge.rs:218`） |
