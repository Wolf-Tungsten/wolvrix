# GRHSIM-event 规则索引

| 规则表 | 范围 | 条数 | 含待迁移内容 |
| --- | --- | ---: | ---: |
| [重构表](reconstruct-rules.md) | 展平前与化简后恢复字级运算 | 4 | 0 |
| [化简表](simplify-rules.md) | 导入、规范化、全图和节点内的等价改写 | 26 | 3 |
| [分图表](partition-rules.md) | 定锥、合并、拆分、复制、定序及发射前的结构规划 | 34 | 0 |
| [发射表](emit-rules.md) | 将计划映射为 C++ 模型、清单和辅助文件 | 25 | 0 |
| 跨表去重合计 | | 89 | 3 |

[调度模型](scheduling-model.md) 定义求值相序、活动位、就地写与 NBA 的正确性条款。[编号对应表](rule-id-map.md) 提供历次报告和提交中旧编号的去向。各表末尾单列校验。

## 规则适用范围

[单次生成与 CCD 识别](../grhsim-static-topology.md) 说明静态分图的输入边界、编译期分组和运行时绑核的差异。

`event-two-layer` 按模型的仿真线程数（`-sim-threads`）区分路线，不按生成模型的工作线程数（`-threads`）区分。范围标在条款上，同一编号可跨列。未区分线程的条款在原适用条件下共享；旧分图模式不因此启用多线程。

| 规则 | 共享 Shared | 单线程 Serial（1T） | 多线程 Parallel（>1T） |
| --- | --- | --- | --- |
| R、S、P-02、P-28～P-30 | 重构、化简、执行锥、语义归属、数据依赖、旧值可见性、写序、保序效果及 NBA | 保留完整外部效果链 | 仅按 P-30 的任务和 DPI 条件放宽效果链 |
| P-31～P-34 | 收缩和装箱须满足事件覆盖、依赖无环、箱内顺序及跨箱和跨阶段发布约束 | 允许有限门域兄弟，按寄存器束估价；保留 Compute 序，不建宏任务表 | 独立执行 B1～B3，双缓存组按纯 WAR 来源筛选候选，零样本且无状态分片时可按共同下游重排；宏任务收缩、缓存簇归属、前驱投影及可选的状态边界分片 |
| P-14、P-15、P-25、E-06、E-08、E-19、E-21 | 逻辑槽、首次激活、门资格、变化通知与续轮 | 顺序扫描 Event，紧凑活动字节和尾字掩码 | 并行 Event、按任务拆分物理字节、跨投影顺序证明及同步发布 |
| E-04、E-05、E-16、E-17、E-20 | 求值相序、收敛、任务和 DPI 的可观察效果、NBA 写序 | 直接执行批次，按原序调用 | 线程等待与发布、在线校准、小轮串行派发、按序回放及并行提交 |

共享的是正确性约束，不要求两条路线选择相同的箱、槽号或存储布局。例如，Compute 必须读到旧状态；就地写时，跨任务的旧值读取仍须先于覆盖，不能仅因初始线程相同而省去依赖。多线程模型在小轮只用主线程执行，仍遵守多线程计划，不切回 1T 路线。

## 四段流水线与 pass 清单

**化简 → 分图指导模型 → 分图 → 发射**，共 25 个 pass。指导模型发布可选的采样签名和静态发射分量，见[分图指导模型](partition-rules.md#分图指导模型)。分图生成调度、局部计划、形态及骨架，发射写出已定模型。

| 归属 | 数量 | pass |
| --- | ---: | --- |
| 重构 | 2 | `grhsim-reconstruct-idioms`、`grhsim-reconstruct-verify` |
| 化简 | 8 | `grhsim-simplify-two-state-map`、`grhsim-simplify-import`、`grhsim-simplify-normalize`、`grhsim-simplify-fold`、`grhsim-simplify-share`、`grhsim-simplify-cheapen`、`grhsim-simplify-state`、`grhsim-simplify-verify` |
| 分图指导模型 | 1 | `grhsim-guide` |
| 分图 | 12 | `grhsim-partition-decode`、`grhsim-partition-cones`、`grhsim-partition-coarsen`、`grhsim-partition-merge`、`grhsim-partition-duplicate`、`grhsim-partition-order`、`grhsim-partition-verify`、`grhsim-partition-verify-events`、`grhsim-partition-local`、`grhsim-partition-shape`、`grhsim-partition-verify-plan`、`grhsim-partition-skeleton` |
| 发射 | 1 | `grhsim-emit` |
| 结构统计 | 1 | `grhsim-stats`，以 `-part` 选择 `simplify`、`partition` 或 `emit` |

完整驱动在化简迭代后先标注解码候选，再校验化简并记化简统计，随后启动指导模型和定锥。`pack` 跳过指导模型。分图定序后依次执行调度校验、分图统计、局部规划、形态规划、计划校验、发射统计和骨架规划，然后发射。独立分图的 `event-two-layer` 从定锥进入分组，在 `merge` 中形成已定序的调度，再执行事件校验与分图统计。阶段三的事件调度可从内存会话或 v2 检查点进入，依次执行 `local → shape → verify-plan → emit-stats → skeleton → emit`，计划校验按 `sn_event` 和实际混箱成员重放。

## 分图日程

日程按执行次序列出，同一规则可对应多个步骤。`grhsim-partition-merge` 的 `equal` 模式跳过两趟代价合并，`adjacent` 和 `graph` 按静态唤醒源估算代价，不读取外部分图画像。`pack` 沿 Compute 拓扑序装箱，再建效果节点。候选扫描的细节见[分图表](partition-rules.md#规则条目)。

事件模式内的 P-31 在 `K>1` 时默认启用 B1，显式 `-event-contract=0` 可关闭。`partitionEventNodes` 在写出第一层归属旁表后执行逆拓扑和正拓扑两趟扫描，每趟在当前簇依赖图上核对合并条件。P-32 定簇拓扑序，P-33 按语义节点容量对其连续区间动态规划装箱，P-34 定箱内序并物化事件、解码族及边界。缺省 `K=1` 继续采用第一层独占箱的调度，显式开启 B1 时允许整簇成箱。

| 步 | 所在 pass | 规则与动作 | 挑选方式 | 停止条件 | 变体 |
| --- | --- | --- | --- | --- | --- |
| `annotateDecodeFamilies` | `grhsim-partition-decode` | P-01 | 按输入和常量归并，保留各位模式的最小比较 ID | 扫尽比较 | 至少 8 个不同模式 |
| `classifyCones` | `grhsim-partition-cones` | P-02 | 从根逆向回溯，再逆拓扑补齐 Compute | 根与依赖耗尽，遇环报错 | 活动驱动输出改变输出和延迟任务的根 |
| `coarsenGraph` | `grhsim-partition-coarsen` | P-02 | 从外部效果根发起 SSA 遍历，再扫其余操作 | 扫尽外层操作，遇环报错 | 单运算 Compute 单元 |
| `splitSharedValues` | `grhsim-partition-merge` | P-06 | 分组前扫描恰有两个 Compute 组合读者的值，为其中一个读者复制小生产锥 | 扫尽候选，应用受预算约束 | 默认关，锥最多 4 个运算 |
| `InitialCombinational` | `grhsim-partition-merge` | P-01，`decodeFamilyMerge`、`sameSourceMerge` | 按效果区间、唤醒源键、原单位序扫描，依次试专用族、同源合并、单置 | 扫尽组合单元 | 同源可解除容量限制，唤醒源可使用精确集合 |
| `InitialEffects` | `grhsim-partition-merge` | P-03，`writeGroup`、`callSingleton` | 按原单位序交错处理写口共组和调用单置 | 扫尽效果单元 | 写按状态与规范门共组 |
| `SameActivity` | `grhsim-partition-merge` | P-26，`sameActivityMerge` | 应用所有有直接数据依赖且全部成员采样 `need` 相同的合法候选 | 无可应用候选 | 默认关，使用真实采样签名 |
| `PrivateProducers` | `grhsim-partition-merge` | P-04，`privateProducerMerge` | 逆组合单位序，按当前 owner 找唯一合法读者 | 单趟扫描结束 | — |
| `RebuildCombinational` | `grhsim-partition-merge` | P-04 | 按原单位序重填，拓扑同次就绪时取小节点号 | 排完存活组合节点，遇环报错 | `legacy` 且固定代价为 0 时沿用原指纹 |
| `AdjacentCost` | `grhsim-partition-merge` | P-05，`adjacentCostMerge` | 按组合拓扑序试相邻项，保留合并前项 | 单趟扫描结束 | `legacy`、`adjacent`、`graph` |
| `GraphCost` | `grhsim-partition-merge` | P-05，`graphCostMerge` | 试数据邻居及共用值的连续读者，按当前代表和秩限额查环 | 候选耗尽 | 仅 `graph` |
| `CompactPartition` | `grhsim-partition-merge` | P-05 | 按组合拓扑序压实，按原编号附加效果节点 | 扫尽节点 | `legacy`、`equal`、`adjacent`、`graph` |
| `TopoMinCut` | `grhsim-partition-merge` | P-05，`topoMinCutMerge` | 以去重跨箱值数为代价，按拓扑序和成员容量求最优连续分段 | 扫尽可合并区间并回溯 | 默认关，适用于执行 `CompactPartition` 的模式 |
| `SplitActivity` | `grhsim-partition-merge` | P-27，`splitActivity` | 按节点顺序对采样 `need` 精确分组，应用合法且判据为正的候选 | 扫尽本步入口节点 | 默认关，使用真实采样签名 |
| `DuplicateProducers` | `grhsim-partition-duplicate` | P-06，`duplicateProducer` | 先按收益／成本和编号排序，再按当前归属重算 | 扫完正分候选，每个节点至多参与一次接受变更 | 预算按运算个数计，零预算可只输出统计 |
| `PrepareStateAccess` | `grhsim-partition-order` | P-07 | 按图序登记状态与端口，按 `writerOrder` 找交错门 | 扫尽状态和操作 | — |
| `PeelInterleavedWriters` | `grhsim-partition-order` | P-07 | 按状态序及写口序收集交错门状态的全部写口 | 一次整批剥离 | — |
| `BuildDependencies` | `grhsim-partition-order` | P-07 | 枚举跨节点数据、状态访问和效果的先后约束 | 建完依赖图 | — |
| `PeelCyclicWriters` | `grhsim-partition-order` | P-07 | 在环中按标量优先、位宽、状态 ID 选取可剥离状态 | 依赖无环，若无可剥离状态则报错 | 每次剥离一个状态并增量更新 |
| `ComputeTopologicalOrder` | `grhsim-partition-order` | P-08 | 就绪写优先，同类按节点号；语义装箱只在效果与依赖允许的区间内推迟写 | 就绪队列耗尽并完成区间定序 | — |
| `GroupAnnotatedWrites` | `grhsim-partition-order` | P-09 | 正向扫描同标注同门写，按依赖及效果期限发出组 | 扫描和待发组清理完成 | 可解除写组的容量限制 |
| `LegalizeAndOrder` | `grhsim-partition-order` | P-10 | 重映射顺序和副本，按原拓扑和写序排列节点成员 | 定序、映射和边界完成 | — |
| `AnalyzeOrderedGraph` | `grhsim-partition-order` | P-11、P-12 | 收集成员权重、纯度、使用者和状态访问 | 扫尽成员 | — |
| `SinkPrivateComputations` | `grhsim-partition-order` | P-11，`sinkPrivateCalculation` | 逆 Compute 和成员顺序试下沉到独占读者 | 单趟扫描结束 | 可解除目标容量限制 |
| `DelayCompatibleWrites` | `grhsim-partition-order` | P-12 | 暂存兼容的无标注写，跨纯组合间隙延后 | 单趟扫描，每组累计至多跨 8 个组合节点 | 可解除组容量限制 |
| `ContractAdjacentWrites` | `grhsim-partition-order` | P-12，`mergeAdjacentWrites` | 正序收缩相邻的兼容无标注同门节点 | 单趟扫描结束 | 可解除组容量限制 |
| `RefreshOrderedGraph` | `grhsim-partition-order` | P-10 | 压实最终顺序并重算副本、边界和状态访问 | 映射和边界更新完成 | — |
| `verifySchedule` | `grhsim-partition-verify` | P-10，[调度校验](partition-rules.md#校验清单) | 核对归属、门、顺序、NBA、激活、副本和边界 | 核对完成，失败即停 | 按需保存检查点 |
| `collectStats` | `grhsim-stats` | P-10，[分图统计](partition-rules.md#分图结构统计) | 汇总节点、状态、边界和可用的解码、复制数据 | 汇总完成，按需写 JSON | `-part=partition`，可加跨节点值统计 |
| `SimplifyAndPlanReadsWrites` | `grhsim-partition-local` | P-13，`reuseStateRead`、`planElementRead`、`planRowReads`、`planAggregateWrite`、`planCaches` | 按守卫和状态版本扫描 Compute 成员，再规划缓存 | 各节点的扫描完成 | 局部改写开关 |
| `PlanStorageAndScopes` | `grhsim-partition-shape` | P-14～P-23 | 规划活动行与存储，再按 Event、Output、Compute、NBA 各自的成员顺序扫描 | 扫描和形态记录归并完成 | 续轮、插桩及分段选项 |
| `runVerifyPlan` | `grhsim-partition-verify-plan` | P-13～P-23，[计划校验](emit-rules.md#校验清单) | 核对 LocalPlan、Shape 和调度 | 核对完成，失败即停 | 按需保存检查点 |
| 发射结构统计（`writeStatsRecord`） | `grhsim-stats` | P-13～P-23，见[发射统计](emit-rules.md#e-23-模型文件清单与发射统计) | 汇总冻结计划的 Compute 成员与改写 | 汇总完成，按需写 JSON | `-part=emit` |
| `PlanSkeleton` | `grhsim-partition-skeleton` | P-23、P-24、P-25 | 按入口及阶段次序规划，活动字并行处理后按字号归并 | 函数、表及来源记录归并完成 | `switch` 或 `straight`，可选局部活动字与内联 |
| `PlanTranslationUnits` | `grhsim-partition-skeleton` | P-24 | 按原顺序和相应预算为函数、活动表装箱 | 所有组边界写入骨架 | 按函数数与估算字节、表数与总表项数分组 |

## 阶段三统计格式

事件模式 `grhsim-emit-stats-v2` 保留 `operations`、`local_rewrites`、`rewrites`、`node_operations`，按 `local_rewrites_by_event.top/gate` 分组，并用 `event_two_layer` 下的 `supernodes`、`supernodes_by_event`、`activity_words`、`activity_slots_by_event`、`event_detector_slots`、`notifications` 和 `segmentation` 记录统计。事件版 `dynamic-count-nodes.tsv` 使用 `event` 列，值为 `top` 或 `gate`，仍按箱 ID 从 0 编号。旧模式的 `grhsim-emit-stats-v1`、三类 `local_rewrites_by_kind` 和 `kind` 节点表保持原协议。`scripts/grhsim/logperf_counts.py` 同时读取两套格式，动态快照按箱 ID 对应节点行。规则细节见 [E-09](emit-rules.md#e-09-运行时计数与快照) 和 [E-23](emit-rules.md#e-23-模型文件清单与发射统计)。

## 开关汇总

列出直接 pass 参数和主要外围入口。命令行别名、Make 转发及各层默认值见[化简开关](simplify-rules.md#开关清单)、[分图开关](partition-rules.md#开关清单)和[发射开关](emit-rules.md#开关清单)。

生成期的公共参数由 `transform::makePass` 解析，格式为 `-gen-名称=值`，只对当前 pass 生效。需要跨阶段一致的参数由调用方逐次传入；前端通过 `read_sv`、`read_sources` 或 `read_firrtl` 的 `generation_args` 接收相同格式。示例：向 shape 传 `-gen-waveform=1`，向 skeleton 传 `-gen-snapshot=1`。这些是库内部接口，不是发布命令行选项。布尔参数只接受 0 或 1，空值、重复键和未知键报错。

新增生成参数须在 `lib/core/generation_options.cpp` 登记类型，并在各阶段开关表说明默认值和作用。仓库根目录的 `make check_grhsim_rules` 对照参数定义、读取点和文档，并检查生成逻辑未重新引入环境变量。Make 变量只用于构造驱动参数，仿真运行期不读取环境变量；通过 `Model::RuntimeOptions options; Model model(options);` 按实例传值，详见发射表。

| 参数 | 默认或入口 | 作用与规则 | 接收 pass |
| --- | --- | --- | --- |
| `-all-graphs` | 关闭 | 展平前投影全部模块，S-01 | `grhsim-simplify-two-state-map` |
| `-simplify-leaves` | 关闭 | 仅配合 `-all-graphs` 在二态投影后先化简无环 FIRRTL 纯组合叶模块，S-01 | `grhsim-simplify-two-state-map` |
| `-prune-local` | 关闭 | 仅配合 `-all-graphs` 在二态投影前清理通过局部环检查的 FIRRTL 模块的无用驱动链，S-01 | `grhsim-simplify-two-state-map` |
| `-top` | 省略时按各 pass 的选图顺序推导 | 选图 | `grhsim-reconstruct-*`、`grhsim-simplify-*`、`grhsim-guide`、`grhsim-partition-*`、`grhsim-emit`、`grhsim-stats` |
| `--generation-option`、`--event-staged-generation-option`、`GRHSIM_GENERATION_OPTIONS` | 内部驱动可重复传入 `名称=值` | 分阶段转发原生参数，其余转换为公共生成参数；发布入口不提供此选项 | — |
| `-gen-ingest-transaction-dir` | 默认系统临时目录 | 混合前端事务临时文件的父目录 | — |
| `-gen-ingest-incremental-dir` | 关闭 | 发布版增量生成的事务目录；记录输入依赖，按源文件快照复用已验证的接口、逐轮位宽结果和局部 Reset 约束。通过最终端口与绑定校验的二态模块图可从 `modules.pack` 恢复 | — |
| `-gen-ingest-incremental-local` | 关闭，发布版增量生成私有二态 FIRRTL 模型时按条件开启 | 候选模块局部共享同序、同类型、同语义属性的匿名纯表达式和已知标量常量，保留未知常量、端口、具名值和状态。仅首次 `grhsim-simplify-fold` 补偿提前共享的字面量，后续按 S-12 常规条件处理 | — |
| `-gen-ingest-prune-nodes` | 关闭；纯 FIRRTL 私有二态模型自动开启 | 语义检查后跳过不可达的纯 FIRRTL node；保留有效语句、实例输入和 DontTouch 的依赖，波形、覆盖率和语义树路径不裁剪 | — |
| `-gen-share-incremental-dir` | 关闭 | 展开后首次 `grhsim-simplify-share` 的二进制索引目录。按寄存器符号重定位候选，逐项重验等价性；未命中使用常规查找 | — |
| `-gen-ingest-profile`、`-gen-flatten-profile` | 关闭 | 混合输入和层次展平的计时诊断。显式生成请求不继承通用工具的诊断环境设置 | — |
| `GRHSIM_PARTITION_ACTIVITY_RESERVE_PRIVATE`、`GRHSIM_PARTITION_EXPRESSION_CAPACITY`、`GRHSIM_PARTITION_REQUIRE_PUBLICATION_SAVING` | Make 默认 0 | 显式转发对应公共生成参数 | — |
| `GRHSIM_PARTITION_SPLIT_SHARED`、`GRHSIM_PARTITION_SPLIT_SHARED_BUDGET`、`GRHSIM_PARTITION_SPLIT_SHARED_CENSUS` | Make 默认 1、0.10、0 | 显式转发共享值拆分参数 | — |
| `GRHSIM_SEMANTIC_DEGREE_ONE`、`GRHSIM_SEMANTIC_DEGREE_ONE_RAW_MAX` | Make 默认 off、空 | 显式转发语义收缩参数，空值不传 | — |
| `WOLVRIX_GRHSIM_WAVEFORM`、`--emit-waveform` | Make 默认 0 | 整机驱动显式启用波形生成 | — |
| `-bitplanes` | 默认关闭 | 按位平面组织状态 | `grhsim-simplify-state` |
| `-evolution-observations`、`-sketch-phases`、`-cold-floor` | 默认无轨迹、1024 相位、0.02 | 采样输入、每份轨迹的训练相位上限及冷节点下限 | `grhsim-guide` |
| `-tables` | 关闭，发布版分层双级 FIRRTL 模型自动开启 | 将满足条件的乘积项解码逻辑改写为查表 | `grhsim-simplify-assembly` |
| `-columns` | 关闭，发布版分层双级 FIRRTL 模型自动开启 | 合并具有相同控制条件的逐位运算，重建整字表达式，改写后再次共享等价节点 | `grhsim-simplify-assembly` |
| `-gen-state-work` | 默认关闭 | 从历史画像导入按状态名对齐的工作量，指导分组并在生成时固定调度顺序 | — |
| `-gen-state-access` | 默认关闭 | 从历史画像导入状态名、先验代价、读和写系数，估算组内任务的计算时间 | — |
| `-export-profile-symbols` | 默认关闭 | 独立导出逻辑符号，供设计画像匹配 | `grhsim-guide` |
| `-source` | 默认零样本，提供 `-evolution-observations` 时默认为 `bool-diff` | `predefined` 从当前图生成预定义指导记录，`bool-diff` 使用一个或多个 `-evolution-observations=PATH[:WEIGHT]` | `grhsim-guide` |
| `-portable-scenarios=N` | pass 默认 0，外层 CLI 使用采样时默认 96 | 仅用于 `bool-diff`，从轨迹提取相关活动场景，范围 0～256，0 表示关闭 | `grhsim-guide` |
| `-guide-use` | 默认 `full` | `placement-only` 限制指导信息的使用范围，不参与结构打包 | `grhsim-guide` |
| `-target-threads`、`-ccd-count` | 单组 | 预定义模型目标线程数与组数，组数必须整除目标线程数，不替代分图布局 | `grhsim-guide` |
| `-same-activity` | pass 关，staged 驱动开，`GRHSIM_PARTITION_SAME_ACTIVITY=0` 可关闭 | 启用指导日程第 1 步，P-26 | `grhsim-partition-merge` |
| `-gen-partition-activity-reserve-private` | 默认关，取 `1` 开启 | 在 P-26 的合并容量中为后续 P-04 的私有生产者预留 | — |
| `-split-activity`、`-split-activity-min-members` | 关、4，Make 显式转发 `GRHSIM_PARTITION_SPLIT_ACTIVITY` 与 `GRHSIM_PARTITION_SPLIT_ACTIVITY_MIN_MEMBERS` | 启用指导日程第 5 步并设置拆分分组下限，P-27 | `grhsim-partition-merge` |
| `-threads` | 直接 pass 默认 1，GRHSIM 驱动默认 4 | 工作线程数 | `grhsim-simplify-*`、`grhsim-partition-*`、`grhsim-emit`、`grhsim-stats`、`grhsim-guide` |
| `-cache-groups`、`-group-cores` | 1、仿真线程数 | 缓存簇和每簇物理核，乘积等于仿真线程数。发射时若指定则校验一致性 | `grhsim-partition-cones`、`grhsim-partition-merge`、`grhsim-emit` |
| `-state-cut` | 关 | 尝试按状态写目标分片 | `grhsim-partition-merge` |
| `-cluster-copies` | 0 | 跨簇复制纯表达式的操作数预算 | `grhsim-partition-merge` |
| `-pack-narrow` | 关 | 合并同使能窄寄存器 | `grhsim-simplify-state` |
| `-sim-threads`、`-threads-dpi` | 1、`none` | `grhsim` 通过 --threads 和 --threads-dpi 配置仿真线程，线程数 1～256，DPI 策略 `none` 或 `all`。多线程仅支持事件两层模式和 gsim-byte 派发。1T 直接执行批次。多线程按宏任务依赖生成初始日程，运行时分模式采样并在轮间重排，见 P-30、P-34、E-05 | `grhsim-partition-cones`、`grhsim-partition-merge` |
| `-require-dead-operation` | 关，GRHSIM 驱动显式开 | 只在存在死运算时运行删死，S-11 | `grhsim-simplify-fold` |
| `-compact-sparse` | 关闭 | 在化简后压缩稀疏 ID，保持端口次序，S-14～S-17 | `grhsim-simplify-cheapen` |
| `-balance-mux` | 0 | 首轮尝试平衡多路选择树 | `grhsim-simplify-canonical` |
| `-mode` | `off` | 字级匹配预设：`off`、`region`、`safe`、`legacy` | `grhsim-simplify-wordmatch` |
| `-sharing` | `region` | 子表达式共享范围：`global`、`region`、`private` | `grhsim-simplify-wordmatch` |
| `-concat-reduce`、`-prefix-factor` | 0、0 | 拼接归约及其前缀提取 | `grhsim-simplify-wordmatch` |
| `-and-lift`、`-cube-min`、`-boundary-safe` | 1、1、0 | 与项提升、逻辑项最小化及边界保护；预设可覆盖初值 | `grhsim-simplify-wordmatch` |
| `-min-products`、`-max-products` | 32、1024，均须 ≥ 2 | 限制矩形分解的乘积项数量 | `grhsim-simplify-p8-factor` |
| `-min-saving-percent`、`-min-net-removed` | 20（0～100）、16（非负） | 同时满足相对节省比例和净删除操作数下限 | `grhsim-simplify-p8-factor` |
| `-unit`、`-modular` | 1、0 | 无符号单位区间化简、模运算范围改写 | `grhsim-simplify-p8-interval` |
| `-preserve-histogram` | 1 | 保护直方图计数结构 | `grhsim-simplify-p8-interval`、`grhsim-simplify-p8-hold` |
| `-implication`、`-known-nonzero`、`-bit-mask` | 均为 1 | 复合蕴含、已知非零和位掩码化简 | `grhsim-simplify-p8-boolean` |
| `-mux-factor`、`-nested-mux`、`-resub6` | 均为 1 | 选择器提取公因子、嵌套选择化简和至多六输入的逻辑替换 | `grhsim-simplify-p8-boolean` |
| `-h1`、`-h23` | 1、1 | 识别选择器自保持及增量为零时的自保持 | `grhsim-simplify-p8-hold` |
| `-wide-only`、`-skip-perf`、`-max-overrides` | 0、1、3（0～4） | 仅对宽于 64 位的数据做 H2/H3、跳过性能寄存器、限制外层覆盖深度 | `grhsim-simplify-p8-hold` |
| `-full`、`-partial`、`-slice-collapse` | 均为 1 | 完整重组、连续片段合并、嵌套切片折叠 | `grhsim-simplify-p8-slice` |
| `-logic-domain` | `2state` | 选择原两态投影或 `4state` 双向量映射，S-01 | `grhsim-simplify-two-state-map` |
| `-randomize-uninitialized` | `0` | 设为 `1` 时在初始化阶段随机填充四态存储的隐式初值，S-01 | `grhsim-simplify-two-state-map` |
| `-randomize-initial-x` | `0` | 设为 `1` 时在零时刻静止后一次性填充四态存储中残留的 X，S-01 | `grhsim-simplify-two-state-map` |
| `-packed-logic` | `0` | 单模型四态下用同一机器字的高低两半编码窄标量，保留端口的 aval、bval 形式，S-01 | `grhsim-simplify-two-state-map` |
| `-guarded-variant` | 未设置 | 实验双模型的 `fast` 或 `fallback` 变体，S-01 | `grhsim-simplify-two-state-map` |
| `-coalesce`、`-self-hold`、`-identity`、`-invariant`、`-unread`、`-duplicate`、`-groups`、`-split-arrays` | 均开 | 写口、状态声明、寄存器数组拆分及写组，S-18～S-22、S-26 | `grhsim-simplify-state` |
| `-unread-pairs` | 关 | 和 `-unread` 一起删除无人读的残余 X 初始化状态对，S-20 | `grhsim-simplify-state` |
| `-in-memory` | 直接 pass 关，完整驱动开 | 阶段二从会话存取调度，校验要求同一会话有当前图修订的调度 | `grhsim-partition-{cones,coarsen,merge,duplicate,order,verify,verify-events}`、`grhsim-stats -part=partition` |
| `-activity-driven-outputs` | 直接 pass 关，GRHSIM Python 驱动的旧模式默认开，事件模式要求关 | 输出与延迟实参的根、边界和发布，P-02、P-10、P-15、P-17、E-22 | `grhsim-partition-cones` |
| `-partition-mode` | `legacy` | 定锥时记录模式。独立分图和代码生成入口的 `--partition-mode event-two-layer` 或 `GRHSIM_PARTITION_MODE=event-two-layer` 启用 P-28～P-34 | `grhsim-partition-cones`、`grhsim-partition-merge` |
| `-event-contract` | 事件模式 `K>1` 时为 `1`，其余为 `0` | `--event-contract 0/1` 或 `GRHSIM_EVENT_CONTRACT=0/1` 显式控制 P-31。整机参数为 `--event-staged-event-contract` | `grhsim-partition-cones`、`grhsim-partition-merge` |
| `-semantic-ownership-output` | 路径空 | 在 `event-two-layer` 模式下写出第一层 Compute 运算归属旁表 | `grhsim-partition-merge` |
| `--semantic-ownership-output`、`F58_SEMANTIC_OWNERSHIP` | 路径空、默认关 | 分别在 `partition.py run` 和 `f58_event_census` 启用第一层归属旁表 | — |
| `GRHSIM_OWNERSHIP_LEFT`、`GRHSIM_OWNERSHIP_RIGHT`、`GRHSIM_OWNERSHIP_EXAMPLES` | 两个输入路径均为空，样本数 5 | `compare_grhsim_semantic_ownership` 按运算身份比较两份旁表的归属与类别 | — |
| `-capacity`／`--capacity` | 旧模式 pass 64、staged 驱动 12,288，事件模式为 1 | 旧模式合并、复制和写组容量，P-01、P-04、P-05、P-06、P-09、P-11、P-12。事件模式为 P-33 的语义节点容量，须为正整数 | `grhsim-partition-cones`、`grhsim-partition-merge` |
| `-unbounded-same-source`、`-unbounded-writes` | 均关 | 放宽同源组合及写组容量，P-01、P-03 | `grhsim-partition-merge` |
| `-exact-wake-sources` | 关，`GRHSIM_PARTITION_EXACT_WAKE_SOURCES=1` 开启 | P-01 用精确集合判定唤醒源相同。零样本 P-31 按当前簇的共同唤醒、末读者和事件放宽计价，P-33 按箱外唤醒源估算进入和执行代价 | `grhsim-partition-merge` |
| `-same-source-adjacent` | 关，`GRHSIM_PARTITION_SAME_SOURCE_ADJACENT=1` 开启 | 精确模式下要求初始同源合并双方有直接数据依赖，P-01 | `grhsim-partition-merge` |
| `-topo-mincut` | 关，`GRHSIM_PARTITION_TOPO_MINCUT=1` 开启 | 容量内按拓扑序做最小割装箱，P-05 | `grhsim-partition-merge` |
| `-inline-capacity` | 关，`GRHSIM_PARTITION_INLINE_CAPACITY=1` 开启 | 容量中免计合格的已内化生产者，P-04、P-05 | `grhsim-partition-merge` |
| `-gen-partition-expression-capacity` | 关，参数或 Make 取 `1` 开启 | 按单用途表达式给已内化的组合生产者免计容量，P-05 | — |
| `-boundary-cost`、`-fixed-cost`、`-wake-cost` | 依分图模式和 pass 取值 | 发布、进入和陪跑代价，P-05、P-06 | `grhsim-partition-merge`、`grhsim-partition-duplicate` |
| `-epsilon` | 0，整机 Make 可转发 `GRHSIM_PARTITION_DUPLICATE_EPSILON` | P-06 复制预算比例。事件模式零样本在 merge 按发码大小计，其他模式在 duplicate 按运算数计 | `grhsim-partition-merge`、`grhsim-partition-duplicate` |
| `-max-members`、`-decisions-output`／`--duplicate-decisions` | 4、空，驱动可传 `duplicate-max-members=N` 和决定表开关 | 生产者成员上限和决定表，P-06 | `grhsim-partition-duplicate` |
| `-gen-partition-split-shared`、`-gen-partition-split-shared-budget`、`-gen-partition-split-shared-census` | 0、0.01、0 | 分组前拆开共享值、限制新增运算比例、统计候选锥大小，P-06 | — |
| `-widths`、`-cse`、`-dead`、`-selects`、`-loads`、`-known-bits`、`-wide-slices`、`-aggregates`、`-effect-nodes` | 均开 | 节点内改写和读写计划，P-13、S-11、S-13、S-14、S-16、S-23、S-24 | `grhsim-partition-local` |
| `-max-function-ops` | 64 | 批处理和活动表分片的函数预算，P-20、P-23、P-24、E-06 | `grhsim-partition-shape`、`grhsim-partition-skeleton` |
| `-segment-max-ops` | `event-two-layer` 为 1,024，旧模式取 `-max-function-ops` | 超节点成员切分阈值，独立选项可覆盖，P-23、E-06 | `grhsim-partition-shape` |
| `-max-tu-bytes` | 524288 | 函数源码分组预算，P-24 | `grhsim-partition-skeleton` |
| `-max-tu-functions` | 32 | 活动表分片和翻译单元预算，P-24 | `grhsim-partition-skeleton` |
| `-max-eval-rounds`、`-max-fixed-point-rounds` | 直接 pass 均为 256 | 求值与固定点迭代上限，E-05、E-07 | `grhsim-partition-skeleton` |
| `-dispatch` | `switch` | 活动位布局与扫描，支持 `switch`、`straight` 和事件两层的 `gsim-byte`，P-24、P-25、E-08 | `grhsim-partition-shape`、`grhsim-partition-skeleton` |
| `-inline-limits` | 关 | 活动派发内联预算，P-25、E-08 | `grhsim-partition-skeleton` |
| `-gsim-byte-node-budget`、`-gsim-byte-batch-budget` | 32768、65536 字节 | `gsim-byte` 单节点及活动字批次内联预算，P-25、E-08 | `grhsim-partition-skeleton` |
| `-round-continuation` | `legacy` | 续轮模式，P-14、P-18、P-25、E-19 | `grhsim-partition-shape` |
| `-segment-large-supernodes` | `event-two-layer` 开，旧模式关 | 是否启用大箱函数切分，显式 `0` 或 `1` 覆盖缺省值，P-23、E-06 | `grhsim-partition-shape` |
| `-activity-word-registers`、`-elide-perf-counters` | 前者关，后者非统计模式默认开 | 局部活动字与性能计数，P-18、P-25、E-08、E-09、E-19 | `grhsim-partition-shape`、`grhsim-partition-skeleton` |
| `-dynamic-counts` | 关 | 动态计数开启时保留性能计数，关闭局部活动字与预算内联。三处设置须一致，P-25、E-09 | `grhsim-partition-shape`、`grhsim-partition-skeleton`、`grhsim-emit` |
| `-sample-state`、`GRHSIM_EVENT_SAMPLE` | 关 | 发射窗口采样模型及对象旁表，E-09 | `grhsim-partition-shape`、`grhsim-emit` |
| `-backdoor`、`--backdoor`、`--event-staged-backdoor`、`GRHSIM_EVENT_BACKDOOR` | 关 | 生成六个按 ID 读写内部状态的方法及 `backdoor-index.tsv`。写成功后全局标脏，保留事件历史。两处设置须一致 | `grhsim-partition-shape`、`grhsim-emit` |
| `-activity-word-direct-dispatch`、`GRHSIM_ACTIVITY_WORD_DIRECT_DISPATCH` | 0 | `switch` 的活动字分派形态：0 位图 `switch`，1 逐槽条件分派，2 置位槽二分分派，E-08 | `grhsim-partition-skeleton` |
| `-part` | 必填 | 选择 `simplify`、`partition` 或 `emit` 的结构统计 | `grhsim-stats` |
| `-model-output` | 路径空 | 写出结构统计 JSON | `grhsim-stats` |
| `-cross-node-values` | 默认关 | 附加跨节点值统计，完整驱动可用 `cross-node-values=1` 开启 | `grhsim-stats -part=partition` |
| `-structure-output`、`-structure-depth`、`-structure-retained-instance` | 路径空、4、实例路径空 | 额外输出 F56 分图结构三口径及模块、成员清单 | `grhsim-stats -part=partition` |
| `-event-census-output`、`-event-census-only` | 路径空、默认关 | 写出只读 Compute 事件普查，可在定锥后单独执行 | `grhsim-stats -part=partition` |
| `--event-census-output`、`--structure-output` | 路径均为空 | `partition.py run` 可输出定锥后的事件普查和定序后的结构统计 | — |
| `-event-census-canonical-roots` | 关 | 按边沿种类与采样值的 SSA 根重算事件普查 | `grhsim-stats -part=partition` |
| `--event-census-canonical-roots`、`F58_EVENT_CANONICAL_ROOTS` | 关 | 分别在 `partition.py run` 和 `f58_event_census` 启用规范根普查 | — |
| `-effect-census-output` | 路径空 | 写出只读效果聚合、依赖与收缩统计 | `grhsim-stats -part=partition` |
| `--effect-census-output`、`F58_EFFECT_CENSUS` | 路径空、默认关 | 分别在 `partition.py run` 和 `f58_event_census` 启用效果普查 | — |
| `grhsim-partition-verify-events` | 默认关 | `event-two-layer` 自动调用，也可显式调用以核对 F57 事件调度规则 | — |
| `-diagnostic-limit=N` | 无上限 | 每一违例原因保留至多 N 条诊断，计数覆盖所有违例 | `grhsim-partition-verify-events` |
| `--verify-events`、`F58_VERIFY_EVENTS` | 默认关 | 在 `partition.py run` 或 `f58_event_census` 分图完成后调用事件校验 | — |
| `--verify-events-diagnostic-limit`、`F58_VERIFY_EVENTS_DIAGNOSTIC_LIMIT` | 驱动无上限，Make 缺省 2 | 设置每一违例原因的诊断样本上限 | — |
| `--legacy-verifier-report`、`F58_LEGACY_VERIFIER_REPORT` | 路径空、默认关 | 保存旧校验器的错误计数和样本 | — |
| `-checkpoint`、`--no-checkpoints`、`--[no-]store-grh-checkpoints` | pass 路径空，驱动按入口决定是否写 | 校验通过时保存检查点 | `grhsim-simplify-verify`、`grhsim-partition-verify`、`grhsim-partition-verify-events`、`grhsim-partition-verify-plan` |
| `-output`、香山 `--emit-cpp-dir` | pass 必填，香山脚本可推导 | 模型发射和发布目录，E-23 | `grhsim-emit` |
| `-gen-track-provenance`、`LOGPERF_PROVENANCE` | 默认关，LogPerf 包装默认开 | FIRRTL 来源、覆盖与旁表，E-24 | — |
| `--from-simplify`、`--from-partition`、`--resume-from-flat-grh`、`--[no-]roundtrip-verify` | 默认关 | 简化或分图检查点重放、扁平 GRH 恢复及往返核对，见[计划校验](emit-rules.md#校验清单) | — |
| `schedule.pin` | true | Linux 优先选允许范围内共享 L3 的物理核，CPU 不足时自动关闭，E-05 | — |
| `schedule.locality` | true | 验证通过后按编译组宽启用局部性优化，E-05 | — |
| `schedule.topologyDebug` | false | 线程池启动时输出编译布局、绑定校验和每线程 CPU ID，E-05 | — |
| `-gen-phase-timing` | 0 | 输出 `grh-to-grhsim` 转换阶段计时 | — |
| `--scenario` | 解释器测试专用 | 指定测试场景和工作目录 | — |
| `-gen-counts-prefix`、`-gen-counts-stride` | 空、1 | 在 `grhsim-partition-skeleton` 为动态计数模型的无参构造指定输出前缀和每周期求值数，后者至少为 1 | — |
| `-gen-commit-placement` | 生成期，`auto` | 选择 NBA 提交布局，详见[分图开关](partition-rules.md#开关清单) | — |
| `schedule.dispatch`、`schedule.freeze` | 运行期，按组派发、继承生成计划 | 控制派发与重调度。屏障、状态传输和诊断选项见[发射开关](emit-rules.md#开关清单) | — |
| `counts.path`、`counts.offset`、`counts.evalsPerCycle` | 空、0、1 | 运行时快照目录前缀与周期对齐，E-09 | — |
| `-gen-waveform` | 生成时默认关，设为 `1` 启用 | 生成独立的 FST 波形接口，运行时显式打开并按需采样，E-01 | — |
| `-reconstruct` | 关 | 从另一份前端图和主模型的状态映射生成独立调试代码，E-01 | `grhsim-emit` |
| `-gen-bindings`、`-gen-deep-trace` | 关 | 发布脚本内部使用，记录主模型状态映射并生成 FST 层级方法，E-01 | — |
| `-gen-hide-underscore` | 关 | 发布脚本在 `default` 波形等级设置，跳过路径中有下划线开头字段的内部重建信号，E-01 | — |
| `-gen-coverage`、`-gen-coverage-modules`、`-gen-fsms`、`-gen-history`、`-gen-nets` | 关 | 重建时选择覆盖类型、模块、寄存器状态域、内部波形路径，E-01 | — |
| `-gen-coverage-skip-module` | 关 | 按模块名精确排除覆盖率采集，优先于模块筛选。UVM 分区用它跳过生成的 DUT 包装模块，E-01 | — |
| `-gen-snapshot` | 生成时默认关，设为 `1` 启用 | 生成模型状态的保存和恢复接口，E-01 | — |
| `GRHSIM_MODEL_PCH`、`CXX`、`CXXFLAGS`、`CPPFLAGS`、`AR`、`MAKE`、`MAKEFLAGS` | 见发射表 | 生成模型的构建入口，E-25 | — |

## 待迁移规则

S-09 的六个反馈内位依赖变体共用切点分析和物化。迁移时须保留 S-10 收缩残余环所需的依赖。

| 来源 → 去向 | 旧编号 | 规则 | 待迁内容与阻碍 |
| --- | --- | --- | --- |
| 化简 → 分图 | P-121 | S-09 | 逐位运算按片段执行。独立分析须保留逐位映射边。 |
| 化简 → 分图 | P-122 | S-09 | 整值多路选择按片段执行。须保留两臂及公共选择器边。 |
| 化简 → 分图 | P-123 | S-09 | 动态数组读取重组为片段数组。须保留可达行和索引边。 |
| 化简 → 分图 | P-124 | S-09 | 有序数组更新拆为每片段的选择链。须按写序保留基值、数据、使能和索引边。 |
| 化简 → 分图 | P-125 | S-09 | 二态算术按低位前缀求值。须保留前缀依赖和四态整值回退。 |
| 化简 → 分图 | P-126 | S-09 | 动态移位与位切片使用可达窗口。须保留窗口、切点和偏移依赖。 |
| 化简 → 分图 | P-130 | S-19 | 不同使能的写口归并。须保留下游使用的累计使能、数据和转移签名。 |
| 化简 → 分图 | P-131 | S-22 | 候选写组标注。须保留化简收敛判断、逐轮组统计和最终标签。 |
