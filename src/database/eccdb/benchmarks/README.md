# ECCDB 性能基准

从 ecc-tools 根目录执行。三个程序都使用当前 ECCDB，独立构建需要启用 LEF/DEF。默认构建关闭基准。

```bash
build=build/eccdb-bench
cmake -S src/database/eccdb -B "$build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DECCDB_STANDALONE_LEF_DEF=ON \
  -DECCDB_BUILD_BENCHMARKS=ON -DECCDB_BUILD_TESTS=OFF
cmake --build "$build" --parallel 8 --target \
  eccdb_ispd18_import_benchmark eccdb_db_only_benchmark \
  eccdb_binary_archive_benchmark

bin="$build/benchmarks"
base="$(realpath ../reference/ispd2019/ispd19_sample3)/ispd19_sample3.input"
input=(--lef "$base.lef" --def "$base.def")
out=$(mktemp -d)
"$bin/eccdb_ispd18_import_benchmark" "${input[@]}" --output "$out/import.json"
"$bin/eccdb_db_only_benchmark" "${input[@]}" --repeat 3 --output "$out/net.json"
"$bin/eccdb_binary_archive_benchmark" "${input[@]}" --archive-dir "$out/db" --output "$out/archive.jsonl"
"$bin/eccdb_binary_archive_benchmark" --source-archive-dir "$out/db" --def-export "$out/out.def"
```

| 入口 | 测量范围 | 读数 |
| --- | --- | --- |
| [导入](IspdImportBenchmark.cpp) | 一份 LEF 分别导入 Tech 和 Library，再导入 DEF。可用其他设计替换 sample3 | 分阶段耗时、总耗时和对象计数 |
| [网表](DbOnlyEccdbBenchmark.cpp) | 先从 LEF/DEF 提取实例、具名普通 Net 和实例端点连接。释放输入设计后每轮新建设计，复用库。排除特殊网、MUSTJOIN、顶层端点和物理属性 | 创建、连接、查找、遍历共九项。输入准备和结果校验在计时外。重复次数为正奇数，输出每轮纳秒和中位数 |
| [三文件](BinaryArchiveBenchmark.cpp) | 文本或三文件输入，写出 technology.edb、library.edb、design.edb 并读回核对对象数。也可单独导出 DEF | JSONL 含分阶段耗时、字节、吞吐、RSS 和恢复计数。源归档和输出目录须分开 |

## 批量跑三文件归档

[测试脚本](../doc/Test_Runner.zh-CN.md#benchmark)默认使用根工程构建和 ISPD19 sample3。复用上面的独立构建时，指定构建目录和程序目录。

```bash
ECCDB_TOOLS_BUILD="$build" ECCDB_TOOLS_BIN="$bin" \
  src/database/eccdb/doc/run_tests.sh benchmark --no-build --case ispd19_sample3 --repeat 3
```

每轮独立进程，写出后立即读回，不清理系统缓存。summary.csv 按设计和操作汇总秒数及操作结束时的 RSS 中位数。峰值见 JSONL 的 peak_rss_kib。对比时固定输入、版本、编译配置和缓存条件。[数据来源](../doc/Data_Sources.zh-CN.md)列出样例目录。
