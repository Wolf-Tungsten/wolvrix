# GRHSIM-event 规则索引

| 规则表 | 登记范围 | 表内条数 | 表内待迁移 |
| --- | --- | ---: | ---: |
| [化简表](simplify-rules.md) | 导入、规范化、等价化简、状态改写、结构候选及超节点局部化简 | 67 | 8 |
| [分图表](partition-rules.md) | 解码候选、执行域、合并、边界、复制、定序、校验、局部读写、缓存、形态、骨架及翻译单元规划 | 88 | 0 |
| [发射表](emit-rules.md) | 固定映射、骨架、校验和 C++ 发射 | 68 | 0 |
| 跨表去重合计 | | 223 | 8 |

运行时的调度模型（求值循环、超节点、活动位、就地写与 NBA、正确性性质与条款）单独成文：[调度模型](scheduling-model.md)。分图表的校验规则和发射表的调度骨架以它为准。

表内条数按各表总表与正文对应的有效编号计。P-92 登记分段规划，E-13 登记按既定段界发射。规则编号按 F55 §4.1 分配，`S-nn` 为化简，`P-nn` 为分图，`E-nn` 为发射。已分配编号不复用，迁移期间保留在现有实现所在的表中。F54 的 P1～P5 为正确性性质编号。

## 四段流水线与现有 pass 去向

流水线顺序为 **化简 → 分图指导模型 → 分图 → 发射**。分图指导模型产生分图所需参数，分图决定结构，发射按已定结构生成 C++。下表覆盖当前注册的 25 个 pass。化简、分图和发射分别输出本段结构统计。当前驱动在规范化后、化简迭代前运行静态活动率 pass。化简维护活动率注记，分图读取注记计算复制预算与候选成本，并在定序时传递逐值注记。

| 现有 pass | 去向 | 与 F55 §9.2 核对 |
| --- | --- | --- |
| `grhsim-simplify-project-two-state` | 化简 | 一致 |
| `grhsim-simplify-import` | 化简 | 一致 |
| `grhsim-simplify-normalize` | 化简，P-121～P-126 的结构改写待迁分图 | §9.2 列为化简，规则表进一步区分拆环所需位依赖 |
| `grhsim-guide-static-activity` | 分图指导模型，发布静态活动率注记 | 静态估计已归分图指导模型，注记供分图使用 |
| `grhsim-simplify-eliminate` | 化简 | 一致 |
| `grhsim-simplify-share` | 化简 | 一致 |
| `grhsim-simplify-cheapen` | 化简，S-71～S-73 使用静态成本 | 一致 |
| `grhsim-simplify-state` | 化简，P-130～P-131 待迁分图 | §9.2 列为化简，规则表补列写口合并与分组取舍 |
| `grhsim-partition-decode` | 分图准备，P-120 | §9.2 暂列化简。R22 迁入分图，仍在化简迭代之后、校验和检查点写出之前执行 |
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
| `grhsim-partition-local` | 分图，规划状态版本复用、聚合读写和缓存 P-61～P-65，并调用化简规则库 S-61～S-70 | §8.4 的局部化简调用 |
| `grhsim-partition-shape` | 分图，规划活动行、存储、守卫、分段与各操作形态，调用局部化简 S-31～S-34 和固定发射映射 | §8.4、§9.2。E-10 等映射在规划扫描中调用 |
| `grhsim-emit-verify` | 固定及局部计划校验由发射入口执行 | §9.2 列为发射，E-91 登记局部计划的专属校验 |
| `grhsim-emit-stats` | 发射，统计 Compute 成员和改写 | 旧成本统计已撤下 |
| `grhsim-partition-skeleton` | 分图，规划批次、活动表分片、分派与内联，调用固定骨架和来源映射，再按 P-06、P-07 规划翻译单元 | §9.2 逐条判定。E-13 消费既定段界，E-26 汇总既定活动字的续轮请求 |
| `grhsim-emit-emit` | 发射，按既定翻译单元分组写出模型文件及 E-10 的运行时描述符 | 一致 |

现有行为与注册见 [化简表](simplify-rules.md#pass-清单)、[分图表](partition-rules.md#pass-清单)、[发射表](emit-rules.md#pass-清单)与 [pass 注册](../../lib/transform/pass_factory.cpp)。目标边界见 [F55 §9.2](../../../pdocs/firrtl-ingest/F55-event-model-and-pass-tuning.md#92-目标形态)。

## 分图日程 v0

本表按现有执行次序登记分图准备、结构动作、合法化与定序，以及后续的校验、统计和局部规划。`scripts/f54/partition.py` 的 `STEPS` 依次调用阶段二的分图 pass，`lib/transform/grhsim-partition/passes.cpp` 的 `StagePass::run` 分派具体入口。`partitionGraph`、`duplicateGraph`、`orderGraph` 和 `optimizeOrderedGraph` 各通过 `partitionAgenda`、`duplicateAgenda`、`orderAgenda` 和 `orderedGraphAgenda` 调用 `runAgenda`。`classifyCones` 和 `coarsenGraph` 是固定的前置准备步。`scripts/f54/emit.py` 依次通过 `grhsim-partition-local` 和 `grhsim-partition-shape` 运行 `localAgenda`、`shapeAgenda`，发射校验及统计后通过 `grhsim-partition-skeleton` 运行 `skeletonAgenda`。完整驱动在上游运行 `grhsim-guide-static-activity` 发布原活动率注记，化简循环后先运行分图准备步 P-120，再执行化简校验、检查点写出及统计，随后运行 `grhsim-guide-model` 发布空采样结果。

| 步 | 所在 pass | 动作及规则 | 挑选方式 | 停止条件 | 变体／可选项 |
| --- | --- | --- | --- | --- | --- |
| `annotateDecodeFamilies` 解码候选 | `grhsim-partition-decode` | 准备 P-120 | 按输入 ID、常量位模式及比较 ID 排序，每种位模式保留首行，至少八行成族 | 扫完候选并更新计数及旧标签 | 固定运行，先于化简校验、`grhsim-guide-model` 和定锥 |
| `classifyCones` 定锥 | `grhsim-partition-cones` | 准备 P-01～P-04 | 枚举根，分别逆 SSA 走三个锥，逆拓扑补 Compute，按拓扑记归属与相位，按值枚举记可见性 | 根与回溯项耗尽后补扫一次，外层图成环报错 | `activityDrivenOutputs` 改变输出及延迟任务实参的根，直接 pass 默认关，F54 Python 缺省开 |
| `coarsenGraph` 粗化 | `grhsim-partition-coarsen` | 准备 P-05 | 从外部效果根发起 SSA 深度优先遍历，随后访问其余操作，仅保留 Compute 单运算单位 | 扫完外层操作，遇访问中的生产者报错 | 固定启用 |
| `InitialCombinational` | `grhsim-partition-partition` | 准备及单置 P-30、P-33、P-132，`decodeFamilyMerge` P-34，`sameSourceMerge` P-31、P-32 | 按效果区间、指纹、原单位位置排序。解码族归入专用节点，其余尝试同源合并。不能并入时当即新建节点 | 扫完组合单元，空单位表预先返回 | `unboundedSameSource` 默认关，开启时允许同源合并突破容量 |
| `InitialEffects` | `grhsim-partition-partition` | `writeGroup` P-01、P-35，`callSingleton` P-01、P-36 | 按原 Compute 单位序交错应用全部适用动作，写口按状态声明和规范门共组，首次遇键时建节点，调用单置 | 扫完单位 | 固定启用 |
| `PrivateProducers` | `grhsim-partition-partition` | `privateProducerMerge` P-37 | 逆组合单位序，按当前 owner 寻找唯一读者，应用全部合法候选 | 扫完候选 | 固定启用 |
| `RebuildCombinational` | `grhsim-partition-partition` | P-97 | 按原单位序重填成员，组合依赖拓扑排序在多个节点就绪时优先小节点号 | 排完存活组合节点，遇环报错 | legacy 且固定代价为 0 时沿用原指纹，其余重算 |
| `AdjacentCost` | `grhsim-partition-partition` | `adjacentCostMerge` P-38～P-40、P-44 | 按组合拓扑序试相邻候选，接受全部通过判据的候选，合并后保留前项 | 扫完相邻项 | legacy（默认）、adjacent、graph 启用，equal 跳过（P-43）。adjacent、graph 可用画像，缺省用静态估计 |
| `GraphCost` | `grhsim-partition-partition` | `graphCostMerge` P-39、P-40、P-42、P-44 | 枚举数据邻居和共享值的连续读者，排序去重，以当前代表及秩确定两侧，应用全部通过判据及成环检查的候选 | 扫完候选表，每对至多检查 256 条邻接记录 | 仅 graph 启用，equal 跳过两项代价合并（P-43） |
| `CompactPartition` | `grhsim-partition-partition` | 固定收尾 | 按组合拓扑序压实非空组合节点，并按原编号附加效果节点 | 扫完节点 | 固定启用 |
| `DuplicateProducers` | `grhsim-partition-duplicate` | `duplicateProducer` P-70、P-71，统计边界 P-41 | 初评按收益除以 `max(1,代价)` 降序、生产者编号升序排列，逐个排除已参与节点，重新算收益、代价和预算，应用全部通过判据的候选 | 单趟扫完有正分候选，每个节点最多参与一次接受变更 | `epsilon` 默认 0，跳过复制。启用决定表时可只做相同的前后统计。预算非零则做复制前后边界统计并清空临时边界 |
| `PrepareStateAccess` | `grhsim-partition-order` | 准备 P-01、P-72 | 按图序登记状态、端口及 owner，按 `writerOrder` 排序并标出交错门 | 扫完状态与运算 | 固定启用 |
| `PeelInterleavedWriters` | `grhsim-partition-order` | P-72、P-74 | 按状态序及写口序收集交错门对应的所有写口，整批剥离并准备发布 | 一次批量剥离 | 固定启用 |
| `BuildDependencies` | `grhsim-partition-order` | P-75 | 建立跨 owner 数据边、状态读写约束和外部效果边 | 建完依赖图 | 固定启用 |
| `PeelCyclicWriters` | `grhsim-partition-order` | P-73～P-75 | 从强连通分量中取可剥离状态，标量先、位宽小先、状态编号小先，每次剥离一个并增量更新 | 无环时停，剩余纯数据或效果环时报错 | 固定启用 |
| `ComputeTopologicalOrder` | `grhsim-partition-order` | 合法化与定序 P-76 | 就绪写优先，其次其他就绪节点，同类按编号升序，取出已建的状态读写者表 | 就绪队列耗尽 | 固定启用 |
| `GroupAnnotatedWrites` | `grhsim-partition-order` | P-77、P-94、P-96 | 沿初始 Compute 顺序归并同标注同门写组，遇出边及终止任务期限、门或容量不合、已扫尽组内成员时发出待发节点。有合并时随即重建就地状态的写者列表 | 一次扫描及待发组清空 | `unboundedWrites` 默认关，开启时解除写口数上限 |
| `LegalizeAndOrder` | `grhsim-partition-order` | 合法化与定序 P-78、P-96、P-41 | 更新副本 owner，按原编号压实非空节点，重映射 Compute 顺序、读写者及副本目标，节点内按原拓扑位置和写序定序，构造边界 | 排序和映射完成，不完整的 Compute 顺序报错 | 固定启用 |
| `AnalyzeOrderedGraph` | `grhsim-partition-order` | P-79 的准备 | 按成员收集权重、纯度、写组标注、使用者、状态读写位置及可见性 | 扫完节点 | 固定启用 |
| `SinkPrivateComputations` | `grhsim-partition-order` | `sinkPrivateCalculation` P-79、P-94，边界 P-41 | 逆 Compute 顺序、逆成员序，按当前 owner 和容量逐个下沉符合使用者及读先于写条件的运算，随后落实成员并刷新边界 | 一次逆序扫描 | `unboundedWrites` 默认关，开启时解除目标权重上限 |
| `DelayCompatibleWrites` | `grhsim-partition-order` | P-80、P-94 | 按正序暂存同门兼容无标注写和纯组合间隙，推迟写节点为下一步收缩备序 | 一次正序扫描，每组累计至多跨 8 个组合节点 | `unboundedWrites` 默认关，开启时解除组权重上限 |
| `ContractAdjacentWrites` | `grhsim-partition-order` | `mergeAdjacentWrites` P-95、P-94 | 按重排后顺序收缩相邻的兼容无标注同门写节点 | 一次扫描 | `unboundedWrites` 默认关，开启时解除合并权重上限 |
| `RefreshOrderedGraph` | `grhsim-partition-order` | 合法化与定序 P-78、P-96、P-41 | 按最终顺序压实编号，更新副本目标，稳定前置非写成员，重建读者、重映射写者及边界 | 映射、边界和统计完成 | 固定启用 |
| `verifySchedule` 校验 | `grhsim-partition-verify` | 校验 P-100～P-110 | 独立核对归属、门、顺序、NBA、激活、锥、副本、边界及解码族 | 检查完毕，失败则驱动停 | 校验通过可写检查点 |
| `collectStats` 统计 | `grhsim-partition-stats` | [分图结构统计](partition-rules.md#分图结构统计) | 汇总节点、边、状态和可用的复制、解码统计 | 汇总完成，有输出路径时写 JSON | `cross-node-values` 默认关，开启时增加跨节点已发布值统计 |
| `SimplifyAndPlanReadsWrites` 局部化简与读写规划 | `grhsim-partition-local` | `reuseStateRead` P-61、`planElementRead` P-62、`planRowReads` P-63、`planAggregateWrite` P-64、`planCaches` P-65，交错调用 S-61～S-70 | 各 Compute 节点先建立守卫与状态版本，按原成员顺序交错应用，再依次行投影、删死代码、规划缓存 | 完成节点内各趟扫描 | 九个局部布尔选项默认开，见[分图开关清单](partition-rules.md#开关清单) |
| `PlanStorageAndScopes` 形态规划 | `grhsim-partition-shape` | P-12～P-13、P-20～P-21 的活动布局及续轮计划，P-23、P-45～P-52、P-81～P-93，交错调用 S-31～S-34 和固定发射映射 | 按已定调度规划活动行和存储，随后分 Event、Output、Compute、NBA 按各自原顺序遍历。Compute 内规划活动聚合、守卫、写批及可选段界 | 各阶段扫描及形态记录归并完成 | `segment-large-supernodes` 默认关，`max-function-ops` 默认 64 |
| `PlanSkeleton` 骨架结构规划 | `grhsim-partition-skeleton` | P-11、P-13 的状态表项布局、P-14～P-19、P-21 的字分派，交错调用固定骨架映射 | 按公共入口、活动表、输入、Event、Compute、NBA、Output、输出效果和固定点的原顺序。Compute 活动字并行规划，按字号归并 | 骨架函数、活动表及来源记录归并完成 | 默认 `switch`、每函数 64 项、每翻译单元 32 个函数，见[分图开关清单](partition-rules.md#开关清单) |
| `PlanTranslationUnits` 翻译单元规划 | `grhsim-partition-skeleton` | P-06、P-07 | 按骨架原序连续装箱。函数按函数数和估算字节数，活动表按表数和总表项数 | 扫完函数及活动表，组边界已记入 `Skeleton` | 默认每组至多 32 个函数或 32 张表，函数估算预算 512 KiB，表项预算见 P-07 |

本版动作沿用各自有序单趟扫描（`CandidateSelection::All`、`AgendaStop::AfterScan`），初始组合和效果步骤分别交错执行各自动作。成环剥离是定序中的合法化循环（`CandidateSelection::Best`、`AgendaStop::NoApplicableCandidate`），应用原状态优先键。分图模式、画像、容量和复制相关选项为各动作的变体或参数，检查点、会话存储、来源及统计开关仍按各 pass 的原入口生效。日程对应规则和参数的细节见[分图表](partition-rules.md)及其[开关清单](partition-rules.md#开关清单)。

## 开关汇总

同一控制的 pass、命令行和 Make 入口合在一行。`接收 pass` 列登记直接解析该参数的 pass。同阶段全部 pass 接收时以 `*` 表示。默认值按实际入口标示。独立入口指 F54 的阶段驱动脚本，香山入口指 `scripts/wolvrix_xs_grhsim.py`。命令行和可覆盖的 Make 变量只有经过对应脚本或目标转发才生效。九个局部规划开关由 `grhsim-partition-local` 提供。P-132、P-52、E-10 和 E-26 均无独立开关。P-132 覆盖四种分图模式，P-52 消费 P-45 选定的表示，E-26 消费既定分派和续轮形态。

| 名称与入口 | 默认值 | 作用及规则 | 接收 pass |
| --- | --- | --- | --- |
| `-top`，`--top`，香山 `top` 位置参数，`F54_TOP` | pass 按各自规则选图，guide model 要求能确定唯一顶层图。独立入口通常自动推导，阶段一 `checkpoint-test` 必填，香山显式传入 | 选择工作图，影响全流程。各阶段的自动选图细节见各表 | `grhsim-simplify-*`、`grhsim-guide-*`、`grhsim-partition-*`、`grhsim-emit-*` |
| `-threads`，`--threads`，`--flatten-threads`，`F54_THREADS`，`XS_FIRRTL_FLATTEN_THREADS`，`LOGPERF_THREADS` | pass 1，独立入口／F54 Make 4，香山省略或 0 用 4，LogPerf 包装默认 16 | 图准备、并行规划、校验及发射工作数。E-01、E-90～E-92 等并行路径 | `grhsim-simplify-*`、`grhsim-guide-static-activity`、`grhsim-partition-*`、`grhsim-emit-*` |
| `-require-dead-operation` | pass 关，F54 驱动显式开 | 死代码删除仅在批次包含死运算时执行，S-21、S-22 | `grhsim-simplify-eliminate` |
| `-coalesce` | 1 | 同状态同门的标量写归并，S-54、P-130 | `grhsim-simplify-state` |
| `-self-hold` | 1 | 从自保持数据选择中提取使能，S-52、S-53 | `grhsim-simplify-state` |
| `-identity` | 1 | 删除恒等写，S-51 | `grhsim-simplify-state` |
| `-invariant` | 1 | 替换保持初值的状态读，S-56 | `grhsim-simplify-state` |
| `-unread` | 1 | 删除无人读状态，S-55 | `grhsim-simplify-state` |
| `-duplicate` | 1 | 合并转移等价标量状态，S-57 | `grhsim-simplify-state` |
| `-groups` | 1 | 生成候选写组注记，P-131、P-77 | `grhsim-simplify-state` |
| `-in-memory`，`run_partition(in_memory=…)` | pass 关，独立阶段二和完整驱动开，`medium.py` 的阶段二重放显式关 | 选择阶段二调度的会话或图元数据保存方式，覆盖阶段二 | `grhsim-partition-cones`、`grhsim-partition-coarsen`、`grhsim-partition-partition`、`grhsim-partition-duplicate`、`grhsim-partition-order`、`grhsim-partition-verify`、`grhsim-partition-stats` |
| `-activity-driven-outputs`，`--activity-driven-outputs`，`--event-staged-activity-driven-outputs`，`F54_ACTIVITY_DRIVEN_OUTPUTS` | 直接 cones 为 0，F54 Python 驱动省略时用 1，Make 变量空 | 改变输出和延迟显示实参的根及绑定、变化追踪和发布。P-02～P-04、P-41、P-107、P-81～P-83、P-93、E-02、E-11～E-12、E-71～E-73、E-94 | `grhsim-partition-cones` |
| `-capacity`，`--capacity`，`--max-supernode-nodes`，`F54_CAPACITY`，`XS_GRHSIM_MAX_SUPERNODE_NODES` | pass／独立入口／F54 Make／香山直接入口均为 64。根 Make 的 staged 路径优先传 F54 值，显式置空则用 `XS_GRHSIM_MAX_SUPERNODE_NODES`（默认 35） | 合并、复制、写分组容量。pass 接受 1 至 `INT64_MAX`，香山显式传值接受 1 至 2147483647。P-31～P-33、P-37～P-44、P-70～P-71、P-77、P-79～P-80、P-94～P-95 | `grhsim-partition-partition` |
| `-partition-mode`，`--partition-mode`，`--event-staged-partition-mode`，`F54_PARTITION_MODE` | pass `legacy`，Python 入口省略时不传，Make 空 | 选择 `legacy/equal/adjacent/graph` 合并路线，P-38～P-40、P-42～P-44、P-97。P-132 在四种模式均适用 | `grhsim-partition-partition` |
| `-partition-profile`，`--partition-profile`，`--event-staged-partition-profile`，`F54_PARTITION_PROFILE` | pass 和 Make 空，Python 入口省略时不传 | 节点执行频率画像，仅 `adjacent`／`graph` 可用，P-39、P-40、P-42 | `grhsim-partition-partition` |
| `-unbounded-same-source`，`--unbounded-same-source`，`--event-staged-unbounded-same-source`，`F54_UNBOUNDED_SAME_SOURCE` | pass 和脚本关，Make 默认 0，值为 1 时转发 | 放宽同源合并容量，P-31、P-32 | `grhsim-partition-partition` |
| `-unbounded-writes`，`--unbounded-writes`，`--event-staged-unbounded-writes`，`F54_UNBOUNDED_WRITES` | pass 和脚本关，Make 默认 0，值为 1 时转发 | 放宽写组、写节点合并及私有计算下沉的容量限制，P-77、P-79～P-80、P-94～P-95 | `grhsim-partition-partition` |
| `-boundary-cost`，`--boundary-cost`，`--event-staged-boundary-cost`，`F54_BOUNDARY_COST` | partition 的 legacy 4、其余 8，duplicate 单独为 4，外围缺省不传 | 跨边界发布代价。外围入口只传 partition，duplicate 的值可直接设置。P-38～P-40、P-42、P-70～P-71 | `grhsim-partition-partition`、`grhsim-partition-duplicate` |
| `-fixed-cost`，`--fixed-cost`，`--event-staged-fixed-cost`，`F54_FIXED_COST` | partition 的 legacy 0、其余解析默认 40，duplicate 单独为 4。脚本及 F54 香山／ROB Make 默认 0，值为 0 时省略 | 节点进入代价。外围入口传 partition，equal 跳过代价合并。P-38～P-40、P-42、P-44、P-70～P-71 | `grhsim-partition-partition`、`grhsim-partition-duplicate` |
| `-wake-cost` | partition、duplicate 均为 1 | 估算陪跑、新唤醒。partition 要求正数，duplicate 可为 0。P-38～P-40、P-42、P-70～P-71 | `grhsim-partition-partition`、`grhsim-partition-duplicate` |
| `-epsilon`，`--duplicate-epsilon`，`--event-staged-duplicate-epsilon`，`F54_DUPLICATE_EPSILON` | pass 0，外围通常省略，LogPerf 显式 0 | 复制预算占图内按活动率加权的运算总量的比例，P-70、P-71 | `grhsim-partition-duplicate` |
| `-max-members` | 4 | 候选复制生产者的成员上限，P-70、P-71 | `grhsim-partition-duplicate` |
| `-decisions-output`，`--duplicate-decisions` | pass 路径空，驱动开关关 | 输出复制决定及统计，P-70、P-71 | `grhsim-partition-duplicate` |
| `-widths` | 1 | 结果掩码省略，S-63 | `grhsim-partition-local` |
| `-cse` | 1 | 同型复制消除、纯表达式共享，S-61、S-62 | `grhsim-partition-local` |
| `-dead` | 1 | 删除无可见用处的局部计算，S-70 | `grhsim-partition-local` |
| `-selects` | 1 | 化简选择及缓存重复谓词，S-66～S-67、P-65、E-80 | `grhsim-partition-local` |
| `-loads` | 1 | 边界装载缓存与同状态版本读复用，P-61、P-65、E-80 | `grhsim-partition-local` |
| `-known-bits` | 1 | 紧化位宽、已知常量、恒等式和选择，S-63～S-65、S-67、E-39 | `grhsim-partition-local` |
| `-wide-slices` | 1 | 宽值局部位段投影，S-68 | `grhsim-partition-local` |
| `-aggregates` | 1 | 常下标选臂、快照读取、单叶直接读写，S-69、P-62～P-64，后续使用见 P-90、E-40、E-75 | `grhsim-partition-local` |
| `-effect-nodes` | 1 | 将局部计划扩展到写及调用节点，S-61～S-70、P-61～P-65 | `grhsim-partition-local` |
| `-max-function-ops`，`--max-function-ops`，`--event-staged-max-function-ops`，`F54_MAX_FUNCTION_OPS` | 64，香山入口接受 1～2147483647 | `grhsim-partition-shape`、`grhsim-partition-skeleton` 接收，控制批次、作用域、活动表分片及分组预算和节点分段。P-07、P-11、P-14、P-17～P-18、P-23、P-89、P-92、E-12～E-15 | `grhsim-partition-shape`、`grhsim-partition-skeleton` |
| `-max-tu-functions`，`--max-tu-functions`，`--event-staged-max-tu-functions`，`F54_MAX_TU_FUNCTIONS`，`LOGPERF_TU_FUNCTIONS` | 32，LogPerf 包装 256，香山入口接受 1～2147483647 | `grhsim-partition-skeleton` 接收，用于活动表分片、翻译单元内的函数数和表数上限、表项预算。P-06、P-07、P-14 | `grhsim-partition-skeleton` |
| `-max-eval-rounds`，`--max-eval-rounds`，`--max-round`，`F54_MAX_EVAL_ROUNDS` | pass／独立入口默认 256，香山脚本默认 100000，F54 香山、ROB、LogPerf 包装默认传 256 | `grhsim-partition-skeleton` 传给固定求值入口，E-11 | `grhsim-partition-skeleton` |
| `-max-fixed-point-rounds` | 256 | `grhsim-partition-skeleton` 传给固定点入口，E-15 | `grhsim-partition-skeleton` |
| `-dispatch`，`--dispatch`，`--event-staged-dispatch`，`F54_DISPATCH` | `grhsim-partition-skeleton` 默认 `switch`，外围省略，Make 空 | 切换 `switch`／`straight`，影响扫描、内联、活动字和 TU 估算，P-06、P-15～P-19、P-21、E-23。E-26 按选定入口汇总续轮请求 | `grhsim-partition-skeleton` |
| `-round-continuation`，`--round-continuation`，`--event-staged-round-continuation`，`F54_ROUND_CONTINUATION` | `grhsim-partition-shape` 默认 `legacy`，外围省略，Make 空 | 切换 `legacy`／`precise`，P-12～P-13、P-20～P-21、P-84～P-85、E-01、E-11、E-17～E-19、E-22、E-25～E-26、E-73、E-77、E-92 | `grhsim-partition-shape` |
| `-dynamic-counts`，`--dynamic-counts`，`--event-staged-dynamic-counts`，`F54_DYNAMIC_COUNTS` | 0 | `grhsim-partition-shape`、`grhsim-partition-skeleton` 和 `grhsim-emit-emit` 须一致。插桩并保留性能计数，关闭活动字寄存器和 switch 的预算内联，P-15～P-17、P-19、P-21、E-02、E-05～E-06、E-21～E-22、E-73～E-75、E-77、E-90 | `grhsim-partition-shape`、`grhsim-partition-skeleton`、`grhsim-emit-emit` |
| `-inline-limits`，`--inline-limits`，`--event-staged-inline-limits`，`F54_INLINE_LIMITS` | `grhsim-partition-skeleton` 默认 0，外围省略，Make 空 | 动态计数关闭时为 switch 启用带字节预算的内联选型，P-17 | `grhsim-partition-skeleton` |
| `-activity-word-registers`，`--activity-word-registers`，`--event-staged-activity-word-registers`，`F54_ACTIVITY_WORD_REGISTERS` | 形态规划和骨架均默认 0，Make 空 | 允许在适用位置用局部活动字，P-15～P-16、P-19～P-21、P-84、E-19 | `grhsim-partition-shape`、`grhsim-partition-skeleton` |
| `-elide-perf-counters`，`--elide-perf-counters`，`--event-staged-elide-perf-counters`，`F54_ELIDE_PERF_COUNTERS` | 形态规划和骨架均默认 0，Make 空 | 省性能计数，动态计数强制保留，E-21、E-74～E-75 | `grhsim-partition-shape`、`grhsim-partition-skeleton` |
| `-segment-large-supernodes`，`--segment-large-supernodes`，`--event-staged-segment-large-supernodes`，`F54_SEGMENT_LARGE_SUPERNODES` | `grhsim-partition-shape` 默认 0，外围省略，Make 空 | 大节点分段及跨段帧，P-17、P-81、P-87、P-89、P-92、E-13 | `grhsim-partition-shape` |
| `F54_PROVENANCE`，`LOGPERF_PROVENANCE` | 进程未设时关，值 `1` 开，LogPerf 包装默认传 1 | 来源保留、覆盖检查、虚拟行和旁表，S-02、S-06～S-09、S-11、S-13、S-61～S-62、S-71～S-73、P-22、P-70～P-71、E-01、E-07～E-08、E-23、E-72、E-80、E-95 | — |
| `-cross-node-values`，`WOLVRIX_F54_CROSS_NODE_VALUES` | pass 关，完整驱动仅环境值 `1` 打开，LogPerf staged 包装显式开启 | 分图统计 JSON 附加跨节点已发布值统计 | `grhsim-partition-stats` |
| `-model-output` | 各统计 pass 路径空，F54 驱动显式指定阶段内报告路径 | 结构统计 JSON，F54 驱动沿用各段的 `model.json` 路径 | `grhsim-simplify-stats`、`grhsim-partition-stats`、`grhsim-emit-stats` |
| `-checkpoint`，`--no-checkpoints`，`--store-grh-checkpoints`／`--no-store-grh-checkpoints`，`F54_STAGE3_CHECKPOINTS`，`XS_GRHSIM_STORE_GRH_CHECKPOINTS` | pass 路径空，完整驱动默认写，两项 Make 变量默认 1，F54 香山、ROB 和 LogPerf 专用生成包装显式关 | 校验通过后写阶段检查点，E-90 及阶段一、二 verify | `grhsim-simplify-verify`、`grhsim-partition-verify`、`grhsim-emit-verify` |
| `--checkpoint-dir`，`F54_XS_GENERATION` | 香山缺省为最终 GRH 同级 `event-staged/`，F54 香山包装传 `$(F54_XS_WORK)/generation` | 驱动的阶段检查点、结构统计和计时目录。E-90 | — |
| `--[no-]roundtrip-verify`，`XS_GRHSIM_ROUNDTRIP_VERIFY` | event-staged 关。根 Make 变量 1 时由脚本取其默认 | 回放阶段三检查点并比较规范 JSON，E-90 | — |
| `--from-stage2`，`F54_STAGE3_FROM_STAGE2` | 关 | 独立入口直接加载阶段二检查点，E-90 及阶段一、二执行入口 | — |
| `--resume-from-flat-grh`，`XS_GRHSIM_RESUME_FROM_FLAT_GRH_JSON` | 关 | 香山从已有扁平 GRH 进入阶段一，影响全流程输入 | — |
| `--simulation-model`，独立阶段三 `--model`，`XS_FIRRTL_SIMULATION_MODEL` | 独立入口 `event-staged`，香山脚本须显式选择，香山根 Make `event` | 选择当前流水线并决定二态投影入口，S-01、E-90 及全流程 | — |
| `--input`，`--sources-manifest`，香山输入位置参数，`F54_INPUT`，`XS_FIRRTL_MANIFEST`，`F54_XS_SOURCES` | 独立 run 输入必填，清单选项空，独立 Make `F54_INPUT` 空。根 Make 传 `$(XS_FIRRTL_BUILD)/sources.json`，F54 香山包装默认读 `ptmp/firrtl-ingest/F49/inputs/event-sources.json` | 选源文件、混合清单或检查点，E-90 及全流程输入 | — |
| `--dut-dir`，`F54_HDLBITS_DUTS`，`--inputs`，`--duts` | `F54_HDLBITS_DUTS` 默认 `testcase/hdlbits/dut`。相应子命令要求传入输入，阶段二 `suite` 在 `--dut-dir` 和 `--inputs` 中二选一 | 批量入口的输入选择 | — |
| `--fixed-points` | 空 | 阶段一 `determinism` 附加固定点数检查，S-20 的结果 | — |
| `--output`，`F54_OUTPUT`，`F54_STAGE2_OUTPUT`，`F54_STAGE3_OUTPUT` | 独立 run 必填，Make 默认 `$(F54_WORK)/stage1`、`$(F54_R02_WORK)/stage2`、`$(F54_R03_WORK)/design` | 独立驱动输出根，含检查点、报告与模型目录 | — |
| `F54_WORK`、`F54_R02_WORK`、`F54_R03_WORK`、`F54_XS_WORK` | 分别为仓库下 `ptmp/firrtl-ingest/F54/rounds/` 的 `R01`、`R02`、`R03`、`R06` | 各生成入口的工作目录、默认输出及暂存路径。E-01、E-90 | — |
| `F54_FLAT_PROBE` | `ptmp/firrtl-ingest/F50/complete/xiangshan_flat_grh.json` | 香山规模探针的输入 | — |
| `F54_MEDIUM_INPUT`、`F54_MEDIUM_CASE`、`F54_MEDIUM_ROUTE` | 缺省输入是 `F54_MEDIUM_CASE=XsReal044SramSramtemplateLarge` 的生成 SV，路线为 `event-staged` | SRAM 组件的输入和生成路线 | — |
| `--cases`、`--capacities`，`F54_TRACE_CASES`、`F54_TRACE_CAPACITIES` | CLI 必填，Make 为 `event pending`、`1 35` | 选择 trace 用例和每次生成容量，P-31 等 | — |
| `run --kind` | 省略。可用 `hdlbits`、`trace`、`fixture` | HDLBits 路线额外生成模型宿主别名，E-01、E-02 | — |
| `F54_XS_GENERATION_TIMEOUT`、`F54_XS_GENERATION_TIMEOUT_FLAGS` | `15m`、`--kill-after=5s` | F54 香山生成的超时与终止宽限 | — |
| `--generate-only`、`F54_STAGE3_COMPILE` | CLI 默认关，Make 默认为 1。Make 取 0 时打开该选项 | 控制发射后是否编译，E-09 | — |
| `F54_STAGE3_SKIP_BUILD`、`--compile-jobs`／`F54_STAGE3_COMPILE_JOBS`、`--case-jobs`／`F54_STAGE3_CASE_JOBS` | 分别为 0、1、CLI 的 1 或 HDLBits Make 目标的 8 | 生成器构建准备、产物编译并行和 HDLBits 批量生成并行 | — |
| `-output`，香山 `--emit-cpp-dir` | emit 必填，香山默认检查点根下 `model/`，根 Make 的 `xs_firrtl_grhsim` 传 `$(XS_FIRRTL_BUILD)/model` | 选择发射与发布目录，E-01、E-06～E-09 | `grhsim-emit-emit` |
| `--[no-]overwrite-emit-cpp`，`XS_GRHSIM_OVERWRITE_CPP` | 开 | 允许替换已有发射目录，E-01 | — |
| `WOLVRIX_F54_COUNTS_PATH` | 空 | 生成模型计数快照的路径前缀，E-05 | — |
| `WOLVRIX_F54_COUNTS_EVAL_OFFSET` | 0 | 计数对齐起点，E-05、E-22 | — |
| `WOLVRIX_F54_COUNTS_EVALS_PER_CYCLE` | 1，至少按 1 处理 | 每周期的求值次数，E-05、E-22 | — |
| `F54_MODEL_PCH` | 生成 Makefile 未赋值，香山 F54 构建包装为 1 | 值恰为 1 时，函数 TU 和 API 对象复用内部头的 PCH，E-09 | — |
| `F54_XS_PCH_OVERLAY` | 空 | 香山构建包装启用 PCH 后，非空路径用于附加 PCH 规则，空路径使 `build_f54_xs_emu` 检查生成的 Makefile 是否包含 `F54_MODEL_PCH`。E-09 | — |
| `CXX`，`--cxx`，`F54_STAGE3_CXX` | 生成 Makefile 在变量未定义或为 Make 内建默认时设 `clang++`，独立驱动和阶段三 Make 包装默认传 `clang++` | 构建生成的模型，E-09、E-31 | — |
| `CXXFLAGS`，`--cxxflags`，`F54_STAGE3_CXXFLAGS` | 生成 Makefile 缺省 `-std=c++20 -O1 -Wno-psabi`，独立驱动和阶段三 Make 包装默认传 `-std=c++20 -O2 -Wno-psabi` | 编译模型和 PCH 的编译选项，E-09 | — |
| `CPPFLAGS` | 空 | 编译与 PCH 的预处理选项，E-09 | — |
| `AR` | `ar` | 模型归档工具，E-09 | — |
| `VPI_VECVAL` | 缺省由运行时头提供 | 复用宿主 DPI 类型，E-50 | — |
| `__BITINT_MAXWIDTH__` | 由编译器定义 | 检查原生宽值能力，E-02、E-31 | — |

F54 的独立生成、专用香山、ROB 和 LogPerf 目标有各自的转发列表。根 Make 的 `xs_firrtl_grhsim` 在 staged 路径直接转发容量、函数及 TU 上限、分派、分图模式、画像、发布代价、两项无上限开关和大节点分段。各入口的传参位置见[化简开关](simplify-rules.md#开关清单)、[分图开关](partition-rules.md#开关清单)和[发射开关](emit-rules.md#开关清单)。

## 待迁移规则

按规则的现有实现段统计。

| 来源段 | 去向段 | 不重复条数 |
| --- | --- | ---: |
| 化简 | 分图 | 8 |
| 合计 | | 8 |

| 来源 → 去向 | 类别 | 规则 | 迁移风险 |
| --- | --- | --- | --- |
| 化简 → 分图 | 反馈内位片 | P-121～P-126 | 现有切点分析和片段物化共同展开位依赖，供 S-18 区分伪环与真环、S-20 收缩残余真环。迁移前需明确分析和物化各自的归属，以及化简如何保留所需的位依赖 |
| 化简 → 分图 | 写口合并 | P-130 | S-54 消费同一归并段的累计使能和数据，S-55～S-57 接着处理改写后的声明与写口 |
| 化简 → 分图 | 写组候选 | P-131 | 注记改动参与化简循环的收敛判断，组数及成员数进入每轮统计 |

P-22 沿用原编号，归固定发射。它依据已定成员汇总来源，与 E-07、E-08、E-23 一起记录调试信息。

## 共用编号

需要在多张表登记同一个规则时，在此列出编号、涉及的表和共用原因。现有 P-92 只在分图表登记，发射表以 E-13 登记消费段界的固定映射。

| 编号 | 规则表文件 | 共用原因 |
| --- | --- | --- |

## 已并入的编号

| 旧编号 | 新编号 | 状态 |
| --- | --- | --- |
| P-127 | [S-71](simplify-rules.md#s-71-将窄切片下推到多路选择的分支) | 已并入 S-71，旧编号停用 |
| P-128 | [S-72](simplify-rules.md#s-72-将拼接或数组比较拆成逐字段比较) | 已并入 S-72，旧编号停用 |
| P-129 | [S-73](simplify-rules.md#s-73-将数组读取结果的多路选择移到下标) | 已并入 S-73，旧编号停用 |

## 维护规则

- 新增、修改或撤下规则时，在任务书中列明编号，核对并随代码更新规则表。表与代码一致才完成该轮。
- 新规则先登记为「计划中」，再实现。每条规则都附例子，写出相关操作数与结果。
- 发射按已定结构生成代码。发射过程中仍选运行结构或发射形态的条目，登记待迁移并写明归属。
- `make check_grhsim_rules` 核对编号、归属、代码位置、pass、分图日程和开关。条目的 **代码位置** 列出规则实现，**相关代码** 列出调用方、依赖和外围入口。每组用 `文件` · `符号一`、`符号二`，不同文件用全角分号分隔。库和头文件路径相对于 `wolvrix/`，脚本路径相对于仓库根。

依据 [F55 §4.3](../../../pdocs/firrtl-ingest/F55-event-model-and-pass-tuning.md#43-维护规则)。
