# GRHSIM-event 规则索引

| 规则表 | 登记范围 | 表内条数 | 表内待迁移 |
| --- | --- | ---: | ---: |
| [化简表](simplify-rules.md) | 阶段一的导入、规范化、等价化简、状态改写及结构候选 | 54 | 21 |
| [分图表](partition-rules.md) | 阶段二的执行域、合并、边界、复制、定序、校验，以及共用条目 P-92 | 48 | 1 |
| [发射表](emit-rules.md) | 阶段三的局部计划、形态、骨架、校验和 C++ 发射，以及这些 pass 中尚待迁出的决定 | 122 | 54 |
| 跨表去重合计 | | 223 | 75 |

表内条数按各表总表与正文对应的规则计。P-92 在分图表与发射表共用一个编号，是跨表去重时唯一合并的条目。规则编号按 F55 §4.1 分配，`S-nn` 为化简，`P-nn` 为分图，`E-nn` 为发射。已分配编号不复用，迁移期间保留在现有实现所在的表中。F54 的 P1～P5 为正确性性质编号。

## 四段流水线与现有 pass 去向

流水线顺序为 **化简 → 分图指导模型 → 分图 → 发射**。分图指导模型产生分图所需参数，分图决定结构，发射按已定结构生成 C++。下表覆盖当前注册的 25 个 pass。化简、分图和发射分别输出本段结构统计。静态活动率 pass 在规范化后、化简迭代前运行，供仍以活动率为判据的规则使用。

| 现有 pass | 去向 | 与 F55 §9.2 核对 |
| --- | --- | --- |
| `grhsim-simplify-project-two-state` | 化简 | 一致 |
| `grhsim-simplify-import` | 化简 | 一致 |
| `grhsim-simplify-normalize` | 化简，P-121～P-126 的结构改写待迁分图 | §9.2 列为化简，规则表进一步区分拆环所需位依赖 |
| `grhsim-guide-static-activity` | 分图指导模型，发布静态活动率注记 | 静态估计已归分图指导模型，供现有规则使用 |
| `grhsim-simplify-eliminate` | 化简，S-22 的活动率门槛待迁分图 | 规则表细化 §9.2 |
| `grhsim-simplify-share` | 化简，S-23 的活动率门槛待迁分图 | 规则表细化 §9.2 |
| `grhsim-simplify-cheapen` | 化简，S-24～S-30 的活动率门槛和 P-127～P-129 待迁分图 | 规则表细化 §9.2 |
| `grhsim-simplify-state` | 化简，P-130～P-131 待迁分图 | §9.2 列为化简，规则表补列写口合并与分组取舍 |
| `grhsim-simplify-decode` | 分图，P-120 | §9.2 暂列化简。行数门槛和排他选族决定提交给分图的结构候选 |
| `grhsim-simplify-verify` | 化简 | 一致 |
| `grhsim-simplify-stats` | 化简，统计运算、固定点、状态和改写 | 旧成本统计已撤下 |
| `grhsim-guide-model` | 分图指导模型，发布空采样结果 | 一致 |
| `grhsim-partition-cones` | 分图 | 一致 |
| `grhsim-partition-coarsen` | 分图 | 一致 |
| `grhsim-partition-partition` | 分图，含 P-132 的外部效果组合单元独立成节点 | 一致 |
| `grhsim-partition-duplicate` | 分图 | 一致 |
| `grhsim-partition-order` | 分图 | 一致 |
| `grhsim-partition-verify` | 分图 | 一致 |
| `grhsim-partition-stats` | 分图，统计超节点、成员、边界和复制 | 旧成本统计已撤下 |
| `grhsim-emit-local` | S-61～S-70 的等价改写迁化简，P-61～P-65 的状态版本复用、读写形态和缓存规划迁分图 | §9.2 逐条判定 |
| `grhsim-emit-shape` | S-31～S-34 的静态等价改写迁化简，存储、守卫、分段 P-92 和叶搬运 P-52 等形态选择迁分图，含 E-10 的固定映射留发射 | §9.2 逐条判定 |
| `grhsim-emit-verify` | 固定校验留发射，局部规则的专属校验随对应规则迁移 | §9.2 列为发射，规则表细化专属校验的去向 |
| `grhsim-emit-stats` | 发射，统计 Compute 成员和改写 | 旧成本统计已撤下 |
| `grhsim-emit-skeleton` | 批次、分派和内联等结构选择迁分图。按 P-92 段界写函数的 E-13、按既定活动字汇总续轮请求的 E-26，以及固定骨架和来源映射留发射 | §9.2 逐条判定 |
| `grhsim-emit-emit` | 含 E-10 运行时描述符实现的固定映射留发射，翻译单元分组 P-06、P-07 登记待迁分图 | §9.2 暂列发射，P-06、P-07 是否属于分图结构决定仍待定 |

现有行为与注册见 [化简表](simplify-rules.md#pass-清单)、[分图表](partition-rules.md#pass-清单)、[发射表](emit-rules.md#pass-清单)与 [pass 注册](../../lib/transform/pass_factory.cpp)。目标边界见 [F55 §9.2](../../../pdocs/firrtl-ingest/F55-event-model-and-pass-tuning.md#92-目标形态)。

## 开关汇总

同一控制的 pass、命令行和 Make 入口合在一行。默认值按实际入口标示。独立入口指 F54 的阶段驱动脚本，香山入口指 `scripts/wolvrix_xs_grhsim.py`。命令行和可覆盖的 Make 变量只有经过对应脚本或目标转发才生效。P-132、P-52、E-10 和 E-26 均无独立开关。P-132 覆盖四种分图模式，P-52 消费 P-45 选定的表示，E-26 消费既定分派和续轮形态。

| 名称与入口 | 默认值 | 作用及规则 |
| --- | --- | --- |
| `-top`，`--top`，香山 `top` 位置参数，`F54_TOP` | 各 pass 自动定位，独立入口通常自动推导，阶段一 `checkpoint-test` 必填，香山显式传入 | 选择工作图，影响全流程。各阶段的自动选图细节见各表 |
| `-threads`，`--threads`，`--flatten-threads`，`F54_THREADS`，`XS_FIRRTL_FLATTEN_THREADS`，`LOGPERF_THREADS` | pass 1，独立入口／F54 Make 4，香山省略或 0 用 4，LogPerf 包装默认 16 | 图准备、并行规划、校验及发射工作数。E-01、E-90～E-92 等并行路径 |
| `-require-dead-operation` | pass 关，F54 驱动显式开 | 死代码删除仅在批次包含死运算时执行，S-21、S-22 |
| `-coalesce` | 1 | 同状态同门的标量写归并，S-54、P-130 |
| `-self-hold` | 1 | 从自保持数据选择中提取使能，S-52、S-53 |
| `-identity` | 1 | 删除恒等写，S-51 |
| `-invariant` | 1 | 替换保持初值的状态读，S-56 |
| `-unread` | 1 | 删除无人读状态，S-55 |
| `-duplicate` | 1 | 合并转移等价标量状态，S-57 |
| `-groups` | 1 | 生成候选写组注记，P-131、P-77 |
| `-in-memory`，`run_partition(in_memory=…)` | pass 关，独立阶段二和完整驱动开，`medium.py` 的阶段二重放显式关 | 选择阶段二调度的会话或图元数据保存方式，覆盖阶段二 |
| `-activity-driven-outputs`，`--activity-driven-outputs`，`--event-staged-activity-driven-outputs`，`F54_ACTIVITY_DRIVEN_OUTPUTS` | 直接 cones 为 0，F54 Python 驱动省略时用 1，Make 变量空 | 改变输出和延迟显示实参的根及绑定、变化追踪和发布。P-02～P-04、P-41、P-107、P-81～P-83、P-93、E-02、E-11～E-12、E-71～E-73、E-94 |
| `-capacity`，`--capacity`，`--max-supernode-nodes`，`F54_CAPACITY`，`XS_GRHSIM_MAX_SUPERNODE_NODES` | pass／独立入口／F54 Make／香山直接入口均为 64。根 Make 的 staged 路径优先传 F54 值，显式置空则用 `XS_GRHSIM_MAX_SUPERNODE_NODES`（默认 35） | 合并、复制、写分组容量。pass 接受 1 至 `INT64_MAX`，香山显式传值接受 1 至 2147483647。P-31～P-33、P-37～P-44、P-70～P-71、P-77、P-79～P-80、P-94～P-95 |
| `-partition-mode`，`--partition-mode`，`--event-staged-partition-mode`，`F54_PARTITION_MODE` | pass `legacy`，Python 入口省略时不传，Make 空 | 选择 `legacy/equal/adjacent/graph` 合并路线，P-38～P-40、P-42～P-44、P-97。P-132 在四种模式均适用 |
| `-partition-profile`，`--partition-profile`，`--event-staged-partition-profile`，`F54_PARTITION_PROFILE` | pass 和 Make 空，Python 入口省略时不传 | 节点执行频率画像，仅 `adjacent`／`graph` 可用，P-39、P-40、P-42 |
| `-unbounded-same-source`，`--unbounded-same-source`，`--event-staged-unbounded-same-source`，`F54_UNBOUNDED_SAME_SOURCE` | pass 和脚本关，Make 默认 0，值为 1 时转发 | 放宽同源合并容量，P-31、P-32 |
| `-unbounded-writes`，`--unbounded-writes`，`--event-staged-unbounded-writes`，`F54_UNBOUNDED_WRITES` | pass 和脚本关，Make 默认 0，值为 1 时转发 | 放宽写组、写节点合并及私有计算下沉的容量限制，P-77、P-79～P-80、P-94～P-95 |
| `-boundary-cost`，`--boundary-cost`，`--event-staged-boundary-cost`，`F54_BOUNDARY_COST` | partition 的 legacy 4、其余 8，duplicate 单独为 4，外围缺省不传 | 跨边界发布代价。外围入口只传 partition，duplicate 的值可直接设置。P-38～P-40、P-42、P-70～P-71 |
| `-fixed-cost`，`--fixed-cost`，`--event-staged-fixed-cost`，`F54_FIXED_COST` | partition 的 legacy 0、其余解析默认 40，duplicate 单独为 4。脚本及 F54 香山／ROB Make 默认 0，值为 0 时省略 | 节点进入代价。外围入口传 partition，equal 跳过代价合并。P-38～P-40、P-42、P-44、P-70～P-71 |
| `-wake-cost` | partition、duplicate 均为 1 | 估算陪跑、新唤醒。partition 要求正数，duplicate 可为 0。P-38～P-40、P-42、P-70～P-71 |
| `-epsilon`，`--duplicate-epsilon`，`--event-staged-duplicate-epsilon`，`F54_DUPLICATE_EPSILON` | pass 0，外围通常省略，LogPerf 显式 0 | 复制预算占图内按活动率加权的运算总量的比例，P-70、P-71 |
| `-max-members` | 4 | 候选复制生产者的成员上限，P-70、P-71 |
| `-decisions-output`，`--duplicate-decisions` | pass 路径空，驱动开关关 | 输出复制决定及统计，P-70、P-71 |
| `-widths` | 1 | 结果掩码省略，S-63 |
| `-cse` | 1 | 同型复制消除、纯表达式共享，S-61、S-62 |
| `-dead` | 1 | 删除无可见用处的局部计算，S-70 |
| `-selects` | 1 | 化简选择及缓存重复谓词，S-66～S-67、P-65、E-80 |
| `-loads` | 1 | 边界装载缓存与同状态版本读复用，P-61、P-65、E-80 |
| `-known-bits` | 1 | 紧化位宽、已知常量、恒等式和选择，S-63～S-65、S-67、E-39 |
| `-wide-slices` | 1 | 宽值局部位段投影，S-68 |
| `-aggregates` | 1 | 常下标选臂、快照读取、单叶直接读写，S-69、P-62～P-64、P-90、E-40、E-75 |
| `-effect-nodes` | 1 | 将局部计划扩展到写及调用节点，S-61～S-70、P-61～P-65 |
| `-max-function-ops`，`--max-function-ops`，`--event-staged-max-function-ops`，`F54_MAX_FUNCTION_OPS` | 64，香山入口接受 1～2147483647 | shape、skeleton 参数，控制批次、作用域、活动表上限和节点分段。P-07、P-11、P-14、P-17～P-18、P-23、P-89、P-92、E-12～E-15 |
| `-max-tu-functions`，`--max-tu-functions`，`--event-staged-max-tu-functions`，`F54_MAX_TU_FUNCTIONS`，`LOGPERF_TU_FUNCTIONS` | 32，LogPerf 包装 256，香山入口接受 1～2147483647 | skeleton 参数，控制翻译单元函数和表数量、活动表分片。P-06、P-07、P-14 |
| `-max-eval-rounds`，`--max-eval-rounds`，`--max-round`，`F54_MAX_EVAL_ROUNDS` | pass／独立入口默认 256，香山脚本默认 100000，F54 香山、ROB、LogPerf 包装默认传 256 | 求值收敛上限，E-11 |
| `-max-fixed-point-rounds` | 256 | 固定点内部迭代上限，E-15 |
| `-dispatch`，`--dispatch`，`--event-staged-dispatch`，`F54_DISPATCH` | skeleton 默认 `switch`，外围省略，Make 空 | 切换 `switch`／`straight`，影响扫描、内联、活动字和 TU 估算，P-06、P-15～P-19、P-21、E-23。E-26 按选定入口汇总续轮请求 |
| `-round-continuation`，`--round-continuation`，`--event-staged-round-continuation`，`F54_ROUND_CONTINUATION` | shape 默认 `legacy`，外围省略，Make 空 | 切换 `legacy`／`precise`，P-12～P-13、P-20～P-21、P-84～P-85、E-01、E-11、E-17～E-19、E-22、E-25～E-26、E-73、E-77、E-92 |
| `-dynamic-counts`，`--dynamic-counts`，`--event-staged-dynamic-counts`，`F54_DYNAMIC_COUNTS` | 0 | shape、skeleton、emit 须一致。插桩并保留性能计数，关闭活动字寄存器或预算内联等形态，P-15～P-17、P-19、P-21、E-02、E-05～E-06、E-21～E-22、E-73～E-75、E-77、E-90 |
| `-inline-limits`，`--inline-limits`，`--event-staged-inline-limits`，`F54_INLINE_LIMITS` | skeleton 默认 0，外围省略，Make 空 | 动态计数关闭时为 switch 启用带字节预算的内联选型，P-17 |
| `-activity-word-registers`，`--activity-word-registers`，`--event-staged-activity-word-registers`，`F54_ACTIVITY_WORD_REGISTERS` | pass 0，Make 空 | 允许在适用位置用局部活动字，P-15～P-16、P-19～P-21、P-84、E-19 |
| `-elide-perf-counters`，`--elide-perf-counters`，`--event-staged-elide-perf-counters`，`F54_ELIDE_PERF_COUNTERS` | pass 0，Make 空 | 省性能计数，动态计数强制保留，E-21、E-74～E-75 |
| `-segment-large-supernodes`，`--segment-large-supernodes`，`--event-staged-segment-large-supernodes`，`F54_SEGMENT_LARGE_SUPERNODES` | shape 默认 0，外围省略，Make 空 | 大节点分段及跨段帧，P-17、P-81、P-87、P-89、P-92、E-13 |
| `F54_PROVENANCE`，`LOGPERF_PROVENANCE` | 进程未设时关，值 `1` 开，LogPerf 包装默认传 1 | 来源保留、覆盖检查、虚拟行和旁表，S-02、S-06～S-09、S-11、S-13、S-61～S-62、P-22、P-70～P-71、P-127～P-128、E-01、E-07～E-08、E-23、E-72、E-80、E-95 |
| `-cross-node-values`，`WOLVRIX_F54_CROSS_NODE_VALUES` | pass 关，完整驱动仅环境值 `1` 打开，LogPerf staged 包装显式开启 | 分图统计 JSON 附加跨节点已发布值统计 |
| `-model-output` | 各统计 pass 路径空，F54 驱动显式指定阶段内报告路径 | 结构统计 JSON，F54 驱动沿用各段的 `model.json` 路径 |
| `-checkpoint`，`--no-checkpoints`，`--store-grh-checkpoints`／`--no-store-grh-checkpoints`，`F54_STAGE3_CHECKPOINTS`，`XS_GRHSIM_STORE_GRH_CHECKPOINTS` | pass 路径空，完整驱动默认写，两项 Make 变量默认 1，F54 香山、ROB 和 LogPerf 专用生成包装显式关 | 校验通过后写阶段检查点，E-90 及阶段一、二 verify |
| `--checkpoint-dir`，`F54_XS_GENERATION` | 香山缺省为最终 GRH 同级 `event-staged/`，F54 香山包装传 `$(F54_XS_WORK)/generation` | 驱动的阶段检查点、结构统计和计时目录。E-90 |
| `--[no-]roundtrip-verify`，`XS_GRHSIM_ROUNDTRIP_VERIFY` | event-staged 关。根 Make 变量 1 时由脚本取其默认 | 回放阶段三检查点并比较规范 JSON，E-90 |
| `--from-stage2`，`F54_STAGE3_FROM_STAGE2` | 关 | 独立入口直接加载阶段二检查点，E-90 及阶段一、二执行入口 |
| `--resume-from-flat-grh`，`XS_GRHSIM_RESUME_FROM_FLAT_GRH_JSON` | 关 | 香山从已有扁平 GRH 进入阶段一，影响全流程输入 |
| `--simulation-model`，独立阶段三 `--model`，`XS_FIRRTL_SIMULATION_MODEL` | 独立入口 `event-staged`，香山脚本须显式选择，香山根 Make `event` | 选择当前流水线并决定二态投影入口，S-01、E-90 及全流程 |
| `--input`，`--sources-manifest`，香山输入位置参数，`F54_INPUT`，`XS_FIRRTL_MANIFEST`，`F54_XS_SOURCES` | 独立 run 输入必填，清单选项空，独立 Make `F54_INPUT` 空。根 Make 传 `$(XS_FIRRTL_BUILD)/sources.json`，F54 香山包装默认读 `ptmp/firrtl-ingest/F49/inputs/event-sources.json` | 选源文件、混合清单或检查点，E-90 及全流程输入 |
| `--dut-dir`，`F54_HDLBITS_DUTS`，`--inputs`，`--duts` | `F54_HDLBITS_DUTS` 默认 `testcase/hdlbits/dut`。相应子命令要求传入输入，阶段二 `suite` 在 `--dut-dir` 和 `--inputs` 中二选一 | 批量入口的输入选择 |
| `--fixed-points` | 空 | 阶段一 `determinism` 附加固定点数检查，S-20 的结果 |
| `--output`，`F54_OUTPUT`，`F54_STAGE2_OUTPUT`，`F54_STAGE3_OUTPUT` | 独立 run 必填，Make 默认 `$(F54_WORK)/stage1`、`$(F54_R02_WORK)/stage2`、`$(F54_R03_WORK)/design` | 独立驱动输出根，含检查点、报告与模型目录 |
| `F54_WORK`、`F54_R02_WORK`、`F54_R03_WORK`、`F54_XS_WORK` | 分别为仓库下 `ptmp/firrtl-ingest/F54/rounds/` 的 `R01`、`R02`、`R03`、`R06` | 各生成入口的工作目录、默认输出及暂存路径。E-01、E-90 |
| `F54_FLAT_PROBE` | `ptmp/firrtl-ingest/F50/complete/xiangshan_flat_grh.json` | 香山规模探针的输入 |
| `F54_MEDIUM_INPUT`、`F54_MEDIUM_CASE`、`F54_MEDIUM_ROUTE` | 缺省输入是 `F54_MEDIUM_CASE=XsReal044SramSramtemplateLarge` 的生成 SV，路线为 `event-staged` | SRAM 组件的输入和生成路线 |
| `--cases`、`--capacities`，`F54_TRACE_CASES`、`F54_TRACE_CAPACITIES` | CLI 必填，Make 为 `event pending`、`1 35` | 选择 trace 用例和每次生成容量，P-31 等 |
| `run --kind` | 省略。可用 `hdlbits`、`trace`、`fixture` | HDLBits 路线额外生成模型宿主别名，E-01、E-02 |
| `F54_XS_GENERATION_TIMEOUT`、`F54_XS_GENERATION_TIMEOUT_FLAGS` | `15m`、`--kill-after=5s` | F54 香山生成的超时与终止宽限 |
| `--generate-only`、`F54_STAGE3_COMPILE` | CLI 默认关，Make 默认为 1。Make 取 0 时打开该选项 | 控制发射后是否编译，E-09 |
| `F54_STAGE3_SKIP_BUILD`、`--compile-jobs`／`F54_STAGE3_COMPILE_JOBS`、`--case-jobs`／`F54_STAGE3_CASE_JOBS` | 分别为 0、1、CLI 的 1 或 HDLBits Make 目标的 8 | 生成器构建准备、产物编译并行和 HDLBits 批量生成并行 |
| `-output`，香山 `--emit-cpp-dir` | emit 必填，香山默认检查点根下 `model/`，根 Make 的 `xs_firrtl_grhsim` 传 `$(XS_FIRRTL_BUILD)/model` | 选择发射与发布目录，E-01、E-06～E-09 |
| `--[no-]overwrite-emit-cpp`，`XS_GRHSIM_OVERWRITE_CPP` | 开 | 允许替换已有发射目录，E-01 |
| `WOLVRIX_F54_COUNTS_PATH` | 空 | 生成模型计数快照的路径前缀，E-05 |
| `WOLVRIX_F54_COUNTS_EVAL_OFFSET` | 0 | 计数对齐起点，E-05、E-22 |
| `WOLVRIX_F54_COUNTS_EVALS_PER_CYCLE` | 1，至少按 1 处理 | 每周期的求值次数，E-05、E-22 |
| `F54_MODEL_PCH` | 生成 Makefile 未赋值，香山 F54 构建包装为 1 | 值恰为 1 时，函数 TU 和 API 对象复用内部头的 PCH，E-09 |
| `F54_XS_PCH_OVERLAY` | 空 | 香山构建包装启用 PCH 后，非空路径用于附加 PCH 规则，空路径使 `build_f54_xs_emu` 检查生成的 Makefile 是否包含 `F54_MODEL_PCH`。E-09 |
| `CXX`，`--cxx`，`F54_STAGE3_CXX` | 生成 Makefile 在变量未定义或为 Make 内建默认时设 `clang++`，独立驱动和阶段三 Make 包装默认传 `clang++` | 构建生成的模型，E-09、E-31 |
| `CXXFLAGS`，`--cxxflags`，`F54_STAGE3_CXXFLAGS` | 生成 Makefile 缺省 `-std=c++20 -O1 -Wno-psabi`，独立驱动和阶段三 Make 包装默认传 `-std=c++20 -O2 -Wno-psabi` | 编译模型和 PCH 的编译选项，E-09 |
| `CPPFLAGS` | 空 | 编译与 PCH 的预处理选项，E-09 |
| `AR` | `ar` | 模型归档工具，E-09 |
| `VPI_VECVAL` | 缺省由运行时头提供 | 复用宿主 DPI 类型，E-50 |
| `__BITINT_MAXWIDTH__` | 由编译器定义 | 检查原生宽值能力，E-02、E-31 |

F54 的独立生成、专用香山、ROB 和 LogPerf 目标有各自的转发列表。根 Make 的 `xs_firrtl_grhsim` 在 staged 路径直接转发容量、函数及 TU 上限、分派、分图模式、画像、发布代价、两项无上限开关和大节点分段。各入口的传参位置见[化简开关](simplify-rules.md#开关清单)、[分图开关](partition-rules.md#开关清单)和[发射开关](emit-rules.md#开关清单)。

## 待迁移规则

按规则的现有实现段统计。标有活动率门槛待迁移的规则各计一条。发射表的 P-92 与分图表的 P-92 是同一条从发射迁往分图的规则，汇总只计一次。

| 来源段 | 去向段 | 不重复条数 |
| --- | --- | ---: |
| 化简 | 分图 | 21 |
| 发射 | 化简 | 14 |
| 发射 | 分图 | 40 |
| 合计 | | 75 |

| 来源 → 去向 | 类别 | 规则 | 迁移风险 |
| --- | --- | --- | --- |
| 化简 → 分图 | 解码族候选 | P-120 | 保留候选门槛、行序与合法性约束。候选标注与 P-34 的原子调度及 P-91 的查找布局相连 |
| 化简 → 分图 | 反馈内位片 | P-121～P-126 | 现有切点分析和片段物化共同展开位依赖，供 S-18 区分伪环与真环、S-20 收缩残余真环。迁移前需明确分析和物化各自的归属，以及化简如何保留所需的位依赖 |
| 化简 → 分图 | 正活动率门槛 | S-22～S-30 | 常量折叠检查可删除的输入定义。共享、恒等式转接和公开目标转接检查待删运算。等价改写留在化简 |
| 化简 → 分图 | 构造、切片和数组读选择 | P-127～P-129 | 旧活动率判据分别比较新增切片与消除的运算、逐字段展开与旧构造，以及叶读与根选择的成本。保留现有改写决策和边界候选 |
| 化简 → 分图 | 写口合并和标注 | P-130～P-131 | 保持事件门、优先写序及独立使能。写组注记与 P-77 的依赖和终止边界相连 |
| 发射 → 化简 | 静态事实和局部等价改写 | S-31～S-34、S-61～S-70 | 直接提前全图改写可能改变成员、公开值、槽名和来源。局部应用需保留可用性和可见性 |
| 发射 → 分图 | 读取缓存、存储和表达式表示 | P-45～P-52、P-61～P-65、P-81～P-83、P-90～P-91、P-93 | 保留状态版本、缓存作用域、叶布局、位偏移、结果槽和发布边界 |
| 发射 → 分图 | 守卫、写批和活动通知 | P-12～P-13、P-20～P-21、P-84～P-89 | 保持守卫求值时机、成员顺序和状态唤醒。重新分组可能改变掩码、帧和续轮行为 |
| 发射 → 分图 | 运行入口及代码边界 | P-11、P-14～P-19、P-23、P-92 | 保持调用顺序、函数签名、成员、活动字与共享帧的传递方式 |
| 发射 → 分图 | 翻译单元切分 | P-06～P-07 | 归属待定。保持文件分组、字节估算和表项预算，代码分组会影响来源的虚拟行分配 |

P-22 沿用原编号，归固定发射。它依据已定成员汇总来源，与 E-07、E-08、E-23 一起记录调试信息。

## 维护规则

- 新增、修改或撤下规则时，在任务书中列明编号，核对并随代码更新规则表。表与代码一致才完成该轮。
- 新规则先登记为「计划中」，再实现。每条规则都附例子，写出相关操作数与结果。
- 发射按已定结构生成代码。发射过程中仍选运行结构或发射形态的条目，登记待迁移并写明归属。

依据 [F55 §4.3](../../../pdocs/firrtl-ingest/F55-event-model-and-pass-tuning.md#43-维护规则)。
