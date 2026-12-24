# EccDB 原生 C++ 开发指南

[架构设计](index.md) · **C++ 开发指南** · [API 参考](api.md) · [测试与验证](testing.md) · [性能报告](performance.md) · [English](../en/guide.md)

本文以[仓库中的 Sky130 HD 双与门设计](../../tests/fixtures/pdk-derived/sky130hd/input)为例，说明如何在独立 C++ 工程中使用 EccDB。示例读取 LEF 和 DEF，将实例 `u1` 向右移动一个放置间距，导出 DEF，再通过二进制文件恢复设计并验证连接。整个过程不依赖完整工艺库或 OpenDB。

## 1. 构建与安装

示例使用 C++20 编译器、CMake 3.21 或更高版本、Ninja 和包含 PFR 的 Boost 1.75 或更高版本。在 ecc-tools 根目录执行以下命令。安装目录和示例工程都位于 `build` 下，后续命令沿用当前终端中的 `repo` 和 `prefix`。

```bash
repo="$PWD"
prefix="$repo/build/eccdb-install"
cmake -S src/database/eccdb -B build/eccdb-api -G Ninja \
  -DECCDB_INSTALL_SDK=ON -DECCDB_BUILD_TESTS=OFF \
  -DECCDB_STANDALONE_LEF_DEF=ON -DCMAKE_INSTALL_PREFIX="$prefix"
cmake --build build/eccdb-api --parallel 4
cmake --install build/eccdb-api
mkdir -p build/eccdb-example
cd build/eccdb-example
```

在示例目录创建 `CMakeLists.txt`。`EccDB::database` 提供数据库对象和读写接口，`EccDB::core` 提供原生存储和服务。应用与安装包必须使用兼容的 C++ ABI 和一致的设计 ID 位宽。切换编译器或 `ECCDB_DESIGN_ENTITY_BITS` 时应使用新的构建目录。

```cmake
cmake_minimum_required(VERSION 3.21)
project(InspectDesign LANGUAGES CXX)
find_package(EccDB CONFIG REQUIRED COMPONENTS database core)
add_executable(inspect main.cpp)
target_compile_features(inspect PRIVATE cxx_std_20)
target_link_libraries(inspect PRIVATE EccDB::database EccDB::core)
```

## 2. 设计读写与验证

将以下代码保存为 `main.cpp`。样本中的 `link` 连接 `u0/X` 和 `u1/A`。程序在修改前先核对连接，移动后统计走线，并在重新打开设计后按名称查找对象。新数据库中的对象应使用新查询得到的 ID。

```cpp
#include <eccdb.h>
#include <instance/InstanceService.h>
#include <filesystem>
#include <iostream>

int main(int argc, char** argv)
{
  if (argc != 2 || !eccdb::Database::supportsLefDef()) return 1;
  const std::filesystem::path input{argv[1]};
  auto database = eccdb::Database::open({
      .input = eccdb::LefDefInput{
          .lef_files = {input / "tech.lef", input / "and2.lef"},
          .def_file = input / "and2.def",
      },
  });
  auto& context = database.context();
  const auto& design = context.design();
  const auto& netlist = design.netlistStorage();
  const auto instance = netlist.findInstance("u1");
  const auto net = netlist.findRegularNet("link");
  if (!instance || !net) return 2;
  const auto sink = netlist.findInstanceTerm(instance, "A");
  if (!sink || netlist.instanceTerm(sink).net != net) return 3;

  const auto before = netlist.instance(instance).origin;
  eccdb::InstanceService instances{context};
  instances.move(instance, 460, 0);
  const auto after = netlist.instance(instance).origin;
  std::cout << before.x << " -> " << after.x << ", endpoints: "
            << netlist.instanceTerms(net).size() << '\n';
  database.writeDef("edited.def");

  const auto& routing = design.routingStorage();
  std::size_t count = 0;
  for (const auto wire : routing.wireIds(net)) {
    routing.forEachShape(wire, [&](auto, const auto&, const auto*) { ++count; });
  }
  std::cout << "wire shapes: " << count
            << ", independent: " << routing.netShapes(net).size() << '\n';

  eccdb::BinaryFiles files{
      .technology = "technology.edb",
      .library = "library.edb",
      .design = "design.edb",
  };
  database.writeBinary(files);
  auto restored = eccdb::Database::open({.input = eccdb::BinaryInput{.files = files}});
  const auto& loaded = restored.context().design();
  loaded.validate();
  const auto& nets = loaded.netlistStorage();
  const auto moved = nets.findInstance("u1");
  const auto link = nets.findRegularNet("link");
  if (!moved || !link || nets.instance(moved).origin.x != 5060) return 4;
  const auto pin = nets.findInstanceTerm(moved, "A");
  if (!pin || nets.instanceTerm(pin).net != link) return 5;
}
```

编译示例并传入样本目录：

```bash
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH="$prefix"
cmake --build build
./build/inspect "$repo/src/database/eccdb/tests/fixtures/pdk-derived/sky130hd/input"
```

预期输出：

```text
4600 -> 5060, endpoints: 2
wire shapes: 1, independent: 0
```

`edited.def` 中 `u1` 的放置记录应为 `PLACED ( 5060 0 ) FN`。`link` 仍有两个实例引脚和一条导线图形，没有直接附属于网络的独立图形。程序正常退出表示重新打开设计后，`u1` 的位置及 `u1/A` 的网络连接符合预期。移动操作不会重新布线，金属接触情况需结合[几何变换](index.md#4-几何与布线表示)单独判断。

返回码 1 表示参数数量错误或未启用 LEF/DEF；2、3 表示输入对象或连接与样本不符；4、5 表示恢复后的设计不符合预期。文件读写和一致性检查抛出的异常不包含在这些返回码内。

## 3. 对象查询与修改

`Database::open` 返回的对象管理设计会话，`context()` 提供对该会话的访问。存储接口用于查询，实例、连接和布线服务负责协调修改及变更通知。工具应在释放会话前结束所有读写任务。移动构造 `Database` 不改变原会话地址；移动赋值会释放目标原有会话，使指向旧目标的引用失效。

| 操作 | 原生接口 | 使用约定 |
| --- | --- | --- |
| 查找实例、普通网或特殊网 | `findInstance`、`findRegularNet`、`findSpecialNet` | 未找到时返回空 ID。`findNet` 遇到同名时优先返回普通网 |
| 查询引脚 | `findInstanceTerm`、`instanceTerms`、`blockTerms` | 实例引脚和顶层引脚分别枚举；连接变化后重新获取列表 |
| 移动或放置 | `move`、`place`、`placeBatch` | `move` 使用相对位移；`place` 指定绝对位置、朝向和状态 |
| 替换库单元 | `swapMasterCompatible`、`replaceMaster` | 兼容替换保留引脚 ID 和连接；重建引脚后需重新查询 |
| 调整连接 | `reconnect`、`disconnect`、`replaceNetConnections` | 指定网络时只处理对应类别；单参数 `disconnect` 同时断开两种连接 |
| 遍历布线 | `forEachNetWireShape`、`forEachNetGeometry` | 前者遍历导线，后者遍历特殊网的独立图形 |

ID 非空只表示它不是空值。对象可能已被删除，重新使用缓存的 ID 前应在所属存储中调用 `contains`。接口返回的引用、指针和 `span` 不拥有数据；修改对应集合后应重新获取。布线回调中的解码结果只在本次回调内有效，需要长期保存时应复制所需字段。

接口定义：[网表查询](../../storage/design/netlist/storage/DesignNetlistStorage.h) · [实例修改](../../service/instance/InstanceService.h) · [连接修改](../../service/connectivity/ConnectivityService.h) · [布线遍历](../../storage/design/routing/storage/DesignRoutingStorage.h)。

## 4. 区域查询与并行读取

以下片段可在示例的 `instances.move` 前后分别执行一次，两个片段各用独立的花括号包围。查询窗口最初位于 `u1` 内；移动后，实例左边界已超过窗口右边界，因此两次命中数分别为 1 和 0。

```cpp
const eccdb::Rect window{4700, 100, 4800, 200};
const auto& index = design.instanceIndex();
index.prepare();
const auto hits = index.queryInstances(window);
std::cout << "hits: " << hits.size() << '\n';
```

`prepare()` 可提前建立索引。`queryInstances` 返回完整结果，`queryInstancesPrefix` 先限制候选数量，再对返回项排序。若需要准确总数，应确认 `truncated` 和 `cancelled` 均为假。

多个线程读取同一设计时，应在启动任务前取得只读守卫，并在所有任务完成后释放。以下片段可置于查询 `net` 之后、移动实例之前。应通过常量引用访问存储，避免调用要求写权限的重载。

```cpp
{
  const auto frozen = context.freezeReads();
  const auto& frozen_design = context.design();
  const auto& pins = frozen_design.netlistStorage();
  const auto members = pins.instanceTerms(net);
  if (members.size() != 2) return 6;
}
```

只读期间通过服务写入会抛出 `std::logic_error`。观察者回调也不能重入同一上下文执行写操作。需异步处理变更时，应复制所需 ID 和旧值，并在销毁观察者前注销订阅。

## 5. 文件格式与会话移交

| 用途 | 接口与输入 |
| --- | --- |
| 交换物理设计 | `LefDefInput` 读取工艺与单元 LEF，再读 DEF。`writeDef` 输出设计，配套的 LEF 需单独保留 |
| 导入结构化网表 | `LefVerilogInput` 用 LEF 定义单元，用 Verilog 描述连接，可指定 `top_module`。不自动产生放置和布线 |
| 重复加载同一设计 | `writeBinary` 保存工艺、库、设计三个文件。`BinaryInput` 读取同一批次的文件 |
| 保存包含层次和分析结果的会话 | `BinaryV3Archive::save` 和 `load` 写入、恢复 v3 整包 |

`Config::binary_cache` 在文本导入成功后写出快照，不会自动选择已有文件。再次打开时需使用 `BinaryInput` 并省略缓存选项。三个文件依次写出，保留旧版本时应先将新文件写入独立目录并完成回读验证。导入诊断可通过 `database.diagnostics()` 查看。

使用 v3 时，在示例文件顶部增加以下头文件，并将后面的代码放在 `main` 末尾。`takeSession()` 把会话从 `database` 移交给 `session`，之后通过接收方访问设计。

```cpp
#include <binary/v3/BinaryV3Archive.h>
#include <utility>
```

```cpp
using Archive = eccdb::binary_v3::BinaryV3Archive;
auto session = std::move(database).takeSession();
Archive::save("design.bundle", *session);
auto copy = Archive::load("design.bundle");
copy->design().validate();
```

若分开保存各部分，恢复单元库时需提供工艺文件，恢复设计时需同时提供工艺和库。通过 `BinaryDependencies` 向 [load](../../io/binary/v3/BinaryV3Archive.h) 提供依赖。只读取指定数据块时使用 [BinaryV3Reader](../../io/binary/v3/BinaryV3Reader.h)。

## 6. 布局工具集成

[PlaceSession](../../adapters/place/PlaceSession.h) 将设计转换为布局算法使用的坐标、尺寸和连接数组。`physicalTable()` 按可移动实例、固定实例及阻挡、顶层端口排列节点。样本中 `u0` 固定、`u1` 可移动，因此第一组坐标对应 `u1`，与 DEF 中的书写顺序不同。

`node_names` 与 `node_master_names` 分别记录节点名和库单元名。阻挡与顶层端口的库单元名为空。可移动节点数量为 `num_nodes - num_terminals - num_terminal_NIs`。提交位置前，应确认节点顺序与计算时一致；增删实例或改变可移动状态后，应重新取得物理表。

`applyPlacement` 要求 X、Y 数组等长，至少覆盖所有可移动节点且不超过节点总数。可选掩码与坐标数组等长。可移动单元的位置和尺寸包含预留区，写回时先加回左侧和底部偏移。

| 模式 | 坐标与朝向 |
| --- | --- |
| `global` | 向零截断，标准单元采用不低于目标 Y 的最近一行朝向；不调整到行坐标 |
| `row` | 取最近整数，只有 Y 与行坐标相等时才改变朝向 |
| `preserve` | 取最近整数，保留朝向 |
| `macro` | 只更新可移动宏块，取最近整数并保留朝向 |

[批量删除缓冲器](../../adapters/place/PlaceMutationEngine.cpp)在修改前检查实例、网络和约束。对串联的缓冲器，从负载侧开始逐级恢复连接，再删除多余的实例和网络。中途失败时按相反次序恢复对象、端点顺序和分组。若恢复本身失败，接口发出变更通知并重新抛出原异常，调用方应重新读取设计。
