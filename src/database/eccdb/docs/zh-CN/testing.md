# EccDB 测试与验证

[架构设计](index.md) · [C++ 开发指南](guide.md) · [API 参考](api.md) · **测试与验证** · [性能报告](performance.md) · [English](../en/testing.md)

默认回归使用源码内嵌输入和随仓库提供的样本。完整工艺库、比赛设计和实时 OpenDB 对照分别由独立测试组执行，避免本地开发依赖外部数据。测试脚本负责配置、构建、选测和结果汇总，不自动下载数据或安装工具。

## 1. 本地回归与测试分组

在仓库根目录执行以下命令。第一条检查环境，第二条运行默认回归，第三条只运行布线特征样本。除[编译依赖](guide.md)外，脚本还需要 Bash 4 以上、Python 3、GoogleTest 和 CTest 3.21 以上版本。

```bash
runner=src/database/eccdb/tests/tools/run_tests.sh
"$runner" doctor
"$runner" test
"$runner" test bundled --filter 'RouteMotif'
```

| 组 | 范围 | 构建目录 |
| --- | --- | --- |
| `local`（默认） | CTest 标签 `eccdb_core` 和 `eccdb_bundled` | 本地独立构建 |
| `bundled` | 仅 CTest 标签 `eccdb_bundled` | 本地独立构建 |
| `live-bundled` | `eccdb_live_bundled`，仓内 LEF/DEF 与实际 OpenDB 对照，是 `live` 的子集 | 本地独立构建 |
| `live` | `eccdb_live`，再含 Nangate45 语料及指定的布线设计；全组选测需 `OPENROAD_SOURCE_DIR` 和 `ECCDB_ROUTED_LEF`、`ECCDB_ROUTED_DEF` | 本地独立构建 |
| `external` | `eccdb_external`，GCD、iFP 历史结果对比及可选工具读回 | 外部独立构建 |
| `large` | `eccdb_large`，完整工艺库、大设计、ISPD 全尺寸用例 | 外部独立构建 |
| `stress` | `eccdb_stress`，程序生成的百万级实例、查询窗口和线段 | 本地独立构建 |
| `host` | `eccdb_host`，文件权限、扩展属性及 ACL | 本地独立构建 |

本地和外部测试分别使用 `build/eccdb-local` 和 `build/eccdb-differential`。可通过 `ECCDB_LOCAL_BUILD` 和 `ECCDB_DIFF_BUILD` 指定其他目录。`live-bundled` 是 `live` 的子集，`eccdb_differential` 标签也可能跨组，汇总结果时应按用例去重。

## 2. 差分测试方法

验证 DEF 导入导出时，比较的是设计内容。以 `link` 为例，导出前后都包含两个引脚，不能证明接线正确。还应核对两个引脚分别是 `u0/X` 和 `u1/A`，并比较走线所在层、坐标和过孔。测试按对照来源分为三类：

| 方法 | 比较对象 | 适用范围 |
| --- | --- | --- |
| 往返测试 | EccDB 读入原始 DEF 与重新读入导出 DEF 的结果 | 检查导出后是否丢失或改变数据 |
| 固定参考 | 导入结果与仓库中审定的 `golden` 文件 | 离线检查已知设计，结果不随本机工具版本变化 |
| 实时对照 | 使用同一版本 OpenDB 分别读取原始 DEF 和 EccDB 导出的 DEF | 检查两种实现对设计的解释是否一致 |

以下命令对相同的双与门样本先执行离线检查，再执行实时对照。实时对照需要配置 OpenDB Python 绑定或 `OPENDB_TCL`。OpenDB 只在测试时运行，不链接到 EccDB 中。

```bash
"$runner" test bundled --filter '^BundledTech/MiniCellTest'
"$runner" doctor live-bundled
"$runner" test live-bundled --filter '^BundledTech/MiniCellTest'
```

若只有固定参考不一致，先核对[样本清单](../../tests/fixtures/catalog.json)、工具版本和比较参数，不直接用本次输出替换参考文件。若两种对照均失败，从第一个不同的实例或网络开始，对照原始 DEF、导出 DEF 和[字段比较结果](../../tests/differential/StructuredDesignSemanticDiffer.h)。这些测试验证数据一致性，不代替物理规则检查。

## 3. 配置、筛选与结果

需要外部资源时，将[配置示例](../../tests/tools/test_config.example.sh)复制到仓库外，填写绝对路径，通过 `"$runner" --config /path/to/config.sh test live-bundled` 加载。命令行选项优先于配置文件，配置文件优先于环境变量。`"$runner" env` 输出实际配置。切换编译器应使用新的构建目录。

`list` 只从已有构建中列出用例。`list` 和 `test` 的 `--filter` 均使用 CTest 正则表达式。下例只运行 ISPD18 test1，不匹配 test10。去掉过滤条件会运行整个大型测试组，包括 ISPD19 test10。`--no-build` 仅适用于构建结果与当前源码一致的情况。

```bash
"$runner" build large
"$runner" list large
"$runner" test large --no-build --filter '^Ispd18/.*/test1( |$)'
```

按旧目标运行的 `unit`、`io`、`binary`、`diff`、`irt` 和 `idrc` 使用 GoogleTest 过滤模式，不支持 `list`。其中 `diff` 不区分设计规模，`--large` 也不控制所有 ISPD 用例。`irt` 和 `idrc` 使用根工程构建。`all` 是这些旧目标的组合，不等同于默认回归。

默认回归及上述分组表中的测试在失败、跳过或未匹配用例时返回非零状态。旧目标单独统计跳过项，可用 `--strict` 将跳过视为失败。每次运行都会创建独立目录，`commands.sh` 记录命令，编号日志和 XML 保留用例详情，`summary.json` 汇总结果。可用 `--output` 指定父目录。

直接使用 CTest 时，应以完整标签筛选，避免 `bundled` 同时匹配实时对照。以下命令分别验证已构建的本地用例和测试工具本身。`--no-tests=error` 只检查空选择，不检查跳过。新增用例时同步核对[分类规则](../../tests/CTestTiers.cmake.in)。

```bash
ctest --test-dir build/eccdb-local -L '^eccdb_(core|bundled)$' --no-tests=error --output-on-failure
python3 -m unittest discover -s src/database/eccdb/tests/tools
```

## 外部数据来源与准备

以下数据仅供对应的外部测试使用。示例中的 `/path/to/workspace` 表示本地工作目录。`ECCDB_TEST_DATA_ROOT` 应设为包含 `scripts/foundry` 的工作目录，修改后需要重新配置和编译。仓库内的[测试样本与参考文件](../../tests/fixtures/README.md)不依赖这个目录。

| 数据/工具 | 官方仓库或发布入口 | 推荐位置/配置 |
| --- | --- | --- |
| OpenROAD / OpenDB 源码、外部 Nangate45 及 GCD、AES、large01 语料 | [The-OpenROAD-Project/OpenROAD](https://github.com/The-OpenROAD-Project/OpenROAD) | `workspace/OpenROAD`；`OPENROAD_SOURCE_DIR` |
| OpenDB Python 对照环境 | 与上面同一 OpenROAD 源码构建；[官方构建说明](https://github.com/The-OpenROAD-Project/OpenROAD/blob/master/docs/user/Build.md) | `OpenROAD/bazel-bin/src/odb`；不使用同名 PyPI 包 |
| IHP130 / SG13G2 | [IHP-GmbH/IHP-Open-PDK](https://github.com/IHP-GmbH/IHP-Open-PDK) | `workspace/scripts/foundry/ihp130/ihp-sg13g2/libs.ref` |
| Sky130 原始 PDK | [google/skywater-pdk](https://github.com/google/skywater-pdk) | 原始 PDK 不直接提供测试所需的合并版 LEF 布局 |
| 本测试使用的 Sky130 LEF 集合 | [ecc-tools 仓库](https://github.com/openecos-projects/ecc-tools)，包含 `scripts/foundry/sky130` 的历史版本 | `workspace/scripts/foundry/sky130/lef` |
| ICS55 v2 工艺与标准单元 | [icsprout55-pdk](https://github.com/openecos-projects/icsprout55-pdk/tree/v2-2026.10.28-r1) | `ECCDB_ICS55_V2_ROOT` 指向包含 `prtech`、`IP` 和 `techfile` 的 PDK 根目录 |
| ICS55 v2 已布线 GCD | 本仓库 `test/fixtures/gcd/v2/input/harden_in.def.gz` | 二进制往返和 GDS 导出默认直接读取；仅更换输入时才设置 `ECCDB_ICS55_V2_GCD_DEF` |
| ISPD2018 比赛输入 | [ISPD2018 官网](https://www.ispd.cc/contests/18/)的 Benchmarks 表 | `workspace/reference/ispd2018` |
| ISPD2019 比赛输入 | [ISPD2019 官网](https://ispd.cc/contests/19/)的 Benchmarks 表 | `workspace/reference/ispd2019` |
| ISPD2019 最终参赛作品 | 同一官网的 Final Solution Files 表，实际文件托管于 Google Drive | `reference/ispd2019/solutions/extracted` |

比赛输入和最终参赛作品分别从官网的输入表和结果表获取。

### 大型参赛作品 test10 / 队伍 12

`test10_team12` 的差分测试和设计归档压力测试使用以下数据：

- 发布索引：[ISPD2019 官方比赛页面](https://ispd.cc/contests/19/)，Final Solution Files → `ispd19_test10` → `test10.tgz`。
- 实际下载：[test10.tgz — Google Drive](https://drive.google.com/file/d/1DJfvEa3clBh-fQxO2vasjzk-tljPyxIK/view?usp=sharing)。
- Drive 文件编号：`1DJfvEa3clBh-fQxO2vasjzk-tljPyxIK`。
- 所需包内文件：`test10/def/12.t10.def`；官方页面将队伍 12 对应为 NTUidRoute（第二名）。

它是最终布线结果，和输入包 **`ispd19_test10.tgz` 是两个不同的文件**。输入包提供 LEF、原始 DEF 和布线引导文件；作品包提供提交的布线后 DEF 与评分报告。测试还需要从输入包取得 `ispd19_test10.input.lef`。

可在浏览器下载，也可使用 [gdown 官方工具](https://github.com/wkentaro/gdown)。通过 `uv tool run` 临时运行工具，包索引沿用国内镜像，不需要安装到项目虚拟环境中：

```bash
workspace=/path/to/workspace
ispd19_root="$workspace/reference/ispd2019"
mkdir -p "$ispd19_root/solutions/extracted" "$ispd19_root/input"

UV_INDEX_URL=https://pypi.tuna.tsinghua.edu.cn/simple \
  uv tool run --from gdown gdown --fuzzy \
  'https://drive.google.com/file/d/1DJfvEa3clBh-fQxO2vasjzk-tljPyxIK/view?usp=sharing' \
  -O "$ispd19_root/test10.tgz"

gzip -t "$ispd19_root/test10.tgz"
# 仅提取差分需要的队伍 12；若需全部参赛作品，省略最后的 member 参数。
tar -xzf "$ispd19_root/test10.tgz" \
  -C "$ispd19_root/solutions/extracted" test10/def/12.t10.def
```

如果 Drive 报配额/访问错误，先通过上面的官方页面和浏览器链接确认下载；GitHub 镜像不会自动代理 Google Drive。仅 `curl -L` 后得到一个 HTML 确认页不能算下载成功，所以要用 `gzip -t` 核验。

[OpenDB 差分](../../tests/differential/OpenDbDesignDifferentialTest.cpp) 和 [设计归档压力测试](../../tests/io/binary/DesignBinaryDatabaseArchiveTest.cpp) 通过[同一入口](../../tests/common/IspdFixture.h)解析 `ECCDB_ISPD19_ROOT`。LEF 和 DEF 分别优先使用扁平目录的文件，缺失时才查找对应的归档目录。允许输入和解答按不同布局解压，不用创建符号链接。

| 文件 | 扁平布局（优先） | 归档布局 |
| --- | --- | --- |
| LEF | `ispd19_test10/ispd19_test10.input.lef` | `input/ispd19_test10/ispd19_test10.input.lef` |
| 参赛 DEF | `test10/def/12.t10.def` | `solutions/extracted/test10/def/12.t10.def` |

这两项大测仍读取完整文件；日常只验证行轨、连接、过孔与补丁矩形时可直接运行仓内 [route-motifs](../../tests/fixtures/README.md#布线特征样本)。

### ISPD2018/2019 输入包

官方链接示例：

- [ISPD18 sample](https://www.ispd.cc/contests/18/ispd18_sample.tgz)
- [ISPD18 test10](https://www.ispd.cc/contests/18/ispd18_test10.tgz)
- [ISPD19 sample3](https://ispd.cc/contests/19/benchmarks/ispd19_sample3.tgz)
- [ISPD19 test10 输入包](https://ispd.cc/contests/19/benchmarks/ispd19_test10.tgz)

路径规律来自官网链接：2018 在 `/contests/18/` 下，2019 在 `/contests/19/benchmarks/` 下。历史全量语料包含 2018 的 sample/sample2/sample3、test1–10，以及 2019 的 sample/sample2/sample3/sample4、test1–10。可同时保留原始 `.tgz` 和解压结果以便复现。

以下命令仅下载并解压一个 ISPD19 输入包：

```bash
workspace=/path/to/workspace
ispd19_root="$workspace/reference/ispd2019"
case_name=ispd19_test10
mkdir -p "$ispd19_root"
curl --fail --location --retry 3 \
  "https://ispd.cc/contests/19/benchmarks/$case_name.tgz" \
  --output "$ispd19_root/$case_name.tgz"
gzip -t "$ispd19_root/$case_name.tgz"
tar -tzf "$ispd19_root/$case_name.tgz"   # 查看包内目录层级
tar -xzf "$ispd19_root/$case_name.tgz" -C "$ispd19_root"
```

测试期望 `$ispd19_root/$case_name/$case_name.input.{lef,def}`；解压时避免重复嵌套同名目录。`guide` 不是数据库导入差分的必需输入。样例中的正反例不能替代 test10 的最终参赛作品。

### OpenROAD / OpenDB

源码仓库：[OpenROAD](https://github.com/The-OpenROAD-Project/OpenROAD)。建议固定与测试兼容的 tag/commit，并在结果中记录版本，避免依赖浮动的 master。

新机器可先获取源码和子模块：

```bash
git clone --recursive https://github.com/The-OpenROAD-Project/OpenROAD.git \
  /path/to/workspace/OpenROAD
```

原始 `.lef/.def/.au` 语料来自此源码；OpenDB Python 模块需要额外构建，仅克隆源码不会生成 `_odb.so`。先按所选版本的官方构建说明准备依赖。如果所选版本的 `src/odb/BUILD` 提供 `odb_py` 和 `_odb.so` 目标，可在 OpenROAD 根目录构建：

```bash
bazel build //src/odb:odb_py
```

若使用不同版本/CMake 构建，按实际产物调整下面变量，不必强行使用 Bazel 路径：

```bash
export OPENROAD_SOURCE_DIR=/path/to/workspace/OpenROAD
export OPENDB_PYTHON=/usr/bin/python3
export OPENDB_PYTHON_MODULE_DIR="$OPENROAD_SOURCE_DIR/bazel-bin/src/odb"
export OPENDB_PYTHONPATH="$OPENDB_PYTHON_MODULE_DIR"
PYTHONPATH="$OPENDB_PYTHONPATH${PYTHONPATH:+:$PYTHONPATH}" \
  "$OPENDB_PYTHON" -c 'import odb; print(odb.__file__); print(odb.dbDatabase.create())'
```

Python ABI 必须与 `_odb.so` 匹配，请用上面的命令验证实际导入。EccDB 测试不会自动编译/更新你的 OpenROAD。

### IHP130

仓库：[IHP-GmbH/IHP-Open-PDK](https://github.com/IHP-GmbH/IHP-Open-PDK)。固定版本示例：`68eebafcd9b2f5e92c69d37a8d3d90eb266550f5`。

首次准备示例：

```bash
workspace=/path/to/workspace
mkdir -p "$workspace/scripts/foundry"
git clone https://github.com/IHP-GmbH/IHP-Open-PDK.git \
  "$workspace/scripts/foundry/ihp130"
git -C "$workspace/scripts/foundry/ihp130" checkout \
  68eebafcd9b2f5e92c69d37a8d3d90eb266550f5
```

克隆根必须是 `foundry/ihp130`，因为仓库自身已经含有 `ihp-sg13g2/`。测试使用标准单元、IO 和 SRAM 的 LEF，完整文件清单来自 [LefPdkCorpus.h](../../tests/differential/LefPdkCorpus.h)。

### Sky130 合并版 LEF

上游原始 PDK：[google/skywater-pdk](https://github.com/google/skywater-pdk)。完整工艺测试需要 HD/HS 合并版 LEF、IO、SRAM 等经过整理的文件集合；仅克隆原始 PDK 并不能保证出现 `sky130_fd_sc_hd_merged.lef` 等同名文件。

如果仓库历史包含 `scripts/foundry/sky130`，可选定包含该目录的提交，将测试数据导出到独立的数据目录：

```bash
workspace=/path/to/workspace
repo="$workspace/ecc-tools"
git -C "$repo" log --oneline --all -- scripts/foundry/sky130
revision=REVISION_WITH_SKY130_DATA # 替换为包含该目录的实际 tag/commit
git -C "$repo" cat-file -e "$revision^{commit}"
git -C "$repo" archive "$revision" scripts/foundry/sky130 \
  | tar -x -C "$workspace"
```

可用历史取决于仓库版本。若没有相应历史对象，应按 `LefPdkCorpus.h` 的完整清单准备兼容的 LEF；上游原始 PDK 地址不能替代合并版 LEF 集合的准备步骤。

`ECCDB_TEST_DATA_ROOT` 仍设置为 `workspace`。外部数据可以与源码分开存放，无需将整个 `scripts`、`reference` 复制进源码目录。
