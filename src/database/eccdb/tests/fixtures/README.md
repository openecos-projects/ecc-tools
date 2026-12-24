# EccDB 测试数据

这里是 EccDB 专用的仓内输入和固定参考的入口。按数据集取文件，不要在工作区搜索同名 LEF。只在一个用例中使用的短文本仍可直接写在测试里。运行产生的 DEF、报告、日志放在构建目录或临时目录，不覆盖仓内文件。

| 数据集 | 输入与预期 | 运行依赖 |
| --- | --- | --- |
| [synthetic/routed-pair](synthetic/routed-pair) | 原差分用例的配套 LEF/DEF；两个实例、普通网、供电网、过孔、分组和障碍。固定参考为 `golden/opendb.def` | 比较器自检和固定语义回归只需仓内文件。在线对照另需 OpenDB |
| [pdk-derived](pdk-derived) | ICS55 v2、Sky130 HD、IHP SG13G2 技术 LEF 子集和跨层 DEF；后两组另含真实 AND2 单元、双实例 DEF 和对应的 OpenDB 固定参考 | 离线只用仓内输入；在线只需另配 OpenDB |
| [synthetic/dual-metal-2k](synthetic/dual-metal-2k) | 自造 2000 DBU/µm 双金属栈、两端口 DEF 和固定参考，不是 Nangate45 工艺摘录 | 同上；另有一项在线测试将同一 DEF 配外部 Nangate45 LEF |
| [openroad/si2-5.8](openroad/si2-5.8) | 两个独立的语法输入，各自与同名 `.au` 逐字节比较；不要把它们当作一个设计的 LEF/DEF 配对 | 随测试构建的 SI2 读写器，无需 OpenROAD checkout |
| [synthetic/route-motifs](synthetic/route-motifs) | 1 份三层 LEF、4 份自造 DEF 和配套的 OpenDB 固定参考 | 无需 ISPD 输入包、参赛解或 OpenDB |
| [openroad/gscl45](openroad/gscl45) | 共用一份 LEF 的五个 DEF 固定点，另有 NDR 和虚拟布线的 OpenDB 参考 | 离线只用仓内文件，实时对照另需 OpenDB |
| [openroad/sky130hd-multi-patterned](openroad/sky130hd-multi-patterned) | 单条带 MASK 的连线及配套 TLEF、OpenDB 参考 | 同上 |

## OpenROAD 小语料

GSCL45、Sky130 HD 多重图案样本保留 OpenROAD `48e8467bceaf` 的原始输入，来源和路径见 [catalog.json](catalog.json)。附 [OpenROAD BSD-3-Clause 声明](openroad/LICENSE)；SkyWater TLEF 另按文件内 [Apache-2.0](../../../../third_party/lefdef/LICENSE) 声明使用。

- `design`、`design58`、`ndr`、`virtual_route` 和 `parser_test` 的 EccDB 固定点保留原始诊断、属性及布线检查。固定点只比较读入和写回再读，不等同于 OpenDB 差分。
- OpenDB 对照使用同名 `golden/<name>.opendb.def`。仅对 `ndr` 的临时副本将退化 DIEAREA 右上角从 (0,0) 改成 (1,1)，未给定的 PIN USE 按 SIGNAL 对比；固定点仍读原件。
- OpenDB 写回本例时不保留线路 MASK。跨工具只比较双方可表示的语义；EccDB 另检查源数据 MASK 1 及写回再读的掩码一致性。

## 布线特征样本

这四个独立设计只借鉴 ISPD18 test1、test5 和 ISPD19 test10 队伍 12 解答中的数据特征。单元、坐标、工艺和拓扑均为自造，不分发比赛文件，也不用于评测布线质量或大规模性能。统一使用 2000 DBU/µm。

| DEF | 回归内容 |
| --- | --- |
| pinless | 无顶层端口、单端悬空网、多接收端网、翻转行和三种轨距 |
| fanout | 东西向旋转端口，两个输出端口和三个实例引脚共享一条未布线的网；同长度的实例名 `pad`、`pi0` 与 `PIN` 连接分开检查 |
| branches | 三层分支与跨层连接，单切孔、双切孔过孔分别写在独立 NEW 路径上 |
| patches | 两条线网的三个 RECT，检查相对偏移换算后的绝对矩形，以及同一锚点上的不同层 |

在仓库根运行 `src/database/eccdb/tests/tools/run_tests.sh test bundled --filter RouteMotif`。四项差分对原输入和 EccDB 导出再导入分别检查 OpenDB 冻结语义；两项 Design 二进制测试另检查布线顺序、属性、过孔进出层、补丁锚点和归档字节。复核参考时在样本目录按 [catalog.json](catalog.json) 的命令逐项运行，输出改到临时目录。

## 最小工艺样本

跨层用例只读 `input/tech.lef` 和 `input/design.def`，预期为 `golden/opendb.def`。每个设计包含一行、两个端口和一条跨层网，不需要外部单元库、完整 PDK 或提取脚本。这些测试检查数据表示与往返，不做物理规则签核。

| 工艺 | 保留内容和检查重点 |
| --- | --- |
| [ICS55 v2](pdk-derived/ics55-v2) | CoreSite、MET1/VIA1/MET2、MET2_MET1_VIA1_0；双轴 PITCH、两层不同线宽 |
| [Sky130 HD](pdk-derived/sky130hd) | unithd、met1/via/met2、M1M2_PR；不同层距、先写 CUT 的过孔定义 |
| [IHP SG13G2](pdk-derived/ihp-sg13g2) | 标准单元 LEF 中的 CoreSite、技术 LEF 中的 Metal1/Via1/Metal2、Via1_XXE_so；先纵后横的走线、偏心孔矩形 |
| [DualMetal2k](synthetic/dual-metal-2k) | 独立定义的层距、线宽和过孔，仅使用与外部 LEF 兼容的层、过孔和 site 名称，校验 2000 DBU/µm 缩放 |

前三组保留原文件的单位、制造网格和所选声明，省略无关块，去除行末空白并标明裁剪。原文件归属依次为 ICsprout Integrated Circuit Co., Ltd. (2025)、The SkyWater PDK Authors (2020)、IHP PDK Authors (2023/2024)，均为 [Apache-2.0](../../../../third_party/lefdef/LICENSE)。源路径、版本、原始文件与样本的 SHA-256 见 [catalog.json](catalog.json)。Nangate45 原文件的许可有限制，不随样本分发。

## 双实例 AND2

Sky130 和 IHP 分别保留一个完整的 AND2 宏。按顺序读入 `input/tech.lef`（含 SITE）和 `input/and2.lef`，再读自造的 `input/and2.def`。Sky130 补入了 li1 和 mcon，以保留原单元本地互连和双 PORT 供电几何。IHP 供电端口位于 Metal1。

离线测试核对尺寸、站点和引脚属性，将所有 PORT 和 OBS 矩形与 OpenDB 的 `golden/and2.geometry.txt` 对照。每行记录所属引脚和从 0 开始的 PORT 序号（或 OBS）、层名、左下角和右上角坐标（DBU）。排序消除矩形遍历顺序的影响，保留重复数量。随后将原设计与 EccDB 再导入结果分别对比 `golden/and2.opendb.def`。

两套设计使用固定和镜像放置的实例，显式连接普通网和电源地网。OpenDB 会将等价的供电连接写成通配符；测试按连接语义比较。WIDE 是 DEF 的局部非默认规则，逐层检查宽度和间距，不是 PDK 的默认规则。

同一套 AND2 输入还用于联合与分离 LEF 导入、Tech/Library/Design 单域归档、V3 Bundle 编解码、GDS 层映射及镜像几何。IHP 的 FOREIGN、PROPERTY 各一处及两处 NETEXPR 需精确报告；Sky130 不应有这些诊断。

IHP 的 `stage_{floorplan,pdn,routed}.def` 是独立构造的三个阶段快照，复用该目录的技术和单元 LEF。依次检查未放置实例与行轨、固定/镜像放置与供电条、供电端口与信号线的两个纯过孔分支。每份输入单独与 OpenDB 固定参考比较，不需要运行上一个阶段，也不替代外部 GCD 的规模和兼容性检查。

如需复核参考，在仓库根目录配置好 OpenDB Python 后，把结果写到临时目录，先比较再审核，不在测试过程中刷新 golden：

```sh
sample=src/database/eccdb/tests/fixtures/pdk-derived/sky130hd
out=$(mktemp -d)
PYTHONPATH="$OPENDB_PYTHONPATH" "$OPENDB_PYTHON" src/database/eccdb/tests/differential/tools/OpenDbNormalizeDef.py \
  "$sample/input/design.def" "$out/opendb.def" "$sample/input/tech.lef"
diff -u "$sample/golden/opendb.def" "$out/opendb.def"
PYTHONPATH="$OPENDB_PYTHONPATH" "$OPENDB_PYTHON" src/database/eccdb/tests/differential/tools/OpenDbNormalizeDef.py \
  "$sample/input/and2.def" "$out/and2.opendb.def" "$sample/input/tech.lef" "$sample/input/and2.lef" \
  --single-master-geometry "$out/and2.geometry.txt"
diff -u "$sample/golden/and2.opendb.def" "$out/and2.opendb.def"
diff -u "$sample/golden/and2.geometry.txt" "$out/and2.geometry.txt"
```

## 审核与校验

在仓库根运行 `python3 src/database/eccdb/tests/tools/test_fixture_catalog.py`。它只检查本模块 [catalog.json](catalog.json) 中登记的数据集、输入和固定参考的文件清单及 SHA-256，不联网、不生成参考。新增数据集时区分 `input/` 和 `golden/`，登记来源、用途和摘要。更换输入或工具版本时，必须单独审核参考语义和摘要，不能用失败测试的实际输出来更新预期。

- SI2 样本来自 OpenROAD 提交 `48e8467bceaf6ee77e657dd22ac925bd490ea91c` 的 `src/odb/src/{lef,def}/TEST`，未修改。Copyright 2012 - 2017, Cadence Design Systems；[Apache-2.0](../../../../third_party/lefdef/LICENSE)，见 [LEF 声明](../../../../third_party/lefdef/lef/LICENSE.TXT) 和 [DEF 声明](../../../../third_party/lefdef/def/LICENSE.TXT)。保留原始空白和非 UTF-8 字节。
- routed-pair 固定参考由 OpenDB Python 读写原输入产生；生成器及绑定摘要见目录清单。版本无法精确溯源时，不把本机 OpenROAD checkout 当作绑定版本。离线检查的是设计语义，不是字节格式，也不代表在线差分已执行。
- 完整 PDK、ISPD、外部 OpenROAD 语料和历史 iFP 配对结果不在此目录。参见[外部数据准备](../../docs/zh-CN/testing.md#外部数据来源与准备)及[测试分组](../../docs/zh-CN/testing.md#1-本地回归与测试分组)。
