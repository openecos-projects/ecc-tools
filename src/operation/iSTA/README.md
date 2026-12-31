# iSTA

本目录按数据所有权、计算阶段和输入输出边界组织。先读
[目录与计算流程](source/module/README.md)，再从
[STAInterface](interface/STAInterface.cpp) 和
[TimingAnalyzer](source/module/TimingAnalyzer.cpp) 跟踪一次运行。

| 目录 | 目的 | 内容边界 |
| --- | --- | --- |
| interface | 对其他工具的会话入口和独立值结果 | STAInterface、TimingData、数据库到公开值的转换；不执行局部延迟公式 |
| source/data_manager | 数据所有权与固有查询 | Network、Liberty、SDC、Parasitics、Graph、路径/检查结果及 Config；不调用外部解析器 |
| source/module | 设计读写、约束命令和实际计算 | reader/writer、建图、局部计算、传播、约束评价、选路、报告、模型抽取；顶层 TimingAnalyzer 组织计算步骤 |
| source/toolkit | 通用基础设施 | logger/monitor/utility/common；不依赖设计读写或分析模块 |
| test | 行为、所有权、接口及依赖边界验证 | 含正向和故意违反依赖的负向测试 |

SDC 命令位于 module/sdc；约束数据及 ExceptionMatcher 位于 data_manager/sdc；
SDC 序列化位于 module/writer/sdc。`write_sdc file_name [-nosplit]` 通过命令入口调用 writer。
写出的对象是当前有效约束，文件不会包含设计读取、分析、报告或再次写出文件的流程命令。
详见 [接口约定](interface/README.md)、[数据所有权](source/data_manager/README.md)、
[设计读取](source/module/reader/README.md) 和 [格式写出](source/module/writer/README.md)。

## IO-cell boundary connectivity

iSTA and iPW preserve signal nets between top-level ports and IO-cell PADs,
including both endpoints. A routing skip based on LEF `CLASS PAD` is not a
timing or power boundary: these objects carry SDC constraints and activity
annotations, and Liberty can define paths through the IO cell.

Do not delete or rename those objects to bypass INOUT direction checks, move
their constraints to core-facing pins, or silently ignore missing SDC targets.
The graph separates receiving and driving vertices for genuine INOUT pins,
while reports, constraints and activity annotations retain physical names.
Liberty functions, three-state conditions and conditional arcs determine
enabled paths. Loads and RC responses belong to the active driver; changing
the driver invalidates results rooted at another pin. The separation of physical
pins and graph roles follows the representation referenced in OpenSTA's
`graph/Graph.cc` (`makePinVertices()` and `makeWireEdge()`).

## Power/ground connectivity

iSTA excludes POWER/GROUND terms and nets in its reader adapter. Logic
control pins tied to an explicitly typed supply retain that constant, so an
IO enable connected to power or ground still selects the correct mode. Supply
wiring itself does not become signal timing arcs. This changes only iSTA's
analysis database, not IDB or iPW input. Retained nets reference only retained
pins, so DataManager cannot recreate filtered PG pins when building connectivity.

An ordinary Verilog wire can also represent a supply without carrying a supply
type. iSTA recognizes it when it has instance pins and all of them have the
same LEF POWER or GROUND type, without conflicting PG port types. Mixed nets
with logic pins, and explicitly typed clock/reset/scan/tie-off nets, are not
reclassified. Net names such as VDD/VSS alone are not evidence of supply use.

## Driver and receiver waveforms

The distributed calculator uses a linear voltage ramp behind a source resistance.
It obtains the physical transition span from the library slew and derate. For a
trial effective load C, it matches the local load derivative of the interpolated
delay table together with that span. The derivative comes from the active table
segment, including its extrapolation segments and axis/unit conventions. The
delay at C sets the time origin, so translating a delay table
does not change resistance, ramp width, effective load, or receiver slew.

Asymmetric thresholds can admit multiple parameter pairs. A 64-interval search
brackets the first detected solution in increasing resistance, then bisection
solves it. This finite search does not establish uniqueness or guarantee finding
an arbitrarily narrow solution interval. The output crossing derivative follows
directly from the linear-ramp RC response; no finite load perturbation is used.

For an identifiable driver, effective capacitance equates the distributed source
threshold time with its lumped RC counterpart. At convergence the source delay
agrees with the library delay at that load. Every changed resistance rebuilds
the modal response.

Discontinuous table sensitivities or inconsistent delay/slew observations can
prevent that model from converging. In that case threshold matching restarts at
total load with one fixed source resistance and its corresponding modal response.
The local delay
slope estimates resistance through the slow-ramp first-moment limit, delay = R*C;
the measured RC slew bounds it. Nonpositive slope uses the slew boundary as an
explicit approximation. This does not identify a unique driver from flat delay
data. The ramp then follows the library transition; an infeasible transition
uses the minimum RC span. Its finite ramp is the longest one whose upper
remaining-voltage crossing is at the ramp end. This restart preserves the library
delay at its converged effective load even when the local delay derivative cannot
identify a source. If threshold matching has no feasible root, a separate
charge-equivalence solve restarts: effective capacitance is delivered charge
divided by source voltage change over the ramp. In particular, a slow remote
pole can make a late threshold crossing infeasible within the total-load bound;
that bound is not accepted as a threshold-matching solution.

All residual solves keep capacitance in (0, Ctotal] and require relative error
below sqrt(double epsilon). No partially converged joint model or jump at a
table knot is accepted. Analytic inverse bounds are checked after rounding.
The stopping criteria use floating-point precision and relative load residuals.

Rise and fall calculations use the library's actual voltage thresholds. Each
receiver retains its own physical waveform in both minimum and maximum
analysis. Charge integration avoids cancellation for small time constants and
strong shielding. Synthetic tests cover analytical RC crossings, library-delay
consistency, first moments, arrival translation, asymmetric thresholds, and unit
scaling.

The RC reduction uses a capacitance-weighted Lanczos basis with at most five
vectors. Two reorthogonalization passes suppress repeated modes caused by
roundoff. Breakdown is relative to the operator response norm and dot-product
roundoff, so scaling every RC time does not change the reduced dimension. Tests
compare a complete four-node nodal solution with the reduced response over twelve
orders of magnitude in resistance.

Receiver thresholds observe the calculated voltage without changing the
passive circuit. A receiver whose threshold cannot be reached is marked failed;
reachable siblings retain their delays and transitions. Input-port crossings
grow their root bracket from the ramp or fastest observable time constant, so
an almost unobservable slow mode does not set the root's time resolution.

`adjust_driver_resistance` and `min_slew_degradation` remain accepted as legacy
0/1 configuration fields in Tcl, C++ and Python. They have no effect on the
physical model. The configurable `small_net_limit_ps` approximation defaults to
2.0 ps; zero disables it. This is a budget on total R times total C, not a delay
error bound. Eligible networks use the cell tables at total capacitance and a
first-moment one-pole response at each receiver. Eligibility requires a complete
passive single-driver network, a 50% delay threshold, symmetric slew thresholds,
and compatible source/receiver voltage and threshold conventions. Other networks
use the distributed solver.

SPEF import preserves finite nonnegative resistances and small positive
capacitances. Negative or nonfinite resistance is rejected. Zero-resistance
branches identify the same voltage: the reduced network contracts these nodes,
sums their capacitances, and retains each terminal and parallel conductive branch.

## Python 分析结果导出

- 要记录 SDC 执行过程，在调用 `ecc_py.init_sta()` 前，先在同一线程调用
  `ecc_py.set_sdc_trace_enabled(True)`。默认关闭。开关会影响该线程后续的求值，
  用完后可调用 `ecc_py.set_sdc_trace_enabled(False)` 关闭。
- `ecc_py.sdc_trace_json()` 返回最近一次求值的 JSON 字符串。先检查
  `enabled` 和 `mode`。常规模式记录脚本顶层命令和执行到的嵌套
  `source` 文件，不逐条展开控制流和命令替换。无法确定执行情况时保留
  `UNKNOWN`。空的 `resolved_count` 表示未采集，零表示匹配结果为空。
- `ecc_py.sdc_model_json()` 返回当前保留的约束模型，可用于核对命令执行后的状态。
- 在 `ecc_py.run_sta()` 成功后调用 `ecc_py.sta_slack()`，获取保留的时序路径。
  按 setup 或 hold 筛选时请使用 `analysis_type`。`check` 表示实际检查类型，
  包括 recovery、removal 和时钟门控检查。路径级 `arrival_ns` 直接取自分析结果，
  即使没有路径点也可读取。修改约束后需重新分析。

### SDC 错误与查询归属

使用 Tcl 的 `catch` 时，可以从返回选项的 `-errorcode` 获取错误类别。
空选择和选项解析失败分别使用 `ISTA EMPTY_MATCH <command>` 和
`ISTA OPTION_UNSUPPORTED <command>`。这两个错误码在关闭追踪时也可用。
显式指定空时钟源或空生成时钟目标时，命令返回错误，追踪记录
`REJECTED`。省略源对象的具名 `create_clock` 仍可定义虚拟时钟。
路径例外和 `reset_path` 的选择器匹配为空时，Tcl 仍返回成功和结果
`1`，不修改路径例外，追踪记录 `IGNORED`。以上两种空选择的
`reason` 均为 `EMPTY_MATCH`，`resolved_count` 为零。
`set_propagated_clock` 和 `set_clock_transition` 仅选中虚拟时钟时，
追踪记录 `IGNORED` 和 `VIRTUAL_CLOCK`。若同时选中可用时钟，则处理
有效目标并记录 `APPLIED`。`set_false_path` 过滤掉全部无效起点时记录
`INVALID_STARTPOINT`，`set_units` 与当前单位不符时记录 `UNIT_MISMATCH`
并保留原来的 Tcl 返回值 `0`。这些情况的 `resolved_count` 均为 `null`。
多次查询的中间结果和外层 `source` 不汇总匹配数量。
没有明确类别的执行错误保留原始消息并标记为 `EXECUTION_ERROR`。

`-through`、`-rise_through` 和 `-fall_through` 支持引脚、端口、实例和网络。
时钟可以用于端点选择。显式把时钟对象传给经过点选项会拒绝整条命令。
裸名称只在该选项支持的对象类型中匹配。

同名物理时钟改为虚拟时钟后，清除传播状态和转换时间，保留适用的延迟
和不确定性。追踪按脚本结束时的 Tcl 状态判断 `return` 是否成功，
在当前脚本内被 `catch` 捕获的错误不会使外层脚本中止。

### 生成时钟的主时钟选择

未指定 `-master_clock` 时，先检查 `-source` 对象上直接定义的时钟。
若该对象是下游引脚，则沿设计连接查找能到达该引脚的时钟，并遵守
已有时钟边界。仅在候选唯一时推断主时钟。没有候选或候选不唯一时，
命令报错，不写入生成时钟。此处使用读入约束时的网络连接，实际的时钟
传播和插入延迟由后续分析计算。

修改时钟时，在候选时钟表中重新解析自动选择的主时钟，按依赖顺序
更新后续生成时钟的周期和波形。用户指定的主时钟不会自动改绑。
若发现歧义、依赖环或主时钟失效，保留原有约束。虚拟时钟不能作为
生成时钟的主时钟。层次引脚的显式绑定仍由传播阶段校验跨层连接。

`write_sdc` 保留可直接表达的自动绑定。若生成时钟与已写出的时钟
共享目标，为避免覆盖已有时钟，导出时会同时指定 `-add` 和当前
`-master_clock`，重新读取后该绑定为显式绑定。

## 时钟与频率报告

路径报告分别使用路径上记录的发射和捕获时钟。某一侧没有时钟名时，
省略该侧的时钟边沿与网络延迟行，保留非零的时间基准和端口外部延迟。

QoR 的 `FREQ` 取各组最差 setup 路径的估计值。仅当两端属于同一个
已定义的时钟、去除时钟延迟与公共路径修正后的边沿间隔为一个周期、
且没有额外的路径例外调整时，才按 `1000 / (period_ns - slack_ns)`
估算 MHz。周期或分母无效时也不估算。不可用的频率在文本中显示为
`~`，在 JSON 中为 `null`。这些路径仍参与 WNS、TNS 和违例数统计。
