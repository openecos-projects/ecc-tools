# ECCDB 公共几何重构 UML

本文件配合[公共几何类型与存储精简设计](ECCDB_Public_Geometry_Refactor_Plan.zh-CN.md)使用。当前工作树由 Tech、Library 和 Design 的业务对象持有源几何。普通 Viewer 的线段和 Via 平移已接 Rust 面板与 CXX session。运行时数据和现行归档的边界见下图；验收证据见实施计划第 8 节与 daily。

## 组件与所有权

```mermaid
classDiagram
  class Point {
    +int32 x
    +int32 y
  }
  class Rect {
    +int32 ll_x
    +int32 ll_y
    +int32 ur_x
    +int32 ur_y
    +normalized()
    +bounds()
    +intersects(Rect)
  }
  class Polygon {
    +vector~Point~ points
    +open ring
    +bounds()
    +validate()
  }
  class TechLayerId
  class PlanarGeometry {
    +vector~Rect~ rects
    +vector~Polygon~ polygons
    +empty()
  }
  class LibraryMasterPort {
    +LibraryMasterTermId term
    +LibraryMasterPortClass port_class
    +vector~LayerGeometry~ layer_clauses
    +vector~LibraryViaPlacement~ vias
  }
  class LayerGeometry {
    +TechLayerId layer
    +PlanarGeometry geometry
  }
  class LibraryMasterObs {
    +vector~LibraryObsLayerClause~ layer_clauses
    +vector~LibraryViaPlacement~ vias
  }
  class LibraryObsLayerClause {
    +TechLayerId layer
    +uint32 flags
    +int32 spacing
    +int32 design_rule_width
    +int32 path_width
    +PlanarGeometry geometry
  }
  class DesignWire {
    +vector~uint32~ order
    +vector~CompactRouteSegment~ segments
    +vector~CompactRouteVia~ vias
    +vector~CompactRoutePatch~ patches
    +ShapeHandle shapeHandle(index)
  }
  class CxxGeometryProjection {
    +queryViewport()
    +hitTest()
    +projectPin()
    +projectVia()
    +invalidate(epoch)
  }
  Point <-- Polygon
  PlanarGeometry *-- Rect
  PlanarGeometry *-- Polygon
  LayerGeometry *-- PlanarGeometry
  LibraryObsLayerClause *-- PlanarGeometry
  DesignBlockage *-- PlanarGeometry
  DesignFill *-- PlanarGeometry
  TechViaGeometry *-- "3" PlanarGeometry
  TechLayerId <-- LayerGeometry
  TechLayerId <-- LibraryObsLayerClause
  LibraryMasterPort *-- LayerGeometry
  DefFloorplanExtensions *-- LayerGeometry : slots
  LibraryMasterObs *-- LibraryObsLayerClause
  CxxGeometryProjection ..> LibraryMasterPort
  CxxGeometryProjection ..> LibraryMasterObs
  CxxGeometryProjection ..> DesignWire
```

Port 和 OBS 的每条层声明内嵌一个 PlanarGeometry。Blockage、Fill 和 Slot 使用同一值类型。层、间距、掩码等属性归属各自的业务记录。Region 只存矩形，Via Fill 的落点单独保存。Wire 仍是业务实体上的紧凑组件。图中的 `ShapeHandle` 只接受紧凑 Wire 编码。运行时读写、服务通知和 CXX 拾取共用这一身份。旧 GeometryEntity 转换路径已删除。

## 公共值类型和 Boost 适配

```mermaid
classDiagram
  class EccdbPointTraits {
    <<Boost.Geometry traits>>
    +tag = point_tag
    +coordinate_type = int32_t
    +coordinate_system = cartesian
  }
  class EccdbRectTraits {
    <<Boost.Geometry traits>>
    +tag = box_tag
    +point_type = Point
    +closure = closed
  }
  class EccdbPolygonTraits {
    <<Boost.Geometry traits>>
    +tag = ring_tag
    +point_type = Point
    +closure = open
    +point_order = fixed per ring view
  }
  Point --> EccdbPointTraits
  Rect --> EccdbRectTraits
  Polygon --> EccdbPolygonTraits
```

Boost traits 只描述如何访问坐标。`Rect::normalized()`、DBU 溢出、边界接触是否算相交、Polygon 的源点序和错误消息仍由 ECCDB 自己规定。没有孔洞的 LEF/DEF 轮廓使用 ring。需要孔洞的布尔运算结果以后可以转换成 Boost polygon，但不应把临时算法结果反向写成源几何。

## 查询路径

```mermaid
sequenceDiagram
  participant Caller as iRT/iDRC/iRCX/iEMIR/CXX
  participant Physical as PhysicalDesignService
  participant Owners as Library / Tech / Design
  participant Routing as DesignRoutingStorage
  alt 放置后的 Pin / OBS 或 Via 轮廓
    Caller->>Physical: 请求投影
    Physical->>Owners: 读取局部轮廓、层和放置
    Owners-->>Physical: 源值
    Physical-->>Caller: 回调返回 DBU 坐标
  else 紧凑 Wire 或 SPECIALNET 条款
    Caller->>Routing: 按 Net 遍历
    Routing-->>Caller: 按源顺序返回段、句柄或条款
  end
```

放置后的 Pin/OBS 坐标由物理服务或 CXX backend 使用实例 origin、orientation 和 Master 尺寸计算。ECCDB 不把每个实例的投影重新保存为几何实体。

## 编辑和失效路径

```mermaid
sequenceDiagram
  participant UI as Rust Viewer
  participant Backend as CXX backend
  participant DB as ECCDB
  participant Cache as CXX index/cache
  UI->>Backend: edit command and expected revision
  Backend->>DB: validate source owner and mutation
  alt valid and revision matches
    DB-->>Backend: mutation result and new epoch
    Backend->>Cache: remove affected owner and rebuild lazily
    Backend-->>UI: new selection and render batch
  else stale or protected
    DB-->>Backend: typed rejection
    Backend-->>UI: error and unchanged design
  end
```

Port/OBS 的组件替换只影响 Master 局部轮廓及依赖它的实例投影。Wire/PDN/Via 编辑影响 Wire、Net 和 CXX Shape 索引。缓存失效按 owner 和 geometry epoch 处理，不依赖独立 primitive entity 的删除日志。

## 迁移后的目录关系

```mermaid
flowchart LR
  Common[storage/common
  Point Rect Polygon
  Boost traits and algorithms]
  Tech[storage/tech
  Via definitions and layer rules]
  Library[storage/library
  Port OBS Master components]
  Design[storage/design
  Net Wire Instance Fill Blockage]
  Physical[service/geometry
  placed Pin OBS and Via traversal]
  Backend[Studio CXX backend
  projection index LOD cache edit]
  Index["index / spatial query and R-tree"]
  Ops["adapters/common / rectangle decomposition"]
  Common --> Index
  Common --> Ops
  Index --> Backend
  Index --> Design
  Tech -->|TechIds| Library
  Tech -->|TechIds| Design
  Library -->|LibraryTypes| Design
  Common --> Tech
  Common --> Library
  Common --> Design
  Tech --> Physical
  Library --> Physical
  Design --> Physical
  Physical --> Backend
  Design --> Backend
```

Track/GCell 属于 `design/floorplan/storage`。Replay 和工具直接从 Floorplan 枚举网格。实例空间索引归 `design/netlist/storage`。通用空间查询结果和 Boost R-tree 类型归 `index`，Via 局部网格计算归 `tech/via_master`。DEF 放置变换在 `design/GeometryTransform.h`，边界校验在 `design/floorplan`，DEF Via 的定义与展开归 `design/routing/via`。Studio 的 Shape 索引由 CXX backend 维护。

## 格式读写和录制采集

```mermaid
flowchart LR
  File["LEF / DEF / gzip DEF"] <-->|格式转换| IO["io/lef 与 io/def"]
  IO <-->|源记录| Store["Tech / Library / Design"]
  Store --> Physical["PhysicalDesignService 只读物理遍历"]
  Physical --> Tools["iRT / iCTS / iFP / iDRC"]
  Tools -->|按各自职责提交| Store
  Physical --> Capture["src/replay 单次采集"]
  Capture <-->|局部中心和 Via 存在性| TermCache["本次采集的 MasterTerm 缓存"]
  Capture --> Frame["录制对象与稳定键"]
  Frame --> Viewer["Studio CXX 回放投影"]
  Store --> Viewer
  Viewer --> LOD["Studio Shape / LOD / 视口缓存"]
```

格式模块内部按工艺规则、库引脚、摆放、布线和压缩流组织。物理服务保持一个公开入口，实例及 Via 投影与 Net 查询各有实现文件。录制缓存随采集结束销毁，归档仍保存源记录。Viewer 的缓存生命周期独立。

```mermaid
classDiagram
  DesignNet "1" *-- "0..1" DesignNetGeometry
  DesignNetGeometry "1" *-- "*" DesignNetGeometryRecord : 源顺序
  class DesignNetGeometry {
    uint64 next_shape_id
  }
  class DesignNetGeometryRecord {
    uint64 local_id
    variant rectangle_or_polygon_or_via
  }
  DesignNetRouteGuides "1" *-- "*" DesignRouteGuide : values
  DesignNetTrackAssignments "1" *-- "*" DesignTrackAssignmentShape : values
  DesignRegion "1" *-- "*" Rect : rectangles
  DesignBlockage "1" *-- "1" PlanarGeometry : geometry
  DesignFill "1" *-- "1" PlanarGeometry : geometry
  PlanarGeometry "1" *-- "*" Rect : rects
  PlanarGeometry "1" *-- "*" Polygon : polygons
  DesignFill "1" *-- "*" Point : Via origins
  DesignFill "*" --> "0..1" DesignVia : DEF Via 引用
  DesignFill "*" --> "0..1" TechViaMaster : LEF Via 引用
  class DesignFill {
    uint32 flags
    uint32 mask
    uint64 source_order
  }
  DesignInstance "1" *-- "*" Rect : region_bounds
  DesignDieArea "1" *-- "*" Point : boundary
  DesignCoreArea "1" *-- "*" Point : boundary
```

区域与 Guide 等组件从 Design schema 20 开始按值保存。SPECIALNET 在 schema 21 保存有序记录与下一局部序号。schema 22 将 Fill 条款归同一个组件并保存条款序号。当前 schema 23 直接保存实例端点 flags。原始记录的有效性和编辑通知由所属 Store 与 Service 负责。

## 可信归档的打开与显式诊断

```mermaid
sequenceDiagram
  participant C as 调用方
  participant R as 三域或 v3 读取器
  participant L as LibraryStore
  participant D as DesignStore
  C->>R: 打开当前格式
  R->>R: 读取头、版本、区间和类型
  opt 拆分 v3
    R->>R: 核对外部域指纹
  end
  R->>L: 恢复组件和端点名称索引
  R->>R: 读入 Wire 时检查紧凑数组下标
  R->>D: bindBinaryLoadedRoot()
  D->>D: 绑定根，重建索引、端点序号和 Fill 计数
  R-->>C: 可读写的会话
  opt 测试或诊断明确要求
    C->>L: validateRestoredGeometry()
    C->>D: validate()
  end
```

## 删除判定时序

```mermaid
flowchart TD
  A[列出类型和调用方] --> B{是否需要独立跨操作身份?}
  B -- 是 --> C[保留业务 ID 或紧凑句柄]
  B -- 否 --> D[改为 owner 组件值成员]
  C --> E{是否改变持久字段?}
  D --> E
  E -- 是 --> F[升级对应版本并补往返与旧版本拒绝测试]
  E -- 否 --> G[迁移生产读写]
  F --> G
  G --> H{生产调用、SDK、测试和 CMake 是否归零?}
  H -- 否 --> I[继续迁移剩余调用方]
  H -- 是 --> J[删除 registry 分支并更新 daily]
```
