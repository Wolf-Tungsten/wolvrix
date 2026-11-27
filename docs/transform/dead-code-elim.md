# dead-code-elim

## 功能概述

`dead-code-elim` 删除不能从可观察边界反向到达的 operation 和 value。它既可以由
`simplify` 调用，也可以作为独立 pass 使用。FIRRTL/mixed 流程按
`comb-loop-elim → split-static-array → dead-code-elim` 独立执行一次，不把该次调用混入
`simplify` 的迭代统计。

实现位于 `lib/transform/dead_code_elim.cpp`，公开入口为
`include/transform/dead_code_elim.hpp`，pass factory 名称为 `dead-code-elim`。

## op 级活跃性分析

本 pass 不做 GSIM 式 Node/ENode 分析。它从根开始，沿真实 op/value 依赖做反向可达性传播，
到达不动点后删除未标记的 op。主要根包括：

- 输入、输出和 inout 的 in/out/oe 值；
- `keep_declared_symbols=True` 时的声明 value 和声明状态；
- `grh.instance`、`grh.blackbox`；
- `grh.systemFunction`、`grh.systemTask`；
- `grh.dpicImport`、`grh.dpicCall`；
- `grh.xmrWrite`。

register/latch 的声明、读口和写口还按 `regSymbol` / `latchSymbol` 组成状态族。
状态族一旦活跃，其声明及未被证明冗余的写口保持活跃，写口的数据、使能、索引和事件依赖继续参与反向传播。
因此，独立 DCE 的保活结果不只取决于单个读结果是否仍有用户。

独立 DCE 默认使用 `keep_declared_symbols=False`，与 GSIM 一样不把声明/DontTouch 锚点作为额外保活根；
显式设置为 True 时仍恢复声明保护。其他 pass 的默认声明策略不因该默认值改变。SemanticId、旧 node 属性和
来源路径都不是保活根，不能为了保留来源而增加 `grh.assign` 或其他计算载体。

## 位区间需求

活跃性同时保存 root reason mask 和半开位区间集合。mask 记录“为何保活”，区间记录
“哪些位被需求”；全位需求用内联 `allBits` 标志表示。正位宽 value 的空需求不传播
root reason。零位宽根仍保持原有结构保活行为。

- `grh.assign` 将需求原样传给源值；`grh.mux` 将数据需求传给两个分支，条件保持全位依赖；
- `grh.sliceStatic` 把结果局部区间加上切片起点，映射到源值；常量索引的 `grh.sliceArray`
  采用相同方向的偏移，未知索引保守需求全部源值；
- `grh.concat` / `grh.arrayCreate` 先求操作数在结果中的平坦区间，再求交并减去该操作数起点；
- 状态族的需求继续传给写口数据；使能、索引和事件操作数保持全位依赖。

状态族需求使用整个状态的平坦位坐标；indexed read 的结果和 indexed write 的 data
则使用所选行的局部坐标。当前不在这两者之间细化索引映射：
`grh.registerReadArrayPort` 的任意非空需求保守提升为整个状态需求；
`grh.registerWriteArrayPort` / `grh.registerWriteArrayMaskPort` 的数据、mask 和其他操作数
保持全位依赖；`grh.registerFillPort` 的广播元素数据同样保持全位依赖。
常量和动态索引都采用此策略，避免把局部低位误认为状态低位，或把
状态高位直接截到较窄 data 上并删掉其定义。普通全状态读写仍保留区间精度。

例如 `arrayCreate(e0,e1,e2)` 的元素宽度均为 8 时，结果 `[0,8)` 来自 e0，
`[8,16)` 来自 e1，`[16,24)` 来自 e2。需求 `[8,16)` 只向 e1 传播局部 `[0,8)`。
`concat(e2,e1,e0)` 具有相同位图，但操作数顺序相反；concat 通过一次反向遍历维护
低位偏移，部分需求的映射为线性复杂度，全位需求直接遍历全部操作数。

同一 value、op 或状态族的位需求可能在 reason mask 不再增长后继续扩大。此时新位需求
仍携带已有累计 root reason，否则后来才触达的源 operation 会被误删。回归覆盖分别需求
每个数组元素、全数组需求，以及同一 port reason 经延迟路径到达的不相交区间；后者
同时覆盖状态读口、状态族与写口数据传播。
另有常量/动态索引、带/不带 mask 的回归交叉覆盖 indexed read + whole write 和
whole read + indexed write，检查两种坐标方向都不会丢失必须的数据定义。
广播 fill 也覆盖高位状态需求，防止把整个状态的位区间误当成一个元素的局部需求。

静态数组索引与 `split-static-array` 共享私有 `constant_index.hpp` 解析入口：
使用 `slang::SVInt` 读取字面量，先按常量 producer 的 width/signedness 定宽，再按
最终等宽 `grh.assign` 视图解释 signedness；最多穿过 15 个 assign（常量在第 16 层内）。
未知位、负索引、无法表示为 uint64 的值和不支持的 producer 保守视为动态索引。
例如 `4'b1_0` 是 2；`8'h12` 放入 2-bit value 后也是 2；signed 8-bit producer
的 `4'hf` 先扩为 8'hff，再经 unsigned assign 得到 255，不能误选元素 15。

## 标量寄存器的后写覆盖

在状态族成为活跃根前，`write_coverage.hpp` 按唯一、非负的 `writerOrder` 分析
同一寄存器的完整标量写。只有事件 Value（可穿过同类型 Assign）与 `eventEdge`
一致，且较早写的 enable=1 必然被较晚写的 enable=1 覆盖，才从保活列表移除旧写。
随后普通 DCE 删除旧 writer 及其专属条件、数据锥。mask、数组/索引写、非标量状态、
缺失或重复 order 不进入该分析。

例如同一事件上 `W0(e0,d0); W1(p,d1); W2(!p,d2)`：p 为二态时，后两写完整覆盖
W0；p 为四态时，p=X/Z 可使两写均不触发，不能据此删除 W0。证明分别追踪谓词已知
为 0 和已知为 1 的条件，支持一位 Assign/Not/And/Or/Mux；结构相同的受支持表达式
可共享证明原子。四态 `p | !p` 不按恒真处理，类型转换不擅自穿透。
只有前面没有剩余 writer 时，写回同一寄存器旧值 Qold 才按空操作删除；较晚 Qold
可能撤销先前写，必须保留。

每族最多 64 个 writer，证明限制为 64 个原子/项、100,000 步、256 个 truth 缓存项；
结构身份递归限制为 32 层、512 个 Value。逐 writer 保存已经完成的同事件覆盖证明；
后续复杂 guard 超限时，它及尚未分析的 writer 按 unknown 保留，不能把失败得到的空
集合当成 enable=0，也不撤销先前已完成证明。剩余完整 DNF 的联合覆盖继续使用原
工作计数，不重置预算。超出结构身份预算则退回精确 Value 身份。
该规则不依赖 Node 名称或外部导出表。

## 删除顺序

1. 遍历 op，记录 kind、operands、results 和状态符号；
2. 标记端口、声明和效果根，传播 op/value 及状态族活跃性；
3. 删除未标记的 op，保留旧 `firrtl.node.*` 元数据所需的 `DeadRootBatch` 行为；
4. 删除无用户、无有效定义且非端口、非声明保护的 value；
5. 批量退役无需求的 SemanticTree 叶 Node，清理归属、anchor、binding 和连接，再删除空 Path。

`eraseOpUnchecked` / `eraseValueUnchecked` 只用于已经由活跃性分析证明可删除的实体。
Graph compaction 是独立的后续步骤，不属于本 pass 的活跃性分析。

## SemanticTree 回收

F28 的内部条目仅为 Path，叶条目统一为 Node；flatten 后根直接连接所有叶。
DCE 只删除公开 Node，存活 Node 的 ID、名字和路径保持原值，不重编号、不重算后缀，
不复用死 Node 的身份。例如删除 `r_2` 不改变 `r_3` 或 `r_3_0`。

- 有有效需求 anchor、受保护端口/零宽边界、真实副作用或外部边界的 Node 保留。
- 无 anchor 的 Node 可因活状态、副作用或 residual 实现保留；不能仅按 `ops.empty()` 删除合法端口。
- 共享 op 的存活不自动保留每个 owner；一个死 anchor owner 可以退役，同时保留其他 owner 的实现。
- 普通别名共享活 Value 也不自动保留每个名字。若 Node 没有活 owned op，另一个
  peer 同时拥有活 producer 并锚定该值，且实际有需求的 operand slot 的原生 source
  证据完整、无歧义，则只保留实际使用的别名身份。缺失或歧义证据保守保留；端口、
  活状态、零宽、非普通 Value/Predicate binding 及受保护边界不按此规则回收。
- 若活实现没有可证明保留的 owner，保守保留并记录 residual 原因，避免产生无主实现。
- 物理 Value 因无需求的占位 users 仍存在，不代表其 Node 有可观察需求。
- 批量替换归属后退役叶，删除对应 binding/边界引用；仅裁去失去全部叶的 Path，根始终保留。

Node 判定使用电路需求分析，名称匹配、SemanticId 和来源信息不构成电路根。
无 SemanticTree 时跳过叶维护，仍执行相同 op/value DCE。

普通需求和精确边界引用先达到固定点，再检查每个原本有 owner 的活 operation。
若已有普通存活 owner，其他无需求 owner 可以退役；若一个也没有，则保留完整原
owner 集合作为 `residual`。所有这类 operation 先完成检查，再同时应用 residual，
避免按遍历顺序任意选择 owner。新保留 Node 的精确输入边界继续传播需求。
原本没有 owner 的辅助 operation 不会因此新增 Node。

共享值用途按精确 op/slot、selected-read、named forwarding 的顺序取原生边界来源。
需求 slot 在位区间去重前记录，避免同值的其他 slot 需求掩盖身份用途；存活 named
forwarding 链的身份再经边界闭包恢复。这里回收的是无用途身份，物理 Value、活
producer 与必要 peer 保持有效，DCE-before 的公开身份不受影响。

生成的 next-state owner 可能只是复用源表达式已有 operation，没有另一条独立的
source reference。仅当真实 `state_update` 关联、存活标量 writer、同一 storage/current
以及 writer data 的纯组合闭包都证明这一归属时，允许该 co-owner 复用同一实际
op/slot 已有且一致的 source。闭包每步必须仍拥有该 next owner，不穿 state read、
副作用或外部 operation，也不从 writer enable/clock 出发。既有歧义、冲突、普通
owner 缺证和无 writer 的 hold 关系不采用该回退，不能按 `$NEXT` 名字判断。
闭包每 owner 最多 4,096 项，总缓存 100,000 个 op、16,384 个 owner、1,000,000
步，超限保守保留。`-output-key` 的 phase stats 报告使用量与 fallback slot 数；
这是聚合统计，不启用演化记录或 trace。

死状态族的 next 身份不能仅因曾拥有 writer 而永久受保护。只有 source 实际拥有
已死标量 register writer、全部 owned 状态职责属于同一已死 storage，且声明及全部
writer 均无活需求时，才允许该身份参与普通共享值别名回收。`state_update` 必须无
Value、target 实际拥有同一 register 声明；若有 user，完整 OperationId 必须匹配
source 拥有的已死 writer。随后仍须证明活 producer peer 与所有实际来源用途，
真实具名用户会恢复身份需求。无 writer 的 hold、活状态、错误 current、多状态族、
current read 身份和特殊 binding 继续保护。证明按完整 ID/generation 核对操作快照，
每 owner 最多 4,096 项，总 owner 16,384、工作 1,000,000 步，超限保留。

同一真实 op/slot 的多个已知原生 source 保留为完整候选集合，不再压成“任意来源
未知”；候选集合中的全部身份继续保留，只有所有实际用途完整且集合之外的共享
别名才可回收。普通 owner 缺证仍保守，next 缺证仅可由其他 owner 单一且一致的
来源与上述真实 payload 证明补足。冲突标记持续到整个 slot 处理结束。

无 user 的 named forwarding 不能覆盖完整的精确 operand 来源。当 target 对该
Value 的全部实际需求 slot 都有非 named 的精确来源、整个 Value 用途完整且 source
与 target 都未被任何实际用途选中时，可忽略这条已被精确证据覆盖的 data fallback。
target 自身若被下游选作来源，仍恢复整条真实 forwarding 链；缺证、无 target slot、
clock、formal/state/special/opaque 边界继续保守。

无普通身份需求的 owner 可能共同认领 packed reconstruction helper。仅对纯
Assign/Concat/ArrayCreate/SliceStatic/Mux、无 result anchor、无真实具名 source 用途、
无活 binding/formal/state/特殊职责的候选，追踪全部实际 live users。所有路径必须
封闭于同一已有 next owner 的真实 scalar/indexed writer.data，且 writer/current/
declaration 与精确 state_update 完全匹配；不经过 enable/index/clock 或其他消费者。
若仅有 user0 的 source-scope state_update，额外要求 writer 唯一真实 owner、声明
唯一 current owner、完整 source 关系只指向该 current，且 source 恰好拥有该一个
活 writer、其余活 operation 全为 Pure。源绑定必须无冲突，RegisterNext 若存在
须匹配实际 writer/data；RegisterCurrent、clock/reset/memory/effect 职责拒绝。
同一原 owner 组的所有活实现都证明同一终点后，才统一迁移 membership；不新增
Node，不改物理运算、writer operands 或状态根。全量只读规划完成后统一发布，
失败或超预算保留整组；最终 owned-operation 起点、计数与 witness 使用新归属。
递归深度 64、缓存 4,096 项、证明与分组各 100,000 步，预算耗尽不发布部分计划。
binding/source-current 索引各按真实图线性建立，不计入上述证明工作步数。

例如活 operation `op1` 的 owner 是 `[A,B]`：若 `A` 有需求 anchor，允许删除
无需求的 `B`；若两者都没有普通需求，则同时保留 `A,B` 并记录 residual。
trace 的 `relation=residual` 记录 operation ID/generation、完整 `owner_ids`、
现场的 `ordinary_retained_owner_count=0` 和规则 `preserve_original_owner_set`。
各 Node 的 `owned_operation` 起点仍记录原始 owner 数量；共享 residual 的解释
须核验完整集合、实际保留决定与后态，以及该 operation 到可观察根的真实路径。

## CombArrayUpdate

`CombArrayUpdate(base, enable0, indices0..., data0, ...) {indexCounts=[k0,...]}`
读取不可变输入快照，按组顺序写入，较晚组覆盖较早组。`k=0` 更新全数组，
`0<k<rank` 更新前缀指定的子数组，`k=rank` 更新单叶；data 的 shape 为剩余后缀。

DCE 在需求固定点之后，从后向前计算每组贡献：确定关闭或越界组删除；
静态目标与需求无交集时删除；确定 enable=1 的合法静态写从先前需求中扣除覆盖；
未知/X/Z 控制和动态索引保守保留可能的数据与控制依赖。data 接收减去目标起点的局部位需求。
例如 `[2,3]` 的 8 位叶数组，写 `[1]` 覆盖全局 `[24,48)`，data 坐标为 `[0,24)`。

较晚确定全数组写可截去早先动态组，将 base 重设为该组 data。
组删除同时修改真实 operands 和 `indexCounts`，全部组消失时原 op 改为 Assign，
不产生非法的零组 CombArrayUpdate。base 没有贡献但语法仍需占位时，使用有定义的同类型零常量，
归属现有 Node，不新增公开 Node。动态写不展开为宽位运算或逐元素 mux。

对于保留组，某轴 extent 恰为 1、且索引可证明是已知常量 0 时，该索引的计算锥不再
参与需求传播。例如 `CombArrayUpdate(a[1], en, idx=0, d) {indexCounts=[1]}` 将实际
index operand 替换为同 LogicalType 的匿名零常量，保持 `base,en,index,data`
布局与 `indexCounts`，然后允许删除旧 idx producer/Node。零常量按完整类型共享，
归属 consumer 已有 Node，不新增公开 Node；未知、X/Z、动态、非零或越界索引仍
保守传播。相同的已知零 singleton-axis 规则也适用于 `grh.sliceArray` 及
`grh.registerReadArrayPort` / `grh.registerWriteArrayPort` / `grh.registerWriteArrayMaskPort`
的实际索引操作数，后者从真实 register declaration 的 shape 确定维长。例如深度 1
memory writer `[enable,index=0,data,clock]` 只替换 index slot，事件、enable、mask、
data 与状态族需求均保持原语义。它消除冗余索引计算，不将 memory 改成另一种状态模型。

## 原生演化与静态快照

通过 `semantic_exchange_start` 在 DCE 前捕获静态 nodes/connections，在 pass 内记录
实际修改、每个退役 Node 的 delete decision 及具体原因，在 pass 返回前提交必要连接变化，
再通过 `semantic_exchange_finish` 导出 after 静态图及 evolution。五文件必须精确重放
全部 Node 和连接，包括 unresolved/candidates；离线工具仅检查，不修补 Node。

GRH 的 delete decision 附带 `dce_deletion`：退役规则、anchor/有需求 anchor 数、
owned/live-owned operation 数，以及端口、受保护边界、状态族、memory 和零宽边界分类。
这些计数描述 pass 判定时的 Node 事实；例如共享 op 仍存活不代表它是该 Node 的删除原因。
该对象不是 operation 删除或 connection 改写的因果记录，后两者须由各自的演化记录证明。

开启 `connection_evidence_at_finish` 时，裁剪 operand 前的
`prepareOperandRewrites(operation)` 批次由原生 walker 核验旧连接的完整 key，
保留实际采用的 source/target、Value/generation、user/generation 和 slot。
后续 `operandRewritten` 只有与这个实际 use 及 reference context 完全一致时才
捕获删边原因；同一个 source 出现在别的 owned operation 或 candidate 组中不够。
该批次在真实图修改、commit 或 abort 时失效，finish 仅编码已捕获事实。

`pruned_operand_boundary` evidence 位于该事务的 `side=before` 连接记录。
`connection_id` 指原始 before 边，`mutation_id` 指确切的删除/替换操作数记录；
`source_node_id/target_node_id` 是该边的两个原 Node；`value_id/value_generation`
是被裁 Value；`operation_id/operation_generation/operand_index` 指原 consumer
及其 slot。`pruned-operand-support.v2` 的 `path` 从该被裁 Value 沿实际定义与
operand 走到发出原连接的终端 use；直接引用为 `[]`。每步包含：
`value_id/value_generation` 是当前 Value；`definition_operation_id/generation`
是它的真实定义 op；`operand_index` 是该 op 实际读取的 slot；
`operand_value_id/generation` 是该 slot 的原 Value，也是下一步的起点。
所有步骤在 rewrite 前核验，不能用 after 图补造路径。终端 use 为最后一步的
定义 op/slot/operand Value，空路径则为原 consumer/slot/Value。

例如 Concat 17 的 slot 2 读取 Value 42，而 Value 42 由 Assign 9 的 slot 0
读取源 Node A 的 Value 8 产生。公开连接 `A -> T` 的终端位于 Assign 9，
Concat 裁剪 Value 42 时记录一步 `42 -> Assign 9[0] -> 8`，把确切 mutation
与确切 boundary emission 连起来。仅比较 Concat 与 Assign 的 operation ID 会
漏掉这条合法删边；只因 A 是同一 target 的原 source 则不足以证明该路径。

终端另外区分两种原生来源：

- `support_kind=boundary_use`：`reference_target_node_id` 为原 target，
  `reference_operation_id/generation/reference_operand_index` 保存 walker 实际采用的
  boundary。精确引用指向终端 consumer 与 slot，wildcard 的 slot 为 null，named
  的 operation 为 0/0 且 slot 为 null；selected-read 指向 Value 的定义 op，slot 为 null。
  `boundary_kind` 为 data、clock、reset 或 predicate。
- `support_kind=fallback_value_owner`：walker 确实从原 Value 的 owner 生成旧边，
  `boundary_kind` 和 reference slot 为 null，reference target 与 operation/generation 为 0。

两种来源均记录终端 Value 的 `value_definition_operation_id/generation`；无定义时为 0/0。
引用上下文与实际被裁 consumer 分别保存，不能用 producer 或 named 引用冒充 consumer。
例如 before 为 `A -> T`，operation 17 的 slot 2 消费 `value 42@generation 0`；
若按 `undemanded_operand_defined_zero` 将此 slot 替换成新零 Value，且两 Node
原身份存活而旧边消失，记录就关联旧边与该 mutation。只将同一 Value 从 slot 2
移动到 slot 1 不能证明删边。未解析边要求全部原 candidate 都有真实匹配支持；
不足时不输出证明，离线 analyzer 将仍未解释的存活端点删边判为验收失败。

另一个实际原因是目标 Node 的 anchor 定义锥被删除，而该 Node 仍因其他活实现
保留。这种变化不产生 operand rewrite。`dead-anchor-cone.v1` 独立声明这类证据：
删除批次开始前，仅为定义 op 将被删除且 Node 不退役的 anchor 捕获原连接及路径；
实际 `operationRemoved` 在擦除前再次核对 Node 仍 anchor 该 Value、该 Value 的
真实定义仍为被删 op，才记录 `mutation/delete/dead_anchor_definition`。
该记录的 subject 为 `anchor`、side 为 `before`、object ID 为原 target Node；
detail 中 `anchor_removal_id` 为独立连续 ID，`pass` 为本次 pass，
`operation_id/generation` 为被删定义 op，`value_id/generation` 为其 anchor Value。

`dead_anchor_cone` 连接 evidence 引用 `anchor_removal_id`，保留原
`connection_id/source_node_id/target_node_id`、非空 `path` 及上述终端 support 字段。
path 从事实中的 anchor Value 起步，第一步定义 op 必须正是实际被删 op；其余
每步的含义与 operand 路径相同。例如 target T 的 anchor Value 42 由 Assign 17
读取 Value 8 产生，Assign 17 被删除而 T 的 DPI 实现仍活，路径
`42 -> Assign 17[0] -> 8` 把旧 `A -> T` 边与实际 anchor 定义删除相连。
终端 source 的 Assign 或状态读取可以仍存活，不要求将其误报为被删除。
同样要求所有原 candidate 的逐条原生支持、原端点原身份存活、旧边在同事务退役，
且最终不存在同完整 key。仅有 owner 共享关系不能替代这些条件。

footer 的 `connectionRemovalEvidenceRecordCount/ConnectionCount` 统计两种原因的
合计；`anchorRemovalRecordCount` 统计实际 anchor 删除事实，
`connectionAnchorRemovalEvidenceRecordCount/ConnectionCount` 单独统计 anchor 证据。

仅来源回收也会使 pass 的 `changed=true`，但不会唤醒 simplify 的 `redundant-elim` dirty 工作项；
只有实际电路变化才触发该后续工作。

## 独立使用

```python
with wolvrix.Session() as session:
    session.read_json_file("post-elim.json", out_design="design.main")
    session.run_pass("split-static-array", design="design.main")
    session.run_pass(
        "dead-code-elim",
        design="design.main",
        args=["-output-key=dce.report"],
        keep_declared_symbols=False,
    )
```

可用参数：

- `-output-key=KEY` 或 `-output-key KEY`：在 session 中写入寄存器活跃性报告；
- `-sample-limit=N` 或 `-sample-limit N`：限制报告中的示例数量。
- `-trace-semantic-nodes=PATH`：可选的原生 Node JSONL 演化记录；
- `-trace-input-sha256=SHA`：绑定该记录的输入身份。

私有 JSONL 的范围是 Node 身份、名字和 op/anchor 归属，header 明确排除
op/value payload；它不能替代公共五文件的连接轨迹。该选项要求 flattened/root-only
树，层级 Path 的回收通过公共 SemanticNode exchange 记录，私有选项在修改 IR 前拒绝此组合。

Python `run_pass(..., timing_output=PATH)` 可另存原生 PassManager 的 steady_clock
JSONL 阶段计时，不增加全图统计。正式性能同时报告 Python 调用边界，保守计入 binding 开销。

`KEY.phase` 另存每张图的子阶段数据，包括 analysis、op/value 删除、SemanticTree 回收的毫秒数，
以及删除/保留的来源节点、名称字节和直接 SemanticId 数。设置 `WOLVRIX_SIMPLIFY_PHASE_TIMING=1`
也会向 stderr 输出总耗时和 `[dce-phase]` 子阶段行。

## 与 simplify 的关系

`simplify` 仍在既有优化序列中复用同一个 `DeadCodeElimPass`，其 dirty 调度、常量折叠和冗余消除不变。
FIRRTL/mixed 在 `comb-loop-elim` 后先做静态数组拆分，再执行独立 DCE；这不替代 simplify 内部规则。
评估独立 DCE 时应单独读取其统计，不能使用整个 simplify 的耗时或删除量。

## 正确性约束

- 端口、效果和外部边界不得因来源回收而丢失；声明符号仅在显式开启保护时必须保留；
- 无 op 但有存活 value 的来源不得误删；
- 所有存活 SemanticId 必须有效，存活 ID、名字、路径不变；
- Node 只删除，内部 op/更新组可按需求缩减，不产生 split/merge lineage；
- 第二次连续执行应达到幂等，不再删除 op/value 或来源节点；
- store→load→store 的 v4 JSON 必须保持一致。
