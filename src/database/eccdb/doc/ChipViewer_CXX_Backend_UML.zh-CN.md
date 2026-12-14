# ChipViewer CXX Backend UML

## 工程编辑的两个交互阶段

```mermaid
sequenceDiagram
    actor User as 用户
    participant UI as Rust Viewer
    participant Native as CXX + ECCDB
    participant Host as Studio
    participant CLI as ECC
    User->>UI: 拖动或批量调整宏
    UI->>Native: 按 revision 预览并整组提交
    Native-->>UI: 更新后的 revision 或拒绝原因
    User->>UI: 保存工程
    UI->>Host: control-save + 宏清单 + DBU + 已采用同步编号
    Host->>CLI: 按工程版本导入 TCL
    CLI-->>Host: 新版本或冲突
    Host-->>UI: 控制结果
    Note over UI,Host: 成功才清除脏状态。同步候选须在加载成功后采用
```

## 2026-12-12 编辑手势

```mermaid
sequenceDiagram
    actor User as 用户
    participant UI as Rust 画布
    participant CXX as CXX 会话
    participant DB as ECCDB
    User->>UI: 按下并移动
    UI->>CXX: 拾取可见源并记录当前版本
    loop 按住鼠标移动
        UI->>CXX: 相对按下点的总位移
        CXX-->>UI: 宏组或单条布线的候选边界和错误
        UI-->>User: 绘制预览
    end
    alt 取消、非法落位或版本失效
        UI-->>User: 撤掉预览，保持设计
    else 松开左键
        UI->>CXX: 核对最后位移、源和版本
        CXX->>DB: 写入一批宏或单条布线
        CXX-->>UI: 更新版本与几何代数
        UI-->>User: 刷新高亮，允许保存或放弃
    end
```

## 2026-12-12 截层与拾取

```mermaid
flowchart LR
  R[可见层与当前 Z-Cut] --> V[普通窗口或 Replay]
  V --> G[WGSL 顶点阶段]
  V --> P[构造拾取包围盒]
  G --> D["底面高于截面则剔除，否则顶面取 min(z1, cut)"]
  P --> Q["以相同范围求最近射线交点"]
  D --> W[窗口可见截面]
  Q --> S[选择详情与高亮]
```

普通窗口百分比与 Replay 裁切控件各自换算为设计高度。

## 当前完整设计的持有与编辑（2026-12-12）

```mermaid
flowchart TD
  Text["LEF/DEF 或三文件"] --> D["Database::open"]
  D -->|takeSession| S["ChipSession"]
  V["BinaryV3Archive::load"] --> S
  B["CXX Session::Impl"] -->|唯一持有| S
  B --> F["SnapshotFormat 选择写出方式"]
  S --> R["三域 Store 与 DatabaseContext"]
  S --> H["层次和分析包"]
  E["Electron 校验文件头并启动"] --> UI["Rust Viewer"]
  UI -->|选择和预期版本| B
  B -->|previewTranslation / translateRoutes| RS["RoutingService"]
  RS -->|整批检查后写入并通知| R
  B --> C["按版本失效的投影、LOD 和缓存"]
  S -.事务按域克隆.-> T["独立 ChipSession"]
```

三文件加载和文本导入移交同一个会话。事务克隆才创建独立副本，按域往返原生载荷并复制层次与分析包。Studio 正常打开无需克隆。

本文件给出核心用例图、所有权和 session/缓存时序。2026-12-07 审计基线为 ECCDB `4b600f87e`、Studio `2f1a33fc` 加当前工作树。普通主窗口权威输入现创建 CXX session，Viewer 与 Probe 已删除旧库。带“当前”的图描述已接入的路径，带“目标”的图定义后续实现合同。目标图中的操作名称描述能力，实际 CXX 方法与 DTO 尚待实现。

## 用例图

```mermaid
flowchart LR
  User((Chip Designer))
  Studio((Ecos Studio))
  Viewer[ChipViewer Rust UI]
  Backend[ChipViewer C++ Backend]
  DB[ECCDB Core]
  Sidecar[DRC / STA / LVS / IR / Replay Sources]
  User --> Viewer
  Studio --> Viewer
  Viewer -->|open/query/select/edit/replay| Backend
  Backend -->|native stores/services| DB
  Backend -->|load and associate reports| Sidecar
  Backend -->|render batches and panel data| Viewer
  Studio -->|workspace publish/revision| Backend
```

上图为目标依赖。报告模型、几何关联和视图计算归 backend，Rust 根据返回的数据展示分析面板。ECCDB 提供原始设计数据和原生修改接口。

当前运行状态：普通权威 `--manifest`、`--eccdb`、三域和 LEF/DEF 启动及重载创建 CXX 会话。viewport/overview/render/hit-test 和多种搜索/选择消费者在主窗口已调用 CXX，并经小设计、test10 Xvfb 回放验证。普通 Canvas 的 primary、area IDs 和 Replace/Add/Toggle/Clear 现由 CXX Session 保存并返回，Rust 保留拖框预览和显示快照。当前 Release AppImage 正常打开工作区 Viewer 和 Replay，旧 DB trace 均为零。test10 全 bounds primitive geometry/category signature 为 984,013 条旧／新完全匹配；这项签名不表示当前 LOD 像素相同。test10 已统一用芯片轮廓像素检测首屏及拖动。旧版拖动切换 exact，新版持续使用 CXX Overview。远景 CXX 概览批次按层 ID 提供占用与计数，Rust 按该顺序合成全部可见层。test10 的配色已复核，LOD 纹理仍有差异，其他操作继续按主计划验收。

Instance 搜索使用 native instance catalog。Net 搜索使用 ECCDB 原生 regular/special net wire traversal 和特殊网非 Via standalone rectangle/polygon 几何，返回 compact ShapeHandle IDs。`MID` 的真实 UI XTest trace 返回 1 match、ID `1152921564736389120`、bounds `[1900,450,2100,550]`；bounds 与 viewport 相交，关闭旧 Selection popup 并清除旧选择后截图确认 Net Segment 橙色高亮。Pin 搜索已有 block/IO pin 部分实现，`IN` 的 XTest trace 返回 block-pin ID `1` 和 connected Segment ID `1152921556146454528`，session refs 和 UI 搜索高亮截图已复核；实例 Pin `U0/A` 已验证按需高亮和自动聚焦，完整 Pin parity 待验。All、Bus、Group 均由原生 worker 调用 CXX session；Bus 通过兼容 v3 hierarchy 和显式成员 companion 的 Release GUI 返回 6 个成员几何 ID，All 同表达式返回 4 个 Net geometry ID，Group `pair` 返回 4 个实例、Halo 和 Region ID。三种模式的 Locate 和高亮均已通过 Release GUI 截图复核，legacy DB trace 为零。统一旧新 parity、Net 自动 Locate、test10 特殊网 bounds/parity、隐藏类别清除仍待验证。普通 3D、宏编辑、部分分析和 Replay 冻结快照已有原生调用，兼容输入和完整交互待验。

## 目标所有权与版本

```mermaid
flowchart TB
  UI[Rust UI\ninput, camera, panels, fonts, GPU resources]
  BE[C++ Backend Session\nrequest generation and selection state]
  DB[ECCDB\nauthoritative Tech, Library, Design]
  Projection[Projection and Spatial Query\nVia, pin, wire, hit-test, search]
  Cache[Backend Cache\nLOD, render batches, statistics]
  Edit[Backend Edit Session\npreview, ordered selection, undo and redo]
  Analysis[Backend Analysis and Replay\nreports, historical frames, prefetch]
  Files[Backend Cache Archive\nsource publication and algorithm version]
  Host[Studio Integration\nworkspace lock, revision and publication]
  UI -->|bounded operation requests| BE
  BE --> DB
  BE --> Projection
  BE --> Cache
  BE --> Edit
  BE --> Analysis
  DB -->|DatabaseChange and revision| BE
  Projection -->|derived data| Cache
  Cache --> Files
  Edit -->|native mutation services| DB
  BE -->|project commit request| Host
  BE -->|batches, details and progress| UI
```

DB 内的 Library PORT/OBS、IO Pin、显式 Patch/Rect/Polygon 和 Via 定义属于源几何。Backend 从这些数据生成实例坐标下的端口、线段轮廓和 Via 各层投影。普通实例 Pin 由 `PinProjection` 构造矩形、多边形和 Via 来源；普通路由由 `geometry_projection` 生成 exact batch 并做精确 hit-test。ECCDB 只提供权威存储和通用空间候选索引。[现有 CXX Session](../../../../../ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/chip_view_backend.cpp) · [DesignStore](../storage/design/DesignStore.h)

默认窗口的准备态与已加载态都通过 CXX session 持有设计。成功完成重载后才替换 session 和对应 generation。单测同样使用原生夹具。

| 标识或版本 | 维护方 | 用途和失效范围 |
|---|---|---|
| DB 对象 ID | ECCDB | 指向持有它的数据库对象，删除或换库后重新校验 |
| DB revision | ECCDB context | 原生修改后递增，供查询、编辑和派生数据校验 |
| Session generation | Backend | 每次换库或重载时生成，与投影句柄一起传递，拒绝旧会话引用 |
| Request generation | Backend | 搜索、查询、seek 请求更新时递增，只有最新请求可发布 |
| Staging revision | Backend 编辑会话 | 标识当前预览或待发布编辑，驱动 dirty 和撤销历史 |
| Workspace revision | Studio 工程层 | 参数和已发布产物的版本，保存时校验预期值 |
| Replay 文件清单 | ECC 发布端与 backend | 登记快照和侧车文件及大小。三域布局含 Tech、Library、Design |
| Replay attempt、发布身份和 frame sequence | Backend Replay 会话 | 同一 attempt 重发时拒绝旧时间轴及查询缓存，同时间戳仍按帧序号区分 |
| Cache 来源与格式版本 | Backend | 持久缓存绑定设计发布代次、cache schema 和算法版本，打开后再绑定运行时 session/revision |

DB 的 `DatabaseChange` 在同步回调期间借用变更 ID 数组。Backend 需要在回调内消费或复制影响信息，不能在后台保存该 span。当前 `notifyAfter` 会先增加 context revision 再通知观察者。Tech/Library 在一个 session 内按固定依赖处理，更换时整体更换 session。[DatabaseContext](../service/context/DatabaseContext.h) · [变更通知实现](../service/context/DatabaseContext.cpp)

## 原生 DEF 版本与诊断

DEF 导入时，ECCDB 从 SI2 回调保存版本。普通 Viewer Diagnostics 和 Probe 通过 CXX 读取设计版本；保存后的三域与 v3 重开时，同一字段从权威归档恢复。

## 当前原生 Floorplan 网格

Studio DEF View 运行 ECC 生成设计，由 Electron 读取产物目录并把权威路径交给原生启动流程。ECC CLI 直接执行同类发现与分域校验，随后启动 CXX Viewer。

### Studio 普通阶段启动

```mermaid
sequenceDiagram
    actor User as Studio 用户
    participant Host as Electron ChipViewerService
    participant Viewer as Rust Viewer
    participant Backend as CXX Backend
    User->>Host: 查看阶段或打开宏编辑
    Host->>Host: 定位并预检 v3 或三域 ECCDB
    alt 缺权威设计
        Host-->>User: 提示重新生成本阶段产物
    else 预检通过
        Host->>Viewer: 权威路径及可用报告附件
        Viewer->>Backend: 创建原生会话
        Backend-->>Viewer: 设计目录和视口查询入口
    end
```

宏编辑 Sync 在运行中的窗口复用 Electron 的产物预检，由 CXX 准备替换会话。

普通标尺的 Rust 画布从当前相机读取锚点和指针，将可用精细视口、Pin／OBS 投影和地图选择范围发送给 CXX。后端查询当前 ECCDB 邻域并返回一个最近 DBU 吸附点；Rust 提交或显示当前量测。

```mermaid
sequenceDiagram
  participant UI as Rust Viewer
  participant BE as CXX Backend Session
  participant DB as ECCDB Floorplan and Tech
  UI->>BE: open or reload session
  BE->>DB: query TRACKS, GCELLGRID and layer names
  BE-->>UI: grid definitions and design summary
  UI->>UI: cache definitions for layer controls and diagnostics
  UI->>UI: choose grids by zoom, category and layer visibility
  UI->>BE: query_grid_lines(viewport, grid source IDs)
  BE->>DB: read definitions and design bounds
  BE-->>UI: clipped DBU line segments with grid source IDs
  UI->>UI: transform endpoints and apply stroke styles
```

```mermaid
sequenceDiagram
  actor User
  participant UI as Rust Viewer
  participant BE as CXX Backend Session
  participant DB as ECCDB Design and Tech
  User->>UI: open Diagnostics
  UI->>BE: read design diagnostics
  opt first request in this session
    BE->>DB: read identity, grid, groups and terminal connections
    BE->>BE: cache aggregate counts
  end
  BE-->>UI: diagnostics fields
  UI-->>User: display details and Viewer resource statistics
```

无头回放在原生帧 trace 检查当前弹窗和视口，在 PNG 中复核显示值。重载创建新会话及其缓存。

```mermaid
sequenceDiagram
  participant UI as Rust Viewer
  participant V3 as Legacy v3 snapshot
  participant BE as CXX Backend Session
  UI->>V3: open and validate legacy CSR
  UI->>BE: open native domains
  UI->>BE: query viewport or Diagnostics
  opt first legacy connectivity query
    UI->>V3: request connectivity metadata
    V3->>V3: expand and cache endpoint records
    V3-->>UI: legacy endpoint view
  end
```

默认 Viewer 与 Probe 只链接设计会话的 CXX bridge。普通 GPU 与软件呈现共享图中的 backend 请求。旧版对照的查询与绘制通过独立构建配置启用。

## 当前视口查询和高亮时序

```mermaid
sequenceDiagram
  actor User
  participant UI as Rust Viewer
  participant BE as CXX Backend Session
  participant DB as ECCDB Netlist
  User->>UI: click canvas
  UI->>BE: hit-test visible geometry
  BE-->>UI: entity handle
  UI->>BE: apply_canvas_selection(Primary)
  BE->>BE: store primary ID and current revision
  UI->>BE: entity detail and bounded connectivity
  BE->>DB: resolve selected Net, Instance or Pin connections
  BE-->>UI: total and up to six endpoint records
  UI-->>User: highlight and show Selection
  User->>UI: click a connection row
  UI->>UI: toggle Net ID and accent matching exact primitives
  User->>UI: Escape
  UI->>BE: clear_canvas_selection()
  BE-->>UI: empty selection and revision
  UI->>UI: clear connected Net
  User->>UI: activate Box select, then drag and release
  UI->>UI: draw the rectangle while dragging
  UI->>BE: marquee area, layers, categories and limit
  BE->>DB: spatial candidates and exact intersection
  BE-->>UI: handles and truncation flag
  UI->>BE: apply_canvas_selection(Replace/Add/Toggle)
  BE->>BE: update ordered area IDs and selection revision
  BE-->>UI: primary ID, area IDs, truncation and revision
  UI->>UI: paint selected geometry and update Selection panel
```

打开原生 2D 画布时，Rust 读取 CXX `DesignSummary`，将设计范围用于相机与网格，将设计 DBU 用于单位切换与读数。单位切换由 Rust 处理，视口坐标仍为 DBU。

```mermaid
sequenceDiagram
  actor User
  participant UI as Rust Viewer
  participant BE as CXX Backend Session
  participant Q as ECCDB 通用空间索引
  participant P as Backend geometry_projection
  participant G as ECCDB PhysicalDesignService
  User->>UI: pan/zoom / click
  UI->>BE: viewport + visible layers
  BE->>Q: queryRefs(viewport, filter)
  Q-->>BE: candidates + geometry epoch
  BE-->>UI: render metadata batch
  UI->>BE: request exact payload / hitTest
  BE->>P: expand canonical source records / exact hit
  P->>G: resolve physical Via geometry as required
  P-->>BE: exact geometry / hit entity ID
  opt placed instance pin
    BE->>G: visit placed PORT and Via geometry
    G-->>BE: borrowed physical primitives
    BE->>BE: assign component handles and Via ownership
  end
  BE-->>UI: batch + current-session ID
  UI->>UI: apply route widths and cap extensions and tessellate polygons
  UI-->>User: draw / highlight / inspect
```

DTO 已加入 layer/category/owner metadata，Xvfb fixture 测试校验同一 ID 的 reference 与 render primitive 属性一致，并检查 DIEAREA=>Boundaries。placed instance 由 native backend 的 instance spatial query 生成 bbox/halo 投影，master/filler metadata 分为 macro/stdcell/filler，ref/render 使用一致 ID。hit-test 在 DIEAREA/CoreArea 覆盖的实例内选择 instance 投影。主 app native canvas 通过 CXX `nearest_shape_filtered` 提供 hover status ID/distance；小型 fixture 的真实 XTest 移动/停留返回实例投影 ID、距离平方 0，状态行显示 cursor DBU 和 nearest ID；指针移到 canvas 外时 hover 状态清除，移出截图已复核。canonical route/segment 同源旧新 ID parity 和 layer/category 隐藏清除仍待验证。小型设计已在普通 `ChipViewerApp` 主 canvas 进行 wheel/drag/click 回放与帧检查。Instance、Net、Pin 已通过 CXX 查询和 XTest 搜索回放。All、Bus、Group 均由原生 worker 调用 CXX session；Bus 通过兼容 v3 hierarchy 和显式成员 companion 的 Release GUI 返回 6 个成员几何 ID，Locate 后对焦联合范围并以橙色显示 Net、Via 和 Pin，legacy DB trace 为零。统一旧新 parity、Net 自动 Locate、test10 特殊网 bounds/parity、隐藏类别清除仍待验证。基础对象详情、连接查询和通用 marquee 已有 CXX 接口；普通 Canvas selection 状态已由 CXX session 保存，当前 AppImage Viewer 点选和连续框选的视觉回放通过。隐藏过滤、重载失效、macro staging primary 及复杂对象 owner-local parity 待验。普通权威启动由 CXX session 持有设计；分析、3D、搜索和 Replay 仍有 Rust 旧 DB 消费者，需按主计划逐项移除。完整 layer/category UI parity 继续验收。

### 打开设计与物理层目录

```mermaid
sequenceDiagram
  participant UI as Rust Viewer
  participant BE as CXX Backend Session
  participant DB as ECCDB Tech/Library/Design
  UI->>UI: identify v3 or three domains from the input path and signature
  UI->>BE: open(native input)
  BE->>DB: restore authority data
  Note over BE,DB: Native opens skip historical v3 render and tiles; new flow bundles omit both
  DB-->>BE: design range, DBU, revision and technology layers
  BE-->>UI: design summary
  UI->>BE: read physical layer catalog
  BE-->>UI: ordered layers, area and step, cut rules, projection counts
  UI->>UI: apply current theme and visibility
  UI->>BE: query viewport with visible layer IDs
  BE-->>UI: projected geometry at session revision
```

设计范围、DBU、物理层目录、投影总数和 Overview 基础 tile 尺寸已接入普通 CXX 主窗口。LEF/DEF、三域 native 文件及能关联权威设计的 manifest 通过同一个 CXX 会话准备入口。Rust 用相机参数决定 exact 或 Overview 请求及所需层级，CXX 按视口网格预算返回实际层级和非空 tile。旧 Binary v3 和完整三域均可由旧 manifest 解析，随后读取附属来源。仅旧投影的清单提示重新生成，失败重载继续使用当前会话。test10 headless 新旧回放发现新 Overview 颜色密度不同且首次 Overview 较慢。

### 重载与文件刷新

```mermaid
sequenceDiagram
  participant UI as Rust Viewer
  participant W as Reload worker
  participant B as CXX Backend
  UI->>W: Reload button or watched input change
  W->>B: open source and read catalog
  Note over UI: Continue drawing the active session
  alt All inputs opened
    W-->>UI: prepared session and layer catalog
    UI->>UI: swap session and rerun active search
  else Input could not be opened
    W-->>UI: load error
    UI->>UI: show error and retain active session
  end
```

### 实例 Pin 搜索与高亮

```mermaid
sequenceDiagram
  participant UI as Rust Viewer
  participant BE as CXX Backend Session
  participant DB as ECCDB GeometryOccurrenceService
  UI->>BE: search_pins(matcher, limit, optional instance)
  BE->>UI: evaluate regex and cancellation on search worker
  BE-->>UI: bounded ITerm handles and connected route IDs
  UI->>BE: render_pin_highlights(matching handles)
  BE->>DB: fetchInstancePin(matched ITerm)
  DB-->>BE: transformed port geometry
  BE-->>UI: highlight primitives
  UI->>BE: entity_detail(result ID)
  BE-->>UI: bounds for camera fit
```

局部点选从光标附近的实例取得 PORT 几何，按组件返回会话句柄。组件保留所属的 Via；端子高亮复用同批展开放置几何。普通视口查询沿用旧版绘制范围。

### Shape ID 查询与选择

Shape ID 输入携带当前显示的 layer/category mask。CXX 在当前 session 中解析并校验实体，只返回可见对象的详情和范围；CXX 从句柄解出可读 owner 类型、名称、端子／端口来源和已保存的 Net 别名。普通点选与 Probe 的 Shape ID 详情复用该查询。Rust 将该详情提交给 CXX 普通 Canvas selection，再更新面板和相机。

```mermaid
sequenceDiagram
  participant UI as Rust Viewer
  participant BE as CXX Backend Session
  participant DB as ECCDB Design and Geometry
  UI->>BE: visible_entity_detail(shape ID, layer mask, category mask)
  BE->>DB: resolve ID and owner geometry
  DB-->>BE: source owner and bounds
  BE-->>UI: visible detail or no match
  UI->>BE: select_entity(ID, detail)
  BE-->>UI: primary selection and revision
  UI->>UI: open Selection panel and focus bounds
```

### Net 和 Instance 按需搜索

CV-03 当前时序。搜索 worker 收到请求后查询会话。

```mermaid
sequenceDiagram
  participant UI as Rust Viewer and search worker
  participant BE as CXX Backend Session
  participant DB as ECCDB Netlist and Routing Storage
  UI->>BE: search_* (matcher, limit)
  BE->>DB: enumerate names and Bus hierarchy/companion members
  loop Until input ends, limit is exceeded, or task is cancelled
    BE->>UI: match name and check cancellation
    opt Matched name
      BE->>DB: resolve matching entities and their geometry IDs
    end
  end
  BE-->>UI: result IDs and truncation flag
  UI->>BE: bounds and highlights for current-session IDs
  BE-->>UI: geometry for Locate and canvas highlight
```

### 未布线引导线

```mermaid
sequenceDiagram
  participant UI as Rust Viewer
  participant Worker as Session background worker
  participant BE as CXX Backend Session
  participant DB as ECCDB
  UI->>Worker: prepare guide data for the current session
  Worker->>BE: unrouted_net_guides()
  BE->>DB: read unrouted Net connections and port geometry
  BE->>BE: skip unplaced instances and include IO Via bounds
  BE-->>Worker: hub, endpoint centers, bounds, net kind
  Worker-->>UI: session guide batch and category counts
  UI->>UI: filter by Nets visibility and paint dashed lines
```

## 目标点击、框选和高亮时序

```mermaid
sequenceDiagram
  actor User
  participant UI as Rust UI
  participant BE as C++ Backend Session
  participant Q as Backend Projection and Query
  participant DB as ECCDB
  User->>UI: click or release marquee
  UI->>BE: point or DBU rectangle, visible filters, Replace/Add/Toggle, session and request generation
  BE->>BE: validate active session and request
  alt stale session or superseded request
    BE-->>UI: stale result
  else request is current
    BE->>Q: query candidates and apply exact hit priority
    Q->>DB: read owner identity and required canonical data
    DB-->>Q: objects at one DB revision
    Q-->>BE: ordered hits and truncation state
    BE->>BE: apply selection operation and retain primary object
    BE->>DB: resolve bounded details and connections
    DB-->>BE: owner details, Via definitions and endpoint records
    BE->>BE: resolve the source Via and its placement orientation, masks and array
    BE->>Q: project visible selection and connected Net highlights
    Q-->>BE: highlight batch at the same revision
    BE-->>UI: selection summary, primary detail, highlights and result identity
    UI->>UI: accept matching identity and submit drawing
    UI-->>User: display selection and details
  end
```

普通 2D Overview 保留聚合数据，并经 CXX 获取选中、框选、搜索、时钟和连接 Net 的有界高亮。普通 3D 近景点选查询主视图和实例 PORT/OBS 的局部批次。Rust 按相机和截层构造射线及显示范围，CXX 确定最近命中，再走同一 Selection。

空白点选按 Replace 清除选择。框选按原有顺序与集合语义更新，主选对象用于普通 Canvas Selection 面板。宏编辑工具使用其独立 staging selection 供对齐参考。图层或类别隐藏后，投影查询和命中使用相同过滤条件。GUI 保存当前详情呈现快照，CXX Session 持有普通 Canvas 有序选择集和投影到 DB owner 的映射。

Replay 录制和原生共享 checkpoint 都从冻结设计调用同一 C++ 几何投影，Slot 和 Fill 的多边形顶点随对象批次交给 Rust 的 2D mesh。普通 Grid 诊断从同会话读取原始 TRACKS 与 GCELLGRID 记录及层 ID。

物理层的 Slot 与 Fill 从同一 CXX 会话的 DEF 派生索引获取精细几何。渲染、选择和 Probe 共享投影标识，Via Fill 各物理层以所属 DEF Fill 项关联。

逻辑层输入先由 CXX 查询 Halo 和 Row 的真实包围盒，按当前类别过滤。命中活跃实例时保留实例选择，选中 Halo 或 Row 时通过同一会话返回对象详情。

实例 OBS 的近景批次、2D 命中、3D 优先显示和 Probe 使用同一 CXX 源投影键。点选时根据实际窗口是否绘制近景细节，控制实例 OBS 是否进入候选。CXX 由实例及源序号重新投影选中项，Rust 消费坐标和可读 owner。

当前 CXX 已有 `hit_test_filtered`、`marquee`、`entity_detail`、`selection_connectivity` 和 `apply_canvas_selection/canvas_selection/clear_canvas_selection`。CXX Session 持有普通 Canvas primary、area IDs、截断标记和 revision。Rust 持有拖框预览、详情呈现快照、connected-Net 状态及 exact/overview cache。普通 `--eccdb` 原生三域 GUI 已输入 Shape ID `1` 并由 CXX 返回 Region kind/category/bounds，Selection 面板、高亮和相机复核通过；隐藏所有绘制类别后同一 ID 返回 not found 且 selection 为空。两次 legacy DB trace 为零。当前 Release AppImage 的正式 Workspace 路径通过 Stage Viewer 与 Replay 操作，旧 DB trace 为零。提取的同包 Viewer 还以鼠标完成点选、Replace/Add/Toggle/Clear 并复核截图。重载和编辑后的选择失效，以及宏 staging primary 的语义仍须验收。[CXX 当前接口](../../../../../ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/chip_view_backend.h) · [当前 Rust 状态](../../../../../ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/app/native_canvas.rs)

Probe 按名称请求连接时，CXX 解析 Net 或端点句柄并沿 ECCDB 关系读取。导出全表时按块回调 Rust 写入器。写入器可以终止遍历，GUI 点选沿用有界端点列表和总数。

## 目标编辑与派生缓存失效

```mermaid
sequenceDiagram
  participant UI as Rust Viewer
  participant BE as C++ Backend
  participant DB as ECCDB Native Mutation Services
  participant C as Backend Projection, Query and LOD Cache
  UI->>BE: query placed and staged macro hits
  BE-->>UI: stable macro IDs and names
  UI->>UI: apply modifier and preserve first selected macro
  UI->>BE: preview move or rotate with base revision
  BE->>DB: read placement, master and authoritative constraints
  DB-->>BE: source data
  BE->>BE: snap, orient, check boundary, staged slots and batch collisions
  BE-->>UI: preview geometry and validation result
  Note over DB: Preview leaves committed placement intact
  UI->>BE: apply preview with command ID and base revision
  BE->>BE: serialize mutation and validate revision
  alt invalid preview or revision conflict
    BE-->>UI: rejected or conflict with current revision
  else apply accepted
    BE->>DB: apply canonical mutation through native services
    DB-->>BE: beforeChange with source object IDs
    BE->>BE: capture undo values and affected dependency IDs
    DB-->>BE: afterChange with updated DB revision
    BE->>C: invalidate affected instance, pins, Net guides, indices and LOD
    C->>C: update dirty entries or rebuild on next query
    BE->>BE: update slot state, append undo command and advance session revision
    BE->>C: query refreshed viewport and highlights
    C-->>BE: consistent batch at committed revision
    BE-->>UI: applied command, changed IDs, bounds and revision
    UI->>UI: discard old in-flight batches and present refreshed data
  end
```

上图是目标事务边界。正式工具栏和快捷键把有序选择的矩形、朝向、symmetry 和可选网格交给 CXX 规划。UI 根据返回下标恢复实例名并提交现有会话事务。宏画布组拖动返回组平移和每项预览。仅在指针 DBU 位移变化时，以起始会话和 revision 调用同会话的只读尺寸、Core 与碰撞校验，释放时在写锁下复核并提交。初次加载与暂存刷新时，Rust 将暂存数据和 Die 交给 CXX 投影槽位、保存位置和标准单元占位。后台打开及重载先用同一原生会话批量应用合法的已保存位置，再准备界面投影；其他草稿路径仍有 Rust 计算。现有 DB service 会分别发通知，多个底层修改可能推进多个 DB revision。Backend 应串行化批量编辑与帧发布，预先校验，并在失败时恢复已应用项。UI 只接收整个命令结束后的结果。撤销/重做恢复 CXX 事务中的槽位及其朝向，并在有摆放变更时调用 ECCDB 原生修改服务。槽位单独变更使用会话 revision 识别旧预览。

Backend 还需使分类统计、诊断摘要、Pin 投影 ID、搜索结果、地图/时序几何关联随各自依赖失效。现有 `apply_placements`、历史和丢弃在修改后清除粗概览，下一次查询重建。诊断仍用 `once_flag`，扩展到会变化的诊断字段前需加入失效。检测到 epoch 变化但缺少对应变更记录时，将相关缓存整体失效。[当前 Session 缓存](../../../../../ecos-studio/ecos/chip-viewer/crates/chip-view-backend/cpp/chip_view_backend.cpp) · [数据库原生实例修改](../service/instance/InstanceService.cpp)

## Linux Viewer 发布资源

```mermaid
flowchart LR
  S[固定 ECCDB 源码] --> C[CMake core]
  C --> R[Cargo CXX Viewer]
  C --> P[运行库 staging]
  R --> P
  P --> A[Electron AppImage]
  A --> V[检查 Viewer 和三个 ECCDB 库]
```

## 独立三域保存和粗视图缓存

独立保存时，Rust 将输出位置及 revision 交给 CXX。后端在同一 staging 目录写入三域和已加载的 Bus 成员，完成后原子发布。带附件的 v3 先通过硬链接发布附件，然后发布权威文件，第二步失败时移除本次附件。新窗口和 Probe 打开权威设计时发现该 Bus 附件，并由 CXX 解析及关联。

CXX 打开三域或 v3 前后采集源身份，随后在首次需要 Overview 时读取缓存；未命中则从 ECCDB 生成并后台发布。Rust 接收同一绘制 DTO。会话提交编辑使原键不可用于读写。保存后的新输入按其文件身份另行生成缓存。

### 几何存储与查询

下图的 registry、Design 几何门面和空间查询实现统一位于 `storage/geometry`。数据库的域内持有关系如下。

```mermaid
classDiagram
    TechStore *-- DomainGeometryStorage : 技术 Via 定义
    LibraryStore *-- DomainGeometryStorage : Master Pin 与 OBS
    DomainGeometryStorage *-- GeometryRegistry : 每域一份
    DesignStore *-- DesignRegistry
    DesignRegistry *-- GeometryRegistry : Design 非 Wire 几何
    DesignRegistry *-- DesignNet : Net 元数据与端子关系
    DesignRegistry *-- DesignWire : 紧凑布线
    DesignWire --> DesignNet : 唯一 owner
    DesignStore *-- DesignNetlistStorage
    DesignStore *-- DesignRoutingStorage
    DesignRoutingStorage --> DesignWire : Wire CRUD 与 Net 反查
    DesignNetlistStorage --> DesignRoutingStorage : 删除 Net 时检查 Wire
    ConnectivityService --> DesignStore : 协调跨域 Net 删除
    DesignStore *-- DesignGeometryStorage
    DesignGeometryStorage --> DesignRegistry : 通过 RoutingStorage 读取原始几何
    DesignGeometryStorage --> DesignRoutingStorage : 解码紧凑 Wire
    DesignGeometrySpatialIndex --> DesignGeometryStorage : 从原始记录计算范围
    ViewerSession *-- DesignGeometrySpatialIndex : 会话分层目录与查询
    ViewerSession --> DesignInstanceSpatialIndex : 核心实例范围查询
```

当前普通和特殊网共用 `DesignNet`，独立 SPECIALNET 几何按 DEF 顺序引用非 Wire registry。后续可让 `DesignGeometryStorage` 直接从 `DesignRegistry` 取得非 Wire registry、锁和 epoch。Wire 解码仍经 RoutingStorage。

### Viewer Shape 索引移交后的持有关系

```mermaid
classDiagram
    DesignStore *-- DesignRegistry : 原始几何与变更代次
    DesignStore *-- DesignInstanceSpatialIndex : 实例空间查询
    AntennaRepair --> DesignInstanceSpatialIndex : 落点碰撞检查
    ViewerSession --> DesignStore : 源记录与按需物理范围
    ViewerSession *-- ViewerShapeIndex : 分层候选目录与 R-tree
    ViewerSession *-- CoarseOverview : LOD 与缓存
    MetalFill *-- OccupancyIndex : 每层障碍物
    MetalFill --> DesignStore : 共用物理几何
```

### 权威 v3 保存与视图生成

```mermaid
classDiagram
    DesignStore *-- DesignRoutingStorage : 权威布线
    ViewerSession *-- DesignGeometrySpatialIndex : 独立视口索引
    ViewerSession --> DesignStore : 读写权威设计
    ViewerSession *-- CoarseOverview : Viewer LOD 与失效
```

```mermaid
sequenceDiagram
    participant Client as C++ / Python / C SDK
    participant Archive as BinaryV3Archive
    participant DB as ECCDB
    participant Viewer as CXX Viewer Session
    Client->>Archive: 保存 v3
    Archive->>DB: 读取权威设计和报告包
    Archive-->>Client: 原生设计包
    Viewer->>Archive: 打开设计文件
    Archive-->>Viewer: 恢复 ECCDB 数据，跳过历史显示块
    Viewer->>DB: 按视口读源几何
    Viewer->>Viewer: 生成并缓存显示投影
```

### 原生 Viewer 构建

```mermaid
flowchart LR
    Pin[Studio ecc-tools.rev] --> Checkout[独立检出 ecc-tools]
    Checkout --> Core[CMake eccdb_core_shared]
    Checkout --> Bridge[Cargo CXX backend]
    Core --> Bridge
    Bridge --> Bundle[Viewer 和平台动态库]
    Runtime[独立 ECC 运行时] --> Snapshot[阶段 v3]
    Snapshot --> Bundle
```

### 阶段缩略图发布

下面描述调用 Viewer 的发布契约。独立安装的 ECC 运行时可能仍使用它配套的 Python SDK 渲染，不能据此认定上游已切换。

```mermaid
sequenceDiagram
    participant Studio as Studio ECC 阶段
    participant Archive as ECCDB v3
    participant Viewer as ChipViewer CXX backend
    Studio->>Archive: 保存暂存权威设计
    participant SDK as ecc-tools Python 绑定
    Studio->>SDK: render_thumbnail_png(临时路径, 1024, 1024)
    SDK->>Viewer: --eccdb 暂存包 --write-thumbnail 临时路径
    Viewer->>Archive: 读取同一份暂存设计
    Viewer->>Viewer: 计算占用格并生成 PNG
    alt PNG 写出成功
        Viewer-->>SDK: 退出成功
        SDK-->>Studio: PNG 已写出
        Studio->>Studio: 发布 v3 与 PNG
    else 渲染失败
        Viewer-->>SDK: 返回错误
        SDK-->>Studio: 发布失败
        Studio->>Studio: 清理此次暂存并保留上次产物
    end
```

## 目标 Studio 保存与 revision 冲突

```mermaid
sequenceDiagram
  actor User
  participant UI as Rust UI
  participant BE as C++ Backend Edit Session
  participant DB as ECCDB
  participant Host as Studio Integration
  participant WS as ECC Workspace Commit
  User->>UI: Save
  UI->>BE: request save for active session
  BE->>BE: capture dirty staging state and command ID
  BE->>Host: prepared edits, expected workspace revision, command ID
  Host->>WS: acquire project lock and validate expected revision
  alt workspace revision changed
    WS-->>Host: conflict and current workspace revision
    Host-->>BE: publish rejected
    BE-->>UI: conflict with dirty edits retained
    UI-->>User: show conflict and reload or retry action
  else expected revision accepted
    WS->>WS: deduplicate command ID and commit parameters or required artifacts
    WS->>WS: invalidate affected downstream stages and advance workspace revision
    WS-->>Host: publication result and new workspace revision
    Host->>Host: refresh staging input from the published workspace Tcl
    Host-->>BE: publication acknowledged with command and revisions
    BE->>BE: establish saved baseline and clear matching dirty state
    BE-->>UI: saved result and workspace revision
    UI-->>User: show saved state
  end
  opt standalone session save
    UI->>BE: save native design to destination
    BE->>DB: export authoritative Tech, Library and Design
    DB-->>BE: export result
    BE-->>UI: saved or failed with dirty state retained
  end
```

当前 Studio CLI 宏暂存模式在 Save 时调用 `importMacroPlacements`，提交宏参数和 Tcl，更新 workspace revision。Pre Floorplan 来源使 Macro Placement 及其下游待重跑，已发布 Macro Placement 来源保留该阶段成功状态并使其下游失效。Legacy RPC 保存还核对 DEF、IDB、GDS 和 geometry manifest。三域与 v3 会话均已复用工程提交边界。三域和 v3 发布使用 CXX 在同一次 revision 上提供的宏位置和 DBU。CLI 提交保留坐标精度，宿主读取已提交的 Tcl 并刷新会话暂存文件，再发布确认。重开阶段时 CXX 将工作区提交坐标应用到编辑会话，包括快照中已有位置的宏。独立保存由 CXX 原子写入现有 ECCDB，成功后将输出设为当前重载来源。独立 DB 保存和工程发布要分别验收。只有与发起保存时的 session、command 和 staging 状态匹配的确认才能清除 dirty。发布失败保留可重试编辑；同一 command ID 重试复用工程侧幂等结果。[现有 Studio 保存入口](../../../../../ecos-studio/ecos/gui/apps/desktop-electron/electron/services/chipViewerService.ts) · [工程宏提交](../../../../../ecos-studio/ecc/chipcompiler/cli/command_handlers/macro.py)

### 宏编辑冲突后在同一窗口同步

```mermaid
sequenceDiagram
    participant Viewer as Rust Viewer
    participant Studio as Studio 宿主
    participant ECC as Workspace 发布层
    participant Backend as CXX 会话
    Viewer->>Studio: 用户确认同步，提交 sync 命令编号
    Studio->>ECC: 查询当前发布 revision 和布局来源
    Studio->>Studio: 准备本次宏位置文件并复核 revision
    Studio->>Studio: 保存本次编号和对应的 workspace revision
    Studio-->>Viewer: 已发布 ECCDB、伴随文件、宏位置
    Viewer->>Backend: 后台打开设计并读取新宏位置清单
    Backend->>Backend: 解码 schema 1 并应用已发布宏位置
    alt 加载成功
        Viewer->>Viewer: 安装新会话并采用同步编号
        Viewer->>Studio: 保存下一份草稿并传同步编号
        Studio->>ECC: 按对应 workspace revision 提交
    else 加载失败或停止等待
        Viewer->>Viewer: 保留当前会话、已采用编号和草稿
        opt 从当前会话发起保存
            Viewer->>Studio: 仍使用已采用编号
            Studio->>ECC: 使用该编号的工程版本检查冲突
        end
    end
```

## 目标 Replay 切帧与过期请求

```mermaid
sequenceDiagram
  participant UI as Rust Replay presentation
  participant BE as Viewer backend
  participant W as Backend Frame Worker
  participant Sources as Replay Checkpoint, Delta and Report Sources
  participant DB as Read-only Historical ECCDB Context
  UI->>BE: open catalog and attempt
  BE->>Sources: check attempt, listed paths and file sizes
  Sources-->>BE: frame sequences, capabilities and analysis references
  BE-->>UI: catalog metadata and Replay session identity
  Note over UI,Sources: Studio routing milestones carry exact captured frame sequences
  UI->>BE: seek frame A
  BE->>W: prepare A with request generation 10
  W->>Sources: read checkpoint and deltas for frame A
  UI->>BE: seek frame B
  BE->>BE: advance request generation and cancel A
  BE->>W: prepare B with request generation 11
  W-->>BE: late result for A, generation 10
  BE->>BE: discard superseded A result
  W->>Sources: validate the target flow step and open or reuse its recording
  W->>Sources: reconstruct B by frame sequence
  Sources-->>W: historical objects and matching stage reports
  opt B references an authoritative native snapshot
    W->>DB: open or reuse matching historical snapshot
    DB-->>W: historical DB context and revision
  end
  W->>BE: derive motion or reveal plan for B
  BE-->>W: start bounds and trails or ordered groups and ghosts
  W->>BE: prepare timing view groups and stable slack order
  BE-->>W: source views and path order
  W->>BE: resolve report focus, DRC marker geometry and value extrema
  BE-->>W: focus bounds, marker index and report ranges
  W->>W: build B projections, swept bounds and analysis
  W->>BE: build 3D batch from B frame inputs
  BE-->>W: exact objects, merged tiles and active layer band
  W-->>BE: recording identity and prepared B with frame sequence and request generation
  BE->>Sources: verify attempt and source identity are current
  alt attempt changed, source stale, or newer request exists
    BE->>BE: discard B and retain active foreground frame
    BE-->>UI: stale or source error
  else B is current and complete
    BE-->>UI: B frame identity with consistent scene, analysis and 3D data
    UI->>UI: atomically replace frame data
    UI->>UI: animate camera and draw using UI playback progress
    opt 3D click
      UI->>BE: ray, layer visibility, cut and playback progress
      BE-->>UI: nearest selectable slot in B
    end
    opt 3D routing observations
      UI->>BE: world bounds on partition and active congestion planes
      BE-->>UI: ordered region and congestion slots in B
    end
  end
```

Replay 历史状态独立于可编辑设计 session。支持 `report_only`、逻辑阶段和 `physical_bounds` 等既有能力差异；这些帧可由 backend 的历史报告/场景模型服务，无物理 DB 时按 manifest 能力提供数据。预取可复用已校验结果，正式发布前重新检查 attempt、帧序号、来源和当前请求。旧前台帧保留到新帧完整准备结束。

CXX 已提供 checkpoint 选择、delta 校验、场景索引、分析关联和 3D 批次预算。异步入口的请求队列由 CXX 持有，待处理前台和预取各一项，前台优先。新前台请求推进代次，可取消正处理的预取；切换工作流时清除待处理请求和预取结果。跨阶段由 worker 打开或复用 Recording 并通过 CXX 核对目标 Flow Step 状态。窗口等待期间显示上一阶段，收到新 Recording 和帧后复核状态并一同发布。已有录制和预取场景沿用同一来源身份。Filler 时钟路由接收已打开录制的同源视图，日志和完成指标 worker 接收 step、attempt 与发布 digest。时钟 worker 通过 CXX 读取冻结 v3 pack 或历史 sidecar，历史表在 Rust 反序列化后复用原版索引与字符串校验。对于共享 checkpoint，CXX 返回结构化对象、Pin 和线段批次，Rust worker 用批次构造当前帧共享对象表，再准备报告和绘制批次。CXX 恢复会话持有最近成功恢复的帧，以取消和 attempt 检查保护提交。Rust 复用其共享表做前台显示。2D 常规绘制已由 CXX 流式供应可见几何，3D 及剩余帧准备仍在迁移。[Recording](../../../../../ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/data.rs) · [当前 Loader](../../../../../ecos-studio/ecos/chip-viewer/apps/chip-viewer-native/src/replay/loader.rs)

ECC 工具层的录制与 CXX backend 的原生 checkpoint 恢复使用同一套历史对象键。工具生成 JSON，Viewer 的 CXX 会话逐对象接收并转换为帧记录。ECCDB core 仅提供物理设计数据和通用访问。

### 已接通的冻结快照元数据路径

```mermaid
sequenceDiagram
    participant UI as Replay 3D / DRC 层扫描
    participant R as Recording
    participant B as CXX 快照 reader
    UI->>R: 请求冻结布局元数据
    R->>R: 核对 attempt 和快照来源
    opt 首次读取该快照
        R->>B: 读取 Binary v3 chunks 或历史布局目录
        B-->>R: DBU、die、层 ID／名称／类型／顺序
        R->>R: 保存该录制的布局元数据
    end
    R-->>UI: 共享元数据
    UI->>UI: 构建显示 Z 栈
    UI->>B: 按当前物理层的标记平面范围查询违规矩形
    B-->>UI: 返回与报告项、扫描层和范围匹配的标记
```

冻结 v3 的拓扑和内嵌 DRC 也由 backend 从所需 chunk 提取。RCX、STA 和 Filler 时钟以 Recording 验证的冻结快照恢复并复用原生 session，CXX 管理 STA 与 Filler 路线图和搜索，Rust 负责帧发布。冻结 v3 共享 checkpoint 的 CXX 投影复用录制端对象生成器。legacy 输入及统一帧会话继续按上图迁移。

## Replay 时钟动画分层与阶段比较

```mermaid
sequenceDiagram
  participant R as Rust Replay
  participant B as CXX Clock Provider
  R->>B: frozen roots, Net and Cell edges
  B-->>R: minimum Net hops per reachable node
  R->>B: frozen nodes and timing records
  B-->>R: unique counts, ordered valid arrivals, extrema and slew
  R->>R: filter reached stages and render overlays, cards and histogram
```

## 图对应的交互验收

| 目标时序 | Headless 实际操作 | 核对结果 |
|---|---|---|
| 点击与选择 | 点击 Pin、连接行、空白，连续 Shift/Ctrl 框选，再隐藏对应层 | 有序选择及 primary 正确，可见过滤一致，高亮批次与详情来自同 revision |
| 编辑与失效 | 移动并旋转宏，切换 exact/LOD，检查旧位置并撤销，再保存重开 | Pin、Halo、连接引导线和命中同步，旧位置清除，重建缓存得到相同结果 |
| 工程保存 | 两个窗口基于同 workspace revision 编辑并依次保存，重试同 command | 第二次收到冲突，dirty 保留，已成功命令幂等，参数与工程产物版本符合对应模式 |
| Replay | 顺播、反向 seek、快速跨阶段切帧，在后台加载时 rerun attempt | 同序号场景一致，旧结果被丢弃，2D/3D/分析同步交换，缺帧保留前台并报告错误 |

每组保存事件 trace 和关键帧 PNG，并检查实际 GUI 画面。记录输入、两个仓库版本、配置、阶段耗时、RSS、失败原因及修复到当日 daily。当前文档补充属于静态设计交付，上表新增目标尚待实现和运行。

## DRC 与天线报告

```mermaid
sequenceDiagram
    participant Studio as Studio 流程卡与 ChipViewerService
    participant UI as Rust Viewer
    participant W as Analysis Loader
    participant B as CXX Findings
    participant F as 工具报告和冻结资产
    opt 从已提交的 Studio DRC 步骤打开
        Studio->>Studio: 校验当前步骤的权威 ECCDB
        Studio->>UI: 启动 Viewer 并传入设计和可用报告路径
    end
    UI->>W: 启动当前设计的分析加载
    Note over UI,W: 三域、v3 和 companion 启动统一监视旁置 display.manifest
    opt 只有旁置目录变化且布局无未保存修改
        UI->>W: 更换分析结果通道并重启报告读取，保留 CXX 设计会话
    end
    W->>B: 读取设计旁置 display 目录登记的资产
    W->>B: 显式报告、当前阶段的 companion 及内嵌记录
    B->>F: 解析 JSON、display 和 CSV
    B->>B: 保留源报告统计，由可用记录构建落点空间索引
    B-->>UI: 报告 DTO、索引句柄和分项错误
    alt 当前来源无 DRC 报告且没有兼容回退
        W-->>UI: 分析侧栏显示报告未发布并保留布局
    else 报告目录解析失败
        W-->>UI: 报告分项显示原因并保留布局
    end
    UI->>B: 视口范围或当前类别和隐藏层
    B-->>UI: 相交记录下标或可见落点数
    UI->>UI: 筛选、着色、屏幕命中和详情
```

2026-12-09 Release GUI 使用原始 GCD `output.def` 和 ICsprout55 PDK 导入的当前 schema 三域，以及同一 DRC run 的 15 条真实 finding。CXX 返回 `metal_short` 记录及 `MET1` 统计；双击命中后 Rust 弹出详情。All/None 隐藏/恢复 finding overlay。关闭 MET1 后版图几何数量减少并在恢复时回到原值，DRC 报告总数仍为 15/15。输入布局为真实完整 GCD routed DEF，report 的 `drc.distribution`/CSV 是临时转换格式。Studio AppImage 已从已提交 DRC 步骤通过 `chipViewerService` 同时传入三域和报告 JSON/CSV。Xvfb 回放了该入口的 All/None。旧 DB trace 为零。手动重载时换入新会话、重启报告加载并清除旧的 finding 和组下标。DRC JSON 损坏时保留 CSV 统计并显式报告读取失败。12 月 10 日最新版 AppImage 的裸三域、v3 和三域加 companion 已验证同窗自动发布、目录解析失败与移除。实际 ECC solver 重跑后的发布仍按对应流程验收。

## LVS 故障组与视口

```mermaid
sequenceDiagram
    participant UI as Rust Viewer
    participant B as CXX LVS Provider
    participant F as 工具生成的 LVS 报告
    UI->>B: 分析 worker 提交来源
    B->>F: 读取 JSON 或 display 记录
    B->>B: 按类型和 Net 合并，构建报告矩形索引
    B-->>UI: 故障组摘要、定位范围和索引句柄
    UI->>B: 视口与所选故障组
    B-->>UI: 相交矩形，保持原绘制次序
    Note over UI,B: Replay 使用同格式逐条记录及原始详情
```

## Replay 3D 覆盖层视口

```mermaid
sequenceDiagram
    participant UI as Rust Viewer
    participant B as CXX Replay backend
    UI->>B: 冻结帧的路由观察与已解析报告范围
    B->>B: 按标高建立热点和报告索引
    UI->>B: 各平面视口及屏幕边距
    B-->>UI: 稳定顺序的可见热点、报告条目、STA 路径及 RCX 描边
    UI->>UI: 画标记、显露和峰值
```

## IR 报告与显示格网

```mermaid
sequenceDiagram
    participant UI as Rust Viewer
    participant B as Backend 报告入口
    participant C as CXX IR 聚合
    participant F as IR JSON / Manifest
    UI->>B: load_ir(root, path)
    B->>F: 限量读取报告及可选来源文件
    B->>C: 解码 IR JSON、聚合采样
    C-->>B: 网络格网、各层及全网 mV
    B-->>UI: IrNetwork 批次或错误
    UI->>UI: 选择网络和层、绘制色阶和淡入
    opt Replay IR 揭幕
      B->>C: 索引已解码格网及原始峰值
      UI->>C: 当前视口或底平面、全图揭幕进度
      C-->>UI: 已揭幕的可见单元和可见峰值
    end
```

EM 普通地图同样消费 backend 返回的格网，调用 `read_em_map` 解码 solver display 并生成范围和值。Replay 消费原始 bbox 和 segment，保留动画的几何含义。

RCX 普通地图通过 `BackendSession::read_rcx_map` 解码报告记录，持有当前 ECCDB 会话解析 Net 及 alias，按 Net ID 复用几何，再返回携带各记录电容值的 `MapGrid`。Rust 消费该批次绘制。

Replay RCX 的 `RcxGeometry` 适配冻结 v3 或 legacy 会话，由 CXX 返回 Net 几何与合并 bbox，多个 corner 共享相同几何。定位及缺失数量由 backend 提供，Renderer 处理显露动画。

## Replay 帧身份与场景提交

```mermaid
sequenceDiagram
    participant R as Rust Recording / Loader
    participant C as CXX Replay Frame Backend
    participant S as 当前 Attempt 文件
    R->>C: sequence、时间、checkpoint、末帧状态
    C-->>R: 校验后的 checkpoint 索引
    R->>C: 请求读取并核对当前 attempt
    C->>S: 校验 pointer 的状态、attempt、目标及 manifest 发布身份
    R->>C: 目标 sequence 与当前 revision
    loop 需要恢复的每个 delta
        C->>R: 校验请求及取得报告中引用的帧
        R->>C: 读取已验证路径的 JSON 或 gzip
        C-->>R: 后端缓冲区用于反序列化
        C->>R: 写入已校验的对象变更及标记
    end
    R->>C: 再核对当前 attempt 与请求是否有效
    C->>S: 复查 pointer 和 manifest 发布身份
    R->>C: 当前帧对象的起终范围、绘制属性和 DBU 几何
    C-->>R: 原生空间索引句柄
    opt 准备 3D
        R->>C: 冻结 Die、当前帧范围、DBU 候选和预算
        C->>C: 复用局部投影并按类型、层和坐标计算 tile
        C-->>R: 局部世界范围和精确／合并矩形
        R->>R: 绑定材质和动画，上传 GPU 批次
    end
    opt 准备 DRC 时间轴
        R->>R: 检查冻结的显式报告明细数
        opt 没有显式明细
            R->>C: 请求内嵌 DRC 记录数
            C-->>R: 记录数或归档无 DRC
        end
    end
    opt DRC 分层扫描
        R->>C: 解析历史图层名称或数字字符串
        C-->>R: 冻结目录中的物理层 ID 或未分配
        R->>C: 当前物理层 ID 和 2D 视口
        C-->>R: 同层布线与电源几何
    end
    R->>C: 提交当前帧内分区、拥塞与违例观察值
    C-->>R: 分层指标、统计和热点采样
    R->>C: 查询 2D 视口内分区、当前层拥塞及热点
    C-->>R: 有序观察数据下标
    R->>C: 查询当前报告视图、选中项、扫描层和 2D 视口
    C-->>R: 当前可画的 DRC 标记矩形与物理层
    opt 准备报告
        R->>C: 读取已验证的分析文件及校验 Net／Instance 引用
        R->>C: 发送报告涉及的本帧实例、Net 图形及 Pin
        C-->>R: 定位范围、Pin 坐标及未解析计数
    end
    R->>C: 后台完成及前台发布前核对帧包身份及分项
    R->>R: 整体发布有效场景或对当前几何只更新结果
    R->>C: 查询 2D 视口和轨道线开关
    loop 可见绘制批次
        C->>R: 借用有序对象下标、包围盒、线段和线宽
        R->>R: 按屏幕比例生成静态或动态 mesh
    end
    alt 2D 点击
        R->>C: 当前帧索引与世界坐标
        C->>R: 借用当前动画范围和可见状态
        C-->>R: 相交且面积最小的对象下标
    else 3D 点击
        R->>C: 相机射线及可见实例包围盒
        C-->>R: 最近命中的对象下标
    end
```

## STA 报告与支路

Replay 点击报告后，从已经解析的支路线段和 cell arc Pin 范围取得取景范围。EM 观察层在后台用 CXX 冻结层目录解析物理层，再由 3D 相机投影。iRT 的详细布线分区观察值随对应迭代帧一起交给 Replay 帧恢复和 2D/3D 绘制。

默认 Viewer 按当前 CXX 会话查询普通 STA 与时钟树的设计对象。普通窗口和 Replay 把报告的局部节点、连线、根和到达时间批量交给 CXX，收到父子邻接、深度和统计后生成 Rust 视图。普通数据与时钟路径用各端点物理 PORT 的范围和层作为 CXX 支路查询输入。无 PORT 时沿用展示范围。 Replay Loader 将完成帧时钟引用与冻结对象关联，CXX 返回可查询索引。时钟图定位只在索引与可见场景版次一致时执行。

时钟图定位按报告中的实例与端口名称查询当前 CXX 会话，块端口支持只有 Via 的图形。选择时钟网时，CXX 返回普通及特殊同名网的已放置端口与布线实体，未布线网也可返回端口。Rust 将返回的标识及当前投影中心用于选中、标记与相机定位。关闭时钟图和编辑提交清理时钟高亮。普通功耗报告返回画布前比较当前 CXX geometry epoch 与目录首次加载时的 epoch，变更后的布局只显示报告失效提示。

```mermaid
sequenceDiagram
    participant R as Rust Viewer / Replay
    participant B as CXX Backend
    participant S as 报告及设计会话
    R->>B: 普通窗口提交找到的报告路径
    B->>S: 解析并校验 JSON 或 display
    B-->>R: 路径、corner 汇总及逐文件错误
    R->>R: 显示所选 corner、类型与路径
    R->>B: 查询 Pin、Net/Via 并按 Net 构建连接图
    alt 普通 Viewer
        R->>B: 查询两个端点的候选范围
        B-->>R: 有序路由分支供高亮
    else 冻结 Replay
        R->>B: 提交同层 Pin 图形
        B-->>R: 金属内正交线段供 2D / 3D 动画
    end
```

## 原生视口标签

```mermaid
sequenceDiagram
    participant R as Rust 2D Canvas
    participant B as CXX Session
    participant D as ECCDB
    B-->>R: 当前视口绘制批次与 geometry epoch
    R->>R: 按可见性、屏幕尺寸与选择筛候选
    R->>B: 批次和候选下标
    B->>D: 解析 owner 与本地名称
    B-->>R: 名称、kind 与去重身份
    R->>R: 测量、消重、碰撞排版及绘制
```

## 原生粗层级 Overview

```mermaid
sequenceDiagram
    participant DB as ECCDB
    participant B as CXX Session
    participant R as Rust 2D Canvas
    B->>DB: 打开权威输入并校验恢复的 Wire
    DB-->>B: 完成校验的设计会话
    B->>DB: 按 Wire 分批遍历权威几何与范围
    B->>B: 合并布线、DEF 扩展、实例、Halo 与 Row 的粗占用格
    R->>B: 读取视口内的可见投影是否超预算
    B-->>R: 基于粗摘要的结果
    R->>B: 视口、请求层级、类别掩码
    alt 视口未判为过密且请求细于会话缓存
        B->>DB: 遍历与视口相交的规范几何
        DB-->>B: ShapeHandle
        B->>B: 补视口内 DEF 扩展与逻辑层投影，再生成占用格
    else 使用会话缓存层级
        B->>B: 筛选类别并合并同层摘要
    end
    B-->>R: 实际层级、包络和引用数
    R->>R: 选择可见图层并绘制
    opt 大设计进入可精细绘制的视口
        R-)B: 后台请求精细批次
        R->>R: 继续用粗层级显示当前相机
        B->>DB: 按可见物理层及启用的逻辑层实例抽样
        B-->>R: 当前视口近似预览批次
        R->>R: 核对视口后叠绘概览与样本
        loop 请求图层顺序
            alt 当前版本有可复用窗口
                B->>B: 保留落入当前视口的命中
                B->>DB: 仅查询暴露条带并检查取消
            else 冷窗口或版本变化
                B->>DB: 枚举当前窗口并检查取消
            end
            B->>DB: 展开剩余额度内的有序候选
            loop 本层绘制顺序
                B->>B: 转换绘制图元并扣减剩余顶点额度
                B-->>R: 精细绘制块
                R->>R: 核对请求身份后累积精细前缀
            end
        end
        opt 视口或版本改变
            R-)B: 设置该请求的原子取消标志
        end
        B-->>R: 完成或中止
        R->>R: 完成时移除概览，中止时丢弃前缀
    end
```


## 普通窗口与 Replay 的地图目录和查询

```mermaid
sequenceDiagram
    participant R as Rust Viewer 或 Replay
    participant B as CXX 地图模块
    alt 有冻结 display 地图
        R->>B: 清单解析后的有序资产路径与单位
        B->>B: 映射资产，CXX 读取容器头及索引边界
        B-->>R: 元数据与记录数
        B->>B: 校验单位，按数据集键保留优先项
        B-->>R: 普通地图组或 Replay 地图序列
    else 使用历史 CSV
        R->>B: 枚举 CSV 地图根目录
        B-->>R: 分类、原生文件名、layout 可用性和错误
    end
    R->>R: 选择来源并校验路径、大小和当前 attempt
    opt Replay 分层 IR
        R->>R: 各电源网复用同批已映射的冻结资产
    end
    R->>B: 提交选中地图的 display 或 CSV 字节
    B->>B: 解码数值和 DBU 矩形，计算色阶及定位计数
    B-->>R: 维度、数值、坐标、范围和功耗标记
    R->>R: 普通窗口显示地图，Replay 按预载预算和动画呈现
    opt 普通窗口装入活动地图
        R->>B: 在地图 worker 建立只读空间索引
        B-->>R: 索引及内部网格 pitch
        R->>B: 鼠标 DBU 坐标
        B-->>R: 命中的行列或无命中
        R->>R: 用当前地图展示命中值
    end
```

## Probe 目录和冷抽样调用

```mermaid
sequenceDiagram
  participant CLI as Rust Probe
  participant BE as CXX Backend Session
  participant DB as ECCDB
  CLI->>BE: open via DesignAuthority
  CLI->>BE: probe_layer_sample(layer, bounds, limit)
  BE->>DB: queryLayerSample
  BE-->>CLI: sampled IDs, candidate records examined and limit indicator
  CLI->>BE: site_catalog / master_catalog / via_catalog
  BE->>DB: enumerate Tech, Library and Design definitions
  BE-->>CLI: owned catalog records
  opt precise viewport
    CLI->>BE: query_refs(layer, bounds)
    BE->>DB: queryRefs on canonical bounds
    DB->>DB: check physical Via layers in the spatial directory
    DB-->>BE: filtered references and broad-phase candidate count
    BE-->>CLI: ShapeRef batch and spatial candidate count
  end
  CLI->>BE: clock_tables or read_legacy_clock_tables
  BE-->>CLI: clock extension records
  CLI->>CLI: read authoritative schema and optional companion delta
  CLI->>CLI: serialize JSON or text
```

## 普通 STA 路径端点批量查询

```mermaid
sequenceDiagram
  actor User
  participant UI as Rust Viewer
  participant BE as CXX Backend Session
  participant DB as ECCDB Netlist and Geometry
  UI->>UI: 按 STA 路径顺序收集 (instance, pin)
  UI->>UI: 过滤本路径已查端点，保留每个输入下标
  UI->>BE: timing_endpoints(唯一 requests)
  BE->>BE: 保持请求记录顺序并逐项求值
  BE->>DB: 按请求解析实例、Master Pin、net 和端口 geometry
  DB-->>BE: ordered endpoint DTOs
  BE-->>UI: instance bounds、Pin bounds、layer、Via 与 net
  UI->>UI: 合并路径网线、时钟和画布几何
```

单条端点请求沿用现有入口。批查询返回数目与请求一致，重复请求位置也一致。输入端点顺序和 Corner、报告路径语义由 Rust 保持。

### 2026-12-12 布线平移

```mermaid
sequenceDiagram
  participant V as CXX Session
  participant R as RoutingService
  participant S as RoutingStorage
  V->>R: previewTranslation(handle, dx, dy)
  R-->>V: Rect
  V->>R: translateRoutes(batch)
  R->>S: 预检全部源值后更新紧凑坐标
  R-->>V: 发布一次变更
  V->>V: 累积逆位移、清理概览
```
