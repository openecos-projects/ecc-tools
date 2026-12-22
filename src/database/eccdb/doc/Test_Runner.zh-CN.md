# EccDB 测试脚本

脚本：[run_tests.sh](run_tests.sh)；配置示例：[test_config.example.sh](test_config.example.sh)。
数据源 GitHub、官网、Google Drive 下载地址和推荐布局见 [数据来源](Data_Sources.zh-CN.md)，也可运行 `./run_tests.sh sources`。
测试含义和 oracle 边界见 [差分测试指南](Differential_Testing.zh-CN.md)，性能指标见 [Benchmark README](../benchmarks/README.md)。

## 直接使用

```bash
cd /path/to/workspace/ecc-tools
RUNNER="$PWD/src/database/eccdb/doc/run_tests.sh"

"$RUNNER" doctor                   # 检查基础命令和 EnTT 头
"$RUNNER" test unit                # Geometry、Design/Service 单元测试
"$RUNNER" test io                  # unified Geometry 持久化与 DEF round-trip
"$RUNNER" test binary              # 二进制固定点；默认大用例会明确 SKIP
"$RUNNER" test diff                # DEF corpus 固定点、OpenROAD golden/OpenDB 差分
"$RUNNER" test irt --filter 'Wrap.*:SelfCheck.*'
"$RUNNER" test idrc
"$RUNNER" doctor benchmark         # 额外检查默认 sample3 LEF/DEF
```

`test` 默认先检查依赖、增量配置/构建，再执行。独立测试与根工程使用不同构建目录；不需要手动重复 export 或输入 CMake 参数。脚本可以从任何目录调用，源码路径默认由脚本位置推导，workspace 默认是源码目录的父目录。配置中的相对文件路径按启动目录解析；工具命令随后在本次结果目录执行，避免工具的默认日志写入源码目录。工具用例串行运行，构建并行度默认 `nproc`。

脚本需要 Bash 4+、Python 3、CMake、Ninja；C++ 编译依赖仍是项目要求的 Boost、GoogleTest 等，配置阶段会给出缺失项。脚本不会自动下载 PDK/OpenROAD、安装依赖或修改 gitconfig，不需要新建 venv，也不使用 Docker。

## 推荐目录布局

以下示例将源码、PDK、比赛数据和 OpenROAD 分开存放；请将 `/path/to/workspace` 替换为自己的工作目录：

```text
/path/to/workspace/
├── ecc-tools/                 ECCDB_SRC：当前源码
├── scripts/foundry/           ECCDB_TEST_DATA_ROOT 下的数据
│   ├── sky130/lef/
│   └── ihp130/ihp-sg13g2/libs.ref/
├── reference/
│   ├── ispd2018/             ECCDB_ISPD18_ROOT
│   └── ispd2019/             ECCDB_ISPD19_ROOT
└── OpenROAD/                  OPENROAD_SOURCE_DIR
    └── bazel-bin/src/odb/     OPENDB_PYTHON_MODULE_DIR / OPENDB_PYTHONPATH
        ├── odb.py
        └── _odb.so
```

`ECCDB_TEST_DATA_ROOT=/path/to/workspace` 是 **CMake 编译时**的 PDK 数据根，不能填成 `reference` 或 `scripts`。改变这个变量后需要重新配置并编译；运行时只改 export 对已经编译的路径不起作用。

`doctor` 检查 CMake、Ninja、Python 3 和 EnTT 头。`doctor benchmark` 还会检查每个指定用例的 LEF、DEF 是否存在且非空。外部 PDK、OpenROAD 语料和 OpenDB 绑定由实际用例检查。需要 OpenDB 时请按[数据来源](Data_Sources.zh-CN.md#openroad--opendb)验证导入。

## 自定义配置

```bash
cp src/database/eccdb/doc/test_config.example.sh /tmp/my-eccdb-tests.sh
# 编辑 /tmp/my-eccdb-tests.sh：所有数据/构建路径建议用绝对路径
"$RUNNER" --config /tmp/my-eccdb-tests.sh doctor
"$RUNNER" --config /tmp/my-eccdb-tests.sh test diff
```

优先级：显式命令行选项覆盖配置文件；配置文件中赋值覆盖父 shell 环境；未设置的变量使用脚本默认值。配置文件是会被执行的 Bash 文件，只使用可信文件。示例使用占位路径，使用前需按实际目录修改。

如果只需要环境变量，保留自己现有的编译/CTest 命令：

```bash
"$RUNNER" env                         # 查看最终配置
source <("$RUNNER" env)               # 加载到当前 Bash
source <("$RUNNER" --config /tmp/my-eccdb-tests.sh env)
```

`UV_INDEX_URL` 和 `PIP_INDEX_URL` 默认使用清华镜像，仅对脚本及其子进程生效；`source ... env` 才会进入当前终端。不写入用户级配置。

## 分组、构建与过滤

| 组 | 范围 | 构建树 |
| --- | --- | --- |
| `unit` | 公共几何值、统一几何、Design/Service（3 个目标） | standalone |
| `io` | Geometry persistence、DEF round-trip（2 个目标） | standalone |
| `binary` | Tech/Library 和 Design binary archive | standalone |
| `diff` | DEF full corpus 与 OpenDB Design differential（2 个目标） | standalone |
| `irt` | `Wrap.*:SelfCheck.*:Writeback.*` | tools |
| `idrc` | `Wrap.*:Shapes.*:SelfCheck.*` | tools |
| `all` | 以上六组 | 两者 |

`all` 不运行性能测试。单个测试失败后继续下一组并汇总失败数。配置或构建失败会中止。

```bash
"$RUNNER" configure standalone
"$RUNNER" configure tools
"$RUNNER" build diff
"$RUNNER" test diff --no-build --filter '*Complete*'
"$RUNNER" test idrc --no-build --filter 'Shapes.*:SelfCheck.*'
"$RUNNER" test all
```

默认构建目录为 `build/eccdb-differential`、`build/adapter-differential`，配置 Release、开启 EccDB tests。`benchmark` 命令额外开启 ECCDB_BUILD_BENCHMARKS。已有 cache 的编译器/toolchain 参数保留；新目录优先使用已安装的 GCC 13，可提前设置 `CC/CXX`。切换编译器请使用新构建目录。根工程默认把可执行文件写到仓库 `bin/`，即使改变构建目录也可能共享此位置，不要同时在不同构建树重建相同工具目标。

`--no-build` 仅用于明确知道产物与当前源码一致时，不保证自动检测源码过期；standalone 会检查已编译的 PDK 数据根是否匹配。根工程自定义二进制输出目录时配置 `ECCDB_TOOLS_BIN`。

`--filter` 使用 **GTest 模式**而不是 CTest 正则。对当前组所有二进制应用；全部未匹配会报错，不会显示通过。日志中记录实际选中的模式。

## 大用例

`--large` 设置 `ECCDB_RUN_LARGE_DEF_TESTS` 和 `ECCDB_RUN_LARGE_DESIGN_BINARY_TESTS`。脚本将配置中的 0 转成 unset，避免底层 getenv 仅判断变量是否存在。ISPD19 的 `test10_team12` 独立于这两个开关。需要限制执行范围时请显式传入 `--filter`，例如 `"$RUNNER" test diff --filter '*Complete*'`。

## Benchmark

```bash
"$RUNNER" benchmark
"$RUNNER" benchmark --case ispd19_test8 --case ispd19_test10 --repeat 3
"$RUNNER" benchmark --no-build --case ispd19_test10 --repeat 3
```

每个用例每轮启动一次 `eccdb_binary_archive_benchmark`，串行执行 LEF/DEF 导入、三文件写出和读回。脚本汇总 JSONL 中的操作耗时与操作结束时的 RSS，并检查归档输出字节数。读回时文件系统缓存可能仍然有效。独立测导入、网表操作或 v3 归档见[基准说明](../benchmarks/README.md)。

## 结果与清理

每次运行创建唯一目录，例如 `/tmp/eccdb-test-results/test-diff.ABC123/`：

- `environment.sh`、`commit.txt`、`openroad-commit.txt`、`worktree.patch`：配置和代码状态；
- `commands.sh`、编号 `.log`：实际命令和输出；
- `.xml`、`summary.json`：测试通过/失败/跳过计数；
- benchmark `.jsonl`、`summary.csv`、`*-archives/`：性能原始数据与存档；
- `tmp/`：临时文件，默认 `ECCDB_KEEP_TEMP=1` 保留 iRT 定位材料。

`--output /path/to/results` 指定父目录，每次仍创建唯一子目录。脚本不自动清理源码、构建树、reference、PDK 或别人的临时文件。确认不再需要日志/存档后，可手动删除本次打印的完整结果目录。

默认 SKIP 单独显示，不算 PASS；`--strict` 让任何 SKIP 都返回非零。崩溃或断言失败会保留非零退出码，不会因为 `tee` 输出日志而被吞掉。结果文件中的字段级正确性仍取决于测试实际覆盖，不能把性能运行成功当成差分通过。
