# ChipViewer CXX Backend 用例

## 多窗口和报告重载

| 操作 | 预期结果 |
| --- | --- |
| 两个编辑窗口从同一工程版本移动同一个宏，依次保存 | 第一个成功，第二个显示期望版本与实际版本，保留草稿。工程快照和 Tcl 保持第一次提交的内容 |
| 第二个窗口确认 Sync 后继续移动并保存，关闭后重开 | 同步后先显示第一个窗口提交的位置。再次保存使用同步得到的版本，重开能在新位置拾取 |
| 在同一目录用不同频率重算的 iPW 报告替换同名文件并重载，再恢复原报告 | 图例随每次加载更新，最大实例功耗与对应 TSV 的 total_power_w 最大值一致 |
| 用 iPW 原生输出驱动严格模式 iEMIR，切换电源网、定位峰值并在 Replay 中切层 | 电源接点完整。普通画布定位所选网络的热点，回放中 MET1 的 IR 峰值与求解器报告一致 |

## 2026-12-12 补充窗口用例

| 操作 | 窗口应显示 |
| --- | --- |
| Shift 加选并 Ctrl 切换后整体拖动，撤销后再框选拖动 | 整组贴右边界，重开点中两个宏 |
| 从暂存区拖入，分别用 Esc、落在 Core 外及正常落位 | 前两次均保留槽位，最后一次在芯片内显示 U_STAGE |
| 打开物理层和对象类别，选中普通网或特殊网的线段、Via 再拖 | 预览不写入。松手时单条平移，固定线拒绝，Discard 恢复，Save 可重开 |
| ILVS 的 IN 上切换 M1，平移缩放后重新拾取 | 隐藏时清空悬停，恢复后悬停和点击都指向 IN |
| Top 视角依次点选、隐藏、恢复和截层 | MID、U0、MID、U0，截层后仍能看到底部实例和高亮 |
| 依次读取无日志录制和带独立日志的录制 | 清楚区分未录制、无时间轴的日志及读取错误 |
| End 后选择 LVS RoutingOpen，再恢复全图并 Home | 焦点放大、全图恢复、首帧标题和路由返回 |

## 2026-12-12 已回放的现行入口

| 操作 | 责任及可见结果 |
| --- | --- |
| 打开 owner_geometry 派生 DEF，点选 Blockage、Slot、混合 Fill 与两处 Via | CXX 由源对象形成 Shape。Slot 高亮时详情为 slot 0，同一 Fill 的矩形与多边形指向同一 owner，同一 Via 条款下的两个落点共享 owner |
| 移动普通线段、特殊网与 Via，尝试移动固定线 | Rust 输入位移，CXX 按版本预览和提交，RoutingService 保护固定线。固定线显示红色错误，Apply 不可用 |
| 保存快照并重开，隐藏 M1 拾取 Via，再按 Escape | 重开后源键与边界保留。Escape 清除选择和 Selection 面板，其他面板不受该分支影响 |

用例用于定义 Rust UI 与 C++ backend 的可测试边界。性能和行为基线见主迁移计划。

审计日期为 2026-12-07。原版行为基线使用 `ecos-studio 2f1a33fc`，ECCDB 基线使用 `ecc-tools 4b600f87e`；现有 CXX 接入以两仓工作树单独核对。test10 的旧新版 Release GUI 样本现已用同一 Xvfb/XTest harness 完成一轮。旧版依像素稳定判断完成，旧版和新版首帧、RSS、pan 和截图均记入 daily。新版 coarse overview 的颜色密度仍有差异，单轮样本不作为正式性能结论。

普通 ChipViewer 权威输入已使用 CXX session。test10 几何签名和类别计数 parity 是数据投影证据，不替代画面 parity。新版 occupancy overview 在真实 Xvfb 回放中显示设计轮廓并能响应 pan。逐张查看截图发现新版填充颜色偏浅、层纹理较旧版粗，且新版首个 overview 较慢，继续登记为待修复／优化项。其余功能和正式性能验收按主计划推进。

每个用例的记录分别列出 C++ 能力、生产 GUI 接线和实际交互验收。Backend 内部测试通过只能更新 C++ 能力状态。交互结果需要对应的 trace、截图和视觉检查记录。以会话内投影句柄表示同一个设计对象时，新旧版本按 DB 对象、源路径、层和几何比较，跨会话数值句柄仅在明确承诺稳定时比较。

## 验收输入与数据归属

| 输入组 | 需要包含的数据 | 用途及执行状态 |
|---|---|---|
| 现有小设计 | `chip-view-backend/tests/fixtures/placed_pin.lef`、`placed_pin.def`、`design_diagnostics.def`、`unrouted_guides.def` | 复用层、Pin、Via、双连接、Grid 和引导线测试。新增交互按用例逐项运行 |
| 编辑一致性设计 | 两个已放置宏、一个未放置宏、多 PORT Pin、非对称 master、Halo、带原点的 Grid、关联 Net 和障碍 | 待准备同源旧新 fixture，精确记录坐标与朝向真值 |
| 分析与历史设计 | 带真实 DRC、天线、LVS、STA corner、IR/power、clock-tree 报告和多阶段 Replay catalog 的同源设计 | 待准备完整来源清单、attempt、帧序号及文件指纹 |
| 大型设计 | 完整 routed `ispd2019 test10`，固定 LEF/DEF 与对应三域文件 | 几何规模和性能验收；报告与 Replay 按实际具备的来源单列 |

ECCDB 保存已应用的实例位置、朝向、状态、Net 连接和原始布线／库几何。Backend 保存投影、空间索引、LOD、有序选择、预览、暂存、撤销历史和报告关联。Rust 传入操作与显示参数，显示返回批次并管理设备资源。工程发布还需经过 Studio 的 workspace 提交边界。详细归属与算法已列入架构文档。[架构文档](ChipViewer_CXX_Backend_Architecture.zh-CN.md)

每轮保存输入指纹、两个仓库 commit 与工作树状态、运行命令、构建和渲染配置、结果签名、请求 generation/revision、截图与故障原因。新增 revision 字段仍需实现，当前 trace 缺失的字段记录为缺口。

### ECCDB 精简后的 v3 保存与缩略图

C++、C SDK 与 Python 分别保存同一已布线设计。三个入口只生成权威 v3，重开后核对 DEF 和报告；当前 Viewer 从权威包按视口生成画面。历史归档的 Tech、Library 或 Netlist 版本不匹配时需用当前工具重新生成。新发布入口应将同一份暂存 v3 传给 `chip-viewer-native --eccdb <bundle> --write-thumbnail <png>`。当前 ECC 的阶段发布可通过 Python SDK 的 render_thumbnail_png 将刚保存的 bundle 转交 Viewer。旧发行包内置的 SDK 生成不同版本的块，发行时需同步升级。验证无显示环境发布 1024×1024 PNG、渲染失败保留上次产物及打开该阶段的普通窗口。[UML](ChipViewer_CXX_Backend_UML.zh-CN.md#权威-v3-保存与视图生成)

### 几何索引所有权与命中

MetalFill 直接用原始几何填充工具索引。回归用例覆盖 SPECIALNET Via 阵列的两个落点，并检查已有 Fill 覆盖整 die 时，运行生产填充入口后核心 Shape 索引仍冷。Viewer 和 Probe 的会话索引须复验分层 Via、候选预算、点选、框选与宏编辑后的视口刷新。以 CXX 会话测试、真实 Xvfb 截图和 trace 分别记录证据。

移除 ECCDB 的 Bounds 组件和查询门面后，复验放置移动及 Halo 修改会推进几何代次，BlockPin 移动仍会清掉旧 PinAccess，Viewer 会话可用实例索引和原始记录重新计算可见范围。DEF、三域和 v3 往返继续验证权威几何、源 ID 与布线内容。

## UC-01 打开设计

- **参与者**：ChipViewer、ECCDB backend。
- **前置条件**：ECCDB binary 的技术、库、设计域一致且可读。
- **主流程**：Viewer 提交路径；backend 创建并持有 ECCDB session；返回设计边界、DBU、图层摘要和 revision。
- **失败处理**：格式版本、schema、文件缺失或依赖不匹配以结构化错误返回；session 不留下半初始化状态。
- **验收**：正确打开时 summary 稳定；无效文件时 Rust 收到错误，不崩溃。
- **当前覆盖**：opt-in 原生 2D 画布采用 CXX 设计范围、DBU 和物理层目录。小型 LEF/DEF 的 XTest 回放验证了微米与 DBU 双向切换、视口稳定及截图中的微米标尺。直接权威文件和能关联权威文件的 `--manifest` 均走正式原生启动。定向用例移除旧 shapes 文件后仍可启动，移走 ECCDB 后保留当前会话。默认 Release 已实际回放三域重载和库域故障恢复，并记录零旧 DB 构造。正式 GUI 测试还需覆盖 Bus 和报告附件，以及仅旧投影输入时的兼容处理。
- **混合入口**：旧 v3 在打开时校验连接表索引，首次访问旧连接查询时才展开字符串记录。测试覆盖 mmap、Zlib、Zstd 和越界 pin 索引，旧 Pin 查询和 Replay 仍通过同一接口访问。

### Studio 普通阶段与宏编辑

从阶段详情依次点击查看和宏编辑。仅发布投影时，界面提示重跑当前阶段，Viewer 和编辑 workspace 均未打开。把有效 ECCDB 及 Tech／Library 放回原阶段输出，只在阶段元数据声明 geometry companion，再次点击即可打开原生宏编辑。发布后按现有工程流程更新宏参数与 Tcl。正常 DRC 阶段分别用内嵌报告、阶段 JSON、companion 的 DRC 文件三个输入核对定位。服务回归已覆盖启动参数、早期拒绝及宏发布，实际窗口操作待集中验收。

## UC-01a 切换物理层与主题

三域输入可在普通窗口使用同源旧 v3 加 `--native-canvas-binary` 打开。Release XTest 已回放缩放、平移、图层开关、坐标单位、查找与点击 Pin。正式单 session 打开和 Studio 发布仍按 UC-01 验收。

- **主流程**：Rust 载入 backend 的有序物理层目录，显示元数据、投影数和可见开关。分别悬停 routing 和 cut 层，核对面积、步长、宽度、间距和分侧 enclosure。开关将同一物理层 ID 应用于绘制、hover 和点选，主题更新层样式。
- **验收**：先用含 routing、cut、空层和逐层 Via 展开的小设计验证元数据与计数。对照同源 test10 原始输入的旧 v3 图层目录。XTest 回放隐藏和恢复某层、切换主题，断言可见性与命中结果并审查侧栏和画布截图。
- **当前覆盖**：test10 原始输入的 18 层字段与计数匹配旧 v3。小设计回放隐藏 M1 后原路线的 hover 消失，恢复后命中同一 ID，画布图形数为 7→2→7。主题、隐藏后的点选和侧栏分类统计仍待按 CV-01/CV-02 验收。

## UC-01b 重载设计

- **主流程**：点击 Reload 或发布新的原生输入文件。后台打开当前设计的输入并准备新的会话和图层目录，UI 继续绘制当前会话，准备成功后一次替换。
- **失败处理**：文件缺失时显示重载错误。当前原生画布、视口和查询仍可用。
- **当前覆盖**：XTest 验证工具栏手动重载、替换 DEF 后自动刷新及文件丢失后的错误提示。单测验证失败保留原会话、有效文件恢复后换入新会话及可见性保留。新版以 `--eccdb design.edb` 打开三域后，XTest 也已验证工具栏重载、库域文件缺失时保留画布及文件恢复后的自动刷新。跨格式切换仍待验收。

普通设计打开后晚发布旁置 DRC，先确认同一窗口出现 finding，再替换为损坏清单并移除。真实 v3 使用非标准后缀，三域分别经权威路径和 companion 启动。三个入口的定向状态用例已通过。2026-12-10 通过打包布局中的 Release Viewer 复核裸三域入口。发布后同一窗口显示 15 条 MET1 metal_short 及画布标记，损坏目录显示解析提示，移除后恢复未发布提示。每步均保留平移后的相机和 session epoch。非标准后缀 v3、三域加 companion 也使用同一个修复后 AppImage 完成上述回放与视觉复核。

## UC-01c 查看设计诊断

- **主流程**：点击 Diagnostics，Rust 显示当前 CXX 会话的设计名称、制造网格、DBU、实体与网格计数、Group、连接端点及现有 Viewer 的资源统计。滚轮可浏览其余字段，画布视口保持。再次点击工具栏按钮关闭面板。
- **验收**：Xvfb 通过 XTest 打开、关闭 Diagnostics，检查帧 trace 的面板身份和弹窗显示。用包含原生 TRACKS、GCELLGRID 和 LEF Technology Via 的输入核对定义数。DEF Design Via 单独验证。
- **当前覆盖**：小设计和完整 routed test10 的 Release XTest 均通过。截图中 Technology Via 与旧 v3 数量一致，Design Via 与 DEF 数量一致。双连接 fixture 的 5 个连接端点和 1 个 Group，以及完整 routed test10 的 3,957,499 个连接端点和 0 个 Group 均匹配同源旧 v3。滚动真实弹窗时，2D 画布 viewport 保持。
- **待验收**：模块级 bus、独立 backend 的 cache 和内存，以及重载后诊断值。
- 用显式 VERSION 5.7 的 DEF 打开后检查 Diagnostics，另存三域并重开后检查 Viewer 和 Probe 显示相同值。旧 v3 Global 1.0 缺可靠来源版本时用显式 companion 补齐，缺少 companion 时省略该字段。

## 普通 STA 报告的路径端点

读取一条含多级实例 Pin 及 IO 端点的 STA 路径时，Rust 保持原顺序并一次调用 CXX 批量查几何。返回数量和顺序与输入一一对应，重复请求复用查询结果，未放置实例只返回原有 instance bounds，无效名称返回空端点。默认 Viewer 的 STA 路径解析只使用 CXX 会话。TinyRocket 的真实 STA 原生窗口已操作第二条路径并目视核对选中卡片、时间线与 routed overlay 一致，旧 DB 构造为零。旧版比较继续核对真实报告中的 pin/shape 和角点路径。

### Via 放置详情

选择多层 Via 阵列中的任一层，CXX 返回同一源对象的定义名、层序、放置朝向、三层 mask 和阵列信息。Rust 详情显示上述放置属性，Probe 的 entity detail JSON 复用该 DTO。定向测试验证 2×3 阵列在三层各展开六个图元及同源点选。真实 GUI 场景与旧版对照列入集中验收。点选带 TAPER 的普通线段和带显式宽度及 SHAPE 的特殊网 Via，核对 Selection 与 Probe 的状态和可选字段，以及无显式字段时的空值。

## UC-02 获取视口绘制数据

- **参与者**：Rust renderer、C++ backend、ECCDB core。
- **目标流程**：Rust 发送 DBU viewport、像素尺度和可见图层／类别；backend 执行 LOD 策略、空间查询和几何投影，生成有界 batch。返回投影句柄、DB owner 引用、primitive 类型、图层、bounds／精确几何、flags、session generation 和设计 revision。Backend 自己维护投影和查询缓存。
- **当前实现**：CXX backend 已提供 `query_refs` 和 `query_render`，batch 携带 layer、owner/net/wire/source-path 和 DrawingCategory；placed instance bbox/halo 经原生 instance spatial query 生成投影数据。native session test 校验 render/reference 同 ID 元数据一致并校验 DIEAREA 分类，ISPD test10 输入 fixture 验证有放置实例的 render 类别与 refs ID。普通 `ChipViewerApp` 的权威来源现通过 CXX session 取得 viewport batch；主窗口 Xvfb harness 已在小设计及完整 test10 回放 zoom、pan、点选、搜索和 layer 操作。test10 新旧几何签名相同不代表 Overview 颜色 parity。搜索模式、backend 选择集合、框选完整交互、3D、标签／分析 overlay 和完整 layer/category 控件仍待验收。
- **显示模式验收**：同一固定 trace 通过 `--render-mode` 分别运行 GPU、software 和 egui-only。用 `--expect-renderer` 核对 eframe 的 WGPU／Glow 实际初始化，再以 `--expect-safe-mode-restart` 验证 WGPU 不可用时重启到 Glow。比较各模式的可见 primitive/selected IDs、viewport/camera、颜色与截图。使用 `--close-window` 验证正常关闭及安全模式重启进程的退出状态。无 header/no display CI 模式也启动真实 Rust GUI 并派发事件，不以 backend-only probe 代替。
- **交互验收**：`apps/chip-viewer-native/tests/native_backend_interaction_e2e.py` 在 Xvfb 下用 XTest 回放滚轮、左键拖拽和点击；断言 viewport/zoom/center 更新、ECCDB hit-test 返回 ID、截图像素变化，并保留四帧 PNG 和 JSON trace。
- **性能约束**：只返回视口需要的数据，不先将全芯片 Shape 表复制给 Rust；跨 CXX 按批量传递。
- **验收**：与旧版同视口的 DB owner／源路径、几何、category 和属性签名一致；同一会话内投影句柄可重复解析，epoch 与 batch revision 相符。当前 test10 全 bounds primitive geometry/category signature 通过，完整 owner/flags/layer-mask、版本字段和 viewport screenshot parity 尚待补齐。

### 连续缩放时的精细查询

在完整 routed test10 上从 0.25× 连续滚轮放大六次。79.50× 视口先显示 268 个 CXX 抽样图元，再按层发布精细前缀 192→1,559→…→12,791，最后显示 23,856 个精确图元并移除概览。旧 DB 构造为 0，六步滚轮保持相机位置及 epoch 一致。已目视核对 overview、sample、ordered prefix、exact 四帧。定向回归验证 Via 三层同 ID、请求层去重、取消和全视口候选／顶点限额。层内分块的定向回归验证 1,234 条同层布线和 Via 的顺序。相同 routed test10 视口回放分块前后终帧逐像素一致。逻辑层其他对象抽样、运行时候选计数、软件渲染与旧新版对照仍待集中验收。

精细视口平移先记录完整帧，再保持缩放级别拖到相邻位置。新视口应完成绘制，候选复用及条带查询计数增长。定向回归覆盖同一窗口、缩小、重叠和不相交范围，并比较图元 ID、种类、顺序和顶点。宏移动后以相同窗口重新查询，旧位置消失，新位置与几何版本匹配。

### 原生视口标签

打开 ILVS 到 exact 视图，静止时可读到两个实例名 `U0`、`U1` 和连接网 `MID`。连续框选过程中标签暂时隐藏，提交及 Escape 后恢复。小设计已验证基本接线。仍需验收阈值两侧的实例端口、选中窄 Pin、PDN、层开关和拥挤视口。

## UC-02a 显示未布线引导线

- 打开同时含有已布线和未布线网的设计，待后台生成引导线。各端点按 I/O 和已放置实例端口范围取中心。可见和总数均计入已生成引导线。
- 在同源小设计关闭 Nets 后恢复。检查三条时钟引导线消失再出现，保持相同视口。检查已布线网以真实走线显示。GPU 模式已通过 XTest 和截图复核。
- 余下验收覆盖正式入口、重载切换、软件渲染模式，以及完整未布线设计的生成和帧耗时。

## UC-02b 显示 TRACKS 和 GCELLGRID

- CXX session 返回网格定义以及给定视口和网格源 ID 的 DBU 线段。端点按设计范围裁剪，最多返回每组 4096 条。Rust 按原缩放阈值和屏幕线间距绘制。TRACKS 使用物理层样式，GCELLGRID 沿用布局辅助样式。
- 输入旧 v3 不含网格、CXX Design 含有 X/Y GCELLGRID 和两条 TRACKS。XTest 放大到精确视图后检查网格。隐藏物理层时关联 TRACKS 消失，GCell 保留。恢复所有物理层后，截图 hash 与初始视图相同。
- 单会话 no-header UI、重载和 software renderer 仍待覆盖。Probe 核对每条定义的源 ID、TRACKS 关联层 ID、MASK 与 SAMEMASK。Replay 用含无层 TRACKS 和 GCELLGRID 的录制比较前后 seek，近景核对 Slot 和 Fill 多边形顶点与配套冻结快照一致。

## UC-03 切换 LOD

重复打开相同三域或 v3 设计，检查 Probe 的 Overview 磁盘命中和相同的层计数。截断缓存、替换权威输入或在会话中编辑后，仍能得到当前设计的 Overview。完整 test10 首屏和交互继续在最终集中验收中采样。

同一视口依次切换 Slot、Fill、已摆放实例、Halo 和 Placement Row 类别，对照细概览与粗概览的占用格和精细几何。移动带 Halo 的宏，再检查旧范围清除及新范围出现。预留真实画面集中回放。

细层级回归使用 `overview_categories.def`。请求两个相邻 tile 的 Signal 类别时，跨 tile 的 M1 路线在两格均有覆盖。切到 Boundaries 时只返回边界所在的逻辑层，选空 Clock 类别时结果为空。普通窗口的细层级操作和像素对照仍待集中回放。

- **目标流程**：Rust 提交相机尺度、像素尺寸和交互状态，backend 选择 LOD、处理预算并返回占用 tile/layer 统计或精确 geometry；新 revision 到达时拒绝旧缓存。当前 Rust 仍承担选级逻辑，需要随缓存所有权一并迁移。
- **验收**：跨 LOD 切换无缺层/重复实体，视口边界与精确层投影吻合；记录 cache hit 和生成时长。
- **当前 headless 检查**：Xvfb 回放滚轮缩小，等待 overview tiles 返回并捕获 overview PNG；放大到 exact threshold 后检查 primitive batch 恢复。脚本等待 zoom 稳定后再输入 pan，分别断言 viewport/center 改变；点击必须返回有效 ID 且截图出现 selected highlight 像素。
- **已覆盖的独立输入**：同源旧 v3 测试副本移除 Overview 目录项后，三域原生设计仍能进入 Overview、切回 exact、切换 M1 并搜索点选 Pin。相机和图层类别由 Rust 界面控制，投影数量、tile 尺寸及视口批次来自原生会话。
- **远缩放拖动和类别开关**：完整 routed test10 在 0.25× 时回放按住、移动和释放，再关闭并恢复 Nets。中心随拖动变化，概览引用数随复选框更新，截图中类别开关和画布均有对应变化。回放没有生成 exact 批次。并行聚合前后同一拖动状态的截图像素一致，tile 与图形引用数一致。同源新旧计时以芯片轮廓位移为准，核对按住拖动和释放后的两张图。test10 旧版按住时进入 exact，新版保留 Overview。本轮用同一 CXX 摘要复验远景着色，截图确认稀疏层与密集走线均能显示，较粗摘要的纹理仍有差异。细层级滚轮切换及其它类别组合继续集中验收。

- **全芯片首次放大**。完整 routed test10 从 0.25× 实际滚轮放大到 1.706× 再回到 0.25×。三个阶段均绘制了 CXX 概览。放大截图可见中央布线图案，回缩恢复原轮廓。独立小设计的概览、精细几何、hover 和实例点选均已回放。更深层级和正式原版对照仍待验收。
- **冷索引期间继续缩放**。test10 从 4.458× 快速滚动到 79.497×，检查相机持续更新、粗层级先显示、精细批次仅出现在最终视口。截图复核显示最终视口的实例名和线路。主动点击、编辑冲突和正式原版对照继续验收。

### 普通 2D 精细绘制

放大已知宽度的走线并点击高亮，核对放大两倍时走线屏幕宽度也增加一倍。另核对两端显式延伸、特殊网截断与零长度有宽度的线段。分别绘制正向和反向顶点顺序的凹多边形，缺口在普通及高亮状态下保持空白。定向用例覆盖画布描边宽度与凹多边形填充面积，真实窗口截图待集中验收。另检查空心矩形只有边框，Via 和 Pin 按对象类型应用图案，极小矩形仍可见。

## UC-04 点选、框选与高亮

- **目标流程**：Rust 发送 DBU 点／区域、容差、可见层／类别及 Replace/Add/Toggle 操作；backend 执行 exact hit/marquee 查询，维护有序选择和 primary，返回选择摘要、详情与高亮批次。Rust 绘制拖框过程、面板和返回高亮。
- **失败处理**：未命中返回明确 sentinel/空结果；无效或 stale ID 返回 not-found，不复用旧选择。
- **验收**：相同操作选择同一 DB 对象和源几何；性能报告记录 p50/p95 hit-test 延迟。跨会话旧句柄必须返回 stale/not-found。

普通 CXX canvas 点选显示基础详情、连接总数、端子和 Net 名。点选有 Site 的实例或实例 Pin，核对 master 与 Site；点选 Row，核对所属 Site。移动已选实例，核对名称、主选句柄保持，包围盒与几何 epoch 更新。用布线切层只显示 V1，再点击 V12 核对名字、M1/V1/M2 顺序和默认标记。当前 AppImage 随附的 Release Viewer 在两宏 ECCDB 输入上由 manifest 正常入口打开，XTest 点选 U1 后 CXX trace 返回 entity ID、owner name 与 bounds，画面显示橙色高亮和 Selection 详情，旧 DB 构造 trace 为零。再选实例 Pin 的切层检查 V12 来源，点击同一 Pin 的普通 RECT/POLYGON 时不显示 Via。定向测试同时覆盖这两类以及切层命中。Router geometry 查所属 Net，Instance/Halo 查实例端子，Pin 查所选端子，最多显示六条。集成测试覆盖双连接、未连接、无效句柄和 Net 明细截断。点击连接行切换当前 exact 视口的 Net 高亮，Escape 清除选择和高亮。当前 AppImage Viewer 还通过鼠标框选 Replace、Shift Add、Ctrl Toggle 和 Escape 清空。CXX Session 是普通 Canvas selection 的权威持有者；Rust 维护瞬态拖框、Selection 显示快照、connected Net 及搜索/时钟高亮状态。复杂对象关联和正式性能采样继续开放。

ILVS XTest 搜索、Locate 后点选 `U0/A` 并滚动 Selection，截图显示唯一连接 `U0/A (BUF)` → `IN`，trace 验证视口保持。routed test10 的同源 v3 CSR 与 CXX probe 均报告 `pin1` 有 2,762 个端点，原生请求只提取六条明细。

点击 `U0/A` 的连接行后，截图显示 `IN` 的走线和 I/O 图形为粉色。XTest 核对 M1 隐藏、恢复，Overview 到 exact 的高亮恢复，再次点击关闭和 Escape 清除选择。新 Overview 定向用例检查点选和连接 Net 的高亮，也检查隐藏类别后清除。全量鼠标重放继续覆盖搜索、框选、时钟和跨 LOD。

同源输入检查普通网、同名特殊网、Halo、顶层 Pin 与实例 Pin 的 owner 类型。用仅有 Via 的顶层端口输入 Pin 搜索，再 Locate 和点选，核对端子和端口与 Probe 相同。以已归档别名搜索 Net，核对命中所属 Wire，Selection 展示 canonical 名和 alias。

用包含矩形及多边形 Slot、混合 Polygon Fill、独立 Polygon Fill 和 Via Fill 的 DEF，对照原始打开、三域保存重开和 v3 保存重开。分别切换 Regions／Slots、Fill 和 Via 各层，点选后核对类别、范围、owner 和 Via mask。

平移到实例本体在视口外、Halo 仍相交的位置，分别使用悬停、点击、框选、隐藏 Halo 和编辑后复查，核对返回同一 owner。打开 Placement 后，在 Die/Core 区域内点击 Row 并核对 Site；关闭 Placement 后同一点击应跳过 Row。

放大包含 OBS 的实例到近景，隔离 OBS 图层并点击障碍，核对类型、所有实例、实际层与包围盒。移动实例后，在新位置命中同一源句柄；缩回远景后设计 blockage 仍按显隐参与拾取。以 Probe 核对旧位置与新位置的几何及层。

**普通 3D 近景点选**。选中实例 Pin 的 Via 后核对 Selection 的来源。隐藏切层、调整截层和退出近景后核对命中范围。已有垂直射线的定向用例，旋转相机和真实交互仍待集中验收。

**通用框选**。原生 2D 点击 `Box select` 开关模式。拖动显示选择框，释放后普通拖动替换，Shift 加入，Ctrl/Cmd 切换。Selection 显示数量和截断提示，Escape 清除，重载销毁旧会话选择。实例 Pin 端口框选、Overview 的逐对象高亮和 Studio 正式入口仍需验收。

ILVS 的 Release Xvfb 回放依次观察到左实例高亮、两实例同时高亮、仅右实例高亮、清空。拖动预览保留提交前高亮。XTest 在首帧后明确转移焦点，trace 分别断言 Replace、Add 和 Toggle。

### UC-04c 连续框选与主选对象

普通 Canvas CXX selection 接口已实现，并在当前 AppImage Viewer 的两宏输入上通过 Replace、Add、Toggle 和 Clear 回放。普通点选把对象保存在 primary，开始区域选择时按原行为把当前点选并入 area IDs 并清除 primary。宏编辑的暂存选择仍属于独立编辑状态。

1. 点选 A，期望 `primary=A` 且 area IDs 为空。Replace 拖框命中 A 后期望 area IDs 为 `[A]` 且 primary 为空。Shift 拖框命中 B 后期望 `[A,B]` 且无 primary。
2. 再次 Shift 拖框同时命中 A、C，期望 `[A,B,C]` 且 A 只出现一次。Ctrl/Cmd 拖框命中 B，期望 `[A,C]`。
3. Ctrl/Cmd 切换 A 后检查 `[C]`。普通空白拖框清空，Escape 取消进行中的拖框或清空已完成选择。
4. 隐藏层／类别后重做同组输入，命中集合遵守过滤。当前 AppImage XTest 先选 U1，再关闭 Instances 显示类。画布 primitive 从 2 变为 0，Selection 仍显示 U1 的 ID、owner 和 bounds，符合原版 Selection 由 selected ID 直接查询详情的行为。随后在 U1 原位置框选，CXX 返回空集合且 Selection 显示 `Selected 0`。异步重载失败保留旧 session 及其选择，成功替换后新 session 选择为空。现有原生重载回归已验证失败/成功两支的 selection 生命周期。

每步同时断言 backend 选择结果、面板数量和高亮批次，再复核画布截图。当前 Release 已验证两宏 fixture 的 Replace/Add/Toggle/Clear。三组件 GUI fixture 中 Replace 选择 U0 和独立 Halo 两个句柄，Shift Add 跨越 U0、U1、U_UNPLACED 后为四个唯一句柄，Toggle 相同区域后集合清空。隐藏 Instances 类别后已有选择仍显示详情而画布不绘制对象，框选返回空集合。原生重载回归确认失败保留原选择、成功更换 session 清空普通 Canvas selection。Native Canvas 定向测试还确认移动已选 U_N 后保持相同 primary ID 并更新 Selection bounds。选择上限、真实编辑入口反馈及宏编辑工具的独立有序参考对象语义仍待验收。

## UC-04a 名称搜索

用带外部成员文件的三域或 v3 设计另存，移走原文件并从新目录或 v3 文件启动 Viewer。Bus 搜索及 Locate 应返回相同几何。Probe 以相同的新输入取得相同 Bus 名和成员。若显式传入新成员文件，按显式来源搜索。

- **当前流程**：Rust 解析模式并编译 regex，将 matcher 回调交给 CXX session。All、Net、Pin、Instance、Bus、Group 均由原生 worker 调用 CXX 按需查询，返回有界结果及截断标记；Rust 通过当前会话取得范围和几何用于 Locate 与高亮。Bus 的 hierarchy 或显式成员 companion 由 CXX 读取和映射。
- **目标流程**：backend 处理原版六种模式的名称、别名、Pin 解析和匹配，返回有界结果、截断状态、定位范围与高亮引用。Rust 传入用户输入并显示结果，查询结果提交时检查 generation。
- **当前状态**：Instance 按需查询的集成测试覆盖已放置对象、Halo、未放置过滤、截断和取消。Net 查询验证 `MID` 结果与 ECCDB 视口查询的 Segment ID 一致。Pin 查询已验证 `IN` 的端口和相连线段，以及 `U0/A` 的实例 Pin、相连线段、高亮和聚焦。All、Bus、Group 已由原生 worker 调用 CXX session。Bus 的 Release GUI 以 `--eccdb` 和 geometry companion 打开兼容 v3 Bus fixture，`BUS` 返回 6 个唯一成员几何 ID；All 模式同一查询返回 4 个 Net geometry IDs。Group 的 Release GUI 以 `--eccdb design.edb` 打开 ECCDB 原生三域 fixture，`pair` 返回 4 个实例、Halo 和 Region ID。三种模式均完成 Locate 和截图复核，legacy DB trace 均为零。
- **验收**：对照精确名、regex、空结果、无效 regex、有界结果及 Locate/高亮，记录冷/热搜索延迟和候选数。实例 Pin 测试已覆盖多 PORT、矩形/多边形、三层 Via 和八种朝向，限定名及定位已通过小设计 GUI。仍需对照旧版 alias、选择集与大型设计交互。Net 查询分别验证常规网、特殊网、匹配跨越 1,000 个结果和大网查询中取消。用 XTest 在小设计输入 `MID`、移开当前视口后触发 Locate，检查同一结果高亮和聚焦。完整 routed test10 记录启动准备、首次可绘帧和搜索结果延迟。
- **按需 Net 查询复验**：同源 ILVS 输入 `MID` 返回一个走线句柄，自动聚焦到 `[2000,500]`。拖动视口后点击 Locate，恢复相同范围及高亮，截图已复核。完整 routed test10 过 1,000 项的截断与 `VDD` 名称查询已在 Release 探针验证。正式旧版结果对照和跨 LOD 高亮仍待验收。
- **按需 Instance 查询复验**：清除先前点选后输入 `U0`，返回范围 `[1000,0,2000,1000]`，聚焦中心为 `[1500,500]`。拖走视口再点击 Locate，恢复原范围，截图确认橙色高亮。Halo 的联合范围目前通过 CXX fixture 验证各返回句柄，尚需补 GUI 对照。
- **native 与 legacy highlight**：native CXX render batch 负责自己的搜索和当前 selection overlay，UI 不再用 CXX ID 到旧快照查 shape。Net/Pin XTest 在无旧 Selection 残留条件下分别返回 396/1,103 个橙色高亮像素并通过。

六种模式的统一旧新 parity 验收仍待完成。当前 Bus GUI fixture 使用兼容 v3 hierarchy 和显式 companion，CXX 返回 6 个唯一成员几何 ID；All 模式同一 `BUS` 查询返回 4 个 Net geometry IDs；Group 模式查询 `pair` 返回 4 个实例、Halo 和 Region ID。三种模式 Locate 和高亮均已目视复核。输入有层级名、转义字符、别名、Bus 和 Group 的同源设计，分别核对六种模式的规范 DB 对象集合、确定性顺序、去重、无效 regex 错误、零匹配和 1,000 项截断。快速连续输入两次条件并在第一次查询期间重载，确认旧任务无法覆盖新结果。Net/Instance/All/Bus/Group 的 Locate 已有小设计回放，平移后重复 Locate、legacy DB trace 与大型设计交互继续集中验收。Backend 测试另统计跨 CXX 调用，验证完整匹配任务在 C++ 执行。

原生 All 已接入。定向用例用同一表达式跨实例、I/O 与 Net 匹配并核对结果类别，覆盖截断和取消。集中验收用不同名称分别检查 Halo、Region、Row、Via/Patch 和 Net 别名，记录旧新结果范围，并通过真实鼠标操作检查 Locate 后画面。

命令行用 Net、Instance 与限定 Pin 名称核对逻辑连接，未放置实例和无几何 IO 的 shape 命中可以为零。用 `--json --connectivity` 验证流式端点表的条数与 `connectivity_count` 一致，并区分同名普通网和特殊网，同时保留用途 kind。三域测试覆盖以上字段，routed test10 已验证完整输出条数与普通/IO 分类。完整导出采用 1,024 条逐批传输，格式不会改变默认报告。

Shape ID 输入现在已通过原生三域正式入口验证。`--eccdb design.edb` 打开 ECCDB `IEDAEDB` Tech/Library/Design 文件后输入 Region ID `1`，Viewer 从 CXX `visible_entity_detail` 取得 kind 5、category 15 和 bounds `[1500,500,7500,3000]`，Selection 面板显示详情并高亮对应 Region。隐藏全部 drawing categories 后再次提交相同 ID，面板反馈 `shape 1 not found`、CXX selection 保持空。两次 legacy DB trace 为零。下一步用同源路由、实例、Via ID 核对详情与连接字段，验证单个物理层隐藏，并对比原版 ID 语义。

## UC-04b Hover 和对象状态

- **主流程**：Rust 将当前 DBU 点、容差和可见 layer/category 发送到 backend；backend 返回精确命中 ID、kind/category、owner/name 和 bounds；Rust 更新 hover/status display，并在指针离开或对象隐藏时清除状态。
- **当前状态**：native canvas 使用 CXX `nearest_shape_filtered`，按可见 layer/category、canonical pickable kind、bounds 距离和确定性 tie-break 返回 entity ID/distance；Rust 沿用旧 status-line formatter。小型 fixture XTest 移动/停留报告实例 projection ID `2305843009213693953`、距离平方 0，截图显示 cursor DBU 和 nearest ID；指针移到 sidebar 后 trace 变为空，hover 文本清除。尚未对 canonical routed segment 做同源 ID parity，也未验证隐藏 layer/category。
- **验收**：XTest 回放移动、停留、移出、隐藏 layer/category 操作；旧新命中 ID/文字状态一致，检查 hover 延迟与空命中清除。实例 projection 移动/停留和移出清除已通过，剩余 parity 与隐藏类别验收见主计划。

## UC-05 编辑并刷新

- **现有工作流**：`macros/macro_ops.rs` 和 `app/viewer/mod.rs` 支持单选及组拖拽、对齐、移动到边界、间距/分布、变换方向和暂存预览。`chipViewerService.ts` 消费 edit command/result，写回参数并验证发布文件。原生窗口将宏动作计算的候选位置交给 CXX 批量校验及提交。独立持久化和 Studio 发布分别验收。
- **主流程**：Rust 将编辑动作和目标 ID 提交 backend；ECCDB service 校验并更新权威对象；backend 接收新 revision，局部更新索引/cache 或失效重建；返回结果和受影响 ID。
- **保存/丢弃**：backend 管理数据库 session 操作；Electron 仍负责 Studio workspace revision、项目参数和发布 artifact。
- **验收**：对同一组宏回放选择、拖拽、对齐、旋转和保存。核对位置、朝向、受影响对象、旧位置清除及重开结果。另跑越界或碰撞拒绝、撤销/重做、丢弃和异步提交期间的重载冲突，验证当前设计 revision 与视口、命中、LOD 一致。

### UC-05a 宏移动后的几何与缓存一致性

原生提交、撤销／重做和丢弃已接线。定向用例预热原位置查询，核对移动后 Pin、OBS、Halo、STA 端点、未布线引导线及切层拾取的更新，并检查撤销与重做。CXX Pin 投影复用 PORT 变换，回归检查八种 DEF 朝向、Cut 层命中和每个组件的 Via 来源。真实交互、LOD 画面和过期投影结果仍待集中验收。撤销／重做是新增原生事务能力；原版宏编辑的取消预览、暂存、Save/Discard 独立对照。输入使用编辑一致性设计，为宏 U0 的原位置、新位置、Pin 局部几何、Halo 和关联 Net 记录真值。先用冷缓存与热缓存分别查询，保留提交前 revision。

1. 点击 U0 并读取实例、Pin、端点和诊断。查询原位置 exact、overview 和命中，同时检查关联引导线与高亮。
2. 拖动到合法新位置但暂不提交。Backend 返回 preview，ECCDB 中 U0 的权威坐标仍为原位置；取消预览后画面与原始状态相符。将 U0 拖到静止宏上，应先显示红色预览，释放后显示碰撞对象并保留原位置。边界相接可提交。若会话或 revision 在同一手势内改变，释放须拒绝该预览。
3. 重做拖动并提交。通过 DB 服务更新位置和朝向，取得新 revision 与受影响对象。U0 身份保留，新 Pin 世界坐标依据 master 及新变换生成，旧空间位置不再命中 U0 或其旧 Pin。
4. 在新旧位置分别检查 exact、overview、nearest、选择详情、高亮、引导线和类别统计。新查询均属于新 revision，只有预览阶段使用独立暂存身份。Pin owner 与连接关系保持有效。
5. 人为延迟一个提交前的后台查询至提交后完成，确认旧结果不能覆盖新画面。撤销后与初始真值相符，重做后与新位置真值相符。
6. 清空可重建 backend cache 后重新查询，结果与热缓存一致。保存并重开后 DB 对象坐标、朝向、状态和端子关系一致，新的 session 拒绝旧投影句柄。

越界、碰撞、失效 revision 或失效对象应返回明确拒绝／冲突；DB 状态、undo 栈和 cache 保持一致。批量操作在提交前完成全组校验，失败时不能留下部分宏更新。记录编辑校验、DB 提交、索引更新、LOD 刷新和首个新画面的独立耗时。

### UC-05b 宏工具与暂存状态

宏工具栏的几何操作已接 CXX 规划。使用宽高不同的宏，先旋转其中一个再 Swap，确认互换中心后两者各自保留当前朝向和尺寸。沿原版 `plan_macro_op_with_snap` 的输入和 fixture 覆盖成组／逐个模式、对齐、边界定位、间距、分布、方向变换、swap、pack、消重叠、array 和 placement status。选择顺序决定参考宏，非零 Grid origin 决定吸附结果。先点选一颗暂存宏，再用 Shift 对含它和已摆放宏的区域重复框选，确认首项保持并且列表无重复。用 Ctrl 切换同一框选，再以无修饰键框选核对确定顺序。将选中的两个已摆放宏拖过 Core 右边并暂停，确认原位置与目标轮廓同时可见，右侧目标贴边且两宏相对间距保持。释放后检查提交及保存。旋转使用 master symmetry 与朝向后尺寸校验。Unplaced→暂存预览→合法放置、固定状态切换和仅状态更新均须保存到正确层。暂存区移动到静止槽或与同组目标重叠时，拖动预览及工具栏应显示同一冲突并保留原位置。边缘相接仍可提交。纯暂存旋转后撤销和重做，在移入 Core 后撤销一次应回到旋转后的槽位。最终丢弃恢复打开时的位置与朝向，关闭前清除 dirty。添加一个旋转的未放置宏、一个带保存位置的宏和标准单元占位，核对左右槽位、进入 Core 的预览、占位点击及两次提交。

验收逐项比较原版计划与 backend 计划的目标坐标、朝向、状态和拒绝原因，再以真实 GUI 执行代表性操作。已应用的状态读取 ECCDB；未提交的位置和显示槽由 backend staging 管理。每次提交后运行 UC-05a 的一致性检查。

### UC-05c 独立保存与 Studio 发布

从带压缩的旧 v3 打开后，在原生窗口另存并重开，检查宏位置、查询、可见范围、报告及帧关联。检查保存文件的 TOC 含权威几何，省去历史 Render 与 Overview 块。三域保存继续验证同卷原子发布。

独立保存与 workspace 宏发布已经接线。CXX 定向测试打开实际保存件并核对位移；Studio 服务测试覆盖三域编辑的提交数据，真实 Electron 主进程和 ECC CLI 的三域与 v3 回放核对了微移、保存、关闭、重开及工程状态。集中验收分别运行独立打开和 workspace 打开两组真实流程，记录 DB revision、staging revision 和 workspace revision。

| 场景 | 实际操作 | 期望结果 |
|---|---|---|
| 独立保存 | 移动／旋转／改状态，保存到新输出，关闭后以 `--eccdb <保存路径>` 重开 | ECCDB 原生文件恢复相同设计状态；重建 backend cache 后同样可见与可选 |
| 独立丢弃 | 给未放置宏提供带朝向的已保存位置，启动后微移、丢弃，再点 Reload | 启动和重载时已保存宏直接可选，丢弃恢复原位置，dirty 清除，预览与撤销历史按会话动作重置 |
| Workspace 保存 | 在 GUI 暂存编辑，经过 Studio 工程提交，再重新打开该阶段 | 工程 revision、宏参数／Tcl 与已发布产物符合现有发布契约，下游阶段按原流程失效。保存确认后，用原阶段文件重开时恢复工作区坐标，包含阶段文件里原本已摆放的宏。Pre Floorplan 起点使 Macro Placement 待跑，已发布 Macro Placement 起点使 Post Floorplan 待跑 |
| Workspace 冲突 | A、B 从相同 workspace revision 打开；A 保存后 B 提交旧 revision | B 收到 conflict 并保留可检查的暂存和前台画面。B 点 Sync，确认用最新发布覆盖草稿，等待 CXX 新会话替换。按 A 的已发布位置核对，再编辑并保存。发布文件无法打开或宏位置清单的 schema 无效时，显示错误并保留当前草稿。保持工程版本固定，再发起一次加载失败的 Sync，核对仍可以已采用的编号保存。另在后台打开期间点停止等待，确认迟到结果无法替换当前草稿。实际改动工程版本时应继续收到冲突；修正输入后重新同步，再保存。宿主定向回归通过，真实同窗口回放待验 |
| 命令重试 | 使用同一 command ID 重试同一保存 | 遵守现有工程幂等约束，结果一致且不会重复修改工程参数 |
| 保存失败 | 使输出位置不可写，或让工程提交返回失败 | 返回具体错误，dirty 和前台数据可恢复；旧已发布文件仍可打开，不出现成功提示 |
| 宿主失去响应 | 保存等待时请求关闭，点击 Stop waiting，再点击 Close without saving | 停止等待后仍显示本地草稿和未保存提示；确认关闭后工作区 revision 保持原值 |

Studio 通过 CLI 提交 `macro.placements` 和 `macro_location.tcl`。原生 DB 保存和工程发布分别留存证据。

| 服务输入 | 预期行为 |
| --- | --- |
| 仅有投影文件，没有 ECCDB | 提示重新生成阶段结果，不启动编辑窗口 |
| 旧逐图形命令 | 忽略，不改动工程 |
| Save 缺少原生摆放或 DBU 比例，坐标越界或实例重复 | 返回错误，不调用 CLI 导入 |
| Save 引用过期工程版本 | 不覆盖新结果，Sync 后再按新版本提交 |

### UC-05d 在独立快照中移动 Wire 线段或 Via

在编辑窗口选中普通或特殊网上一条 Wire 的线段或 Via。输入以 DBU 计的位移后，预览应显示新位置，原视口几何与 revision 保持原值。Apply 应使用预览捕获的源句柄及 revision，成功后刷新索引、选择与显示。再次点选应返回同一个源记录的新位置。固定、覆盖、过期及超出 DBU 范围的请求应显示原因并保留原值。

Discard 应恢复本次保存以来首次修改前的位置。Save 后在新进程打开独立快照，检查坐标、宽度、Via 朝向和阵列参数。Studio 的宏暂存发布只携带宏摆放数据，因此缺少独立布线保存目的地时界面提示条件，禁止提交这类平移。

## UC-07 Linux 发布入口

- 运行 `ecc chipview` 和 Studio DEF View，依次用 v3、三域、非标准命名的 Design 和只有旧投影的输出。核对前三种打开权威设计，最后一种提示重新生成。带报告 companion 时核对报告仍可定位。

从隔离安装资源目录启动普通窗口和 Replay，检查动态依赖解析到同目录 ECCDB 库、没有开发路径环境变量、实际三域打开和报告定位。打包后的 AppImage 还须核对文件名与完整性，确认 Studio 的阶段详情与宏编辑入口使用该 Viewer。macOS 和 Windows 按各平台的 SDK 和加载器另验。

Linux 已从 AppImage 工作区流程面板及 `pre_floorplan` 阶段详情打开预布局窗口。当前 Release AppImage 又通过实际 Replay 按钮打开 Replay 窗口，从综合帧切到 pre-floorplan frame 3，CXX trace 返回 749 个对象；关闭 Viewer 和两个桌面窗口后 AppImage 退出码为 0，旧 DB 构造 trace 为 0。该 AppImage 提取出的 Viewer 通过 CXX Session 做鼠标点选和 Replace/Add/Toggle/Clear 框选，截图均已目视复核，trace 为零。三域宏编辑保存重开和 Replay 综合到预布局切帧已通过视觉复核。原生目录选择对话框待复核。

发布验收需核对普通 Viewer 和 Probe 的生产依赖、启动 trace 及回退路径。Xvfb 使用同一个生产 Viewer 分别启动 GPU 与软件模式，回放同一视口的缩放、选中和高亮。冻结原版 Release 的构建与输入，供最终性能对照。

## UC-06 Offline Replay

- **现有工作流**：`replay/loader.rs` 消费 CXX 请求队列并准备帧，`replay/data.rs` 消费 CXX 历史会话返回的结构化对象批次并复用共享 checkpoint。恢复会话完成序列、校验来源以及取消状态后更新已恢复帧，`replay/prefetch.rs` 与 `replay/transport.rs` 提供预取、时间轴、播放控件及日志。冻结 v3 的 RCX、STA/Filler 时钟、时钟包、内嵌 DRC 和布局元数据已接入 CXX。冻结 v3 空 checkpoint 复用录制端 C++ 投影与对象键。legacy 共享 checkpoint 改由 CXX 只读兼容会话提供。普通 2D 画布从原生索引取得有序的视口几何，复用该批次生成静态和动画 mesh。
- **目标流程**：Rust 控制 step/play/pause/speed 和相机动画；backend 读取 catalog、校验 attempt 与来源，按 frame sequence 重建历史状态，管理预取、帧索引和分析 provider，按视口返回当前帧数据。历史上下文与可编辑工作设计分别持有。没有物理设计的 report-only／逻辑阶段返回对应能力与报告数据。
- **验收**：固定 catalog 和开始帧，回放播放/暂停、速度变化、前后步进及随机定位，检查当前帧、相机、日志和统计。制造缺帧和快速连续切帧，确认过期加载结果被丢弃。 定向测试已覆盖相同时间戳不同 sequence、最后一个 delta 后取消以及 rerun 导致 attempt 失效。已回放 TinyRocket 同阶段快速 End、Home、End 和回起点，并用合成 Placement 加归档 TinyRocket Routing 的组合输入跨阶段打开 LVS、定位和返回。已通过 Studio Replay 打开真实 ECC 综合和预布局录制。End 显示已提交的 Die、Core、Rows、五个 IO 和当前阶段日志，Home 返回综合且与初始图一致。现场布线录制及具体中间节点交互待联合验收。核对 2D/3D、Clock、DRC、STA 和 IR overlay 的 frame revision，保存关键帧截图及首次恢复、命中预取和切帧延迟。

### UC-06b 随机 seek、取消与帧身份

从带 Slot、Fill、Via 及实例 Pin 的共享 checkpoint 恢复帧。同源三域重开的对象键应相同，后续 delta 仍定位同一对象。检查 2D 多边形、3D 投影与前后切帧。

CXX 恢复入口已覆盖原版 JSON／gzip、anchor、平移和取消。使用包含 shared geometry、checkpoint、delta、同时间戳不同帧和 report-only 阶段的 catalog，固定 attempt 与文件清单并完成集中 GUI 验收。

1. 顺序播放到帧 F，记录 DB 对象／历史对象集合、几何、报告身份和统计。跳转到其他 checkpoint 后正向、反向 seek 回 F，结果签名一致。对同一处摆放、障碍和走线重叠区做缩放，重叠的先后顺序应保持一致。检验低比例隐藏轨道线、聚焦后恢复，以及路由观察仍由独立覆盖层显示。定向用例已验证参与绘制的对象集合和顺序，实际缩放画面待集中复核。
2. 对同时间戳的 F、F+1 分别 seek，界面与 backend 保留各自 frame sequence；historical key 映射稳定，不把两帧合并。
3. 延迟 F 的准备，再立即请求 G，确认 F 迟到后被丢弃。快速跨阶段 seek、关闭 3D 或切换动画参数后，提交结果属于最新请求；完整准备前继续展示有效前台帧。目标流程仍在运行时显示来源失效原因，清除旧成功布局与报告。对于结果预取命中，核对报告属于显示的同一个 sequence，几何和 3D 批次保持当前实例。
用同一 STA 录制分别提供拆开的 setup/hold 和已合并的角点报告。检查只生成一个角点片段、setup 优先、同类型按 slack 升序、等值保持原顺序，以及选中行仍定位原路径。相邻 Place 帧先核对只有尺寸、朝向、层及 master 一致的实例产生平移，暂停及继续后检查终点与捕获帧一致。对详细布线重迭代使用一份含改号及重复走线的录制，检查相同路线保留、新增重复项渐入、实际移除项消退，再核对倒放的两份帧状态。Filler 用对角布置输入核对显示顺序。

4. 播放并点选当前可见的运动对象，核对 2D 和 3D 共享选中身份。2D 从 CXX 空间树查询并按当前展示范围精排，3D 从该帧的 CXX 拾取数据查询最近射线命中。回放隐藏前方对象所在层、调整截层及暂停在渐入中间，核对前后对象命中与当前可见画面一致。定向用例核对不可见、未放置、int64 边界、3D 溢出合并项的选择行为、空预算及平行射线。预算恰好容纳全部可绘制对象时，Die 和未放置对象不会挤占精细槽位。侧向射线分别穿过截层以上和以下区域，核对仅下方仍绘制的部分可选。对大坐标录制检查切帧后相机和覆盖层采用同一局部坐标，放大后可定位精确对象。Xvfb 合成 Placement 已逐张复核 2D／3D 点击联动及 Escape 清除。路由阶段检查同一帧的分区、拥塞、热点随帧变化及两个视图一致，切换手动 metric 或隐藏覆盖后再切帧。3D 放大并平移到分区边缘，再旋转到视野跨过平面地平线的位置，核对视野内分区和当前层拥塞始终可见，帧统计不随视口变化。集中验收继续核对真实录制的帧身份和预取。
5. 触发 rerun 形成新 attempt，或以相同 attempt ID 重新发布不同 manifest，已打开窗口丢弃过期预取和分析结果。用未变更 attempt ID 和指针状态的原子替换，核对旧时间轴的 seek 被拒、旧几何和报告清空，重开后使用新帧。缺失或损坏帧返回错误和可用能力，report-only 阶段仍显示其报告。

记录 catalog/attempt/frame sequence、请求 generation、设计与报告身份、重建和关联耗时、内存峰值及当前快照的 DB 打开次数。相同帧的分析、RCX、时钟和 3D 查询复用 backend 已持有的上下文。

时钟比较在 floorplan、CTS 和 Filler 间顺序与反向 seek。核对 Net／Cell 层级、2D/3D 分支进度与冻结路由一致。只有拓扑的阶段应显示 sink 和 buffer 数量，arrival、skew 及直方图留空。用同名 buffer 跨时钟同时出现及多个有效 sink samples 的录制核对去重和样本顺序。

## UC-06a 打开分析结果并定位对象

- **目标流程**：backend 内的分析 provider 发现并读取 DRC、antenna、LVS、STA 或 IR/power map 数据，校验来源和所属阶段，关联设计对象并缓存空间／名称查询。Rust 传入当前选项或报告项，显示返回的详情、定位和覆盖层。
- **Studio DRC 来源**：从流程卡打开仅由旁置 `display.manifest` 发布报告的有效布局，点击落点并核对其层、Net 和坐标。移除报告后打开同一布局，核对侧栏提示未发布，平移、查询和点选仍可使用。另测只有统计、目录损坏以及修复后重载。服务定向已通过，实际窗口待集中回放。

- **已打开窗口的报告发布**：从 DRC 流程卡打开有 ECCDB、尚无 `display.manifest` 的步骤，再分别用三域和单文件 v3 直接打开重复该场景。保持 Viewer 打开，让 ECC 原子发布该报告目录，检查窗口刷新后出现类型统计和标记，并确认设计会话、画布选择和视口保留。再次发布不同报告后确认旧类型及定位被清除。移除 manifest 或报告时保留布局并显示加载诊断。来源签名编译和服务行为已有定向证据，真实窗口仍待集中回放。
- **验收**：同一报告中选择问题项或路径，在 2D/3D 及适用的 Replay frame 下检查图层、对象和视口范围。对缺失报告、空结果和 revision 不匹配单独回放。Replay 的局部违规矩形优先显示。无局部矩形时根据记录的实例或 Net 查找设计范围，无法解析的名称仍在结果中并计数。同源 TinyRocket 归档回放的实际 LVS 已核对 131 条 RoutingOpen、点击同一条、2D 聚焦、3D 高亮和 Home 清除。已有定向用例核对冻结功耗按记录顺序关联实例名和世界坐标，并验证 RCX 只出现在 RCX 阶段。普通与 Replay 的入口状态见 CV-04/CV-06。
- **普通 DRC Release GUI**：以 ECCDB 原生 `--eccdb` 与 `--drc-data/--drc-statis` 启动 Viewer。当前 schema 三域由原始 GCD `output.def` 和 ICsprout55 Tech/标准单元 LEF 导入，保留真实 die、rows、424 个实例、布线和网络，Viewer 的 Drawing Data 显示 9,742/9,742 shapes。CXX 读取来自同一 GCD DRC run 的 `violation_map.json` 转成标准 `drc.distribution` 的 15 条 finding 和对应 CSV 统计。侧栏显示 15/15、`metal_short` 和 `met1: 15`。双击标记弹出类型、层、bbox `(13032,29920)-(14377,29932)` 和 Nets `obs, VDD`。None 变为 0/15 并清空 finding overlay，All 恢复 15/15；隐藏 MET1 后路由几何被过滤，稳定帧 primitive 从 9,741 变为 9,597，报告总数仍为 15/15；恢复 MET1 后路由几何回到 9,741。Xvfb 截图经目视检查，legacy DB trace 为零。`drc.distribution`/CSV 仍是临时转换输入，同一报告的 Studio 流程卡回放见下文。LEF 只在临时副本中移除不相关的 DefaultTaper 规则并补入缺失 site 声明，DEF 和 finding 坐标未改写。
- **ECC CLI DRC step 正常入口**：ECC `chipview` 命令读取临时 workspace 的 flow ledger，选择 `drc_ecc/output/design.edb`，并自动附上该步骤的 `feature/drc.step.json`、`analysis/drc_statis.csv` 和 map root。命令启动 Release Viewer 后，Xvfb 鼠标回放验证 finding 点击详情、None/All 和 MET1 显隐。输入设计及 finding 来自同一归档 GCD DRC run，report/CSV 使用 provider schema 的临时转换版本。该项验证 ECC CLI 阶段选择和正式启动参数。
- **Studio Electron DRC 流程卡**。用 ECC 原有快照提交器为临时验收工程发布包含 `03_drc_ecc` 的 schema 7 快照。Studio AppImage 的 `Open DRC layout` 直接启动 Release Viewer。进程参数证实 Service 同时传入 Tech/Library/Design 三域、当前步骤的 `drc.step.json` 和 `drc_statis.csv`。Xvfb 截图确认 GCD 布线和 15 条 `metal_short`，点击 None 后显示 0/15，点击 All 恢复 15/15。旧 DB trace 0 行。本次输入为归档 GCD 结果经临时转换，报告发布器及它的换版流程仍待验。
- **普通窗口报告重载**。保持 GCD 三域路径，替换同路径 DRC 报告和统计文件，点击 Reload，从原来的 15 条违规切换为 1 条。再损坏 JSON，检查显示解析错误、只保留 CSV 统计。恢复原文件并重载后回到 15 条，旧详情已经关闭。LVS 用两个报告各含一个不同 Net 的 fixture 回放。先点 Focus，替换报告并重载，检查相机保持、新组未选中且无误高亮。

- **Clock-tree 布局接线**：clock sidecar 继续提供逻辑节点/时序。选节点时其父/子 Net 及 instance/pin 几何句柄和 focus bounds 从当前 CXX session 查询。native canvas 保持父/子颜色，活动 highlight 切 exact viewport batch。历史 clock sidecar 由普通窗口和 Replay 通过同一 CXX 接口加载。GCD20 CTS 归档已对照旧读取器逐表一致，越界 owner 被拒绝。全量 UI E2E 继续用同源布局与时钟归档验收。

### UC-06c STA、报告和地图关联

在实际 iRT 录制和带跨层 EM 标记的录制里，暂停并旋转、平移 3D 相机，让不同层分别移入、移出窗口。检查画面边缘热点仍显示脉冲，未知层按既有标高显示，接近地平线时可见结果连续。确认单选报告仍定位同一几何。


对照一个同时含 inline 报告、冻结报告与功耗的录制，分别破坏单一资产、功耗名称表和冻结报告目录。检查面板显示来源错误，可用报告继续显示数值和定位。损坏名称表仍可查看功耗格网。核心帧的失败继续按切帧用例检查。


普通地图目录和 Replay 时间轴从 CXX 取得冻结 display 的标签、类型与记录数。选中报告或地图后再解码记录。用有效索引和损坏记录的资产验证目录仍可生成，选中时才显示记录错误。索引末端不符合容器范围时，在目录阶段报告来源错误。

从 Studio 阶段打开非标准文件名的三域 Design，并带显式 geometry companion。旁置 `display.manifest` 中独有的数据集仍可选择，重复键使用 companion。STA 同样读取当前会话的旁置目录。Replay 回放只读取登记的冻结报告。该场景与主窗口重载一起集中复核。

普通窗口用报告阶段和设计会话关联数据，检查编辑后迟到的 DRC、天线或 LVS 结果不会画到新几何。Replay 使用清单登记的三域文件恢复 checkpoint。缺少登记文件或文件大小不符时报告来源错误。三域已有定向回归，真实 GUI 待集中验收。

Replay 的 DRC 扫描使用冻结层目录核对物理层。用分别写成层名、大小写变体、整数 ID 和带前导零的数字字符串的报告和几何验证标记与布线出现在同一层。没有可识别层的报告项可在 2D 显示，3D 跳过该项。2D 平移时只返回与视口相交的标记，触及边界的标记保留。3D 转动相机时验证每个物理层分别按该层标记平面取可见矩形，并覆盖相机地平线处的回退。点选单项后保持该报告条目的所有可见矩形。分别加载带局部违规框与只有网名的旧录制，验证前者使用局部框，后者从同一批已解析 Net 几何取得画布标记和取景范围。记录前向扫描、反向拖动和结束后恢复的截图。对同一 DRC 阶段分别使用有明细的冻结 display、仅计数的 display 和仅内嵌 DRC 的归档。核对时间轴条目、完成帧的报告来源、条数，以及点击条目后的实际选中。

在实际 iRT 录制从全局拥塞跳到详细布线迭代，核对前者的容量及堵塞格、后者的真实分区和该轮 dirty 区域，完成帧退出观察层。ISPD18 sample3 Debug 回放已验证时间轴精确跳转、Capacity 跨帧保留、分区与热点显隐和完成帧清理。真实 ECC CLI 已生成九帧录制，打包 Studio 的 Replay 按钮打开同一工作区。Xvfb 在真实窗口点选全局和详细布线，截图显示 Metal1 拥塞与详细布线分区，End／Home 切换后结果面板和画布随帧变化。正式旧新对照待验。STA 点击绕行路径时将完整信号支路和 cell arc 定位范围纳入视图。EM 分别选择金属层和 Cut 层记录，核对 3D 高度与记录层相符，未知层保留平面诊断。

普通窗口从当前几何 epoch 加载报告。加载期间修改实际摆放后，拒绝旧版任务并提示报告过期。已显示的 DRC、天线、LVS 保留报告统计，定位矩形和选中行随几何变更清除，重新打开分析对应的布局或重跑分析可恢复。另用相同报告及未改动布局确认普通重载。

后端接线按下表推进。以下每项通过普通视图及适用 Replay 阶段的真实 GUI 操作复核。

| 场景 | 操作与期望结果 | 原版算法入口 |
|---|---|---|
| STA 报告 | 依次打开两种来源，切换 corner、setup/hold、violations-only，核对默认最紧 slack、有界 stage、损坏文件和部分成功。Replay 同一冻结报告保留原始 stage 与类型顺序 | `timing.rs`、`chip-view-backend/cpp/timing_report.cpp` |
| IR JSON 来源 | 打开旧 IR JSON，选各层及全层，比较原始电压、mV 峰值和公共色阶。超出 DBU 范围的点报告错误。已有 backend 与 Viewer 定向用例覆盖，真实报告和最终 GUI 待复验 | `chip-view-backend/src/ir_drop.rs`、`chip-view-backend/cpp/ir_drop.cpp` |
| EM 求解结果 | 用同源水平、垂直 segment 和 bbox 在普通地图及 Replay 定位。检查格网保留求解值、范围、顺序，缺值不参与色阶。普通格网的定向测试已通过。后续用真实报告检查 2D/3D 动画的空间身份 | `chip-view-backend/cpp/map_grid.cpp`、`geometry_maps.rs` |
| RCX 格网 | 打开同一 Net 的直接名称和转义别名，确认两条记录共享同一个 Net 几何并保留各自电容值，缺失 Net 及缺值不参与格网范围。定向用例已通过，真实 SPEF、corner 切换与 Replay 联验待完成 | `BackendSession::read_rcx_map`、`replay/rcx.rs` |
| STA 分叉与跨层 | 选择同一含分叉、实际 Via、多层走线的 source–sink 路径；普通视图和 Replay 返回相同的真实连接支路与层。将一条捷径布线放在与端点同 XY 的另一层，确认端点只吸附到实际 PORT 层。增加相交但未连通的层及断路，分别排除误连接并报告缺失 | `timing_route.rs`、`app/analysis/timing.rs` |
| STA 名称与别名 | 选择层级 Pin、IO Pin、缺失 endpoint 及有歧义 SPEF 别名；正确映射唯一对象，缺失与歧义显式显示 | `timing_route::Resolver`、`replay/rcx.rs` |
| DRC／天线 | 切换类别、层与 viewport，选 finding 定位；集合、统计、位置和所属阶段与原版一致。后端 fixture 已覆盖报告数高于落点数、边界相交、畸形 bbox 和输入错误后回退。用 Studio 分别打开仅统计、统计与 display 并存和 v3 内嵌的 DRC 阶段。查看计数，点击已有落点，核对仅统计提示与损坏路径 | `app/analysis/analysis_overlays.rs`、`chip-view-backend/tests/findings.rs` |
| LVS 故障组 | 点击组并展开明细。单组 Focus 使用 CXX 组范围，Show All 使用全报告范围。视口查询只返回与当前窗口相交的报告矩形，空范围禁用 Focus。定向测试覆盖分组、裁剪、损坏 display 和逐条 Replay 记录。TinyRocket 实际窗口验证 Show All 和无范围时禁用 Focus，单组 Focus 与 Replay 展示待完整联验 | `app/analysis/lvs.rs`、`chip-view-backend/cpp/lvs.cpp` |
| IR 数值 | 输入已知 solver 节点，检查 V→mV、边界 sample、分层和全层最大值、稀疏空值和 tooltip；取值与原始节点／原版聚合一致。普通地图和 Replay 以 CXX 处理相同的 IR 样本或已聚合的 display cell | `ir_drop.rs`、`geometry_maps.rs` |
| Map 与峰值 | 普通窗口切换 total/leakage，对照 NaN 空格及功耗图例。包含未匹配计数的 iPW 报告显示缺少地图位置的实例数。移动宏后清理旧功耗叠图，重新选择旧报告时检查 CXX 布局 epoch。按类别排序列出历史 CSV，layout 缺失时普通窗口禁用该项，Replay 保留有 layout 的候选。同时提供同键归档和工作区冻结地图，检查单位及工作区优先级。先在 total 和 leakage 间切换，从两份清单移除 leakage 并保留其文件，再点 Reload 和按 Space，确认图例及热区继续显示 total。Replay 结束后切换冻结地图，再用只有 CSV 的录制确认 fallback。两种输入均检查 2D/3D 同步改变热区与色阶。额外放入一个损坏的 IR 网络，核对该视图有错误且画布保持正常亮度，继续切换到其他网络。分层 IR 在 VDD 和 VSS 中分别选择 M1，检查选中层峰值及该电源网的共同色阶。悬停有限值和 NaN 空格，核对世界坐标、行列与数值。查询稀疏、转轴和非规则矩形数据，用 N／Shift+N 连续跳转峰值或冷点。核对现有 7×7 邻域和空间抑制的结果、定位 bbox 及图层切换后的来源 | `geometry_maps.rs`、`map_data.rs` |
| 时钟树 | 从 CXX 邻接和统计展示根、父子、路径和子树，搜索保留祖先；缺叶子时序时 arrival/skew 保持 unknown，topology-only 阶段不提前显示后续阶段结果。使用同一布局的 IN、U0/A、OUT 验证树到布局、布局到另一时钟及关图清理。用 TinyRocket 的真实 CTS 布局与从它提取的时钟表，折叠并定位至时钟缓冲器端口。未布线网用已放置端口确定定位范围 | `clock_tree/graph.rs`、`clock_tree/layout.rs`、`replay/clock_evolution.rs` Replay 完成帧打开 Views、折叠并居中时钟树，选中缓冲器并核对布局视口和高亮。 |
| 来源变化 | 替换报告、编辑会话几何或 rerun attempt，再加载旧结果 | `AnalysisPaths`、`replay/analysis_data.rs`、`Recording::check_current` 校验来源；返回 stale/unavailable，界面可识别失败来源 |

普通 STA 与 Replay 已共享 CXX 连接图和分支搜索，端点分别按 Viewer 范围和 Replay Pin 图形吸附。跨层 fixture 以真实 Via identity 和金属接触作真值。旧对照入口保留 Via 类别兼容规则。报告解析、聚合与图算法放 backend；ECCDB 提供对象、连接、原始几何和单位。面板布局、文字测量、相机与着色控件由 Rust 处理。

### Replay 常规 2D 电源和 LVS 定位

打开 TinyRocket 同源物理录制，检查远景的电源条带与密集信号线。按 End 到完成帧，鼠标进入 Views 的 LVS RoutingOpen，选中第三项并查看画布高亮。点击 Show full layout，再用 Home 返回起始帧。查看 131 条结果、粉色定位和 0→2→0 帧 trace。

### Replay IR 揭幕、定位和网络切换

用有空洞及至少两层的实际 EMIR 录像暂停在半程，平移和缩放让未揭幕单元以及峰值先后进入画面。检查改变视口时已揭幕的全网顺序保持一致，峰值随着进度和视口出现。切换网络、单层和全层，复核色阶、真实 mV、交叉淡入及 3D 底平面的对应结果。

### Replay 热图视口与切图

播放至放置结果，选择含多格的热图。在 2D 缩放和平移以进出图边，再旋转 3D 到俯视与近地平线。检查映射范围、边界单元、切图渐变与同一位置的色阶。重复切图后检查历史帧和当前地图的发布状态。

## UC-07 记录和复现性能

- **主流程**：headless Rust Viewer 按固定命令 trace 运行 open、viewport、LOD、hit-test、edit、Replay；backend 输出 stage timing/count/cache 统计；harness 与旧版对照并检查语义签名。
- **验收**：同源小设计和完整 routed test10 分开记录，正式旧版和新版入口各运行至少五轮。记录中位数、p95、RSS、批次尺寸和语义检查。归档恢复、混合入口首帧和正式入口交互分别出表。关键 GUI 场景通过 XTest 实际输入，并保存无标题栏运行截图供视觉复核。

### UC-07a 正式入口、缓存删除与性能分段

旧入口与新入口使用同源输入，分别记录冷进程、冷文件缓存和 backend cache 状态。当前 AppImage Viewer 的正式 `--eccdb` 入口已与旧 Release 完成 routed test10 的首屏、远景平移和 RSS 五组配对，旧用无压缩 v3，新用三域，OS 页缓存未清。其余测量继续按以下步骤执行。

1. 先检查源码、锁文件、全 feature 依赖图和包内动态库。启动正常 Viewer，核对原生打开、索引、LOD 和按范围返回的几何。旧库事件写入器随 crate 删除，空日志不能单独作为验收证据。新入口的普通打开、重载、3D、STA、RCX、时钟和 Replay 查询均消费对应 backend session。
2. 对相同 trace 测量 DB 读取与恢复、backend 准备、首个有效几何帧、冷热 viewport、搜索、点选／框选、编辑至刷新、保存重开和 Replay seek。记录 CPU/wall、p50/p95、RSS、候选数、返回数、cache hit/miss 与 CXX marshal。
3. 删除该输入的可重建 backend cache，保留核心 DB 与原始报告。重新打开后全部几何、选择、报告定位和帧签名相同，重建耗时另计。
4. 核心 DB 的打开／保存测试检查未启动 render／LOD 构建。三域 native、旧 v3 和各压缩配置分别出表，避免把不同工作量的归档时间合并。

现有 `native_backend_interaction_e2e.py` 支持 main-app 混合入口以及搜索、网格、诊断、框选和远缩放参数，可复用真实输入机制。新增编辑、六类搜索、3D、分析和 Replay 操作需要扩展 harness，归档无标题栏截图并逐张视觉审查。实验所需依赖通过国内镜像获取并记录来源。

Replay 交互回放同时记录旧 Rust DB 的打开、构造、查询和索引构建。运行一次显式 legacy Probe 可验证探针，再用默认正式构建验证四类计数均为零。

### UC-07b Probe 目录与冷抽样

以同一窗口分别查询一颗 Via 的上层金属、cut 层、下层金属和无关层。前三次共享同一源句柄，多层查询不重复计同一 Via。无关层可保留宽相候选统计。窗口仅碰到某层伸出的 Via 外沿时，引用仍按整颗 Via 的候选范围和层归属判断，绘制和拾取则用实际层的图形。


用同一三域输入分别经目录和带权威文件的 companion manifest 打开 Probe，核对 Site 对称轴、Master 的 SITE 引用、固定 Via 的层序和默认标志。已通过两个入口的 fixture 验证。test10 v3 Release 报告了 67 个技术 Via 和 12 个设计 Via，其中设计 Via `M4_M3_1` 有 8 行 4 列和规则 `M4_M3`。复核物理层冷抽样的命中数、近似标志及已建树数量。 核对两种入口报告相同的三域 schema；通过 companion 入口检查历史 delta 条数和最大 sequence 的记录，另外检查原生摆放历史。精确视口和 viewport bench 应报告一致的空间候选数。物理层冷抽样核对命中不超过实际检查记录数，检查记录数不超过 4096。补充的断言待集中执行。正式 GUI 分阶段验收继续按 UC-07a 执行。

## 源码与后续实施核对

下表 ChipViewer 路径以 `ecos-studio/ecos/chip-viewer` 为根，Studio 工程提交行使用从 `eda` 目录起的完整仓库相对路径。原版事实按 `2f1a33fc` 的 `git show` 复核，工作树状态另记。

| 核对内容 | 源码或现有测试 |
|---|---|
| CXX 已有能力与缺失字段 | `crates/chip-view-backend/cpp/chip_view_backend.h`、`src/bridge.rs` |
| Pin、Grid、连接、框选和引导线 | `crates/chip-view-backend/tests/native_session.rs` 中的 `native_pin_highlights_transform_ports_and_vias_in_all_def_orientations`、`native_grid_catalog_exports_parameterized_tracks_and_gcells`、`selection_connectivity_queries_only_the_selected_owner`、`marquee_reports_visible_exact_handles_and_truncation`、`native_unrouted_guides_use_connected_placed_ports` |
| 生产入口和重载 | `apps/chip-viewer-native/src/app.rs`、`app/session/snapshot_reload.rs` |
| 原版宏选择和操作 | `apps/chip-viewer-native/src/macros/macro_interaction.rs`、`macro_ops.rs`、`macro_staging.rs` |
| Replay 语义 fixture | `apps/chip-viewer-native/src/replay/shared_geometry_tests.rs`、`shared_scene_tests.rs`、`playback_tests.rs`、`clock_tests.rs` |
| STA 与 IR 语义验证 | `apps/chip-viewer-native/src/replay/timing_validation.rs`、`ir_validation.rs` |
| Studio 工程提交 | `ecos-studio/ecos/gui/apps/desktop-electron/electron/services/chipViewerService.ts` 与 `ecos-studio/ecc/chipcompiler/cli/command_handlers/macro.py` |

本次新增用例尚无运行结果。后续实现按用例建立测试、生产接线和 headless 三项证据，并在相应日期 daily 中记录版本、配置、结果、耗时／RSS、失败原因、修复和剩余事项。

## UC-08 平台恢复、窗口关闭与纯展示操作

- 启用标尺，右键开始，随后用鼠标靠近高倍视图已显示的 Pin 或 OBS 矩形边，再左键确认量测点。切换物理层、Pin/OBS 类别、缩放和视口，核对已经隐藏的边和上一个视口的细节不参与吸附。概览中核对当前地图选区仍可吸附。检查微米／DBU 切换和 Escape 清空。

- 用同源设计经 GPU、software、egui-only 入口分别打开，记录实际运行模式、驱动及首个有效批次。强制可恢复的设备或窗口错误时，检查原 CLI 意图保留、安全模式重试和错误反馈；可用环境下验证 X11/Wayland 回退。
- 在同一批次内切换距离单位、滚动详情表、显示/隐藏图例或暂停播放，检查视觉与交互，记录原生查询次数。这些动作单独发生时应能直接消费已准备数据；同时发生重载、视口或可见性变化时单独记录对应请求。
- 在 dirty 编辑窗口分别执行 Save、Discard、取消关闭、等待 host、停止等待，以及 host 无法响应时的恢复操作。断言窗口与草稿状态、命令 ID、操作结果和工程 revision 一致，错误不能显示为已发布。
- 使用原版 `app/tests/general.rs` 与 `coordinate_rulers.rs` 的状态、格式和变换断言；跨进程和图形反馈用原版 interaction/static/clock-tree headless 工具与 native harness 回放。记录屏幕帧、真实输入、当时相机位置及几何 revision，以区分上次相机的临时像素和本次有效内容。

### 2026-12-12 平移和放弃

预览只读，实际平移后原位置查询失效，放弃使用相同源句柄提交反向位移。固定线、覆盖线、过期版本和阵列落点越界应拒绝。Rust wire_edit 已验证上述路径及普通网和 PDN 保存重开。
