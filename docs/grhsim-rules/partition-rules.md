# GRHSIM-event 分图规则

旧编号和本表编号的对应关系见[规则编号对照](rule-id-map.md)。事件模式的共享、单线程和多线程条款见[规则适用范围](README.md#规则适用范围)。

| 编号 | 名称 | 一句话 |
| --- | --- | --- |
| P-01 | 准备解码候选并建立初始组合节点 | 标注等值解码候选，按效果区间和唤醒源分组，或在 `pack` 下沿拓扑序按容量装箱。 |
| P-02 | 划定执行锥并建立 Compute 单元 | 分配执行域，区分 Output 本地求值和 Compute 发布，再把 Compute 主归属的操作排成单运算单位。 |
| P-03 | 按状态和门分配写节点与调用节点 | 按状态和规范门归并写口，各调用单独成节点。 |
| P-04 | 将私有生产者并入唯一组合读者 | 将只有一个组合节点读取的私有生产者移到该节点，重新建立组合拓扑和候选指纹。 |
| P-05 | 按活动代价收缩组合节点 | 按相邻序或图边选对，用发布和节点进入收益权衡额外执行代价。可在压实后按拓扑序和跨箱值数装箱。 |
| P-06 | 在运算数预算内复制或吸收小生产者 | 用预算内的本地运算替代跨节点传值，并本地化窄标量状态读。 |
| P-07 | 将交错门和成环状态的写口剥离到 NBA | 按门的交错和依赖环选出状态，将其全部写口及供数整理到 NBA 路径。 |
| P-08 | 确定就绪节点的 Compute 顺序 | 写优先建立合法拓扑序，语义装箱可在外部效果之间推迟状态写。 |
| P-09 | 在依赖期限内归并同标注写组 | 沿初始 Compute 序把兼容的同标注同门写节点合并，在对外依赖或终止任务之前发出待写节点。 |
| P-10 | 定节点内执行序并物化传值边界 | 记录有序成员和跨节点、跨阶段传值，v2 节点行按分图模式保存事件字段或旧门字段。 |
| P-11 | 将私有计算下沉到后续写节点 | 将只供一个后续写节点的计算移到该节点，由同一写门控制并保持轮首读。 |
| P-12 | 推迟并收缩兼容的无标注写节点 | 将无标注同门写节点跨过纯组合间隙排到相邻位置，再收缩为一组。 |
| P-13 | 局部化简与读写规划 | 在每个已定序的 Compute 超节点内按守卫和状态版本规划读写与缓存。 |
| P-14 | 规划值和状态的活动行及续轮 | 将通知目标折成按槽排列的活动位行，选择内联掩码或共享表。事件模式分别规划 `again` 掩码与 `need_event` 产点。 |
| P-15 | 划分锥作用域并选择值存储和输出绑定 | 划分 Event 与 Output 锥的作用域，依据跨块使用、外读、规范检测器引用和公开类型分配槽，并选定公开输出的主槽、镜像及发布时间。 |
| P-16 | 选择聚合表示与元素搬运 | 从使用者和位布局选择位串或元素表示，再按存储形状、对齐和位宽选择聚合读、拼接和常量的搬运方式。 |
| P-17 | 选择边界和状态写的变化检测 | 按值的宽度、形状、公开观察和写入方式选择变化检测，保留原更新顺序、通知与公开发布时机。 |
| P-18 | 合并节点内的活动通知 | 在 Compute 节点中累积已判变的通知，箱尾集中发布。事件模式可把状态写口与值发布并入同一活动字。 |
| P-19 | 共用写使能并推迟专属数据计算 | 选择可共用使能的相邻写，并将只供该守卫的生产者移入守卫。 |
| P-20 | 将连续数组写压成表循环或函数批 | 在较长的数组写区间内把相同写体压成表循环，其余符合批发射条件的连续写拆成依序调用的批。 |
| P-21 | 按参数数目选择系统任务描述符表 | 为参数较多的系统任务选择静态来源表、运行时池基址和调用方提供的参数描述符缓冲区。 |
| P-22 | 按密度选择解码索引 | 给已分配的互斥等值比较族选择查找结构，输入映射到从 1 开始的命中序号，0 表示无命中。 |
| P-23 | 按规模切分连续语句、超节点和调用 | 按超节点成员预算规划连续函数段和帧，按函数预算规划阶段调用批次。 |
| P-24 | 按资源预算分片活动表及划分翻译单元 | 用共同的表项预算决定活动表片界，再按函数或表的资源预算连续装箱。 |
| P-25 | 规划 Compute 活动字的扫描与调用 | 为每个 Compute 活动字规划事件资格和扫描方式，并决定节点内联、独立调用以及局部活动字何时与成员数组同步。 |
| P-26 | 合并相邻的同活动单元 | 由 `need` 匹配直接相连的组合单元，收缩合法的候选直至稳定。 |
| P-27 | 按活动拆分组合单元 | 按 `need` 分组，拆出能节省加权陪跑且依赖无环的组合单元。 |
| P-28 | 聚合事件效果节点 | 按状态、规范守卫和相邻调用条件聚合，跨状态守卫组每组至多 32 个状态。 |
| P-29 | 分配事件表达式节点 | 按 Compute 读者分配表达式归属，为专用操作和对外发布保留独立节点。 |
| P-30 | 构建事件语义依赖 | 建立四类依赖，记录实际跨相位发布，必要时剥离写序末段，形成可独占箱或进入第二层的语义节点。 |
| P-31 | 收缩数据相邻的事件语义节点 | B1 在当前簇依赖图上，逆拓扑收缩唯一数据后继，正拓扑收缩唯一数据前驱。 |
| P-32 | 确定事件簇拓扑序 | B2 在四类依赖边上定序；双缓存组的零样本多线程规划可再按共同下游归组。 |
| P-33 | 按语义节点容量装箱 | B3 沿事件簇拓扑序用一维动态规划最小化区间成本，按指导来源计发布、进入与执行代价；超额簇独占一箱。 |
| P-34 | 定事件箱内序并物化边界 | C1 重新排列箱内全部成员，合并解码族登记，重算事件及边界。 |

## Pass 清单

| Pass | 实现文件（相对 `wolvrix/`） | 职责 | 规则 |
| --- | --- | --- | --- |
| `grhsim-partition-decode` | `lib/transform/grhsim-partition/decode.cpp`、`passes.cpp` | 标注解码候选，供化简校验及初始组合分图读取 | P-01 |
| `grhsim-partition-cones` | `lib/transform/grhsim-partition/cones.cpp` | 划定执行锥及可见值 | P-02 |
| `grhsim-partition-coarsen` | `lib/transform/grhsim-partition/partition.cpp`、`order.cpp` | 建立 Compute 单运算单位 | P-02 |
| `grhsim-partition-merge` | `lib/transform/grhsim-partition/partition.cpp`、`duplicate.cpp`、`effect-census-aggregation.cpp`、`effect-census-dag.cpp` | 分组前拆开共享值，建初始节点，合并并拆分组合节点。事件模式构建两层事件调度 | P-01、P-03～P-06、P-26～P-34 |
| `grhsim-partition-duplicate` | `lib/transform/grhsim-partition/duplicate.cpp` | 复制或吸收小生产者并统计边界 | P-06 |
| `grhsim-partition-order` | `lib/transform/grhsim-partition/order.cpp`、`partition.cpp` | 剥离 NBA，定序、优化写组并物化边界 | P-07～P-12 |
| `grhsim-partition-verify` | `lib/transform/grhsim-partition/verify.cpp`、`passes.cpp`、`checkpoint.cpp` | 旧模式的基础调度校验，通过后可保存检查点 | [校验清单](#校验清单) |
| `grhsim-partition-verify-events` | `lib/transform/grhsim-partition/verify-events.cpp`、`verify-events-order.cpp`、`events.cpp`、`passes.cpp` | `event-two-layer` 的基础调度校验，通过后可保存检查点 | [事件校验清单](#事件校验清单) |
| `grhsim-partition-local` | `lib/transform/grhsim-partition/local.cpp`、`passes.cpp`、`include/transform/grhsim-partition/local.hpp` | 按模式准备阶段三的 `LocalPlan` | P-13，调用 S-11、S-13、S-14、S-16、S-23、S-24 |
| `grhsim-partition-shape` | `lib/transform/grhsim-partition/shape.cpp`、`skeleton.cpp`、`sticky-enable.cpp`、`passes.cpp`、`include/transform/grhsim-partition/shape.hpp` | 准备阶段三的调度，规划存储、守卫、活动与求值形态，生成 `Shape` | P-14～P-23，调用 S-16、S-25 和固定代码生成映射 |
| `grhsim-partition-verify-plan` | `lib/transform/grhsim-partition/verify-plan.cpp`、`passes.cpp` | 按模式复核调度、局部计划及形态。事件模式按实际成员和 `sn_event` 重放。通过后可保存检查点 | [计划校验清单](emit-rules.md#校验清单) |
| `grhsim-partition-skeleton` | `lib/transform/grhsim-partition/skeleton.cpp`、`passes.cpp`、`include/transform/grhsim-partition/skeleton.hpp` | 两种模式消费已验证的形态，规划骨架及翻译单元，生成各自求值入口 | P-23～P-25，消费 P-14 的回退行 |

`grhsim-stats -part=partition` 在调度校验后汇总[分图结构统计](#分图结构统计)。`grhsim-stats -part=emit` 在计划校验后统计待发射模型。

## 动作与日程

[分图日程](README.md#分图日程)逐步对应这些规则。完整驱动在化简循环结束后标注解码候选，随后执行 `grhsim-simplify-verify` 并按入口设置保存检查点。`event-two-layer` 在指定指导来源或采样前缀时，和旧模式一样在定锥前运行 `grhsim-guide`。缺省使用零样本结构分图，`pack` 跳过指导模型。`event-two-layer` 在 `merge` 生成容量为正的两层调度并进行事件校验，缺省容量为 1。调度通过相应模式的校验后，驱动可在同一会话消费调度，也可读入阶段二 v2 检查点，再依次执行局部规划、形态规划、计划校验、统计、骨架规划及代码生成（emit）。

`partitionAgenda`、`duplicateAgenda`、`orderAgenda`、`orderedGraphAgenda`、`localAgenda`、`shapeAgenda` 和 `skeletonAgenda` 交给 `runAgenda`。v0 的有序单趟动作用 `CandidateSelection::All` 和 `AgendaStop::AfterScan`，组合与效果各自在同一步交错使用其适用动作。成环剥离用 `CandidateSelection::Best` 和 `AgendaStop::NoApplicableCandidate`，每次用状态优先键选择。分图与发射共同使用[调度模型](scheduling-model.md)的相位和正确性条款。

| 指导日程 | 启用动作 | 挑选方式 | 停止条件 |
| --- | --- | --- | --- |
| 1 · `SameActivity` | P-26，`sameActivityMerge`，位于初始节点建立和私有生产者并入之间 | 按生产者、使用者的原单位序扫描直接边，按当前节点归属判断并应用所有合法候选 | 一趟扫描未发生收缩 |
| 5 · `SplitActivity` | P-27，`splitActivity`，位于代价合并和压实之后 | 对当前节点依次精确分组并应用全部合法正收益候选 | 扫尽本步入口节点 |

## 分图指导模型

`grhsim-guide` 将只读模型交给分图会话。接口以图内值 ID 查询 `chg(v)`、`tru(c)`，以运算 ID 查询 `need(o)`，另提供静态发射分量 `size(o)`。生产分图只使用当前图：默认零样本，也可选择预定义来源。外部画像仅用于模型单元测试，不能作为生成输入。P-26、P-27 以完整的 `need` 判断同活动。

事件两层分图在有样本时按规范边沿域折算 Compute 运算的 `need`。`K=1` 使用 Z1 运算域。`K>1` 使用 B1 后簇的实际事件域，从原始活动重新归集，B3 的候选和最终统计复用同一份折算。分图统计 `event_guide` 的 `samples` 是相位数，`operations` 是 Compute 运算数，`raw_need_hits` 和 `folded_need_hits` 分别是折算前后逐运算 `need` 置位数之和。`box_executed_ops` 对各箱成员的折算需求取并，以置位数乘成员数后求和，计入同箱陪跑。`cross_box_notifications` 对普通 Compute 跨箱值累加 `popcount(chg(v)) × 不同读箱数`。这两个数量按来源位串作估计，窗口内可有多次实际调度轮次。零样本时省略此项。

### 两层分图的事件需求

双层事件模型按逆拓扑顺序合并各读者的边沿集合。对于非事件驱动、标有 `grhsim.stateless=true`、`procKind` 为 `always` 或 `always_comb`、使能恒真且有返回值的 `dpicCall(fire, en, args…)`，第一个操作数保留调用格式，第二个操作数控制执行，后续操作数为实参。若结果只供有限事件集合使用，则调用与实参沿用该集合。例如 `v=f(x)` 同时供上升沿写口和下降沿任务使用时，`f` 的触发集合包含两个边沿。直接输出、事件采样、延迟输出、条件使能、初始调用及有状态调用保持原触发条件。Event 已独立计算的纯表达式和读口，若其依赖也可独立重算，便无需由该用途把 Compute 副本提升为 `⊤`。保留 Event 及 Output 的状态改值通知。

Z1 为效果运算给出自身事件，为纯运算给出读者需求事件。进入 B3 前，`foldEventNeeds` 以每个运算实际所属簇的事件域折算活动。边沿集合的命中位 `fired(G)` 是集合中各规范边沿脉冲的 `tru` 之并。每份采样窗独立从无待处理活动开始，将每次活动记到本窗内最早的当前或后续命中相位。窗尾剩余活动丢弃。`⊤` 在每个相位命中，`∅` 的需求全零。零样本模型沿用全活跃的单虚拟相位。

每个 Compute 运算的初始活动按运行时置位来源计算。普通数据运算和锁存写使用显式操作数的变化。写口、任务及 DPI 的专用 `fire` 槽控制资格，活动只取其余数据槽的变化。若脉冲也用作正常数据，该用途仍会置位。延迟显示仅条件变化会唤醒 Compute，其参数在 Output 求值。输入相位每次求值激活的 `sample` 系统函数按每个采样相位活动。这些规则与 `p_input` 和 Compute 活动规划共用 `isInputSample`、`activityOperands`。

标量、数组与锁存读口在地址等操作数之外还接收目标状态的改值。边沿读箱先读后写，当相位 `p` 的写口改变状态时，此项活动对读口记在严格晚于 `p` 的本窗第一个命中。对可同相位续轮的 `⊤` 读箱，该活动记在 `p`。写口只由同状态其他写者的改值唤醒。预定义来源对其他写口的 `fire AND enable AND mask` 取并。画像的 `.state.signatures.bin` 仅记录声明的同相位初、终值是否不同；单写者可排除自身，多写者以声明级变化近似其他写口的通知。画像没有同相位内逐写口来源与先后关系，多写口对写口的需求按最早可用命中估计。自读写箱的读需求由箱内对应读口提供。

状态签名按声明运算的序列化序号寻址。未采集的状态保守地按全活跃处理。各族签名所附的 `.signatures.windows.tsv` 指明独立采样窗。仅有签名而没有窗索引的输入按一个连续窗解释。相较 R28，`raw_need_hits` 仍按全部显式操作数的原始签名汇总；`folded_need_hits` 与由其推导的箱内执行数采用上述活动来源。

可重新激活的边沿调用（`eventDriven=true` 且 `procKind` 为非 `initial`）把条件在命中相位的 `tru(callCond)` 后移至本窗下一个命中相位，计入调用自身需求。例如相位 1、4、7 命中，运算在相位 2 有活动，则将需求记在 4。若调用条件只在相位 4 命中时为真，重新激活记在 7。若相位 7 属于新窗口，前一窗的重新激活在窗尾丢弃。

### 画像来源（仅测试夹具）

| 查询 | 定义 |
| --- | --- |
| `chg(v)` | 同窗内当前相位和上一相位的值均可比较且不同。 |
| `need(o)` | 当前相位任一显式 SSA 操作数的 `chg` 位为 1。无操作数的运算每位为 0。 |
| `tru(c)` | 取同一次重放的首轮值做非零判断。按值去重登记 `mux` 选择、`combArrayUpdate` 各组使能、写使能和掩码、任务与 DPI 调用条件、`fire` 门链及边沿脉冲。缺值或非零判断未知的相位在重放日志单列计数，签名位取 0。 |
| `size(o)` | 按运算类型和位宽查规范发射体中运算符和赋值的数量。见 E-10～E-14、E-18。未覆盖的运算沿用单位分量。 |

签名按窗口、周期、相位连续排列，窗首无前相位。执行频率为 `popcount(need(A))/N`，合并唤醒频率为 `popcount(need(A) OR need(B))/N`，只因 A 唤醒而 B 陪跑的相位数为 `popcount(need(A) AND NOT need(B))`，守卫内频率为 `popcount(need(A) AND tru(c))/N`。例如在 8 相位中，`01100100`、`00100101` 共同活动 2 相位，两方各独有 1 相位，合并共唤醒 4 相位。

- **旁表** 同一前缀下的 `.signatures.bin`、`.need.signatures.bin`、`.tru.signatures.bin` 使用相同相位数。值和运算使用化简检查点中的序列化顺序。按 `kind`、`width` 查询的 `.size.tsv` 由 `make write_grhsim_sample_size` 独立生成。
- **缺省** 未指定来源时发布零样本模型，查询把每条记录视作在一个虚拟相位中活动，分量为 1。测试夹具中的零签名表示采样窗口内始终为 0，缺席的键按全窗活动处理。
- **代码位置** `lib/transform/grhsim-guide/passes.cpp` · `makeGuideModelPass`、`GuideModelPass::run`；`lib/transform/grhsim-guide/model.cpp` · `Model::load`、`Model::executionFrequency`、`Model::mergedWakeFrequency`、`Model::companionCycles`、`Model::guardedExecutionFrequency`；`lib/transform/grhsim-guide/size.cpp` · `emissionSizeWidth`、`estimateEmissionSize`。

### 预定义来源 v0

`-source=predefined` 从化简图生成 64 个合成相位的位串，每条记录占一个 64 位字，位 0 对应相位 0。固定类别共用相位，描绘结构上的共同活动。掩码对同一张图可逐位重现，合成相位只用于分图估计。下表的十六进制掩码均以最低位为相位 0。

| 规则 | 位串生成 | 小图例子 |
| --- | --- | --- |
| 条件 `tru(c)` | 登记写使能、写掩码、调用守卫、事件门和边沿、`mux` 选择及数组更新使能。常真全 1、常假全 0，高有效复位为 `0xF`，低有效取反。周期类别按 8 位块重复，控制端 `0x33`、普通数据 `0x0F`、状态读 `0x05`、等值 `0x01`、严格比较 `0x03`、多位全真归约 `0x04`、奇偶 `0x5A`，反类按位取反。沿 `assign` 传递，布尔非、与、或、异或和选择按位合成。普通正边沿占偶相位，负边沿占奇相位，复位边沿取相位 0 或 4。 | `en = eq(x, 3)`，`gate = and(en, not(reset))`。若两者用于写口，`tru(en)=0x0101010101010101`、`tru(gate)=0x0101010101010100`。 |
| 变化 `chg(v)` | 一位时钟、复位端口按不区分大小写的名称或下划线后缀识别。时钟全相位变化，复位相位 0 和 4 变化，其他一位逻辑端每 8 相位变化一次，普通输入每 4 相位变化一次。状态取所有写口的 `fire AND enable AND mask` 的并，省略的门或掩码按全 1，状态读再并入显式操作数的变化。组合结果取操作数变化的并。 | 寄存器 `r` 在正边沿以比较条件 `en` 写入。若 `tru(en)=0x0101010101010101`，该掩码全落在偶相位；标量读结果 `chg(read(r))=0x0101010101010101`。 |
| 需求 `need(o)` | 对显式 SSA 操作数的 `chg` 逐位取并，无操作数时全 0。或运算的幂等性使相同活动来源集合沿组合链保持同一位串。 | `a = add(read(r), x)`、`b = xor(a, x)`，普通数据输入 `chg(x)=0x1111111111111111`。两条运算的 `need` 都为 `0x1111111111111111`。 |

`size(o)` 由化简图上的运算类型和宽度查询与画像旁表共用的发射估计。预定义来源和采样旁表前缀互斥。

- **代码位置** `lib/transform/grhsim-guide/model.cpp` · `buildPredefinedModel`、`conditionRecords`、`operationTruth`、`portRecords`。

## 规则条目

### P-01 准备解码候选并建立初始组合节点

- **做什么** `grhsim-partition-decode` 在化简结束后标注等值解码候选。`InitialCombinational` 按效果区间和唤醒源建立初始组合节点，优先接收合法的原子解码族，其余尝试同源合并或单置。`pack` 则沿 Compute 单位拓扑序按成员数装箱。
- **何时适用** 初始组合单位表为空时直接返回。`pack` 与其他模式使用同一份解码候选和 Compute 单位表。
- **解码候选准备** 已导入的图，且 `grhsim.simplify.fixed-point-body` 不为 `true`。`grh.eq` 须恰有两个操作数、一个一位无形状二态 `Logic` 结果。两个操作数均为 1～64 位无形状二态 `Logic`，恰有一项由 `grh.constant` 直接定义。常量 `constValue` 须可解析且非空，略过以 `"` 或 `$` 开头的字面量。 原比较和 SSA 边保留。

  | 条件 | 结果 |
  | --- | --- |
  | 常量能用输入宽度表示 | 先按常量自己的宽度和符号性调整、把二态 X/Z 投影为零，再扩到两个操作数的最大宽度。双方均有符号才用符号扩展。截为输入位宽并以同一规则扩展后，只有能恢复比较宽度中常量位模式的比较才入选。 |
  | 同一输入有至少 8 个互异常量 | 按 `(输入 ID 的 index, 常量位模式, 比较操作 ID 的 index)` 排序，同一位模式保留操作 `index` 最小者。给每族从 0 分配 `grhsim.partition.decode.family`，发布 `grhsim.partition.decode.family-count`、`grhsim.partition.decode.comparison-count`。计数为 0 时移除相应元数据，原图有族数元数据时清除本轮未入族 `eq` 的旧族标签。 |

- **初始组合** 区间从 0 起，每遇 Call 或 `OpEffect::External` 先递增区间号给该单元独占，再递增供后续单元。只为非外部组合单元收集操作数来源。状态读另计声明 ID，来自 Compute 内非外部组合生产者的值继承生产者来源，其余按值 ID 计。默认按 `(区间, 指纹, 原单位位置)` 升序处理。精确模式按 `(区间, 指纹, 集合大小, 集合身份, 原单位位置)` 升序处理，指纹只参与定序。同指纹的真子集先于包含它的集合。

  | 条件 | 结果 |
  | --- | --- |
  | 已标注的等值解码族，所有行都在 Compute 且同区间。每个有 Compute 位置的非外部组合操作数生产者，其排序键须严格小于族内最早成员的键 | 以最早成员为锚，把全族放入一个无门组合节点，登记 `Node::decodeFamily`。权重 1、不可移动，接收时不限容量，初分区单位数扣掉 `族大小−1`。族表按常量排序，节点成员在私有并入后按原单位序重填。缺 Compute 行或原子性检查失败时整族回到普通分图。 |
  | 当前单元非外部且未入族，同区间、与最后新建节点同源，目标可移动且容量允许 | 追加到最后创建的组合节点。默认要求四通道指纹全相等且各通道置位至多 20。精确模式比较集合身份，集合大小无限制。开启同源数据相邻限制时，当前单元还须直接依赖目标节点中的成员。同一精确来源集合按拓扑顺序处理，因此直接依赖只能由目标节点成员指向当前单元。容量默认按 `WL≤K && WR≤K−WL` 检查，两侧权重分别为 `WL,WR`。不限容量时，已可移动的目标也能接收权重本身超过 `K` 的同源单元。 |
  | 组合单元未被接收 | 新建无门组合节点。仅当首成员非外部且权重 `≤K` 才可移动。`sample` 或 `external` 系统函数属 `External`，所建节点无唤醒源且不可移动，读其结果的普通组合节点按该值身份计源。 |

- **拓扑装箱** `pack` 顺序扫描 P-02 的 Compute 单位，每个普通组合运算计一个成员，添入下一项会超容量时开新箱。写口及调用结束当前箱并按 P-03 成节点，其他 `External` 运算各自成节点。同一效果区间且全在 Compute 的解码族以首个比较为锚，把后置的字面常量定义提前至锚点，再将比较族单独成节点并结束当前箱。其他解码候选按普通组合运算处理。装箱后直接进入效果建组，随后进行依赖定序、写序合法化和调度校验。
- **参数** 默认 `WakeSources` 为四个 64 位通道，初值为零。来源 `(id,isState)` 从 `x=2*id+isState+0x9e3779b97f4a7c15` 起，经 `x=(x^(x>>30))*0xbf58476d1ce4e5b9`、`x=(x^(x>>27))*0x94d049bb133111eb` 得 `h=x^(x>>31)`，计算按无符号 64 位回绕。通道 `j=0…3` 置位 `(h>>(8*j))&63`，逐通道按位或合并。精确模式将 `(id,isState)` 排序去重，等价集合共享一个身份，合并取并集并复用对应身份。P-05 仍使用原代价公式，新增来源数和重合比例由精确集合的差集与交并集大小计算。普通成员权重 1，`fixedPoint` 要求 `bodyGraph` 指向同设计主体，取 `max(1,主体操作数)`。

  | 控制 | 入口与默认 |
  | --- | --- |
  | 容量 | `-capacity=N` 取 `1…INT64_MAX`，`partition.py`、`emit.py`、`reference.py --capacity`、`GRHSIM_EVENT_PARTITION_CAPACITY` 缺省均为 12,288，直接调用 pass 的默认容量为 64。发布版 `bin/grhsim` 的 `partition_model` 对任意模拟线程数统一采用容量 64、复制预算 0.10、精确唤醒源与同活动合并。整机 staged 入口的 `--max-supernode-nodes` 省略时用 12,288，显式值为 `1…2147483647`。根 Make 的 `xs_grhsim` 和 `xs_firrtl_grhsim` 共用 `GRHSIM_EVENT_PARTITION_CAPACITY`，默认 12,288，`event-two-layer` 模式默认 1。检查点容量 0 在 `Schedule::capacityLimit()` 解释为 `size_t` 上限。 |
  | 同源容量豁免 | `-unbounded-same-source`、`--unbounded-same-source`、整机 `--event-staged-unbounded-same-source` 默认关。`GRHSIM_PARTITION_UNBOUNDED_SAME_SOURCE` 默认 `0`，取 `1` 转发。只放宽初始同源合并。 |
  | 精确唤醒源 | `-exact-wake-sources`、`--exact-wake-sources`、整机 `--event-staged-exact-wake-sources` 默认关。`GRHSIM_PARTITION_EXACT_WAKE_SOURCES` 默认 `0`，取 `1` 开启。 |
  | 同源数据相邻 | `-same-source-adjacent` 默认关，Make 显式转发 `GRHSIM_PARTITION_SAME_SOURCE_ADJACENT`（默认 `0`，取 `1` 开启）。只在精确唤醒源模式下为初始同源合并增加直接数据依赖条件。 |

  `minDecodeRows=8` 是阶段一的标注及校验门槛，恰满 8 行即够。事件模式的 `formEventNodes` 筛除未进入 Compute 或需求事件为 `∅` 的行，保留至少一行的原子语义族，过滤后每个活跃族进入 P-22。旧模式按完整候选族接收。直接解码 pass 支持 `-top=NAME`、正整数 `-threads=N`，扫描串行。选图依次取显式名称、图模式已选图、设计的全部顶层，仅有一图时回退到该图。GRHSIM Python 驱动在化简循环后调用一次，早于化简校验、检查点、`grhsim-guide` 和定锥。无专用 Make 变量。
- **例子** `i:u3` 的 `eq(i,0)` 到 `eq(i,7)` 标为族 0，重复比较保留原运算。八个入族比较同属一个效果区间且族的操作数生产者都先于最早成员时，同入一个权重为 1 的解码节点。原子性检查失败时逐个按普通组合单元分图。`pack` 容量为 2，Compute 拓扑序为 `[a,b,c,call,d,e]` 时，三个组合箱分别为 `[a,b]`、`[c]`、`[d,e]`，另建调用节点。
- **代码位置** `lib/transform/grhsim-partition/decode.cpp` · `decodeCandidate`、`decodeOrder`、`annotateDecodeFamilies`、`readDecodeFamilies`；`lib/transform/grhsim-partition/passes.cpp` · `PartitionPass::annotateDecoders`、`makePartitionPass`；`include/transform/grhsim-partition/decode.hpp` · `minDecodeRows`；`lib/transform/grhsim-partition/partition.cpp` · `partitionGraph`、`InitialCombinational`、`packCombinational`、`hashSource`、`addSource`、`includeSources`、`sameSources`、`fitsCapacity`、`registerNode`、`decodeFamilyMerge`、`sameSourceMerge`；`lib/transform/grhsim-partition/cones.cpp` · `isCall`、`isRead`、`isWrite`、`stateDeclaration`；`include/transform/grhsim-partition/partition.hpp` · `WakeSources`、`Schedule::capacityLimit`。
- **相关代码** `lib/transform/scalar-logic.hpp` · `scalarIndex`、`scalarLogicLiteral`；`lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph`；`lib/dialect/grhsim/ops.cpp` · `functionEffect`、`SystemFunctionDefinition::effectFor`。

### P-02 划定执行锥并建立 Compute 单元

- **做什么** 按轮首采样、副作用执行及输出读取所需的值分配操作的执行域，并登记后续必须保留的可见值。Event 和 Output 保留按外层 SSA 顺序排列的执行列表。粗化将主归属为 Compute 的操作排成单运算单位，供初始分图扫描。
- **何时适用** 定锥时从各相位的根逆向沿 SSA 回溯，三个锥均跳过无定义值和声明。外层 SSA 拓扑包含所有显式操作数，同批就绪操作取图中位置在先者。逆拓扑补齐既不属于 Event 又不属于 Output 的非声明操作及 Compute 的有定义、非门链、非声明依赖，主归属按 Compute、Event、Output、Declaration 优先。Compute 运算仍可出现在相位执行列表中。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | Event：任何 `grhsim.edgeDetect`，及需要 `fire` 的写口和调用的门链 | 收集门链时追到检测器即止，求 Event 锥时仍读取检测器的采样输入。边沿型寄存器写口（标量、带掩码、数组、数组带掩码、整数组填充）以及 `eventDriven=true` 的 `systemTask` / `dpicCall` 取槽 0；`eventGate` 只展开检测器和恰有两个操作数的 `bitOr`，将检测器按 `OperationId.index` 排序去重。缺 `fire`、门值无定义、遇到其他生产者或找不到检测器时报告错误。锁存写口和无事件调用取空门，表示恒真。Event 回溯停于写口、调用及 External 运算。 |
  | Compute：写口、调用及其他 External 运算，加上活动驱动模式下的输出根值的定义 | 回溯停于事件门链。延迟系统任务仅沿槽 0 的 `fire` 和槽 1 的 `callCond` 回溯，实参仍在收敛后读取。 |
  | 输出根值：输出端口、inout 的 `out`/`oe`、延迟任务自槽 2 起的实参 | `strobe`、`monitor`、`fstrobe`、`fmonitor`（可带 `$`）为延迟任务。活动驱动开启时其根值的定义放进 Compute 根，关闭时放进 Output 根。Output 回溯停于事件门链、写口、调用及 External 运算。 |
  | Compute 结果在旧模式被 Event 或 Output 读取 | 按图中值顺序，将输出根值及 Event／Output 列表成员操作数并集中的 Compute 结果各登记一次为 `visible`。 |
  | Compute 结果在 `event-two-layer` 被 Event 或 Output 读取 | Event 操作数沿原规则登记。Output 根值与操作数只在需要 Compute 发布时登记，含顶层输出、inout 输出及使能、延迟显示实参。 |

- **Output 本地求值** `event-two-layer` 按 SSA 拓扑判断可重算性。纯组合运算、`grh.registerReadPort`、`grh.registerReadArrayPort`、`grh.latchReadPort` 的每个有定义操作数都须可重算，未定义的操作数从当前输入等来源读取。数组读的操作数包含地址，地址锥也随 Output 重算。采样函数、外部效果、带事件调用、边沿检测和保留迭代初值的固定点均不可重算，依赖这些结果的组合定义也不可重算。回溯 Output 时遇到 Compute 主归属且不可重算的定义即读取其发布结果。只在 Output 求值的后续组合运算可使用该边界值。同一可重算运算可同时列在 Compute 和 Output 中，两个相位独立求值并共享状态声明。

- **Compute 单元准备** 定锥后固定执行。按图序先从 `operationEffect == OpEffect::External` 的操作发起深度优先遍历，再补遍历其余操作。按操作数位置访问生产者，跳过无定义值，完成后追加当前操作。SSA 依赖可将较晚枚举的效果提前，其余效果保持图序。三色显式栈跳过已完成项，遇访问中的生产者报 `SSA cycle`。延迟显示只访问槽 0 的 `fire` 与槽 1 的 `callCond`。结果只保留主归属 Compute 的操作，序列化调度读回要求每单位恰有一个成员。
- **参数** `grhsim-partition-cones` 接收 `-partition-mode`、`-capacity` 和 `-activity-driven-outputs=0/1`，活动驱动输出默认 0。GRHSIM Python 驱动的 `partition.py run`、`emit.py --activity-driven-outputs` 在旧模式缺省按 1 转发、在事件模式缺省按 0 处理。显式 0 时省略 pass 参数。事件模式要求 `capacity >= 1` 且 `activityDrivenOutputs=0`。整机选项为 `--event-staged-activity-driven-outputs`，`GRHSIM_PARTITION_ACTIVITY_DRIVEN_OUTPUTS` 默认空，代码生成 Make 入口和专用整机包装转发非空值。粗化接收通用 `-threads`，遍历串行。
- **例子** `v=bitAnd(a,b)`、`f=edgeDetect(v)`、`registerWritePort(f,en,v)` 写寄存器 `q` → Event 列表为 `[v,f]`，`v` 的主归属为 Compute 且是 `visible`，写超节点的规范门为 `[f]`。若 `r=read(q)` 同时供 `q <= r+1` 和 `out=r`，Output 按收敛后的 `q` 重新求值 `r`，该端口用途无需登记为 `visible`。
- **代码位置** `lib/transform/grhsim-partition/cones.cpp` · `hasFire`、`eventGate`、`isDelayedDisplay`、`walk`、`topologicalOperations`、`classifyCones`、`isOutputPhaseRecomputable`；`lib/transform/grhsim-partition/partition.cpp` · `coarsenGraph`；`lib/transform/grhsim-partition/order.cpp` · `computeOperands`、`operationOrder`、`effectTopologicalOperations`；`lib/transform/grhsim-partition/passes.cpp` · `PartitionPass::run`、`makePartitionPass`。
- **相关代码** `lib/transform/grhsim-partition/checkpoint.cpp` · `publishSchedule`、`readSchedule`。

### P-03 按状态和门分配写节点与调用节点

- **做什么** 沿原 Compute 单位顺序确定效果节点。写口按状态和规范门共组，调用各自成节点。
- **何时适用** 各模式均固定运行，初始成组无容量、画像或 `-unbounded-writes` 条件。规范门为按操作 ID 升序去重的检测器列表，空门恒真。
- **变体**

  | 条件 | 结果 |
  | --- | --- |
  | `isWrite` 识别的五种边沿寄存器写口或锁存器写口 | 状态目标由 `regSymbol` 或 `latchSymbol` 解析，缺属性或目标时报错。边沿写从槽 0 的 `fire` 解门，锁存写用空门。同 `(状态声明 ID,规范事件门)` 的写口追加到首遇该键时创建的 Write 节点。 |
  | `systemTask` 或 `dpicCall` | 每个调用单置 Call 节点，仅 `eventDriven=true` 从槽 0 的 `fire` 解门，其余用空门。结果归调用所有，跨节点或阶段的使用进入边界表。 |

- **例子** 同门 `f` 的两个写口 `w0,w1` 写 `q`，其间有调用 `c`，另有门 `g` 的写口 `w2` 写 `q` → `[w0,w1] [c] [w2]`。
- **代码位置** `lib/transform/grhsim-partition/partition.cpp` · `partitionGraph`、`InitialEffects`、`writeGroup`、`GateLess::operator()`、`callSingleton`；`lib/transform/grhsim-partition/cones.cpp` · `isWrite`、`isCall`、`hasFire`、`eventGate`、`stateDeclaration`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `writerTarget`。

P-04、P-05 的容量判断和 P-06 的复制沿用化简阶段的 `keepDeclaredSymbols()`。直接调用与 JSON 检查点默认保护已声明的运算和值。以 `-sym-protect=stateful` 展平的二态源码或清单模型允许内部声明参与内化与复制。图端口、外部实例接口、固定点和副作用限制始终生效。

### P-04 将私有生产者并入唯一组合读者

- **做什么** 将只有一个组合节点读取的私有生产者移到该节点，重新建立组合拓扑和候选唤醒源。
- **何时适用** `legacy`、`equal`、`adjacent`、`graph` 均按初始组合扫描顺序反向处理。生产者须非 `fixedPoint`，至少一次 SSA 使用，所有结果均非阶段可见，所有使用均有 Compute 单位位置并按当前 owner 落在同一个不同的可移动组合节点。延迟显示实参仍按 SSA 使用计。源和目标都可移动且同效果区间，要求 `Wtarget+weight(op)≤K`。
- **变体**

  | 条件 | 结果 |
  | --- | --- |
  | 候选合法 | 搬移原件、更新 owner 与两侧权重。整趟后按原单位序重填成员。只从非 External 组合消费者收集操作数边，External 组合运算也可作为生产者。剔除节点内边，来自其他组合节点的多条操作数边各计入度。按最小就绪原节点号拓扑排序，只排非空组合节点。 |
  | `legacy` 且固定代价为 0 | 沿用初始节点的唤醒源。其余模式和代价组合先清空唤醒源，再逐成员将指纹按位或进新 owner，精确模式则取并集。 |

- **参数** `-capacity=N` 默认 64。`-unbounded-same-source` 的容量豁免只用于初始同源合并。`-inline-capacity` 默认关，Make 和 GRHSIM Python 驱动用 `GRHSIM_PARTITION_INLINE_CAPACITY=1` 启用。开启时，检验搬移后目标节点的容量，对已同节点的合格生产者免计 1，并随搬移更新两侧容量。`-gen-partition-activity-reserve-private=1` 可在 P-26 合并时按本步的私有性、可移动性和效果区间条件预留目标容量。
- **免计条件** 生产者是单结果纯组合运算，结果为无形状二态 Logic，所有使用都来自同一纯组合 Compute 运算。端口、外部实例端口、声明符号和阶段可见值保留计量。覆盖 S-16 的同宽同符号 ≤64 位复制，以及 S-14 的 >64 位标量拼接或按位非被唯一静态切片吸收的子集。切片限 ≤64 位无形状二态、位段完全在源内，拼接要求单一操作数覆盖全段，按位非要求输入覆盖全段。含固定点的效果区间和其他依赖局部事实的改写保留计量。
- **例子** `A:[t=xor(a,b)]`、`B:[v=and(t,c)]`，同区间且仅 `v` 接输出 → `B:[t,v]`，空 A 随分区压实移除。
- **代码位置** `lib/transform/grhsim-partition/partition.cpp` · `partitionGraph`、`PrivateProducers`、`uniqueConsumer`、`privateProducerMerge`、`fitsCapacity`、`RebuildCombinational`、`includeSources`；`lib/transform/grhsim-partition/cones.cpp` · `classifyCones`；`lib/transform/grhsim-partition/passes.cpp` · `makePartitionPass`、`PartitionPass::run`。

### P-05 按活动代价收缩组合节点

- **做什么** `AdjacentCost` 和 `GraphCost` 以节省值发布和节点进入的收益权衡额外执行代价。收缩后保留左侧代表，合并成员、权重、唤醒源与画像集合。`TopoMinCut` 按压实后的组合拓扑序做容量内的最小割装箱，使用图结构和容量计量。
- **何时适用** `AdjacentCost` 和 `GraphCost` 要求两节点可移动、同效果区间、合计权重 `≤K`。设 `U(X,Y)=sourceWeight(X,Y)`。P-01 精确模式取 `U(X,Y)=|X∖Y|`，默认指纹则每通道令 `o=popcount(Y)`、`u=popcount(X&~Y)`。任一通道 `o+u=64` 时 `U=256`，否则取四通道 `log1p(u/(64−o−u)) / −log1p(−1/64)` 的平均再四舍五入。`B/F/W` 分别为边界发布、节点进入、唤醒的代价权重，`WL/WR` 为左右节点权重。
- **选择候选**

  | 日程步 | 选对和合法化 |
  | --- | --- |
  | `AdjacentCost` | 按重建的组合拓扑序单趟试相邻项。成功后继续以当前代表为前项，失败时以下一项为新前项。 |
  | `GraphCost` | `-partition-mode=graph`，在相邻扫描后沿用同一候选约束和严格正收益判据。按相邻收缩前的节点与边枚举组合依赖候选。一个 Compute 定义值至少有两次 SSA 使用时，将可移动组合读者按节点号排序去重，取连续对。全体二元组排序去重后扫一遍，每对映射到当前代表，跳过同代表并按当前拓扑秩确定左右。 |
  | 左侧所有外部后继晚于右秩 | 收缩到右秩，保留较早秩的节点为代表。 |
  | 上一项不适用，右侧所有外部前驱早于左秩 | 收缩到左秩，保留较早秩的节点为代表。 |
  | 仍需查替代路径 | 在两秩间沿左侧后继、右侧前驱搜索。两侧相交或达到上限后还须访问一条邻接记录时拒绝该对，否则前驱、合并节点、后继按序重占原秩槽。 |
  | `CompactPartition` | 图模式按更新后的秩排列组合节点，并按原单位位置重排各节点成员。使用本日程的模式最后按组合拓扑压实非空节点，再按原编号追加效果节点。 |
  | `TopoMinCut` | 压实后、活动拆分前，取拓扑序中连续的可移动组合节点。以 `-capacity` 限制各箱容量。按原单位顺序的写口、调用和外部效果划分区间，保护节点、跨区间的既有节点和超容量的既有节点单置。 |

  双向搜索合计处理至多 256 条邻接记录，包含随后跳过的项。检查第 257 条前拒绝该对。

  对连续区间用 `T[j] = min(T[i] + C(i,j))` 求最优前缀，`[i,j)` 是容量内的一个箱。`C(i,j)` 按箱内定义值计数，每个有箱外 Compute 读者的值计 1。把每个值的代价归给定义箱，多个箱读取同一个值也只计一次。对区间内的组合读者，拓扑序保证最远读者可以代表全部读者是否在箱内。区间外的 Compute 读者始终在箱外。状态读 `XV` 按状态声明去重，装箱时视为常量。实现只在容量允许的窗口内枚举切点，累加内化值数以求同一个最优解。并列时优先选总箱数较少的方案，仍并列时取较小的前缀切点 `i`。回溯后按拓扑序收缩各箱。
- **变体**

  | 条件 | 结果 |
  | --- | --- |
  | `legacy`（默认） | 使用指纹时，任一侧某通道占位 `>56` 则拒绝。令 `extra=WL*U(R,L)+WR*U(L,R)`，`saved` 是被右节点引用的不同左节点结果数，第三方仍读取也计。`overlap` 为交集与并集之比，指纹用四通道置位和，精确模式用集合大小，并集空取 1，`F=0` 时忽略这一项。无值边时，`F=0` 保留边界，`F>0` 允许进入同一严格正收益判据 `B*saved+F*overlap>W*extra`。 |
  | `adjacent` 或 `graph` | 使用指纹时，任一侧某通道占位 `>56` 则拒绝。令 `l=U(L,R)`、`r=U(R,L)`，相同唤醒源键时 `l=r=0`。共同频次 `b=min(max(U(L,∅)−l,0),max(U(R,∅)−r,0))`，精确模式等于交集大小。用 `l,r,b` 计算下述共同判据。 |
  | `equal` | 跳过相邻及图邻居代价收缩，压实初始分组、私有并入和拓扑重建的结果，按开关执行 `TopoMinCut`。仍解析代价参数。 |
  | `semantic` | `grhsim-partition-merge` 建立每个 Compute 运算到语义根的归属。定序、状态写合法化完成后，`grhsim-partition-order` 沿合法顺序把完整语义节点装入调度超节点。每个语义节点占一个容量单位。 |
  | `pack` | 使用 P-01 的拓扑装箱和 P-03 的效果建组，跳过 `SameActivity`、`PrivateProducers`、`RebuildCombinational`、`AdjacentCost`、`GraphCost`、`CompactPartition`、`TopoMinCut` 和 `SplitActivity`。分图驱动跳过指导模型及签名加载。复制预算按 0 处理，定序后跳过 P-11、P-12。 |

  **两层分区（`semantic`）**。第一层按逆拓扑序确定每个运算所属的语义根。对单结果纯组合运算和状态读，逐个检查其结果的用途。若所有用途都是同一效果区间内已归入同一根的表达式读者，且结果对端口和其他阶段均不可见，就把生产者也归入该根。操作数重复或表达式内部分叉后汇合都可满足此条件。调用和可观察的输出保留语义边界。合法的解码族以及同一状态同一事件门的写口各自作为语义整体。此层独立于 `K`。

  **装箱前度一收缩实验。** `-gen-semantic-degree-one` 默认 `off`。`strict` 或 `coarse` 在 NBA 剥离与合法定序后对完整语义根按唯一数据后继和唯一数据前驱做一遍逆序、一遍正序的收缩。顺序校验使用数据、状态、外部效果和终止提交约束的并集。普通组合簇不能吸收可观察、跨阶段、解码、外部效果或不动点成员。一入度候选保留普通外部输入，纯计算向标量寄存器写移动时，其外部用途均须是目标写的 data 操作数。重拓扑后，DP 按每簇所含的原始语义根计容量。`strict` 每箱至多为 `K`，`coarse` 允许已有超 `K` 的簇单独成箱，保存并复核实际根数。`-gen-semantic-degree-one-raw-max` 可单独限制新增簇的原始运算总数。

  例如，`t = a ^ b` 分别供 `left = t & t` 和 `right = ~t` 使用，两支汇入 `out = left | right`。仅导出 `out` 时，四个运算同属一个 node。若还导出 `left`，则出现两个可观察结果。此时 `t` 单独成根供两方读取，`left` 保留自己的根，`right` 仍归入 `out`。

  对寄存器、索引数组或锁存器的私有读，消费者 node 包含原始读运算和它的操作数。定序时从成员收集所读的状态声明，保留轮首读取与原地写入的先后关系。状态变化须能重新唤醒读者，索引变化也须能触发数组读取。例如同沿执行 `q ← d` 与 `r ← q xor x` 时，后者捕获旧 `q`；边沿后，组合输出 `q xor x` 随新 `q` 更新。若端口还直接导出这次读到的 `q`，读值保留自己的语义边界。

  第二层对兼容的连续语义节点做拓扑最小割装箱，容量 `K` 计每箱的语义节点数。调用、解码族、外部效果各自单置。候选先比较能内化的 Compute 值数，再比较箱数；平局时利用指导记录减少箱内相邻语义根的 `need` 变化。阶段二检查点以 `grhsim.partition.semantic-owners` 保存与单位表等长的根索引。验证器逐项核对归属，验证每个语义节点完整落在同一调度位置以及每箱满足 `K`。上例仅导出 `out` 时，四个运算在 `K=1` 时也能一起调度。

  `adjacent`、`graph` 共用的判据为 `extra=WL*r+WR*l`。若 `F*b>W*extra` 则直接收缩，否则统计右节点引用且当前归左侧代表的不同值数 `saved`，要求 `F*b+B*saved*(l+b)>W*extra`。
- **参数**

  | 控制 | 入口与默认 |
  | --- | --- |
  | 模式 | `-partition-mode=MODE` 默认 `legacy`。独立驱动 `--partition-mode`、整机 `--event-staged-partition-mode` 默认 `None`，`GRHSIM_PARTITION_MODE` 默认空，缺省省略转发。 |
  | 拓扑最小割 | `-topo-mincut` 默认关。Make 显式转发 `GRHSIM_PARTITION_TOPO_MINCUT`，设为 `1` 时启用。 |
  | 折叠容量 | `-inline-capacity` 默认关，参数和 Make 的 `GRHSIM_PARTITION_INLINE_CAPACITY=1` 启用。相邻／图边收缩的容量计合并后节点，装箱容量计整个箱，均按 P-04 的条件对已内化的生产者免计 1。沿用原有收益权重、最小割目标及并列判据。 |
  | 表达式容量 | 参数 `-gen-partition-expression-capacity=1` 或 Make 的 `GRHSIM_PARTITION_EXPRESSION_CAPACITY=1` 启用，默认关。使用 P-04 私有搬移及 P-05 代价收缩、最小割装箱的容量记账。组合生产者结果只有一个 SSA 操作数位置读取、没有端口、阶段可见或声明符号用途，且读者与生产者均为可移动、非固定点的 Pure Compute 单结果运算，结果均为无数组形状的 ≤64 位二态 Logic，原单位处于同一 P-05 效果区间时，该生产者在两端同节点才免计 1。该口径优先于 `-inline-capacity`，允许任意满足这些条件的运算种类。初始同源、P-26、定序后的写组容量继续以原成员权重计量。 |
  | 容量及代价 | `K` 见 P-01。`legacy` 的 `B/F/W` 默认 `4/0/1`。零样本 `event-two-layer` 同时启用收缩、`-exact-wake-sources` 和 `-same-activity` 时，单线程采用 `8/160/1`，多线程采用 `8/96/1`。其余非 `legacy` 配置采用 `8/40/1`。显式传入的 `-fixed-cost`（含 0）优先。`-boundary-cost=N`、`-wake-cost=N` 为正整数，`-fixed-cost=N` 为非负整数，三者上限 `INT64_MAX`。`--boundary-cost` 和整机 `--event-staged-boundary-cost` 默认 `None`，`GRHSIM_PARTITION_BOUNDARY_COST` 默认空。`--fixed-cost` 与整机 `--event-staged-fixed-cost` 默认 0，只有非零值转发。香山专用及 ROB 包装读取 `GRHSIM_PARTITION_FIXED_COST`，默认为 0。`legacy` 分图 pass 默认固定代价为 0，`0` 或未设时关闭无值边收缩，`1` 用最小正进入代价启用，显式 pass 参数优先。无外围 `wake-cost` 入口。 |
- **例子** 两个已进入 `AdjacentCost` 的相邻组合节点各有 17 个成员，唤醒指纹相同且未超过饱和限制，没有跨节点值边，此时 `overlap=1`、`extra=0`、`saved=0`。`F=0` 保留两节点，`F=1` 在其他合法条件通过时收缩为一节点。相邻 `[and(a,b)]` 和 `[mux(a,b,c)]` 的三源互异且指纹无碰撞时，`overlap=2/3`、`extra=1`、`saved=0`，`F=1` 仍保留两节点。
  `TopoMinCut` 输入为三个相邻单运算节点 `A、B、C`，`A` 的同一结果被 `B、C` 读取，`B` 的结果只被 `C` 读取。容量为 2 时，`[A] [B,C]` 的跨箱值数为 1，`[A,B] [C]` 为 2，所以输出 `[A] [B,C]`。容量为 1 时，输出 `[A] [B] [C]`，`A` 的结果只计 1 次，合计为 2。
  表达式容量开启时，若 `A` 产出 `xor(a,b)`，`B` 产出 `and(A,c)` 并独占 `A` 的结果，合法合并后 `[A,B]` 的容量用量为 1，仍含两个运算。合格边数及日程末尾已内化的边数写入分图诊断。
- **代码位置** `lib/transform/grhsim-partition/partition.cpp` · `partitionAgenda`、`partitionGraph`、`AdjacentCost`、`adjacentCostMerge`、`validCostPair`、`profitable`、`profitableLegacyMerge`、`sourceOverlap`、`sourceWeight`、`staticFrequency`、`saturatedSources`、`localValueEdges`、`profitableCostMerge`、`fitsCapacity`、`GraphCost`、`CompactPartition`、`TopoMinCut`、`topoMinCutMerge`、`graphCostMerge`、`CandidateGraph::CandidateGraph`、`CandidateGraph::rank`、`CandidateGraph::prepare`、`CandidateGraph::contract`、`Owners::find`、`Owners::join`、`sortUnique`；`lib/transform/grhsim-partition/passes.cpp` · `makePartitionPass`、`PartitionPass::run`；`include/transform/grhsim-partition/partition.hpp` · `defaultFixedCost`、`costPartitionFixedCost`。

### P-06 在运算数预算内复制或吸收小生产者

A1 对同一输入可能检查多个目标。使用者不超过 64 个时直接检查，超过时按需收集所有 Compute 使用者的 owner，排序后用二分查找。索引只在本轮图与归属不变的定价阶段有效，写回图前释放。两条路径都只判断目标是否已有 Compute 使用，事件采样和延迟使用仍按原规则排除。

- **事件模式 A1**　零样本 `event-two-layer` 在 merge 阶段、A2 聚合前运行 `splitEventWriteData`。`-epsilon` 为 0 时跳过。正值预算按复制前全图静态发码大小之和乘以该比例向下取整，未估价项按 1 计。候选包括廉价纯标量、窄定址单叶二态数组读，以及无形状二态标量寄存器的 `registerReadPort`。数组读要求所有轴均为已知界内常量、结果不超过 64 位，按固定偏移载入加绑定估价为 2。标量读结果不超过 64 位，静态权重为 1。先扫描恰有两处使用的合格状态读，再扫描有 3～8 处使用的合格状态读，最后扫描其他候选，各组内保持逆拓扑序。沿私有计算锥向上检查复制成本，须满足 `B > W × size`。排除外部端口、受保护的声明符号、跨阶段可见值、解码输入及结果。普通锥接收方为不同节点的门控纯运算或写口唯一数据槽，纯计算锥的写口事件须小于原值的读者需求。状态读作为写数据锥成员时也允许同门控事件的写数据读者。常量下标可经等宽 `assign` 传递，发射时折入偏移，复制数组读口复用原下标，跳过其跨箱输入检查。其余外部输入须已在目标可用。每个目标语义节点共用一份副本，至少留一个读原件。窄标量读单独参选，其他候选的复制锥遇到这种非恒定输入时放弃复制。跨状态读仍遵守 A2 的吸收约束。复制后重建锥、语义归属及状态读先于同状态写的顺序，`event_write_copies` 记录副本数。

- **R-06b 即时任务参数隔离**　在同一复制预算内，若一个廉价表达式恰有两个使用槽，一个是有条件的边沿即时任务实参，另一个是写口或廉价运算，则可把该表达式和仅供它使用的窄标量寄存器读复制给任务。至少需一个这样的读，复制成员满足 A1 的可复制性要求。排除延迟显示、无条件任务、任务结果和跨阶段使用。例 `s = add(read(r),inc)` 同时送写数据和输出任务，复制后写侧保留 `s`，仅在任务侧求 `add(read(r),inc)` 的副本。原有共享输入和唤醒条件保持。重建事件分析后，两个读都必须在原位写之前完成。不能只依据能到达任务就移动上游生产者。
- **单运算读口**　允许门控写口的全部 Compute 槽及 Gate、Top 纯组合读者接收窄读副本。例中 `write(fire,r,r,d,r)` 依次使用事件、使能、数组下标、数据、掩码。槽 0 不参与，目标内其余三个 `r` 共用同一副本。按 A2 和 A3 预演归属分组，保留原写组号与组内使能共享。仍排除跨相位、解码族、同源目标及其他外部用途。
- **消融开关**　`-gen-partition-scalar-state-read-localization=0` 关闭标量读本地化，恢复两用定址数组读优先。默认开启。
- **预算例外**　正 epsilon 且本地化开启时，单运算的合格标量读或定址数组读可在余量为零时继续扫描。通过上述事件、私有锥及边界消除检查后，若至多一个固定读者且副本组数为 1～7，直接读状态替代读发布槽，免扣预算。普通组合锥仍受剩余预算约束。例如三个不同门控消费者可保留一处原读并复制两份。
- **例子**　`t = xor(a,b)` 同时供主时钟写口 `write(fire,en,t)` 和异域读者使用。复制后写口读 `write(fire,en,xor_copy(a,b))`，异域读者读 `t`。第一个操作数是事件资格，第二个是使能，第三个是写数据。
- **做什么** 用消费者内的局部运算替代可获益的跨节点传值。部分接收时保留生产者，全部接收时移入一个原件并撤去生产者节点。
- **何时适用** 分区尚无 Compute 顺序、副本和复制统计。生产者须为无门、无解码族的组合节点，`0<m≤maxMembers` 且 `m<K`。成员限 `Pure` 的 `assign`、静态位段、拼接、按位非／与／或／异或／同或、逻辑非／与／或、等／不等／大小比较、加／减、选择。每个操作至多 4 个操作数、恰 1 个结果，值均为宽度 `≤64` 的无数组形状 `Logic`。任一阶段可见结果或无 owner 的使用淘汰整个候选。接收节点非空、非调用、无解码族，成员限纯运算、状态读或无整数 `grhsim.simplify.state.write-group` 标注的写口，排除 `fixedPoint`。要求 `dstSize+m≤K`，且生产者无来自该接收节点的直接操作数。
- **变体**

  | 条件 | 结果 |
  | --- | --- |
  | 部分消费者接收，共 `r` 个 | 克隆 `m*r` 个操作。收益 `B*Σu_d`，代价 `m*r+W*Σ[(dstSize_d+m)*w_d]`，预算消耗 `m*r`。初评若部分消费者不合格，逐个剔除 `B*u_d≤m+W*(dstSize_d+m)*w_d` 的接收者。 |
  | 全部消费者接收，且至少一个 | 节点号最小的接收者得到原件，其余各得一份副本，原节点置空供定序压实。设 `p` 为有异节点消费者的不同生产者结果数，收益为 `B*Σu_d+F+B*p`，代价为 `m*(r−1)+W*Σ[(dstSize_d+m)*w_d]`，预算消耗 `m*(r−1)`。初评允许整组收益覆盖个别消费者开销。 |

  `u_d` 为接收者引用的不同生产者结果数。估计新增唤醒 `w_d` 时，生产者按节点外操作数值 ID 计指纹，接收者按节点外操作数值 ID 与状态声明 ID 计指纹并剔除生产者结果。生产者输入指纹为空时取 0，否则接收者任一通道占用 `>56` 位时取 256，其余用相邻代价规则的 `sourceWeight`。有接收者且收益严格超过代价才给分，分数为 `收益/max(1,代价)`。按分数降序、生产者号升序单趟处理，每个节点最多参与一次接受的变更。逐次排除已参与的生产者和接收者，按剩余整组重算变体、收益、代价及预算。若由全部变为部分，无需再执行初评的逐个筛选。

  克隆按生产者成员原序创建同逻辑类型结果，复制操作属性及操作／值的源位置。后续副本及接收节点原成员对原结果的引用改到已对应的副本。追加副本成员和 Compute 单运算单位，记录原件、目标和归属。

- **分组前复制** `splitSharedValues` 在粗化之后、`InitialCombinational` 之前运行。生产值须恰有两个不同的 Compute 组合读者，且无状态写、调用、端口、具名边界或其他阶段用途。生产者是可复制的单结果纯组合运算，生产者与读者均排除解码族成员。沿操作数向上纳入仅由当前锥内的一个运算读取的合格上游。锥与两读者须在同一效果区间，整个锥最多 4 个运算。按原单位序选候选，原件供较早的读者，副本供较晚的读者。若复制会使已拆开的值再次共享，则跳过相关候选。后续由 P-04 判断是否合并，预算按新增运算计。

- **参数** `-epsilon` 为 `[0,1]` 内有限数，默认 0，预算为 `epsilon × 复制前图内运算总数`。`epsilon=0` 跳过变换。驱动使用显式 `--duplicate-epsilon` 或 `--event-staged-duplicate-epsilon`。LogPerf 显式传 0。驱动可通过 `duplicate-max-members=N` 覆盖成员上限。直接 duplicate 的 `-max-members=4`、`-boundary-cost=4` 为正整数，`-fixed-cost=4`、`-wake-cost=1` 可为 0。这些整数参数上限为 `INT64_MAX`，由 `grhsim-partition-duplicate` 独立解析，外部同名分图代价只传给 `grhsim-partition-merge`。`-decisions-output` 默认空。驱动用 `partition.py run --duplicate-decisions` 开启决定表，写出 `duplicate-decisions.csv`。`-gen-track-provenance` 的来源处理见开关清单。
- **分组前参数** `-gen-partition-split-shared=1` 启用，默认关。拆分的克隆继承原运算及其结果的指导记录。`-gen-partition-split-shared-budget` 取 `[0,1]` 内有限数，默认 `0.01`。预算基数为复制前图内运算总数。`-gen-partition-split-shared-census=1` 请求输出候选锥大小统计，可与拆分开关独立使用。
- **例子** `P:[v=and(a,b)]` 的两个合格消费者 `D1,D2` 各读一次 `v`，也各自读取 `a,b`。分组前有至少一个运算的预算时，保留 D1 对 `v` 的读取，并将 D2 的读取改到 `v2=and(a,b)`。如果进入分组后的复制步骤，默认代价得收益 16、代价 1，新增工作不超预算时 → 低编号 D1 接收原 `v`，D2 得副本，清空 P。
- **代码位置** `lib/transform/grhsim-partition/duplicate.cpp` · `splitEventWriteData`、`splitSharedValues`、`cloneProducer`、`cheapValue`、`cheapOperation`、`ownerOf`、`canReceive`、`estimate`、`duplicateScore`、`absorb`、`census`、`duplicateAgenda`、`DuplicateProducers`、`duplicateGraph`、`duplicateProducer`；`lib/transform/grhsim-partition/partition.cpp` · `addSource`、`sourceWeight`、`buildBoundaries`；`lib/transform/grhsim-partition/passes.cpp` · `makePartitionPass`、`PartitionPass::run`；`include/transform/grhsim-partition/partition.hpp` · `DuplicateOptions`、`Schedule::capacityLimit`。

### P-07 将交错门和成环状态的写口剥离到 NBA

- **做什么** 按状态将全部写口剥离到 NBA，并使其非 `fire` 操作数有组合生产者。剥离清除写口的 Compute 节点 owner，保留 Compute 锥归属，按 `writerOrder` 登记到 `State.nba`。
- **何时适用** 定序时固定运行。门由 P-02 规范化。
- **选择状态**

  | 日程步 | 触发条件和停止条件 |
  | --- | --- |
  | `PrepareStateAccess`、`PeelInterleavedWriters` | 按图序登记状态、写口和 owner，按必填的 `writerOrder` 升序排序。规范门仅在与前口不同的连续段起点插入已见集合，重复插入即标为交错。规范锁存写只有空门，可在依赖成环时剥离。初次按状态序、写口序一次剥离全部命中项，无大小阈值。 |
  | `BuildDependencies` | 首批交错门剥离后固定运行。效果顺序沿用粗化时的按操作数深度优先遍历，在图序中先访问 `External` 根，再补其余操作，SSA 回边报错。延迟显示的槽 0 `fire` 与槽 1 `callCond` 参与效果拓扑及数据边，槽 2 起的实参留给输出阶段读取。建边规则见下表。 |
  | `PeelCyclicWriters` | 对依赖图求强连通分量，只用分量内部的状态反依赖边和写序边枚举剥离候选。全图每轮取最小 `(!shape.empty(), LogicalType.width, 状态编号)`，优先标量、窄位宽、图遍历早登记的声明。按下列共用供数规则搬移写口，增量更新受影响节点的数据边、状态读者和相关状态的反依赖与写序边。效果链沿用原顺序。无状态候选时转入残环检查。 |

  | 依赖来源 | 边 |
  | --- | --- |
  | Compute 操作数 | 有不同 owner 时从生产者指向消费者，节点外数据生产者去重。 |
  | 就地状态 | 按 `writerOrder` 把相邻且不同 owner 的写节点连成链。把该状态已去重的其余 Compute 读者指向首写节点。NBA 状态保留 Compute 读者，而写序移至 NBA 列表。 |
  | 外部效果 | 从操作拓扑过滤出有 Compute owner 的外部效果，将其中相邻且不同 owner 的两项连接。 |

- **共用供数**

  | 剥离写口的供数条件 | 结果 |
  | --- | --- |
  | 追到已有 Compute 组合生产者 | 继续用该值并停止这条回溯。 |
  | 追到非组合节点内的 `Pure` 或 `ReadState` 生产者 | 把此生产者移到无门组合节点，继续回溯其操作数。每批每个原节点至多拆一个，按原节点号建立，保留原成员顺序。剥离后原节点仍含写口则保留类别，否则有调用就改为 Call 并保留门，其余改为 Combinational 并清空门。 |
  | 无定义、定义无 Compute owner，或非组合节点中的生产者不可移出 | 中止回溯。若是写口的直接操作数，则用同逻辑类型的 `assign(value)` 另建组合发布节点并改接写口。按写口及槽序建发布节点，所有批次共用原 `ValueId` 缓存。新 `assign` 归 Compute 并追加为单位。 |

  两种剥离时机共用此供数规则。边沿写从槽 1 起处理，锁存写从槽 0 起处理。移出的生产者仍使用原操作数，发布只改接 NBA 写口的直接操作数。
- **例子** 同写 `q` 的门按 `writerOrder` 为 A/B/A，数据已由组合节点发布，使能是输入 `en` → 新节点发布 `en'=assign(en)`，三个写口按原写序从 NBA 使用 `en'`。
- **代码位置** `lib/transform/grhsim-partition/order.cpp` · `orderGraph`、`PrepareStateAccess`、`PeelInterleavedWriters`、`firstDataOperand`、`peelWriters`、`DependencyGraph::updateWriters`、`DependencyGraph::update`、`BuildDependencies`、`PeelCyclicWriters`、`computeOperands`、`operationOrder`、`collectNodeInputs`、`DependencyGraph::DependencyGraph`、`stronglyConnected`、`chooseState`；`lib/transform/grhsim-partition/cones.cpp` · `eventGate`、`stateDeclaration`、`isDelayedDisplay`；`lib/transform/grhsim-partition/partition.cpp` · `buildBoundaries`。

### P-08 确定就绪节点的 Compute 顺序

- **做什么** 用就绪写优先建立参照拓扑序，并取出状态访问表。`semantic` 模式使用数据、状态和效果边，计算写节点所依赖的最后一个外部效果。若原序的终止调用先于某个可提交写，将这些写约束在其最后依赖的外部效果之后遇到的首个终止调用之前，再取拓扑序。分段时仍以调用、含外部效果的节点及有非写直接后继的写节点为分界。终止调用已经是分界，其提交边无须把前驱写再单独划界。每段内先放原序中的非写节点，再放原序中的写节点，两类各自保持原序。
- **何时适用** 消环后固定运行。只有非空且入度为 0 的节点初次入队，取节点时逐条递减后继入度。新入度为 0 的后继按类别入队。写节点与其余节点分别按最小节点号取出，两个队列均空时结束。首轮压实会核对排入数量等于非空节点数。
- **例子** 组合节点 `N0` 为写节点 `N2` 供数，组合节点 `N1` 与二者独立。参照序为 `[N0,N2,N1]` 时，语义装箱可以用 `[N0,N1,N2]`。若有依赖边 `N2 → N1`，两者仍按依赖执行。`q` 的写独立于 `stop` 后的外部调用时，先执行写的组合前驱，再写 q，最后执行 `stop`。若另一个写需要 `stop` 之后才能执行的 DPI 返回值，这个写按原依赖留到 DPI 调用之后。
- **代码位置** `lib/transform/grhsim-partition/order.cpp` · `writeFirstOrder`、`constrainTerminalCommits`、`computeOrder`、`orderGraph`、`ComputeTopologicalOrder`、`DependencyGraph::takeAccess`。

### P-09 在依赖期限内归并同标注写组

- **做什么** 沿初始 Compute 序把兼容的同标注同门写节点合并，在对外依赖或终止任务之前发出待写节点。
- **何时适用** 候选为 Write 节点，全部成员都是带同一个整数 `grhsim.simplify.state.write-group` 的写口。每组暂存一个节点，后续同门且合计写口数 `≤limit` 时并入它，沿用其编号并更新 owner。待发期限取旧期限、本节点出边目标最早位置和后续首个含 `finish`、`stop` 或 `fatal` 的系统任务的 Call 位置中最早的一项，任务名可有一个 `$` 前缀。通向同一合格标注组的状态边不计入期限。到达期限前、门或容量不兼容、待发组大小 `≥limit` 或已扫尽组内成员时发出。已有超限节点整节点保留。若发生合并，则按原写口的当前 owner 重建就地状态的去重写者列表。
- **参数** `-capacity=N` 默认 64，入口见 P-01。此步按写口数计容量，后续三个写节点优化按成员权重计。`-unbounded-writes`、独立驱动 `--unbounded-writes` 和整机 `--event-staged-unbounded-writes` 默认关，`GRHSIM_PARTITION_UNBOUNDED_WRITES` 默认 `0`，仅 `1` 时转发。开关设定 `limit=max(size_t)`，否则取 `Schedule::capacityLimit()`，读入容量 0 时也取 `max(size_t)`。order 从会话或 `grhsim.partition.unbounded-writes` 读取，元数据缺省假。
- **例子** `[W0,C,W1]` 的两个写节点同标注同门，C 为 W1 供数。容量至少 2 且无期限截断时 → `[C,W0+W1]`。若 W0 和 W1 之间有 `$finish`，则先发 W0，W1 另组。
- **代码位置** `lib/transform/grhsim-partition/order.cpp` · `groupWrites`、`orderGraph`、`GroupAnnotatedWrites`、`optimizeOrderedGraph`；`lib/transform/grhsim-partition/passes.cpp` · `makePartitionPass`、`PartitionPass::run`；`lib/transform/grhsim-partition/checkpoint.cpp` · `publishSchedule`、`readSchedule`；`include/transform/grhsim-partition/partition.hpp` · `Schedule::capacityLimit`。
- **相关代码** `lib/transform/grhsim-simplify/passes.cpp` · `annotateWriteGroups`。

### P-10 定节点内执行序并物化传值边界

- **做什么** 在节点内先排列普通成员再按写序排列写口，压实节点并记录实际存在的跨节点和跨阶段传值。后处理改变 owner 时刷新边界及状态唤醒记录。
- **何时适用** 同标注写组处理完后固定运行。普通成员排序键 `(false,0,原拓扑位置)`，写口键 `(true,writerOrder,原拓扑位置)`。首批剥离新增的发布运算包含在原拓扑中，消环时新增的发布运算按图枚举序追加位置。副本目标取副本当前 owner，按原节点号压实非空节点，重映射 Compute、状态读写者与副本目标。
- **变体**

  | 边界用途 | 记录 |
  | --- | --- |
  | 异节点 Compute 使用 | 生产者取值定义的节点 owner，缺失时为 `noNode`。异节点 Compute 读者按节点号排序去重。延迟显示只有前两槽中的值计 Compute 读，前两槽及后续槽共用同值时可以同时计两阶段。 |
  | Event 或 Output 使用 | 各集取对应阶段运算的全部操作数。Output 另含输出端口、inout 的 `out/oe` 和延迟显示槽 2 起的实参。存在 Compute 生产者才仅凭此用途保留该边界。 |
  | NBA 使用 | 取剥离写口的全部操作数，包括 `fire`。任一 NBA 用途便保留边界。 |

  `Schedule::boundaries` 保留以上任一条件成立的值。Event、Output、NBA 标志可并存，内部位值依次为 1、2、4。按图值枚举顺序分批收集，每批至多 65536 个值。复制预算正值时前后均构造边界供统计，复制后清空临时记录。`epsilon=0` 时无复制，设置 `-decisions-output` 则仍取同样的前后计数且 CSV 仅有表头。

  P-11、P-12 后处理完成后按最终 Compute 顺序压实编号，使 `schedule.compute=[0,1,…]`。由副本的当前 owner 重映射目标，写节点内稳定地前置非写成员。按实际位置重建去重的状态读者，映射并去重写者，NBA 仍按运算身份保留。最后重建边界。`pack` 保留 `LegalizeAndOrder` 给出的节点编号和 Compute 访问序。

  旧模式调度在 v2 节点行保存 `kind`、`gate` 及有序成员。事件模式按 P-30 定序，复用边界记录，节点行保存 `sn_event` 及有序成员。

- **例子** 活动驱动输出下 `N0:[u=xor(a,b)]`、`N1:[v=concat(u,u,c)]`，`u,v` 都接输出 → `u` 的边界为 `producer=N0, consumers=[N1], event=false, output=true, nba=false`，两次读取只记一个读者。
- **代码位置** `lib/transform/grhsim-partition/order.cpp` · `operationOrder`、`orderGraph`、`LegalizeAndOrder`、`optimizeOrderedGraph`、`RefreshOrderedGraph`、`Owners::at`；`lib/transform/grhsim-partition/partition.cpp` · `buildBoundaries`、`readsInCompute`；`lib/transform/grhsim-partition/cones.cpp` · `isDelayedDisplay`；`lib/transform/grhsim-partition/duplicate.cpp` · `duplicateGraph`；`lib/transform/grhsim-partition/checkpoint.cpp` · `publishSchedule`、`readSchedule`。

### P-11 将私有计算下沉到后续写节点

- **做什么** 把只供同一后续写节点读取的运算移入该节点，复用写门并保持轮首读。
- **何时适用** 首次合法定序后固定运行。`AnalyzeOrderedGraph` 收集权重、纯度、写组标注、使用者、状态读写位置和可见性。组合源的成员须为 `Pure` 或状态读，跳过解码族和 `fixedPoint`。至少有一个使用者，所有结果都无阶段可见性，全部使用者都有 Compute owner。依当前 owner 重验使用者只落在同一后续 Write 节点。目标只含纯运算、状态读和写口，带组标注亦可接收。状态读的新节点位置须 `≤` 相应状态首个就地写节点的位置，无就地写时上界为 `noNode`。逆 Compute 序、逆源成员序搬移，按逆搬移序插到目标原成员之前。有搬移时刷新边界，空源在最终压实移除。
- **参数** 每节点权重从成员数起算，解码族取 1，`fixedPoint` 按 `max(1,bodyGraph 子图操作数)` 计，缺失所指主体时报错。目标当前权重须 `<limit`，每搬一项目标加 1、源减 1。容量和无上限开关沿用 P-09，默认上限 64。
- **例子** `C:[r=read(q),t=add(r,x)]`，只有 q 的首写 `W:[write(f,e,t,q,order=0)]` 读取 t → 先搬 t、再搬 r，得 `W:[r,t,write]`，C 清空。
- **代码位置** `lib/transform/grhsim-partition/order.cpp` · `optimizeOrderedGraph`、`AnalyzeOrderedGraph`、`SinkPrivateComputations`、`sinkPrivateCalculation`；`lib/transform/grhsim-partition/partition.cpp` · `buildBoundaries`。

### P-12 推迟并收缩兼容的无标注写节点

- **做什么** 将无标注同门写节点跨过纯组合间隙排到相邻位置，再收缩为一组。保持写节点相对顺序与轮首读语义。
- **何时适用** 沿私有计算下沉后的 Compute 顺序跳过空节点。Write 节点须同门，成员只含纯运算、状态读和无写组标注的写口，合计权重 `≤limit`。可跨的组合节点须通过同一纯度检查，解码族直接视为纯。已定顺序保证写节点无值出边，跨过的节点不含对推迟写状态的轮首读。
- **变体**

  | 日程步 | 处理 |
  | --- | --- |
  | `DelayCompatibleWrites` | 遇到下一兼容写节点时，先发出已暂存的间隙，再继续暂存待发写组。遇调用或其他不兼容节点、门／容量不合或达到跨越上限后仍有新的纯组合间隙时结束当前组，先发待写再发尚未跨过的间隙，然后继续扫描。 |
  | `ContractAdjacentWrites` | 重排后两写节点相邻且同门、无标注、通过同一纯度和容量检查时，将当前节点成员顺接到前一节点，沿用前项并继续累计权重。最终刷新时稳定前置非写成员。 |

- **参数** 每组累计最多跨 8 个组合节点，`已跨过数+暂存间隙数<8` 才接收下一个间隙节点，提交时清零。收缩时要求当前累计 `w≤limit` 且 `nextWeight≤limit−w`。推迟和收缩使用 P-11 下沉后的权重，容量和无上限开关沿用 P-09，默认上限 64。
- **例子** `[W0,C,W1]` 中两个无标注写节点同门，纯组合 C 为 W1 供数且也接输出，下沉后仍独立。合计权重 2 且容量够时 → `[C,W0,W1]` → `[C,W0+W1]`。
- **代码位置** `lib/transform/grhsim-partition/order.cpp` · `optimizeOrderedGraph`、`DelayCompatibleWrites`、`ContractAdjacentWrites`、`mergeAdjacentWrites`、`RefreshOrderedGraph`。

### P-13 局部化简与读写规划

- **两层事件模式**　S-23 可解析的标量常量跳过装载和谓词缓存，解码族保护值保留原路径。无守卫区域仍在每次写后更新效果区间，状态读复用仍比较状态版本。P-19 已证明同一守卫内的快照安全时，聚合元素读及整行投影可跨无关状态写。每个联合准备块有独立守卫编号，按块内表达式区域做公共子表达式消除。登记的下游单写或写组使能蕴含联合条件，可以引用该块的结果。无守卫计算和其他独立守卫不能复用块内定义。箱外常量、守卫与缓存均由 `replayLocalNodes` 重算。
- **做什么** `SimplifyAndPlanReadsWrites` 在每个已定序的 Compute 超节点内按守卫和状态版本规划读写与缓存。先登记作用域、效果区间和状态版本，按原成员序交错应用等价化简、重复读复用、单叶读写；再处理行投影、删死代码、缓存及结果掩码统计。旧模式的 `grhsim-partition-shape` 消费 `LocalPlan`；`grhsim-partition-verify-plan` 按模式校验计划，见[计划校验清单](emit-rules.md#校验清单)。
- **何时适用** 至少开启一项局部改写且节点不含固定点。旧模式按组合、写、调用节点类别应用既有规则。`event-two-layer` 按箱内实际成员性质处理纯组合、状态读、写口、调用及固定点，不以互斥的旧 `NodeKind` 投影决定是否规划。混箱按成员序建立位置、效果区间、守卫和状态版本。事件模式混箱的解码行保留原运算，输入和行结果保留原值身份；Event、Output 和 NBA 使用各自的专用路径。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `registerReadPort`、`registerReadArrayPort` 或 `latchReadPort` 只有一个 ≤64 位无形状二态结果，且状态声明、读种类、有序规范索引、位宽、符号、作用域和状态版本均相同 | 后读复用已读结果。未发布值登记别名并省略，开启来源追踪时把来源附到已有定义（S-16）；已发布值仍发布。组合节点的作用域与版本均为 0。其他节点中不可移除成员推进效果区间，无守卫读按区间、有守卫读按守卫归组。版本初为 0，同状态最近一次写后取该写的零基成员位置加 1。 |
  | 未发布的 `registerReadPort` 整数组快照唯一用户是同节点较后的 `sliceArray`。该用户保留、无结果替换或自定义表达式，结果为无形状二态逻辑，索引数至少为 1 且等于快照秩。两操作同域，旧模式守卫内还须同效果区间 | 省略快照，从原状态用规范索引直读一个叶。地址按原状态形状计算，越界值为零。同一匹配在一维 `arrayCreate` 上调用 S-14。 |
  | `sliceArray` 或状态读产生未发布且有用户的逻辑数组或 >64 位 Logic 标量行。源及全部用户均保留且无替换或自定义表达式，每个用户在同节点更后、同作用域且满足上述效果区间要求，均用槽 0 消费该快照并产生无形状二态结果 | 全部可投影才省略快照。`sliceArray` 合并行索引和元素索引。`sliceStatic` 要求 `0 ≤ low < 快照宽`、`结果宽 ≤ 快照宽 − low`，`assign` 要求源有形状且总宽相同。后两者要求物理叶宽及结果宽各 ≤131,072 位，覆盖叶数 `ceil((low % 叶宽 + 结果宽) / 叶宽) ≤ 16`。无形状 `registerReadArrayPort` 快照用原状态叶宽计算预算；地址越界时投影取零。 |
  | `registerWriteArrayPort`、`registerWriteArrayMaskPort` 的索引数等于状态秩，数据为等叶宽的无形状二态逻辑，可选掩码也为无形状二态逻辑。操作数依次为事件门、写使能、索引、数据、可选掩码 | 标记 `directArrayWrite`，计划没有叶宽上限。有形状状态的普通写、守卫写和数组写批可据此直接比较及更新扁平地址的单个叶，在变化时通知。NBA 不使用局部计划。 |
  | `mux(c,t,f)` 的结果和三个输入均为 1–64 位无形状二态 Logic | `c` 非零选 `t`，否则选 `f`。一位布尔式沿用六种简化。零臂掩码的位宽上界取另一臂的有效宽度。全一臂填满工作类型，结果不足 64 位时保留归一化。两常量臂相同时折叠，否则记录常量和条件，位宽上界取两常量按位或的有效位数。例如 `mux(c,64,1)` 需要 7 位。 |
  | 同一区域内规范持久操作数或 `mux` 规范条件出现超过 1 次。旧模式按守卫分组，无守卫成员归一组；事件模式的无守卫成员按效果区间分组 | 缓存在区域内首次使用的位置。普通装载按仍保留的可移除成员的实际操作数计数，接受 ≤64 位无形状二态输入或边界值。65～128 位标量只在当前节点成员数 ≤1024 且值不在 `planElements` 元素映射中时缓存。谓词来自仍保留、无替换或自定义表达式的 `mux`，条件为作用域可用的 ≤64 位无形状二态值。已缓存谓词的后续条件省去重复装载。缓存按首次位置排，装载同位置保持原序，来源追踪时登记消费者。 |
  | `event-two-layer` 混箱含状态读、写口、调用或其他外部副作用 | 依成员序维护状态版本和效果区间。动态数组地址生产者先于对应状态读；状态读先于同状态写；同状态写口保持 `writerOrder`；调用和外部副作用保持其原相对顺序。重复读、聚合读写、缓存与 `LocalRules` 不得跨效果边界或同状态写边界破坏读快照。`boundaries ∪ cones.visible` 中的值不得因省略或下沉而失去发布。 |

- **参数** 直接 `grhsim-partition-local` 以下列 `-key=0/1` 形式指定，均默认 `1`，GRHSIM Python 驱动和 Make 沿用默认。

  旧模式的 `LocalPlan.byKind` 仍按组合／写／调用统计。`event-two-layer` 的混箱验证以各箱实际成员计划和总重放统计为准，不通过旧类别投影归类。

  | 参数 | 控制 |
  | --- | --- |
  | `-widths` | 冗余结果掩码省略 S-23 |
  | `-cse` | 同型复制和纯表达式共享 S-13、S-16 |
  | `-dead` | 局部死代码删除 S-11 |
  | `-selects` | 选择折叠 S-24 和谓词缓存 |
  | `-loads` | 同版本状态读复用和持久值装载缓存 |
  | `-known-bits` | 已知位、常量与恒等式 S-23、S-24 |
  | `-wide-slices` | 局部宽位段投影 S-14 |
  | `-aggregates` | 数组构造消除 S-14、聚合读取和单叶直写 |
  | `-effect-nodes` | 允许把局部规则应用于写和调用节点 |

- **例子** `A` 为 4×2 的 56 位叶状态，`i` 为 3 位索引。未发布的 112 位 `r=registerReadArrayPort(A,i)` 只供同域的 `sliceStatic(r,low=48,width=24)` → 省略 `r`，直接从两叶取高 8 位与低 16 位。`i` 越界时取零。
- **代码位置** `lib/transform/grhsim-partition/local.cpp` · `localAgenda`、`buildLocalPlan`、`NodePlanner::planRegions`、`NodePlanner::simplifyAndPlanReadsWrites`、`NodePlanner::reuseStateRead`、`NodePlanner::planAggregateRead`、`NodePlanner::planElementRead`、`NodePlanner::planRowReads`、`NodePlanner::planAggregateWrite`、`NodePlanner::planCaches`；`lib/transform/grhsim-partition/cones.cpp` · `isRead`；`lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`lowerWrites`、`emitCache`。
- **相关代码** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::planSelect`、`LocalRules::expressionWidth`、`LocalRules::expressionRegion`、`LocalRules::commonValue`、`LocalRules::simplifyReadResult`；`lib/transform/grhsim-simplify/local-rules.hpp` · `localOperands`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`Lowering::projectedRead`、`Lowering::write`、`Lowering::value`、`Lowering::predicate`。

### P-14 规划值和状态的活动行及续轮

- **单条件大数据块**　若一个已证明的边界条件为零即可禁止全部写，且能去掉至少 64 个数据或状态订阅，则允许跨过扇出收益筛选。仍要求无外部读者、无混合任务并通过独立零值证明。
- **反馈与即时任务**　反馈累加箱有局部状态读时，可放宽收益筛选并使用至多 8 个边界。对常使能写，限本箱内、同声明、单写口、无掩码的二态标量。数据是 `add(read(r),delta)` 或交换两个输入的同型加法，其外可有最多 8 层同型选择器，沿假臂到达加法。把所有一位选择端和增量加入待证明集合。例如 `mux(reset,0,mux(clear,0,add(read(r),d)))` 在两个控制量与增量 `reset,clear,d` 均为零时保持原值。校验器从边界正向传播零值与所保持的声明，禁止另一个写口覆盖该推论。即时任务省去至少 64 个来源时可免扇出筛选。只含终止或报错任务且省去至少一个来源的箱仍要求每个边界扇出至多 32。

- **使能保持激活**　仅在 `event-two-layer` 的 `gsim-byte` 路径且关闭动态计数、性能计数、状态采样和溯源时规划。候选箱的 `sn_event` 只有一个规范边沿检测器，排除系统函数、固定点和解码族所在箱。分为两类互斥候选：（1）写候选：不含调用，每个写口的操作数依次为该检测器的脉冲、使能、可选的数组下标、数据、可选的掩码，只接受寄存器的标量或数组写口，目标无 NBA 且唯一写箱为本箱；（2）即时任务调用候选：不含写口（允许分段箱），每个副作用操作均为无结果、非延迟显示、过程非 `initial`/`final` 且首槽为该检测器脉冲的 `systemTask`，其调用条件可来自箱内表达式。两类候选的其余成员均只能是可局部删除的纯计算或状态读，结果不得成为边界、输出或被箱外使用。
- **使能集合**　从每个写使能或即时任务条件沿箱内定义至多回溯 10 层，在非本箱产生的非常量持久边界停止。只接受 1～64 位二态逻辑标量。集合全零须能推出每个写使能或调用条件为零，或对应单写口保持原值。赋值、静态切片、归约或及与零不等比较可沿数据端继续。按位与、逻辑与和假臂为零的选择器可取一个充分因子，优先全部来自至少 8 行的解码族，其次依次比较最大扇出、边界数、扇出总和及边界编号序，取较小者。按位或和逻辑或要求两侧均成立并取并集。反相、直接状态读、未经上述反馈证明的常使能及无法证明的写口拒绝优化。各写口或任务的集合并为 `E`，通常要求 1～4 个不同边界，反馈累加箱上限为 8。
- **收益筛选**　通常每个 `E` 成员至多 32 个消费箱，限写箱的输入、与、选择器或至少 8 行的解码结果。去掉 `E` 与常量后，按不同边界及读状态计数。若 `E` 全来自上述解码行，至少省去 2 个来源。其余箱至少省去 4 个来源，且其中一个来源只有本箱读取或至少有 8 个读箱，省去 64 个以上来源时免查读箱数。有三类例外。含反馈累加器且读取状态的写箱可用至多 8 个边界，不检查扇出或省去来源数。能省去至少 64 个来源的即时调用箱免查边界类型和扇出。若箱内所有调用均为 `fatal` 或 `error`，省去至少 1 个来源且每个边界至多 32 个消费箱，也可采用该集合。这两类调用均仍受 4 个边界的限制。扇出只用于估计收益。解码器的一热性限制同时选中的行数，地址保持时同一行仍可连续有效。
- **活动行**　`ActivityPlan::stickyEnable` 按箱记录 `E` 的有序边界编号。该箱只出现在这些边界的读者掩码中，从状态读者及固定叶和动态地址读者中移除。保留写者、完整的调度依赖以及所有数据的持久存储。例 `write(posedge, bank_wen & sel, data)` 取 `E={sel}` 时，`data` 和 `bank_wen` 变化都不唤醒本箱。只要 `sel` 为真，箱在每个对应边沿执行并重新置位，仍检查完整写条件。R-06b 在分段前后都把整个私有参数或数据锥放在同一守卫内。含共享结果的生产箱仍按原边界发布。初始化和置位见 E-19、E-21。
- **相关代码**　`lib/transform/grhsim-partition/shape-decisions.hpp` · `StickyLimits`。 `lib/transform/grhsim-partition/sticky-enable.cpp` · `planStickyEnables`、`EnablePlanner::trace`、`EnablePlanner::profitable`、`EnablePlanner::plan`。 `lib/transform/grhsim-partition/skeleton.cpp` · `buildActivityPlan`、`appendStateWordMasks`、`planLeafReaders`。 `lib/transform/grhsim-partition/shape.cpp` · `planShape`、`planStorageAndScopes`。

- **与缓存的关系** P-13 的装载缓存只替换箱内读取。65～128 位缓存要求当前节点不超过 1024 个成员，并排除 `planElements` 标记的元素值。成员数限制不能排除因源码预算而分段的节点。读写都在同一段时，缓存保留在段内。多个切片复用一个宽边界槽时，活动行仍按原边界规划。

- **做什么** 将通知目标折成按槽排列的活动位行，选择内联掩码或共享表，并标出精确模式必须再求值一轮的情形。每个活动字覆盖 64 个 Compute 槽。
- **何时适用** 值行按登记的消费者过滤，普通箱保留成员实际从运行时操作数读取的槽，使能保持箱只保留 `E` 对应的槽。`isEvent` 分类的事件操作跳过首槽的门，锁存写保留使能槽，延迟显示只检查去门后的调用使能。`event-two-layer` 排除值发布者自身的 Compute 槽。状态按过滤后的 Compute 读者和全部写者的并集计目标字数，正好只有写者身份的自身位从该写口的通知中扣除。NBA 写使用无槽哨兵，按整行读写者置位。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 值有 1～8 个目标字 | 按字号内联掩码。 |
  | 值有 9 个或更多目标字 | 按边界顺序对相同 `(word, mask, backward)` 行复用索引，散列每步旋转 7 位再异或，碰撞时比整行。后向全零的行每字存 2 项，只按变化掩码置位。含后向位的行每字存 3 项，判变后置整行读者掩码并检查新增后向位。 |
  | 状态有至多 8 个目标字 | 内联读写并集，去掉只有写者身份的自身位，零字省略。 |
  | 状态有 9 个或更多目标字 | 连续表项存 `(word, readers OR writers)`，区间为 `[begin,begin+2*count)`。写者字以 `~writerBit OR readers` 屏蔽自身，其他字保留。NBA 用无槽哨兵，保留全部位。精确模式有更早字或写者字仍有后向位时用 `activateBackwardState`，前缀含所有更早字，有同字后向位则也含写者字。 |
  | `event-two-layer` 活动与 `again` | 从 v2 的 `Boundary.consumers` 与 `State.readers/writers/nba` 恢复通知。值行仅含其他箱内的实际 Compute 读者。使能保持箱只订阅 `E` 中的值，仍参与状态写者掩码。按 Compute 槽序与 `sn_event` 建立逐字 `topWordMask`。Compute 的续轮掩码取通知目标、`topWordMask` 与截至发布槽的位的交集，NBA 取通知目标与 `topWordMask` 的交集。两者均在交集中出现 `0 → 1` 时产生 `again`，其余目标仍保留活动位。 |
  | `event-two-layer` 的 `need_event` | 按 Event 锥操作数标记直接读取的输入和锥外 Compute 边界，按 Event 锥读口标记状态。改值即请求重新采样 Event。手工检查点的可观察边沿脉冲另外登记，在检测器命中后请求清零确认。 |
  | 旧精确续轮的值变化 | 有 Compute 生产者才计算后向位：更早字全字、同字至发布槽且含自身、更晚字为零，均与读者交集。只有新增有效后向位请求续轮，E-08 汇总各活动字的续轮请求。Event 使用了锥外 Compute 值且脉冲不可观察时，判变后要求 Event 重采样，即使没有 Compute 读者。 |
  | 旧精确续轮的状态变化或有门调用重新激活 | NBA 写、Event 读状态或脉冲可观察，任一使状态变化强制续轮，否则取新增有效后向位。求值入口的收敛条件见 E-05，通知与重新激活见 E-19。门控副作用调用仅在精确且脉冲不可观察时以自身后向位重新激活，其余重新激活只置活动位，可观察脉冲的确认轮由实际状态改动触发。传统状态通知直接置 `changed=true`。 |

  事件模式从检测器结果沿值用途追踪脉冲。若读入下游检测器、外部效果或状态写的数据路径，或供输出和 inout 的 `out`／`oe` 使用，则脉冲可观察。非锁存写及调用的槽 0 是门，且纯组合链只有到达上述用途才算可观察。旧精确模式仍沿 Event 内非检测器的使用传播，在其他数据用途出现时标记脉冲可观察。FixedPoint、Output 及写入独立于 Compute 存储的 Event 发布绕过边界传播，无掩码、无表且无需 Event 重采样时走普通存储。解码族使用自己的逐结果偏移及掩码表，仅发布变化的旧、新行。单个写口的多叶变化合为一次状态通知，节点内的重复通知可按 P-18 集中发布。
- **按写口选择数组行**　两层事件模式仅在读写坐标都完整、静态且在界内时证明两叶不相交。写入 `a[k]` 时，保留同叶和地址未知的读者及全部写者。过滤行不超过 8 字时直接内联。更长的行若读写目标并集减少至少 4 位，或剩余不超过原并集的 75%，则按计算顺序把 `(word, readers OR writers)` 序列追加到声明表后，相同序列共享偏移。每写口单独保留读写身份以计算自身位和后向续轮。动态写、整行写与整数组写使用声明行。
- **按位选择读者**　`planReaderBits` 对二态无形状的 2～4096 位逻辑值，按实际读取的计算槽合并静态切片及同宽常量按位与的位域。其余用途覆盖全宽。读口还须发布完整边界或输出时，状态端保留全宽。状态写者不参与裁剪。宽于 64 位时每个掩码位代表一个 64 位分段。内联行最多 8 字、8 种局部掩码。窄值要求所有候选读者都能裁剪，超过 8 位且有多种掩码时还须至少 4 名候选读者。仅普通两层事件字节调度启用，状态切分、采样、动态计数及性能计数沿用完整通知。
- **参数** `inlineActivityWords=8`。`grhsim-partition-shape -round-continuation=legacy/precise` 默认 `legacy`，`emit.py --round-continuation` 和整机 `--event-staged-round-continuation` 缺省省略，`GRHSIM_EVENT_ROUND_CONTINUATION` 默认空。活动字寄存器选项见 P-25。
- **例子** 槽 10 发布已变化的值，普通槽 3、4、20 实际读取。事件模式为三个槽都置位。若槽 3 为 `G`、槽 4 和 20 为 `⊤`，只有槽 4 从未活动变为活动会置 `again`。若 Event 锥也读取该锥外值，这次变化同时置 `need_event`。
- **代码位置** `lib/transform/grhsim-partition/skeleton.cpp` · `activityReads`、`wordMasks`、`throughSlot`、`observesEventPulses`、`buildActivityPlan`、`appendStateWordMasks`、`ActivityPlan::stateMask`、`planStateTableChange`、`planStateActivityTable`；`lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`。

### P-15 划分锥作用域并选择值存储和输出绑定

- **做什么** `PlanStorageAndScopes` 划分 Event 与 Output 锥的作用域，依据跨块使用、外读和公开类型分配持久槽与局部槽，并选定公开输出的主槽、镜像及发布时间。
- **直接时钟判定**　事件双层模型从只供检测器读取的无符号二态一位图输入中选择上升沿脉冲读者数最多的一个。其余输入沿及已经稳定的派生信号沿在仅主时钟翻转时均为零。以两位掩码表示上升、下降两种转移，逐个投影检测器及其二输入或树。主时钟有组合读者、脉冲作为数据或另一个检测器的输入、双向端口、事件分块、采样或计数观察时回退。其他输入按位宽规范化后与持久槽比较，宽于 64 位时先整体判等。只有事件锥完全由主时钟的一对检测器或单个上升沿检测器组成时才继续检查下降沿延后条件。
- **延后判定**　进一步排除锁存写、系统调用及非直接触发的写口。从所有输出逆向跟踪组合操作、数组寻址及状态读，遇到下降沿写入的状态便保留即时求值。时钟触发的写口构成边界。例如 `negedge` 写入内部寄存器、仅在 `posedge` 被另一寄存器采样时可延后，直接输出前者或将它用作分频时钟时不可延后。调试观察器在读取状态前同步，不参与判定。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 已定序的 Event 或 Output 锥 | 沿本阶段计划顺序连续分块，每块至多 `maxFunctionOps` 个原图操作，块数向上取整，空锥为零块。无持久槽的结果在块入口声明。块尾记录累计形态语句数，相邻块尾可相同。至少两块时 E-06 按既定块尾生成独立作用域函数，零块或非增量单块沿用统一阶段路径。Event 在轮首采样，Output 在收敛后运行。 |
  | `event-two-layer` 的多块 Event 锥只含边沿检测、状态读和纯运算 | 按计划块号建立状态到读块、外来值及跨块值到读块的有序去重表。同块使用、常量和字符串字面量不登记。块执行后按各持久槽判变，只唤醒该值的后继读块。 |
  | 增量 Event 多线程且未开启动态计数和状态采样 | 将汇点每 clamp(检测器数 / N, 1, 64) 个分给当时操作数最少的线程，逆向传播归属。多线程共用的定义和其祖先放在公共前缀。各段内按是否依赖输入或边沿检测器稳定分组，后者排后。各段独立分块，首块号向上对齐到 512 的倍数。持久槽和读者表均使用实际块号，空洞不分派。 |
  | Event 和 Output 叶作用域 | 同一叶内只累加读块、端口批和输出请求，返回前按目标字合并一次。调用者清位后才调叶，叶返回后才读下一位，故同字及跨字通知都可见。 |
  | `event-two-layer` 关闭活动驱动输出，Output 操作数目或端口发布语句数严格超过块上限 | 仅当全锥为状态读或纯运算时对 Output 建相同的读块表，采样或有副作用的系统函数保留全量路径。另按 `afterOutput` 顺序每 `maxFunctionOps` 项分一批，双向端口的输出和使能各占一项。为非常量源登记端口批。独立重算的值只从本锥通知其读者。 |
  | Compute 边界、图输入、DPI 调用结果、`effect=sample` 的系统函数结果及解码行 | 分配或复用持久槽。先处理输入。单线程按计算槽顺序分配普通成员和解码行，状态按末写者的槽号稳定排序，无写者取最早读者，均无则排在末尾。多线程按线程和线程内步骤分配计算槽，状态按末写者位置排序。声明、波形和后门编号独立于物理位置。事件模式按 v2 有序成员和 `sn_event` 识别混箱发布，不依赖旧 `NodeKind` 或 `node.gate`。含写口／调用的混箱中，对外可重算的纯值按 E-19 发布到对应 Compute 边界槽，未形成边界的私有纯值保持局部。边沿 DPI 的返回值及 output/inout 结果使用调用保持槽，仅在调用执行时更新。每族解码行占连续 `std::uint8_t` 槽。 |
  | 双缓存组且已有宏任务，无状态分片、无按需计划 | 保持初始写线程分区。在各线程内按同任务、同线程其他任务、同组其他线程、跨组四档稳定重排。计算箱取所有边界消费者中最远的一档，Event、Output、NBA 外读归最后一档。状态以末写者为基准，统计所有写者和读者，有 NBA 也归最后一档；无写者的状态仍排在末尾。只改物理槽次序，不改变任务、发布或运行时重排。 |
  | Event、Output 的结果跨本锥的块、被本锥外读取，或是 Event 结果且有分图边界 | 分配或复用本阶段持久槽。Event 外读包括事件检测结果及 NBA 全部操作数；活动驱动输出开启时也包括公开输出和延迟显示的槽 2 起的数据。Output 外读始终包括后两类。Compute 优先用自己的同值槽，再借 Event 同值槽。共享 Event/Compute 定义且两边均有槽时分别采样。事件模式 Output 对共享 `ValueId` 的重算拥有独立本地或 Output 持久槽，即使同值同时有 Compute 边界槽，也不得读取或覆盖 Compute 槽。收敛后发布按来源取 Output 槽、真实跨相位 Compute 槽或顶层输入槽。 |
  | `event-two-layer` 存活箱的 `sn_event = G` | 将 `G` 的每个规范检测器结果加入 Event 外读集合。写口或调用提供的自身事件、纯组合箱继承的读者事件都按同一规则分配持久脉冲槽，由 `p_event()` 写入。同一检测器可供多个箱读取。 |
  | 结果无持久槽、局部计划仍保留 | 按阶段和守卫声明局部槽。移入写守卫的结果在守卫中声明。分段后实际跨段引用的局部结果进帧，独立写守卫的专属生产者仍在守卫中声明。 |
  | 开启活动驱动输出 | 为公开端口按值建发布记录，包括 inout 的 `_out`、`_oe`。无定义的值属输入，Event 定义属 Event，其余属 Compute。无延迟发布、同值尚无直写、且非解码行时，第一个公开类型与私有存储类型相同的成员兼作主槽，其余登记为镜像。普通结果在目的槽等于该值的 Compute 持久槽时更新发布记录，输入和解码行走专用路径。 |
  | 活动驱动输出开启，且图中存在任意 `dpicCall` 或名为 `finish`、`stop`、`fatal` 的 `systemTask` | 全部输出延迟至收敛后发布，同值端口共享一个脏位。任务名可带一个前导 `$`，这项决定与任务运行使能无关。回调读取的是上一轮已发布的端口。 |
  | 活动驱动输出关闭 | Output 锥结束后统一写端口。`event-two-layer` 固定关闭活动驱动输出，普通端口及 inout 的 `_out`、`_oe` 均在 Output 收敛后发布。延迟显示实参按其 Output 重算值或 Compute 保持发布值读取，语句在收敛后按序执行。 |
  | 输入值是数组且复用同型活动驱动输出作为直写槽 | 采样时按公开数组各轴读取，对扁平目的槽逐叶比较并仅写变化叶。普通数组输入逐叶比较并赋值，无形状输入按标量判变。每次求值采样一次，任一叶变化时在采样后通知一次并处理适用的镜像。 |

- **参数** 活动驱动输出取 `schedule.cones.activityDrivenOutputs`，入口及默认见 P-02。形态块大小取 `-max-function-ops`，默认 64，见 P-23。分段选项见 P-23。
- **例子** Event 成员依次计算一位 `u=bitXor(clk,g)`、`v=bitOr(u,reset)`、`e=edgeDetect(v; posedge)`，上限取 `2` → 前两项成首块，`u` 存在首块、`v` 取得跨块持久槽。另有 `r=add(a,b)` 的 8 位结果接同型 `outA,outB`，开启活动驱动输出且无外部观察任务 → `outA` 作主槽，变化时写镜像 `outB`，添加 DPI 调用则改为共用脏位的收敛后发布。
- **代码位置** `lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`planBlockReaders`、`planEventBlocks`、`planOutputBlocks`、`blocks`、`lowerCone`、`addConeFields`、`localValues`、`segmentValues`、`SegmentLocals::finish`、`externallyObservesOutputs`、`afterOutput`；`lib/transform/grhsim-partition/passes.cpp` · `runShape`、`runVerifyPlan`。
- **相关代码** `include/transform/grhsim-emit/shape.hpp` · `Shape::outputPorts`；`lib/transform/grhsim-emit/shape.cpp` · `mergeCone`、`Lowering::storage`、`Lowering::publish`、`inputCode`、`lowerDeferredOutputs`；`lib/transform/grhsim-emit/skeleton.cpp` · `addCone`。

### P-16 选择聚合表示与元素搬运

- **做什么** `PlanStorageAndScopes` 从使用者和位布局选择位串或元素表示，再按存储形状、对齐和位宽选择聚合读、拼接和常量的搬运方式。叶序从低位到高位，原索引和跨边界语义保留。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 根图的 `concat` 或 `assign` 首结果宽 >64 位。拟改表示的值是无形状 Logic，有用户，定义为这两种运算，且排除外部端口、输出和 inout。`assign` 的源须是同总宽 Logic。所有用户也须是这两种运算，`assign` 的结果需同宽；递归求得的用户叶宽均非零、一致并整除值总宽 | 将该值的存储形状设为 `{总宽 / 叶宽}`。递归遇到有形状的 Logic 值直接取叶宽，即使该值是端口、位宽 ≤64 或无定义或用户；固定点内图不参与分析。 |
  | `sliceArray`、局部直读或 `sliceArray` 投影，以及带形状和索引且无需打包的状态读 | 无形状结果直接取偏移处的单叶，有形状结果 ≤16 叶逐叶构造，>16 叶借用源数组的连续指针。越界时取同型零值，借用形态取 lambda 内静态零行的指针。借用只持续到当次发布，写入用 `std::copy`，需要判变时比较全部叶。标量状态或无索引整状态直接转发。 |
  | 无形状 Logic `concat` 结果为 33–64 位，且实参数等于结果位宽、所有实参均为一位标量，按 E-11 折叠相邻同位后仍超过 8 项 | 选择 `BitGroups`，按最多 16 个一位实参组装成局部 32 位无符号字，再将各字并入结果，避免将 56 路位比较扁平地交给 Clang SLP 向量化。其他拼接形态按下列常规规则选择。 |
  | 存储形状不同且 S-16 未直接转发的 `assign`，至少一端有形状且位段重叠的 `sliceStatic`，或带索引的数组状态读打包至宽过源叶的无形状 Logic | 在两端均为 Logic、叶宽各 ≤131,072 位、目标叶数和源覆盖叶数各 ≤16 时展开投影。若一端是 ≤64 位标量且另一端为叶宽 ≤8 位的数组，两个叶数上限均改为 64。局部行读的独立预算仍为 16 叶。其他走零初始化临时量加 `grh_runtime::copyBits`。源覆盖叶数为 `ceil((from % 源叶宽 + count) / 源叶宽)`。`assign` 展开宽取两端总宽较小值，回退取目标总宽；`sliceStatic` 按重叠位段起点和长度；状态打包都取结果总宽，越界取零。局部计划已选择的位段投影直接展开。 |
  | `concat` 输出无形状，结果宽 >4096 且 ≤131,072 位，所有源存储均无形状 | 先按相邻高低项建立配对树，奇数尾项晋级，最终剩一项直接赋结果。 |
  | `concat` 输出无形状、未选配对树，结果宽 >64 且 ≤131,072 位，实参 ≥64 个且各为 ≤64 位无形状存储 | 从最低位实参向上汇聚到 64 位字，满字移入结果，跨边界的高位结转，最后并入非空尾字。 |
  | 其他无形状结果的 `concat` | 按实参平铺。位串源转宽、移位、并入；数组源在目标总宽和源叶宽均 ≤131,072 位且源叶数 ≤16 时展开打包，其他用 `copyBits`。 |
  | 有形状结果的 `concat` 或 `arrayCreate`，实参列表非空且所有实参均为同一 ValueId，源存储为与目的叶等宽的位串，重复次数等于目的叶数 | 结果用一次 `.fill`。 |
  | 部分相同的有形状 `concat` 或 `arrayCreate`，连续至少 8 个实参对应同一标量 ValueId、与目的叶等宽且起点对齐 | `repeatedLeaves` 按写入顺序确定长度。`concat` 从末参向首参扫描，`arrayCreate` 从首参向末参扫描。零值仍允许省略，其他重复段用 `std::fill_n` 写入已有结果。 |
  | 有形状的 `concat` 未选重复填充 | 自最低位实参起累积偏移；偏移与目的叶对齐且两端叶宽相同时，位串赋一个叶、数组用 `std::copy` 连续拷贝。其余两端均为 Logic 且叶宽均在原生范围内（≤131072 位）时，源叶数和覆盖的目标叶数各 ≤32 选 `NativeInsert`。标量写一位叶时允许覆盖 64 叶。覆盖数为 `ceil((offset % 目标叶宽 + 源总宽) / 目标叶宽)`。余下用 `copyBits`。 |
  | 有形状的 Logic 常量 | 按目标符号与位宽解释和调整位模式，未知位压为零。全零取值初始化；其余全叶相同取立即调用的 lambda `.fill`（含单叶）；剩余按低叶到高叶列举。String、Real 和无形状 Logic 走各自字面量路径。 |

- **参数** 常规叶展开界限为 `16`，原生投影和拼接形态宽度上界为 `131072` 位，各变体阈值如上。无独立开关。
- **例子** `t=concat(high:UInt<64>,low:UInt<64>)` 的唯一用户是 `a:UInt<64>[2]=assign(t)` → `t` 用两叶数组，以 `low`、`high` 为叶 0、1。`row=sliceArray(a:UInt<8>[4][17],i:UInt<3>)` → 借用 `a.data()+i*17`，越界借用静态零行；尾维为 16 时逐叶构造。
- **代码位置** `lib/transform/grhsim-partition/shape.cpp` · `ElementPlanner::run`、`ElementPlanner::width`、`storageType`、`shape_detail::planRowRead`、`inlineProjection`、`shape_detail::planConcat`、`shape_detail::planConcatLeaf`、`shape_detail::useRepeatFill`、`shape_detail::planArrayConstant`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`Lowering::arrayRead`、`Lowering::projectedRead`、`Lowering::assembly`、`Lowering::publish`、`projectNative`、`literal`、`parseBits`。

### P-17 选择边界和状态写的变化检测

- **就地状态写**　两层事件 Compute 关闭动态及性能计数时，`useBranchlessStateWrite` 检查二态 Logic 标量或单叶数组（叶宽 ≤64）。逐叶读者可替代共享表及延迟通知，否则这两种发布路径保留分支。扣除仅写者自身后，多站点字用寄存器累加，单站点字直接发布掩码。符合条件时空通知直接存储，有通知则按 P-18 掩码提交。仅唤醒自身、无 Event 重采样及 Output 读块的常使能窄标量保留判变分支，以跳过未改值的计数器存储。
- **标量提交**　`useBranchlessCommitWrite` 要求上述检查通过且无形状。位宽至少 32 且无重采样、输出读块或其他槽读者时，末口仍在终值改变时才存储。例如只唤醒自身的 64 位计数器在空闲周期跳过写回。

- **做什么** `PlanStorageAndScopes` 按值的宽度、形状、公开观察和写入方式选择变化检测，保留原更新顺序、通知与公开发布时机。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 有活动字、表回退或 Event 重采样的 Compute 边界，有活动槽，目的槽为 ≤64 位无形状 Logic 且无公开观察 | 比较形成 `0 − uint64_t(next != 旧值)`，无条件存储，屏蔽通知。目的槽等于该值的 Compute 持久槽且值有输出发布记录时视为有公开观察。 |
  | 其余有通知的发布；或无通知且有公开观察 | 先判变，在变化分支中存储并执行适用的通知和镜像/脏位发布。借用数组用 `std::equal` 比较全部叶、`std::copy` 存储；观察的 Real 按 64 位表示比较。 |
  | 无边界、Output、Event 独立于 Compute 的槽、或无活动通知与 Event 重采样的边界 | 普通存储。公开观察仍先判变；动态变化计数仅对有活动槽且使用自己 Compute 持久槽的 Compute 发布生效。无公开观察而开启计数时先独立累计变化再存储；借用数组无观察和计数时直接拷贝。固定点发布优先执行 E-07 的变化反馈。 |
  | 目的为 >64 位无形状 Logic 或叶宽 >64 位的通用数组写 | 用 `stateDiffers` 比较并在变化时赋值，标量的数据和掩码位偏移为 0。通用数组单叶或等叶宽广播的数据偏移为 0，其余为叶序号乘叶宽；掩码仅在单叶时用 0。无掩码标量直接赋数据，通用数组无掩码且数据存储叶宽等于目的叶宽时直接赋源叶，其余构造归一化写值。锁存写始终带掩码。 |
  | 其余一般写，或局部计划标记有形状状态的 `directArrayWrite` | 用 `next != cell` 判变。一般写先构造归一化的 `next`；单叶直写以数据或按掩码归一化的值作 `next`，此路径不受 64 位界限影响。 |

- **参数** 64 位为固定判据。`-dynamic-counts` 及 `GRHSIM_EVENT_DYNAMIC_COUNTS` 默认 `0`，GRHSIM Python 驱动默认关闭。单叶直写由 `-aggregates` 控制，直接 local pass 默认 `1`，GRHSIM Python 驱动和 Make 无独立转发。
- **例子** 8 位边界 `r=add(x,y)` 的活动读者掩码为 `4` 且无公开观察者 → 用 `change_mask & 4` 通知并直接回写。352 位无掩码寄存器写 → `stateDiffers<352,352>(q,d,0)` 成立后才赋 `q=d`。
- **代码位置** `lib/transform/grhsim-partition/shape.cpp` · `shape_detail::useScalarPublication`、`shape_detail::useBitRangeWrite`、`useBranchlessStateWrite`、`useBranchlessCommitWrite`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::publish`、`Lowering::write`。

### P-18 合并节点内的活动通知

- **同目标通知**　两层事件 Compute 在关闭动态计数时，`PublicationPlanner` 按种类、完整目标字（含后向位）、自读、重采样和输出请求及对应脏块排序分组。仅收集内联的未观察标量值。状态还须关闭性能计数及采样，限标量末口提交和 P-17 无分支标量或单叶数组写。相同目标的标量写和单叶写可混合。表回退另行处理。排除自读行后，每个目标字按实际发布点计数，成组计一次，未成组计全部 n 次。至少两次就使用字累加器。
- **通知成本**　令 n 为站点数，t 为目标字数、重采样与输出请求数及非空 Event、Output、端口脏块列表数之和。归并均要求 n ≥ 2。仅当全为有分支的末口提交时要求 t ≥ 2 或 n ≥ 5。其余按以下条件归并。
  - t ≥ 3 时直接归并。
  - t = 2 时要求 n ≥ 3，或 n = 2 且有非空脏块列表、后向位或无法使用字节累加器的目标字。
  - t = 1 时要求 n ≥ 4，或 n = 3 且目标不是仅置单个前向字节最低位的单字通知（可用字节累加器、无后向位、掩码仅有一位且位号为 8 的倍数）。例如仅唤醒槽 9 的两个站点共用字节累加器，三个站点共用变化位。仅唤醒槽 8 时四个站点才共用变化位。

- **单口通知**　P-17 命中的就地写先按值保存归一化结果，比较旧值后无条件写回，用全零或全一 `change_mask` 屏蔽寄存器字与读块通知。校验器 `checkState` 和发射器共用判据。归并末口的 `commitWrite` 仅按终态判变。无分支提交与普通单叶写共用成本门槛，混合组的 `allCommits` 为假。

- **做什么** `PlanStorageAndScopes` 在 Compute 节点中累积已判变的活动通知，退出节点时集中发布。分段时累积字段进入帧。旧精确模式同时维持 Event 重采样。
- **有序标量提交**　`shape_detail::planMergedWrites` 只处理两层事件 Compute 箱。性能计数、动态计数、状态采样、固定点或 NBA 均禁用。对无形状二态 Logic 且宽度不超过 64 的状态，箱内所有写须为普通或掩码寄存器写，至少两口，首写后无同状态读，首末写之间无外部效果，位置差严格小于 `segmentMaxOps`。资格独立于源码切段。按 E-18 累计，只有末口代表的提交算一个发布点，其他未归并写各算一点。仅有一个内联发布点时无需箱尾活动字读改写。计数模式保留每口原判变。
- **何时适用** 解码族和 NBA 使用专用发布路径。混箱的解码通知与普通发布共用同一活动字，解码行按 E-19 独立发布，普通发布按本规则累积。分派器在节点返回后消费累计通知，每个独立判变点都可贡献结果。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 在本节点生产的边界值中，排除表回退和消费者含生产者自身 `readsProducer` 的整行后，所有目标字合计至多 8 个 | 按首次遇到的字登记累加器，将变化掩码按字 OR 入，节点退出逐字发布，随后处理重复的表通知。精确续轮用该字所有聚合行的后向掩码并集；出现第 9 个目标字取消本节点全部字聚合。自唤醒的行独立通知，供下次消费。 |
  | `event-two-layer` 箱内至少两个内联发布点命中同一字 | 值和状态发布点共用该字的累加器。值发布使用实际读者掩码，状态写使用其写者槽对应的读写掩码。改值后 OR 入各自掩码，箱尾按字置位，并保留当前字寄存器路径。单发布点的字直接置位。 |
  | 共享表行 | 事件模式在箱尾发布每个改值的值回退行或状态行。旧模式只把重复的行归并至箱尾。先发布值表行，再发布状态行，两类各按索引升序。不同值可以共用同一回退行。 |

- **参数** 无独立开关。续轮模式见 P-14，分段见 P-23，活动字存储和动态计数见 P-25。
- **例子** 旧模式同一 Write 节点两写均指向需表回退的 8 位状态 `q` → 任一写判变置同一个状态变化布尔，节点退出才通知一次。
- **代码位置** `lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`planPublication`、`coalescesPublication`。
- **相关代码** `lib/transform/grhsim-emit/shape-internal.hpp` · `appendPublications`、`appendActivityAccumulator`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::publish`、`Lowering::write`；`lib/transform/grhsim-emit/skeleton.cpp` · `ActivityPlan::markComputeActive`。

### P-19 共用写使能并推迟专属数据计算

- **短段选择写**　两层事件 Compute 关闭计数及采样时，连续 2 至 4 口、专属生产者符合 E-18、无省略写、受守卫缓存或解码族，且每口均为标量掩码或无掩码的归并候选或满足 `useBranchlessWriteGuard` 时，先保存一次使能，再无条件计算专属数据，逐口选择写入。联合准备的段内局部量及独立跨段帧字段均值初始化。分段时，联合准备目标或短段的专属生产者含动态地址状态读时保留守卫。跨段使能用布尔帧槽传递，允许在完整语句间切段。例如两口共享 `en`，首口改写使能来源，次口仍取原 `en`。

- **做什么** `PlanStorageAndScopes` 选择可共用使能的相邻写，并将只供该守卫的生产者移入守卫。每个写保留原有顺序、地址和掩码检查。
- **何时适用** 旧模式限 Write 节点的原成员，shape 优先使用 local 的守卫记录，缺少时重算。`event-two-layer` 在阶段三按箱内实际写口建立并发射守卫。S-23 证明使能恒真时跳过共享段和单口下沉。阶段二的 `chargeWork` 使用 `GuardPurpose::PackingCost` 保持原成本估算，包括按每次写分区间、保留常量使能测试和下述旧单口规则。
- **两层事件模式的下沉**　从写口反向扫描，普通写不推进外部效果区间。调用、固定点及其他不可移除的非写操作阻断传播。单结果纯运算或读口须有用途，全部用途均在本箱更后的受守卫数据锥中，排除持久、可见和解码保留值。状态读要求同状态首写不早于目标守卫起点，或在 P-28 聚合的箱中符合 P-18 标量归并且最后一个目标不晚于末写口。例中先读 `q`、算 `q+inc`、按 `clean` 清零、按 `sample` 更新。若清零仅改局部候选，末写口后才提交，读和加法都可进入采样守卫。记录所需归并跨度，诊断模式禁用归并或实际切段上限不足时重算守卫，旧值读留在清零前。装箱估价不使用此例外。
- **联合准备**　仅在两层事件模式的 Lowering 中，逆序合并每个数据用户的写拥有者集合。单写是一个拥有者，共享段按段首计一个。使能、事件、掩码和索引槽阻断下沉。2～8 个拥有者共享的值按最早目标和去重后的 1～4 个非常量使能规范根分块，每块至多 512 个成员。使能在最早目标前已就绪且保持外层，生产者、首末目标同属一个外部效果区间，所读状态的第一次写不早于最早目标，或满足上述标量归并条件。同一目标处先发射使能集合更大的块，各块内部按原序执行。若 `x` 只供 `enq` 与 `wb` 两口的数据使用，就在首口前按 `enq || wb` 计算一次 `x`。
- **独立写口**　两层事件模式不限位宽和纯运算种类，每口至多 512 个生产者，直接用途只能是数据槽。例中 `registerWriteArrayMaskPort(fire,en,i,data,mask)` 依次表示事件、使能、下标、数据和掩码。与 `en`、`i`、`mask` 共享的值保留在守卫前。单写私有值不分配跨段帧槽。共享段只在段首测使能，各口地址和掩码在共享准备后检查。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 旧模式下至少两个相邻写口带相同的 `int64_t` 属性 `grhsim.simplify.state.write-group`，且使能 ValueId 相同。锁存写取槽 0，其余写取槽 1 | 共用一次使能采样。缺标注、非写口、组号或使能改变结束候选段。分段时跨段引用的使能放入帧。两层事件模式在生产者和写口合计至少 16 项时，先保存使能再切段，写组末尾在无条件提交前再切段。整段共用使能时由调用点判断，段内连续的同守卫语句共用外层判断，保留各自作用域与来源行。 |
  | 存在共享段。尚未入守卫的状态读或纯操作恰有一个非持久结果，排除固定点，也排除共享段使能。结果至少有一个用途，且所有用途均在本节点更后的同一共享段。如果是状态读，该状态无写口、首写不早于段首或满足上述标量归并条件 | 自尾向首扩展守卫内生产者，已迁入的生产者也算守卫内用户。段内按原拓扑顺序执行，局部计划省略的生产者不再生成。 |
  | 旧模式或装箱成本估算中写口不在共享段内。沿数据槽逆向查找本节点严格更早的专属定义，每步要求值宽 ≥128 位、无持久槽且仅用于当前消费者的指定槽。锁存写和两种显式掩码写取倒数第二槽，其余取末槽 | 追过 `assign` 的槽 0，可再取一条 `concat`、`arrayCreate`、`combArrayUpdate`、`replicate` 或 `mux`。得到至少一条生产者时，将其按原序移入写守卫。状态读保持原采样位置，旧位置留覆盖校验占位。 |
  | `event-two-layer` 的连续成员区间含有至少两个相同非常量使能的写口 | 箱内共享事件，连续写成员不要求写组标注相同。使用段首标注或 `-enable.index-1`，非写成员或使能变化结束该段。候选中的写仍按原序执行，不将跨副作用或不安全写段强并到一个 `if`。 |
  | `event-two-layer` 中单写或共享段的专属生产者可移到守卫内部 | 结果必须非持久且不属于 `boundaries ∪ cones.visible`，所有用途必须位于目标写或同一守卫段。状态读不得移到同状态的实际提交之后，地址生产者必须留在相应状态读之前；搬移不得跨调用或外部副作用。无法同时满足时生产者留在原位置。 |

- **参数** 无独立开关。旧模式局部写节点计划的 `-effect-nodes` 默认 `1`，GRHSIM Python 驱动和 Make 无独立转发。事件模式的局部守卫规划按箱内实际成员执行。分段入口见 P-23。
- **例子** 写节点的 `u=add(a,b)` 只供相邻同组同使能写之一的 8 位数据槽，且无持久槽 → 在共享使能成立后、两次写前计算 `u`。孤立写的专属 `u=assign(concat(hi:u64,lo:u64))` → 拼接和赋值都移入该写守卫。
- **代码位置** `lib/transform/grhsim-partition/shape.cpp` · `planGuardedWrites`、`writeGroupId`、`shape_detail::writeEnable`、`shape_detail::dataOperand`、`SegmentLocals::finish`、`lowerWrites`、`emitProducer`；`lib/transform/grhsim-partition/local.cpp` · `NodePlanner::planRegions`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::groupWrite`、`Lowering::guardedWrite`、`Lowering::write`。

### P-20 将连续数组写压成表循环或函数批

- **做什么** `PlanStorageAndScopes` 在较长的数组写区间内把相同写体压成表循环，保留写序、使能采样和变化通知。两层事件模式直接发射表循环或逐条写，旧模式使用立即调用的 `noinline` 引用捕获 lambda。
- **何时适用** 旧模式中，原 Compute 节点或单一状态的 NBA 操作列表长度严格大于 `maxFunctionOps`，候选是连续的有形状状态写。R11 的 `event-two-layer` 在 P-13 标记符合条件的直接叶写，由 P-19 规划守卫候选及段内写序。表循环与调用批在 Shape 路径生成。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 普通区间在下个共享段、独立守卫的延迟数据计算、外层缓存入口或段界中止。连续数严格超过上限，或已经分段且连续数至少为 2 | 进入批发射，表循环最少 8 行。 |
  | 共享守卫段内的连续写，在守卫、分段或守卫缓存入口中止 | 可以只收一行交给批发射，成表最少 2 行。 |
  | 批中的一个连续子段，剔除已在外层处理的事件门与共享使能，并参数化可识别持久池索引后，操作数名称列表与写体完全相同且达到成表阈值 | 表列仅存各行变化的池索引，共同索引直接引用；无变化列时按重复次数循环。 |
  | 进入批发射但未收成表的写 | 事件模式逐条生成完整写语句，按 P-23 的成员阈值（默认 4,096）与 512 KiB 源码预算试切段。若不足两段，清空帧、批和前后序，以局部变量重新生成。旧模式每批最多 `maxFunctionOps` 条，批内逐写发射。 |

- **参数** `-max-function-ops` 默认 64 个原图操作。大箱分段缺省值按分图模式选择，入口见 P-23。
- **例子** 一个已进入批发射的普通子段有 8 条同型写，使能和数组索引取不同的池槽，数据池槽固定 → 表只保留使能和索引的两个槽号列，循环按原顺序执行写体。
- **代码位置** `lib/transform/grhsim-partition/shape.cpp` · `storageCell`、`arrayWrite`、`arrayWrites`、`planStorageAndScopes`、`lowerWrites`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::write`、`arrayWriteLoop`、`arrayWriteBatch`。

### P-21 按参数数目选择系统任务描述符表

- **即时参数延后求值**　仅在内存划分会话显式设置 `-gen-accumulate-bank=1` 时复制私有图。设置同前缀的 `BINDINGS`、`NETS`、`HISTORY` 或 `COVERAGE` 时禁用。仅处理单事件门、无结果、使能非常量的即时边沿任务，排除延迟显示、初始和结束过程。操作数 0 为触发脉冲，1 为使能，2 起为数据。逆拓扑移除所有用途均进入此类数据或已证明计数反馈的无符号二态标量赋值、加、除、按位与或、归约或和选择。保留共享输入及非分组状态读，记录原参数次序和逐项类型。私有图不导出为检查点。

- **做什么** `PlanStorageAndScopes` 为参数较多的系统任务选择静态来源表、运行时池基址和调用方提供的参数描述符缓冲区。少量参数逐一构造 `arg`。
- **何时适用** 任务名去掉一个前导 `$` 后须在 E-16 的支持列表内，`procKind` 须允许发射（`final` 被拒绝）。计数为操作数槽 2 起的数据个数加 `sim::kLiteralFormat` 的存在位。运行时格式操作数已在数据区间，FIRRTL `printf` 降成的 `write` 使用字面量属性，空字面值也计一项。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 参数少于 128 | 逐个生成 `arg`，字面格式在首项。 |
  | 参数达到 128 | 字面格式作为独立的静态 `std::string_view` 首项。其余按基址表达式去重，`grh_storage_N[k]` 用池基址加槽号，其他值用自身地址加槽 0，按 Logic、String、Real 选装载函数。 |
  | `monitor/fmonitor` 或 `strobe/fstrobe` | 回调从 Output 作用域取参数。描述符路径分别调用 `showMonitorArguments` 和 `taskArguments`，立即任务也用 `taskArguments`。 |

- **参数** 128 项为固定阈值，无独立开关。
- **例子** `write(fire,en,x0,…,x126)` 的 127 个 8 位数据带一个 `sim::kLiteralFormat` → 发出 128 项来源表与 `Argument task_values[128]`，调用 `collectArguments` 填充。
- **代码位置** `lib/transform/grhsim-partition/shape.cpp` · `shape_detail::useTaskArgumentTable`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `taskVerifier`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::systemTask`、`Lowering::taskArgumentTable`。

### P-22 按密度选择解码索引

- **做什么** `PlanStorageAndScopes` 给已分配的互斥等值比较族选择查找结构，输入映射到从 1 开始的命中序号，0 表示无命中。只有命中改变时才清掉旧行并发布新行。
- **何时适用** 常量行按无符号常量严格升序。`event-two-layer` 按 `Node::decodeFamilies` 对箱内每个至少有一行的活跃族独立规划。族可与普通成员或另一族共箱。旧模式由 `Node::decodeFamily` 指定独占的完整族，至少 8 行。输入转为 `std::uint64_t`，`span=最大常量−最小常量`，`offset=输入−最小常量`（无符号）。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `span+1 == 行数` | 在 `offset <= span` 时直接取 `offset+1`，越界为 0。 |
  | 有孔且满足 `span <= 4096` 或 `span < 2 × 行数` 之一 | 在 `offset <= span` 时查槽表，空洞及越界为 0。 |
  | 其余族中行数不超过 512，且能找到无冲突乘数 | 槽数为行数向上取整到二次幂再乘 8。依次试 `0x9e3779b97f4a7c15 × (2i+1)`，`i=0..7`，取输入与乘数之积的低 64 位中最高的 `log2(槽数)` 位作槽号。所有常量都占不同槽才接受，空槽存 0。 |
  | 其他情况 | 用压缩二叉树，各区间按首尾常量异或的最高置位分叉，叶上的完整常量相等才返回序号。 |

- **作用域与存储** 每族全部结果按常量顺序占用连续的持久 `std::uint8_t` 槽，包含仅由同箱后续成员读取的行。局部规划保留这些结果及查找输入的定义。查找输入可取输入端口、持久边界或同箱前序成员的局部槽和跨段帧槽。在该族首个比较的成员位置生成一个语句，标明 `familyId`，主操作和 `additionalOperations` 按族内原成员序覆盖该族。该语句位于同箱输入生产之后及每个同箱消费者之前，普通成员的相对顺序、局部规划、守卫和通知继续适用。
- **参数** 跨度阈值为 4096，密度阈值为 `2 × 行数`，阶段三无独立参数。
- **例子** 16 位输入与 `10,11,13,14,15,16,17,18` 的八条等值比较 → `offset=x−10`，槽表 `{1,2,0,3,4,5,6,7,8}`。`x=12` 时取 0。末值改成 4106 时仍用槽表，最后一项为 8。若事件需求只保留比较 `x==13`，活跃族用 `Offset`，命中序号为 1。在 `[x=add(a,b), 比较族, y=xor(比较结果,c)]` 内先算 `x`，再查找并更新持久结果，最后由 `y` 读取该槽。族成员跨箱时校验拒绝。
- **代码位置** `lib/transform/grhsim-partition/shape.cpp` · `planDecoder`、`planDecoderLookup`、`hashDecoderRows`。
- **相关代码** `include/transform/grhsim-emit/shape.hpp` · `DecodeShape`；`lib/transform/grhsim-emit/shape.cpp` · `lowerDecoder`、`decoderLookup`。

### P-23 按规模切分连续语句、超节点和调用

- **做什么** 按独立的 `segmentOps` 切分超节点成员，并按 `maxFunctionOps` 切分其余有序工作。`PlanStorageAndScopes` 规划连续 Compute 函数段和跨段帧，`PlanSkeleton` 将长阶段语句或调用列表规划成连续批次和调用树。两步保持原执行序，既定段函数作为下一步的调用项。
- **何时适用** 开启 `segmentLargeSupernodes` 后，有效成员数严格大于 `segmentOps` 的箱进入分段路径。省略 `-segment-max-ops` 时，`event-two-layer` 状态边界分片的 `segmentOps` 为 1,024，其余两层事件模型为 4,096，旧模式仍为 `maxFunctionOps`（默认 64）。事件模式下，省略项、延迟或共享准备的原位置均不计入有效成员数。有效成员数在预算内的箱若生成文本超过 512 KiB 或含 `loadBitIntLimb` 的语句超过 512 条，也重新按分段路径生成。混箱解码查找作为一个完整语句，包含主操作和 `additionalOperations`。各段共用原事件门和活动位，已聚合的通知在整个节点尾发布。骨架消费保留的段界，E-06 写出函数与调用。

  骨架分批覆盖输入、存储初始化、Compute 活动字调用和既定分段调用、NBA 写语句及状态调用、固定点体、Event／Output 作用域调用和输出效果。NBA 只纳入非空状态。活动驱动输出分别省略空 Output 和空输出效果入口。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 旧模式遍历到非零且整除上限的原成员下标 | 尝试切段。数组写收集至多到当前段尾，遇守卫或需独立生成代码的缓存入口则截断。 |
  | 事件模式按发射语句切段 | 只统计非空白语句，保留校验占位，将空段并入相邻段。以 4 为上限时，两个占位加五个有效语句分成 4 和 1。试切后不足两段时，撤销帧和段界，按未分段路径重新生成正文。长写组边界见 P-19。 |
  | 事件模式的既定段继续增长 | 引用渲染前按 512 KiB 估算追加段界。每段至多 512 条含 `loadBitIntLimb` 的语句，避免长切片链引发编译器约束消除耗时。局部声明和帧引用展开后文本可更大。段界落在完整语句间，长守卫段各写语句共用已采样使能。大型组合数组更新按原序分段修改私有累加数组，末段一次发布结果。其他不可拆分的单条语句可超过预算。 |
  | 事件模式的最终叶段完整落在同一共享写使能覆盖的连续语句范围内 | 该范围从使能赋值后开始，包含受它保护的候选数据准备与写体。段调用读取先前保存的帧布尔值，段内保留各语句的局部作用域。含使能赋值、其他条件或无条件工作的混合段按原顺序调用。 |
  | 最终段尾数至少为 2 | 以已生成语句数记段尾，省略、缓存、守卫及数组写展开可改变实际语句数。按实际引用让同段临时值留在段中，跨段局部值使用 `frame.`，持久值沿用原槽。事件模式的同类型跨段局部值可复用帧槽，前一值的末引用段结束后才分配给下一值。不足两段时清空帧、批和前后序，重新生成普通节点。 |
  | 待分批项数严格大于 `maxFunctionOps` | 按该上限连续装入 `*_batch_0_N` 叶，调用层按 `max(2,maxFunctionOps)` 递归分组。计数单位为 `splitBody` 收到的原子语句或调用，包装入口的初始化、返回和空指针守卫另计。状态导出由单个 `const` 入口按 E-21 遍历描述符，表项不参与分批。 |
  | Event／Output 已有两块或以上，或 Compute 节点已有段界 | 批处理作用域调用或既定段函数调用。事件模式 Compute 段调用的批次预算为 `min(64,maxFunctionOps)`，Compute 活动字调用的批次预算为 `min(256,maxFunctionOps)`。至多一个 Event／Output 块时保留整个阶段作用域。 |

- **参数** 省略 `grhsim-partition-shape -segment-large-supernodes` 时，Shape 从已读取的调度模式取缺省值，`event-two-layer` 为 `1`，旧模式为 `0`。显式 `0` 或 `1` 在两种模式下均优先。省略 `-segment-max-ops` 时，`event-two-layer` 在状态边界分片时的成员阈值为 `1,024`，其余两层事件模型为 `4,096`，旧模式沿用 `maxFunctionOps`。显式正整数通过独立 `emit.py --segment-max-ops`、整机 `--event-staged-segment-max-ops` 和 Make 的 `GRHSIM_PARTITION_SEGMENT_MAX_OPS` 转发。独立 `emit.py --segment-large-supernodes`、整机 `--event-staged-segment-large-supernodes` 和 Make 的 `GRHSIM_PARTITION_SEGMENT_LARGE_SUPERNODES` 转发显式开关，缺省省略。Shape、Skeleton 的 `-max-function-ops` 默认 `64`，须为正整数，并继续控制批处理。对应独立 `--max-function-ops`、整机 `--event-staged-max-function-ops`、Make 的 `GRHSIM_EMIT_MAX_FUNCTION_OPS`，整机入口上限 `2147483647`。固定求值入口的 `-max-eval-rounds=N`、`emit.py --max-eval-rounds`、整机 `--max-round`、`GRHSIM_EVENT_MAX_EVAL_ROUNDS` 在 pass 和独立入口默认 256。整机通用脚本默认 100000，香山、ROB、LogPerf 包装默认传 256（E-05）。直接 `-max-fixed-point-rounds=N` 默认 256（E-07）。
- **例子** 开启分段且上限为 `2`，节点顺序为 `x=bitAnd(a,b)`、`v=bitXor(x,c)`、`y=bitOr(v,d)`，输入与结果均 8 位且 `y` 外发 → 第一段计算 `x,v`，第二段通过帧中的 `v` 计算 `y`，`x` 留在第一段。
- **代码位置** `lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`lowerWrites`、`limitSegmentSource`、`segmentValues`、`SegmentLocals::finish`；`lib/transform/grhsim-partition/passes.cpp` · `PartitionPass::runShape`、`applyShapeOption`；`lib/transform/grhsim-partition/skeleton.cpp` · `planBodyBatches`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `renderSegmentStorage`；`lib/transform/grhsim-partition/verify-plan.cpp` · `verifyShape`；`lib/transform/grhsim-emit/skeleton.cpp` · `splitBody`。

### P-24 按资源预算分片活动表及划分翻译单元

`-max-tu-bytes` 限制单个翻译单元的估算源码字节数，默认 524288。单个不可拆函数可超出预算。纯字级操作按普通数据依赖进入分锥，所有选择数据均参与依赖，禁止仅按选择条件建边。

- **做什么** 使用同一表项预算，把活动表切为可装入翻译单元的连续片，再将活动表和函数分别按原序贪心分组，登记各组的起点和数量。
- **何时适用** 由 P-14 选中回退的活动行。存在值回退行即生成普通偏移表及项索引函数，普通项可为空；至少一行有后向位时另生成后向表。分别累计各行的起止偏移，另一种格式的行以相同起止偏移表示空行。存在状态回退行时才生成状态项表。
- **变体**

  | 日程步及条件 | 结果 |
  | --- | --- |
  | `PlanSkeleton`，活动表无项／单片／多片 | 普通值行和后向行共用行号。索引函数分别返回 0、直接下标、通过静态片指针数组按商和余数取项。单片的直接访问定义在模型私有类内，调用点可内联，表数据仍独立定义。 |
  | 函数 | `Skeleton.functionGroups` 每组至多 `maxTuFunctions` 个函数。每函数以 128 字节加函数名和参数串长度起算，每条语句再加正文长度和 8 字节；`straight` 每正文换行再加 4 字节估计缩进。固定点函数和分段函数再计一份自身估算长度，每处至少 8192 位的原生宽整数类型另计位宽除以二的字节数。额外估算量也用于安排编译顺序。加入下一函数后若超过 `-max-tu-bytes` 即收组，首项可独自超限。`gsim-byte` 在 `p_input`、`p_nba` 和冷区起点强制换组。依次排 `eval`、输入、事件、`p_compute` 与两个分派入口、各批及首次调用的共享函数、NBA、输出、活动函数和表索引。多线程按归属线程排批，非冷的直接外提箱和子段随首次调用排入该批之后。其余外提箱、初始化及导出等接口放到后部。支持共享时，含即时任务且保持激活的箱若有至少 64 个成员，正文和子段标为 `cold`，集中到末尾并在冷热交界另起翻译单元。各阶段入口在分批助手之前。写为 `<stem>_tuN.cpp`，组号从 0 起。 |
  | 活动表 | `Skeleton.tableGroups` 每组至多 `maxTuFunctions` 张表，沿用分片的 `shardSize` 作为总项数预算，恰等于上限可入组，单表超限报错。写为 `<stem>_tablesN.cpp`，组号从 0 起。 |
  | 空列表 | 不建立组。 |

- **参数** `shardSize=max(1048576,maxFunctionOps*maxTuFunctions)` 个 `std::size_t` 元素，要求两参数为正且乘积可用 `size_t` 表示。`-max-function-ops` 见 P-23。`grhsim-partition-skeleton -max-tu-functions=N`、`emit.py --max-tu-functions`、整机 `--event-staged-max-tu-functions`、`GRHSIM_EMIT_MAX_TU_FUNCTIONS` 默认 32，整机上限 `2147483647`，LogPerf 包装的 `LOGPERF_TU_FUNCTIONS` 默认 256。分派默认见 P-25。
- **例子** 1048577 项在默认预算下 → 两片分别有 1048576 和 1 项，下标 1048576 读取第二片首项。两片仍因项数预算分属两个翻译单元。
- **代码位置** `lib/transform/grhsim-partition/skeleton.cpp` · `planValueActivityTables`、`planStateActivityTable`、`activityTableShardSize`、`planActivityTable`、`planMaskRows`、`skeletonAgenda`、`planTranslationUnits`、`planFunctionGroups`、`planTableGroups`；`lib/transform/grhsim-partition/passes.cpp` · `applySkeletonOption`。

### P-25 规划 Compute 活动字的扫描与调用

- **跨投影顺序证明**　`MTaskOrder` 在完整图、Top 和 Sparse 各自的约简前驱表上独立计算传递闭包，对同时保留的任务对取交集。对于 A → B → C，若 Top 只保留 A、C 且没有 A → C 的路径，则 A 与 C 不能共用普通写入字节。B 缺席使相邻两对在该投影中都不冲突，故 E-19 分组须检查组内每一对。证明不改变任务图、槽序或等待表。

- **尾字初始化**　`gsim-byte` 单线程先置位所有槽，末字有空槽时写回末字节的有效低位掩码，余下逻辑字节逐个清零。物理填充不参与位号和掩码计算。例如 11 个槽的首字节为 255，第二字节为 7，第 2～7 号字节为 0。多线程按任务边界拆分逻辑字节，各物理部分直接填入所拥有的位掩码，补齐字节为零。逻辑槽序决定续轮，地址由 E-08 映射，P-34 的任务和依赖不变。

- **保持激活的槽**　P-14 的使能保持箱只有一个门。对具有私有写尾、无分段的箱，`stickyWrites` 保存可证明的索引、半开区间和旁路使能，无法证明有限区间时可保存不变控制位及其预测极性。`verifyWriteControls` 从原成员及合并写口重算并逐项核对。按 E-08 筛选共享段前必须先维持每个已取出活动位的重新置位语义。

- **做什么** 为每个 Compute 活动字选择扫描方式，并决定节点内联、独立调用以及局部活动字何时与成员数组同步。执行槽前清除其活动位，门关闭时保留该位，刚唤醒的靠后槽可在本轮执行，越过的槽等下轮。
- **何时适用** 槽按 `ActivityPlan.slots` 的 Compute 顺序每 64 个分一字。旧模式以事件门文本为键将相同门槽的位按位或，按门文本升序合成资格掩码 `eligible`。空门用 `true`（包括解码族），真门项直接置位，其余以三目表达式选掩码或零；多检测器门按门列表顺序用逻辑或连接。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `event-two-layer` 的活动字资格 | `⊤` 槽的位组成恒真的 `topMask`。按 `sn_event` 将相同非空规范检测器集合 `G` 的槽合成组掩码，各组用 `fired(G)` 选掩码或零，整个边沿部分受 `has_event` 守卫。任一组内检测器命中即 `fired(G)` 为真。尾字只纳入已分配的低位。纯 `G` 字在 `has_event=false` 时资格掩码为零；局部活动字 `switch` 仅纯 `⊤` 满字可省资格掩码。 |
  | 常规 `switch` | 活动位和资格相交才入字函数。每步取 `active_[word] & remaining` 的最低位，清该位并排除本槽及之前的槽。未内联节点写出 `[[gnu::noinline]] void compute_node_N(bool& changed)`。 |
  | 局部活动字 `switch` | 在入口复制活动字，逐槽处理后由更晚的位重建 `pending`，末槽后为 0。满 64 槽且所有门都为真时入口只收 `pending`，其余与 `eligible` 相交。使用值回退表或状态表的节点，以及有结果活动行的解码族，执行前写回已清当前位的字、在节点内以引用更新、执行后重载；独立叶返回 `bool changed`。其余独立叶以值接收字，返回 `std::pair<std::uint64_t,bool>`。 |
  | `straight` | 每组连续 1～8 槽，先测字节组再逐位重读实时活动位。组内有带门槽时组守卫加 `eligible`，带门槽的位守卫也加。启用局部字形态时在节点内引用成员字。一个部分留在字函数内；加入下一组会使非空部分严格超过 24576 字节（组守卫和正文均计）时另开部分，多部分生成非内联函数，各入口以活动字、片掩码和 `eligible` 跳空。单组保持整体。独立节点签名同常规 `switch`。 |
  | `switch` 和 `straight` 选择内联节点 | 这三种扫描均要求节点无分段端点且 `nodeDispatchStatements <= 8`，普通节点按发射语句数加局部省略项、减缓存语句计，解码族计 1。常规预筛要求各语句的 `additionalOperations` 为空。两种 `switch` 在关闭动态计数且开启预算内联时允许附加操作，正文 `code.size()` 之和至多 4096 字节且本字选中正文合计至多 98304 字节，接受后才计入预算。`straight` 始终用常规预筛，另要求含缩进、换行及局部字引用的正文至多 2048 字节。 |
  | `gsim-byte` 内联 | 仅用于 `event-two-layer`。默认内联无分段且各条正文 `code.size()+1` 合计不超过 `gsimByteNodeBudget` 字节的箱，当前默认 32 KiB。每箱有独立的位判断作用域。显式 `-inline-limits=1` 还要求至多 8 条派发语句，并按字节组应用每箱 4 KiB、累计 96 KiB 的正文上限。动态计数沿用小箱判定，忽略单箱字节预算。 |
  | `gsim-byte` 分批 | 每批最多 `min(maxFunctionOps, 256)` 个活动字节。累计各字节组正文（加外层门和跳空守卫前）超过 `gsimByteBatchBudget` 字节时在字边界另开批，当前默认 64 KiB。首字可独自超预算，操作上限不足 8 字节时按上限截断。批函数前按槽序放置该批新生成的共享辅助函数，分段和非内联父函数按槽序统一置于 Compute 分派入口之后，翻译单元仍按 P-24 切分。 |
  | `gsim-byte` 非动态计数、批首对齐 8 字节 | 同门完整单字批维持原门控，其他批在调用前按 `ceil(批字节数 / 8)` 个活动字一起查零。多字批内保留同门完整字的实时逐字检查。例第 16 至 35 字节读第 2、3、4 字，最后一字含补零区。 |
  | 上述对齐批的事件门 | 所有有效槽同属非空门 `G` 时，单字、多字和尾批仅在事件轮的调用侧判 `fired(G)`。门不同且无 `⊤` 时，E-08 的分离事件入口可先判最多 8 项的脉冲并集，批内仍按各门筛选。诊断模式沿用 `has_event`，同门再判该门脉冲。相邻相同外层条件合并，以上两类批均无事件形参。只要有一个 `⊤` 槽，就保留批内所需的事件资格判断。 |
  | 相同外层门或连续无门区内至少 4 个首字对齐的批 | 将相邻且不重叠的字区间分组，优先在 8 字缓存行边界切开，末批跨界时整组最多 16 字。仅非动态计数模式在组首用 E-08 的粗筛，保留每批及批内实时检查。 |
  | `gsim-byte` 独立父函数 | 无局部更新时为 `void compute_node_N()`。只更新续轮时返回 `bool`。更新当前快照时按值接收 `pendingByte`、`eligibleByte`，按值返回 `uint8_t` 快照。两者都更新时以 `uint16_t` 的低 8 位传快照、位 8 传续轮。分段函数可引用父函数的局部状态。批函数有续轮请求时返回布尔值，需要门判断时才接收 `has_event`。 |
  | 启用局部字形态时的通知 | 内联的同字 Compute 通知用 `activeWord`，跨字或非 Compute 通知更新成员字，关闭形态后均用成员字。后向位非零走对应 `activateBackward*`，其余置位。回退表和解码族按行通知访问成员表。动态计数开启时用计数入口。 |

- **参数** skeleton 的 `-dispatch=switch/straight/gsim-byte` 默认 `switch`，`-inline-limits=0/1` 默认 0，对应 `emit.py --dispatch`、`--inline-limits`，整机 `--event-staged-dispatch`、`--event-staged-inline-limits` 和默认空的 `GRHSIM_PARTITION_DISPATCH`、`GRHSIM_PARTITION_INLINE_LIMITS`。`-gsim-byte-node-budget`、`-gsim-byte-batch-budget` 分别默认 32768、65536 字节并要求正整数；`emit.py` 与 Make 分别用 `--gsim-byte-node-budget`、`--gsim-byte-batch-budget`、`GRHSIM_EMIT_GSIM_BYTE_NODE_BUDGET`、`GRHSIM_EMIT_GSIM_BYTE_BATCH_BUDGET` 覆盖。shape、skeleton 的 `-activity-word-registers=0/1` 默认 0，`emit.py --activity-word-registers`、整机 `--event-staged-activity-word-registers` 缺省省略，`GRHSIM_PARTITION_ACTIVITY_WORD_REGISTERS` 默认空，骨架核对与形态一致。shape、skeleton、emit 的 `-dynamic-counts=0/1` 三处同值且默认 0，对应 `emit.py --dynamic-counts`、整机 `--event-staged-dynamic-counts`、`GRHSIM_EVENT_DYNAMIC_COUNTS`；设为 1 时关闭局部字和两种 switch 的预算内联，并保留性能计数。shape、skeleton 的 `-elide-perf-counters=0/1` 默认 1，`emit.py --elide-perf-counters`、整机 `--event-staged-elide-perf-counters` 和 `GRHSIM_EVENT_ELIDE_PERF_COUNTERS` 可覆盖，`WOLVRIX_GRHSIM_PERF=1` 时缺省保留。动态计数优先（E-09、E-18）。
- **例子** 旧模式下槽 0 无门、槽 1 和 2 共用门 `f` → 资格掩码为 `1 OR (f ? 6 : 0)`。事件模式下尾字的位 0 为 `⊤`、位 1 与 2 共用 `G1`、位 3 为 `G2` → 资格掩码为 `1 OR (has_event ? ((fired(G1) ? 6 : 0) OR (fired(G2) ? 8 : 0)) : 0)`。`has_event=false` 时各扫描方式都只可执行位 0，已置位的其余槽继续等待匹配的边沿。
- **代码位置** `lib/transform/grhsim-partition/skeleton.cpp` · `planComputeWord`、`straightGroupEnd`、`planStraightBit`、`planStraightGroup`、`isSmallComputeNode`、`InlineBudget::fits`、`fitsStraightInline`、`planLocalComputeBody`；`lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `gate`；`lib/transform/grhsim-emit/skeleton.cpp` · `addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`、`addGsimByteCompute`、`addByteNode`、`addByteGuards`、`ActivityPlan::markComputeActive`。

### P-26 合并相邻的同活动单元

- **改什么** 两个普通 Compute 组合单元之间有直接的 SSA 生产者到使用者边，且两边全部成员的 `need` 逐位相同，则收缩为一个组合单元。原 SSA 定义、使用及运算身份保留。全零是有效签名。
- **是否合法** 保护外部效果和原子解码族，保留效果区间及已有容量限制。若两个单元之间还有经过第三个单元的依赖路径，收缩会造成环，候选不适用。完整调度仍由 `grhsim-partition-verify` 独立复核归属、依赖顺序、状态读写、效果和边界。
- **私有生产者预留** 可为初始分图中满足 P-04 源节点、唯一读者节点和效果区间条件的外来运算保留容量。目标成员签名须一致，且源节点签名混杂或与目标签名不同，这些生产者无法在 P-26 内化。按运算原权重计预留，合并时将双方的预留计入容量并合计转给新节点。P-04 仍按实际节点和容量执行。
- **值不值** 逐位相同的签名表示两边在相同相位活动，预计陪跑为零。合法候选无条件应用。
- **参数** 直接调用 `grhsim-partition-merge` 时默认关，staged 脚本与 Make 默认开。脚本用 `--same-activity` 或 `--no-same-activity`，整机 staged 入口用 `--event-staged-same-activity` 或 `--no-event-staged-same-activity`，Make用 `GRHSIM_PARTITION_SAME_ACTIVITY`（默认 1，设为 0 关闭）。签名提供样本，零样本模型下跳过。`-gen-partition-activity-reserve-private` 缺省为 0，设为 1 开启私有生产者预留。
- **统计** 记录本步前后的节点数、Compute 直接相连且 `need` 相同的运算对数、初始同节点对数及本步归并对数。终轮按节点对去重，依次归入保护节点、内部签名混杂、跨效果区间、超容量、扣除预留后超容量或存在替代路径。开启预留时单独输出对应的拒绝数。
- **例子** A 产出 `v`，B 读取 `v`，两者的 `need` 都是 `00101100`，合法时同处一个单元。若 A 至 B 还经过 C，则须保留能使 C 正确定序的边界。
- **代码位置** `lib/transform/grhsim-partition/partition.cpp` · `partitionAgenda`、`sameActivityMerge`、`CandidateGraph::prepare`；`lib/transform/grhsim-partition/passes.cpp` · `makePartitionPass`。

### P-27 按活动拆分组合单元

- **改什么** 对每个现有组合单元按 `need` 逐位相等分组。把成员少于下限的组并入成员数最大的组，并列时取原成员序最先出现的组。至少保留两个组才可拆分，每个运算及其 SSA 定义和使用沿用原身份。
- **是否合法** 仅拆分由纯运算或状态读构成的普通组合单元。原子解码族与效果节点受保护，子组保留父单元的效果区间。同一父单元的子组按 SSA 跨组依赖构图，遇环拒绝拆分。完整调度由 `grhsim-partition-verify` 检查。
- **值不值** 以各组成员 `need` 的逐位或为组的预计活动。对每个成员，累计拆分前后少掉的预计活动相位数乘 `size(o)`，得到加权陪跑节省。额外进入按各子组活动相位数之和减父单元活动相位数计，系数 `w_entry=40`。传递按不同 `(值, 目标子组)` 对计数，乘 `popcount(chg(v))`，系数 `w_value=8`。父单元内生产的值计所有新增跨组对，其他 Compute 单元生产的值只计第二个及后续目标子组。`w_guard=1`，此动作增加的守卫数为零。节省严格大于代价时应用。
- **参数** `grhsim-partition-merge -split-activity` 默认关，`-split-activity-min-members=N` 默认 4，取正整数。`partition.py`、`emit.py` 用 `--split-activity` 和 `--split-activity-min-members`，整机 staged 入口用 `--event-staged-split-activity` 和 `--event-staged-split-activity-min-members`。Make用 `GRHSIM_PARTITION_SPLIT_ACTIVITY=1` 与 `GRHSIM_PARTITION_SPLIT_ACTIVITY_MIN_MEMBERS`。零样本模型下跳过。
- **统计** 同活动合并开启时，在 P-26 完成后汇总内部签名数分布和拆分候选，P-27 执行时另记判据为正的候选及实际拆分的单元与成员数。
- **例子** 在下限为 4 时，成员数为 10、7、2 的三个签名组先折成 12、7 两组，再按依赖和判据决定是否落地。
- **代码位置** `lib/transform/grhsim-partition/partition.cpp` · `partitionAgenda`、`splitActivity`；`lib/transform/grhsim-partition/passes.cpp` · `makePartitionPass`。

### P-28 聚合事件效果节点

- **分组上限**　`-gen-partition-max-guard-group-states` 默认 32，正整数覆盖上限，0 取消上限。此限制只作用于跨状态的同守卫效果根。按 `(writerOrder, operation.index)` 排序，规范化恒等拷贝并合并相邻重复守卫。按事件和完整有序元组分桶，元组须含 1～8 个有效非常量守卫，按根序分块独立判环。`[en, reset]` 可与相同元组合并，不能与 `[reset, en]` 合并。`[1'b1, reset]` 整根排除。原始 `same_guard` 分布仍按写口统计。

- **做什么**　`event-two-layer` 先归并同状态同事件写口，再把不同状态间同事件、同规范且非常量守卫的写组按确定顺序分成至多 32 个状态一组，最后按效果顺序归并相邻的同事件同条件调用。同状态写口归并和调用归并不受该状态数上限影响。常量守卫（包括规范根为 `constant` 的 `1'b0` 和 `1'b1`）不参与跨状态写组归并，但同状态同事件写口仍归并。每个跨状态子组独立执行依赖环检查和合并。仅由写节点使用、且只读取本节点所写状态的操作数私有锥整体归入。按 P-02 判定相位使用，Output 本地重算保留该锥的 Compute 私有性，实际跨相位发布仍使该值对外可见。效果成员的共同自身事件作为 v2 节点行的 `sn_event`。
- **例子**　状态 `q` 和 `r` 的写口共用动态输入守卫 `en` 且事件相同，会跨状态归并；守卫为 `1'b1` 时保留两个写节点。`q` 上多个同事件写口即使共用常量守卫 `1'b1`，仍按 `writerOrder` 归并到同一写节点。`q <= q + 1` 的 `read(q)` 和加法归入 `q` 的写节点，即使顶层端口也在 Output 读取 `q`。`q <= r + 1` 中读取其他状态 `r` 的整条私有锥保留在写节点外。
- **代码位置**　`lib/transform/grhsim-partition/effect-census-aggregation.cpp` · `collectEffectAggregation`、`absorbPrivateCones`

### P-29 分配事件表达式节点

- **做什么**　从实际读者逆拓扑归属。所有 Compute 用途落在同一节点且结果对外不可见时随读者归属，状态读随其唯一结果并为该节点登记读取状态。Output 的本地重算按 P-02 独立于 Compute 归属，实际跨相位发布和多结果共用各自保留可见的结果根。解码族、固定点和每个 `sample`／`external` 专用操作独立成节点。使用事件为 `∅` 的操作留在图中且无调度归属。检查点的 `grhsim.partition.semantic-owners` 继续登记各单位的语义根索引。
- **例子**　`x = f(a); y = g(x, x)` 且 `x` 只供 `y` 时，二者同属 `y` 的节点。`x` 还有独立读者时，`x` 保留自身节点。
- **代码位置**　`lib/transform/grhsim-partition/event-semantic-nodes.cpp` · `formEventNodes`、`expressionDestination`

### P-30 构建事件语义依赖

- **单线程入口**　构图前拒绝携带多线程状态分片的 1T 计划。不能在单线程图中沿用分片间省略的旧值依赖。

- **外部效果顺序**　仅当 `-sim-threads=N` 且 N > 1 时，调用或导入声明标有 `grhsim.stateless=true` 的 DPI、无返回值的即时系统任务退出全局效果链。`-threads-dpi=all` 使其余 DPI 也退出。相邻同事件同守卫的即时任务仍可局部分组。保留其余效果之间的先后关系、全部 SSA 数据边和状态约束，事件校验使用同一子序列。

- **多环调度**　拓扑排序失败时，标记所有成环的强连通分量。每个涉及这些分量的状态只选一次，取其仍在 Compute 的最后一个写口，保持 NBA 写口为 `writerOrder` 的连续后缀。有多个成环分量时优先尝试将这些写口一起移入 NBA，保留逐个移动的候选以便回退。只有一个成环分量时沿用逐个移动的广度优先搜索。每次尝试重新构建依赖图并检查拓扑序。采用首个可行方案，不保证移入 NBA 的写口数最少。无环时不搜索候选。
- **做什么**　建立数据、读先于写、写序及外部效果顺序四类边。环涉及活动写口时按状态的 `writerOrder` 自末段剥离到 NBA。缺省 `K=1` 且 B1 关闭时，按拓扑序每个语义节点独占一个超节点。其余配置将完整语义节点交给第二层。有效果的节点记录成员自身事件，其余节点逆拓扑合并各读者事件。Event 的外部读取以及 P-02 判定为实际发布的 Output 边提供 `⊤` 需求，Output 本地求值无需 Compute 发布。v2 把 `sn_event` 与该箱成员执行序一起保存，状态读写者、NBA、边界和语义归属沿用原记录。
- **例子**　Compute 中读取旧 `q` 的节点先于写 `q` 的节点。Output 在收敛后读取 `q`，即使使用同一个 `ValueId`，仍独立求值并得到写后状态。两个节点各自有独立的效果边界时，即便同事件且相邻也分别成箱。
- **代码位置**　`lib/transform/grhsim-partition/effect-census-dag.cpp` · `partitionEventNodes`、`collectNodeEvents`、`orderEventNodes`、`orderEventMembers`、`publishEventBoxes`；`lib/transform/grhsim-partition/partition.cpp` · `buildBoundaries`；`lib/transform/grhsim-partition/checkpoint.cpp` · `publishSchedule`、`readSchedule`。

### P-31 收缩数据相邻的事件语义节点

- **分流点**　P-30 交出无环语义图后，按仿真线程数选择规划器，再做 B1～B3。单线程允许有限门域兄弟候选，按共使能寄存器束估算唤醒；完成 P-34 后直接保留 Compute 序。多线程只在状态分片时允许有限门域兄弟，只在单缓存组时按束估算唤醒；完成 P-34 后再规划任务。状态分片时 B1 不跨片，B2 按片稳定排序，B3 不跨片装箱。估价不合并实际通知。
- **双缓存组的早期收缩**　多线程、恰好两个缓存组、未采用状态分片且开启 B1 时，在已合并同端点边的 P-30 图上标记纯读先于写（WAR）边。源标记为释放旧值读，目标标记为等待旧值读；兼有数据、写序或效果顺序的边不参与标记。任意一簇带释放标记、另一簇带等待标记时，跳过该收缩候选，不计入尝试数。其余候选仍须通过全部检查；只在收缩成功后将两簇的标记并给代表元，不按新邻接重算。标记只用于 B1，不删除依赖，也不约束 B3。
- **例子**　读 A 必须先于覆盖 A，读 B 必须先于覆盖 B，且覆盖 A 用到读 B 的数据。若前两条都是纯 WAR，B1 不把读 B 和覆盖 A 合成一个不可拆的簇，否则读 B 的后继也可能被迫等待读 A。若读 A 还给覆盖 A 提供使能，则这条混合边本身不产生标记。两种情况下覆盖 A 都必须等待读 A。
- **迭代顺序**　先逆拓扑执行 `mergeOut1`，再正拓扑执行 `mergeIn1`。每一步有合并时重建 DAG。至多执行两次兄弟扫描，每次有合并都按当前存活簇拓扑重跑上述两步。兄弟扫描或随后的两步合计无合并即停。各类接受数累计，最终簇数为初始语义节点数减三类接受数之和。
- **条件写的私有数据锥**　B1 逐读簇区分数据与其他操作数。仅当无效果源的全部剩余发布值都内化到条件写数据链且至少一个时，才折算该源。排除跨相位、解码族、固定点和已按零计价的本地读。目标须只有条件写效果，无调用或外部效果，规范一位非常量使能至多 4 个，连续写段至多 8 个。使能、下标、掩码复用会否决数据折算。源原有唤醒数为 A，合并后去重唤醒数为 U，将下式中的 `Sa × R` 换成 `max(0, U/2 − A) × Sa`，保留 `Sb × L + D`。接收后大小为 `Sa/2 + Sb`，沿已下沉的私有链继续传递数据用途。例如 A 为 2、U 为 3 时，源新增工作为零。折算仅用于估价，实际发射仍由 P-19 检查守卫。 若条件写合并估算工作量不超过 512，允许目标另有无关发布值。若目标本身也无待外发值且事件放宽开销为零，则不依赖额外发布收益即可吸收此类私有数据锥；即使边界和固定成本均为 0，仍可吸收 `data=read(bank,index)`，但不能因此吸收 `enable=read(bank,index)`。只对合格的私有条件写数据生效，不改变依赖、事件合法性和状态可见性检查。
- **状态读内化**　逐簇维护仍有外部读者的发布值数，包含仅跨相位使用的值。源簇读状态、无效果且无外部 SSA 计算输入时，若目标内化了全部剩余发布值且至少一个，目标以直接读代替边界装载。下式的 Sa 取零，合并后大小沿用 Sb，仍计入 Sb × L 及放宽工作 D。任何剩余外部读者都会保留原价。
- **即时任务的私有数据锥**　当目标仅有同使能的非初始、非结束、非延迟无返回值系统任务且没有待发布结果时，如果无效果源的全部剩余发布值都内化、使能本身仍在外部且没有事件放宽开销，按可下沉的私有参数接受此次收缩。保留事件、环和读者检查；是否跳过分段帧由形态阶段独立验证，不能据此省略调度或状态读取。

- **做什么**　`event-two-layer` 可在四类依赖图无环且写出第一层归属旁表后启用 B1。逆拓扑扫描尝试将只有一个 Compute 数据后继的簇并入该后继，随后正拓扑扫描尝试将只有一个 Compute 数据前驱的簇并入其前驱。每个簇由完整语义节点组成，交给 B2 及 B3 定序装箱。容量为 1 且显式启用 B1 时可整簇成箱。多个解码族可与其他成员共箱，每个族单独登记归属箱。
- **是否合法**　两个效果簇须有相同自身事件。效果簇吸收组合簇时，组合运算的 Compute、NBA 和跨相位发布读者的事件必须包含于效果簇的固定域。纯组合簇合并取事件并集。每次事件放宽沿数据边向上游重算。若固定效果簇内的组合值无法覆盖扩大后的读者事件，拒绝收缩。检查当前簇图中经第三方簇到达另一端的路径，计入数据、读先于写、写序和效果顺序边。零样本下源簇无后继、目标簇无前驱，或有直连边且该边是源簇唯一出边或目标簇唯一入边时可排除绕路，其余候选跳过直连边做双向可达性搜索。有样本时单个候选最多查询 256 条邻接记录，预算拒绝与实际成环分别计数。
- **值不值**　缺省接受同事件及有限边沿集合的合法收缩。将有限边沿集合放宽到 `⊤` 的候选单独拒绝。B1 度一收缩时跳过容量判定。超过 `K` 的簇整体入箱，并保存其语义根数供 v2 重读校验。
- **同一使能的寄存器**　单缓存簇下，结构估价将仅有一个普通寄存器写口、写事件相同且使能经等值复制回溯后为同一非常量值的状态计作一个潜在唤醒源。此键也用于同源兄弟和装箱。多写口、常量使能、不同事件及多簇划分保持独立键。例如同一上升沿用使能 e 同时写入 a 和 b，成本模型只计一个源。若只有 a 改变，运行时仍只通知 a 的订阅者。读写次序和逐状态比较均保持不变。
- **零样本结构收益**　设置 `GRHSIM_PARTITION_EXACT_WAKE_SOURCES=1` 后，每次度一收缩均按当前簇计算。对生产簇 A 与读簇 B，按 P-33 提取直接唤醒源。把 B 从 A 读取的值沿 A 内部数据边回溯到实际生产该值的语义节点，展开其输入并去重。记与 A 的共同源数为 C，独有源数分别为 L、R，发码大小为 Sa、Sb。A 的某个发布值仅余 B 一个外部读簇、也没有 Event、Output 或 NBA 需求时，内化值数 N 加一。两簇和受影响上游每新增一个边沿检测器，按对应簇的发码大小累加放宽工作 D。仅当 `boundaryCost × N + fixedCost × C > wakeCost × (Sa × R + Sb × L + D)` 时合并。拒绝计入 `event_contraction.mergeOut1.cost` 或 `mergeIn1.cost`。拒绝后丢弃上游事件提案，接受后扣减内化和共同读取的值各自的外部读簇数。
- **同源兄弟**　零样本、精确唤醒且 `K > 1` 时，度一收缩后，`mergeSiblings` 正拓扑扫描存活簇。把生产者投影到当前代表元，按事件和排序去重的非空外部通知集合分桶。每桶保留一个开放代表。单线程时，含一至三个检测器的纯组合簇以规范排序后的首个检测器作为分桶事件。通知集合部分重叠的候选仍按原比例筛选。两种搜索若遇不同事件，均限两个纯组合簇，须共享检测器且并集最多三个检测器。固定副作用仍要求相同事件。所有候选均检查语义根合计不超过 K、无经第三簇的路径以及上游事件覆盖。按新增检测器数和受影响簇的工作量计价，包括上游扩展。拒绝或超容量后以当前簇开启下一组。合并更新共享读者及邻接，再重建 DAG。统计写入 `event_contraction.mergeSiblings`。
- **例子**　两个纯组合簇分别供给时钟写和时钟或复位写。若共享唤醒源，前者可扩展到时钟或复位，并承担一个新增边沿的执行成本。时钟写本身仍只在时钟沿生效。仅有时钟和仅有复位的两个事件没有公共边沿，不能按此规则收缩。
- **例子**　`x = a & b` 供给两个独立使能的写口。第一个写口并入生产簇后，第二个写口和生产簇共享 `a`、`b` 两个可能唤醒源。两个使能各自承担一次对方的陪跑。只有第二个写口也并入，且其他相位无需 `x`，才计一次发布收益。
- **例子**　只供同事件写口的组合簇可以并入写口箱。组合结果还用于 `⊤` 域的实际跨相位发布时，有限边沿的写口箱须保留该边界。两个互读寄存器写口之间的第二次组合簇收缩也会因四类边构成环而保留边界。
- **代码位置**　`lib/transform/grhsim-partition/effect-census-dag.cpp` · `partitionEventNodes`、`publishEventBoxes`；`lib/transform/grhsim-partition/verify-events.cpp` · `checkSemanticOwnership`；`lib/transform/grhsim-partition/checkpoint.cpp` · `publishSchedule`、`readSchedule`。

### P-32 确定事件簇拓扑序

- **做什么**　第二层在 B1 产出的簇 DAG 上取全序。优先同事件域的就绪项。零样本、精确唤醒且 `K > 1` 时，优先选可内化最多单读者发布值且收益为正的直接数据后继，再选与上一簇同域且非空外部通知集合完全相同的就绪簇，再选零收益直接数据后继，最后回退到原单位序。各档同分取原序最小者。其他模式保持直接数据后继优先。数据、读先于写、写序和效果顺序四类边均参与就绪判定。
- **例子**　同事件域的 A、B、C 已就绪，若上一簇 P 到 B 的数据边可内化一个值，且 A、C 均无该收益，则 B 先排。零收益时同源兄弟 A 可在 B 前排入。若 B 仍需等待异域簇 D，D 须在 B 之前排入。
- **多线程的共同下游区域**　仅在多线程、两个缓存组、无状态分片、零样本且 `K > 1` 时，对上述全序做第二遍排序。不要求开启 B1。逆序访问各簇，若存在后继且全部后继已归入同一区域，继承其区域号；否则以自身在全序中的位置新建区域。四类边都参与。按区域号升序稳定排序。区内保持拓扑序；跨区边的源簇必自建区域，目标区域号不小于目标簇原位置，故仍然向前。区域只改变 B3 可选的连续区间，不要求区内合箱，也不禁止跨区装箱。
- **例子**　原序为 `A B C D X Y`，只有 `A,C → X` 和 `B,D → Y`，重排为 `A C X B D Y`。如果另有读先于写边 `A → Y`，A 就不能继承 X 的区域号。
- **代码位置**　`lib/transform/grhsim-partition/effect-census-dag.cpp` · `partitionEventNodes`、`orderEventNodes`、`groupParallelRegions`。

### P-33 按语义节点容量装箱

- **零样本结构唤醒**　设置 `GRHSIM_PARTITION_EXACT_WAKE_SOURCES=1` 时，按 `activityOperands` 提取簇外非常量输入，写入和调用的事件资格单独判定。另计状态读取、存在簇外写口的状态、边沿调用的重新激活和输入采样。值与状态分开标识，重复来源计一次。设区间的外部唤醒源并集为 U，发码大小合计为 S，未估价运算按 1 计。代价为 `B × 外发值数 + |U| × (F + W × S)`。每个源等权。向左扩窗纳入生产簇时，从 U 移除该簇提供的值，加入其外部唤醒源。如果仍有箱外或跨相位读者，第一项继续收取发布代价。显式发布收益限制可叠加。有样本时按指导成本计算。
- **例子**　两个单独的写口各有一个独立使能，共享一条写数据，各计 4 单位工作。共同唤醒省一次进入，两个独立唤醒各增加 4 单位陪跑。没有内化值且 `W=1` 时，`F=7` 选分箱，`F=9` 选合箱。
- **零样本发布收益实验**　生成时设置 `-gen-partition-require-publication-saving=1`，让零样本 B3 的多簇候选须比逐簇单独装箱至少少发布一个值。一个值的所有 Compute 读者均进入区间且无跨阶段需求时，计一个收益。两个独立写者会分箱。若一个生产者供两个独立写者读取，容量允许时仍会考察包含三者的完整区间。该开关缺省为 0。有样本的 B3 继续使用指导成本。开启实验后，统计 `event_packing.publication_saving` 记录逐簇装箱的发布值数、被拒区间数，以及同一输入按原判据和实验判据分别得到的箱数、多簇箱数、没有内化发布值的多簇箱数和内化值总数。
- **做什么**　B3 在 B2 全序上动态规划连续区间。簇的重量为所属第一层语义节点数。区间总重量不超过容量 `K >= 1`，单个重量超过 `K` 的 B1 簇独占一箱。接受同事件域的连续区间，四类边收缩后仍无环，箱内效果成员的自身事件一致，箱外事件保持不变。零样本代价为 `C(i,j) = B * external_values(i,j) + F`，其中 `B`、`F` 取 `boundaryCost`、`fixedCost`，前者乘该箱向其他箱或阶段发布的去重 Compute 值数。各值最后一个 Compute 读者进入当前区间时扣去其发布成本，需要跨阶段发布的值始终计入。所有 `need` 相同，陪跑代价为零。比较累计代价，平局取箱数少者。缺省发布代价 8，进入代价 40。
- **有指导的成本**　`K>1` 且预定义或画像模型有样本时，令区间的 `R` 为簇内各成员折算需求的按位或，用 `|X|` 表示置位数。区间成本为 `B × Σ外发值 |chg(v)| + F × |R| + W × (无条件分量 × |R| + Σ守卫分量 × |R AND tru(c)|)`。三项使用相同采样窗，公共分母可以省去。一次外发值发布按值计一次。进入开销按命中相位数计，`W` 使用 `wakeCost`，缺省为 1。对所有合法装箱方案，独立各簇本身的执行成本总和固定，比较总执行成本等价于比较额外陪跑。B3 的候选只含同域簇，事件放宽成本为零。
- **守卫分量**　运算按指导模型的 `size(op)` 计费。写口与调用按实际使能或条件的 `tru(c)` 计费，条件检查记一次无条件工作。带掩码写口的非零测试在使能为真时计费，主体按使能与掩码非零的交集计费。写口已估价的 `size` 含条件检查，单位回退值用于未估价效果的主体。数组地址有效性及最终写值是否改变均随采样变化，静态分量中按有效地址路径估计。预装箱簇内使用 P-19 规划出的共享守卫和私有生产者，保留跨阶段值及解码输入、结果。共享写组只计一次条件检查，私有生产者的分量只记到对应守卫。合箱后 C1 重排或保存边界变化可能改变 P-19 可覆盖的生产者，此处的守卫分量按合箱前簇的规划估计。DP 扩窗时按簇合并需求位串并对各守卫的汇总分量求交。
- **装箱后排序**　零样本且 `K > 1` 时，将旧簇全部四类边归入箱代表元，去重并删除自环。只调度入度为零的箱。优先保持上一事件域，再优先保持上一结构签名，最后按原 B3 序取最小者。签名包括事件、解码族数、非写及写成员数、按读口、纯计算、写口分流的操作类型、实参数、结果宽度和符号、状态宽度和秩。同签名仅影响顺序，共享仍要求正文匹配。
- **例子**　`K=4` 时重量依次为 1、2、1 的同域连续簇可以同箱。重量为 5 的完整 B1 簇独占一箱并登记超额语义根数。两个没有内化发布收益的簇在采样的八个相位中各活动一次。若活动落在同一相位，合箱省一次进入；若分属相位 1 和 4，合箱仍须进入两次，且每方会在另一相位陪跑。
- **代码位置**　`lib/transform/grhsim-partition/effect-census-dag.cpp` · `partitionEventNodes`、`packEventClusters`、`publishEventBoxes`；`lib/transform/grhsim-partition/event-packing-cost.cpp` · `EventPackingCost::summarize`、`EventPackingCost::prepend`；`include/transform/grhsim-partition/partition.hpp` · `Schedule`、`Node`。

### P-34 定事件箱内序并物化边界

- **状态边界分片**　显式启用 `-state-cut` 后，内存中的两层事件计划在 2 至 64 线程、无引导样本、无额外簇复制和语义归属导出时，可由 `state-cut.cpp` 在装箱前按写目标划分。固定点、双向端口、深层观测等不满足复制前提时保留依赖图。计数或采样请求在形态规划时重建完整依赖。将同一声明的全部写口、不能复制的调用与依赖其结果的效果、必须保序的效果分别合并为不可拆散的根。纯组合锥和读口按需要复制，跨相位可见值保留原件。装箱后核对每箱只有一个归属，所有 Compute 组合边在片内，所有写口归属声明所在片。
- **负载估计**　线程数为 T，片数通常为 `min(64,4T)`。多簇且 T 不小于 16 时取 `min(64,2T)`，限制组合锥复制与跨簇通信。按共同读者和写目标建立超边，粗化后用原生 RepCut 划分，再逐级细化。引用计数只沿变化的反向闭包更新成本。过载片移出根时，只试低于平均值且共享入射超边或为最轻两片之一的目标。每个操作用一个 64 位掩码记录包含它的片。所有候选片共用一次反向遍历，每片只计入缺少的操作，超过容量即排除，试算不改目标片引用计数。按跨片读状态的位宽累计双向亲和度。每个非空片独占一个按缓存行对齐的活动区，统计中的线程号表示初始归属。例中 4 个线程处理 16 片，片 5 的寄存器由片 9 读取。片 9 复制所需读锥，片 5 独占写口并在读屏障后提交寄存器。

- **连续计数行**　私有图仅接受同一边沿检测器驱动、有严格写序的无符号二态 64 位标量。每条读路径只能进入自身写数据或即时任务数据，选择树叶限保持、共同常量和一次独立步长加法。按写序以最后有效写为准。内部写操作数依次为触发、清除条件、门控增量，复位常量另存。例如先清零后加 3 同时成立时提交旧值加 3。按触发、清除条件、常量稳定排序，保留原状态，增量逐行独占连续槽。验证行序、槽位、写归属、参数引用和边界，拒绝残余硬件读。

- **宏任务图**　`lib/transform/grhsim-partition/mtask.cpp` 在 P-34 的事件箱上保留跨箱值的生产者到消费者、就地状态的读者到写者、同一状态的写序，以及需要保序的外部效果四类边。按线程数分配任务不会复制组合锥，也不改变就地状态和 NBA 的分界。1T 保留原 Compute 序，不建任务表。
- **禁用参数读投影**　无状态分片、允许函数共享的双簇模型在分段系统任务中，选取粘滞切口唯一且与整段读守卫相同、成员数最多的箱（同数取小编号）。若能从使能沿二态单比特与运算和直连找到顶层输入，且不跨其他边界，可为全任务快图（无主脉冲时为全事件图）另建一份投影。仅当该输入和使能旧值均为零时选择它。例如使能为 `trace & valid`，`trace` 为零但旧使能为一时仍走原图。新投影保留所有任务、数据、写序和效果序，只在原图跳过该箱的状态读先于写约束后重新约简；发布者有序性取各投影交集，计划独立校准。
- **初始日程**　按发射估价、广播成本及低扇出邻接关系做有容量上限的无环收缩；大图在纵向收缩中限制单节点关键路径跨度上限，并在同层分桶时把高关键路径跨度节点单独归入更小容量桶。以到汇点的最长加权路径为就绪优先级，综合最早开始时间、非本地输入、分区归属和等待成本选线程。按波次、线程号和步号得到拓扑槽序。每个任务占一段连续槽。检查点和统计中的归属、步号与等待均描述初始日程。
- **双簇粗化前约简**　仅对粗化前箱数大于 `512T` 的双簇图，按完整图估价并初始放置后，将箱编号映射为拓扑秩，对前驱行做传递约简，再按箱号重建邻接和层次。例如 `A→B→C` 且 `A→C` 时，粗化只看前两条边。传递路径经收缩映射后仍为路径或落在同一任务。小网投票和分簇网络保持原始连接；分桶、拼接完成后按成员归属从原图恢复全部跨任务直接依赖，才进行宽任务及读写切分。若以后投影省去 B，A 和 C 之间的直接约束仍在。不改变值的读写和活动通知。
- **双簇整组细化**　仅对已启用关键路径保护的大图（粗化前箱数大于 `512T`，`T` 是仿真线程数），在同层分桶前，在单点二分后只用去重后 2 至 8 个端点的网构造同侧亲和边，每对累加整数权重 `256/(端点数−1)`。按权重及两端编号降序合树，子树成本不超过总成本的 1/32，高度不超过 24。按建树逆序尝试整组换侧；所有网络（含广播）参与计价。每网两侧有 `a,b` 个端点、从前者移出 `m` 个，收益为 `128×([a=m]−[b=0])+128m(b−a+m)/(a+b)`，除法向零取整。例如两端都在本组的二端网整体移动前后均不跨簇，收益为零。总收益为正且目标侧不超过原负载上限才换侧，子树继承父组的新归属。只影响后续分桶与初始放置，不改变依赖。
- **相邻层整组收缩**　多缓存组下，对相邻层候选连通分量，低层顶点的出度和高层顶点的入度合计为正向计数，低层入度和高层出度合计为反向计数。这里按完整依赖图计度，包括跨过中间层的边。反向计数更高时跳过本次整组收缩，避免让一侧的大量前驱阻塞另一侧原本无关的后继。仍保留后续收缩和同层分桶。单缓存组不做该筛选。
- **宽中间任务**　在多缓存组完成粗化后，若任务的前驱数与后继数各不小于线程数 `T`，且成本至少为总成本整除 `48T`，沿 P-34 拓扑箱序扫描。累计原箱成本首次达到任务成本一半且还有余箱时，在此处一分为二。两段保留原簇标签，分段后重放四类依赖、去重并重算关键路径，再分配线程。例：符合条件的连续箱成本为 4、5、6，得到成本 9、6 的两段；没有跨段依赖时不强加顺序。
- **双簇读写切分**　在宽任务切分后、分配线程前，仅对双簇图继续检查。对约简后的宏任务边，只有原始跨任务原因全部是旧值先读后写（WAR）才用于选切点。对每条这样的入边，从目标箱沿任务内全部依赖取后继闭包。若闭包外的读箱能独立满足至少一条纯 WAR 出边，就可将闭包外、内各组成一段，段内保持原箱序。优先释放出边数最多的切点，同分优先两段箱数更接近的切点。每轮重建投影，直到没有切点或任务数达到 `128T`；已达到预算的图不再切分。各段继承原簇标签，最终用全部四类原始边重建任务图，不删除状态约束。例如中间任务独立地读 B、写 A，上游读 A，下游写 B，拆开后下游仍要等读 B，不再因这两个状态而等上游读 A。若写 A 必须先于读 B，则不能这样拆。
- **跨簇闭包切分**　上述纯 WAR 切分收敛后，若仍有预算，对同一双簇图再做一遍；无状态图直接做这一遍。按约简图求各宏任务到根的最长边数。仅试最深的跨簇前驱（同深取当前拓扑序号较大者），出边考虑全部约简后的跨簇后继。入、出均不再限于纯 WAR。沿所有原始箱内依赖取等待闭包，至少一个跨簇后继对本任务的所有直接输入都在闭包外时才拆分。沿用同一 `128T` 总上限、稳定分段、簇标签和全边重建。例如簇 0 的任务有两箱 X、Y，只有 X 等簇 1 的 A，簇 1 的 B 只读 Y。若 X 不能到达 Y，则 B 不再因合箱而等待 A；若 B 还读 X，则不能凭这条出边拆分。簇标签是分配前的估计，并不约束实际线程。
- **同层短任务合并**　双簇、原箱数超过 `512T`、切分后宏任务数在 `(32T, 128T]` 时，按当前平均任务成本整除值设上限。在约简图中按簇、到根和到终点的最长边数分组，仅考虑成本不超过上限四分之一的任务。组内按到达成本、前驱数稳定升序起包，每次优先选与包共享前驱最多、新增前驱最少、到达成本差最小的任务，平手取组内靠前者。包的到达成本为已有任务中的最大值；每包不超过八项、总成本不超过上限，任务数不低于 `32T`。例如同层同高度的三项分别等 A、A 和 B、C，则从第一项起包时先合第二项。同层任务互不可达，合并后边仍严格向更高层前进。沿原箱序排列包内成员，恢复所有原始依赖后再分配线程。
- **两组局部性**　线程数 `T` 为不小于 16 的偶数、箱数超过 `512T` 时，先用两个标签估算邻接亲和性，目标桶数上限取 `24T`。纵向收缩后、同层装桶前，每个跨箱值与每个状态各形成一条超边，端点为不同的生产、消费或读写簇。沿初始标签稳定顺序按总工作量一半切分，各侧移动后最多承担总量的 `17/32`。最多 12 次交替扫描。若一条超边在原侧和对侧分别有 `a,b` 个端点，移动一个端点的收益为 `128·([a=1]−[b=0])+trunc(128·(b−a+1)/(a+b))`。第二项偏好让已被切开的多端点超边更集中。只执行总收益为正的移动。后续同层装桶、最后一次相邻层收缩均不跨侧。
- **选线程**　两个标签对应前后各 `T/2` 条线程。以平均任务估价的八分之一为一次传输代价（至少 1），跨组前驱到达按三次传输计，跨组等待按五次计。离开原侧增加 256 次传输及本任务估价。仅改变初始归属的评分，拓扑边和等待约简保持不变。E-05 按绑核信息决定运行期的实际缓存分组。
- **轮次投影**　`projectMTaskPredecessors` 对保留任务的所有槽重建上述四类边。写序和保序效果链在剩余端点间重新连接。先前同线程的依赖也要保留。按逆拓扑序检查前驱，只保留无法由其他前驱传递保证的边。E-05 可在轮间调整线程序，槽号和约简后的依赖保持不变。

- **做什么**　C1 排列箱内全部成员，SSA 数据先于读者、地址先于对应状态读取、状态读先于同状态写、同一状态写口按 `writerOrder`、调用与外部效果保持相对顺序。箱内登记全部解码族。重算箱事件和状态读者、写者、跨箱及跨阶段发布边界。
- **写口排序**　写后缀有 2 至 4095 项时，标量与数组都按状态声明统计写数。令最大写数为 `M`，多写状态的 `n` 次写按原写序依次放入 `M-n` 至 `M-1` 桶，单写状态放进使能相同的首个非常量桶，未匹配则进桶 0。桶内按使能首次出现顺序稳定分组。例如 `q` 的写使能为 `clear,reset`，`d` 为 `set,clear,reset`。桶 0 仅含 `set`，桶 1 包含两个 `clear`，桶 2 包含两个 `reset`，同状态的写序不变。
- **例子**　同一个箱包含解码族、组合值和写口时，解码族和组合值先于其使用者计算，先完成对所写状态的读取，再按写序执行写口。
- **代码位置**　`lib/transform/grhsim-partition/effect-census-dag.cpp` · `orderEventMembers`、`publishEventBoxes`；`lib/transform/grhsim-partition/partition.cpp` · `buildBoundaries`。

## 分图结构统计

`collectStats` 对定序后每个有超节点生产者的边界值累计其不同 Compute 消费节点数，得到边数 `e`。例如节点 A 产出 `v`，B 和 C 读取它，输出端口也接 `v`，则 `v` 贡献两条边。

`writeStats` 输出版本 `grhsim-partition-stats-v1` 的 `model.json`，记录容量、复制比例 `epsilon`、各类节点及其成员数直方图、NBA 状态、含生产节点的发布值数，以及有登记时的解码族和比较数。 `write_groups` 对同标注、多写口的节点按组号去重，`grouped_writes` 累计其中的写口数，`write_group_nodes` 计节点数；`singleton_group_writes` 计只有一个带标注写口的节点，`mixed_group_writes` 计标注混杂或部分标注节点中的带标注写口，`nba_group_writes` 计带标注的 NBA 写口。存在复制统计时，记录复制前后的节点、边和发布值数，以及新增运算、移除节点、吸收的消费者和估算暂存字节。

`optimizeOrderedGraph` 统计受读先于写约束的写节点及状态唤醒边。`PartitionPass::run` 固定打印 `moved_write_nodes=0`，现有定序路线也未递增 `PartitionImprovement::mergedCombinational`。实现见 `lib/transform/grhsim-partition/partition.cpp` 的 `collectStats`、同目录 `passes.cpp` 的 `writeStats` 与 `PartitionPass::run`、`order.cpp` 的 `optimizeOrderedGraph`。

- **参数** `grhsim-stats -part=partition -model-output=PATH` 默认空，`run_partition` 将临时 `model.json` 在成功后移到输出目录，完整驱动写到 `partition/model.json`。该统计分支的 `-cross-node-values` 默认关，`run_partition(cross_node_values=…)` 开启后额外计至少有一个跨节点读者的已发布值。完整 GRHSIM 流程传 `cross-node-values=1` 开启，LogPerf staged 包装显式传 1。

`writeStructureStats` 在 `-structure-output=DIR` 设置时另写 `structure.json`、`modules.tsv`、`members.tsv`。SN 取定序后 Compute 节点数及组合、写、调用分类。成员按实际运算计数，大小从 0 至 15 逐值分桶，再用 16–20、21–35、36–64、65–128、129+。普通数据 XV 取有 Compute 生产者和不同 Compute 读者的 SSA 边界值，分别对值、（值，读者节点）、（生产节点，读者节点）去重。状态 XV 使用 `Schedule::states` 的读者列表，每个状态声明作为虚拟生产者，分别对声明和（声明，读者节点）去重，数组或存储器的多个读取端口按同一声明归并。写入状态和纯定序边排除。已发布状态读取结果的跨节点 SSA 消费仍计普通数据传递。`e` 等于普通数据的（值，读者节点）对数，`published_values` 还包括 Event、Output、NBA 等外部阶段读者使用的发布值。

模块实例以 FIRRTL 来源路径为先，其次取保留的模块层次符号（$ 分隔），缺失时单列 `(unattributed)`。按实际实例最多成员的归属统计节点，并列按实例路径排序。跨实例节点按完整实例路径判定。跨节点值按生产者实例归属。层次前缀使用 `-structure-depth=N`（默认 4），`-structure-retained-instance=PATH` 可保留指定实例整行。启用 `-gen-structure-phases` 时另记录分图日程各步骤计数到该参数指定的文件。P-01 使用精确来源集合时，同目录下的 `initial-singletons.tsv` 另汇总初始组合单成员节点的保护、来源集合、效果区间和容量原因。实现见同目录 `structure.cpp`、`structure-phases.hpp`。

设置 `-gen-structure-instance-phases` 指定实例分步 TSV。以 `-gen-structure-instances` 传入逗号分隔的实例路径，以图顶层为参照，`*` 表示全图。每步记录该子树的多数归属节点数、纯子树节点数、内外混合节点数、触及节点数及成员数。先在完整实例路径上做多数归属及平票处理，再汇总到所选子树。化简后所有运算列在 `partitionInput`，`classifyCones` 和 `coarsenGraph` 只计 Compute 运算，这三行按每个运算一个成员统计。

设置 `-gen-structure-examples` 可另存所选子树的成员明细，含初始组合节点、私用生产者移入后的节点及最终节点。初始记录附来源名称、运算类型和位宽、效果区间、唤醒源指纹和原子解码族。Pack 模式无效果区间及唤醒源指纹记录。定序后由 `grhsim-stats -part=partition` 记录最终节点。两份 TSV 默认关闭，启用时追加到指定文件，独立于原有结构输出。

`-gen-structure-cross-values=1` 与 `-structure-output=DIR` 一起启用逐值诊断，默认关闭。`cross-values.tsv` 每个普通 XV 一行，记录生产运算及节点、同节点和跨节点的 Compute 读者、写及调用读者、Event／Output／NBA 阶段用途和直接端口用途。延迟显示的延迟实参计入 Output 阶段。读者以运算为单位去重，同一运算的多个操作数槽引用同一值只计一个读者。`single-reader-operations.tsv` 对所有结果只供同一个 Compute 运算且无阶段或端口用途的生产运算计数，另列其跨节点生产运算、跨节点值及纯生产运算子集。

同一内存调度中执行 `TopoMinCut` 时，逐值诊断还记录 `PrivateProducers` 的生产者判断，并用实际装箱前的拓扑序检查单读者边。检查区分效果区间、端点保护、两端合并容量、连续跨度容量、装箱分段、动态规划切口和装箱后再跨界。对需要非连续收缩的组合节点检查是否存在经过第三节点的替代数据路径，达到搜索上限时单列未决。装箱证据不进入检查点。实现见同目录 `partition.cpp`、`structure.cpp` 和 `passes.cpp`。

`grhsim-stats -part=partition -event-census-output=PATH` 另写事件普查 JSON，默认关闭。普查只读当前图；活动驱动输出开启时，单独按分离 Output 锥的口径定锥。JSON 记录 Compute 运算的自身事件计数、需求事件分布、纯运算升到全事件的原因组合、移除所有外部读者后可回到边沿集合的数量、跨事件 SSA 边和事件包含关系校验。一个 SSA 值到同一读者运算的多个操作数槽合计一条 Compute 数据边。检测器以操作编号、名称、边沿类型及输入信号标识。实现见同目录 `events.cpp`、`event-census.cpp` 和 `passes.cpp`。

加 `-event-census-canonical-roots` 可按「边沿种类、采样值的 SSA 根」重算同一组普查表。仅沿类型相同的 `assign`、单输入 `concat`、一次 `replicate` 和覆盖全位宽的静态切片向上追踪，遇到状态读取、常量、输入端口或其他运算时停止。检测器身份在门集合去重及需求事件传播前替换。普查另记根分布、采样同一 SSA 值的重复检测器、组内历史属性差异，并在 `event-census-diagnostics.cpp` 汇总残余边沿集合、空需求运算及其 FIRRTL 来源。该选项默认关闭，仅影响普查 JSON。

`grhsim-stats -part=partition -effect-census-output=PATH` 在定锥后记录只读效果普查。该选项默认关闭。它沿用规范事件身份，分别统计同状态写口、同事件和同规范使能的写口及相邻同条件调用。实际聚合先按状态及事件分组，再合并完整成员仍共用一个守卫的组，最后处理相邻调用。效果节点可完整吸收只读取本节点所写状态的私有操作数锥。其余有效 Compute 运算沿用 `semantic` 的表达式归属。普查构建数据、读先于写、同状态写序和外部效果顺序四类边，记录强连通分量，并在无环时按逆拓扑顺序尝试把直接供数的表达式并入写节点。收缩要求读者事件包含于写节点事件且缩点后无环。统计在独立数据结构中进行。驱动在同一会话定序校验后另外写出 `.baseline.json`，按原始操作数身份对照普通跨节点值中组合节点到写节点的读者。

## 调度在 pass 之间的保存

非默认仿真线程配置在 v2 副本列表后追加 `[-2, N, DPI 策略, 有无任务计划]`。策略 0 表示 `none`，1 表示 `all`。有计划时再存关键路径代价、边数和任务列表。每项记录线程、槽数、代价、是否含 ⊤ 和等待的线程与步号列表。槽起点和线程步号由任务顺序恢复。默认配置不追加字段。

从定锥开始，pass 要求化简导入标记 `grhsim.simplify.imported=true` 与 `grhsim.model=event-staged`。选图依次尝试显式 `-top`、图核的唯一图、设计的唯一顶层或唯一图。内存模式下，定锥清除旧会话条目与调度元数据，再以分图模式和容量建立 `SessionSchedule`。后续 pass 按设计实例、图 ID 和修订匹配会话，改写调度前清除 `verified`。

`publishSchedule` 将 `grhsim.partition.schedule` 写为 v2，头部依次为版本 `2`、容量、`partitionMode`。模式取 `PartitionMode` 的整数值，例如 `[2, 1, 6]` 表示 `event-two-layer` 的 `K=1`。锥及单操作单位列表之后记录节点数和对应的节点行。每行以 `-1` 为标记，节点编号由行序确定。`[数量, 引用…]` 表示列表，操作和值引用沿用从 1 起的图内序列化编号。节点引用从 0 起，引用字段里的 `-1` 表示无节点。

| v2 节点行 | 字段 | 示例 |
| --- | --- | --- |
| 旧模式 | `kind` 为组合 `0`、写 `1` 或调用 `2`，随后为门检测器列表和有序成员列表。门列表为空表示恒真。 | `[-1, 1, 1, 7, 1, 12]` 表示门为检测器 7、只含写操作 12 的写节点。 |
| `event-two-layer` | `sn_event` 种类为边沿集合 `4` 或 `⊤` `5`，随后为规范检测器列表和有序成员列表。边沿集合要求至少一个检测器，按检测器运算索引递增且无重复。`⊤` 列表为空。 | `[-1, 4, 1, 7, 3, 10, 11, 12]` 表示由规范检测器 7 驱动，依次运行操作 10、11、12。 |

Compute 顺序、状态读写者、NBA、边界、副本、语义归属、复制预算与统计及解码族沿用原字段。事件模式的 Output 列表记录该相位的本地求值顺序，可与 Compute 成员引用同一运算。重读时按图恢复 P-02 的可重算性判定并核对记录的 Output 列表与 `visible`，边界的 Output 位表示 Compute 向 Output 的实际发布。活动驱动输出和无上限写为真时记录，同源无上限和三项分图代价仍为构建期参数。事件检测器列表直接保存在节点行。v1 调度检查点须从阶段一输入重建，GRH 图自身的存储版本沿用原版。

`grhsim.partition.decode-families` 依次保存族数和每族的 `[ownerBox, input, 行数, 常量, 比较操作, 结果, …]`。`ownerBox` 是该族全部活跃行所属的节点编号，`input` 是共用比较输入。`event-two-layer` 允许多条族记录复用同一 `ownerBox`，例如两族的 `ownerBox` 同为 3，箱 3 还可包含普通成员。重读时按族号恢复 `Node::decodeFamilies`。各族的比较操作互异且行须与阶段一标注吻合。旧模式以 `Node::decodeFamily` 记录一个独占的无门组合箱。

启用 B1 的 v2 检查点记录 `grhsim.partition.event-contract=true`。`grhsim.partition.semantic-oversized` 保存整数对 `[箱号, 完整簇的语义根数, …]`。例如 `K=1` 时 `[3, 5]` 表示箱 3 由一个含 5 个语义根的超额簇构成。事件校验核对语义根未拆箱及每箱的语义根数，超额箱的实测根数须与记录相同。

旧模式由 `verifySchedule` 校验，事件模式由 `verifyScheduleEvents` 校验。匹配图修订的内存调度只在其模式对应的校验成功后置 `verified`。阶段三的 `preparePlan` 接收已标记的内存调度，或从磁盘读取 v2 并运行同一校验。`runLocal` 按模式构建 `LocalPlan`，`runVerifyPlan` 按模式复核调度及形态，并在事件模式重放校验局部计划。事件模式按实际成员规划混箱，骨架用 `sn_event` 与形态生成阶段入口。合法的组合、写口或调用混箱可通过该入口进入代码生成（emit）。

相关实现见 `lib/transform/grhsim-partition/checkpoint.cpp` 的 `publishSchedule`、`readSchedule`、`Reader`、`LocalIds`，`lib/transform/grhsim-partition/passes.cpp` 的 `PartitionPass::verifyStageTwo`、`PartitionPass::preparePlan`、`PartitionPass::runVerifyPlan`，以及 `lib/transform/grhsim-partition/effect-census-dag.cpp` 的 `setEventNodeLegacyFields`、`requireLegacyEventProjection`。

- **参数** `grhsim-partition-verify` 和 `grhsim-partition-verify-events` 的 `-checkpoint=PATH` 默认空。其模式对应的校验成功且指定路径时写阶段二 JSON，内存路径先发布调度元数据。`run_partition(checkpoint=…)` 缺省写 `partition.json`。`emit.py run --no-checkpoints` 或独立代码生成 Make 的 `GRHSIM_PIPELINE_STORE_CHECKPOINTS=0` 可关闭，Make 默认 1。完整驱动的复制决定表路径为 `partition/duplicate-decisions.csv`。整机的 `--[no-]store-grh-checkpoints` 缺省写，香山、ROB、LogPerf 专用包装显式关闭。

## 开关清单

规则内的「参数」列出选择形态或算法的开关。本节列出多个步骤共用的执行入口。分图 pass 开关由 `makePartitionPass` 解析。`grhsim-stats -part=partition` 由 `makePass` 转发至 `makePartitionStatsPass`。外围入口见 `scripts/grhsim/partition.py` 的 `main`、`partition_arguments`、`run_partition`，`scripts/grhsim/emit.py` 的 `main`、`add_partition_options`、`generate_staged`，`scripts/grhsim/reference.py` 的 `main`，`scripts/wolvrix_xs_grhsim.py` 的 `parse_args`、`run_event_staged`，以及 `scripts/grhsim/{simplify,partition,emit,xiangshan,rob-models,logperf}.mk` 和根 `Makefile`。

`grhsim-partition-interpreter-test` 用 `--checkpoint partition.json` 校验分图检查点，可另用位置参数 `simplify.json` 或 `--simplify-checkpoint simplify.json` 指定化简检查点。

| 参数 | 入口、默认及效果 |
| --- | --- |
| **生成期：任务规划** | 下列默认值指库的默认选项。任务层次、目标数及选择性 NBA 模式、WAR 上限、预算存在显式覆盖时，覆盖值优先于公共生成参数。 |
| `-gen-mtask-hier`、`-gen-mtask-inter-ratio`、`-gen-mtask-target-tasks` | 分层任务默认 1，跨组延迟倍率 4（1～64），目标任务数 0（自动，上限 65536）。任务分层不等于启用分层 State-Cut。 |
| `-gen-producer-first-lanes`、`-gen-mtask-debug` | 默认优先安排生产者，0 关闭。调试默认关，设为 1 时打印规划诊断。 |
| `-gen-selective-nba-mode` | 默认 `cp-weighted`，别名 `weighted-cp`；可选 `off` 或 0、`depth44`、`war-hub`、1（WAR 枢纽与深度结合）。未显式指定时，小于 2 组、16 线程或 1024 节点的图默认跳过该优化。 |
| `-gen-selective-nba-war-cap`、`-gen-selective-nba-budget`、`-gen-selective-nba-fanout-cap` | WAR 上限 350，选择预算 256（前两项上限均为 100000）；加权关键路径模式的热点扇出上限 48。 |
| `-gen-war-sparse-only`、`-gen-war-pre-budget`、`-gen-war-pre-fanout` | 默认限制为适合稀疏提交的候选。预选预算 32（0～1024，0 关闭），扇出参数 16（1～4096）；预选要求非零样本。 |
| `-gen-p8-joint-cover`、`-gen-joint-cover-audit` | 默认均关。前者设为 1 后允许联合活动覆盖，要求模型支持且容量大于 1。后者为 1 时对支持的模型运行审计。 |
| **生成期：分层 State-Cut** | 逻辑岛是调度单位，物理组由生成入口的拓扑决定。修改这些参数后需重新生成。 |
| `-gen-hier-repcut`、`-gen-hier-islands` | 默认关，1 开启。逻辑岛数默认等于物理组数，须为 2～64、整除总线程数且每岛线程数能整除组宽；布局不满足条件时不采用分层方案。 |
| `-gen-hier-pairing`、`-gen-hier-shadow` | 每组两岛、多组且总岛数不超过 16 时默认按流量配对，`identity` 保留原顺序。分层跨岛读取默认使用影子状态，0 关闭。 |
| `-gen-repcut-phys-aux`、`-gen-repcut-physical-cost`、`-gen-repcut-companion-cost`、`-gen-repcut-cp-aware`、`-gen-repcut-shadow-cost` | 默认均开。分别允许物理通知辅助信息、物理通知代价、临时覆盖的陪跑代价、有场景指导时的关键路径估算及按实际字节计价跨岛影子状态带宽。代价项仍需相应模型选项开启。 |
| `-gen-array-no-cut-bits` | 默认 1048576 位，大数组避免切分的门槛；0 关闭。 |
| `-gen-island-clone`、`-gen-island-clone-budget` | 岛内纯计算锥复制默认关，1 开启。预算为操作数的 0.005，限制到 0～0.03。 |
| `-gen-island-clone-max-ops`、`-gen-island-clone-max-depth`、`-gen-island-clone-topk` | 单锥最多 8 个操作（1～16）、深度 4（1～8）、每岛候选上限 32（1～256）。 |
| `-gen-island-scenario-sched`、`-gen-early-release-split`、`-gen-early-release-max-splits` | 场景调度默认关；提前释放拆分默认跟随场景调度，可单独覆盖。拆分上限默认 16（0～64）。 |
| `-gen-p10-cp-squeeze`、`-gen-island-tasks-per-core` | 关键路径压缩默认关。组数 ≤2、3～4、≥5 时每核目标分别为 64、52、48，开启压缩后为 64、44、32。显式目标限制到 8～96。 |
| `-gen-p2-commit-balance` | 第二阶段提交均衡默认开，0 关闭。 |
| `-gen-w13-tree-split`、`-gen-w13-tree-min-ticks`、`-gen-w13-tree-max-values`、`-gen-w13-tree-max-bytes` | 分层树拆分默认 0，小于 2 不拆，路数上限 4。代价下限常规默认 1400（热点回退默认 600），跨界值数上限默认 16（上限 16），字节上限默认 256（上限 256）。 |
| `-gen-w15-sink-split`、`-gen-w15-tree-r2-split`、`-gen-w15-post-b1-split` | 分层汇聚锥拆分默认开，二轮树拆分与 B1 后再拆分默认关。 |
| `-gen-save-island-assign`、`-gen-emit-cal-map`、`-gen-emit-warmstart-dag` | 默认空。非空路径分别用于导出分层状态的岛归属（`#GrhIslandAssign01`）、任务校准映射和结构化分层任务 DAG（`grhsim-warmstart-dag-v1` JSON，供 `grhsim warmstart-profile` 归因）。 |
| `-gen-warmstart-islands`、`-gen-warmstart-profile` | 默认空。仅分层 State-Cut 可选生效：分别读取 `#GrhIslandAssign01` 岛归属锚点与 `#GrhWarmStartProfile01`（兼容 `#GrhWarmStartTicks01`）多负载（1～8 个）岛/状态实测开销并运行有界微调器 `refineWarmStart`。 |
| `-gen-warmstart-max-moves`、`-gen-warmstart-target-ratio-pct`、`-gen-warmstart-max-oprep-growth`、`-gen-warmstart-max-export-growth`、`-gen-warmstart-max-rbits-growth`、`-gen-warmstart-allow-coloc` | Warm-Start 微调护栏参数：最大迁移顶点数默认 8000（0～200000）、目标 max/mean 均衡比百分比默认 106（100～200）、允许操作复制增长默认 0.015、导出状态增长默认 0.025、远端位数增长默认 0.20、热点导出共置默认 1 开启。 |
| `-gen-emit-state-trace` | 默认 0 关闭。设为 1 时在生成模型中内建轻量 `GrhSrc02` 状态轨迹采集器（不开启时零代码零开销），运行期由 `RuntimeOptions::stateTrace` 或 `+grhsim-state-trace=PATH` 触发，与位平面转置互斥。 |
| **生成期：状态提交** | 以下开关决定布局和依赖处理，不改变仿真线程池大小。 |
| `-gen-w13-phantom-war` | 默认开，仅对可证明计算阶段不写回的延迟导出状态豁免相应的先读后写依赖；0 保守保留依赖。 |
| `-gen-w13-local-nba`、`-gen-w13-local-nba-budget`、`-gen-w13-local-nba-island-cap` | 默认关闭，`quiescent` 或 `QUIESCENT` 允许在所有工作线程成功结束后提交岛内 NBA。全局预算默认 0，每岛上限 16；候选选择要求二者均大于 0。 |
| `-gen-sparse-state-align`、`-gen-sparse-nba-emit` | 稀疏状态默认按所有者线程（`lane`）对齐，`ccd` 按组，`none` 或 0 关闭对齐。稀疏发射默认允许，仍须通过发射条件检查。 |
| `-gen-commit-placement` | 生成期由分图与发射共用。未设置或无法识别时按 `auto` 处理：多组且有 NBA 写入的状态数 ≤ 2048 时，所有者优先放在第 0 组。`compact` 强制集中，`distributed` 按数据来源和读者亲和性分配，`serial` 选线程 0 并关闭普通并行提交。分层 State-Cut 的本地 NBA 所有者仍由岛内布局决定。 |
| `-gen-sparse-nba` | 默认开。为通过单写者、标量位宽、时钟及依赖检查的状态建立稀疏提交计划。关时走常规提交。 |
| `-gen-sparse-nba-change-filter` | 默认开。按值是否变化过滤稀疏状态更新；不改变提交时序。 |
| `-gen-dynamic-nba-mask` | 默认开。按脏状态选择参与提交的组；关时使用全部稀疏所有者所在组。三项稀疏开关均接受 1 或 0。 |
| `-top=NAME` | `partition.py`、`emit.py run --top`，整机 `top` 位置参数，`GRHSIM_PIPELINE_TOP`。独立 Make 默认空，GRHSIM Python 驱动省略时从会话推导，整机显式传顶层。 |
| `-threads=N` | `partition.py`、`emit.py`、`reference.py --threads`，整机 `--flatten-threads`，`GRHSIM_PIPELINE_THREADS`、`XS_FIRRTL_FLATTEN_THREADS`。pass 默认 1，GRHSIM 脚本和 `GRHSIM_PIPELINE_THREADS` 默认 4，整机省略或为 0 时用 4。用于并行准备、规划及校验，`parallelFor` 取 `min(N,任务数)`，粗化和结构统计串行。 |
| `-in-memory` | `run_partition(in_memory=…)`。直接 pass 默认关，脚本默认开，`scripts/grhsim/medium.py` 单重放分图时显式传假。 |
| `event-staged` | 整机 `--simulation-model=event-staged`、`XS_FIRRTL_SIMULATION_MODEL`。整机脚本显式配置，根 Make 的 `xs_firrtl_grhsim` 默认 `event`。 |
| `from-partition` | `emit.py run --from-partition`、`GRHSIM_EMIT_FROM_PARTITION` 默认关，开启从 v2 `partition.json` 进入阶段三。阶段三依检查点头部选择校验。 |
| 输入 | `partition.py run --input`、`emit.py run --input` 必填，对应 `GRHSIM_PIPELINE_INPUT`。独立分图读化简检查点 `simplify.json`。整机默认前端导入，`--resume-from-flat-grh` 改为读已有扁平 GRH，两路都经过化简和分图。 |
| 输出 | `partition.py run --output`、`emit.py run --output` 必填。Make 的 `GRHSIM_PARTITION_OUTPUT` 默认 `$(GRHSIM_PARTITION_WORK)/partition`，`GRHSIM_EMIT_OUTPUT` 默认 `$(GRHSIM_EMIT_WORK)/design`；完整驱动在外层输出目录下用 `partition/`。分图写 `timing.json`、`model.json` 及启用的检查点和复制决定表。完整计时路径为 `partition/timing.json`，schema 为 `wolvrix.grhsim.partition-timing.v1`，统计标签为 `grhsim-stats/partition`。独立分图回放的读取标签为 `read-simplify-checkpoint`。批量验证目录为 `partition-hdlbits/` 和 `partition-firrtl/`，对应日志为 `test-grhsim-partition-hdlbits.log` 和 `test-grhsim-partition-firrtl.log`。 |
| `GRHSIM_PARTITION_WORK` | 默认 `$(REPO_ROOT)/ptmp/firrtl-ingest/F54/rounds/R02`，设置独立分图输出根及暂存路径。 |
| `-partition-mode=event-two-layer`、`--partition-mode event-two-layer`、`GRHSIM_PARTITION_MODE` | 默认关闭。独立分图和正常代码生成入口均可启用 P-28～P-34，以事件校验器核对调度。整机选项为 `--event-staged-partition-mode`。 |
| `-cache-groups=G`、`-group-cores=C` | `--threads=GxC` 指定缓存簇和每簇物理核，最多 64 簇，总线程数为 1 至 256。整数按可用三级缓存组和物理核推导，否则用单簇。多簇在宏任务合并前先分 G 组，按组内 C 个线程放置。跨簇读写保留读先于写的依赖。仅有跨簇读者不会触发写口移入 NBA，环路消解所需的写序后缀仍按原规则处理。多簇统计中的 `cross_group_raw_blockers` 按估计有等待的远端消费任务数列出前八个生产节点。按初始任务成本和线程顺序推算完成时间，生产任务晚于消费线程上一步完成时计入，同一节点对同一消费任务仅计一次。 |
| `-state-cut` | 默认关闭。合并阶段显式指定此标志 时，尝试按状态边界分片。未设置时保留宏任务调度。 |
| `-cluster-copies=N` | 默认 0。每个远端簇最多一份纯表达式副本，要求全部输入已有或为常量，复制后重新分图。 |
| `-sim-threads=N`、`-threads-dpi=none/all` | `grhsim` 的 --threads N 和 --threads-dpi none/all，默认 1 和 `none`。定锥和合并均接收，合并省略时沿用定锥设置。N 为 1～256，N > 1 仅支持 `event-two-layer`。 |
| `-event-contract=0/1`、`--event-contract 0/1`、`GRHSIM_EVENT_CONTRACT` | 事件模式接受任意正容量。缺省 `K=1` 时关闭 B1，`K>1` 时开启 B1。显式 `0` 关闭、`1` 开启 P-31。整机选项为 `--event-staged-event-contract`。 |
| `-semantic-ownership-output=PATH`、`--semantic-ownership-output`、`F58_SEMANTIC_OWNERSHIP` | 默认关闭，仅用于 `event-two-layer`。旁表以输入图运算身份记录每个 Compute 运算的第一层归属，空需求运算记为不调度。`f58_event_census` 输出 `semantic-ownership.tsv`。代码生成 Make 使用 `GRHSIM_EMIT_SEMANTIC_OWNERSHIP_OUTPUT`，整机选项为 `--event-staged-semantic-ownership-output`。 |
| `--legacy-verifier-report`、`F58_LEGACY_VERIFIER_REPORT` | 路径空、默认关。导出旧校验器的错误计数和样本。 |
| `-event-census-output=PATH`、`-event-census-only` | `grhsim-stats -part=partition` 的两个开关默认均关闭。后者只输出指定的普查，可在定锥后立即执行。`partition.py run --event-census-output` 在分图改写前采集普查，`--structure-output` 指定定序后的结构统计目录。`scripts/f58/event-census.mk` 提供冻结化简检查点的复跑入口。 |
| `-event-census-canonical-roots`、`--event-census-canonical-roots`、`F58_EVENT_CANONICAL_ROOTS` | 默认关闭，启用时须同时指定事件普查输出。`grhsim-stats -part=partition`、`partition.py run` 和 `f58_event_census` 分别读取对应开关。 |
| `-effect-census-output=PATH`、`--effect-census-output`、`F58_EFFECT_CENSUS` | 默认关闭。指定输出路径启用只读效果普查。`partition.py run` 同时输出已校验分图的跨节点值对照。`f58_event_census` 支持从冻结化简检查点重放。 |
| `--oracle` | `partition.py suite` 必填，指定执行调度检查点验证的参考程序。 |
| `checkpoint-dir` | 整机 `--checkpoint-dir` 缺省为最终 GRH 的父目录下 `event-staged/`，设置检查点、统计及计时的上级目录。 |
| `-gen-track-provenance` | 参数值为 `1` 时启用 FIRRTL 来源，未设则关。LogPerf 包装的 `LOGPERF_PROVENANCE` 默认传 1。完整流程收集分图各 pass 的来源覆盖，按注册名标记 pass，指导模型用 `grhsim-guide`，统计用 `grhsim-stats/partition`。复制克隆保留来源，实现见 `lib/core/wolvrix.cpp` 的 `detail::firrtlProvenanceEnabled`。 |
| `-source=predefined`、`-source=bool-diff`、`-state-trace=PATH[:WEIGHT]`、`-sketch-phases=N`、`-cold-floor=F` | 默认零样本。`predefined` 从当前化简图构造合成记录；`bool-diff` 从一份或多份带权 `GrhSrc01`/`GrhSrc02` 状态轨迹（默认权重 1.0，窗口默认 1024 拍、冷节点下限默认 0.02）做 64-lane 位并行布尔差分活动度传播。 |
| `-same-activity`、`GRHSIM_PARTITION_SAME_ACTIVITY` | 直接调用 pass 时默认关，staged 脚本与 Make 默认开，可设为 `0` 关闭。P-26 需要非空签名窗口。 |
| `-gen-partition-activity-reserve-private` | 默认关，参数或 Make 取 `1` 时从 P-26 合并的容量中为后续 P-04 私有生产者预留。 |
| `-topo-mincut`、`GRHSIM_PARTITION_TOPO_MINCUT` | 直接调用默认关，Make 默认传 `1` 开启 P-05 的拓扑最小割装箱。 |
| `-inline-capacity`、`GRHSIM_PARTITION_INLINE_CAPACITY` | 默认关，参数或 Make 取 `1` 时在 P-04 和 P-05 的容量中免计合格的已内化生产者。 |
| `-gen-partition-expression-capacity` | 默认关，参数或 Make 取 `1` 时以 P-05 的单用途表达式条件给 P-04 和 P-05 的已内化生产者免计容量。 |
| `-split-activity`、`GRHSIM_PARTITION_SPLIT_ACTIVITY` | 默认关，参数或 Make 取 `1` 时开启 P-27。另需非空签名窗口。 |
| `-split-activity-min-members=N`、`GRHSIM_PARTITION_SPLIT_ACTIVITY_MIN_MEMBERS` | 默认 4，设置 P-27 的最小签名组成员数。 |

## 校验清单

`grhsim-partition-verify` 检查旧模式调度约束。其余行记录 v2 检查点、规划和计划校验的诊断。F54 约束编号沿用 [调度模型](scheduling-model.md)。驱动回显分图定序中以 `partition ` 开头的信息诊断。代码列的短文件名相对于 `lib/transform/grhsim-partition/`。

| 检查什么 | 失败诊断 | 代码位置 |
| --- | --- | --- |
| 同状态同规范门（含空门）的所有就地写口归同一 Compute 节点。NBA 另外核对。 | `clause 1:`，同组 owner 不同。 | `verify.cpp` · `Facts::Facts`、`checkSameStateGate`；`cones.cpp` · `stateDeclaration`、`eventGate` |
| 含写节点禁止值出边；含写或首写口／调用有规范门的节点，其余成员须为 Pure 或 ReadState，各写口／调用的门须和首门及节点门一致。无结果调用禁止节点所有值出边，有结果调用禁止与写同处且仅允许调用结果出边。出边覆盖输出、inout 的 `out`/`oe`、异 owner 或无 Compute owner 使用、Event／Output 列表成员、延迟显示从槽 2 起的使用。 | `clause 2:` 写节点导出或非法成员；`clause 3:` 门或门控成员不符；`clause 4:` 调用导出或与写共处违规。 | `verify.cpp` · `Facts::leaves`、`checkNodeEffects`；`cones.cpp` · `isWrite`、`isCall`、`eventGate`、`isDelayedDisplay` |
| 状态的全部写口按 `writerOrder`（缺省按 -1 收集）排序，规范门若在不相邻段重复，则首条状态行须存在且 NBA 非空，跳过该状态的 Compute 写序比较；否则相邻且都有 Compute owner 的写口严格按执行坐标（Compute 位置、成员位置）先后。 | `clause 5:` 交错门缺 NBA，或写口必须在前一写口之后。 | `verify.cpp` · `Facts::precedes`、`checkWriterOrder` |
| Compute 用值若有节点生产者，生产者须严格先于消费者；拒绝 Output 生产者，跳过延迟显示槽 2 起的实参。每读者节点图序首个状态读须先于最早就地写，同节点不可写后读。按 `orderedEffects` 过滤到有 owner 的相邻外部效果须严格保序。缺排取 `noNode`，重复取末位置。 | `clause 6:` 生产者、状态读或外部效果次序违规。 | `verify.cpp` · `Facts::precedes`、`checkDependencies`；`order.cpp` · `orderedEffects`、`operationOrder`、`computeOperands` |
| Compute 节点引用有效，每个节点非空、只访问一次，成员属于图。Compute 运算在节点与 NBA 合计一次，其他锥零次；缺锥登记时本项按 Compute 计。节点类别按 Write、Call、Combinational 依次判断，节点门与共同规范门一致，无写或调用时为空。 | `clause 7:` 节点引用、类别、门或出现次数违规，写口／调用门不一致还报 `clause 3:`。 | `verify.cpp` · `Facts::Facts`、`checkOwnership`、`checkNodeEffects`、`verifySchedule` |
| 状态行合法时，非空 NBA 必须恰含该状态全部写口并按写序排列；成员在图内、写该状态、无 Compute owner。锁存写检查全部操作数，边沿写跳过槽 0 的 `fire`，其余每个槽都须有组合节点生产者。 | `NBA:` 写序或成员错误、重复归属 Compute、缺组合发布。 | `verify.cpp` · `checkNbaAndActivation`；`cones.cpp` · `isWrite`、`stateDeclaration` |
| 所有状态行、状态写目标及有 owner 的状态读目标均为有效寄存器或锁存器声明，每个状态恰一行；否则跳过该状态的集合、方向、NBA 检查。记录的读／写节点集合与实际集合相等且无重复。已排读节点不可晚于最早已排就地写。 | `activation:` 行数或集合错误；`wake direction:` 就地状态的前向读者。 | `verify.cpp` · `Facts::Facts`、`checkNbaAndActivation`；`cones.cpp` · `isRead`、`isWrite`、`stateDeclaration` |
| 锥归属恰覆盖图、声明身份一致，Event／Output 归属者在对应列表。列表内成员在图、各出现一次，允许 Pure、ReadState，Event 另允许检测器；检测器和规范门对应的 fire 生产者均归 Event 并列在其中。活动驱动时 Output 列表为空。同列表内先定义后使用；Output 可取 Event 或 Compute，Event 列表外只允许 Compute 外部效果的 held 值，无定义值通过。检查列表操作数、输出和 inout 的 `out`/`oe`、延迟实参槽 2 起，所用 Compute 值须全部且唯一列为 visible。 | `Event:`、`Output:` 或 `cones:`，成员、读序、发布或可见值违规。 | `verify.cpp` · `checkCones`；`cones.cpp` · `isDeclaration`、`isEvent`、`eventGate`、`isDelayedDisplay` |
| 原件、副本在图内，副本与原件不同、只登记一次且实际 owner 等于有效目标；原件为 Pure 或 ReadState，副本种类及效果相同。空表可用。 | `copies:` 引用缺失、目标错误或不是无副作用副本。 | `verify.cpp` · `Facts::Facts`、`checkCopies` |
| 值有异于生产者的 Compute 消费节点、被 NBA 使用，或有 Compute 生产者且被 Event／Output 使用时恰有一行，其余不登记。核对图内值、生产者（可为 `noNode`）、无重复消费者及 Event／Output／NBA 标志。延迟显示逐槽检查，槽 2 起按 Output 使用且跳过该槽的 Compute 消费者收集；端口及 inout 的 `out`/`oe` 也置 Output。两节点均排入 Compute 时值唤醒严格前向。 | `boundary:` 值缺失或重复、生产者／消费者／相位不符或存在后向唤醒。 | `verify.cpp` · `Facts::Facts`、`checkBoundaries`；`cones.cpp` · `isDelayedDisplay` |
| 解码索引有效，每族一个无门组合节点；按首行比较找到上游原族，输入和升序的常量、比较操作及结果完全一致，成员数与行数相等（至少 8 行），比较在该节点及整个调度恰一次。列表可为空。 | `Invalid stage-two decoder node`、`Stage-two decoder node lost family members`、`Stage-two decoder family has no owner node` 或原标注读取异常。 | `verify.cpp` · `verifySchedule`；`decode.cpp` · `readDecodeFamilies`、`decodeCandidate` |
| 读解码标注时，两项计数均缺则返回空。否则均须为正整数，`族数 ≤ floor(比较数/8)`，比较数不超过全图操作数，固定点体不可登记。只读带整数族号的 `eq`，要求族号在 `[0,族数)`，实读数等于登记数，每族至少 8 行且同一输入、常量不重复，各族输入互异。 | `Invalid stage-one decode family census`、`Invalid stage-one decoder comparison`、`Stage-one decoder family inputs differ`、`Stage-one decoder comparison count disagrees with annotations` 或 `Stage-one decoder family requires distinct inputs and constants`。 | `decode.cpp` · `readDecodeFamilies`、`decodeCandidate` |
| 定锥要求外层 SSA 无环，门展开要求存在合法 `fire` 和检测器。粗化拒绝遍历到仍在访问的 SSA 生产者。 | `Stage two requires an acyclic outer graph`、`Missing fire for`、`Invalid fire for`、`Missing edge detectors for`、`SSA cycle at`。 | `cones.cpp` · `topologicalOperations`、`eventGate`；`order.cpp` · `effectTopologicalOperations` |
| 私有并入后重建的组合依赖须无环。 | `Cyclic stage-two combination partition`。 | `partition.cpp` · `partitionGraph`、`RebuildCombinational` |
| 无可剥离状态时检查剩余强连通分量，且定序压实前要求 Compute 序长度等于非空节点数。 | `data or effect dependency cycle from node` 或 `incomplete Compute order without a dependency cycle`。 | `order.cpp` · `chooseState`、`orderGraph` |
| 读取调度检查点要求 v2，校验长度、分图模式、节点数、节点行与模式的一致性、图内引用、边界掩码 0…7、单操作单位、尾部数据。通用节点引用拒绝小于 -1，由消费者检查上限。旧模式的解码族独占无门组合节点，至少 8 行，比较行数等于全部成员。事件模式的解码族至少 1 行且可共箱，每族 `ownerBox` 有效，所有行位于该箱且与阶段一标注吻合，族成员互不重叠。两种模式均要求常量严格升序。复制统计若存在须为 10 项非负数。旧键 `f54.stage2.duplicate-costs` 在 JSON 装载时拒绝，见[代码生成校验清单](emit-rules.md#校验清单)。 | `Stage-two schedule v1 is unsupported. Regenerate v2 from stage one`、`Unsupported stage-two schedule version`、`Invalid stage-two partition mode`、`Invalid stage-two node count`、`Stage-two node row shape disagrees with … mode` 或其他格式诊断。 | `checkpoint.cpp` · `Reader`、`readSchedule`；`verify-events.cpp` · `checkEventDecodeFamilies` |
| 事件模式要求 `capacity >= 1` 且关闭活动驱动输出。每个节点成员非空，事件为 `⊤` 或规范非空边沿集合，禁止 `∅`。 | `requires positive capacity`、`activityDrivenOutputs=0`、`forbids activity-driven outputs`、`supernode event kind`、`supernode event cannot be ∅`、`event detector count`、`canonical detector list` 或 `event member count`。 | `checkpoint.cpp` · `readSchedule`；`passes.cpp` · `PartitionPass::checkEventConfiguration`；`events.cpp` · `collectDetectorIdentities` |
| 阶段三接收已验证的会话调度或按模式重新验证磁盘调度。骨架规划需通过计划校验。 | `Verify the current stage-two schedule in this session first`、`Run grhsim-partition-verify-plan in this session first`。 | `passes.cpp` · `PartitionPass::preparePlan`、`PartitionPass::runVerifyPlan`、`PartitionPass::runSkeleton` |
| 骨架预算为正且表项乘积可表示，单表可入组，形态与骨架的动态计数、活动字寄存器和性能计数开关一致。 | `F54 skeleton options must be positive`、`F54 translation-unit limits overflow`、`F54 table exceeds the translation-unit limit` 或两段开关必须一致的诊断。 | `skeleton.cpp` · `activityTableShardSize`、`planTableGroups`、`planSkeleton` |
| 分段段尾从非零开始、严格递增，末尾覆盖节点全部语句。有帧字段时必须存在段。 | `Compute node <n> has inconsistent segment boundaries`。 | `verify-plan.cpp` · `verifyShape` |
| `event-two-layer` 的计划校验按有序混箱成员和 `sn_event` 重放，不依赖旧 `Node::kind`／`Node::gate` 投影。边界持久槽与 `schedule.boundaries` 一一对应。活动驱动输出关闭时，收敛后端口发布覆盖普通输出和 inout `_out`／`_oe`。Output 重算值使用 Output 相位槽，真实 Compute 发布和输入直通分别使用 Compute 与输入槽。按 [计划校验清单](emit-rules.md#校验清单) 复算边界和状态活动行，检查箱内内联归并、共享表发布、已扫描 `⊤` 掩码及 Event 重采样产点。负向用例须分别触发局部成员改写、事件 `byEvent` 汇总、边界槽、Output 相位别名与 Output/Compute 来源映射、活动掩码、`again`／`need_event_`、检测器槽与 `nodeGates`、混箱解码形态、切分段界、帧声明及帧数组槽下标检查。 | `Event Shape boundary storage differs from the schedule`、`Event Output phase storage is missing or aliases Compute storage`、`Event output ports do not cover the graph`、`Incorrect again …`、`Incorrect need_event …`。 | `shape.cpp` · `planStorageAndScopes`、`afterOutput`；`verify-plan.cpp` · `verifyShape`、`checkActivity`、`checkStatements`、`checkOutputPorts`；`passes.cpp` · `runShape`、`runVerifyPlan` |
| 事件模式的存活箱须有 `⊤` 或非空规范边沿集合。校验所选检测器各自声明了 Event 持久脉冲槽且对应 Event 语句写入该槽，并复算 `nodeGates`。 | `has a missing or invalid sn_event`、`Event detector has no persistent Event slot`、`Event detector persistent slot is not written by p_event`、`has an inconsistent sn_event gate`。 | `shape.cpp` · `planStorageAndScopes`；`verify-plan.cpp` · `verifyShape` |
| 分配解码行前检查对应结果没有 Compute 槽。 | `Decoder result already has a Compute storage slot`。 | `shape.cpp` · `planStorageAndScopes` |
| 系统任务描述符引用有存储池前缀的值时，名称须有 `[` 并以 `]` 结束。 | `Malformed stage-three storage name`。 | `lib/transform/grhsim-emit/shape.cpp` · `Lowering::taskArgumentTable` |

## 事件校验清单

事件模式在阶段二校验及阶段三入口和计划复核时使用 `verifyScheduleEvents`。校验以 R01 的规范检测器身份和 `op_user_event` 事件格遍历调度，报告各类计数和原因。六类均零违例时通过。`grhsim-partition-verify-events` 可显式比较旧模式调度，只有事件模式通过后才可据此标记会话调度已验证或保存检查点。

| 检查什么 | 失败诊断 | 代码位置 |
| --- | --- | --- |
| 有需求事件的 Compute 运算在超节点与 NBA 合计归属一次，空需求运算不执行，副本无自身事件。 | `ownership:` | `verify-events.cpp` · `verifyScheduleEvents` |
| 规则 1。每个超节点内非空自身事件一致。有自身事件采用其并集，无自身事件沿跨超节点的数据出边逆拓扑继承读者事件。 | `rule 1:` | `verify-events.cpp` · `verifyScheduleEvents`；`events.cpp` · `EventAnalysis::propagateEvents` |
| 规则 2。对空自身事件的生产者，要求其超节点事件包含读者事件。Event 读取沿用 `⊤` 需求。输出端口、Output 运算及延迟显示实参仅在读取 Compute 发布结果时提供 `⊤` 需求，按 P-02 判定。NBA 消费者按写口自身事件。事件模式另核对每条实际 Output 发布来自其 Compute 生产箱且恰有一条标记的边界。 | `rule 2:`，Output 边界错误为 `invalid_output_publication` 或 `missing_output_publication`。 | `verify-events.cpp` · `verifyScheduleEvents`、`forEachPureUse`、`checkOutputPublications`；`events.cpp` · `eventContains` |
| 规则 3。数据、读先于写、同状态写序及外部效果边均向前，箱内先读后写，NBA 为同状态写序末段。 | `rule 3:` | `verify-events-order.cpp` · `verifyEventOrder` |
| 每个状态的记录读者／写者集合与其成员实际归属一致。 | `activation:` | `verify-events-order.cpp` · `verifyEventOrder` |
| 有语义归属时核对每个语义节点完整落在一箱。事件模式容量 `K` 须为正，每箱根数至多为 `K`，或启用 B1 且整箱为有超额标记的单簇，记录的超额根数等于实测根数且大于 `K`。每个解码族覆盖其阶段一候选的全部活跃行，行常量、比较操作、输入和结果合法。族成员在同一个有效 `ownerBox`，族间运算互不重叠。 | `two-layer:`，容量错误为 `invalid_capacity`、`box_capacity`，语义节点拆箱为 `split_semantic_node`，解码错误为 `invalid_decode_owner_box`、`split_decode_family`、`overlapping_decode_families`、`invalid_decode_rows` 或 `missing_decode_family`。 | `verify-events.cpp` · `checkSemanticOwnership`、`checkEventDecodeFamilies` |
