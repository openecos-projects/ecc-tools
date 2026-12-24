# EccDB API 参考

[架构设计](index.md) · [C++ 开发指南](guide.md) · **API 参考** · [测试与验证](testing.md) · [性能报告](performance.md) · [English](../en/api.md)

直接访问网表、布线和空间索引时，使用原生 C++ 接口；需要通过共享库批量交换布局数据时，可使用 C++ SDK 或直接调用 C ABI。SDK 封装了 C ABI 的句柄和错误处理，`eccdb::sdk::Database` 与原生的 `eccdb::Database` 是两个不同的类型。

| 接口 | CMake 目标 | 入口 | 按名称查找实例未命中时 |
| --- | --- | --- | --- |
| [原生 C++](#1-原生数据库与会话) | `EccDB::database`、`EccDB::core` | [eccdb.h](../../eccdb.h) | `netlist.findInstance(name)` 返回空 `DesignInstanceId` |
| [C++ SDK](#3-c-sdk) | `EccDB::sdk` | [eccdb/sdk/Sdk.hpp](../../include/eccdb/sdk/Sdk.hpp) | `db.design().findInstance(name)` 抛出 `eccdb::sdk::Error`，`status()` 为 `ECCDB_ERR_NOT_FOUND` |
| [C ABI](#4-c-abi) | `EccDB::c` | [eccdb_db.h](../../bindings/c/include/eccdb_c/eccdb_db.h)、[eccdb_design.h](../../bindings/c/include/eccdb_c/eccdb_design.h) | `eccdb_find_instance(db, name, &id)` 返回 `ECCDB_ERR_NOT_FOUND` |

坐标、宽度和位移以数据库单位（DBU）表示。ID 只在所属数据库内使用，重新打开文件后应按名称重新查找。下文列出常用调用及其返回值，省略部分类型限定和重载。各节链接指向完整声明。安装及原生 C++ 完整示例见[开发指南](guide.md)。

## 1. 原生数据库与会话

[Database](../../database/Database.h) 持有一个会话，只能移动，不能复制。`Database::open(const Config&)` 返回数据库对象。[Config](../../database/DatabaseConfig.h) 的 `input` 从以下三种类型中选一种：

| 输入类型 | 参数与约束 |
| --- | --- |
| `LefDefInput` | `lef_files` 至少包含一个 LEF，可合并或分开提供工艺与单元定义；`def_file` 指定设计。`Database::supportsLefDef()` 返回当前构建是否支持该导入路径 |
| `LefVerilogInput` | `lef_files` 提供单元定义，`verilog_file` 提供结构化网表，`top_module` 可留空。导入不生成布局或布线 |
| `BinaryInput` | `files` 中的 `technology`、`library`、`design` 必须是同一快照的三个不同文件。不能同时设置 `binary_cache` |

文本导入时，设置 `Config::binary_cache` 会在导入成功后写出快照，不会优先读取已有缓存。空路径、空 LEF 列表或重复的二进制文件路径会引发 `std::invalid_argument`。文件读取和解析失败也会抛出异常；`diagnostics()` 用于查看已返回的数据库所记录的导入信息。

| 调用 | 返回值及影响 |
| --- | --- |
| `db.diagnostics()` | `const std::vector<ImportDiagnostic>&`，各条记录包含 `source`、`statement` 和 `occurrence_count` |
| `db.importVerilog(file, top_module)` | 返回 `VerilogNetlistImportResult`。使用已加载的单元库建立实例与引脚，默认顶层名为空 |
| `db.writeDef(path)` | 输出设计 DEF，不包含配套的 LEF |
| `db.writeBinary(files)` | 依次写出工艺、库和设计。已有会话也可调用 `Database::writeBinary(session, files)` |
| `db.context()` | 返回借用的 `DatabaseContext&`。移动构造保留会话；移动赋值会使原目标会话的引用失效 |
| `std::move(db).takeSession()` | 返回 `std::unique_ptr<ChipSession>`，将所有权交给调用方。此后在原对象上调用 `context()` 会抛出 `std::logic_error` |

[DatabaseContext](../../service/context/DatabaseContext.h) 的 `design()` 返回 [DesignStore](../../storage/design/DesignStore.h) 的引用。`technology()` 与 `library()` 分别返回 [TechStore](../../storage/tech/TechStore.h) 和 [LibraryStore](../../storage/library/LibraryStore.h) 的指针。仅用设计构造上下文时，这两个指针可能为空。工艺层和过孔原型分别通过 `routingLayerStorage()`、`viaMasterStorage()` 访问；库单元和库引脚分别通过 `cellMasterStorage()`、`masterTermStorage()` 访问。

## 2. 原生查询与修改

通过 `const auto& design = db.context().design()` 取得只读设计。查询结果中的引用和 `span` 借用存储，修改对应集合后需要重新获取。返回的 `vector` 拥有列表本身，不延长其中对象的生命周期。

### 网表与布线

以下网表方法属于 `design.netlistStorage()`，完整声明见 [DesignNetlistStorage](../../storage/design/netlist/storage/DesignNetlistStorage.h)。

| 调用 | 返回值与查询范围 |
| --- | --- |
| `findInstance(name)`、`instance(id)` | 先查 `DesignInstanceId`，再按有效 ID 取得 `const DesignInstance&`。缓存的 ID 可用 `contains(id)` 检查 |
| `findInstanceTerm(instance, name)` | 返回该实例上的 `DesignInstanceTermId`。`instanceTerm(id).net` 是普通网连接，`special_net` 是特殊网连接 |
| `findNet(name)` | 返回 `DesignNetId`。同名时优先普通网；指定类别用 `findRegularNet(name)` 或 `findSpecialNet(name)` |
| `instanceTerms(instance)` | 返回该实例的全部引脚 ID，包括未连接的引脚 |
| `instanceTerms(net)`、`blockTerms(net)` | 分别返回网络的实例引脚和顶层引脚 ID 视图。统计端点时应将两者相加 |
| `instances()`、`regularNets()`、`specialNets()` | 返回各类对象的 ID 向量。只读取数量时可直接调用 `instanceCount()` 统计实例 |

[DesignRoutingStorage](../../storage/design/routing/storage/DesignRoutingStorage.h) 将导线内的图形与直接附属于网络的图形分开存储。`design.routingStorage().wireIds(net)` 返回导线 ID 视图。`forEachShape(wire, visitor)` 遍历一条导线，`forEachNetWireShape(net, visitor)` 遍历该网的全部导线。特殊网还应通过 `netShapes(net)` 或 `forEachNetGeometry(net, visitor)` 读取独立图形。需要保留回调中的解码结果时，应在回调返回前复制。

[空间索引](../../storage/design/netlist/storage/DesignInstanceSpatialIndex.h)的 `design.instanceIndex().queryInstances(box)` 返回完整的实例 ID 向量。`queryInstancesPrefix` 限制候选数量，结果中的 `truncated` 或 `cancelled` 为真时，不能用本次返回的数量代表全部命中数。

### 设计修改与并行读取

用 `db.context()` 构造 [InstanceService](../../service/instance/InstanceService.h) 和 [ConnectivityService](../../service/connectivity/ConnectivityService.h)。服务在修改时维护相关对象和索引。下表中的 `term` 可以是实例引脚或顶层引脚。

| 服务 | 调用 | 修改范围 |
| --- | --- | --- |
| `InstanceService` | `move(id, dx, dy)` | 在当前原点上加位移，不重新布线 |
| `InstanceService` | `place(id, origin, orientation, status)`、`placeBatch(placements)` | 写入绝对位置、朝向和放置状态。批量参数为 `std::span<const InstancePlacement>`，发布前检查整批数据 |
| `InstanceService` | `swapMasterCompatible(id, master)`、`replaceMaster(id, master, preserve_pins)` | 兼容替换保留引脚 ID；需要重建引脚时，`preserve_pins` 默认为真，按名称恢复匹配连接。重建后重新查找引脚 |
| `ConnectivityService` | `reconnect(term, net, allowed_source_nets)` | 只替换与目标网同类的连接。可选来源列表非空时，原有同类连接必须来自列表中的网 |
| `ConnectivityService` | `disconnect(term, net)`、`disconnect(term)` | 前者只断开匹配的连接，后者同时断开普通网和特殊网 |
| `ConnectivityService` | `disconnectAll(net)`、`deleteNet(net)` | 前者保留网络及布线，后者删除网络及其拥有的对象，返回 `bool` |

`context.revision()` 返回已发布变更的版本号。并行读取时，保存 `context.freezeReads()` 返回的守卫，直到所有读取线程结束。冻结期间服务写入会抛出 `std::logic_error`。`addObserver(observer)` 注册同步观察者；回调中的 ID 列表只在回调期间有效。应在销毁观察者前调用 `removeObserver(observer)`。

## 3. C++ SDK

使用 `find_package(EccDB CONFIG REQUIRED COMPONENTS sdk)`，链接 `EccDB::sdk`，并包含 `<eccdb/sdk/Sdk.hpp>`。下表中的 `db` 为 [eccdb::sdk::Database](../../include/eccdb/sdk/Database.hpp)。数据库必须比从它取得的视图、事务和编辑会话存活得更久。

| 调用 | 参数与结果 |
| --- | --- |
| `Database::openLefDef(lefs, def)`、`Database::openLefVerilog(lefs, file, top)` | `lefs` 是 `std::span<const std::filesystem::path>`，`top` 可省略。两者均返回 SDK 数据库 |
| `Database::openBinaryV3(path, mask, techDep, libDep)` | 默认完整加载。单独加载库时提供工艺依赖，加载设计时提供工艺和库依赖。`LoadMask::kGlobalOnly` 可读取概要，`kNetlistOnly` 还支持名称查询 |
| `db.writeBinaryV3(path, domain, codec)` | 默认写入未压缩的整包。也可指定单个数据域；其他导出接口为 `writeDef`、`writeVerilog`、`writeGds`、`writeAbstractLef`、`writeMacroTcl` |
| `db.designInfo()` | `DesignInfo` 包含 `name`、`dbuPerMicron`、`instanceCount`、`netCount` 和 `wireCount` |
| `db.tech().layerByName(name)`、`db.library().cellMasterByName(name)` | 返回 `TechLayerInfo` 或 `CellMasterInfo`。元数据中的字符串和数组只借用到同一数据库的下一次调用，跨调用使用前先复制 |
| `db.design().getInstance(id)` | 返回 `InstanceInfo`，包括原型 ID、名称、原点、朝向和状态。用 `placeInstance(id, origin, orient, status)` 写入绝对位置 |
| `db.geometry().queryInstancesInRect(bounds, capacity)` | 返回 `QueryResult<InstanceId>`。`ids` 最多包含 `capacity` 个 ID；`truncated` 为真表示还有命中，可扩大容量后重新查询 |

[编辑接口](../../include/eccdb/sdk/Editors.hpp)提供两种提交方式。`beginTransaction()` 适用于一组直接在数据库上执行的读写，须在发起线程提交或回滚，其他线程访问会发生冲突。`beginEditSession(expectedRevision)` 用于累积实例位移，`commit()` 一次应用并返回 `DeltaEvents`。如果版本已改变，调用会报告 `ECCDB_ERR_CONFLICT`，此时应放弃旧会话，重新读取设计后计算位移。

以下程序以[双与门样本目录](../../tests/fixtures/pdk-derived/sky130hd/input)为唯一参数。提交后应输出 `4600 -> 5060`，并通过 `getInstance` 复核新坐标。

```cpp
#include <eccdb/sdk/Sdk.hpp>
#include <array>
#include <filesystem>
#include <iostream>

int main(int argc, char** argv)
{
  if (argc != 2) return 1;
  try {
    const std::filesystem::path input{argv[1]};
    const std::array lefs{input / "tech.lef", input / "and2.lef"};
    auto db = eccdb::sdk::Database::openLefDef(lefs, input / "and2.def");
    const auto revision = db.revision();
    const auto instance = db.design().findInstance("u1");
    auto edit = db.beginEditSession(revision);
    edit.moveInstance(instance, 460, 0);
    const auto events = edit.commit();
    if (events.deltas().size() != 1) return 2;
    const auto& change = events.deltas().front();
    std::cout << change.before.x << " -> " << change.after.x << '\n';
    return db.design().getInstance(instance).origin.x == 5060 ? 0 : 3;
  } catch (const eccdb::sdk::Error& error) {
    std::cerr << error.status() << ": " << error.what() << '\n';
    return 4;
  }
}
```

批量读取时，`db.exportPlacementBatch()` 返回 [PlacementBatch](../../include/eccdb/sdk/Views.hpp)。`instanceIds()`、`x()`、`y()`、`orient()` 按相同行号对应同一个实例。`exportInstanceViewBatch()` 还提供原型 ID 和名称，名称由 `nameOffsets()` 中相邻两个偏移在 `names()` 中界定。批次拥有这些数组，数据库关闭后仍可读；释放批次后，借用的数组视图失效。

`db.applyPlacementBatch(ids, x, y, orient)` 只接受原数据库的实例标识。两列坐标必须与 ID 列等长，朝向列可省略，否则也必须等长。列长度不匹配时会抛出 [Error](../../include/eccdb/sdk/Error.hpp)，状态为 `ECCDB_ERR_INVALID_ARGUMENT`。

## 4. C ABI

使用 `find_package(EccDB CONFIG REQUIRED COMPONENTS c)` 并链接 `EccDB::c`，或通过 `pkg-config --cflags --libs eccdb_c` 获取编译和链接参数。返回 `eccdb_status_t` 的函数只在返回 `ECCDB_OK` 时提供有效输出。失败后，在同一线程下一次返回状态的调用前读取 `eccdb_last_error_message()`，包括调用 `eccdb_close` 前。

以下 C11 示例按顺序接收 `tech.lef`、`and2.lef`、`and2.def` 三个文件路径。查到 `u1` 并关闭数据库后，程序返回 0。`eccdb_str_view_t` 的长度按字节计算，不要求末尾有空字符。

```c
#include <eccdb_db.h>
#include <eccdb_design.h>
#include <stdio.h>

int main(int argc, char** argv)
{
  if (argc != 4) return 1;
  const char* lefs[] = {argv[1], argv[2]};
  eccdb_db_t* db = NULL;
  eccdb_status_t status = eccdb_open_lef_def(2, lefs, argv[3], &db);
  if (status != ECCDB_OK) {
    fprintf(stderr, "%s\n", eccdb_last_error_message());
    return 2;
  }
  eccdb_instance_id_t instance;
  status = eccdb_find_instance(db, (eccdb_str_view_t){"u1", 2}, &instance);
  if (status != ECCDB_OK) fprintf(stderr, "%s\n", eccdb_last_error_message());
  const eccdb_status_t closed = eccdb_close(db);
  return status == ECCDB_OK && closed == ECCDB_OK ? 0 : 3;
}
```

| 声明 | 调用与所有权 |
| --- | --- |
| [eccdb_types.h](../../bindings/c/include/eccdb_c/eccdb_types.h) | 对象 ID 包含 `raw` 和 `db_cookie`，不能跨数据库使用。非批次字符串只借用到同一数据库的下一次调用 |
| [eccdb_db.h](../../bindings/c/include/eccdb_c/eccdb_db.h) | `eccdb_open_lef_def`、`eccdb_open_lef_verilog` 和 `eccdb_open_binary_v3` 通过输出参数返回句柄，用 `eccdb_close` 释放。`eccdb_revision(db)` 直接返回版本号，0 表示失败 |
| [eccdb_tech_lib.h](../../bindings/c/include/eccdb_c/eccdb_tech_lib.h) · [eccdb_design.h](../../bindings/c/include/eccdb_c/eccdb_design.h) | 查询工艺层、过孔、原型和引脚；通过 `eccdb_find_instance` 取得实例 ID，再用 `eccdb_get_instance` 读取实例属性 |
| [eccdb_geometry.h](../../bindings/c/include/eccdb_c/eccdb_geometry.h) | `eccdb_query_instances_in_rect` 将 ID 写入调用方缓冲区，并返回实际写入数和截断标志。编辑会话提交成功后用 `eccdb_delta_events_release` 释放变更数组，提交失败时用 `eccdb_edit_session_abort` 结束会话 |
| [eccdb_batch.h](../../bindings/c/include/eccdb_c/eccdb_batch.h) | 两类批次分别由 `eccdb_placement_batch_release` 和 `eccdb_instance_view_batch_release` 释放。导出的 Arrow 数组和模式各自调用其 `release` 回调 |
| [eccdb_packs.h](../../bindings/c/include/eccdb_c/eccdb_packs.h) | 读取或更新 DRC 记录，查询或清除时钟树摘要 |
