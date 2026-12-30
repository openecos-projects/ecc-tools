# EccDB 原生 C++ 接口

2026-12-12 工作树。原生 C++ 接口直接使用 Storage 中的类型和 ID。另有 C ABI、基于它的 C++ SDK 和 Rust 绑定。各入口的实际持有关系及后续建议见[整体架构审查](ECCDB_Core_Architecture_Review.zh-CN.md)。

## 对象读取与业务修改

```cpp
#include <eccdb.h>
#include <instance/InstanceService.h>

auto database = eccdb::Database::open({
    .input = eccdb::LefDefInput{
        .lef_files = {"technology.lef", "cells.lef"},
        .def_file = "design.def",
    },
});

auto& context = database.context();
auto& netlist = context.design().netlistStorage();
const eccdb::DesignInstanceId instance = netlist.findInstance("u1");
const eccdb::DesignInstance& value = netlist.instance(instance);
const eccdb::Point previous_origin = value.origin;

eccdb::InstanceService instances{context};
instances.move(instance, 100, 0);
```

`DesignInstance`、`DesignNet`、Term、Port 和 Wire 使用业务 ID。Wire 内的线段、Via、Patch 和独立点以紧凑记录保存，使用 ShapeHandle 寻址。常规读取可以借用组件、span 或逐条解码。

原生 Component 的字段约定仍需遵守，例如设置 Net 的 `weight` 时同时设置 `DesignNetFlag::kHasWeight`。业务 Service 沿用原生数据语义，不再经过另一套 DTO 的默认值或 flag 转换。

持久保存对象身份使用原生 ID。引用、指针、span 和 string_view 是短期借用；删除对象或改变对应存储后应重新取值。ID 仅在所属 Store/Registry 域内有意义，相同数值不表示来自同一数据库。

Instance、Connectivity、Floorplan、Constraint、Routing、Fill 等服务负责业务修改和 Context 通知。原生 Storage 提供导入、业务实现使用的低层写入。直接写 Store 不自动发布 Context 通知。实例邻域索引位于 ECCDB，Viewer 图形索引和概览由 Studio CXX backend 管理。

## 原生头与网表入口

只声明 ID 时引用 [design/DesignIds.h](../storage/design/DesignIds.h)、[library/LibraryTypes.h](../storage/library/LibraryTypes.h) 或 [tech/TechIds.h](../storage/tech/TechIds.h)。朝向见 [design/Orientation.h](../storage/design/Orientation.h)。需要布线源句柄时显式引用 [ShapeHandle.h](../storage/design/routing/component/ShapeHandle.h)。使用核心原生头的 CMake 消费者链接 EccDB::core，原生安装组件 storage_base 取代原 geometry 构建目标。

`netlist.instanceTerms(net)` 和 `netlist.blockTerms(net)` 分别枚举实例端点与设计顶层端点。`netlist.blockPins(block_term)` 才返回物理端口组。端点查询使用 instanceTerm、findInstanceTerm、blockTerm、findBlockTerm，删除旧 InstancePin 与 IoPin 同义接口。直接传入 DesignFill、DesignVia、DesignRegion、DesignBlockage、DesignDieArea 和 DesignCoreArea 源记录，原生调用方需随头文件更新并重编。

## InstanceTerm 身份与所有权

`DesignInstanceTerm` 是 DesignRegistry 中的独立实体组件，保存实例、库端点与连接 ID。`DesignInstanceTerms::values` 按 Master 端点顺序保存 TermId。Net 的端点列表引用这些 ID。

`findInstanceTerm(instance, name)` 查询库 Master 的名称索引，以序号和 MasterTerm ID 核对实例端点，必要时遍历回退。InstanceService 删除时断开连接、清理 Pin Access 和引用，再销毁所属 Term。兼容的 Master 替换保留 Term ID 与连接。

Instance 和 InstanceTerm 使用 `in_place_delete`，无关同类对象的删除不移动既有组件。调用方不得在持有借用指针时重排对应存储。删除对象、重置 Store 或替换会话后应重新取得引用。实例端口轮廓由共享库 Port 应用实例变换得到。

## 最小数据库持有容器

`Database` 负责：

- `open(Config)` 支持 LEF/DEF、LEF/Verilog 和原生三文件输入。
- `context()`：提供该数据库长期共享的原生 Context。
- `diagnostics()`：提供导入诊断。
- `writeDef()` / `writeBinary()`：导出当前原生数据。
- `supportsLefDef()`：查询构建是否包含直接文本导入器。

它不提供 Net/Instance/Pin/Wire 的 CRUD 转发，也不持有另一套对象副本。`Config` 只描述输入和可选 binary_cache；不再提供未实际接入的 PolygonMode/RuntimeOptions。

原生入口见 [Database.h](../database/Database.h) 和 eccdb.h。完整设计由 [ChipSession](../session/ChipSession.h) 持有三域、借用三域的 Context、层次与分析包。Database 内保存该会话的唯一所有权和导入诊断。

需要移交时包含 session/ChipSession.h，调用 `auto session = std::move(database).takeSession();`。移交后由接收者维持借用的生命周期。三文件写出可直接调用 `Database::writeBinary(*session, files)`。v3 完整恢复使用 `BinaryV3Archive::load(reader)`，需要层次及分析包时用 v3 持久化。

数据库持有 TechStore、LibraryStore 和 DesignStore。销毁顺序保证 Context 和 Design 先于 Library、Tech 释放。移动 `Database` 转移其内部持有指针，已经借用的 Context 和 Service 地址保持有效，但新持有者必须活得比这些借用更久。移动赋值会销毁目标原先持有的数据库，其旧借用也随之失效。

已有原生 Store 的工具直接构造 `DatabaseContext{technology, library, design}`；不需要制造一个借用型 Database facade。单线程 Context 不提供并发修改隔离，观察者不能重入业务写操作。

## 二进制与 DEF

```cpp
eccdb::BinaryFiles files{
    .technology = "technology.edb",
    .library = "library.edb",
    .design = "design.edb",
};
database.writeBinary(files);
database.writeDef("edited.def");
auto restored = eccdb::Database::open({
    .input = eccdb::BinaryInput{.files = files},
});
```

三个文件对应独立的技术、库和设计 Registry。`binary_cache` 在成功文本导入后写快照，不自动判断或命中已有缓存。读取 binary 时不能再指定文本导入缓存。

当前原生三文件版本为 Tech 13、Library 7、Design 23。v3 Netlist 1.2 保存实例端点标志。读取恢复名称、连接、Wire 顺序和约束等索引并验证源关系。[导入器](../io/binary/BinaryDatabaseImporter.cpp) 拒绝旧布局，请从原始 LEF、DEF 等重新导入。

## CMake 消费

```cmake
find_package(EccDB CONFIG REQUIRED)
target_link_libraries(my_tool PRIVATE EccDB::database EccDB::core)
```

`EccDB::core` 提供原生 Storage/Context/Service；`EccDB::database` 提供持有容器及其 IO 链接。调用方也可仅使用原生 Store 和对应 IO target，无需创建 Database。安装包传递原生头文件、EnTT、Boost 与 ID 位宽配置；消费者必须使用一致的 C++20/ABI 配置。

安装包按原生模块安装 `database/`、Storage、Service 和 IO 头。包消费者验证位于 `tests/package/consumer`。构建方法见 [BUILDING.md](../BUILDING.md)。

## Python 与 GUI

Python 的 [eccdb 子模块](../../../interface/python/py_eccdb/py_eccdb.cpp) 提供文本、三文件和 v3 入口。v3 可按需加载只读表。Studio ChipViewer 的 CXX backend 持有完整设计，负责投影、缓存和拾取。Rust 负责界面、交互和绘制。
