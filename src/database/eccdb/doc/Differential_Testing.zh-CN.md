# ECCDB 差分测试

[English](Differential_Testing.en.md) · [测试脚本](Test_Runner.zh-CN.md) · [数据布局](Data_Sources.zh-CN.md) · [性能基准](../benchmarks/README.md)

## 选取测试

| 目标 | 比较内容和输入 |
| --- | --- |
| [eccdb_def_full_corpus_semantic_test](../tests/differential/DefFullCorpusSemanticTest.cpp) | 在 OpenROAD 语料上执行 DEF 导入、导出��再导入，检查语义固定点。同一实现的往返不能证明与独立实现一致。 |
| [eccdb_opendb_design_differential_test](../tests/differential/OpenDbDesignDifferentialTest.cpp) | SI2 完整语法用例核对 OpenROAD golden。OpenDB 用例对原输入和 ECCDB 导出结果规范化，比较可表达的设计语义。另有不依赖外部语料的比较器自检。 |
| [eccdb_ifp_semantic_differential_test](../tests/differential/IfpSemanticDifferentialTest.cpp) | 检查 IFP 快照能否区分几何和连接变化。已有两组结果时设置 ECCDB_IFP_MANIFEST 和 ECCDB_IFP_PAIR_ROOT。 |
| [irt_adapter_differential_test](../tests/adapters/irt/IrtAdapterDifferentialTest.cpp) | 检查 iRT 接收的几何、快照和原生回写。真实工艺用例需要 ECCDB_TOOL_LEF_LIST 和 ECCDB_TOOL_DEF。列表每行一个绝对路径，先技术 LEF，再至少一个库 LEF。 |
| [idrc_adapter_differential_test](../tests/adapters/idrc/IdrcAdapterDifferentialTest.cpp) | 检查线段、Via 轮廓、Net 索引刷新和原生数据源接入。用 `--filter '*'` 覆盖脚本的默认过滤器，运行整个程序。 |

## 执行

从 ecc-tools 根目录运行。脚本的 diff 组只包含表中前两项。独立构建的 [eccdb_differential_tests](../tests/differential/CMakeLists.txt) 还包括 IFP。两个工具适配器需要根工程构建。

```bash
runner=src/database/eccdb/doc/run_tests.sh
"$runner" test diff --filter 'StructuredDesignSemanticDifferTest.*'
"$runner" test diff --filter 'OpenRoadCompleteSyntaxDifferentialTest.*'
"$runner" test irt --filter 'Wrap.*:Writeback.*'
"$runner" test idrc --filter '*'
```

全量运行见[独立构建](../BUILDING.md#direct-lefdef-and-opendb-differential-tests)。只执行单个测试程序时也可以用 `source <("$runner" env)` 加载路径。配置文件示例见 [test_config.example.sh](test_config.example.sh)。

## 数据和解释

- OPENROAD_SOURCE_DIR 指向 OpenROAD 源码。OpenDB 规范化需要可用的 OPENDB_TCL 或 Python 解释器及绑定。检查 OPENDB_PYTHON、OPENDB_PYTHONPATH 和动态库是否匹配。外部程序只在对应差分用例中调用。
- 自选布线设计可设置 ECCDB_ROUTED_LEF 和 ECCDB_ROUTED_DEF，按需设置 ECCDB_ROUTED_EXPECTED_DEF，过滤 `OpenDbRoutedDefDifferentialTest.*`。
- `--large` 打开受环境变量控制的压力测试。ISPD19 test10_team12 独立于该开关，使用队伍 12 的布线结果。要跳过它可用 `--filter '*-*/test10_team12'`。参考[参赛作品布局](Data_Sources.zh-CN.md)。
- 外部数据缺失时逐项检查 SKIP 和失败信息。`--strict` 使跳过也返回非零。排查差异先核对测试输入和规范化日志，再对照[语义快照](../tests/differential/DesignSemanticSnapshot.h)和[字段比较](../tests/differential/StructuredDesignSemanticDiffer.h)。性能基准只覆盖各自声明的校验范围。
