# ECCDB 公共几何需求规格

状态为持续实施。当前架构见[全库审查](ECCDB_Core_Architecture_Review.zh-CN.md)。

更新于 2026-12-12。

范围：ECCDB 核心几何、EDA 工具适配器和 ChipViewer CXX backend 的公共几何边界

本文件是实现需求规格。它从真实消费者和远程最新功能整理约束，再由[公共几何类型与存储精简设计](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md)给出结构方案，由[公共几何重构 UML](ECCDB_Public_Geometry_UML.zh-CN.md)给出关系和时序。实现前必须先对照本文件确认需求状态。已接通和已验收的范围分别见计划与 daily。

## 1. 背景和问题

当前 ECCDB 的几何数据同时出现在以下位置。

- `Point`、`Rect` 和点集提供坐标值与基础范围计算。
- Tech、Library、Design 的源几何已由业务对象直接持有。独立 `GeometryRegistry` 仅用于历史归档转换。
- `DesignWire` 以紧凑 Segment、Via、Patch、Point 数组保存路径，另有 `ShapeHandle` 编码 Wire 槽位和 order 下标。
- `PhysicalDesignService` 把三域 Store 组合为工具遍历入口，同时提供放置变换、Via 展开、路由范围和几何 visitor。
- Studio CXX backend 已承担 Viewer Shape 索引、视口投影、LOD、缓存和拾取，Rust 负责输入、相机和绘制。

当前维护工作集中在收敛重复的输入和读取方式、归档恢复、跨域修改通知及工具投影。目标是让源几何只由所属业务对象拥有，让公共算法只依赖公共值类型，让每个消费者使用自己需要的最小接口。

## 2. 范围

### 2.1 需要覆盖的消费者

| 消费者 | 来源版本或入口 | 必须保留的能力 |
| --- | --- | --- |
| iDRC | `src/database/eccdb/adapters/idrc/DRCInterfaceEccdb.cpp` | 遍历 Wire、Net 独立几何、Pin、OBS、Blockage、Via。Polygon 可分解为矩形进入 DRC shape 列表 |
| iRT | `src/database/eccdb/adapters/irt/RTInterfaceEccdb.cpp` | 构建障碍和布线输入，读取固定 Wire、Net 几何、Pin、OBS、Blockage、Fill，展开 Via 各层范围 |
| iRCX | `src/database/eccdb/adapters/ircx/RCXInterfaceEccdb.cpp` | 遍历 Net Wire、特殊网、Pin、Via、Fill 和密度矩形，保留源层和范围 |
| iEMIR | `src/database/eccdb/adapters/iemir/EMIRInterfaceEccdb.cpp` | 将电源 Wire、Patch、特殊网矩形、Polygon 和 Via 转为电源分析输入，并读取 Pin |
| iLVS | `src/database/eccdb/adapters/ilvs/LVSInterfaceEccdb.cpp` | 读取 Net、Wire、Pin、Via 和 Polygon 以建立连通与版图比较输入 |
| iMJ | `src/database/eccdb/adapters/imj/*.cpp` | DEF Cut、Flatten、MetalFill、天线修复读取源几何并写入或删除权威记录 |
| DEF/GDS I/O | `src/database/eccdb/io/def`、`src/database/eccdb/io/gds` | 保留源顺序、层、mask、route status、shape、Via 和 Polygon 点序，支持往返 |
| LEF I/O | `src/database/eccdb/io/lef` | 保存和恢复 Port、OBS、Via placement 以及 OBS 条款属性和顺序 |
| CXX backend | Studio `chip-view-backend/cpp` | 从 ECCDB 读取源值，计算实例投影、逐层 Via、视口 Shape、LOD、命中和编辑失效 |
| Rust Viewer | Studio `chip-viewer-native` | 通过 CXX backend 得到批次、详情和编辑结果。Rust 不维护 ECCDB 的第二套权威几何库 |

### 2.2 不属于本规格的内容

- Viewer 相机、GPU buffer、字体、鼠标手势和 UI 布局。
- Viewer 的 LOD 金字塔、Shape R-tree、Overview 磁盘缓存和渲染缓存的内部格式。
- 报告文件的 solver 生成格式。Backend 只负责关联报告 finding 与 ECCDB owner。
- Wire 的具体路由优化算法。它只要求优化结果能写回既定源记录。

## 3. 术语和数据语义

| 术语 | 定义 |
| --- | --- |
| 源几何 | LEF/DEF 或设计编辑写入 ECCDB 的权威坐标、层、属性和来源关系 |
| 公共几何值 | 与数据库实体无关的 `Point`、`Rect`、无孔 `Polygon` |
| 物理投影 | 将 Master 局部坐标按实例 origin、orientation 和 Master 尺寸变换后的结果 |
| Via 展开 | 从 Tech Via 或 Design Via 定义计算 bottom、cut、top 层的矩形或多边形 |
| Viewer Shape | CXX backend 为当前视口生成的渲染或命中记录。它不是 ECCDB 源实体 |
| owner | 负责几何生命周期、属性和删除约束的业务对象，例如 Port、Cell Master、Net 或 Wire |
| 稳定句柄 | 跨一次查询或编辑操作定位业务对象的 ID。它不等于每条矩形都需要一个 entity |

所有坐标均使用 DBU。局部 Master 坐标和设计全局坐标必须在接口名称或类型说明中区分。任何平移、旋转、面积、范围合并都必须使用提升后的整数类型检查溢出。

## 4. 功能需求

### 4.1 公共几何值

| 编号 | 必须满足的需求 | 验收依据 |
| --- | --- | --- |
| PG-001 | 公共 `Point` 必须保存两个 `int32_t` DBU 坐标，并支持稳定的相等比较、序列化和 Boost point traits | 编译期 traits 检查，二进制往返，坐标边界测试 |
| PG-002 | 公共 `Rect` 必须保存四个 `int32_t` DBU 坐标，并保留 `normalized`、`isValid`、`hasArea`、`contains`、`intersects`、`united` 语义 | 现有矩形单元测试和 Boost box 算法结果一致 |
| PG-003 | 公共 `Polygon` 必须保存源点顺序。第一版表示无孔轮廓，允许 open ring 存储，算法入口明确是否需要闭合视图 | LEF/DEF 读写保持点序，面积、范围和无效轮廓测试通过 |
| PG-004 | Polygon 输入必须检查点数、退化面积、自相交、边界约定和需要的绕向。算法不得静默改写持久源点序 | 非法 Polygon 被拒绝，合法源点经过往返保持一致 |
| PG-005 | 一个 Port/OBS 条款可含多个矩形和多边形。应保留层条款的先后及各类型内部点序和记录顺序。只需矩形的对象可单独持有矩形。相同的矩形与多边形集合共用内嵌 PlanarGeometry，业务属性留给所属对象 | Port、OBS、Slot、Fill、Blockage 共用集合，验证字段次序和按层投影 |
| PG-006 | Boost.Geometry 只负责算法和 traits。DBU 宽度、溢出、边界相接规则、错误类型和序列化由 ECCDB 明确规定 | Boost 算法回归与 ECCDB 现有规则对照 |

### 4.2 所有权和组件

| 编号 | 必须满足的需求 | 验收依据 |
| --- | --- | --- |
| PG-010 | Library Master Port 的每个 layer clause 必须能直接得到层、局部矩形及多边形。Port Via placement 必须直接或通过明确的 Via 定义关系得到 | LEF Pin 导入、导出和实例 Pin 投影 |
| PG-011 | Library Master OBS 必须保留每个 layer clause 的 layer、source order、EXCEPTPGNET、SPACING、DESIGNRULEWIDTH、WIDTH 和局部轮廓 | 重复同层条款与属性往返 |
| PG-012 | 同一 Master 的所有实例必须共享局部源几何。实例坐标只能按需投影或缓存 | 多实例 Pin/OBS 结果与单 Master 源坐标一致 |
| PG-013 | DesignNet 的独立特殊网 Rect、Polygon、Via 必须保留 route status、shield net、mask、shape、layer、Via origins 和 DEF 顺序 | SPECIALNET DEF/GDS 往返，iDRC/iRT/iEMIR/iRCX 输入一致 |
| PG-014 | DesignWire 的 Segment、Via、Patch、lone point 和 Path 来源必须继续使用紧凑布局。公共几何值只作为查询或投影结果 | 现有 Wire 归档、source path、编辑和 Replay source 结果一致 |
| PG-015 | Design Via、Blockage、Region、Fill、Pin、Die/Core boundary 的删除约束必须由所属 Store 维护 | 最后一个固定形状、最后一个 Region/Fill 等拒删测试 |
| PG-027 | 一条 DEF Fill 保留单一 owner、MASK、OPC 和源序号。Layer Fill 包含 Rect 和 Polygon，Via Fill 引用已定义的 LEF/DEF Via 并包含一个或多个落点。删除 Via 时检查 Fill 引用 | DEF、native/v3 往返，删除和追加后的条款顺序，CXX 按层投影和拾取 |
| PG-016 | 简单 primitive 不需要独立 EnTT entity。只有需要跨操作身份、关系、编辑或独立生命周期的业务对象才保留 entity | entity 数量审计和调用方搜索为零后才删除对应 registry 分支 |

### 4.3 工具物理需求

| 编号 | 必须满足的需求 | 验收依据 |
| --- | --- | --- |
| PG-020 | iDRC 能把 Rect、Polygon、Wire、Via、Pin、OBS、Blockage 和 Fill 统一转换成其 shape 输入。Polygon 的矩形分解结果不能改变源 Polygon | DRC 定向测试和真实设计检查 |
| PG-021 | iRT 能读取固定路由障碍、特殊网几何、Pin/OBS、Blockage、Fill 和逐层 Via envelope | RT 定向测试和已有路由输入对照 |
| PG-022 | iRCX 能获取 Net 的线段、Patch、Via、Pin、Fill 和密度矩形，并获得必要的层与坐标 | RCX 定向测试和 SPEF/RCX 输入对照 |
| PG-023 | iEMIR 能获得电源 Wire、特殊网 Rect/Polygon/Via、Pin 和 Via 各层几何。宽度和 mask 等属性必须继续可用 | EMIR 定向测试 |
| PG-024 | iLVS 能用源 Net、Wire、Pin 和 Via 建立连接与几何比较输入 | LVS 定向测试和短路报告对照 |
| PG-025 | iMJ 的 Cut、Flatten、MetalFill、天线修复必须能定位受影响 owner，执行 mutation，发布 geometry epoch，并在失败时恢复一致状态 | 成功、拒绝、异常和保存重开测试 |
| PG-026 | 共享物理服务只保留跨域组合、坐标变换、Via 展开和统一 visitor。单一 Store 的薄转发可以被调用方直接替换 | 调用矩阵、生产源码搜索和编译通过 |

### 4.4 Viewer backend 需求

| 编号 | 必须满足的需求 | 验收依据 |
| --- | --- | --- |
| PG-030 | CXX backend 能从公共源值和紧凑 Wire 生成视口 Shape、精确命中和分层索引 | CXX session 定向测试和 Xvfb 画布操作 |
| PG-031 | 实例 Pin/OBS、Via 各层轮廓、Net Wire 和特殊网的显示投影都返回源 owner ID | 点选、搜索、连接跳转和截图 |
| PG-032 | ECCDB 只发布 revision/geometry epoch。CXX backend 按 owner 和 epoch 失效自己的索引、LOD、投影和缓存 | 编辑后旧范围消失，新范围出现，陈旧句柄被拒绝 |
| PG-033 | Rust 只负责输入、相机、UI 状态和绘制。生产路径不构造旧 `ChipViewDb`，不重建 ECCDB 的全量 Shape 索引 | 旧库构造、打开、查询和索引 trace 为零 |
| PG-034 | Wire/PDN/Via 编辑必须支持预览、期望 revision 检查、固定路由保护、执行、错误返回、保存和重开 | 对照远程 61de83b34 与 Studio 47a0ed94 的真实用例 |

**2026-12-11 实施进展。** Viewer CXX Session 提供带 expected revision 的路由平移预览和执行，Rust bridge 暴露这两个方法。目标为紧凑 Wire 的 Segment 和 Via，包含 SPECIALNET Wire。fixed/cover、失效句柄与越界平移应返回错误。普通窗口已在 Xvfb 实测普通及 PDN 的 Segment/Via 平移、fixed 拒绝、保存及独立进程重开。stale 与 Discard 由定向回归覆盖。

### 4.5 持久化需求

| 编号 | 必须满足的需求 | 验收依据 |
| --- | --- | --- |
| PG-040 | LEF、DEF、GDS 和 v3 必须保存源几何和业务属性，不保存 Viewer 屏幕投影作为权威数据 | 往返差异检查 |
| PG-041 | 公共值类型的字段顺序、整数宽度和 Polygon 点序必须有明确序列化合同 | Binary C++、C、Rust 读者的 golden 对照 |
| PG-042 | CXX 和当前工具读取现行三文件与 v3。拒绝过期布局，旧归档从源文件重新生成 | 新文件重开、端点标志、旧版本拒绝 |
| PG-043 | 改变持久字段时同步更新生产端、消费者与测试夹具。当前为 Tech 13、Library 7、Design 23、v3 Netlist 1.2 | 三文件、v3、Electron 元数据与 CXX 读取 |
| PG-044 | Viewer LOD、Overview 和 render cache 使用独立 cache schema、输入身份、revision 和算法版本，不进入 ECCDB 核心几何 | CXX cache 重建和编辑失效测试 |
| PG-045 | 可信三文件与 v3 打开只恢复状态和索引，检查格式和寻址边界。全量几何与业务一致性检查由测试或诊断显式发起。拆分 v3 仍核对外部域的配对关系 | 截断、非法类型和越界槽位在读档时报错，结构可读的错误值在诊断时报错。复验追加和保存重开 |

## 5. 非功能需求

| 编号 | 要求 |
| --- | --- |
| NPG-001 | 公共几何头文件不得依赖 EnTT、CXX backend、Rust、Viewer 或具体 EDA 工具类型 |
| NPG-002 | 业务组件的几何所有权必须能从类型和字段直接看出。调用方不应通过 owner domain 和 kind 反查实际 payload |
| NPG-003 | Source geometry 的更新必须具备强异常安全或明确事务回滚。半写入状态不得发布给工具或 backend |
| NPG-004 | Polygon、Via 展开和坐标变换不得使用隐式浮点。所有越界结果必须返回明确错误 |
| NPG-005 | callback 返回的 span 或 view 必须标明生命周期。需要跨回调保存的数据由调用方显式复制 |
| NPG-006 | 删除代码前必须有生产调用、SDK、测试、CMake、归档读写和远程提交影响审计 |
| NPG-007 | 开发期只做定向编译和相关回归。G2–G5 全部接通后集中执行 headless GUI、视觉、旧 DB 审计和旧新 Release 性能对照 |

## 6. 需求到代码的追踪

| 需求组 | 主要当前入口 | 目标落点 |
| --- | --- | --- |
| PG-001–006 | `storage/common/GeometryTypes.h`、`PlanarGeometry.h`、`adapters/common/PolygonRectDecomposer.*` | 公共值、Boost traits 与适配器矩形分解 |
| PG-010–012 | `storage/library/master_port`、`storage/library/cell_master`、`io/lef` | Port/OBS 组件直接拥有局部几何 |
| PG-013–016 | `storage/design/routing/storage/DesignNetGeometryStorage.cpp`、`storage/design/routing/component/ShapeHandle.h` | Net owner 集合、紧凑 Wire、按 Store 的删除约束 |
| PG-020–026 | `adapters/idrc`、`adapters/irt`、`adapters/ircx`、`adapters/iemir`、`adapters/ilvs`、`adapters/imj` | Routing 遍历源 Wire 和 SPECIALNET 条款，物理服务共用跨域变换与 Via 展开 |
| PG-030–034 | Studio `chip-view-backend/cpp`、native Viewer、Electron 编辑桥 | backend 投影、缓存、编辑和 Rust DTO |
| PG-040–045 | `io/binary`、`io/binary/v3`、C/Rust readers | 权威源数据归档与独立 Viewer cache |

## 7. 远程最新提交带来的需求

| 提交 | 观察到的行为 | 纳入的需求 |
| --- | --- | --- |
| ecc-tools `61de83b34` | 新增 layout Wire/PDN/Via edit engine、fixed-route protection、inspect/apply 和测试 | PG-025、PG-034。编辑必须定位源记录和预期版本，不能只改派生 Shape |
| ecc-tools `2f822b8da` | 拆分 PhysicalDesignService 和上下文锁顺序，保留跨域物理组合 | PG-026。重构不能把新拆分重新合并成巨型服务 |
| ecc-tools `77fe99701` | Binary v3 fast clone、可选投影块和压缩写入 | PG-040–044。权威源和 Viewer 派生数据必须分层 |
| ecc-tools `06650e28c`、`39ac448f2` | iRT 写回流式处理、Replay term geometry cache、共享 OBS 遍历 | PG-021、PG-022、PG-031。公共物理 visitor 必须支持低复制访问 |
| ecos-studio `47a0ed94`、`6cbc5b36`、`1c71d4a3` | Viewer Wire/PDN/Via 编辑、统一 dock、SpecialNet 发现和手势 | PG-030–034。CXX backend 需要接管真实编辑链 |
| ecos-studio `a1624f33`、`23c1cd44`、`8b5eae2b` | Viewer chunked GPU cache、Replay 单块读取、Electron 异步压缩读取 | PG-032、PG-044。缓存和读取优化位于 backend/Viewer 边界，不回填 ECCDB 几何实体 |

## 8. 删除和保留的需求判定

### 可以删除的实现

- Library Port/OBS primitive 的独立 EnTT entity、`vector<GeometryShapeId>`、逐条创建销毁和异常清理，前提是所有 LEF、工具和 v3 调用方迁移完成。
- 只做单一 Store 返回的 `PhysicalDesignService` 薄转发，前提是调用方拥有等价的稳定入口。
- Viewer 专属 Shape 索引、LOD、Overview、render batch 和 GPU buffer 在 ECCDB 中的旧实现。
- 没有生产、SDK、归档或测试调用的 `GeometryQueryService` 入口和旧撤销日志。

### 必须保留的能力

- `Point`、`Rect`、Polygon 源点、DBU 校验、Polygon 分解、坐标变换和 Via 展开。
- Net、Wire、Instance、Master、Port、Term、Via 定义等业务 entity 及其关系。
- Wire 紧凑数组、Path source、`ShapeHandle` 和编辑需要的源定位。
- 实例空间索引和工具需要的范围查询。Viewer Shape 索引由 CXX backend 自己维护。
- iMJ 的权威增删改、删除约束、变更通知和事务回滚。
- DEF/LEF/GDS 和 v3 的源数据读写。

## 9. 验收矩阵

| 场景 | 输入 | 操作 | 预期 |
| --- | --- | --- | --- |
| R-01 公共值运算 | Rect、open Polygon、退化 Polygon | bounds、intersects、area、validate | 合法结果稳定，非法输入明确失败 |
| R-02 LEF Port | 含多 Rect、Polygon、Via 的 Master | 导入、导出、重导入 | 层、顺序、点序和 Via placement 一致 |
| R-03 OBS 条款 | 同层多个属性不同条款 | 导入、iRT/iDRC、导出 | 条款不合并，属性不丢失 |
| R-04 实例投影 | 多朝向、多实例同 Master | iDRC/iRCX/CXX Pin/OBS 投影 | 局部源几何共享，放置坐标正确 |
| R-05 SPECIALNET | Rect、Polygon、Via 和 Wire 混合 | DEF/GDS、iRT/iEMIR/iRCX | 独立几何和 Wire 顺序、属性、层正确 |
| R-06 Wire 编辑 | Segment、Via、PDN 和固定路由 | 预览、拒绝、执行、保存、重开 | 源记录和 CXX 投影一致，陈旧请求不写入 |
| R-07 v3 | 新旧 v3、三域文件 | 保存、重开、工具读取 | 权威源数据一致，旧 Viewer 派生块不成为依赖 |
| R-08 生产 Viewer | test10 和小设计 | 打开、搜索、点选、框选、缩放、编辑 | CXX backend 返回正确 owner 和投影，旧 DB trace 为零 |
| R-09 大数据 | 同源 routed test10 | 冷热打开、查询、编辑、保存 | 记录时间、峰值 RSS、归档和 cache 字节，解释差异 |

## 10. 当前状态和交接

- G1 公共值、G2 Port/OBS 和 G4 其余 owner 已完成值化与读写接线。G3 普通编辑窗口已接线段、Via 的平移，包含 PDN Wire；产品回归及真实交互证据按 daily 更新。
- 当前工作树包含两仓未提交实现。接手时将 `git status`、本规格、设计计划、UML 和最近 daily 与源码对应，按已实现的正常调用入口继续。
- `GeometryRegistry` 仅供旧归档解码。Design 源记录由各自 owner 管理，所有当前 v3 组件均为新 revision 时，加载器直接读取源记录。工具目标和两种真实 GUI 场景已集中复核。运行结果、跳过项与性能差异见当日 daily。
- 本次文档基线为 ecc-tools `refactor/eccdb-v2` HEAD `4b600f87e`，远程 ecc-tools v2 `7cab97485`，Studio 当前工作树 `2f1a33fc`，远程 Studio v2 `81250823`，Studio redesign `bc33b11f`。具体源码差异以接手时重新读取为准。
