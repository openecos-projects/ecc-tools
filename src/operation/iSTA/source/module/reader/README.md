# 设计读入

负责将外部设计表示转换为 iSTA 数据，不启动时序分析。四个读取单元属于同一读入阶段，无需再按解析器拆分子目录。

| 文件 | 输入 → 输出 |
| --- | --- |
| ReadNetwork | 当前 IDB 网络 → Network 及供电连接产生的常量约束；过滤 PG 连线、保留信号 IO 边界 |
| ReadHierarchy | Verilog/导入计划 → 层次对象与扁平网络映射 |
| ReadLiberty | 外部 Liberty 库及已用网络 → LibertyLibrary、单位、表、逻辑条件和输出专用弧 |
| ReadParasitics | 读取 IDM 已解析的 SPEF 数据，按物理网络归并各段，生成紧凑的 Parasitics 电阻、电容和跨网节点引用 |
| SpefBinding | 按网表、分隔符和转义规则匹配名称，检查端点及重复段的一致性 |

`ReadParasitics` 只在导入期间借用 IDM 的 `SpefReader` 数据。转换完成后，IDM 继续持有原始数据，iSTA 的后续计算只使用自己的紧凑 RC 网络。

同一物理网络的有效 `D_NET` 段共用端子，内部节点按段区分。完成归并后才分配节点编号并解析跨网耦合。仅有坐标的 `*N` 不产生电气节点，紧凑模型不保存坐标。

`STAInterface::readDesign` 决定读取次序并调用 DataManager 完成内部连接绑定；reader 借用具体数据对象，保留项目现有外部 IDB 入口。Config 的解释属于 DataManager。SDC 脚本需要执行命令，仍由 module/sdc/SdcReader 负责。

构建目标 `ista_reader` 私有链接外部解析器；不链接 writer、分析阶段或 iSTA 会话。只使用数据模型的调用者不依赖该目标。

`readNetwork(Network&)` 只导入网表。外部配置中的 SDC 路径由 STAInterface 的读设计流程传入约束数据，网络 reader 不再接收或修改 Sdc。
