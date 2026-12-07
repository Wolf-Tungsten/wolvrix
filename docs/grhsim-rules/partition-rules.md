# GRHSIM-event 分图规则

| 编号 | 名称 | 现在所在的 pass | 归属判定 | 状态 | 对应动作／日程步 |
| --- | --- | --- | --- | --- | --- |
| P-01 | 抽取事件根及事件门 | `grhsim-partition-cones` / `grhsim-partition-partition` / `grhsim-partition-order` | 分图 | 已实现 | `classifyCones`、`writeGroup`、`callSingleton`、`PrepareStateAccess` |
| P-02 | 输出与延迟任务实参的执行域 | `grhsim-partition-cones` | 分图 | 已实现 | `classifyCones`（输出执行域变体） |
| P-03 | 求闭包并分配锥归属 | `grhsim-partition-cones` | 分图 | 已实现 | `classifyCones` |
| P-04 | 标记跨相位和输出可见值 | `grhsim-partition-cones` | 分图 | 已实现 | `classifyCones` |
| P-05 | 按副作用拓扑建立 Compute 单运算单位 | `grhsim-partition-coarsen` | 分图 | 已实现 | `coarsenGraph` |
| P-30 | 唤醒源指纹与效果区间 | `grhsim-partition-partition` | 分图 | 已实现 | `InitialCombinational` 的准备 |
| P-31 | 同源组合超节点合并 | `grhsim-partition-partition` | 分图 | 已实现 | `sameSourceMerge` |
| P-32 | 同源合并不限容量 | `grhsim-partition-partition` | 分图 | 已实现 | `sameSourceMerge` 的无上限变体 |
| P-33 | 固定点主体加权与超限隔离 | `grhsim-partition-partition` | 分图 | 已实现 | `InitialCombinational` 的准备及单置 |
| P-34 | 等值比较族成为原子超节点 | `grhsim-partition-partition` | 分图 | 已实现 | `decodeFamilyMerge` |
| P-35 | 同状态同事件门写口成组 | `grhsim-partition-partition` | 分图 | 已实现 | `writeGroup` |
| P-36 | 调用独立成超节点 | `grhsim-partition-partition` | 分图 | 已实现 | `callSingleton` |
| P-37 | 私有生产者并入唯一组合读者 | `grhsim-partition-partition` | 分图 | 已实现 | `privateProducerMerge` |
| P-38 | legacy 按代价合并相邻节点 | `grhsim-partition-partition` | 分图 | 已实现 | `adjacentCostMerge` 的 legacy 变体 |
| P-39 | adjacent 按静态频次合并相邻节点 | `grhsim-partition-partition` | 分图 | 已实现 | `adjacentCostMerge`、`graphCostMerge` |
| P-40 | 用负载画像决定合并 | `grhsim-partition-partition` | 分图 | 已实现 | `adjacentCostMerge`、`graphCostMerge` 的画像变体 |
| P-41 | 物化跨超节点及跨阶段边界 | `grhsim-partition-order` / `grhsim-partition-duplicate` | 分图 | 已实现 | `DuplicateProducers` 的统计、`LegalizeAndOrder`、`SinkPrivateComputations`、`RefreshOrderedGraph` |
| P-42 | graph 合并数据邻居和共同读者 | `grhsim-partition-partition` | 分图 | 已实现 | `graphCostMerge` |
| P-43 | equal 只做初始合并及私有并入 | `grhsim-partition-partition` | 分图 | 已实现 | `AdjacentCost`、`GraphCost` 的 equal 跳过变体 |
| P-44 | 计入一次超节点进入的固定代价 | `grhsim-partition-partition` | 分图 | 已实现 | `adjacentCostMerge`、`graphCostMerge` |
| P-61 | 共享同一状态版本的重复读 | `grhsim-partition-local` | 分图 | 已实现 | `reuseStateRead` |
| P-62 | 从整数组状态快照改为单叶直读 | `grhsim-partition-local` | 分图 | 已实现 | `planElementRead` |
| P-63 | 把未发布的行快照拆成消费处投影 | `grhsim-partition-local` | 分图 | 已实现 | `planRowReads` |
| P-64 | 选择数组写口的单叶直写形态 | `grhsim-partition-local` | 分图 | 已实现 | `planAggregateWrite` |
| P-65 | 按守卫作用域缓存边界装载和选择条件 | `grhsim-partition-local` | 分图 | 已实现 | `planCaches` |
| P-70 | 保留生产者，向部分消费者复制 | `grhsim-partition-duplicate` | 分图 | 已实现 | `duplicateProducer`（保留生产者） |
| P-71 | 撤去生产者超节点，移入原件和副本 | `grhsim-partition-duplicate` | 分图 | 已实现 | `duplicateProducer`（移入原件） |
| P-72 | 交错事件门的写口整体剥离到 NBA | `grhsim-partition-order` | 分图 | 已实现 | `PrepareStateAccess`、`PeelInterleavedWriters` |
| P-73 | 依赖成环时按状态剥离到 NBA | `grhsim-partition-order` | 分图 | 已实现 | `PeelCyclicWriters` |
| P-74 | 为 NBA 移出或显式发布写口操作数 | `grhsim-partition-order` | 分图 | 已实现 | `PeelInterleavedWriters`、`PeelCyclicWriters` |
| P-75 | 建立数据、状态反依赖和外部效果边 | `grhsim-partition-order` | 分图 | 已实现 | `BuildDependencies`、`PeelCyclicWriters` |
| P-76 | 就绪写优先的 Compute 拓扑顺序 | `grhsim-partition-order` | 分图 | 已实现 | `ComputeTopologicalOrder` |
| P-77 | 同标注写组按依赖和终止任务截断 | `grhsim-partition-order` | 分图 | 已实现 | `GroupAnnotatedWrites` |
| P-78 | 节点内先供数和读状态，再按写序执行 | `grhsim-partition-order` | 分图 | 已实现 | `LegalizeAndOrder`、`RefreshOrderedGraph` |
| P-79 | 将私有组合运算下沉到后续写节点 | `grhsim-partition-order` | 分图 | 已实现 | `sinkPrivateCalculation` |
| P-80 | 跨至多八个组合节点推迟兼容写 | `grhsim-partition-order` | 分图 | 已实现 | `DelayCompatibleWrites` |
| P-92 | 大超节点的函数分段 | `grhsim-emit-shape` / `grhsim-emit-skeleton` | 分图 | 待迁移 → 分图 | `buildShape` 的可选分段步（待迁移） |
| P-94 | 解除写组和写节点容量上限 | `grhsim-partition-partition` / `grhsim-partition-order` | 分图 | 已实现 | `GroupAnnotatedWrites`、`sinkPrivateCalculation`、`DelayCompatibleWrites`、`mergeAdjacentWrites` 的无上限变体 |
| P-95 | 收缩相邻的无标注同门写节点 | `grhsim-partition-order` | 分图 | 已实现 | `mergeAdjacentWrites` |
| P-96 | 压缩空节点并重建读写者调度 | `grhsim-partition-order` | 分图 | 已实现 | `GroupAnnotatedWrites`、`LegalizeAndOrder`、`RefreshOrderedGraph` |
| P-97 | 私有移动后重建组合节点顺序和指纹 | `grhsim-partition-partition` | 分图 | 已实现 | `RebuildCombinational` |
| P-100 | 校验同状态同门的写口共组 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-101 | 校验门控节点的成员和出边 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-102 | 校验同状态的写序与事件门交错 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-103 | 校验数据、状态读和效果先后 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-104 | 校验执行归属、节点类别与事件门 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-105 | 校验 NBA 状态与组合发布 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-106 | 校验状态唤醒集合与方向 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-107 | 校验各阶段锥和可见值 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-108 | 校验副本及目标归属 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-109 | 校验传值边界及唤醒方向 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-110 | 校验解码族及对应节点 | `grhsim-partition-verify` | 分图 | 已实现 | 校验（`verify`） |
| P-132 | 单置带外部效果的组合运算 | `grhsim-partition-partition` | 分图 | 已实现 | `InitialCombinational` 的单置 |

**复核记录**　2026-12-07 复核 P-01～P-05、P-30～P-44、P-70～P-80、P-92、P-94～P-97、P-100～P-110，共 47 条，修订 45 条，补登 P-132。

**F55 R14**　2026-12-07 登记现有 48 条规则的动作或步骤对应关系，并完成日程 v0。F55 R17 在 v0 补登记局部化简与读写规划，复核并迁入 P-61～P-65。

## 动作与日程

动作接口在 `include/transform/grhsim-partition/agenda.hpp`。调用方按步枚举候选，`Action` 提供名称、合法性检查、判据和局部修改。由 `ActionContext` 提供当前分区、其中的分图参数和只读 `guide::Model`。本版沿用唤醒指纹、静态活动率及可选的负载画像。操作数、所有者、权重以及候选图沿用已有结构。

`tryAction` 应用通过检查且判据为正的候选。`runCandidates` 在单个动作内支持按顺序应用全部合格候选（`All`），或每次取最大正判据（`Best`，判据并列保留先遇到的候选）。`AfterScan` 表示一次有序扫描，`NoApplicableCandidate` 表示持续扫描直至无法再应用动作。v0 沿用现有扫描路线。复制在初评排序后采用 `All`、`AfterScan`，每次应用前更新候选并重算判据和预算。

[分图日程 v0 全表](README.md#分图日程-v0)登记从定锥到定序的全部步骤、各 pass 下的动作、候选挑选方式、停止条件与变体，也登记校验、统计、局部化简与读写规划，以及待迁移的 P-92。前置准备和纯拓扑排序、压实、边界重建以日程步登记。上表每条规则对应一个或多个动作或日程步，P-100～P-110 属于独立校验规则。

外层驱动 `scripts/f54/partition.py` 的 `STEPS` 与 `run_partition` 按原 pass 顺序运行，`passes.cpp::StagePass::run` 分派给各 pass 的入口。分图 pass 内由 `partition.cpp::partitionAgenda`、`duplicate.cpp::duplicateAgenda`、`order.cpp::orderAgenda` 与 `order.cpp::orderedGraphAgenda` 各自登记局部步骤，交由 `runAgenda` 逐步执行。`classifyCones` 与 `coarsenGraph` 保留准备算法。各 pass 之间通过会话或检查点传递调度。局部计划步由 `scripts/f54/emit.py` 在形态规划前调用，读取同一会话中的已验证调度或从阶段二检查点恢复。

## 规则条目

正确性条款编号沿用 F54 §5.1，归属按 F55 §4.2 判定。条款对应关系为依据代码作出的推断。以下开关默认值以 pass 入口为准，脚本覆盖值列在开关清单中。

### P-01 抽取事件根及事件门

- **动作／改什么**。以所有 `grhsim.edgeDetect` 和需 `fire` 的写口或调用的 `fire` 生产链为 Event 根。收集根时向上追到 `edgeDetect` 即停止标记门链，随后 Event 锥回溯仍读取检测器的采样输入。`eventGate` 把写口或调用的 `fire` 展开为检测器身份列表，按 `OperationId.index` 排序并去重。
- **依据／判据与条件**。边沿型五种寄存器写口（标量、带掩码、数组、数组带掩码、整数组填充）取第 0 操作数。`systemTask` 和 `dpicCall` 有 `eventDriven=true` 时同样取第 0 操作数。锁存器与无事件调用给出空列表，表示恒真。
- **约束／合法性检查**。事件门展开只接受 `edgeDetect` 和恰有两个操作数的 `bitOr`，缺 `fire`、无定义、非允许生产者或无检测器时拒绝。对接 F54 约束一、三、五的事件门恒等判定，保留 F54 §2.1 的轮首采样。
- **开关与默认**。固定启用。
- **例子**。`f1=edgeDetect(clk)`、`f2=edgeDetect(rst)`、`or1=bitOr(f2,f1)`、`fire=bitOr(or1,f2)`、`w=registerWritePort(fire,en,d)`，`clk/rst` 为一位输入，两个检测器都是 `posedge`，历史初值为 `1'b0`，在轮首采样并无条件更新历史。`en` 为一位使能，`d` 为 `q` 的新值，`w` 的状态目标为 `q`，`writerOrder=0`。分类后 `f1,f2,or1,fire` 进入 Event，`w` 属于 Compute，写超节点事件门为 `[f1,f2]`（假定 `f1` 的操作 ID 在先）。
- **归属与状态**。已实现。分图决定轮首执行域和写超节点的门身份，运算数及调用次数保持，判据取图结构，依据静态结构。
- **代码位置**。抽取见 `lib/transform/grhsim-partition/cones.cpp` 的 `hasFire`、`eventGate`、`classifyCones`、`walk`。规范门用于同目录 `partition.cpp::partitionGraph` 的 `InitialEffects` 步（`writeGroup`、`callSingleton` 动作）、`order.cpp::orderGraph` 的状态端口准备及 `verify.cpp::Facts::Facts`。

### P-02 输出与延迟任务实参的执行域

- **动作／改什么**。令 output 端口值、inout 的 `out` 和 `oe`、延迟系统任务从槽 2 起（从 0 编号）的操作数成为输出根值。将这些值的定义运算加入 Compute 根（开）或 Output 根（关）。任务本身始终是 Compute 根，Compute 仅沿槽 0 的 `fire` 和槽 1 的 `callCond` 回溯。
- **依据／判据与条件**。延迟任务名匹配 `strobe`、`monitor`、`fstrobe`、`fmonitor`，均支持带或省略 `$`。选择依据是 `activityDrivenOutputs` 布尔值。
- **约束／合法性检查**。Output 回溯在声明、写口、调用、External 运算及事件门链停止。仍在 Compute 有用途的生产者也可取得 Compute 主归属，见 P-03。延迟实参由收敛后的路径读取，对应 F54 约束二、四、七及 §2.1、§2.7（推断）。
- **开关与默认**。直接 cones 的 `-activity-driven-outputs=0|1` 默认 0。F54 Python 省略时传 1，显式传 0 时沿用 pass 默认 0。Make 的 `F54_ACTIVITY_DRIVEN_OUTPUTS` 默认空，转发入口见开关清单。
- **例子**。时钟 `clk` 的 `f=edgeDetect(clk)`，`en` 是一位调用条件，`x=bitXor(a,b)` 读同宽输入 `a,b`，事件驱动任务 `systemTask(f,en,x)` 的 `name="$strobe"`，普通输出也接 `x`。关闭时 `x` 的生产者进入 Output，任务留在 Compute。开启时 `x` 的生产者进入 Compute 且 `x` 标为可见，延迟显示仍把 `x` 当作收敛后显示实参。
- **归属与状态**。已实现。分图选择输出计算的执行域。IR 运算数保持，收益取决于活动和分区，开关直接决定执行域。
- **代码位置**。`lib/transform/grhsim-partition/cones.cpp` 的 `isDelayedDisplay`、`walk`、`classifyCones`，同目录 `passes.cpp` 的 `makePartitionPass`、`StagePass::run`，`scripts/f54/partition.py` 的 `run_partition`。

### P-03 求闭包并分配锥归属

- **动作／改什么**。以写口、系统任务、DPI 调用及其他外部副作用操作为 Compute 根，加上 P-02 选择送到 Compute 的根。三个锥分别逆向走 SSA，再用逆拓扑补齐 Compute。主归属按 Compute、Event、Output、Declaration 的顺序取首个满足项，另保留按外层 SSA 拓扑排列的 Event、Output 执行列表。
- **依据／判据与条件**。按 SSA 生产者可达性决定执行域。三个锥跳过无定义和声明。Event、Output 停于写口、调用及任一 External 运算，Output 另停于已标记的事件门链。Compute 停于门链，对延迟任务仅沿前两个槽回溯。逆拓扑补扫时，凡 Event 与 Output 都未标记的非声明操作都标为 Compute，再将每个 Compute 操作的有定义、非门链、非声明的 Compute 操作数生产者标为 Compute。
- **约束／合法性检查**。外层全操作以所有显式 SSA 操作数建图，Kahn 就绪堆以图中操作位置排序，不能排尽则拒绝有环图。对接约束六、七；侧效应相位隔离对应约束四。此处允许纯计算同时出现在相位执行列表并有一个 Compute 主归属。
- **开关与默认**。闭包和归属固定启用。输出根的位置服从 P-02。
- **例子**。令 `com=bitAnd(a,b)`，`f=edgeDetect(com)`，`w=registerWritePort(f,en,com)` 写 `q`，`u=bitXor(a,b)` 没有使用者，`a,b,en` 均为一位输入。分类后 Event 列表为 `[com,f]`，主归属中 `com,w,u` 为 Compute、`f` 为 Event。`u` 由逆拓扑补齐。
- **归属与状态**。已实现。分图按静态依赖分配相位和主归属。GRH 运算不增，跨相位重算取决于图与消费者归属，选择依据静态结构。
- **代码位置**。`lib/transform/grhsim-partition/cones.cpp` 的 `walk`、`topologicalOperations`、`classifyCones`、`isDeclaration`、`isEvent`。

### P-04 标记跨相位和输出可见值

- **动作／改什么**。发布一份 Compute 生产者的可见值列表，后续以此保护跨相位及输出的使用。
- **依据／判据与条件**。外部集合为输出根值和 Event、Output 列表中操作的全部操作数的并集。按图的值枚举顺序列出集合内由 Compute 运算定义的值。同一个值有多处使用仍只登记一次。
- **约束／合法性检查**。检查生产者和相位位图。对接约束二、四的出边定义。最终边界和验证另行构造。
- **开关与默认**。固定启用。活动驱动输出选项的三层默认见 P-02，它改变锥归属，因而可改变可见值集合。
- **例子**。输入 `a,b,en` 各一位，`z=bitAnd(a,b)`，`f=edgeDetect(z)`，`w=registerWritePort(f,en,z)` 写 `q`。`z` 的计算也是 `w` 的 Compute 依赖，`f` 在 Event 读 `z`。分类后 `visible` 含 `z`；输入 `a,b` 没有图内生产者。
- **归属与状态**。已实现。分图标注可能形成出边的结构，IR 运算数保持，结果取决于执行域和使用关系，依据静态结构。
- **代码位置**。`lib/transform/grhsim-partition/cones.cpp` 的 `classifyCones`；标记在 `lib/transform/grhsim-partition/checkpoint.cpp` 的 `publishSchedule` 和 `readSchedule` 保存和读回。

### P-05 按副作用拓扑建立 Compute 单运算单位

- **动作／改什么**。先依图中外部副作用顺序发起深度优先访问，再补遍历其余操作。沿每个操作数访问生产者，完成时追加当前操作。仅保留主归属为 Compute 的操作，一操作一单位。
- **依据／判据与条件**。外部副作用以 `operationEffect == OpEffect::External` 识别。SSA 依赖可让较晚枚举的副作用生产者提前，其他副作用保留图中顺序。操作数按位置遍历，无定义的输入跳过。延迟任务只遍历 `fire` 与 `callCond`。
- **约束／合法性检查**。显式栈以未见、访问中、完成三色标记操作，遇访问中的生产者即报 `SSA cycle`，已完成操作跳过。推断对应 F54 约束四、六、七。读取序列化调度时，每单位的成员计数必须为 `1`。
- **开关与默认**。固定启用。`coarsenGraph` 接收 `-threads` 而串行遍历，各层默认见开关清单。
- **例子**。外层图有 `one=1'b1`、`a1=bitXor(u,v)`、`g=bitAnd(e,h)`、`c1=systemTask(one,g,a1)`、`a2=bitOr(u,v)`、`c2=systemTask(one,g,a2)`，其中 `u,v,e,h` 为一位输入。两任务皆为 `eventDriven=false` 的 `$display`，实参依次为恒真 `fire`、`callCond` 和显示值。单位顺序为 `[one] [g] [a1] [c1] [a2] [c2]`，其中 `c1` 在图中先于 `c2`。
- **归属与状态**。已实现。分图建立后续候选的执行单元和定序基础，IR 运算数保持，依赖当前锥归属，依据静态结构。
- **代码位置**。`lib/transform/grhsim-partition/partition.cpp` 的 `coarsenGraph`，同目录 `order.cpp` 的 `computeOperands`、`operationOrder`、`effectTopologicalOperations`，`cones.cpp` 的 `isDelayedDisplay`。入口见 `passes.cpp` 的 `StagePass::run`，调度存取见 `checkpoint.cpp` 的 `publishSchedule`、`readSchedule`。

### P-30 唤醒源指纹与效果区间

- **改什么与动作**　`coarsenGraph` 给出的 Compute 单位序从区间 `0` 起扫。每遇 Call 或 `OpEffect::External`，先递增区间号并将它单置其中，再递增一次。组合单元按 `(区间, 指纹, 原单位位置)` 字典序排列。
- **依据与判据**　`WakeSources` 是四个 64 位通道。对来源身份 `(id,isState)`，令 `x=2*id+isState+0x9e3779b97f4a7c15`，依次计算 `x=(x^(x>>30))*0xbf58476d1ce4e5b9`、`x=(x^(x>>27))*0x94d049bb133111eb`、`h=x^(x>>31)`，运算按无符号 64 位回绕。第 `j=0…3` 个通道置位 `(h>>(8*j))&63`，指纹合并逐通道取按位或。
- **条件及合法性检查**　仅非外部的组合单元收集操作数。其状态读还计声明 ID。普通操作数来自 Compute 内非外部组合生产者时继承生产者指纹，其他情况以操作数值 ID 计入。空源指纹为全零。相同指纹是近似量。同区间约束见 P-31、P-37、P-38、P-39、P-42，推断对应 F54 约束三、四、六、七。
- **开关与默认**　四种模式均运行，无独立开关。模式三层入口见开关清单。
- **例子**　输入 `a` 的值 ID 为 6。`t=bitXor(a,a)`、`u=bitAnd(t,a)` 都得到 `(6,false)` 的指纹 `[1<<3,1<<15,1<<30,1<<25]`。`v=registerReadPort(){regSymbol=q}` 读声明 ID 6，得到 `(6,true)` 的指纹 `[1<<63,1<<10,1<<45,1<<56]`。`call=systemTask(one,en,u)` 是无事件的 `$display`，`one=constant(){constValue="1'h1"}` 为恒真 `fire`，`en` 为一位输入条件。若原单位顺序为 `one,t,u,call,v`，对应的区间为 `0,0,0,1,2`。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中 `InitialCombinational` 的准备代码、`hashSource`、`addSource`、`includeSources`，同目录 `cones.cpp` 的 `isCall`、`isRead`、`stateDeclaration`。通道数见 `include/transform/grhsim-partition/partition.hpp` 的 `WakeSources`。已实现。
- **归属判定**　分图。效果区间和指纹决定候选顺序与可合并范围。

### P-31 同源组合超节点合并

- **改什么与动作**　把当前组合单元并入排序时最后建立的组合节点，按扫描序追加成员。条件失败时另建组合节点。解码族按 P-34 专用路径分组。
- **依据与判据**　四通道指纹完全相等，且每通道已置位数至多 20。容量 `K` 的单位为运算权重，默认要求 `WL≤K && WR≤K-WL`。普通运算权重为 1，固定点见 P-33。
- **条件及合法性检查**　目标建节点时须有可移动资格，且与当前单元同效果区间。当前单元须为非外部、未被解码族接收的组合单元。P-32 允许越过容量判据。推断对应 F54 约束三、四、六、七。
- **开关与默认**　四种模式均运行。直接 partition 和 F54 Python 的 `capacity` 默认为 64，Make 的 `F54_CAPACITY` 默认为 64。无上限开关及香山入口容量回退见 P-32 和开关清单。
- **例子**　活动驱动输出开启，两个等宽输入 `a,b` 的两个结果 `u=bitAnd(a,b)`、`v=bitXor(a,b)` 各接输出端口。同区间中，若 `u,v` 是按序相邻的 Compute 组合单元，指纹相同且各通道至多两位，容量 64，则合成 `[u,v]`，两个输出仍各自可见。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中的 `sameSourceMerge`、`sameSources`、`fitsCapacity`，容量解释见 `include/transform/grhsim-partition/partition.hpp` 的 `Schedule::capacityLimit`，解析见 `passes.cpp` 的 `makePartitionPass`。已实现。
- **归属判定**　分图。以唤醒来源和容量选择共同执行的节点成员。

### P-32 同源合并不限容量

- **改什么与动作**　初始同源合并的容量检查改为 `unboundedSameSource || fitsCapacity(K,WL,WR)`。
- **依据与判据**　开关生效时，已创建且可移动的目标可累计超过 `K`，也可接收自身权重超过 `K` 的同源单元。目标创建时仍按首成员非外部且权重 `≤K` 赋予可移动资格。
- **条件及合法性检查**　指纹仍须完全相等且各通道占位至多 20。原作用范围沿用 P-31，后续私有移动和代价合并各自检查容量。推断对应 F54 约束三、四、六、七。
- **开关与默认**　直接 partition 的 `-unbounded-same-source` 与 F54 Python 的 `--unbounded-same-source` 默认关，Make 的 `F54_UNBOUNDED_SAME_SOURCE` 默认 `0`，取 `1` 时转发。
- **例子**　容量 2，活动驱动输出开启，同区间的相邻 Compute 单元依次为 `u=bitAnd(a,b)`、`v=bitXor(a,b)`、`w=bitOr(a,b)`。`a,b` 为等宽输入，三个结果均接输出。关闭时得到 `[u,v] [w]`，开启时得到 `[u,v,w]`。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中 `sameSourceMerge` 的 `unboundedSameSource` 变体、`fitsCapacity`，同目录 `passes.cpp` 的 `makePartitionPass`、`StagePass::run`。已实现。
- **归属判定**　分图。它决定共同唤醒的成员能否跨过容量门槛。

### P-33 固定点主体加权与超限隔离

- **改什么与动作**　按权重对固定点的初始组合成组和后续代价合并计容量。
- **依据与判据**　普通单元权重为 1。固定点取 `max(1, bodyGraph.operations().size())`，统计主体内全部操作。新节点的可移动资格要求首成员非外部且权重 `≤K`。
- **条件及合法性检查**　必须有 `bodyGraph` 属性且能在同一设计找到该主体。首成员超限会隔离该节点。P-32 开启时，既有可移动目标可以追加同源超限固定点。P-37 的反向私有移动跳过固定点本身。推断对应 F54 约束七。
- **开关与默认**　直接 partition、F54 Python、F54 Make 的容量默认 64。同源合并不限容量的三层默认见 P-32。
- **例子**　`f=fixedPoint(a)` 的 `a` 是主体入参对应的外层输入，属性 `bodyGraph=B` 指向有 70 个操作的主体。在容量 64、同源不限容量关闭时，`[f]` 的权重为 70，与 `u=bitNot(a)` 保持两个节点。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中 `InitialCombinational` 的准备代码、`registerNode` 和 `fitsCapacity`，有效上限见 `include/transform/grhsim-partition/partition.hpp` 的 `Schedule::capacityLimit`。已实现。
- **归属判定**　分图。用主体操作数约束共同执行的结构。

### P-34 等值比较族成为原子超节点

- **改什么与动作**　将通过条件的阶段一 `decode` 注解登记为调度解码族。以族内排序键最早的成员为锚点建立一个无事件门的组合节点，后续族成员归入同一个节点。记录 `Node::decodeFamily`，节点权重为 1 且不可移动，分区统计的单位数扣除 `族大小-1`。
- **依据与判据**　`readDecodeFamilies` 要求每族至少 8 行，同一族输入相同，不同族使用不同输入，行常数两两不同。每行是二操作数 `eq`，恰有一个常量操作数，输入与常量均为 1～64 位二态标量，结果为一位二态标量。常量按比较的符号及位宽扩展后必须能还原到输入宽度。族表按常数排，节点成员按 P-97 恢复原单位次序。
- **条件及合法性检查**　有任一统计元数据时，两项都须为正整数。比较数至少为 `8×族数` 且至多为图中操作数，必须等于实际登记行数。行注解族号从 0 起且小于族数，固定点主体不得登记族。所有行须有 Compute 单位位置且同效果区间。普通组合操作数生产者的 P-30 键须严格小于锚点键，无 Compute 位置、非组合或外部生产者通过该检查。缺 Compute 行或原子性检查失败时跳过整族。推断对应 F54 约束六、七。
- **开关与默认**　四种模式读取注解，无独立开关。容量不参与接收解码族。
- **例子**　`x` 为三位二态无符号输入，八个输出 `r0…r7` 分别取 `eq(x,3'd0)` 到 `eq(x,3'd7)`。开启活动驱动输出，并假定阶段一已按 P-120 标注，八个常量生产者均在锚点之前且各行同区间。八个比较单位进入一个带族号的节点。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中 `InitialCombinational` 的候选准备及 `decodeFamilyMerge`，`lib/transform/grhsim-simplify/eliminate.cpp` 的 `readDecodeFamilies`、`decodeCandidate`、`scalarIndex`，门槛见 `include/transform/grhsim-simplify/simplify.hpp` 的 `minDecodeRows`。已实现。
- **归属判定**　分图。把比较族作为一个调度结构的决定在此作出。上游候选 P-120 同属结构决定。

### P-35 同状态同事件门写口成组

- **改什么与动作**　按原 Compute 单位序处理效果节点。每个写口追加到 `(状态声明 ID, 规范事件门)` 对应的唯一 Write 节点，组位于首次遇到该键的位置。
- **依据与判据**　两个键均相等即共组。门按检测器操作 ID 排序去重，空列表为恒真门。初始成组使用键与成员的原单位序。
- **条件及合法性检查**　覆盖 `isWrite` 识别的五种边沿寄存器写口和锁存器写口。状态目标分别用 `regSymbol` 或 `latchSymbol` 查找，属性缺失或目标无法解析时报错。锁存器用空门，边沿写口取第 0 操作数解门。P-72～P-78 处理后续写序、定序和必要的 NBA 剥离。推断对应 F54 约束一、二、三、五、七。
- **开关与默认**　四种模式均运行。初始成组不受容量、画像或 `-unbounded-writes` 控制。后续相关容量见 P-94。
- **例子**　`w0=registerWriteMaskPort(f,e0,d0,m0)`、`w1=registerWriteMaskPort(f,e1,d1,m1)` 写同一寄存器 `q`，写序为 0、1。`f` 是 `edgeDetect(clk)`，`e0/e1` 为一位使能，`d0/d1` 和 `m0/m1` 与 `q` 同宽。得到一个 Write 节点 `[w0,w1]`。写同一 `q` 的 `w2=registerWriteMaskPort(g,e2,d2,m2)` 若 `g` 来自另一检测器，则另建节点。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中的 `InitialEffects` 步内的 `writeGroup` 动作、`GateLess::operator()`，同目录 `cones.cpp` 的 `isWrite`、`hasFire`、`eventGate`、`stateDeclaration`，写目标由 `lib/dialect/grhsim/ops.cpp` 的 `writerTarget` 解析。已实现。
- **归属判定**　分图。按状态目标和门确定初始写节点结构。

### P-36 调用独立成超节点

- **改什么与动作**　每个 `systemTask` 或 `dpicCall` 单独建一个 Call 节点，按原 Compute 单位序相继分配节点号。
- **依据与判据**　`isCall` 按操作种类识别。`eventDriven=true` 时规范化第 0 个 `fire` 操作数，其余情况门为空。结果仍归调用所有，跨节点或跨阶段使用按 P-41 建边界。
- **条件及合法性检查**　每个调用使用自己的节点。门链条件见 P-01。推断对应 F54 约束二、三、四、七。
- **开关与默认**　四种模式固定启用，无独立开关。
- **例子**　`systemTask(f,ena,va)` 是 `$display`，`r=dpicCall(f,enb,vb)` 的导入签名有一个输入和一个结果，两调均 `eventDriven=true`。`f` 是 `edgeDetect(clk)`，`ena/enb` 是一位调用条件，`va/vb` 是实参。得到两个同门 Call 节点。若另一个 Compute 节点读取 `r`，P-41 记录由后一调用节点发布。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中的 `InitialEffects` 步内的 `callSingleton` 动作，同目录 `cones.cpp` 的 `isCall`、`hasFire`、`eventGate`。已实现。
- **归属判定**　分图。决定调用的隔离结构及其事件门。

### P-37 私有生产者并入唯一组合读者

- **改什么与动作**　沿 P-30 的组合顺序反向访问，把生产者的唯一原件搬到全部结果共同的读者节点。更新所有者和两边权重，交由 P-97 重建顺序与指纹。
- **依据与判据**　至少有一次 SSA 使用。全部结果的每个使用都有 Compute 单元位置，按反向扫描当时的所有者映射，读者恰好落在同一个与生产者不同的组合节点。容量要求 `Wtarget+weight(op)≤K`。依实际 SSA 使用计读者，延迟任务的显示实参也在此用户表中。
- **条件及合法性检查**　源和目标都可移动，同效果区间。生产者不能是固定点，任一结果都不得在 `cones.visible`。目标必须为组合节点，组合无环由 P-97 校验。推断对应 F54 约束二、四、六、七。
- **开关与默认**　四种模式均运行。直接 partition、F54 Python、F54 Make 的容量默认 64。同源容量豁免只作用于 P-32。
- **例子**　`a,b,c` 为八位输入且值 ID 依次为 `1,2,3`。活动驱动输出开启，输出只接 `v`。`A=[t=bitXor(a,b)]`、`B=[v=bitAnd(t,c)]` 同区间，指纹不同，只有 `B` 读 `t`，容量 64。移动后 `B=[t,v]`，空 `A` 被移除。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中 `PrivateProducers` 的 `uniqueConsumer` 候选枚举、`privateProducerMerge` 和 `fitsCapacity`，`cones.cpp` 的 `classifyCones` 产生可见值。已实现。
- **归属判定**　分图。搬移原件，无运算增长或复制。唯一读者、容量和收益依赖当前分区。

### P-38 legacy 按代价合并相邻节点

- **改什么与动作**　按重建后的组合拓扑序扫描。把当前节点并入前一个保留节点，成功时保留该代表并合并权重及指纹，失败时改用当前节点。
- **依据与判据**　设 `U(X,Y)=sourceWeight(X,Y)`。每通道令 `o=popcount(Y)`、`u=popcount(X&~Y)`。若任一通道 `o+u=64`，全函数返回饱和值 256。否则平均四通道 `log1p(u/(64-o-u)) / -log1p(-1/64)`，四舍五入到最近整数。`extra=WL*U(R,L)+WR*U(L,R)`。每个左节点结果只要被右节点任一操作数引用即计一条 `saved`，第三方仍读亦计。合并要求 `B*saved+F*overlap>W*extra`。
- **条件及合法性检查**　两节点可移动、相邻、同效果区间且总权重 `≤K`。任一侧某通道占位 `>56` 即拒绝。无值边时，较小节点的成员数须 `≤16`，且 `overlap≥0.5`。`F=0` 时重叠取 0，故默认须有值边，并沿用初分区指纹。`F>0` 时私有搬移后重建指纹（P-97），重叠公式见 P-44。推断对应 F54 约束六、七。
- **开关与默认**　直接 partition 的缺省模式 `legacy`，缺省 `K=64,B=4,W=1,F=0`。F54 Python 省略模式、边界代价默认不传、固定代价 `0` 不转发，无 `wake-cost` 参数。Make 的 `F54_CAPACITY=64`、`F54_PARTITION_MODE` 与 `F54_BOUNDARY_COST` 为空，香山／ROB 的 `F54_FIXED_COST=0` 时不转发。
- **例子**　活动驱动输出开启，`L=[t=bitXor(a,b)]`、`R=[v=bitAnd(t,c)]` 同区间相邻。八位输入 `a,b,c` 的值 ID 为 `1,2,3`，各通道无碰撞，`U(R,L)=1,U(L,R)=0`。`t,v` 直连输出，P-37 保留 `t` 的节点。容量 64，边界收益为 `4`，陪跑成本为 `1`，合为 `[t,v]`。`t` 仍向输出发布。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中的 `adjacentCostMerge` 和 `validCostPair`、`profitableLegacyMerge`、`sourceOverlap`、`sourceWeight`、`fitsCapacity`，同目录 `passes.cpp` 的 `makePartitionPass`。已实现。
- **归属判定**　分图。按预计陪跑和少传值的收益选择共同执行的成员。

### P-39 adjacent 按静态频次合并相邻节点

- **改什么与动作**　沿重建后的组合拓扑序收缩相邻节点。成功后以合并节点为前项，失败后以当前节点为前项。graph 的相邻扫描也走这一路。
- **依据与判据**　用 P-38 的 `U` 得 `l=U(L,R),r=U(R,L)`，相同指纹时令两者为 0。共同频次 `b=min(max(U(L,∅)-l,0),max(U(R,∅)-r,0))`。这些都是源数估计。`extra=WL*r+WR*l`。若 `F*b>W*extra` 则直接合并，否则统计右节点引用且现归左侧代表的不同值数 `saved`，要求 `F*b+B*saved*(l+b)>W*extra`。
- **条件及合法性检查**　两节点都是可移动组合节点且同效果区间，总权重 `≤K`。两侧都有画像命中则用 P-40 的频率，否则任一侧某通道占位 `>56` 即拒绝。一个值在右节点被多次读取只计一条。推断对应 F54 约束六、七。
- **开关与默认**　直接 partition 显式选 `adjacent` 或 `graph`，两模式缺省 `K=64,B=8,W=1,F=40`。F54 Python 和 Make 的模式、画像、代价默认与转发见开关清单。
- **例子**　用 P-38 的 `L,R`、输入 ID 与输出设置，指纹估得 `l=0,r=1,b=2`。两侧同区间、可移动且容量足够，`F*b=80>1`，直接得到 `[t,v]`。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `staticFrequency`、`sourceWeight`、`saturatedSources`、`localValueEdges`、`Owners::find`、`profitableCostMerge`、`fitsCapacity` 以及 `partitionGraph` 中的 `adjacentCostMerge`、`graphCostMerge` 和共享的 `profitable`，同目录 `passes.cpp` 的 `makePartitionPass`。已实现。
- **归属判定**　分图。边界与预计共同活动决定是否收缩相邻节点。

### P-40 用负载画像决定合并

- **改什么与动作**　在相邻或图邻居的代价合并中，候选两侧都有画像命中时使用画像频率。每侧命中集取 P-37 搬移后所有成员命中的旧节点 ID 去重，之后合并时取两侧并集。任一侧无命中则回退 P-39 的静态量。
- **依据与判据**　画像由头部 `evals N` 和条目 `opOrdinal nodeId executions` 构成，以空白分隔。`opOrdinal` 从 1 按当前图 `graph.operations()` 枚举，`nodeId` 是旧节点的 32 位无符号 ID，`p=executions/N` 是每次 eval 的执行率。两侧共有、左独有、右独有 ID 的未命中率分别为 `mC,mL,mR`，各为组内 `∏(1-p)`，空组取 1。`both=1-mC+mC*(1-mL)*(1-mR)`，`leftOnly=mC*(1-mL)*mR`，`rightOnly=mC*mL*(1-mR)`。同一 ID 同时命中两侧，不同 ID 按独立事件估算。
- **条件及合法性检查**　解析要求 `N>0`，`1≤opOrdinal≤操作总数` 且不重复，`0≤executions≤N`，同一旧 `nodeId` 对应相同计算执行率。零执行次数也算画像命中。画像频率可用于指纹超过 56 占位的两侧。容量、效果区间、可移动性和拓扑限制沿用 P-39、P-42。推断对应 F54 约束六、七。
- **开关与默认**　直接 partition 的 `-partition-profile=PATH` 缺省空，只允许 `adjacent` 或 `graph`。F54 Python 的 `--partition-profile` 缺省 `None`，Make 的 `F54_PARTITION_PROFILE` 缺省空，两者省略时让 pass 用静态频次。
- **例子**　活动驱动输出开启，输出接 `u,v`。同区间相邻的 `A=[u=bitAnd(a,b)]` 和 `B=[v=bitXor(c,d)]` 分别为图中第 5、6 个运算。输入 `a,b,c,d` 等宽，两个节点指纹不同。画像头为 `evals 100`，条目为 `5 10 20`、`6 10 20`。两侧命中同一旧节点，`both=0.2`、`leftOnly=rightOnly=0`。容量允许且用缺省 `F=40` 时通过 `8>0`，合成 `[u,v]`。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `PartitionProfile::PartitionProfile`、`owner`、`frequency`、`mergeProfiles`、`profitableCostMerge` 及 `partitionGraph` 中 `AdjacentCost` 的画像准备、两项代价动作共享的 `profitable`，同目录 `passes.cpp` 的 `StagePass::run`、`makePartitionPass`。已实现。
- **归属判定**　分图。旧节点的边际画像作为合并取舍的输入。

### P-41 物化跨超节点及跨阶段边界

- **改什么与动作**　重建 `Schedule::boundaries`。为每个需要跨节点或阶段传递的值记录 Compute 生产者、去重排序的 Compute 读者，以及 Event、Output、NBA 标志。
- **依据与判据**　每值保留条件为 `有异节点 Compute 读者 || 是 NBA 操作数 || (有 Compute 生产者 && (Event || Output))`。Event、Output 分别取相应锥中运算的全部操作数，Output 另含输出端口、inout 的 `out/oe` 及延迟显示从槽 2 起的全部实参。NBA 取剥离写口的全部操作数。三个标志可同时成立，内部位值分别为 1、2、4。按图的值枚举顺序收集，每批至多 65536 个值。
- **条件及合法性检查**　生产者取值定义运算的节点 owner，无 owner 时为 `noNode`。读者须有 owner 且不同于生产者。延迟显示仅当前两个操作数中含该值时算 Compute 读，同一个值同时出现于前两个槽和后续槽时仍可算两阶段的读。读者按节点号排序去重。对应 F54 约束二、四、六、七及 P2（推断）。写节点出边等由 verify 校验。
- **开关与默认**　边界构造固定启用。锥归属与输出选项见 P-02～P-04，复制选项见 P-70。
- **例子**　活动驱动输出开启，取 `equal` 分区 `N0=[u=bitXor(a,b)]`、`N1=[v=concat(u,u,c)]`，其中 `a,b,c` 是 8 位输入且 `c` 使两节点指纹不同，输出分别接 `u,v`。对 `u` 记录 `{producer:N0, consumers:[N1], event:false, output:true, nba:false}`，两次读合成一个读者。输入 `a,b` 各自记录 `producer=noNode, consumers:[N0]`，输入 `c` 记录 `producer=noNode, consumers:[N1]`。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `buildBoundaries`、`readsInCompute`，同目录 `cones.cpp::isDelayedDisplay`、`duplicate.cpp::duplicateGraph`、`order.cpp` 的 `orderGraph`、`optimizeOrderedGraph`。复制前后用于统计，复制后清空临时边界。定序和后处理重建最终边界。已实现。
- **归属判定**　分图。无运算增长或复制。边界由当前分区及跨阶段约束决定，是后续活跃传播与发射的结构输入。

### P-42 graph 合并数据邻居和共同读者

- **改什么与动作**　完成相邻扫描后，从相邻收缩前的节点和边枚举数据邻居、共享值读者候选。按当前代表和拓扑秩尝试收缩，较早秩的节点保留为代表，合并节点的最终秩由依赖决定。最终按新秩排列存活组合节点，并按原单位位置重排其成员。
- **依据与判据**　每条直接组合依赖提供候选。每个 Compute 定义值有至少两次图中 SSA 使用时，从可移动组合读者取节点号，去重排序后取连续对。对二元组整体排序去重，扫描一遍。每对先映射到当前代表，跳过同代表，再检查 P-39／P-40 的严格正收益。
- **条件及合法性检查**　两侧可移动、同区间、权重和 `≤K`。若左侧所有外部后继晚于右秩，收缩到右秩。否则若右侧所有外部前驱早于左秩，收缩到左秩。其余情形在两秩范围内从左向后继、从右向前驱搜索。两侧相交表示经过第三节点的替代路径，拒绝。两次搜索合计至多检查 256 条邻接记录，包含最终跳过的邻接项。检查第 257 条前拒绝该对。成功时将受影响前驱组、合并节点、受影响后继组按序重占原秩槽位。推断对应 F54 约束六、七。
- **开关与默认**　直接 partition 显式设 `-partition-mode=graph`。F54 Python 的 `--partition-mode` 缺省 `None`，Make 的 `F54_PARTITION_MODE` 缺省空，生效默认是 `legacy`。其他参数见 P-39、P-40。
- **例子**　`x=dpicCall(f,en,p)` 的 `f` 为有效门，`en` 为一位调用条件，`p` 为导入签名的输入。其后同区间有 `A=[u=bitAnd(x,a)]`、`M=[m=bitNot(z)]`、`B=[v=bitXor(x,b)]`，数据同宽。活动驱动输出开启，`u,m,v` 均接输出。令 `x,a,z,b` 的值 ID 分别为 `3,8,2,1`。首通道指纹使顺序为 A、M、B，M 与两侧的共同频次为 0，故相邻扫描均未合。A 与 B 因共同读取 `x` 成为候选，共同频次 1、各独有频次 1，在默认容量下 `40>2`。无替代路径，得 `[m] [u,v]`。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中的 `GraphCost` 步与 `graphCostMerge`，以及 `CandidateGraph::CandidateGraph`、`rank`、`prepare`、`contract`、`Owners::find`、`join`、`sortUnique`。代价函数见 P-39、P-40。已实现。
- **归属判定**　分图。根据数据邻接、活动成本和无环条件收缩图。

### P-43 equal 只做初始合并及私有并入

- **改什么与动作**　执行初始分组 P-30～P-36、P-132，私有并入 P-37 和拓扑重建 P-97，随后压紧非空组合节点并附加原序写与调用节点。
- **依据与判据**　`PartitionMode::Equal` 跳过 `AdjacentCost` 和 `GraphCost` 两步的合并。
- **条件及合法性检查**　共同规则的同源、容量、成员和拓扑条件仍生效。画像参数在 `equal` 模式被入口拒绝。推断对应 F54 约束一至四、六、七，后续定序对应约束五。
- **开关与默认**　直接 partition、F54 Python 或 Make 显式选 `equal` 才生效，三层缺省解析见 P-42。直接 pass 仍解析 `B=8,F=40,W=1`，此模式的节点收缩不使用它们。
- **例子**　用 P-38 的 `L,R`、输入 ID 与输出设置。两指纹不同，且 `t` 为阶段可见值。`equal` 在初始同源和私有并入之后保留 `[t] [v]`。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionAgenda` 和 `partitionGraph` 中 `AdjacentCost`、`GraphCost` 的模式检查，同目录 `passes.cpp` 的 `makePartitionPass`。已实现。
- **归属判定**　分图。模式选择共同执行结构的收缩日程。

### P-44 计入一次超节点进入的固定代价

- **改什么与动作**　相邻或图邻居收缩的收益中加入共同活动时少进入一次的代价。legacy 用该项允许部分没有直接值边的相邻节点合并。
- **依据与判据**　legacy 的重叠量是 `Σpopcount(L_lane&R_lane)/Σpopcount(L_lane|R_lane)`，并集为空取 1，`F=0` 时直接取 0。收益加 `F*overlap`。无值边须有 `min(成员数L,成员数R)≤16` 且 `overlap≥0.5`。adjacent／graph 用 `F*both`，它严格大于陪跑成本时跳过值边计数。
- **条件及合法性检查**　两节点的可移动性、区间、容量与拓扑约束沿用 P-38、P-39、P-42。推断对应 F54 约束六、七。
- **开关与默认**　直接 partition 可设非负整数 `-fixed-cost`，单位为一次进入折算的成员运算代价。legacy 缺省 `0`，其他模式解析缺省 `40`，equal 跳过代价合并。F54 Python 默认 `0` 且不转发 0。Make 仅香山专用和 ROB 包装读取 `F54_FIXED_COST`，变量默认 `0`，0 不转发。
- **例子**　活动驱动输出开启，`u,v` 均接输出。`A=[u=bitAnd(a,b)]`、`B=[v=mux(a,b,c)]` 相邻且同区间，`a,b,c` 为一位输入且值 ID 分别为 `1,2,3`，`mux` 的操作数依次是选择、真臂、假臂。`overlap=2/3`、`extra=1`、`saved=0`。legacy 的 `F=0` 时保留两节点，设 `F=4` 则 `4*2/3>1`，合成 `[u,v]`。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp` 的 `sourceOverlap`、`profitableLegacyMerge`、`profitableCostMerge` 和 `partitionGraph` 中两项代价动作共享的 `profitable`，同目录 `passes.cpp` 的 `makePartitionPass`，默认常数见 `include/transform/grhsim-partition/partition.hpp` 的 `defaultFixedCost`、`costPartitionFixedCost`。已实现。
- **归属判定**　分图。固定代价改变结构收缩收益。

### 局部化简与读写规划

`grhsim-partition-local` 依照已定序的 Compute 超节点生成 `LocalPlan`。至少开启一项局部规则时进入规划。组合超节点的成员须可移除，写及调用节点由 `-effect-nodes` 控制，含不动点的节点跳过。纯运算及状态读取可移除，不动点保留。常规 Compute 路径使用计划，解码族及 Event、Output 和 NBA 各走独立路径。

各节点先确定守卫、效果区间和状态版本，再按原成员序交错调用等价改写和结构规划。重复状态读 P-61 与等价表达式共享 S-62 共用查重机制，单叶直读 P-62 与数组构造消除 S-69 共用匹配条件，在每个成员的表达式改写后与单叶直写 P-64 依序执行。成员扫描之后依次运行行投影 P-63、死代码消除 S-70、装载和谓词缓存 P-65，再统计保留成员的掩码省略。

直接 pass 的局部布尔选项默认均为 `1`，F54 Python 和 Make 包装沿用这些默认值。发射的 `buildShape` 消费计划，`grhsim-emit-verify` 执行 E-91 的专属校验。

### P-61 · 共享同一状态版本的重复读

- **动作** 后读使用同超节点内已有读的结果。查重键含状态声明、读口种类、有序规范索引、结果位宽与符号、作用域和状态版本。未发布结果登记别名并省略，已发布结果仍发布。
- **依据与条件** 读口为 `registerReadPort`、`registerReadArrayPort` 或 `latchReadPort`，有且仅有一个无形状二态结果且 ≤64 位。组合节点的作用域、版本均为 0。其他节点中不可移除成员每经过一个就开启下一时间段，无守卫读以时间段作作用域，有守卫读以守卫作作用域。版本为最近同状态写的零基成员位置加 1，初版为 0。
- **约束** F54 P1、P4。依靠守卫、状态版本和既定超节点顺序保证读取值有效。
- **开关与默认** `-loads=1`、`-effect-nodes=1`。被省略操作的来源按 S-61 附到已有定义。
- **例子** 同一写节点、同域内先做两次无索引的 `read(q)`，8 位状态 `q` 在两读之间未被写，未发布的两读结果供 `add(a,b)` 使用，改用 `add(a,a)`。
- **代码位置** `lib/transform/grhsim-partition/local.cpp` 的 `NodePlanner::reuseStateRead`、`planRegions`、`planMember`，`lib/transform/grhsim-simplify/local-rules.cpp` 的 `LocalRules::expressionRegion`、`commonValue`、`simplifyReadResult`。读口分类见 `lib/transform/grhsim-partition/cones.cpp` 的 `isRead`。消费处同 S-61。
- **是否固定与归属** 读取复用依赖已调度节点、守卫和状态版本。
- **状态**　已实现。

### P-62 · 从整数组状态快照改为单叶直读

- **动作** 省略 `registerReadPort` 的整个数组快照，将 `sliceArray` 绑定到原状态声明与规范化后的索引。
- **依据与条件**
  - `sliceArray` 保留且无值替身及自定义表达式，结果为无形状二态逻辑。索引至少一个，个数等于快照视图的数组秩。
  - 快照必须由 `registerReadPort` 定义，未发布且仅有该使用。读口在同节点较早定义且与读取同域，守卫内还要求同副作用时间段。
  - 索引取规范值，地址按原状态声明的形状发射。结果为无形状二态逻辑，地址有效时直接取状态叶，越界产出零值。
- **约束** F54 P1、P4。延后读取至使用处仍须处于快照有效的守卫和时间段。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** 16×8 位数组状态 `A`，`v=registerReadPort(A)` 的唯一用户为同域的 `u=sliceArray(v,i)`，`i` 为无符号 4 位，所有值均在有效范围内。省略 `v`，`u` 按 `i` 直接读状态叶。
- **代码位置** `lib/transform/grhsim-partition/local.cpp` 的 `NodePlanner::planAggregateRead`、`planElementRead`、`planRegions`。`lib/transform/grhsim-emit/shape.cpp`，`Lowering::pure`、`arrayRead`、`appendReadIndexes`、`readAddress`。
- **是否固定与归属** 消费者是否在同一分区、读取是否可以延后，决定整数组快照的存储形态。
- **状态**　已实现。

### P-63 · 把未发布的行快照拆成消费处投影

- **动作** 若全部使用均可投影，省略行快照，每处从原数组或状态按合并后的索引取叶，或按位段直接拼装。覆盖 `sliceArray`、`sliceStatic` 和等宽数组到标量的 `assign`。
- **依据与条件** 来源是数组切片或状态读，结果为逻辑数组或 >64 位逻辑标量，未发布且有用户。源及消费者均未省略且无值替换和自定义表达式。每个用户在同节点稍后、同域和同副作用时间段，按槽 0 使用快照并产生无形状二态结果。静态切片须满足 `0 ≤ low < 快照宽`、`结果宽 ≤ 快照宽 − low`。静态切片和复制还要求物理叶宽、结果宽各 ≤131,072 位，`ceil((low % 叶宽 + 结果宽) / 叶宽) ≤ 16`。若源是产生标量的 `registerReadArrayPort`，预算用原状态叶宽。
- **约束** F54 P1、P4。按所有使用统一选择，任一消费者跨作用域、跨时间段或超出预算就保留快照。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** 状态 `A` 的形状为 4×2，单叶 56 位，`i` 为无符号 3 位行索引。`r=registerReadArrayPort(A,i)` 产生未发布的 112 位标量行，唯一用户为同域的 `sliceStatic(r,low=48,width=24)`。投影从同一行的前叶取高 8 位、后叶取低 16 位重拼，省略 `r`。`i` 越界时结果为零。对应现有 `partial-flat-array-read` 用例。
- **代码位置** `lib/transform/grhsim-partition/local.cpp` 的 `NodePlanner::planRowReads`、`planRegions`。`lib/transform/grhsim-emit/shape.cpp`，`Lowering::pure`、`projectedRead`、`arrayRead`、`appendReadIndexes`、`readAddress`、`projectNative`、`readOrZero`。常数在 `include/transform/grhsim-emit/shape.hpp`。
- **是否固定与归属** 可用多个消费处投影换掉快照，可能重复地址计算、界检查和读叶，收益依当前分区。
- **状态**　已实现。

### P-64 · 选择数组写口的单叶直写形态

- **动作** 为有全秩索引和同叶宽标量数据的写口标记 `directArrayWrite`。普通写路径通过扁平地址直接比较并更新一个叶，变化时通知。
- **依据与条件**
  - 仅 `registerWriteArrayPort` 或 `registerWriteArrayMaskPort`。操作数槽 0、1 分别为事件门与写使能，后接索引、数据和可选掩码。索引数等于状态秩。
  - 数据是等状态叶宽的无形状二态逻辑。有掩码时掩码也须为无形状二态逻辑。计划本身无叶宽上限。
  - 发射在有形状状态的数组分支使用该标记，普通写、守卫写和 P-89 的写批均可消费。独立 NBA 路径没有局部计划。
- **约束** F54 P2、P3。保持运行守卫、地址检查、写序和变化后通知。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** `writeArrayMask(A,fire,en,i,j,data,mask)`，`A` 为 2×4×8 位，`fire,en` 分别为一位事件门及写使能，`i,j` 是 1、2 位索引，`data,mask` 为 8 位。当门和使能均成立时按掩码更新扁平槽 `i*4+j`。
- **代码位置** `lib/transform/grhsim-partition/local.cpp`，`NodePlanner::planAggregateWrite`。`lib/transform/grhsim-emit/shape.cpp`，`Lowering::write`、`groupWrite`、`guardedWrite`、`makeOperation`、`buildShape` 内的 `lowerWrites`。
- **是否固定与归属** 依据数据表示、索引和叶布局选择写入形态。
- **状态**　已实现。

### P-65 · 按守卫作用域缓存边界装载和选择条件

- **动作** 每个守卫内在首次使用位置缓存重复使用的持久输入／边界值及选择谓词。已由谓词缓存服务的后续选择条件省去重复装载。
- **依据与条件** 各缓存分别按规范值与守卫归组，无守卫成员归一组，使用次数严格 >1。持久装载按改写后的实际操作数出现次数统计，仅检查仍保留的可移除成员，操作数为 ≤64 位无形状二态输入或边界值。条件只收集仍保留、无值替换及自定义表达式的 `mux`，规范条件为 ≤64 位无形状二态且在该守卫可用。按首次成员位置排序，装载计划保留同位置记录的原先顺序。开启来源追踪时记录消费者。
- **约束** F54 P1、P4。按当前超节点和守卫的可用性引用局部缓存。
- **开关与默认** `-loads=1` 控制装载，`-selects=1` 控制条件缓存，`-effect-nodes=1` 控制写与调用节点。
- **例子** 输入 `x:u8`、条件 `c:u1`，同一守卫作用域中有两条保留的 `a=mux(c,x,y)`、`b=mux(c,z,x)`，其中 `y,z:u8`。两条式子共用首次 `x` 装载和首次 `c != 0`。
- **代码位置** `lib/transform/grhsim-partition/local.cpp` 的 `NodePlanner::planCaches`、`persistentOperand`、`Uses::add`，`lib/transform/grhsim-simplify/local-rules.hpp` 的 `localOperands`。`lib/transform/grhsim-emit/shape.cpp`，`Lowering::value`、`predicate`、`buildShape` 内的 `lowerWrites`、`emitCache`。固定发射见 E-80。
- **是否固定与归属** 局部变量的收益取决于分区后的实际使用次数及守卫安排。
- **状态**　已实现。

### P-70 保留生产者，向部分消费者复制

- **改什么／动作**　按生产者成员顺序为每个接受的消费者克隆一份纯运算及同逻辑类型结果，保留属性和操作、值的源位置。后续克隆引用已经克隆的本节点结果时改接副本。替换消费者原成员内对原结果的全部操作数引用，将副本追加到消费者成员和单运算单位表，登记 Compute 归属、原件及目的节点。生产者继续服务其余消费者。
- **条件与合法性检查／约束**　需要尚无 Compute 顺序、副本和复制统计的分区。生产者是无门、无解码族的组合超节点，`0 < m ≤ maxMembers` 且 `m < capacityLimit`。允许 `assign`、静态切片、拼接、按位非/与/或/异或/同或、逻辑非/与/或、等/不等/大小比较、加/减、多路选择。每个运算为 `Pure`，最多 4 个操作数、恰好 1 个结果，均为宽度 `≤64` 的无数组形状 `Logic`。Event／Output 等阶段可见值或无 owner 的使用使整个候选退出。接收单元非空、非调用、无解码族，成员为纯运算、读状态或无 `f54.state.write-group` 属性的写口，且排除 `fixedPoint`。检查 `dstSize + m ≤ capacityLimit` 以及生产者没有来自该接收单元的直接操作数。对应 F54 约束二、四、六、七及复制条款，完整跨节点无环性由定序／验证复查。
- **依据与判据**　令 `m` 为生产者成员数，`r` 为接受者数，`u_d` 为接受者 `d` 使用的不同生产者结果数，`w_d` 为新唤醒源估计，`B/F/W` 为发布、进入节点、唤醒的代价权重。用 P-30 的散列和按位或构造指纹。生产者按本节点外部操作数的值 ID 计源，接受者按本节点外部操作数的值 ID 和状态读的声明 ID 计源，并排除生产者结果。生产者输入指纹空时取 0，否则接受者四个 64 位通道中任一占用 `>56` 位时取 256，其余取 P-38 的 `sourceWeight`。初评若并非所有消费者均合格，逐个剔除 `B·u_d ≤ m + W·(dstSize_d+m)·w_d` 的接受者。总收益 `B·Σu_d`，总代价 `m·r + W·Σ[(dstSize_d+m)·w_d]`。有接受者且收益严格大于代价才给分，分为 `收益/max(1,代价)`，等分按生产者编号升序。按评分顺序跳过已参与的生产者，剔除已参与的接受者，再按整个方案重算收益、代价和预算。累计新增工作 `r·Σactivity(member)` 须在预算内。预算为 `epsilon` 乘以复制前全图运算的活动率之和，单运算成本为 1。活动率依次取运算属性 `f54.activity`、图元数据 `f54.activity-default` 或默认 1。
- **开关与默认**　直接 pass 的 `-epsilon` 默认 0，须为有限数且在 `[0,1]` 内，0 时跳过变换。`-max-members=4`、`-boundary-cost=4` 均须正整数，`-fixed-cost=4`、`-wake-cost=1` 均可为 0。四个参数仅可在直接 duplicate 入口设置，外围同名分图代价只传给 partition。`-decisions-output` 默认空，指定路径时写接受决定和前后统计，`epsilon=0` 时 CSV 只有表头，前后统计相同。F54 Python 缺省省略 epsilon，独立阶段二 `--duplicate-decisions` 默认关。整机／ROB 的 Make 变量 `F54_DUPLICATE_EPSILON` 缺省未设，LogPerf 包装显式传 0。
- **例子**　活动驱动输出开启，取 `equal` 模式、容量 64 和 8 位输入 `a,b,x`，其中 `x` 使两节点指纹不同。分区为 `P:[v=bitAnd(a,b)]`、`D:[t=bitXor(v,x), z=bitAnd(t,a), y=bitOr(z,b)]`。无事件的 `systemTask(one,cond,v){name="$display"}` 另读 `v`，`one` 为恒真 fire，`cond` 为一位调用条件，只有 `y` 接输出。`D` 已独立读 `a,b`，故 `u_D=1,w_D=0`，按默认代价权重得收益 4、代价 1。开启复制且剩余预算至少 1 时，D 克隆 `v'=bitAnd(a,b)` 并以 `v'` 代替 `t` 的首操作数，调用仍读原 `v`。
- **代码位置**　`lib/transform/grhsim-partition/duplicate.cpp` 的 `cheapValue`、`cheapOperation`、`ownerOf`、`canReceive`、`estimate`、`duplicateScore`、`absorb`、`census`、`duplicateAgenda` 的 `DuplicateProducers` 步及 `duplicateGraph` 的 `duplicateProducer` 动作，同目录 `partition.cpp` 的 `addSource`、`sourceWeight`、`buildBoundaries`，`passes.cpp` 的 `makePartitionPass`、`StagePass::run`，`include/transform/grhsim-partition/partition.hpp` 的 `DuplicateOptions`、`Schedule::capacityLimit`，`lib/transform/grhsim-guide/static-activity.cpp` 的 `guide::activity`、`graphActivity`、`guide::sumOperationActivity`。
- **归属与状态**　分图，已实现。增加同一计算的独立副本，在保留发布和复制之间取舍。取舍依赖消费者分区、估计唤醒和活动率预算。

### P-71 撤去生产者超节点，移入原件和副本

- **改什么／动作**　全部消费者获准接收且候选通过判据时，将原运算追加到节点号最小的消费者，其余消费者按 P-70 克隆并改接结果。原生产者置空，随后由 P-96 的首轮压缩移除。总副本运算数为 `m·(r−1)`。
- **条件与合法性检查／约束**　沿用 P-70 的纯运算、门控、接收容量、回边及阶段可见性检查。全部不同消费者都保留且至少一个接收者，才移入原件。对应 F54 约束二、四、六、七和复制条款。
- **依据与判据**　沿用 P-70 符号，令 `p` 为有异节点消费者的不同生产者结果数。总收益 `B·Σu_d + F + B·p`，总代价 `m·(r−1) + W·Σ[(dstSize_d+m)·w_d]`，预算增量为 `(r−1)·Σactivity(member)`。初评整组都能接收时直接按此式评分，允许整组收益覆盖个别消费者的开销。按 P-70 排序和取舍，剔除已参与的接受者后，若还有接受者但已非全体，则用 P-70 保留生产者的总量公式，直接重算这批接受者，不再逐个筛收益。
- **开关与默认**　与 P-70 相同，`-epsilon` 默认为 0。
- **例子**　活动驱动输出开启，取 `equal` 模式和容量 64，`P:[v=bitAnd(a,b)]` 只有两个组合消费者 `D_i:[t_i=bitXor(v,x_i), z_i=bitAnd(t_i,a), y_i=bitOr(z_i,b)]`（`i=1,2`）。`a,b,x_i` 均为 8 位输入，仅 `y_i` 接输出，取使三节点指纹不同的 `x_i`，且 D1 编号较小。两消费者均独立读 `a,b`。按默认代价权重得收益 `4·2+4+4=16`、代价 `1·(2−1)=1`。开启复制且剩余预算至少 1 时，D1 接收原 `v`，D2 克隆 `v'=bitAnd(a,b)` 并以 `v'` 代替 `t_2` 的首操作数，P 清空。
- **代码位置**　候选和默认值同 P-70。搬移及清空见 `lib/transform/grhsim-partition/duplicate.cpp` 的 `estimate`、`absorb`、`duplicateGraph` 的 `duplicateProducer` 动作，定序与压缩见同目录 `order.cpp` 的 `orderGraph`、`optimizeOrderedGraph`。
- **归属与状态**　分图，已实现。可增加运算副本，也可只搬移原件；依赖当前分区、估计唤醒和活动率预算决定是否省去生产者单元。

### P-72 交错事件门的写口整体剥离到 NBA

- **改什么／动作**　首轮建依赖前一次剥离所有命中的状态。清除这些写口的 Compute 节点 owner，在建依赖时把它们按 `writerOrder` 登记到 `State.nba`。锥分类中的 Compute 归属保留，写口由 NBA 列表调度。操作数处理见 P-74。
- **条件与合法性检查／约束**　以寄存器或锁存器声明为单位，逐写口取得必填的 `writerOrder` 和规范事件门。同一个门 `G` 出现在两个不相邻的连续段时剥离该状态。规范锁存写的门均为空，锁存器可在 P-73 的成环路径剥离。对应 F54 约束一、五、六、七和 §2.6。
- **依据与判据**　按 `writerOrder` 排序，只有门发生变化时才插入已见门集合，重复插入失败即剥离。没有活动率或大小阈值。
- **开关与默认**　定序时固定执行。
- **例子**　位宽 8 的寄存器 `q` 有 `write(fA,en0,d0,q,order=0)`、`write(fB,en1,d1,q,order=1)`、`write(fA,en2,d2,q,order=2)`。操作数依次是 fire、一位使能、8 位数据，`q` 和序号为属性。`fA`、`fB` 来自不同边沿检测器，`enᵢ`、`dᵢ` 已由组合节点发布。门序列 A/B/A 使三个写口按 0、1、2 进入 `NBA(q)`。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `orderGraph` 的 `PrepareStateAccess`、`PeelInterleavedWriters` 步及 `peelWriters`、`DependencyGraph::updateWriters`，同目录 `cones.cpp` 的 `eventGate`、`stateDeclaration`。
- **归属与状态**　分图，已实现。选择写的阶段并更改节点归属，由写口及门的拓扑关系决定。剥离本身搬移已有写口，发布运算见 P-74。

### P-73 依赖成环时按状态剥离到 NBA

- **改什么／动作**　首批 P-72 之后，对 Compute 依赖图求强连通分量。每轮在所有分量中选一个状态，把该状态的全部写口移到 NBA。更新受影响节点的数据边和状态读者，以及被剥离状态和所涉读者状态的反依赖、写序边，再重算分量。
- **条件与合法性检查／约束**　同一强连通分量内的状态反依赖边及写序边提供候选。被剥离状态只记 NBA 写序；效果边沿用原链。无候选时若任一分量仍有内部边，则报数据或效果依赖环。对应 F54 约束五、六、七和 §2.6。
- **依据与判据**　全图取最小字典序键 `(!shape.empty(), LogicalType.width, 状态编号)`。先标量后数组，位宽较小者优先，前两项相同则取图遍历中先登记的状态声明。迭代到无状态候选且无残留环。
- **开关与默认**　定序时固定执行。
- **例子**　标量寄存器 `a,b` 均为 8 位，`a` 先声明。两个节点为 `A:[rb=read(b),write(f,eA,rb,a,order=0)]` 和 `B:[ra=read(a),write(f,eB,ra,b,order=0)]`，写参数为 fire、使能、数据，目标状态和序号为属性。两条读先于写边互成环，优先选 `a`。改为组合节点 `[rb=read(b)]` 和 `[eA'=assign(eA)]`，其中 `rb` 的组合节点排在 B 前，NBA 保存 `write(f,eA',rb,a,order=0)`。`eA` 为输入端口。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `stronglyConnected`、`chooseState`、`orderGraph` 的 `PeelCyclicWriters` 步、`peelWriters`、`DependencyGraph::update`、`DependencyGraph::updateWriters`。
- **归属与状态**　分图，已实现。依据当前分区的环和状态形状选择就地写或 NBA，剥离步骤保留写口个数，不读画像。

### P-74 为 NBA 移出或显式发布写口操作数

- **改什么／动作**　对被剥离写口的非 fire 操作数沿定义回溯，到已有组合生产者即停。非组合超节点中的纯运算和状态读移入无门组合节点，每批每个原节点至多建一个，按原节点编号建立。无法跟随的写口直接操作数用独立组合节点的 `assign(value)` 发布，并改接该写口。先建移出节点，再按写口及槽序建发布节点，多批共用按原 `ValueId` 索引的缓存。
- **条件与合法性检查／约束**　时钟写从槽 1 开始，锁存写从槽 0 开始。无定义、生产者无 Compute owner、生产者在非组合节点且效果非 `Pure`／`ReadState` 时中止回溯。移出的运算沿原操作数继续回溯，发布只改接写口的直接操作数。原节点清除剥离与移出成员后，仍含写口则保持原类别，无写口但仍含调用则改为 Call 并保留门，其余改为 Combinational 并清空门。新发布登记为 Compute 运算及单位，沿用原值逻辑类型，运算活动率设为 `0.0`，必要时拷原值活动率。对应 F54 约束二、四、六、七和 §2.6。
- **依据与判据**　按是否有 Compute 组合生产者、可搬移的纯/读状态生产者判定，无法跟随的直接操作数用 `assign`。无性能阈值。
- **开关与默认**　由 P-72 或 P-73 触发。
- **例子**　一次剥离收到节点 `W:[r=read(q), d=bitAnd(r,x), writeArrayMask(f,e,i,d,m,A,order=0)]`。`q` 为标量状态，`x` 为和 `r` 同宽的输入。写口的操作数依次是边沿火信号 `f`、一位使能 `e`、索引 `i`、数据 `d` 和同宽掩码 `m`。`A` 为状态属性，`e,i,m` 从端口直供。改为组合节点 `[r=read(q),d=bitAnd(r,x)]`，另建 `e'=assign(e)`、`i'=assign(i)`、`m'=assign(m)` 的三个组合节点，NBA 记录 `writeArrayMask(f,e',i',d,m',A,order=0)`。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `firstDataOperand`、`peelWriters`、`orderGraph` 的两步剥离、`DependencyGraph::update`，同目录 `partition.cpp` 的 `buildBoundaries`，`lib/transform/grhsim-guide/static-activity.cpp` 的 `guide::activity`、`guide::setActivity`。
- **归属与状态**　分图，已实现。由定序后的分区选择直接供值、移出节点或新增发布运算。新增的 `assign` 用来保证阶段可用性，不以画像收益为条件。

### P-75 建立数据、状态反依赖和外部效果边

- **改什么／动作**　为不同 Compute owner 的生产和消费建立数据边。每个就地状态将按 `writerOrder` 相邻且 owner 不同的写节点连成链，有首写节点时，其余 Compute 读者指向它。外部效果在操作拓扑中相邻且 Compute owner 不同的两项形成效果边，跳过无 Compute owner 的效果。
- **条件与合法性检查／约束**　操作拓扑按 Compute 操作数深度优先遍历，先遍历图顺序中的 `External` 根，再遍历其他操作，先出生产者，SSA 回边报错。延迟显示任务仅槽 0 的 `fire` 和槽 1 的 `callCond` 参加 `External` 效果的拓扑遍历及节点数据边。槽 2 起的显示实参在输出阶段读取。NBA 状态保留 Compute 读者信息，其写序记录在 NBA 列表。对应 F54 约束四、五、六及 §2.5。
- **依据与判据**　以实际操作数、状态声明、写顺序、效果排序和 owner 为判据。节点外数据生产者及状态读者去重，无活动率阈值。
- **开关与默认**　定序时固定执行。
- **例子**　`N0:[r=read(s),d=add(r,x)]`、`N1:[write(fA,eA,d,s,order=0)]`、`N2:[write(fB,eB,b,s,order=1)]`，两个 write 的操作数为不同门的 fire、使能、数据。记录数据边 `N0→N1`、反依赖 `N0→N1`、写顺序 `N1→N2`。若图枚举顺序中先有 `N3:[systemTask(f,e,fd,v)]`（`$fstrobe` 的 fire、调用条件、描述符和显示值），后有 `N4:[fd=systemFunction(path)]`（`$fopen` 的字符串路径 `path` 和返回的 32 位描述符 `fd`），则建立 `N3→N4` 效果边。`fd` 在槽 2，仅供收敛后显示读取。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `orderGraph` 的 `BuildDependencies`、`PeelCyclicWriters` 步及 `computeOperands`、`operationOrder`、`collectNodeInputs`、`DependencyGraph::DependencyGraph`、`DependencyGraph::update`、`DependencyGraph::updateWriters`，同目录 `cones.cpp` 的 `isDelayedDisplay`、`stateDeclaration`。
- **归属与状态**　分图，已实现。依据节点归属和状态阶段决定约束边，不改变图运算数量或形态，不读画像。

### P-76 就绪写优先的 Compute 拓扑顺序

- **改什么／动作**　在合法依赖图上生成混排的 Compute 顺序。
- **条件与合法性检查／约束**　只有非空且入度为零的节点可初始入队，执行该节点的顺序位置才递减后继入度。压缩时若排序长度不同于非空节点数则报错。对应 F54 约束五、六、七。
- **依据与判据**　维护两个最小节点编号堆，写节点堆非空即取该堆最小，否则取其他堆最小。两堆均空即结束。
- **开关与默认**　定序时固定执行。
- **例子**　`N0:[d=bitAnd(a,b)]` 给 `N2:[write(f,e,d,q,order=0)]` 供数，`N1:[y=bitOr(c,d0)]` 与它们无边。起初 N0、N1 就绪，取 N0 后 N2 就绪，产出顺序 `[N0,N2,N1]`。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `computeOrder`、`orderGraph` 的 `ComputeTopologicalOrder` 步。
- **归属与状态**　分图，已实现。依据当前分区的依赖边，在多个合法序列之间决定扫描顺序，无运算复制或活动率输入。

### P-77 同标注写组按依赖和终止任务截断

- **改什么／动作**　扫描初始拓扑序，为每个 `f54.state.write-group` 暂存一个 Write 节点。后续兼容节点并入它，沿用其编号并更新 owner。达到期限或容量、下一同组节点的门或容量不兼容、组内成员已扫尽时发出待发节点。
- **条件与合法性检查／约束**　候选节点为 Write，全部成员均为带同一个整数标注的写口。合并还要求规范门相同。待发期限取旧期限、本次节点出边目标的最早位置及后续第一个含 `finish`、`stop` 或 `fatal` 系统任务的 Call 位置中的最小值，任务名可带一个 `$`。通往同一合格写组的状态边不计入期限。到达期限节点前发出待发组，后续按 P-78 定成员写序。对应 F54 约束一、三、五、六、七及 §2.7 的可观察效果。
- **依据与判据**　容量单位为写口数，默认上限 64。合并要求 `pending.size + next.size ≤ limit`，待发节点达到 `≥limit` 即发出，现有超限节点整节点保留。P-94 控制有效上限。
- **开关与默认**　写组标注由 P-131 提供。容量和无上限开关由 partition 调度传入，pass、F54 Python 及 Make 默认见 P-94。
- **例子**　`N0:[write(f,e,d0,q0,order=0)]`、`N2:[write(f,e,d1,q1,order=0)]` 有同一组标注，共用 fire `f` 和使能 `e`，`d0`、`d1` 与各自状态同宽。`N1:[d1=add(a,b)]` 为 N2 供数，容量至少 2 且无出边期限时，`[N0,N1,N2]` 变为 `[N1,N0+N2]`。若改由带返回值的 `dpicCall(f,c,b)` 为 N2 供数，且它之前有 `systemTask(f,c)`（`name="$finish"`），效果边使终止任务先于 DPI 调用。此时在终止任务前发 N0，N2 单独保留。调用的前两槽为 fire、调用使能，DPI 的 `b` 为数据实参。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `groupWrites`、`orderGraph` 的 `GroupAnnotatedWrites` 步，组标注由 `lib/transform/grhsim-simplify/passes.cpp` 的 `annotateWriteGroups` 产生。
- **归属与状态**　分图，已实现。根据写组标注、门、当前分区的期限和容量决定合并，不新增运算；标注自身的生成在阶段一。

### P-78 节点内先供数和读状态，再按写序执行

- **改什么／动作**　对每个节点的成员定序。普通成员依效果保持的操作拓扑顺序，写口排在普通成员之后，按 `writerOrder` 升序，再按原操作拓扑位置打破相同序号。
- **条件与合法性检查／约束**　写口无结果，原 SSA 拓扑由 P-75 建立。计算依赖环前剥离所新增的发布运算按该拓扑定位置，依赖环中剥离所新增的发布运算按图枚举顺序追加位置。后处理对每个 Write 节点稳定地把非写成员前移，各侧保留原相对顺序。对应 F54 约束一、五、六和 §2.5。
- **依据与判据**　普通成员键 `(false,0,原拓扑位置)`，写口键 `(true,writerOrder,原拓扑位置)`。
- **开关与默认**　定序时固定执行。
- **例子**　一节点最初列为 `[write(f,e1,d1,q,order=1), r=read(q), d0=add(r,x), write(f,e0,d0,q,order=0)]`。`f` 是同一个边沿门，`e0,e1` 是一位使能，`q`、`x`、`d1` 为等宽标量。两个写口的操作数依次为 fire、使能、新值，`q` 和 `order` 表示写口属性。排序后为 `[r,d0,write(f,e0,d0,q,order=0),write(f,e1,d1,q,order=1)]`。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `operationOrder`、`orderGraph` 的 `LegalizeAndOrder` 步、`optimizeOrderedGraph` 的 `RefreshOrderedGraph` 步。
- **归属与状态**　分图，已实现。按已有节点内成员和写序决定执行顺序，不增加运算，不读画像。

### P-79 将私有组合运算下沉到后续写节点

- **改什么／动作**　逆 Compute 顺序、逆源节点成员顺序，把组合节点中的 `Pure` 运算或状态读搬到全部使用者所在的同一个后续 Write 节点，按逆搬移顺序插在目标原有成员之前。清掉源节点的已搬成员，空节点随后按 P-96 移除。有搬移时重建边界。
- **条件与合法性检查／约束**　至少一个使用者，全部结果均非阶段可见且全部使用者有 Compute owner。目标只含纯运算、状态读和写口，带组标注的 Write 也可接收。源解码族整体跳过，组合节点的 `fixedPoint` 成员跳过。状态读的目标位置须 `≤` 该状态首个就地写节点的位置，无就地写者时上界为 `noNode`。对应 F54 约束二、三、六、七。
- **依据与判据**　目标当前权重 `< limit` 才能接收，每搬一运算目标加 1、源减 1。节点权重以成员数起算，解码族权重为 1，`fixedPoint` 权重为 `max(1,子图运算数)`，缺失 `bodyGraph` 所指子图时报错。上游按本次扫描更新后的 owner 重新检查共同使用节点。
- **开关与默认**　默认上限 64。容量和无上限开关由 partition 调度传入，pass、F54 Python 及 Make 默认见 P-94。
- **例子**　初始 `C:[r=read(q),t=add(r,x)]`、`W:[write(f,e,t,q,order=0)]`，`r,t` 无外部使用，W 是 q 首写。逆序先搬 t，后搬 r，得到 `W:[r=read(q),t=add(r,x),write(f,e,t,q,order=0)]`，C 清空。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `optimizeOrderedGraph` 中的 `SinkPrivateComputations` 步和 `sinkPrivateCalculation` 动作，同目录 `partition.cpp` 的 `buildBoundaries`。
- **归属与状态**　分图，已实现。不复制运算。收益和是否可做取决于使用者分区、写门和排序位置；它把运算移入门控写超节点。

### P-80 跨至多八个组合节点推迟兼容写

- **改什么／动作**　按 P-79 后的节点归属跳过空节点，暂存写节点和中间组合间隙。遇到能入组的下一写节点时先发出间隙，将待发写推迟到间隙之后，供 P-95 收缩。提交当前组时先发待发写，再发尚未跨过的间隙。写节点原相对顺序保留。
- **条件与合法性检查／约束**　写节点只含纯运算、状态读或无 `writeGroup` 标注的写口，入组要求同门且合计权重 `≤ limit`。可跨节点须为组合类别，成员通过 P-79 的纯度检查，解码族直接视为纯。调用、其他不兼容的节点或跨越上限结束当前组，下一写节点的门或容量不兼容时另起组。安全性依赖既定顺序，写节点无数据出边，跨过的组合节点也没有对被推迟状态的轮首读。对应 F54 约束二、三、五、六、七。
- **依据与判据**　纯组合间隙只在 `已跨过数 + 暂存间隙数 < 8` 时接收下一节点。上限为每组累计 8 个组合节点，兼容写可以跨过恰好 8 个，提交后计数清零。权重沿用 P-79 的搬移后权重。
- **开关与默认**　容量和无上限开关由 partition 调度传入，pass、F54 Python 及 Make 默认见 P-94。跨越上限 8 为常数。
- **例子**　初始 `[W0:[write(f,e0,d0,q0,order=0)], C:[d1=add(x,y)], W1:[write(f,e1,d1,q1,order=0)]]`，`d1` 也绑定输出端口，P-79 后仍在 C。两个写同门，`e0`、`e1` 为不同的一位使能，均无组标注。合计权重 2，容量至少 2，C 被移到 W0 之前，顺序为 `[C,W0,W1]`。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `optimizeOrderedGraph` 中的 `DelayCompatibleWrites` 步。
- **归属与状态**　分图，已实现。通过当前分区、门和大小决定组形态，不复制运算，不读画像。

### P-92 大超节点的函数分段

- **改什么／动作**　给一个 Compute 超节点的顺序体规划连续函数段。段间值放入调用者局部帧，同段临时值在段内声明，持久值沿用原存储。共享写守卫只求值一次，分段后各次受守卫的计算和写复用该结果。整个超节点仍由同一事件门和活动位调度，依次调用各段，已选择聚合的活动掩码和表通知在节点尾统一发布。
- **条件与合法性检查／约束**　解码族走专用路径。沿已定序成员和写守卫的顺序下放语句。按成员位置切开时，连续数组写至多扫到本段尾，遇到不同守卫或需单独发射的缓存准备等条件即截断。段局部变量按生成语句实际引用所在段归位，跨段引用改用 `frame.`。后续 `verifyShape` 要求段尾严格递增、首段非空且末段覆盖全部语句，有帧字段时必须有段。对应 F54 约束三、五、六、七（推断）。
- **依据与判据**　开关为真且原成员数严格大于 `maxFunctionOps` 才走分段路线。遍历到非零且整除上限的成员下标时尝试切段。共享守卫的私有生产者数达到上限（含等号）时，在采样守卫前尝试结束上一段，之后每处理满一批生产者再尝试切段。段尾以已生成语句数计，仅记录非空的新段尾。多于一个段尾或存在帧字段时保留段界，骨架按保留的段界生成调用。门槛按原成员计数，实际语句数随省略、缓存、守卫和数组写展开变化。
- **开关与默认**　直接 shape 的 `-segment-large-supernodes` 默认 0，直接 shape／skeleton 的 `-max-function-ops` 默认 64，须为正整数。F54 Python 缺省省略分段开关并传 64。Make 的 `F54_SEGMENT_LARGE_SUPERNODES` 默认空，`F54_MAX_FUNCTION_OPS` 默认 64。
- **例子**　开启分段并取 `maxFunctionOps=2`。设已定组合节点包含三个保留成员 `x=bitAnd(a,b), v=bitXor(x,c), y=bitOr(v,d)`，`a,b,c,d` 均为 8 位输入，`x,v` 各有局部结果槽，`y` 发布给外部。第一段计算 `x,v`，`v` 经帧传给第二段计算 `y`，`x` 留在第一段。两段共用原节点的唤醒。已有 ROB 计数模型 `ptmp/firrtl-ingest/F54/rob/r51/graph-count/model/grhsim_Rob_tu19.cpp` 中，同一个节点的两段调用如下。

  ```cpp
  F54Frame_853 frame;
  compute_node_853_segment_0(changed, f54_count_changed, frame);
  compute_node_853_segment_1(changed, f54_count_changed, frame);
  ```

- **代码位置**　`lib/transform/grhsim-emit/shape.cpp` 的 `buildShape`（含 `lowerWrites`）、`segmentValues`、`SegmentLocals::finish`、`appendPublications`，同目录 `skeleton.cpp` 的 `takeComputeBody`、`addCompute`、`verify.cpp::verifyShape`、`passes.cpp` 的 `makeEmitPass`、`applyOption`，`scripts/f54/emit.py` 的 `run_emit`。
- **归属与状态**　分图，待迁移至分图。当前按分区后的成员数及守卫布局在单函数和连续函数段之间选择。IR 运算数及副本数保持，生成代码可新增调用和帧访问。分段判定只用静态信息，动态开销随超节点的实际活动变化。与[发射规则表](emit-rules.md)共用 P-92。既定段界到 C++ 的映射见 E-13。

### P-94 解除写组和写节点容量上限

- **改什么／动作**　定序的两个容量入口均改用 `size_t` 最大值，分别用于标注写组及后处理。后处理的同一容量上限用于私有计算下沉、推迟无标注写和相邻无标注写收缩。
- **依据与判据**　`limit = unboundedWrites ? max(size_t) : capacityLimit()`。标注组以写口数计，后处理以节点成员权重计。显式 `-capacity` 须为正整数，`Schedule::capacityLimit()` 对读入的零容量回退到 `size_t` 最大值。
- **条件与合法性检查／约束**　P-77 的门、组标注、外部依赖、终止任务截止位置继续生效。P-79 的私有使用和读先于写、P-80 和 P-95 的门和副作用限制继续生效。对应 F54 约束二、三、五、六、七。
- **开关与默认**　partition pass 默认容量 64、`-unbounded-writes` 关，F54 Python 默认容量 64、`--unbounded-writes` 关，F54 Make 默认 `F54_CAPACITY=64`、`F54_UNBOUNDED_WRITES=0`，值为 1 才转发后者。order 读会话调度或图元数据 `f54.stage2.unbounded-writes`，元数据缺省为假。整机容量回退见开关清单。
- **例子**　设 `capacity=2`。三个节点各写一个不同的 8 位寄存器，`W_i=[registerWritePort(f,e,d_i)]`，目标为 `q_i`、`writerOrder=0`，共用门 `f`、一位使能 `e` 和同一 `writeGroup` 标注，三者之间无依赖和终止任务。默认合成一个二写组和一个单写组，开启后得到一个三写组。
- **代码位置**　`lib/transform/grhsim-partition/passes.cpp` 的 `makePartitionPass`、`StagePass::run`，同目录 `checkpoint.cpp` 的 `publishSchedule`、`readSchedule`、`order.cpp` 的 `groupWrites`、`optimizeOrderedGraph`，`include/transform/grhsim-partition/partition.hpp` 的 `Schedule::capacityLimit`。
- **归属与状态**　分图，已实现。分区的写组和节点容量成为可选的结构决定。运算数与副本数保持，判据取静态结构。

### P-95 收缩相邻的无标注同门写节点

- **改什么／动作**　沿 P-80 得到的顺序，把兼容的相邻写节点并入前一个节点，随后把其内部非写成员稳定移动到写口之前。
- **依据与判据**　两节点事件门相同，累计权重 `w≤limit && nextWeight≤limit-w` 才追加。默认 `limit=64`，P-94 可放宽。权重沿 P-79，成功后累计权重并继续扫描。
- **条件与合法性检查／约束**　双方均为 Write 节点，成员只含纯运算、状态读和写口，所有写口均无 `writeGroup` 标注。两个已有成员序列顺接，再稳定地分出读与写；沿用原合法顺序保证读先于写（推断），对应 F54 约束二、三、五、六、七。
- **开关与默认**　order 中固定运行。容量和无上限开关由 partition 调度传入，pass、F54 Python 及 Make 默认见 P-94。
- **例子**　已定序的 `W0:[r=registerReadPort() 读 q1, registerWritePort(f,e0,r) 写 q0]`、`W1:[registerWritePort(f,e1,b) 写 q1]` 连续，`f` 为同一门，`e0,e1` 为不同的一位使能，`r,b` 为同宽数据。各写口 `writerOrder=0`，均无组标注，容量至少 3。收缩为 `[r=registerReadPort(), registerWritePort(f,e0,r) 写 q0, registerWritePort(f,e1,b) 写 q1]`，`r` 在对 `q1` 的写之前取得轮首值。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `optimizeOrderedGraph` 中的 `ContractAdjacentWrites` 步和 `mergeAdjacentWrites` 动作。
- **归属与状态**　分图，已实现。根据当前顺序、写口门和容量选择合组，涉及分区及门控活动，不读画像，无新增运算或副本。

### P-96 压缩空节点并重建读写者调度

- **改什么／动作**　P-77 有合并时按原写口的当前 owner 重建就地状态写者列表。副本目标取副本运算的当前 owner。首轮按原节点编号压缩空节点，重映射 Compute 顺序、状态读者／写者及副本目标。P-95 后按最终 Compute 顺序压实编号，重建状态读者、映射去重写者及副本目标。传值边界见 P-41。
- **条件与合法性检查／约束**　初次压缩的非空节点数须与 Compute 顺序长度相等。后处理的读者按状态读取实际所在节点重建，写者按压缩映射更新。NBA 写口列表以运算身份保存。对应 F54 约束六、七及 §2.4。
- **依据与判据**　第一次压缩保留非空节点的编号相对次序，第二次令 `schedule.compute=[0,1,…]`。每节点对同一状态的多次读只记一项，同一状态的多个写节点并到一起也只记一项。
- **开关与默认**　定序时固定执行。
- **例子**　N1 为空，N0 为 `[r=read(q),d=bitNot(r)]`，N2 为 `[write(f,e,d,q,order=0)]`。初始 Compute `[N0,N2]`、`q:{readers=[0],writers=[2]}`，首轮压缩后变为 `[N0,N1]`、`q:{readers=[0],writers=[1]}`。若后处理又把两步私有计算搬入写节点，则只余 `N0:[r=read(q),d=bitNot(r),write(f,e,d,q,order=0)]`、`q:{readers=[0],writers=[0]}`。
- **代码位置**　`lib/transform/grhsim-partition/order.cpp` 的 `orderGraph` 的 `GroupAnnotatedWrites`、`LegalizeAndOrder` 步、`groupWrites`、`optimizeOrderedGraph` 的 `RefreshOrderedGraph` 步、`DependencyGraph::takeAccess`、`Owners::at`。
- **归属与状态**　分图，已实现。把既定分区落实到调度及状态激活关系，无运算增加和画像输入。

### P-97 私有移动后重建组合节点顺序和指纹

- **改什么／动作**　完成私有移动扫描后，按原 Compute 单位顺序把操作重新填入当前 owner，重建跨组合节点的数据边并拓扑排序。非 legacy 或 legacy 固定代价非零时，先清零节点指纹，再把各组合成员的原指纹逐位并入新 owner。
- **依据与判据**　`rebuildSources = mode != legacy || fixedCost != 0`。组合内部依赖去掉，来自同一外部组合生产者的多条操作数边各自计入入度，拓扑遍历逐条减去。多个节点就绪时优先最小的原节点编号。
- **条件与合法性检查／约束**　只要求排入全部非空组合节点。可排节点数与存活节点数不符时报组合分图有环，对应 F54 约束六、七。
- **开关与默认**　重排固定运行。默认 `legacy` 且 `fixedCost=0` 时沿用初始节点指纹。pass、F54 Python、Make 的模式及固定代价入口见开关清单。
- **例子**　当前 owner 映射经 P-37 从 `A:[v=bitNot(a)] B:[u=bitAnd(v,b)] C:[t=bitXor(u,c)]` 变为 `A:v`、`C:u,t`，所有数据为等宽整数，`v` 和 `t` 还绑定输出端口。重填后得 `A:[v] C:[u,t]`，B 为空，边 A→C 对应 `v`。走指纹重建时，C 的指纹为 `u`、`t` 两个成员原指纹的逐位并集。
- **代码位置**　`lib/transform/grhsim-partition/partition.cpp` 的 `partitionGraph` 中的 `RebuildCombinational` 步、`includeSources`，同目录 `passes.cpp` 的 `makePartitionPass`、`StagePass::run`。
- **归属与状态**　分图，已实现。恢复变更后分区的依赖顺序和候选使用的指纹。运算数保持，使用静态来源；节点顺序及指纹取决于当前分区。

### P-100 校验同状态同门的写口共组

- **改什么／动作**　读取分区，发现违规即登记诊断。
- **条件与合法性检查／约束**　对有 Compute owner 的写口，按状态和规范门（含空门）记录首口，其余同组写口须具有同一 owner。NBA 见 P-105。对应 F54 约束一。
- **依据与判据**　比较两个写口的状态身份、门向量和 owner，不读画像。
- **开关与默认**　verify 固定检查。
- **例子**　`N0:[write(f,e0,d0,q,order=0)]`、`N1:[write(f,e1,d1,q,order=1)]`，各写的操作数为 fire、使能、数据，目标 q 和写序为属性。相同 fire 门且 owner 不同产生 clause 1 诊断；两个写口同属 N0 时通过本项。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`checkSameStateGate`，同目录 `cones.cpp` 的 `stateDeclaration`、`eventGate`（P-01）。
- **归属与状态**　分图，已实现。校验分图决定的写口共组关系。

### P-101 校验门控节点的成员和出边

- **改什么／动作**　读取节点成员和图使用关系，发现违规即登记诊断。
- **条件与合法性检查／约束**　含写节点不得有值出边。含写或首个写口／调用的规范门非空时，其余成员须为 `Pure` 或 `ReadState`。每个写口和调用的规范门须与首门及节点门相同。调用指系统任务和 DPI 调用。任一无结果调用禁止本节点的全部值出边。有结果调用禁止同节点含写，且出边仅可为调用结果。出边包括输出、inout 的 out 或 oe、不同或无 Compute owner 的使用、Event／Output 列表成员的使用，以及延迟显示从下标 2 起的实参使用。对应 F54 约束二、三、四。
- **依据与判据**　通过效果分类、门向量和出边谓词逐成员检查，无阈值。
- **开关与默认**　verify 固定检查。
- **例子**　`N:[x=add(a,b),write(f,en,x,q,order=0)]`，写口的 fire 为 `f`、使能为 `en`、数据为 `x`，目标和写序是属性。若端口 `out=x` 则报 clause 2。把 `add(a,b)` 移到先执行的组合节点后，N 满足本项写约束。若 N 再含 `r=dpicCall(f2,c,arg)`（fire、条件、实参，`eventDriven=true`），与 `f` 不同的 `f2` 门触发 clause 3，有结果调用 `r` 与写同处触发 clause 4。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`Facts::leaves`、`checkNodeEffects`，同目录 `cones.cpp` 的 `isWrite`、`isCall`、`eventGate`、`isDelayedDisplay`。
- **归属与状态**　分图，已实现。校验分图决定的节点成员、门控和边界。

### P-102 校验同状态的写序与事件门交错

- **改什么／动作**　核对状态写口的阶段与顺序，登记诊断。
- **条件与合法性检查／约束**　对各状态的全部写口按 `writerOrder` 升序重算规范门序列（属性缺失在此按 `-1` 收集）。若同门重复于不相邻段，要求首条状态调度行存在且 NBA 列表非空，随后跳过该状态的 Compute 写序比较。否则检查每对相邻写口，两个都有 Compute owner 时前一口须严格先于后一口。NBA 列表的完整性见 P-105。对应 F54 约束五。
- **依据与判据**　先比较各门连续段是否重复，再比较执行序坐标 `(Compute 位置, 成员位置)`。
- **开关与默认**　verify 固定检查。
- **例子**　同写 q 的 `write(fA,e0,d0,q,order=0)`、`write(fB,e1,d1,q,order=1)` 分属两节点，写口依次取 fire、使能、数据，目标和写序是属性。若 Compute 先执行写序 1，再执行写序 0，则报 clause 5。再加入 `write(fA,e2,d2,q,order=2)` 得到交错门 A、B、A，空 NBA 列表触发同一条款，合法的 NBA 列表依次记录三个写口。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`Facts::precedes`、`checkWriterOrder`，同目录 `cones.cpp` 的 `stateDeclaration`、`eventGate`（P-01）。
- **归属与状态**　分图，已实现。校验定序和 NBA 剥离结果。

### P-103 校验数据、状态读和效果先后

- **改什么／动作**　从图操作数和效果重建先后要求，与现有顺序对照并登记诊断。
- **条件与合法性检查／约束**　对有节点 owner 的消费者，逐操作数检查有定义的值，跳过延迟显示从下标 2 起的实参。若生产者有节点 owner，须严格先于消费者。生产者归 Output 锥时报错。对有就地写的状态，每个读者节点收集的首条读（按图操作遍历顺序）须先于该状态按执行位置最早的写。同节点内任何写之后出现状态读也报错。把 `orderedEffects` 过滤到有节点 owner 的外部效果后，相邻项须按其顺序严格执行。对应 F54 约束六及 §2.5。
- **依据与判据**　按 `(Compute 位置, 成员位置)` 字典序严格递增。未列入 Compute 的节点位置取 `noNode`，重复访问时取最后位置。这两类异常由 P-104 另外诊断。
- **开关与默认**　verify 固定检查。
- **例子**　`A:[r=read(q),d=add(r,x)]`、`B:[write(f,en,d,q,order=0)]`。读操作用状态属性指向 q，写口依次取 fire、使能、数据，目标和写序是属性。顺序 `[B,A]` 同时违反 B 的数据依赖和 q 的读先于写。`[A,B]` 满足这两项。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`Facts::precedes`、`checkDependencies`，同目录 `order.cpp` 的 `orderedEffects`、`operationOrder`、`computeOperands`，`cones.cpp` 的 `isRead`、`isWrite`、`stateDeclaration`、`isDelayedDisplay`。
- **归属与状态**　分图，已实现。校验定序决定的数据、状态读和外部效果顺序。

### P-104 校验执行归属、节点类别与事件门

- **改什么／动作**　核对节点及每个操作的出现次数、节点类别和门，登记诊断。
- **条件与合法性检查／约束**　Compute 不得引用越界节点。每个节点须非空且恰好被 Compute 访问一次，成员都须在图中。Compute 锥操作在节点与 NBA 合计出现一次，其他锥为零次。缺失锥标注时本项按 Compute 计数，由 P-107 报归属缺失。节点含写时为 Write，其次含调用时为 Call，其余为 Combinational。所有写口和调用须给出同一规范门，无写口和调用时取空门，节点的门须与之匹配。对应 F54 约束三、七。
- **依据与判据**　访问次数/归属次数比较 0 或 1，门与图操作的规范门等值比较。
- **开关与默认**　verify 固定检查。
- **例子**　`N0:[d=add(a,b)]`、`N1:[write(f,en,d,q,order=0)]`，写口依次取 fire、使能、数据，目标和写序是属性。Compute 顺序 `[N0,N1,N1]` 或 N1 标成 Combinational 均报 clause 7。顺序 `[N0,N1]` 且 N1 标 Write 并带 `f` 的规范门时满足本项。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`checkOwnership`、`verifySchedule`、`checkNodeEffects`，同目录 `cones.cpp` 的 `isWrite`、`isCall`、`eventGate`（P-01）。
- **归属与状态**　分图，已实现。校验分图决定的执行归属、节点类别和门。

### P-105 校验 NBA 状态与组合发布

- **改什么／动作**　核对 NBA 列表和操作数生产者，登记诊断。
- **条件与合法性检查／约束**　状态行通过 P-106 的身份与行数检查后，非空 NBA 列表须与该状态全部写口按 `writerOrder` 升序所得列表完全相同。每个成员须在图中、写向该状态且无 Compute 节点 owner。锁存器写口从下标 0 起，其余写口跳过下标 0 的 fire，从下标 1 起逐操作数检查定义所属节点为 Combinational。边界记录另见 P-109。对应 F54 约束五、七及 §2.6。
- **依据与判据**　逐操作比对写口序列、状态和 owner 类别。
- **开关与默认**　verify 固定检查。
- **例子**　`NBA(q)=[write(f,e,d,q,order=0)]` 中，`f` 是 Event 的 fire，`d=add(a,b)` 是组合 Compute 的数据，`e` 是输入使能，目标 q 和写序为属性。该 NBA 记录报缺组合发布。加入组合节点 `e'=assign(e)` 并重接 `write(f,e',d,q,order=0)` 后满足本项。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`checkNbaAndActivation`，同目录 `cones.cpp` 的 `isWrite`、`stateDeclaration`。
- **归属与状态**　分图，已实现。校验分图决定的 NBA 归属和组合发布。

### P-106 校验状态唤醒集合与方向

- **改什么／动作**　按真实节点成员统计读写者，再核对状态调度表，登记诊断。
- **条件与合法性检查／约束**　图中的每个寄存器或锁存器声明恰有一行。行目标、写口目标及有节点 owner 的状态读所指状态也须是此类声明。行数或声明身份有误时跳过该状态的集合、方向及 NBA 检查。记录的读者／写者须分别等于实际有节点 owner 的读写节点集合，且各自无重复。对于已排入 Compute 的读者，若至少一个就地写者已排入 Compute，则读者不得晚于最早的已排写者。同节点成员顺序见 P-103。对应 F54 §2.4、约束六、七和性质 P2、P4。
- **依据与判据**　比较去重集合及 `读者 Compute 位置 ≤ 最早写者 Compute 位置`。
- **开关与默认**　verify 固定检查。
- **例子**　`N0:[r=read(q),t=bitNot(r)]`，`N1:[write(f,en,t,q,order=0)]`，Compute `[N0,N1]`。读用状态属性指向 q，写口依次取 fire、使能、数据，目标和写序是属性。q 的状态行若为 `readers={},writers={1}` 则报缺读者，修正为 `readers={0},writers={1}` 后通过。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`checkNbaAndActivation`，同目录 `cones.cpp` 的 `isRead`、`isWrite`、`stateDeclaration`。
- **归属与状态**　分图，已实现。校验定序决定的状态唤醒集合和方向。

### P-107 校验各阶段锥和可见值

- **改什么／动作**　核对 Event、Output、Compute 和声明的归属，重算 Event／Output 所需的 Compute 可见值，登记诊断。
- **条件与合法性检查／约束**　锥归属表须覆盖且只引用图操作，`Declaration` 须与声明身份相符，标为 Event／Output 的操作须出现在对应列表。两份列表各自检查成员存在且只出现一次，共享成员的归属见 P-03。成员效果须为 `Pure` 或 `ReadState`，Event 另允许 `edgeDetect`。所有 `edgeDetect` 及非空规范门对应的 fire 生产者均须归 Event 并列在其中。活动驱动输出时 Output 列表须为空。对应 F54 约束二、四、六、七及 §2.1。
- **依据与判据**　对 Event／Output 列表成员的操作数、输出与 inout 的 out／oe，以及延迟显示自下标 2 起的实参，检查值定义。无定义的值直接通过，同列表的定义须先于消费者，Output 可取 Event 或 Compute 值，Event 列表外只允许来自 Compute 外部效果的 held 值。上述用途读到的 Compute 值须全部且唯一地列为 visible。
- **开关与默认**　verify 固定检查。活动驱动输出读取 cones 保存在调度里的模式，cones 参数默认 0，F54 Python 驱动缺省为 1，Make 的 `F54_ACTIVITY_DRIVEN_OUTPUTS` 默认空。见 P-02 和开关清单。
- **例子**　活动驱动输出的 `N0:[x=bitAnd(a,b)]`、`out=x`。期望 `Output=[]`、`visible={x}`；`visible=[]` 报缺 x，`visible={x,x}` 报重复。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`checkCones`，同目录 `cones.cpp` 的 `isDeclaration`、`isEvent`、`eventGate`（P-01）、`isDelayedDisplay`。
- **归属与状态**　分图，已实现。校验分图决定的执行阶段、锥内顺序及可见值。

### P-108 校验副本及目标归属

- **改什么／动作**　逐副本核对图操作、效果及目标节点记录，登记诊断。
- **条件与合法性检查／约束**　原件与副本均须在图中，副本须不同于原件且只在副本表出现一次，目标节点存在，副本的实际 owner 须等于目标。原件效果为 `Pure` 或 `ReadState`，副本的操作种类与效果须和原件相同。复制动作的操作数替换见 P-70、P-71。对应 F54 §5.1 复制条款及约束七。
- **依据与判据**　按操作身份、节点身份、种类和效果枚举值比较。
- **开关与默认**　verify 固定检查，副本表可为空。
- **例子**　`N0:[v=bitAnd(a,b)]`、`N1:[w=bitAnd(a,b),t=bitXor(w,c)]`。副本行 `(bitAnd→v,bitAnd→w,destination=N1)` 通过；把目标列改成 N0 报错。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`checkCopies`。
- **归属与状态**　分图，已实现。校验分图决定的副本及其节点归属。

### P-109 校验传值边界及唤醒方向

- **改什么／动作**　从图重新推导每值对应的跨节点与阶段使用，与边界表比对并登记诊断。
- **条件与合法性检查／约束**　每个边界行的值须存在且唯一。值有不同于生产者的 Compute 消费节点、被 NBA 使用，或有 Compute 生产者且被 Event／Output 使用时，须恰有一行，其余值无行。输入等无 Compute 生产节点的值也可有行，生产者为 `noNode`。对应 F54 §2.4、约束二、六及性质 P2。
- **依据与判据**　记录须匹配实际生产节点、无重复的消费节点集合和三个阶段标志。Event／Output 图用户按各阶段列表识别，输出及 inout 的 out／oe 也置 Output，NBA 按用户的 NBA 归属识别。延迟显示从下标 2 起的用途置 Output，跳过 Compute 消费者收集。记录匹配且两节点均已排入 Compute 时，检查生产者严格先于每个消费者。漏排由 P-104 检查。
- **开关与默认**　verify 固定检查。
- **例子**　`N0:[x=bitAnd(a,b)]`、`N1:[y=bitXor(x,c)]`、`out=x`，顺序 `[N0,N1]`。正确边界 x 的 producer=N0、consumers={N1}、output=true、event=false、nba=false。漏记 N1 或填入 N1 两次均报错。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`checkBoundaries`，同目录 `cones.cpp` 的 `isDelayedDisplay`。构造见 P-41。
- **归属与状态**　分图，已实现。校验分图决定的边界和唤醒方向。

### P-110 校验解码族及对应节点

- **改什么／动作**　核对解码族调度与阶段一标注，登记诊断。
- **条件与合法性检查／约束**　节点的解码族索引须在调度列表范围内，每个索引恰有一个无门组合节点。按首行比较操作定位阶段一原族，输入、按常量升序的比较行（常量、操作、结果）须完全匹配。节点成员数须等于行数，各行比较须在该节点且在节点与 NBA 合计只出现一次。上游标注依 P-120 读取，每族至少 8 行，读取异常纳入诊断。P-34 决定哪些标注进入调度。对应 F54 约束三、七。
- **依据与判据**　索引、节点类别、门、族记录和行成员数逐项匹配，使用次数须为 1。
- **开关与默认**　verify 固定检查，调度中的解码族列表可为空。
- **例子**　已标注解码族以无符号 8 位 `x` 为输入，行 `z_k=eq(x,c_k)` 的第二个操作数 `c_k` 分别为同宽常量 0…7。若该族记录的节点仅含 `z_0…z_6`，报丢失族成员。节点含全部八个比较且无门时通过本项。
- **代码位置**　`lib/transform/grhsim-partition/verify.cpp` 的 `Facts::Facts`、`verifySchedule`，`lib/transform/grhsim-simplify/eliminate.cpp` 的 `readDecodeFamilies`、`decodeCandidate`，`include/transform/grhsim-simplify/simplify.hpp` 的 `DecodeRow`、`DecodeFamily`、`minDecodeRows`。
- **归属与状态**　分图，已实现。校验分图所选解码族及其原子节点。

### P-132 单置带外部效果的组合运算

- **改什么与动作**　为归类为组合且效果为 `External` 的 Compute 单元单独建立无门组合超节点。该节点不可移动，也不参与同源、私有并入或代价合并。
- **依据与判据**　写口与系统任务／DPI 调用分别按 P-35、P-36 分配。其余单元按组合处理，`operationEffect == OpEffect::External` 时置外部效果标志，采用 P-30 的独占效果区间和空指纹。以其结果为操作数的普通组合单元按该值身份计唤醒源。
- **条件及合法性检查**　运算须有 Compute 单位。系统函数的 `sample`、`external` 效果都满足该条件。效果先后由 P-75、P-103 处理。对应 F54 约束四、六（推断）。
- **开关与默认**　四种分图模式均生效，无独立开关。P-32 的不限容量仅作用于同源容量检查。
- **例子**　`r=grhsim.systemFunction(){name=random,effect=sample,sampleId="grhsim.sample/r",sampleScope=eval}` 无操作数，结果是 32 位有符号值。`z=bitXor(r,b)` 用同型输入 `b`，在活动驱动输出开启时接输出端口。得到独占的无门组合节点 `[r]` 和读取其边界结果的组合节点 `[z]`。
- **代码位置与状态**　`lib/transform/grhsim-partition/partition.cpp::partitionGraph`（`InitialCombinational` 的准备与单置、`registerNode`、`sameSourceMerge` 的外部效果检查），同目录 `cones.cpp` 的 `isCall`、`isWrite`、`classifyCones`，`lib/dialect/grhsim/ops.cpp` 的 `functionEffect`、`SystemFunctionDefinition::effectFor`。已实现。
- **归属判定**　分图。按运算效果选择超节点成员边界。

## 分图结构统计

`grhsim-partition-stats` 读取定序后的调度。边数 `e` 按有超节点生产者的边界值逐个累计不同 Compute 消费节点数。组合节点 A 计算 `v=bitXor(a,b)`，节点 B 和 C 分别计算 `y=bitAnd(v,c)` 和 `z=bitOr(v,d)` 时，`v` 贡献 2 条边。直连 `v` 的输出只记录为边界用途。

`writeStats` 以版本 `f54-m2-r02-v1` 写入 `model.json`，记录容量、复制预算比例 `epsilon`、节点类别、按成员数分桶的直方图、NBA 状态、已有节点生产者的边界值数，以及有登记时的解码族与比较数。`write_groups` 对同标注且含多个写口的节点按组号去重，`grouped_writes` 统计这些节点的写口数。`singleton_group_writes` 统计仅有一个带标注写口的节点。`mixed_group_writes` 统计标记混杂或部分有标记的节点中带标注的写口。`nba_group_writes` 统计带标注的 NBA 写口。启用复制统计时，记录复制前后的节点、边和发布值数，以及新增运算、移除节点、吸收的消费者和估算暂存字节。实现见 `lib/transform/grhsim-partition/partition.cpp` 的 `collectStats`、同目录 `passes.cpp` 的 `StagePass::run` 和 `writeStats`。

## 调度在 pass 之间的保存

- `StagePass::run` 只接受已有阶段一导入标记且 `grhsim.model=event-staged` 的图。显式 `-top` 优先，其次用单图图核、唯一顶层图、唯一图。找不到顶层或有歧义时报错。内存模式下，`cones` 清理旧元数据和会话条目，建立 `SessionSchedule`。后续 pass 按会话键找到同设计实例、同图 ID、同设计修订的调度。`stats` 保留验证标记，其他后续 pass 在开始时清除标记，`verify` 成功后重新设置。文件／元数据模式直接读图上此前发布的调度。
- `publishSchedule` 把容量、锥归属、单运算单位、节点成员和门、Compute 顺序、状态读写及 NBA、边界和副本编码为版本 1 的 `f54.stage2.schedule`。操作和值使用从 1 起的图内序列化编号，节点从 0 起编号，`-1` 表示无节点。额外记录复制预算比例、可选的复制统计与解码族，两个布尔选项活动驱动输出、无上限写仅为真时存储。分图模式、同源无上限及三项分图代价只用于初始分图，留在会话调度中。
- `readSchedule` 核对版本、列表长度、图内操作和值引用、枚举取值、边界位掩码 `0..7` 及尾部数据。节点引用的通用读取只拒绝小于 `-1` 的值，节点有效范围由相应消费者检查。解码族另检查 owner 范围和唯一性、组合节点无事件门、成员数与行数相等、至少 8 行且常量严格递增。复制统计存在时要求 10 项非负计数，旧检查点的 `f54.stage2.duplicate-costs` 允许直接跳过。verify 通过并收到 `-checkpoint` 时保存阶段边界 JSON，内存路径先发布调度元数据再写文件。
- 代码位置在 `lib/transform/grhsim-partition/checkpoint.cpp` 的 `publishSchedule`、`readSchedule`、`Reader`、`LocalIds`，`lib/transform/grhsim-partition/passes.cpp` 的 `StagePass::run`、`StagePass::selectGraph`，以及 `include/transform/grhsim-partition/partition.hpp` 的 `Schedule`、`SessionSchedule::matches`、`scheduleSessionKey`。

## Pass 清单

| Pass | 实现文件（相对 `wolvrix/`） | 当前职责 | 规则 | F55 §9.2 去向 |
| --- | --- | --- | --- | --- |
| `grhsim-partition-cones` | `lib/transform/grhsim-partition/cones.cpp` | 选择 Event、Output、Compute 执行域，保留跨相位可见性 | P-01～P-04 | 分图 |
| `grhsim-partition-coarsen` | `lib/transform/grhsim-partition/partition.cpp`、`order.cpp`（同目录） | 为每个 Compute 操作建立单运算单位，继承带效果依赖的顺序 | P-05 | 分图 |
| `grhsim-partition-partition` | `lib/transform/grhsim-partition/partition.cpp`、`cones.cpp`（同目录） | 选择组合超节点并为写口和调用建节点 | P-01、P-30～P-40、P-42～P-44、P-94、P-97、P-132 | 分图 |
| `grhsim-partition-duplicate` | `lib/transform/grhsim-partition/duplicate.cpp`、`partition.cpp`（同目录） | 有预算时复制或吸收小的组合节点，复用边界构造做统计 | P-41、P-70～P-71 | 分图 |
| `grhsim-partition-order` | `lib/transform/grhsim-partition/order.cpp`、`partition.cpp`（同目录） | 处理 NBA、确定顺序、整理写组和私有计算、构造边界 | P-01、P-41、P-72～P-80、P-94～P-96 | 分图 |
| `grhsim-partition-verify` | `lib/transform/grhsim-partition/verify.cpp`、`passes.cpp`、`checkpoint.cpp`（同目录） | 独立核对调度并可写 GRH 检查点 | P-100～P-110 | 分图 |
| `grhsim-partition-stats` | `lib/transform/grhsim-partition/partition.cpp`、`passes.cpp`（同目录） | 输出边、超节点和复制的结构统计 | 见「分图结构统计」 | 分图 |
| `grhsim-partition-local` | `lib/transform/grhsim-partition/passes.cpp` 的 `StagePass::runLocal`，`lib/transform/grhsim-partition/local.cpp` 的 `localAgenda`、`buildLocalPlan`，`include/transform/grhsim-partition/local.hpp` | 在已定序的 Compute 超节点内调用化简规则集，规划重复状态读、聚合读写及局部缓存，提供 `LocalPlan` | P-61～P-65，调用 S-61～S-70 | 分图 |

七个阶段二 pass 见 `lib/transform/pass_factory.cpp` 的 `availableTransformPasses`。它们经同文件的 `makePass` 和 `lib/transform/grhsim-partition/passes.cpp` 的 `makePartitionPass`、`StagePass::run` 分派。局部计划步按 F55 §8.4 在分图中调用化简规则库。P-92 由 `grhsim-emit-shape` 选择段界，由 `grhsim-emit-skeleton` 消费段界。按 §4.2 的结构决定条款，分段规划归分图。按既定段界发射 C++ 对应 E-13。

## 开关清单

每行登记一个控制项。同一控制项的 pass、脚本和 Make 入口写在同行。阶段二 pass 本身从参数读开关，表中 Make 变量或环境变量通过外围入口生效。命令行名采用 `脚本/入口` 下定义的长选项。

| Pass／参数 | 命令行与 Make／环境入口 | 默认、作用与规则 |
| --- | --- | --- |
| 通用 `-top=NAME` | `partition.py`、`emit.py run --top`，整机脚本的 `top` 位置参数，`F54_TOP` | pass 依「调度在 pass 之间的保存」选图，F54 Python 省略时从会话推导，独立 Make 缺省空，整机入口显式传顶层。 |
| 通用 `-threads=N` | `partition.py`、`emit.py`、`reference.py --threads`，整机 `--flatten-threads`，`F54_THREADS`、`XS_FIRRTL_FLATTEN_THREADS` | pass 默认 1，F54 脚本及 `F54_THREADS` 默认 4，整机参数缺省或取 0 时此流程用 4。只控制并行准备及检查，`parallelFor` 限为 `min(N, 任务数)`。粗化和结构统计串行执行。 |
| 通用 `-in-memory` | `run_partition(in_memory=…)` | pass 默认关，脚本默认开，`scripts/f54/medium.py` 中阶段二单独重放调用明确传假。作用于所有阶段二规则的调度存取。 |
| cones `-activity-driven-outputs=0/1` | `partition.py run`、`emit.py --activity-driven-outputs`，整机 `--event-staged-activity-driven-outputs`，`F54_ACTIVITY_DRIVEN_OUTPUTS` | pass 默认 0，F54 Python 缺省传 1，Make 变量默认空。F54 阶段三和专用整机包装转发非空值。切换输出与延迟实参的根，见 P-02～P-04、P-41、P-107。 |
| partition `-capacity=N` | `partition.py`、`emit.py`、`reference.py --capacity`，整机 `--max-supernode-nodes`，`F54_CAPACITY` | 直接 pass 取 `1…INT64_MAX`，pass／F54 Python／`F54_CAPACITY` 默认 64。整机脚本省略时取 64，显式值须为 `1…2147483647`。根 Make 的 `xs_firrtl_grhsim` staged 路径优先传 `F54_CAPACITY`，该变量为空时借用 `XS_GRHSIM_MAX_SUPERNODE_NODES`（默认 35）。调度检查点的容量为 0 时，`Schedule::capacityLimit` 取 `size_t` 上限。限制组合合并、复制和后续写节点合并，见 P-31～P-33、P-37～P-44、P-70～P-71、P-77、P-79～P-80、P-94～P-95。 |
| partition `-partition-mode=MODE` | `partition.py`、`emit.py`、`reference.py --partition-mode`，整机 `--event-staged-partition-mode`，`F54_PARTITION_MODE` | pass 默认 `legacy`，F54 Python 与整机入口默认 `None`，Make 默认空。后两层缺省时省略转发。其他可选值为 `equal`、`adjacent`、`graph`。决定后续合并路线与代价缺省值，见 P-38～P-40、P-42～P-44、P-97。 |
| partition `-partition-profile=PATH` | `partition.py`、`emit.py`、`reference.py --partition-profile`，整机 `--event-staged-partition-profile`，`F54_PARTITION_PROFILE` | pass 默认空，F54 Python 与整机入口默认 `None`，Make 默认空。提供画像只允许 `adjacent` 或 `graph`，见 P-39、P-40、P-42。 |
| partition `-unbounded-same-source` | `partition.py`、`emit.py`、`reference.py --unbounded-same-source`，整机 `--event-staged-unbounded-same-source`，`F54_UNBOUNDED_SAME_SOURCE` | pass、F54 Python 与整机入口默认关，Make 默认 `0`，为 `1` 时转发。放宽初始同源合并的容量，见 P-31、P-32。 |
| partition `-unbounded-writes` | `partition.py`、`emit.py`、`reference.py --unbounded-writes`，整机 `--event-staged-unbounded-writes`，`F54_UNBOUNDED_WRITES` | 默认关，Make 仅值 1 时传出。以分图调度标志传至定序，放宽写组和写节点容量，包括私有计算下沉的容量判据，见 P-77、P-79～P-80、P-94～P-95。 |
| partition、duplicate 各自 `-boundary-cost=N` | 分图侧 `partition.py`、`emit.py`、`reference.py --boundary-cost`，整机 `--event-staged-boundary-cost`，`F54_BOUNDARY_COST` | 取 `1…INT64_MAX`。partition 在 legacy 缺省 4，其余模式解析缺省 8。duplicate 独立缺省 4。Python 缺省 `None`，Make 默认空，外围传参作用于 partition。用于 P-38～P-40、P-42、P-70～P-71。 |
| partition、duplicate 各自 `-fixed-cost=N` | 分图侧 `partition.py`、`emit.py`、`reference.py --fixed-cost`，整机 `--event-staged-fixed-cost`，`F54_FIXED_COST`（香山专用／ROB） | 取 `0…INT64_MAX`。partition 在 legacy 缺省 0，其余模式解析缺省 40。duplicate 独立缺省 4。F54 Python 和香山专用／ROB Make 变量默认 0。Python 只向 partition 转发非零值。用于 P-38～P-40、P-42、P-44、P-70～P-71。 |
| partition、duplicate 各自 `-wake-cost=N` | 直接 pass 参数，F54 Python 和 Make 无相应入口 | 两者默认 1。上限同为 `INT64_MAX`，partition 最小 1，duplicate 最小 0。量化陪跑或新唤醒，见 P-38～P-40、P-42、P-70～P-71。 |
| duplicate `-epsilon=X` | `partition.py run`、`emit.py`、`reference.py --duplicate-epsilon`，整机 `--event-staged-duplicate-epsilon`，`F54_DUPLICATE_EPSILON`（整机／ROB） | 有限数 `[0,1]`，pass 默认 0，Make 变量缺省未赋值，外围缺省不传。LogPerfEndpoint 入口显式传 0。给出复制预算占复制前运算活动率总和的比例，见 P-70、P-71。 |
| duplicate `-max-members=N` | 直接 pass 参数 | 正整数，默认 4，限制候选生产者操作数目，见 P-70、P-71。 |
| duplicate `-decisions-output=PATH` | `partition.py run --duplicate-decisions` | 默认空。脚本开关默认关，开启写 `duplicate-decisions.csv`；复制关闭时仍可取相同前后统计，见 P-70、P-71。 |
| verify `-checkpoint=PATH` | `run_partition(checkpoint=…)`、`emit.py run --no-checkpoints`、`F54_STAGE3_CHECKPOINTS`、整机 `--[no-]store-grh-checkpoints` | pass 路径默认空，F54 Python 默认写 `stage2.json`，独立阶段三 Make 的 `F54_STAGE3_CHECKPOINTS` 缺省 1。整机脚本缺省写，F54 香山、ROB、LogPerf 专用包装显式关。通过校验才保存。 |
| stats `-model-output=PATH` | `run_partition` 传入临时工作目录下的 `model.json` 路径，结束后移入输出目录 | pass 默认空，仅诊断输出。指定后写结构统计 JSON。 |
| stats `-cross-node-values` | `run_partition(cross_node_values=…)`，`WOLVRIX_F54_CROSS_NODE_VALUES` | 默认关，完整 F54 流程在环境值恰为 `1` 时开启。结构统计 JSON 另写至少有一个跨节点读者的已发布值数。 |
| 入口 `event-staged` | 整机 `--simulation-model=event-staged`，`XS_FIRRTL_SIMULATION_MODEL` | 整机脚本按显式配置选路，`xs_firrtl_grhsim` 的 Make 默认 `event`。阶段二要求图上已有 `event-staged` 及阶段一导入标记。决定是否执行整张表的阶段二规则。 |
| 入口 `from-stage2` | `emit.py run --from-stage2`，`F54_STAGE3_FROM_STAGE2` | 默认关。开启后从已有阶段二检查点开始阶段三，跳过本表阶段二 pass。 |
| 入口来源 | `partition.py run --input`、`emit.py run --input`，`F54_INPUT`，整机 `--resume-from-flat-grh` | 两个脚本的 `run` 都要求输入。阶段二单独执行时读阶段一检查点。整机默认从前端导入，打开恢复选项时从已有扁平 GRH 进入阶段一；随后都执行阶段二全流程。 |
| 入口输出目录 | `partition.py run --output`、`emit.py run --output`，`F54_STAGE2_OUTPUT`、`F54_STAGE3_OUTPUT` | 两个脚本的 `run` 都要求目录，阶段二写 `timing.json`、`model.json` 和启用的检查点及复制统计。独立 Make 目标用 `$(F54_R02_WORK)/stage2`，完整流程在外层输出目录下用 `stage2/`。 |
| 阶段二 Make 工作目录 | `F54_R02_WORK` | 默认 `$(REPO_ROOT)/ptmp/firrtl-ingest/F54/rounds/R02`，定义独立阶段二生成输出根及临时文件路径。 |
| 入口 `checkpoint-dir` | 整机 `--checkpoint-dir` | 缺省为 final GRH 的父目录下 `event-staged/`，控制阶段二检查点、模型和计时的上级目录。 |
| 入口 `F54_PROVENANCE` | 环境变量 `F54_PROVENANCE`，LogPerf 包装的 `LOGPERF_PROVENANCE` | 进程未设时为关，LogPerf 包装默认传 `1`。值 `1` 启用 FIRRTL 来源，并让完整流程收集各阶段二 pass 的来源覆盖。P-70／P-71 克隆保留来源信息，来源统计也覆盖其他规则。 |
| shape `-segment-large-supernodes=0/1` | `emit.py --segment-large-supernodes`，整机 `--event-staged-segment-large-supernodes`，`F54_SEGMENT_LARGE_SUPERNODES` | 两个入口缺省均省略，Make 默认空，pass 生效默认 0。skeleton 读取既定段界。见 P-92。 |
| shape、skeleton `-max-function-ops=N` | `emit.py --max-function-ops`，整机 `--event-staged-max-function-ops`，`F54_MAX_FUNCTION_OPS` | 默认 64，正整数，整机入口上限 `2147483647`。P-92 用它判定超节点是否切段以及段界。 |

入口出处为 `scripts/f54/partition.py` 的 `main`、`partition_arguments`、`run_partition`，`scripts/f54/emit.py` 的 `main`、`add_partition_options`、`generate_staged`，`scripts/f54/reference.py` 的 `main`，`scripts/wolvrix_xs_grhsim.py` 的 `parse_args`、`run_event_staged`，以及 `scripts/f54/{simplify,partition,emit,xiangshan,rob-models,logperf}.mk` 和根 `Makefile`。`F54_PROVENANCE` 的开关读取见 `lib/core/wolvrix.cpp` 的 `detail::firrtlProvenanceEnabled`。分图读取画像的入口为 `-partition-profile`。运行时采集画像的参数属于采样流程。

`grhsim-partition-local` 的专用开关在直接 pass 入口以 `-key=0/1` 指定。F54 Python 和 Make 包装沿用默认值。化简条目见[化简表](simplify-rules.md#超节点局部化简--由-grhsim-partition-local-调用)。

| 参数 | 入口 | 默认值 | 作用及所涉规则 |
| --- | --- | --- | --- |
| `-widths` | `grhsim-partition-local` | 1 | 省略已证冗余的结果掩码，S-63 |
| `-cse` | `grhsim-partition-local` | 1 | 同型复制和纯表达式共享，S-61～62 |
| `-dead` | `grhsim-partition-local` | 1 | 删无可见使用的局部计算，S-70 |
| `-selects` | `grhsim-partition-local` | 1 | 折叠同条件选择、改写常量臂并缓存重复谓词，S-66～67、P-65、E-80 |
| `-loads` | `grhsim-partition-local` | 1 | 建边界装载并共享同版本状态读，P-61、P-65、E-80 |
| `-known-bits` | `grhsim-partition-local` | 1 | 已知位宽界、常量与恒等式，S-63～65、S-67、E-39 |
| `-wide-slices` | `grhsim-partition-local` | 1 | 宽表达式的局部位段投影，S-68 |
| `-aggregates` | `grhsim-partition-local` | 1 | 常索引选臂、聚合读取、单叶直写，S-69、P-62～P-64，后续使用见 P-90、E-40、E-75 |
| `-effect-nodes` | `grhsim-partition-local` | 1 | 允许局部规则应用于写和调用超节点，影响 S-61～70、P-61～65 |

## 统计字段与待确认

`lib/transform/grhsim-partition/order.cpp` 的 `optimizeOrderedGraph` 会统计受读先于写约束的写节点与状态唤醒边。`lib/transform/grhsim-partition/passes.cpp` 的 `StagePass::run` 固定打印 `moved_write_nodes=0`，`PartitionImprovement::mergedCombinational` 也未在该函数内递增。这两个固定输出字段属于统计，没有相应的结构变换。

`lib/transform/grhsim-partition/partition.cpp` 的 `PartitionProfile::frequency` 使用边际执行率，并把不同旧节点的事件按独立处理。计数输入无法验证实际共现，公式及输入缺失时的回退见 P-40。
