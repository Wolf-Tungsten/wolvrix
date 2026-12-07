# GRHSIM-event 分图规则

| 编号 | 名称 | 现在所在的 pass | 归属判定 | 状态 |
| --- | --- | --- | --- | --- |
| P-01 | 抽取事件根及事件门 | `grhsim-stage2-cones` / `grhsim-stage2-partition` | 分图 | 已实现 |
| P-02 | 输出与延迟任务实参的执行域 | `grhsim-stage2-cones` | 分图 | 已实现 |
| P-03 | 求闭包并分配锥归属 | `grhsim-stage2-cones` | 分图 | 已实现 |
| P-04 | 标记跨相位和输出可见值 | `grhsim-stage2-cones` | 分图 | 已实现 |
| P-05 | 按副作用拓扑建立 Compute 单运算单位 | `grhsim-stage2-coarsen` | 分图 | 已实现 |
| P-30 | 唤醒源指纹与效果区间 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-31 | 同源组合超节点合并 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-32 | 同源合并不限容量 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-33 | 固定点主体加权与超限隔离 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-34 | 等值比较族成为原子超节点 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-35 | 同状态同事件门写口成组 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-36 | 调用独立成超节点 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-37 | 私有生产者并入唯一组合读者 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-38 | legacy 按代价合并相邻节点 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-39 | adjacent 按静态频次合并相邻节点 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-40 | 用负载画像决定合并 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-41 | 物化跨超节点及跨阶段边界 | `grhsim-stage2-order` / `grhsim-stage2-duplicate` | 分图 | 已实现 |
| P-42 | graph 合并数据邻居和共同读者 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-43 | equal 只做初始合并及私有并入 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-44 | 计入一次超节点进入的固定代价 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-70 | 保留生产者，向部分消费者复制 | `grhsim-stage2-duplicate` | 分图 | 已实现 |
| P-71 | 撤去生产者超节点，移入原件和副本 | `grhsim-stage2-duplicate` | 分图 | 已实现 |
| P-72 | 交错事件门的写口整体剥离到 NBA | `grhsim-stage2-order` | 分图 | 已实现 |
| P-73 | 依赖成环时按状态剥离到 NBA | `grhsim-stage2-order` | 分图 | 已实现 |
| P-74 | 为 NBA 移出或显式发布写口操作数 | `grhsim-stage2-order` | 分图 | 已实现 |
| P-75 | 建立数据、状态反依赖和外部效果边 | `grhsim-stage2-order` | 分图 | 已实现 |
| P-76 | 就绪写优先的 Compute 拓扑顺序 | `grhsim-stage2-order` | 分图 | 已实现 |
| P-77 | 同标注写组按依赖和终止任务截断 | `grhsim-stage2-order` | 分图 | 已实现 |
| P-78 | 节点内先供数和读状态，再按写序执行 | `grhsim-stage2-order` | 分图 | 已实现 |
| P-79 | 将私有组合运算下沉到后续写节点 | `grhsim-stage2-order` | 分图 | 已实现 |
| P-80 | 跨至多八个组合节点推迟兼容写 | `grhsim-stage2-order` | 分图 | 已实现 |
| P-92 | 大超节点的函数分段 | `grhsim-stage3-shape` / `grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-94 | 解除写组和写节点容量上限 | `grhsim-stage2-partition` / `grhsim-stage2-order` | 分图 | 已实现 |
| P-95 | 收缩相邻的无标注同门写节点 | `grhsim-stage2-order` | 分图 | 已实现 |
| P-96 | 压缩空节点并重建读写者调度 | `grhsim-stage2-order` | 分图 | 已实现 |
| P-97 | 私有移动后重建组合节点顺序和指纹 | `grhsim-stage2-partition` | 分图 | 已实现 |
| P-100 | 校验同状态同门的写口共组 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-101 | 校验门控节点的成员和出边 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-102 | 校验同状态的写序与事件门交错 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-103 | 校验数据、状态读和效果先后 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-104 | 校验执行归属、节点类别与事件门 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-105 | 校验 NBA 状态与组合发布 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-106 | 校验状态唤醒集合与方向 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-107 | 校验各阶段锥和可见值 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-108 | 校验副本及目标归属 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-109 | 校验传值边界及唤醒方向 | `grhsim-stage2-verify` | 分图 | 已实现 |
| P-110 | 校验解码族及对应节点 | `grhsim-stage2-verify` | 分图 | 已实现 |

## 规则条目

正确性条款编号沿用 F54 §5.1，归属按 F55 §4.2 判定。条款对应关系为依据代码作出的推断。以下开关默认值以 pass 入口为准，脚本覆盖值列在开关清单中。

### P-01 抽取事件根及事件门

- **动作／改什么**。以所有 `grhsim.edgeDetect` 和需 `fire` 的写口或调用的 `fire` 生产链为 Event 根。收集根时向上追到 `edgeDetect` 即停止标记门链，随后 Event 锥回溯仍读取检测器的采样输入。`eventGate` 把写口或调用的 `fire` 展开为检测器身份列表，按 `OperationId.index` 排序并去重。
- **依据／判据与条件**。边沿型五种寄存器写口（标量、带掩码、数组、数组带掩码、整数组填充）取第 0 操作数。`systemTask` 和 `dpicCall` 有 `eventDriven=true` 时同样取第 0 操作数。锁存器与无事件调用给出空列表，表示恒真。
- **约束／合法性检查**。事件门展开只接受 `edgeDetect` 和恰有两个操作数的 `bitOr`，缺 `fire`、无定义、非允许生产者或无检测器时拒绝。对接 F54 约束一、三、五的事件门恒等判定，保留 F54 §2.1 的轮首采样。
- **开关与默认**。固定启用。
- **例子**。`f1=edgeDetect(clk)`、`f2=edgeDetect(rst)`、`or1=bitOr(f2,f1)`、`fire=bitOr(or1,f2)`、`w=registerWritePort(fire,en,d)`，`clk/rst` 为一位输入，两个检测器都是 `posedge`，历史初值为 `1'b0`，在轮首采样并无条件更新历史。`en` 为一位使能，`d` 为 `q` 的新值，`w` 的状态目标为 `q`，`writerOrder=0`。分类后 `f1,f2,or1,fire` 进入 Event，`w` 属于 Compute，写超节点事件门为 `[f1,f2]`（假定 `f1` 的操作 ID 在先）。
- **归属与状态**。已实现。分图决定轮首执行域和写超节点的门身份，运算数及调用次数保持，判据取图结构，依据静态结构。
- **代码位置**。`lib/transform/grhsim-stage2/cones.cpp` 的 `hasFire`、`eventGate`、`classifyCones`；`lib/transform/grhsim-stage2/partition.cpp` 的 `partitionGraph`。

### P-02 输出与延迟任务实参的执行域

- **动作／改什么**。把 output 端口值、inout 的 `out` 和 `oe`，以及延迟系统任务从第 2 号起的操作数作为输出根。启用活动驱动输出时在 Compute 标记这些根，否则在 Output 标记。延迟任务的调用自身仍从 Compute 根发起，Compute 只沿其 `fire` 与 `callCond` 回溯。
- **依据／判据与条件**。延迟任务名匹配 `strobe`、`monitor`、`fstrobe`、`fmonitor`，均支持带或省略 `$`。选择依据是 `activityDrivenOutputs` 布尔值。
- **约束／合法性检查**。沿 Output 回溯时越过相位边界的事件、外部副作用及事件门操作都停止扩张。Compute 对延迟任务只读前两个操作数。对接约束二、四、七及 F54 §2.1、§2.7，显示实参由收敛后的路径使用。`walk` 把 Event、Output 里的事件与 External 生产者视为相位边界，held 结果由 Compute 提供。
- **开关与默认**。直接 pass 的 `-activity-driven-outputs=0|1` 默认 `0`。F54 Python 流程在参数未设时传 `1`，外部 CLI 可显式传 `0`。
- **例子**。时钟 `clk` 的 `f=edgeDetect(clk)`，`en` 是一位调用条件，`x=bitXor(a,b)` 读同宽输入 `a,b`，事件驱动任务 `systemTask(f,en,x)` 的 `name="$strobe"`，普通输出也接 `x`。关闭时 `x` 的生产者进入 Output，任务留在 Compute。开启时 `x` 的生产者进入 Compute 且 `x` 标为可见，延迟显示仍把 `x` 当作收敛后显示实参。
- **归属与状态**。已实现。分图选择输出计算的执行域。IR 运算数保持，收益取决于活动和分区，开关直接决定执行域。
- **代码位置**。`lib/transform/grhsim-stage2/cones.cpp` 的 `isDelayedDisplay`、`walk`、`classifyCones`；`lib/transform/grhsim-stage2/passes.cpp` 的 `makeStage2Pass`。

### P-03 求闭包并分配锥归属

- **动作／改什么**。以状态写、事件调用和外部副作用操作为 Compute 根，配合 Event 和 Output 根分别逆向走 SSA。用逆拓扑补齐既不在 Event 也不在 Output 的普通操作与 Compute 依赖。主归属按 Compute、Event、Output、Declaration 的顺序取首个满足项，另保留按 SSA 拓扑序排好的 Event、Output 执行列表。
- **依据／判据与条件**。按生产者可达性决定执行域。`walk` 跳过声明。Event/Output 跳过事件操作和外部副作用，Output 另外跳过门链，Compute 遇门链停下。闭包补齐时不给声明和门链加入 Compute。
- **约束／合法性检查**。外层全操作以所有显式 SSA 操作数建图，Kahn 就绪堆以图中操作位置排序，不能排尽则拒绝有环图。对接约束六、七；侧效应相位隔离对应约束四。此处允许纯计算同时出现在相位执行列表并有一个 Compute 主归属。
- **开关与默认**。闭包和归属固定启用。输出根的位置服从 P-02。
- **例子**。令 `com=bitAnd(a,b)`，`f=edgeDetect(com)`，`w=registerWritePort(f,en,com)` 写 `q`，`u=bitXor(a,b)` 没有使用者，`a,b,en` 均为一位输入。分类后 Event 列表为 `[com,f]`，主归属中 `com,w,u` 为 Compute、`f` 为 Event。`u` 由逆拓扑补齐。
- **归属与状态**。已实现。分图按静态依赖分配相位和主归属。GRH 运算不增，跨相位重算取决于图与消费者归属，选择依据静态结构。
- **代码位置**。`lib/transform/grhsim-stage2/cones.cpp` 的 `walk`、`topologicalOperations`、`classifyCones`、`isDeclaration`、`isEvent`。

### P-04 标记跨相位和输出可见值

- **动作／改什么**。发布一份 Compute 生产者的可见值列表，后续以此保护跨相位及输出的使用。
- **依据／判据与条件**。外部集合等于输出根值和 Event、Output 列表中操作的全部操作数的并集。值有定义并且生产者在 Compute 时才纳入 `visible`。
- **约束／合法性检查**。检查生产者和相位位图。对接约束二、四的出边定义。最终边界和验证另行构造。
- **开关与默认**。固定启用。P-02 改变输出根归属并间接影响结果。
- **例子**。输入 `a,b,en` 各一位，`z=bitAnd(a,b)`，`f=edgeDetect(z)`，`w=registerWritePort(f,en,z)` 写 `q`。`z` 的计算也是 `w` 的 Compute 依赖，`f` 在 Event 读 `z`。分类后 `visible` 含 `z`；输入 `a,b` 没有图内生产者。
- **归属与状态**。已实现。分图标注可能形成出边的结构，IR 运算数保持，结果取决于执行域和使用关系，依据静态结构。
- **代码位置**。`lib/transform/grhsim-stage2/cones.cpp` 的 `classifyCones`；标记在 `lib/transform/grhsim-stage2/checkpoint.cpp` 的 `publishSchedule` 和 `readSchedule` 保存和读回。

### P-05 按副作用拓扑建立 Compute 单运算单位

- **动作／改什么**。先依图中外部副作用顺序发起深度优先访问，再补遍历其余操作。依次递归访问每个操作数的生产者、完成时追加当前操作。仅保留主归属为 Compute 的操作，一操作一单位。
- **依据／判据与条件**。同一外部副作用顺序内，SSA 需要时生产者先于使用者。操作数按位置走，延迟任务仅遍历 `fire` 与 `callCond` 两个操作数。
- **约束／合法性检查**。DFS 的三色标记遇未完成祖先即报 `SSA cycle`，已完成操作跳过。对接约束四、六、七。序列化检查点读取时每单位的成员计数必须为 `1`。
- **开关与默认**。固定启用。`-threads` 是共同 pass 参数，`coarsenGraph` 的此参数未使用。
- **例子**。图枚举顺序为 `a1=bitXor(u,v)`、`g=bitAnd(e,h)`、`c1=systemTask(one,g,a1)`、`a2=bitOr(u,v)`、`c2=systemTask(one,g,a2)`。`u,v,e,h` 为一位输入，`one` 为恒真 `fire`，任务均为无事件 `$display`，`g` 为 `callCond`，两任务均以其计算结果作显示实参。假定 `one=constant()` 的值属性为 `1`，Compute 单位顺序为 `[one] [g] [a1] [c1] [a2] [c2]`，外部副作用相对顺序为 `c1,c2`。
- **归属与状态**。已实现。分图建立后续候选的执行单元和定序基础，IR 运算数保持，依赖当前锥归属，依据静态结构。
- **代码位置**。`lib/transform/grhsim-stage2/partition.cpp` 的 `coarsenGraph`；`lib/transform/grhsim-stage2/order.cpp` 的 `computeOperands`、`operationOrder`、`effectTopologicalOperations`；`lib/transform/grhsim-stage2/checkpoint.cpp` 的 `publishSchedule`、`readSchedule`。

### P-30 唤醒源指纹与效果区间

- **改什么与动作**　把组合运算归入效果区间并记录传递唤醒源，按 `(区间, 指纹, 原拓扑位置)` 排列组合单元，供同源和代价规则选候选。调用和 `OpEffect::External` 运算各占一个独立区间，沿原始运算顺序切开前后的区间。
- **依据与判据**　`WakeSources` 有四个 64 位通道。对来源 `(id, isState)` 令 `key=2*id+isState`，`x=key+0x9e3779b97f4a7c15`，接着 `x=(x^(x>>30))*0xbf58476d1ce4e5b9`、`x=(x^(x>>27))*0x94d049bb133111eb`、`h=x^(x>>31)`，按无符号 64 位计算。第 `j` 个通道置位 `(h>>(8*j)) & 63`，合并指纹逐通道按位或。同源比较用相等指纹和 P-31 的占位门槛。
- **条件及合法性检查**　状态读另计声明身份。每个普通组合操作数若来自 Compute 内普通组合生产者，则继承该生产者的源集合，否则记录该操作数值的身份。外部操作与调用隔出区间。同一区间内合并约束见 P-31、P-37、P-38、P-39、P-42，涉及 F54 约束三、四、六和七。等指纹为近似量。
- **开关与默认**　所有 `-partition-mode`，默认 `legacy`。
- **例子**　输入值 `a` 的 ID 为 6，`t=xor(a,a)`，`u=and(t,a)`，`v=registerReadPort()` 读声明 ID 为 6 的 `q`。计算前来源未汇总。计算后 `t,u` 均记录 `(6,false)` 一次，`v` 记录独立的 `(6,true)`。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `hashSource`、`addSource`、`includeSources`、`partitionGraph`。通道数见 `include/transform/grhsim-stage2/stage2.hpp` · `WakeSources`。已实现。
- **归属判定**　分图。无运算增长或复制。指纹近似活动来源，收益随活动和分区而变。它决定候选顺序与效果区间。

### P-31 同源组合超节点合并

- **改什么与动作**　把排序后的当前组合单元并入紧邻的前一个可移动组合超节点，按顺序追加成员。
- **依据与判据**　四通道完全相等且每通道 `popcount ≤ 20`。常规容量检查为 `WL≤K && WR≤K-WL`，普通运算权重 1，固定点权重见 P-33。
- **条件及合法性检查**　前节点可移动，当前运算非外部操作，同效果区间，满足容量或启用 P-32。解码族专用节点另走 P-34。组合/效果分离与依赖及唯一归属对应 F54 约束三、四、六、七。
- **开关与默认**　所有模式生效。容量 `-capacity=64`，`-unbounded-same-source` 关闭。
- **例子**　`A=[u=and(a,b)]`、`B=[v=xor(a,b)]` 相邻，指纹相同，容量 64。合并后 `AB=[u=and(a,b), v=xor(a,b)]`，两值仍各自可见。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`、`sameSources`、`fitsCapacity`。已实现。
- **归属判定**　分图。无运算增长或复制。是否省进入取决于实际共同唤醒，该规则决定分区成员。

### P-32 同源合并不限容量

- **改什么与动作**　初始同源合并跳过 P-31 的容量判据，允许持续追加到同一超节点。
- **依据与判据**　`unboundedSameSource || fits(WL,WR)`。启用时仍须四通道相等且各自占位 ≤20。节点在创建时的可移动资格仍取决于首成员权重 ≤K 且非外部操作。
- **条件及合法性检查**　当前单元非外部操作，目标可移动，同效果区间。同源原子成员和依赖检查沿用 P-31（F54 约束三、四、六、七）。后续私有搬移和代价合并仍检查容量。
- **开关与默认**　`-unbounded-same-source` 默认关闭。
- **例子**　容量 2。排序后 `A=[and(a,b)]`、`B=[xor(a,b)]`、`C=[or(a,b)]` 同源且属于同一区间。关闭时形成 `[and(a,b),xor(a,b)]` 与 `[or(a,b)]`。开启后形成一个三成员超节点。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`。已实现。
- **归属判定**　分图。无运算增长或复制。实际收益与共同唤醒有关，由它决定单元容量和分区。

### P-33 固定点主体加权与超限隔离

- **改什么与动作**　普通单元权重 1。固定点单元以主体操作数加权，并影响合并资格。
- **依据与判据**　`weight=max(1, bodyGraph.operations().size())`。注册节点时 `movable=!external && weight≤K`。反向私有搬移另外跳过任何固定点操作。
- **条件及合法性检查**　主体必须能按 `bodyGraph` 属性找到，否则抛错。以超限固定点为首成员创建的节点不能继续接收同源成员，也不参加私有或代价合并。P-32 另允许已可移动的同源目标追加超限单元。封装操作仍拥有单一原件，对应 F54 约束七。主体语义由其图给出。
- **开关与默认**　`-capacity=64`，`-unbounded-same-source` 默认关闭。
- **例子**　`f=fixedPoint(a)`，属性 `bodyGraph=B`，其中固定点主体 `B` 有 70 个操作。容量 64。原始单元列表 `[fixedPoint(a),u=not(a)]` 在常规容量下保留 `[fixedPoint(a)]` 和 `[not(a)]` 的两个节点，固定点计权 70。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`、`fitsCapacity`。已实现。
- **归属判定**　分图。无运算增长或复制。权重是静态量，约束分区的结构选择。

### P-34 等值比较族成为原子超节点

- **改什么与动作**　把阶段一 `decode` 预先标出的同输入等值比较族安排进一个不参与合并或搬移的组合超节点，记录 `Node::decodeFamily`，保持各比较运算及各自结果。按 F55 §4.2，决定该结构的注解 P-120 也归分图。
- **依据与判据**　最小族规模 8，输入相同，常数两两不同。选族内排序键最早的成员为锚点，族作为一个计数单元且节点初始权重为 1。
- **条件及合法性检查**　全部成员须有 Compute 单元位置且处于同一效果区间。每个普通组合操作数生产者的键须严格小于锚点的键。非 Compute、非组合或外部生产者通过该局部检查。验证与定序仍处理其依赖。涉及 F54 约束六、七。
- **开关与默认**　全部四种模式自动读取阶段一注解，无独立开关。容量未参与接受该族的判定。
- **例子**　八条独立比较 `r0=eq(x,0)`、`r1=eq(x,1)`、`r2=eq(x,2)`、`r3=eq(x,3)`、`r4=eq(x,4)`、`r5=eq(x,5)`、`r6=eq(x,6)`、`r7=eq(x,7)`，`x` 是输入端口，八个常量均在锚点前可用，化简段已标出该族。八个独立单元落入同一个带族号的超节点。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`。上游注解读取和行数检查见 `lib/transform/grhsim-stage1/eliminate.cpp` · `readDecodeFamilies`，阈值见 `include/transform/grhsim-stage1/stage1.hpp` · `minDecodeRows`。已实现。
- **归属判定**　分图。无运算增长或复制。静态合法性决定是否把多个比较作为同一结构，收益依赖下游分区和活动。

### P-35 同状态同事件门写口成组

- **改什么与动作**　沿原始效果拓扑序，将写口按 `(状态声明身份, 规范事件门)` 放入唯一写超节点。
- **依据与判据**　两个键分别相等即合并，容量和画像均不参与初始分组。事件门按检测器 ID 排序去重，恒真门为空。
- **条件及合法性检查**　成员必须是写口且具有同一状态声明与同一事件门。初始组内只含写口，后续由定序处理 `writerOrder` 及必要的 NBA 剥离。对应 F54 约束一、二、三、五、七。
- **开关与默认**　全部四种模式启用。`-unbounded-writes` 的容量豁免作用于后续定序合并。
- **例子**　`w0=registerWriteMaskPort(fire=f, enable=e0, data=d0, mask=m0)` 与 `w1=registerWriteMaskPort(fire=f, enable=e1, data=d1, mask=m1)` 均写 `q`。初始 `[w0]`、`[w1]` 形成一个 Write 节点 `[w0,w1]`。`w2=registerWriteMaskPort(fire=g, enable=e2, data=d2, mask=m2)` 也写 `q`，若 `g` 与 `f` 规范门不同则另起节点。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`、`GateLess::operator()`。`lib/transform/grhsim-stage2/cones.cpp` · `eventGate`、`stateDeclaration`。已实现。
- **归属判定**　分图。无运算增长或复制。画像不参与判据，按状态和门决定强制分区。

### P-36 调用独立成超节点

- **改什么与动作**　起始分区中每个系统任务或 DPI 调用单独创建一个 Call 超节点，记录该调用的事件门。
- **依据与判据**　按操作种类识别 `systemTask`、`dpicCall`。有 `eventDriven=true` 时规范化第一个 `fire` 操作数，无边沿时门为空。
- **条件及合法性检查**　每个调用各注册一次且独享所在节点。调用节点可以持有调用结果，并由边界登记提供给消费者。初始成员天然满足 F54 约束二、三、四、七。
- **开关与默认**　全部四种模式启用。
- **例子**　两条同门调用 `systemTask(fire=f, callCond=ena, displayArg=va)` 和 `r=dpicCall(fire=f, callCond=enb, argument=vb)`，起始结构为 `Call(f,[第一条])` 与 `Call(f,[第二条])`，后一节点可发布 held 结果 `r`。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`。`lib/transform/grhsim-stage2/cones.cpp` · `isCall`、`hasFire`、`eventGate`。已实现。
- **归属判定**　分图。无运算增长或复制。画像不参与判据，直接决定调用的分区和事件门归属。

### P-37 私有生产者并入唯一组合读者

- **改什么与动作**　沿 P-30 的组合顺序反向访问，把生产者的唯一原件搬到全部结果共同的读者节点。更新所有者和两边权重，交由 P-97 重建顺序与指纹。
- **依据与判据**　全部结果的每个使用都有 Compute 单元位置，所有读者恰好落在同一个与生产者不同的组合节点。容量要求 `Wtarget+weight(op)≤K`。该动作依靠结构上的位置和用户集。
- **条件及合法性检查**　源和目标都可移动，同效果区间。生产者不能是固定点，结果不能在 `cones.visible`。目标必须为组合节点，组合无环由 P-97 校验。对应 F54 约束二、四、六、七。
- **开关与默认**　所有模式生效。`-capacity=64`。同源不限容量不传播到这一步。
- **例子**　输入 `a,b,c` 均为无符号 8 位。`A=[t=xor(a,b)]`，`B=[v=and(t,c)]`，`c` 使两节点的唤醒指纹不同。只有 `B` 读 `t`，`t` 未向其他阶段发布，两节点同属一个效果区间，容量 64。之后 `B=[t=xor(a,b),v=and(t,c)]`，空 `A` 从分区移除。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`（组合反向移动）。已实现。
- **归属判定**　分图。搬移原件，无运算增长或复制。唯一读者、容量和收益依赖当前分区。

### P-38 legacy 按代价合并相邻节点

- **改什么与动作**　沿重建后的组合拓扑序，尝试把当前节点并入前一个保留节点。成功后继续以合并节点为左侧，失败则改用当前节点。
- **依据与判据**　设 `U(X,Y)=sourceWeight(X,Y)`。对每通道令 `o=popcount(Y)`、`u=popcount(X&~Y)`，若 `o+u=64` 则返回 256，否则返回四通道 `log1p(u/(64-o-u)) / -log1p(-1/64)` 的均值四舍五入。陪跑 `extra=WL*U(R,L)+WR*U(L,R)`。各个左侧结果在右侧操作数中出现时计一个 `saved`，第三方仍读该值也计。合并要求 `B*saved+F*overlap>W*extra`，固定项见 P-44。
- **条件及合法性检查**　两节点可移动、相邻、同效果区间并满足 `WL+WR≤K`，任意侧有通道占位 >56 时拒绝。没有值边时另需较小节点成员数 ≤16 且 `overlap≥0.5`，因此默认 `F=0` 时必须有值边。默认 `legacy` 沿用初分区指纹，`F` 非零时在私有搬移后重建指纹（P-97）。组合依赖及归属涉及 F54 约束六、七。
- **开关与默认**　`-partition-mode=legacy` 为默认。`-capacity=64`，`-boundary-cost=4`，`-wake-cost=1`，`-fixed-cost=0`。
- **例子**　`L=[t=xor(a,b)]`，`R=[v=and(t,c)]`，`a,b,c` 均为无符号 8 位输入。`t` 同时是输出端口值，P-37 不搬。两者相邻、同效果区间，假设指纹估得 `U(R,L)=1,U(L,R)=0`，容量 64。边界收益 `4*1=4`，陪跑成本 `1*1=1`，合为 `[t=xor(a,b),v=and(t,c)]`，仍发布 `t` 给阶段外。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`、`profitableLegacyMerge`、`sourceWeight`。已实现。
- **归属判定**　分图。无运算增长或复制。使用分区内边界和唤醒来源代理量决定是否改变分区。

### P-39 adjacent 按静态频次合并相邻节点

- **改什么与动作**　沿重建后的组合拓扑序收缩相邻节点。先判固定收益，需时再统计可消去的值边。graph 模式的相邻扫描也采用本动作。
- **依据与判据**　用 P-38 的 `U`。频次 `l=U(L,R),r=U(R,L)`，相等指纹时两者取 0。`b=min(max(U(L,∅)-l,0),max(U(R,∅)-r,0))`。陪跑 `extra=WL*r+WR*l`。若 `F*b>W*extra` 则直接合并，否则统计左到右的不同操作数值数 `saved`，要求 `F*b+B*saved*(l+b)>W*extra`。频次是源集合大小的估计量。
- **条件及合法性检查**　两节点为同效果区间的可移动组合节点且权重和 ≤K，无画像判据时任一通道占位 >56 则拒绝。同一值在右节点出现多次只计一条边。相邻收缩涉及 F54 约束六、七。
- **开关与默认**　`-partition-mode=adjacent` 或 `graph`。这两个模式默认 `K=64,B=8,W=1,F=40`。双侧可用画像时由 P-40 提供频次。
- **例子**　`L=[t=xor(a,b)]`、`R=[v=and(t,c)]`，`t` 同时是阶段可见值，保留相邻的两节点。若估得 `l=0,r=1,b=2`，则 `F*b=80>1`，直接合为 `[t=xor(a,b),v=and(t,c)]`。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `staticFrequency`、`saturatedSources`、`localValueEdges`、`profitableCostMerge`、`partitionGraph`。已实现。
- **归属判定**　分图。无运算增长或复制。判据随边界和预计共同活动改变，结果决定分区。

### P-40 用负载画像决定合并

- **改什么与动作**　在 adjacent 或 graph 的代价合并中，若候选两侧都有画像命中，改用采样到的节点执行率估计共同活动和陪跑，再执行 P-39 的收缩判据。合并后两侧旧节点的画像 ID 取并集。
- **依据与判据**　画像文本首行为 `evals N`，后续行为 `opOrdinal nodeId executions`，运算序号从 1 开始，`p=executions/N`。分别对两侧共有、左独有、右独有的旧节点 ID 计算未命中率 `mC,mL,mR=∏(1-p)`。得到 `both=1-mC+mC*(1-mL)*(1-mR)`、`leftOnly=mC*(1-mL)*mR`、`rightOnly=mC*mL*(1-mR)`。不同旧节点执行率按独立事件处理，同一 ID 在两组同时命中。任一侧缺画像时用 P-39 的静态量。
- **条件及合法性检查**　`N>0`，序号有效且不重复，`executions≤N`，同 `nodeId` 执行率一致。容量、效果区间、可移动性和顺序检查沿用 P-39、P-42（F54 约束六、七）。双侧都有画像时允许指纹占位 >56。
- **开关与默认**　`-partition-profile=PATH` 默认空，只接受 adjacent 或 graph。`B=8,W=1,F=40` 为这两模式默认。
- **例子**　`A=[u=and(a,b)]`、`B=[v=xor(c,d)]` 相邻，`evals 100`，对应画像行为 `5 10 20`、`6 10 20`。两者旧节点 ID 同为 10，得 `both=0.2`、`leftOnly=rightOnly=0`。容量满足时通过 `40*0.2>0`，合成 `[u=and(a,b),v=xor(c,d)]`。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `PartitionProfile::PartitionProfile`、`owner`、`frequency`、`mergeProfiles`、`partitionGraph`。`lib/transform/grhsim-stage2/passes.cpp` · `StagePass::run`、`makeStage2Pass`。已实现。
- **归属判定**　分图。无运算增长或复制。合并决定直接使用负载画像与当前分区。读画像是该判据的输入准备。

### P-41 物化跨超节点及跨阶段边界

- **改什么与动作**　重建 `Schedule::boundaries`。为每个需要跨节点或阶段传递的值记录 Compute 生产者、去重排序的 Compute 读者，以及 Event、Output、NBA 标志。
- **依据与判据**　每值保留条件为 `有外部 Compute 读者 || 是 NBA 操作数 || (有 Compute 生产者 && (Event || Output))`。Event/Output 读取从相应锥操作数取，Output 还含输出端口、双向端口的 out/oe、延迟显示的第 3 个起全部操作数，NBA 从剥离写口全部操作数取。标志位为 1、2、4。批量处理 65536 个值。
- **条件及合法性检查**　Compute 消费者须具有所有者且与生产者不同。延迟显示只把前两个操作数当作 Compute 读，显示参数归 Output。重复读者去重。对应 F54 约束二、四、六、七及 P2，写节点无出边等条件由最终校验核对。
- **开关与默认**　自动。锥归属、输出活动驱动、复制和 NBA 剥离改变边界输入。
- **例子**　`N0=[u=xor(a,b)]`，`N1=[v=and(u,u)]`，输出端口 `out=u`。物化前只有图上的 SSA 使用；物化后记录 `{value:u, producer:N0, consumers:[N1], event:false, output:true, nba:false}`，两次读合成一个读者。输入 `a,b` 各自记录一条 `producer=noNode, consumers:[N0]` 的边界。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `buildBoundaries`、`readsInCompute`。排序和复制中的各次重建共用此函数。已实现。
- **归属判定**　分图。无运算增长或复制。边界由当前分区及跨阶段约束决定，是后续活跃传播与发射的结构输入。

### P-42 graph 合并数据邻居和共同读者

- **改什么与动作**　相邻扫描后，收缩任一直接组合数据依赖的两端，或收缩同一 Compute 定义值的两个组合读者。把成员归入较早拓扑一侧的代表，重排受影响的区间，最终按原始单元位置排每组成员。
- **依据与判据**　直接依赖产生候选。定义值有至少 2 次使用时，按节点号对可移动组合读者去重，取每对连续读者，候选总表排序去重。只一扫候选，按当前代表的拓扑秩选方向，用 P-39/P-40 的严格正收益判据。
- **条件及合法性检查**　跳过同一代表。两侧可移动、同区间且容量合适。可在右端秩收缩时优先选右端，可在左端秩收缩时其次选左端。否则从左往后继、从右往前驱查秩区间内的受影响点。两侧交集表示经过第三节点的替代路径，拒绝收缩。搜索合计最多检查 256 条邻接记录，超预算也跳过。影响点重新分配原秩槽位。对应 F54 约束六、七。
- **开关与默认**　`-partition-mode=graph`，默认模式为 `legacy`。容量和代价沿 P-39，画像沿 P-40。
- **例子**　相邻扫描后的秩为 `A=[u=and(x,a)]`、`M=[m=not(z)]`、`B=[v=xor(x,b)]`。Compute 生产者 `x=or(p,q)` 先于三者，`M` 与两侧无数据依赖。若 `A,B` 通过成本判据，则从 `x` 的共同读者候选收缩为 `AB=[u=and(x,a),v=xor(x,b)]`，`M=[m=not(z)]` 保持独立。若另有 `A→M→B` 替代路径则拒绝。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`、`CandidateGraph::prepare`、`CandidateGraph::contract`、`Owners::find`、`Owners::join`。已实现。
- **归属判定**　分图。无运算增长或复制。候选、活动收益、容量和无环性均依赖当前分区，直接选择合并。

### P-43 equal 只做初始合并及私有并入

- **改什么与动作**　沿 P-31/P-34/P-35/P-36 建初始节点，执行 P-37 并重建拓扑，然后直接压紧非空组合节点并附加原顺序的效果节点。
- **依据与判据**　`partitionMode==Equal` 时既非 `legacy`，也未置 `hasCost`，因此共同结构规则执行后跳过下一轮相邻及图邻居收缩的判据。
- **条件及合法性检查**　各共同动作仍检查同源、合法成员、容量及拓扑，画像选项只允许 adjacent 或 graph。依据 F54 约束一至四、六、七，后续定序负责约束五。
- **开关与默认**　`-partition-mode=equal` 显式选择，默认 `legacy`。解析器仍给 B=8、F=40，equal 省略使用这两个参数的代价合并。
- **例子**　`L=[t=xor(a,b)]`、`R=[v=and(t,c)]` 两节点相邻，`t` 阶段可见，两者指纹不同。经过 equal 后保持 `[t=xor(a,b)]` 与 `[v=and(t,c)]`，即使满足 legacy 的相邻代价条件。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `partitionGraph`。`lib/transform/grhsim-stage2/passes.cpp` · `makeStage2Pass`。已实现。
- **归属判定**　分图。无运算增长或复制。模式决定哪些结构规则进入日程，结果因分区而异。

### P-44 计入一次超节点进入的固定代价

- **改什么与动作**　允许相邻合并和 graph 合并用共同活动时少进入一次的收益抵消陪跑。legacy 的固定项还允许没有直接值边的小节点成为候选。
- **依据与判据**　legacy 使用 `overlap=Σpopcount(L_lane&R_lane)/Σpopcount(L_lane|R_lane)`，分母为零取 1，`F=0` 时整个重叠量直接取 0。收益加 `F*overlap`。没有值边时要求 `min(成员数L,成员数R)≤16 && overlap≥0.5`。adjacent/graph 加 `F*both`，正收益足够时可跳过计算边界收益。
- **条件及合法性检查**　两节点的可移动性、区间、容量和收缩拓扑限制沿用 P-38/P-39/P-42（F54 约束六、七）。
- **开关与默认**　`-fixed-cost` 在 legacy 默认 0，其余模式解析默认 40，equal 跳过使用该固定项的合并。允许在 partition pass 层显式设 0。
- **例子**　`a,b,c` 均为一位无符号输入。`A=[u=and(a,b)]`、`B=[v=mux(select=a, true=b, false=c)]` 相邻且无节点间值边。若指纹无碰撞，`overlap=2/3`、`extra=1`。legacy 中 `F=0` 时保留两个节点，设 `F=4` 时 `4*2/3>1`，合为 `[u=and(a,b),v=mux(a,b,c)]`。
- **代码位置与状态**　`lib/transform/grhsim-stage2/partition.cpp` · `sourceOverlap`、`profitableLegacyMerge`、`profitableCostMerge`、`partitionGraph`。`include/transform/grhsim-stage2/stage2.hpp` · `defaultFixedCost`、`costPartitionFixedCost`。已实现。
- **归属判定**　分图。无运算增长或复制。收益随两节点共同活动变化，改变合并决策。

### P-70 保留生产者，向部分消费者复制

- **改什么／动作**　按生产者成员顺序为每个接受的消费者克隆一份纯运算和结果值，复制操作属性及操作、值的源位置。已有副本的结果替换后续克隆的同锥操作数。替换该消费者中对原结果的全部操作数引用，登记副本归属。保留生产者超节点及其余消费者。
- **条件与合法性检查／约束**　需要尚无 Compute 顺序、副本和复制统计的分区。生产者是无门、无解码族的组合超节点，`0 < m ≤ maxMembers` 且 `m < capacityLimit`。允许 `assign`、静态切片、拼接、按位非/与/或/异或/同或、逻辑非/与/或、等/不等/大小比较、加/减、多路选择。每个运算为 `Pure`，最多 4 个操作数、恰好 1 个结果，均为宽度 `≤64` 的无数组形状 `Logic`。Event／Output 等阶段可见值或无 owner 的使用使整个候选退出。接收单元非空、非调用、无解码族，成员为纯运算、读状态或无 `writeGroup` 属性的写口，且排除 `fixedPoint`。检查 `dstSize + m ≤ capacityLimit` 以及生产者没有来自该接收单元的直接操作数。对应 F54 约束二、四、六、七及复制条款，完整跨节点无环性由定序／验证复查。
- **依据与判据**　令 `m` 为生产者成员数，`r` 为接受者数，`u_d` 为接受者 `d` 使用的不同生产者结果数，`w_d` 为新唤醒源估计，`B/F/W` 为 boundary/fixed/wake cost。新唤醒源是生产者外部操作数的指纹，相对接受者已有的独立外部操作数及状态读指纹求差，已有源排除生产者结果。输入指纹空取 0，已有任一槽位的位数 `>56` 取 256，其余取 `sourceWeight(incoming,existing)`。部分接收时单独剔除 `B·u_d ≤ m + W·(dstSize_d+m)·w_d` 的接受者。总收益 `B·Σu_d`，总代价 `m·r + W·Σ[(dstSize_d+m)·w_d]`。严格收益大于代价才给分，分为 `收益/max(1,代价)`，等分按生产者编号升序。逐个选取时剔除已参与变更的生产者和接受者并重算，累计新增工作 `Σ[activity(member)·1]·r` 不超过 `epsilon·C_op(before)`。活动率默认 1，有旧 `f54.activity` 等属性时使用其取值。
- **开关与默认**　`-epsilon=0` 关闭复制，合法范围 `[0,1]`。`-max-members=4`、`-boundary-cost=4`、`-fixed-cost=4`、`-wake-cost=1`。`-decisions-output=PATH` 默认空，提供时将接受的决定写入 CSV 并保存前后统计，`epsilon=0` 时 CSV 只有表头，前后统计相同。
- **例子**　图中均为 8 位整数。改写前 `P:[v=bitAnd(a,b)]`，`D:[t=bitXor(v,a), y=bitOr(t,b)]`，另一个含调用的消费者读取 `v`。`D` 本来已因 `a,b` 唤醒，故 `u_D=1,w_D=0`，默认收益 4、代价 1。若剩余预算至少 1，改为 `D:[v'=bitAnd(a,b), t=bitXor(v',a), y=bitOr(t,b)]`，调用侧继续用 `P.v`。
- **代码位置**　`lib/transform/grhsim-stage2/duplicate.cpp` 的 `cheapValue`、`cheapOperation`、`canReceive`、`estimate`、`absorb`、`duplicateGraph`，`lib/transform/grhsim-stage2/partition.cpp` 的 `sourceWeight`，`lib/transform/grhsim-stage1/activity-model.cpp` 的 `activity`、`evaluateModel`。
- **归属与状态**　分图，已实现。增加同一计算的独立副本，在保留发布和复制之间取舍。取舍依赖消费者分区、估计唤醒和活动率预算。

### P-71 撤去生产者超节点，移入原件和副本

- **改什么／动作**　全部消费者获准接收且候选通过判据时，将原运算移到按编号排序的首个消费者，其余消费者按 P-70 克隆并改接结果。原生产者置空，由定序压缩时移除。总副本运算数为 `m·(r−1)`。
- **条件与合法性检查／约束**　沿用 P-70 的纯运算、门控、接收容量、回边及阶段可见性检查。全部不同消费者都保留且至少一个接收者，才移入原件。对应 F54 约束二、四、六、七和复制条款。
- **依据与判据**　先计算全部接受者，再决定是否消去源单元。沿用 P-70 符号，令 `p` 为原生产者发布的不同结果数。总收益 `B·Σu_d + F + B·p`，总代价 `m·(r−1) + W·Σ[(dstSize_d+m)·w_d]`。排序、已参与单元排除和严格收益检查沿用 P-70。预算增量为 `Σ[activity(member)·1]·(r−1)`，活动率默认 1；失去一个接受者后按保留原件的公式重算。
- **开关与默认**　与 P-70 相同，`-epsilon` 默认为 0。
- **例子**　均为 8 位整数。改写前 `P:[v=bitAnd(a,b)]`，两个消费者 `D1:[t1=bitXor(v,a), y1=bitOr(t1,b)]` 和 `D2:[t2=bitOr(v,a), y2=bitXor(t2,b)]` 已独立依赖 `a,b`，`D1` 编号较小。默认收益 `4·2+4+4=16`、代价 `1·(2−1)=1`，剩余预算至少 1 时改为 `D1:[v=bitAnd(a,b),t1=bitXor(v,a),y1=bitOr(t1,b)]`，`D2:[v'=bitAnd(a,b),t2=bitOr(v',a),y2=bitXor(t2,b)]`，`P` 清空。
- **代码位置**　`lib/transform/grhsim-stage2/duplicate.cpp` 的 `estimate`、`absorb`、`duplicateGraph`，`lib/transform/grhsim-stage2/order.cpp` 的 `orderGraph`。
- **归属与状态**　分图，已实现。可增加运算副本，也可只搬移原件；依赖当前分区、估计唤醒和活动率预算决定是否省去生产者单元。

### P-72 交错事件门的写口整体剥离到 NBA

- **改什么／动作**　移出该状态的全部写口，按 `writerOrder` 登记到 `State.nba`，不分配 Compute 活动位。剥离后的 NBA 操作数处理见 P-74。
- **条件与合法性检查／约束**　以寄存器或锁存器声明为单位，逐写口取得规范事件门。同一个门 `G` 出现在两个不相邻的连续段时剥离该状态。对应 F54 约束一、五、六、七和 §2.6。
- **依据与判据**　按 `writerOrder` 排序，只有门发生变化时才插入已见门集合，重复插入失败即剥离。没有活动率或大小阈值。
- **开关与默认**　定序时固定执行。
- **例子**　位宽 8 的寄存器 `q` 有 `write(fA,en0,d0, q,order=0)`、`write(fB,en1,d1,q,order=1)`、`write(fA,en2,d2,q,order=2)`。每次写的操作数依次是 fire、一位使能、8 位数据，`q` 和序号为属性。门序列 A/B/A 使三个写口按 0、1、2 进入 `NBA(q)`。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `orderGraph`、`peelWriters`、`DependencyGraph::updateWriters`。
- **归属与状态**　分图，已实现。选择写的阶段并更改节点归属，由写口及门的拓扑关系决定。剥离本身搬移已有写口，发布运算见 P-74。

### P-73 依赖成环时按状态剥离到 NBA

- **改什么／动作**　对 Compute 节点与依赖边求强连通分量。每轮从有状态标签的环中选一个状态，把该状态的全部写口移到 NBA，更新受影响节点的数据边及状态边后重算。
- **条件与合法性检查／约束**　只有状态边的两个端点同属一个强连通分量才把该状态列为候选。无候选且仍有环内边时报数据或效果依赖环。对应 F54 约束五、六、七和 §2.6。剥离后不再为该状态添加反依赖或写序边。
- **依据与判据**　取最小字典序键 `(数组形状非空, width, 状态编号)`。先标量后数组、窄状态优先、同宽取先登记者。迭代到无状态候选且无残留环。
- **开关与默认**　定序时固定执行。
- **例子**　标量寄存器 `a,b` 均为 8 位，`a` 先声明。两个节点为 `A:[rb=read(b),write(f,eA,rb,a,order=0)]` 和 `B:[ra=read(a),write(f,eB,ra,b,order=0)]`，写参数为 fire、使能、数据，目标状态和序号为属性。两条读先于写边互成环，优先选 `a`。改为组合节点 `[rb=read(b)]` 和 `[eA'=assign(eA)]`，其中 `rb` 的组合节点排在 B 前，NBA 保存 `write(f,eA',rb,a,order=0)`。`eA` 为输入端口。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `stronglyConnected`、`chooseState`、`orderGraph`、`DependencyGraph::update`。
- **归属与状态**　分图，已实现。依据当前分区的环和状态形状选择就地写或 NBA，剥离步骤保留写口个数，不读画像。

### P-74 为 NBA 移出或显式发布写口操作数

- **改什么／动作**　对被剥离写口的非 fire 操作数沿定义回溯。已有组合值直接使用，非组合超节点中的纯运算和状态读移入新组合节点（一次剥离中，每个原节点至多建一个移出节点）。写口直接使用的值若没有组合生产者且其生产者不可移出，改接独立组合节点的 `assign(value)` 发布结果。同一次定序中的多批剥离可复用同一个原值的发布结果。
- **条件与合法性检查／约束**　时钟写从槽 1 开始处理使能、索引、数据、掩码，锁存器从槽 0 开始，使能、数据、掩码均在内。只搬 `Pure` 或 `ReadState`；原节点无剩余写口时按是否仍有调用更新类别，无调用则清空门。新发布沿用原值逻辑类型，发布运算活动率设为 `0.0`，必要时拷原值活动率。对应 F54 约束二、四、六、七和 §2.6。边界与依赖随新归属重建。
- **依据与判据**　按是否有 Compute 组合生产者、可搬移的纯/读状态生产者判定，无法跟随的直接操作数用 `assign`。无性能阈值。
- **开关与默认**　由 P-72 或 P-73 触发。
- **例子**　一次剥离收到节点 `W:[r=read(q), d=bitAnd(r,x), writeArrayMask(f,e,i,d,m,A,order=0)]`。`q` 为标量状态，`x` 为和 `r` 同宽的输入。写口的操作数依次是边沿火信号 `f`、一位使能 `e`、索引 `i`、数据 `d` 和同宽掩码 `m`。`A` 为状态属性，`e,i,m` 从端口直供。改为组合节点 `[r=read(q),d=bitAnd(r,x)]`，另建 `e'=assign(e)`、`i'=assign(i)`、`m'=assign(m)` 的三个组合节点，NBA 记录 `writeArrayMask(f,e',i',d,m',A,order=0)`。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `firstDataOperand`、`peelWriters`。
- **归属与状态**　分图，已实现。由定序后的分区选择直接供值、移出节点或新增发布运算。新增的 `assign` 用来保证阶段可用性，不以画像收益为条件。

### P-75 建立数据、状态反依赖和外部效果边

- **改什么／动作**　为不同 owner 的生产和消费建立数据边。每个就地状态将按 `writerOrder` 相邻且 owner 不同的写节点连成链，所有不在首写节点的 Compute 读者指向首写节点。外部效果按其约束的顺序将不同 owner 串起。
- **条件与合法性检查／约束**　按 SSA 操作数深度优先遍历，先遍历图顺序中的 `External` 根，再遍历其他操作，先出生产者，SSA 回边报错。延迟显示任务的 Compute 操作数只含 fire 和调用使能，其显示参数从第 2 槽起由 Output 读取。只串有 Compute owner 的效果。NBA 状态省去状态相关的两类边。对应 F54 约束四、五、六及 §2.5。
- **依据与判据**　以实际操作数、状态声明、写顺序、效果排序和 owner 为判据。节点外数据生产者及状态读者去重，无活动率阈值。
- **开关与默认**　定序时固定执行。
- **例子**　`N0:[r=read(s),d=add(r,x)]`、`N1:[write(fA,eA,d,s,order=0)]`、`N2:[write(fB,eB,b,s,order=1)]`，其中两个 write 的操作数为 fire、使能、数据。记录数据边 `N0→N1`、反依赖 `N0→N1`、写顺序 `N1→N2`。若另外两个效果 `systemTask(f,e,v)` 分处 `N3,N4`，按外部效果遍历次序增加 `N3→N4`。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `computeOperands`、`operationOrder`、`collectNodeInputs`、`DependencyGraph::DependencyGraph`、`DependencyGraph::updateWriters`。
- **归属与状态**　分图，已实现。依据节点归属和状态阶段决定约束边，不改变图运算数量或形态，不读画像。

### P-76 就绪写优先的 Compute 拓扑顺序

- **改什么／动作**　在合法依赖图上生成混排的 Compute 顺序。
- **条件与合法性检查／约束**　只有非空且入度为零的节点可初始入队，执行该节点的顺序位置才递减后继入度。压缩时若排序长度不同于非空节点数则报错。对应 F54 约束五、六、七。
- **依据与判据**　维护两个最小节点编号堆，写节点堆非空即取该堆最小，否则取其他堆最小。两堆均空即结束。
- **开关与默认**　定序时固定执行。
- **例子**　`N0:[d=bitAnd(a,b)]` 给 `N2:[write(f,e,d,q,order=0)]` 供数，`N1:[y=bitOr(c,d0)]` 与它们无边。起初 N0、N1 就绪，取 N0 后 N2 就绪，产出顺序 `[N0,N2,N1]`。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `computeOrder`、`orderGraph`。
- **归属与状态**　分图，已实现。依据当前分区的依赖边，在多个合法序列之间决定扫描顺序，无运算复制或活动率输入。

### P-77 同标注写组按依赖和终止任务截断

- **改什么／动作**　扫描初始拓扑序，为同一 `f54.state.write-group` 暂存写节点，后续节点与待发节点合并，沿用待发节点编号并更新 owner。达到期限或容量、门不一致、或组内没有更多节点时发出待发节点。
- **条件与合法性检查／约束**　候选节点只能含写口，每个成员必须有同一个整数写组标注。合并要求规范门相同。待发期限取该组已积累的现有期限、本次节点最早外部依赖位置和下一 `finish/stop/fatal` 调用位置中的最小值，任务名可带 `$`。同标注组内的状态边不计期限，写序由组内原序和后续成员排序保证。终止调用前发出待发组。对应 F54 约束一、三、五、六、七及 §2.7 的可观察效果。
- **依据与判据**　`capacityLimit` 默认 64，`unboundedWrites` 为真取 `size_t` 最大值。合并要求 `pending.size + next.size ≤ limit`，若合到 `≥limit` 即发出。每个组在扫描时按最早期限截断。
- **开关与默认**　共享分图参数 `-capacity=64`、`-unbounded-writes` 默认关。写组标注由阶段一图提供，定序 pass 没有额外开关。
- **例子**　同标注 7 的 `N0:[write(f,e0,d0,q0,order=0)]`、`N2:[write(f,e1,d1,q1,order=1)]` 中间是 `N1:[d1=add(a,b)]`。若无相关出边期限，则从 `[N0,N1,N2]` 变为 `[N1,N0+N2]`。若中间另有 `systemTask(f,c, name="$finish")`，先发出 N0，再执行终止任务，N2 单独保留。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `groupWrites`、`orderGraph`。
- **归属与状态**　分图，已实现。根据写组标注、门、当前分区的期限和容量决定合并，不新增运算；标注自身的生成在阶段一。

### P-78 节点内先供数和读状态，再按写序执行

- **改什么／动作**　对每个节点的成员定序。普通成员依效果保持的操作拓扑顺序，写口排在普通成员之后，按 `writerOrder` 升序，再按原操作拓扑位置打破相同序号。
- **条件与合法性检查／约束**　写口无结果，原 SSA 拓扑由 P-75 建立。计算依赖环前剥离所新增的发布运算按该拓扑定位置，依赖环中剥离所新增的发布运算按图枚举顺序追加位置。后处理对每个 Write 节点稳定地把非写成员前移，各侧保留原相对顺序。对应 F54 约束一、五、六和 §2.5。
- **依据与判据**　普通成员键 `(false,0,原拓扑位置)`，写口键 `(true,writerOrder,原拓扑位置)`。
- **开关与默认**　定序时固定执行。
- **例子**　一节点最初列为 `[write(f,e1,d1,q,order=1), r=read(q), d0=add(r,x), write(f,e0,d0,q,order=0)]`。`f` 是同一个边沿门，`e0,e1` 是一位使能，`q`、`x`、`d1` 为等宽标量。两个写口的操作数依次为 fire、使能、新值，`q` 和 `order` 表示写口属性。排序后为 `[r,d0,write(f,e0,d0,q,order=0),write(f,e1,d1,q,order=1)]`。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `operationOrder`、`orderGraph`、`optimizeOrderedGraph`。
- **归属与状态**　分图，已实现。按已有节点内成员和写序决定执行顺序，不增加运算，不读画像。

### P-79 将私有组合运算下沉到后续写节点

- **改什么／动作**　逆 Compute 顺序、逆源节点成员顺序，把组合节点中的纯运算或状态读搬到它全部使用者所在的同一个后续写节点，按依赖顺序插入到目标已有成员之前。清除已经搬空的组合节点。
- **条件与合法性检查／约束**　结果不得为阶段可见，也不得被无 Compute owner 的操作使用；目标节点仅由纯运算、状态读和写口组成。源解码族按不可分处理，源 `fixedPoint` 跳过。状态读的目标顺序位置必须 `≤` 该状态的首个就地写节点位置。对应 F54 约束二、三、六、七。
- **依据与判据**　接受时要求目标权重 `< limit`，每搬一运算加 1。写容量默认 64，`unboundedWrites` 开时取 `size_t` 最大值。节点权重通常为成员数；解码族权重 1，`fixedPoint` 的单运算权重替换为 `max(1,子图运算数)`。一次逆序扫描，当一条私有链的下游已搬走，上游用更新后的 owner 评估。
- **开关与默认**　共享 `-capacity=64`、`-unbounded-writes` 默认关。
- **例子**　初始 `C:[r=read(q),t=add(r,x)]`、`W:[write(f,e,t,q,order=0)]`，`r,t` 无外部使用，W 是 q 首写。逆序先搬 t，后搬 r，得到 `W:[r=read(q),t=add(r,x),write(f,e,t,q,order=0)]`，C 清空。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `optimizeOrderedGraph`。
- **归属与状态**　分图，已实现。不复制运算。收益和是否可做取决于使用者分区、写门和排序位置；它把运算移入门控写超节点。

### P-80 跨至多八个组合节点推迟兼容写

- **改什么／动作**　把同门的纯写节点推迟过之间的纯组合节点，使兼容写节点连续，供 P-95 收缩。纯写节点容许内部纯运算和状态读。组末未用于合并的组合间隙保留在写组之后。
- **条件与合法性检查／约束**　写节点无 `writeGroup` 标注，均无外部效果。同门、总权重在限额内才能合并。遇到调用、其他效果、不同门或容量冲突时提交当前组。组合节点不得因移动而越过状态读顺序约束，代码利用已定序图无写节点数据出边、无写后的 Compute 状态读这一前提。保留写节点的原相对次序。对应 F54 约束二、三、五、六、七。
- **依据与判据**　最多跨过 8 个纯组合节点，条件为 `crossed + gap.size < 8` 才继续收集间隙；权重及写容量同 P-79。单遍缓冲，遇到组结束时提交。
- **开关与默认**　共享 `-capacity=64`、`-unbounded-writes` 默认关；跨越上限 8 为常数。
- **例子**　初始 `[W0:[write(f,e0,d0,q0,order=0)], C:[d1=add(x,y)], W1:[write(f,e1,d1,q1,order=0)]]`。两个写同门、均无标注、没有外部效果或状态读冲突，变为 `[C:[d1=add(x,y)], W0:[write(f,e0,d0,q0,order=0)], W1:[write(f,e1,d1,q1,order=0)]]`。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `optimizeOrderedGraph`。
- **归属与状态**　分图，已实现。通过当前分区、门和大小决定组形态，不复制运算，不读画像。

### P-92 大超节点的函数分段

- **改什么／动作**　给一个 Compute 超节点的顺序体规划连续函数段。段间值放入调用者局部帧，同段临时值在段内声明，持久值沿用原存储。共享写守卫只求值一次，分段后各次受守卫的计算和写复用该结果。整个超节点仍由同一事件门和活动位调度，依次调用各段，已选择聚合的活动掩码和表通知在节点尾统一发布。
- **条件与合法性检查／约束**　解码族走专用路径。沿已定序成员和写守卫的顺序下放语句。按成员位置切开时，连续数组写至多扫到本段尾，遇到不同守卫或需单独发射的缓存准备等条件即截断。段局部变量按生成语句实际引用所在段归位，跨段引用改用 `frame.`。后续 `verifyShape` 要求段尾严格递增、首段非空且末段覆盖全部语句，有帧字段时必须有段。对应 F54 约束三、五、六、七（推断）。
- **依据与判据**　开关为真且 `members.size() > maxFunctionOps` 才选分段路线。普通成员在原下标非零且整除 `maxFunctionOps` 的位置切段。共享守卫的私有生产者达到该阈值时先结束上一段，随后每处理 `maxFunctionOps` 个生产者尝试切段。只保存非空、新的语句段尾。只有多个段尾或存在帧字段时，骨架才调用分段函数。阈值按成员计数，实际 C++ 语句数可因缓存、守卫及数组写展开而变化。
- **开关与默认**　`-segment-large-supernodes=0`，`-max-function-ops=64`，后者要求正整数。命令行与 Make 对应项见下表。
- **例子**　取 `maxFunctionOps=2`，原组合节点按序运行 `x=bitAnd(a,b), v=bitXor(x,c), y=bitOr(v,d)`，`a,b,c,d` 均为 8 位输入。切分后第一段计算 `x,v`，`v` 通过帧给第二段计算 `y`，`x` 留在第一段。两段仍共用原超节点的唤醒。已有 ROB 计数模型 `ptmp/firrtl-ingest/F54/rob/r51/graph-count/model/grhsim_Rob_tu19.cpp` 中，同一个节点的两段调用如下。

  ```cpp
  F54Frame_853 frame;
  compute_node_853_segment_0(changed, f54_count_changed, frame);
  compute_node_853_segment_1(changed, f54_count_changed, frame);
  ```

- **代码位置**　`lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`（其中的 `lowerWrites`）、`segmentValues`、`SegmentLocals::finish`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `takeComputeBody`、`addCompute`，`lib/transform/grhsim-stage3/passes.cpp` 的 `makeStage3Pass`，`lib/transform/grhsim-stage3/verify.cpp` 的 `verifyShape`。
- **归属与状态**　分图，待迁移至分图。当前按分区后的成员数及守卫布局在单函数和连续函数段之间选择。IR 运算数及副本数保持，生成代码可新增调用和帧访问。分段判定只用静态信息，动态开销随超节点的实际活动变化。与[发射规则表](emit-rules.md)共用 P-92。既定段界到 C++ 的映射见 E-13。

### P-94 解除写组和写节点容量上限

- **改什么／动作**　定序的两个容量入口均改用 `size_t` 最大值，分别用于标注写组及后处理。后处理的同一容量上限用于私有计算下沉、推迟无标注写和相邻无标注写收缩。
- **依据与判据**　`limit = unboundedWrites ? max(size_t) : capacityLimit()`。标注组以写口数计，后处理以节点成员权重计。P-31 的普通组合容量和 P-35 的初始写口归组各自按原判据执行。
- **条件与合法性检查／约束**　P-77 的门、组标注、外部依赖、终止任务截止位置继续生效。P-79 的私有使用和读先于写、P-80 和 P-95 的门和副作用限制继续生效。对应 F54 约束二、三、五、六、七。
- **开关与默认**　`-unbounded-writes` 默认关。partition 接收开关；经过图元数据时以 `f54.stage2.unbounded-writes=true` 传给 order，字段缺省为假。默认容量 64。
- **例子**　设 `capacity=2`。三个节点各写一个不同的 8 位寄存器，`W_i=[registerWritePort(f,e,d_i)]`，目标为 `q_i`、`writerOrder=0`，共用门 `f`、一位使能 `e` 和同一 `writeGroup` 标注，三者之间无依赖和终止任务。默认合成一个二写组和一个单写组，开启后得到一个三写组。
- **代码位置**　`lib/transform/grhsim-stage2/passes.cpp` 的 `makeStage2Pass`、`StagePass::run`，`lib/transform/grhsim-stage2/checkpoint.cpp` 的 `publishSchedule`、`readSchedule`，`lib/transform/grhsim-stage2/order.cpp` 的 `groupWrites`、`optimizeOrderedGraph`。
- **归属与状态**　分图，已实现。分区的写组和节点容量成为可选的结构决定。运算数与副本数保持，判据取静态结构。

### P-95 收缩相邻的无标注同门写节点

- **改什么／动作**　沿 P-80 得到的顺序，把兼容的相邻写节点并入前一个节点，随后把其内部非写成员稳定移动到写口之前。
- **依据与判据**　两节点事件门相同，累计权重 `w≤limit && nextWeight≤limit-w` 才追加。默认 `limit=64`，P-94 可放宽。权重沿 P-79，成功后累计权重并继续扫描。
- **条件与合法性检查／约束**　双方均为 Write 节点，成员只含纯运算、状态读和写口，所有写口均无 `writeGroup` 标注。两个已有成员序列顺接，再稳定地分出读与写；沿用原合法顺序保证读先于写（推断），对应 F54 约束二、三、五、六、七。
- **开关与默认**　order 中固定执行，容量从 partition 传入。
- **例子**　已定序的 `W0:[r=registerReadPort() 读 q1, registerWritePort(f,e0,r) 写 q0]`、`W1:[registerWritePort(f,e1,b) 写 q1]` 连续，`f` 为同一门，`e0,e1` 为一位使能，`r,b` 为同宽数据。各写口 `writerOrder=0`，容量至少 3。收缩为 `[r=registerReadPort(), registerWritePort(f,e0,r), registerWritePort(f,e1,b)]`，`r` 仍在对 `q1` 的写之前取得该轮首值。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `optimizeOrderedGraph`。
- **归属与状态**　分图，已实现。根据当前顺序、写口门和容量选择合组，涉及分区及门控活动，不读画像，无新增运算或副本。

### P-96 压缩空节点并重建读写者调度

- **改什么／动作**　先删除空节点，重映射 Compute、状态读者/写者和副本目标。再按后处理后的 Compute 顺序压实编号，重建搬移后的唯一状态读者集合，按新 owner 映射并去重写者。传值边界的共享构造见 P-41。
- **条件与合法性检查／约束**　初次压缩的非空节点数须与 Compute 顺序长度相等。以状态读取实际所在节点进行重建。写者集合支持同状态各写节点互相激活。对应 F54 约束六、七及 §2.4。
- **依据与判据**　过滤空成员节点，按新顺序逐一给出连续编号。每个节点对同一状态的多次读只记一项，两个原写节点合并以后同一状态的两个写者映射成一项。
- **开关与默认**　定序时固定执行。
- **例子**　N1 为空，N0 为 `[r=read(q),d=bitNot(r)]`，N2 为 `[write(f,e,d,q,order=0)]`。初始 Compute `[N0,N2]`、`q:{readers=[0],writers=[2]}`，首轮压缩后变为 `[N0,N1]`、`q:{readers=[0],writers=[1]}`。若后处理又把两步私有计算搬入写节点，则只余 `N0:[r=read(q),d=bitNot(r),write(f,e,d,q,order=0)]`、`q:{readers=[0],writers=[0]}`。
- **代码位置**　`lib/transform/grhsim-stage2/order.cpp` 的 `orderGraph`、`optimizeOrderedGraph`、`DependencyGraph::takeAccess`。
- **归属与状态**　分图，已实现。把既定分区落实到调度及状态激活关系，无运算增加和画像输入。

### P-97 私有移动后重建组合节点顺序和指纹

- **改什么／动作**　按原 Compute 单位顺序把操作重新填入当前所有者，重建跨组合节点的数据边并拓扑排序。非 legacy 或 legacy 固定代价非零时，也按新成员的指纹并集重建节点指纹。
- **依据与判据**　`rebuildSources = mode != legacy || fixedCost != 0`。组合内部依赖去掉，来自同一外部组合生产者的多条操作数边各自计入入度，拓扑遍历逐条减去。多个节点就绪时优先最小的原节点编号。
- **条件与合法性检查／约束**　只要求排入全部非空组合节点。可排节点数与存活节点数不符时报组合分图有环，对应 F54 约束六、七。
- **开关与默认**　重排固定运行。默认 `legacy` 且 `fixedCost=0` 时沿用初始节点指纹。
- **例子**　输入 `a,b,c` 位宽一致，初始为 `[v=bitNot(a)] [u=bitAnd(v,b)] [t=bitXor(u,c)]`，输出端口也读取 `v`。P-37 移入 `u` 后，重排得到 `[v] [u,t]`，跨节点值为 `v`；走指纹重建时 `[u,t]` 取来源 `a,b,c` 的指纹并集。
- **代码位置**　`lib/transform/grhsim-stage2/partition.cpp` 的 `partitionGraph`。
- **归属与状态**　分图，已实现。恢复变更后分区的依赖顺序和候选使用的指纹。运算数保持，使用静态来源；节点顺序及指纹取决于当前分区。

### P-100 校验同状态同门的写口共组

- **改什么／动作**　读取分区，发现违规即登记诊断。节点与操作数保持原样。
- **条件与合法性检查／约束**　按状态和规范门建立首个就地写口映射。其余同状态同门且有 Compute owner 的写口必须具有同一 owner。NBA 单列校验。对应 F54 约束一。
- **依据与判据**　比较两个写口的状态身份、门向量和 owner，不读画像。
- **开关与默认**　verify 固定检查。
- **例子**　`N0:[write(f,e0,d0,q,order=0)]`、`N1:[write(f,e1,d1,q,order=1)]`，各写的操作数为 fire、使能、数据，目标 q 和写序为属性。相同 fire 门且 owner 不同产生 clause 1 诊断；两个写口同属 N0 时通过本项。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `checkSameStateGate`。
- **归属与状态**　分图，已实现。验证节点结构，依据分区归属，无复制或形态选择。

### P-101 校验门控节点的成员和出边

- **改什么／动作**　读取节点成员和图使用关系，发现违规即登记诊断。
- **条件与合法性检查／约束**　写节点不得发布值。含写或非恒真事件门的节点中，非写／调用成员须为 `Pure` 或 `ReadState`。每个写口和调用的规范门都须与首个事件操作及节点门相同。无结果调用所在节点不得发布值；有 held 结果的调用不得与写口同处，出边仅可为调用结果。出边包括输出端口、不同 owner、Event／Output 锥成员和延迟显示参数的使用。对应 F54 约束二、三、四。
- **依据与判据**　通过效果分类、门向量和出边谓词逐成员检查，无阈值。
- **开关与默认**　verify 固定检查。
- **例子**　`N:[x=add(a,b),write(f,en,x,q,order=0)]`，若端口 `out=x` 则产生 clause 2 诊断；将 `add(a,b)` 单列为组合节点并供 N 使用后，N 无值出边，满足本项写约束。若另在 N 放入 `result=dpiCall(f2,c,arg)`，则 `f2` 的门不同触发 clause 3，调用结果与写同处触发 clause 4。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `Facts::leaves`、`checkNodeEffects`。
- **归属与状态**　分图，已实现。约束由当前门控和分区结构决定，无复制或性能形态选择。

### P-102 校验同状态的写序与事件门交错

- **改什么／动作**　核对状态写口的阶段与顺序，登记诊断。
- **条件与合法性检查／约束**　按 `writerOrder` 重算规范门序列，若门重复于不相邻段，须有 NBA 项。否则相邻写口若都有 Compute owner，前一口必须在后一口之前。NBA 是否完整另见 P-105。对应 F54 约束五。
- **依据与判据**　先比较各门连续段是否重复，再比较执行序坐标 `(Compute 位置, 成员位置)`。
- **开关与默认**　verify 固定检查。
- **例子**　状态 q 的 `write(fA,e0,d0,q,order=0)`、`write(fB,e1,d1,q,order=1)` 若执行列表为 `[order=1, order=0]`，产生 clause 5 诊断。再加入 `write(fA,e2,d2,q,order=2)` 后，三口都应从 Compute 移入 NBA 行。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `checkWriterOrder`、`Facts::precedes`。
- **归属与状态**　分图，已实现。检查分区和定序的结果，无运算增加或画像输入。

### P-103 校验数据、状态读和效果先后

- **改什么／动作**　从图操作数和效果重建先后要求，与现有顺序对照并登记诊断。
- **条件与合法性检查／约束**　Compute 消费者不得先于 Compute 生产者或读取 Output 锥的定义。延迟显示从下标 2 起的操作数归 Output。Compute 对某状态的读必须在该状态首个就地写之前。同节点内首次写后出现任何状态读也报错。Compute 外部效果遵守 `orderedEffects`。对应 F54 约束六及 §2.5。
- **依据与判据**　按 `(Compute 位置, 成员位置)` 字典序严格递增。
- **开关与默认**　verify 固定检查。
- **例子**　`A:[r=read(q),d=add(r,x)]`、`B:[write(f,en,d,q,order=0)]`。顺序 `[B,A]` 同时违反 B 的数据依赖和 q 的读先于写；`[A,B]` 满足这两项。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `checkDependencies`、`Facts::precedes`，`lib/transform/grhsim-stage2/order.cpp` 的 `orderedEffects`。
- **归属与状态**　分图，已实现。读取结构和顺序检查，不改运算，无画像。

### P-104 校验执行归属、节点类别与事件门

- **改什么／动作**　核对节点及每个操作的出现次数、节点类别和门，登记诊断。
- **条件与合法性检查／约束**　Compute 不得引用越界节点，节点不能为空且在 Compute 顺序中恰好出现一次。每个节点成员都存在于图中。Compute 锥操作在节点或 NBA 合计恰好一次，其他锥为零次。节点只要含写即 Write，否则含调用即 Call，其余为 Combinational；成员须给出唯一且与节点相符的门。对应 F54 约束三、七。
- **依据与判据**　访问次数/归属次数比较 0 或 1，门与图操作的规范门等值比较。
- **开关与默认**　verify 固定检查。
- **例子**　`N0:[d=add(a,b)]`、`N1:[write(f,en,d,q,order=0)]`。Compute 顺序 `[N0,N1,N1]` 或 N1 标成 Combinational 均报 clause 7；顺序 `[N0,N1]` 且 N1 标 Write 并带 fire 的门才满足这两项。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `Facts::Facts`、`checkOwnership`、`checkNodeEffects`。
- **归属与状态**　分图，已实现。归属和节点类型受分区决定，无复制和画像输入。

### P-105 校验 NBA 状态与组合发布

- **改什么／动作**　核对 NBA 列表和操作数生产者，登记诊断。
- **条件与合法性检查／约束**　NBA 非空时必须包含同一状态的全部写口，严格匹配按 `writerOrder` 排序的操作列表。每个 NBA 成员须存在于图，是所列状态的写口，且无 Compute 节点 owner。除时钟写的第 0 槽 fire，各操作数必须有 Compute 组合生产者；锁存器从第 0 槽检查。对应 F54 约束五、七及 §2.6。
- **依据与判据**　逐操作比对写口序列、状态和 owner 类别。
- **开关与默认**　verify 固定检查。
- **例子**　`NBA(q)=[write(f,e,d,q,order=0)]` 中 `f` 由 Event 提供，`d=add(a,b)` 由组合 Compute 提供，`e` 是输入端口。该 NBA 记录报缺组合发布；加入组合节点 `e'=assign(e)` 并重接 `write(f,e',d,q,order=0)` 后满足这项。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `checkNbaAndActivation`。
- **归属与状态**　分图，已实现。校验阶段归属和边界，检查本身没有改图，不依赖画像。

### P-106 校验状态唤醒集合与方向

- **改什么／动作**　按真实节点成员统计读写者，再核对状态调度表，登记诊断。
- **条件与合法性检查／约束**　每个状态声明恰有一行，行目标必须是存在的寄存器或锁存器。记录的读者／写者集合须等于实际集合且无重复；就地状态的读者节点不能晚于首写节点。同节点的成员顺序同时由 P-103 检查。对应 F54 §2.4、约束六、七和性质 P2、P4。
- **依据与判据**　比较去重集合及 `读者 Compute 位置 ≤ 首写 Compute 位置`。
- **开关与默认**　verify 固定检查。
- **例子**　`N0:[r=read(q),t=bitNot(r)]`，`N1:[write(f,en,t,q,order=0)]`，Compute `[N0,N1]`。若 q 的状态行是 `readers={},writers={1}` 则报缺读者，修正为 `readers={0},writers={1}` 后通过本项。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `Facts::Facts`、`checkNbaAndActivation`。
- **归属与状态**　分图，已实现。依赖切分后的状态归属及顺序，无运算增加，无画像。

### P-107 校验各阶段锥和可见值

- **改什么／动作**　核对 Event、Output、Compute 和声明的归属，重算 Event／Output 所需的 Compute 可见值，登记诊断。
- **条件与合法性检查／约束**　Event／Output 成员唯一、存在且为纯计算、状态读，Event 可含边沿检测。每个边沿检测在 Event。事件操作的非恒真 fire 由 Event 锥的操作产生。阶段内生产者须在消费者之前；Event 阶段允许 Compute 外部操作已 held 的结果，Output 允许 Event 或 Compute 值。活动驱动输出时 Output 列表须为空。核对可见集合与 Event／Output 锥读、输出/inout 端口和延迟显示参数所需的 Compute 值精确一致。对应 F54 约束二、四、六、七及 §2.1。
- **依据与判据**　按阶段位置、值定义和集合相等判断，阶段收集去重。
- **开关与默认**　verify 固定检查，读取 cones 的 `-activity-driven-outputs` 结果。单 pass 默认关，F54 驱动默认开。
- **例子**　活动驱动输出的 `N0:[x=bitAnd(a,b)]`、`out=x`。期望 `Output=[]`、`visible={x}`；`visible=[]` 报缺 x，`visible={x,x}` 报重复。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `checkCones`。
- **归属与状态**　分图，已实现。检查阶段及分区归属，既不增加运算也不做画像取舍。

### P-108 校验副本及目标归属

- **改什么／动作**　逐副本核对图操作、效果及目标节点记录，登记诊断。
- **条件与合法性检查／约束**　原件与副本均须在图中，副本须不同于原件且只出现一次于副本表，目标节点存在，副本的实际 owner 须等于目标。原件效果为 `Pure` 或 `ReadState`，副本操作种类、效果须一致。操作数的对应替换由复制动作实施，本检查仅比对上述字段。对应 F54 §5.1 复制条款及约束七。
- **依据与判据**　按操作身份、节点身份、种类和效果枚举值比较。
- **开关与默认**　verify 固定检查，副本表可为空。
- **例子**　`N0:[v=bitAnd(a,b)]`、`N1:[w=bitAnd(a,b),t=bitXor(w,c)]`。副本行 `(bitAnd→v,bitAnd→w,destination=N1)` 通过；把目标列改成 N0 报错。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `checkCopies`。
- **归属与状态**　分图，已实现。核对已有复制关系，不创建副本或读取画像。

### P-109 校验传值边界及唤醒方向

- **改什么／动作**　从图重新推导每值对应的跨节点与阶段使用，与边界表比对并登记诊断。
- **条件与合法性检查／约束**　行的值存在且唯一，并须有跨 Compute 消费者、NBA 使用，或 Compute 生产者加 Event／Output 使用。现有行的生产者、去重消费者、三阶段标志须准确。延迟显示的显示实参计入 Output 标志，即使任务节点属于 Compute，也不计为该实参的 Compute 消费者。生产与消费节点均有 Compute 顺序位置时，生产节点须严格早于消费节点。调度中的漏排节点由归属校验处理。对应 F54 §2.4、约束二、六及性质 P2。
- **依据与判据**　核对 P-41 的边界谓词、集合、布尔标记和 Compute 位置。
- **开关与默认**　verify 固定检查。
- **例子**　`N0:[x=bitAnd(a,b)]`、`N1:[y=bitXor(x,c)]`、`out=x`，顺序 `[N0,N1]`。正确边界 x 的 producer=N0、consumers={N1}、output=true、event=false、nba=false。漏记 N1 或填入 N1 两次均报错。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `checkBoundaries`。
- **归属与状态**　分图，已实现。边界从既有分区产生，本检查无复制或画像输入。

### P-110 校验解码族及对应节点

- **改什么／动作**　核对解码族调度与阶段一标注，登记诊断。
- **条件与合法性检查／约束**　每个调度中的解码族索引恰有一个无门组合节点。按首比较运算找到阶段一原族，核对同一输入和比较常量、操作、结果表，节点成员数与行数相同，每条比较归于正确节点且出现一次。上游注解读取要求每族至少 8 行。只有已选入调度的族必须有节点，阶段一标注可因分图合法性检查未进入调度（P-34）。对应 F54 约束三、七。
- **依据与判据**　索引、节点类别、门、族记录和行成员数逐项匹配，使用次数须为 1。
- **开关与默认**　verify 固定检查，调度中的解码族列表可为空。
- **例子**　已标注解码族以无符号 8 位 `x` 为输入，行 `z_k=eq(x,c_k)` 的第二个操作数 `c_k` 分别为同宽常量 0…7。若该族记录的节点仅含 `z_0…z_6`，报丢失族成员。节点含全部八个比较且无门时通过本项。
- **代码位置**　`lib/transform/grhsim-stage2/verify.cpp` 的 `verifySchedule`，`lib/transform/grhsim-stage1/eliminate.cpp` 的 `readDecodeFamilies`，`include/transform/grhsim-stage1/stage1.hpp` 的 `DecodeRow`、`DecodeFamily`、`minDecodeRows`。
- **归属与状态**　分图，已实现。校验族成员在分区中的既定捆绑，无运算增加或画像输入。

## 旧模型统计

`grhsim-stage2-model` 当前读取定序后的调度。它不写图、不改分区，也不向分图区传参。对每个有超节点生产者的边界值 `v`，令 `C(v)` 为不同 Compute 消费节点数，计算 `E=ΣC(v)` 和 `E_w=Σactivity(v)·C(v)`。输入等无超节点生产者的边界，以及只外送给 Event／Output／NBA 的阶段标志，均不计入该边数。活动率先取按值显示名存储的覆写，再取图的活动率，缺省为 `1.0`。例如组合节点 A 做 `v=bitXor(a,b)`，节点 B 做 `y=bitAnd(v,c)`，节点 C 做 `z=bitOr(v,d)`，另一直连输出读取 `v`，令 `activity(v)=0.25`。则 `v` 对 `E` 贡献 2，对 `E_w` 贡献 0.5。

`writeModel` 输出版本 `f54-m2-r02-v1`，统计节点类别、大小直方图、NBA 状态、已发布值、解码族与比较数。写组统计区分同一标记覆盖全部写口的多写节点、只含一个写口的同组节点、标记混杂或部分有标记的节点，以及有标记的 NBA 写口。若有复制统计，另写前后计数、`C_op` 差额、`epsilon·C_op(before)` 预算、预算使用比例（预算为零时记 0）和复制暂存字节。此 pass 按 F55 §9.2 预定撤下，现行统计也与 F55 的 `chg/need/tru/size` 分图指导模型接口各自独立。位置在 `lib/transform/grhsim-stage2/partition.cpp` 的 `evaluateModel`、`lib/transform/grhsim-stage2/passes.cpp` 的 `StagePass::run`、`writeModel` 和 `lib/transform/grhsim-stage1/activity-model.cpp` 的 `activity`。

## 调度在 pass 之间的保存

- `StagePass::run` 只接受已有阶段一导入标记且 `grhsim.model=event-staged` 的图。显式 `-top` 优先，其次用单图图核、唯一顶层图、唯一图。找不到顶层或有歧义时报错。内存模式下，`cones` 清理旧元数据和会话条目，建立 `SessionSchedule`。后续 pass 按会话键找到同设计实例、同图 ID、同设计修订的调度。模型读取不撤销验证标记，其余 pass 在开始时清除标记，`verify` 成功后重新设置。文件／元数据模式直接读图上此前发布的调度。
- `publishSchedule` 把锥归属、单运算单位、节点成员和门、Compute 顺序、状态读写及 NBA、边界、副本编码为版本 1 的 `f54.stage2.schedule`。操作／值使用从 1 开始的图内序列化编号，超节点编号从 0 开始，`-1` 表示无节点。附加元数据存容量以外的少数选项及统计，包括活动驱动输出、无上限写、复制预算／统计和解码族。未序列化分图模式、同源无上限和三项代价。这些分区参数在 `partition` 入口设置，后续 pass 使用它们自己所需的调度结果和参数。
- `readSchedule` 读回已定结构，检查版本、列表长度、引用、枚举取值、边界阶段位（Event 1、Output 2、NBA 4）及尾部数据。解码族还校验 owner、组合节点无事件门、成员数与行数一致、至少 8 行且常量严格递增。只有通过 `verify` 且提供 `-checkpoint` 才保存阶段边界 JSON。内存路径只在该处发布图元数据，再调用阶段一的保存函数。
- 代码位置在 `lib/transform/grhsim-stage2/checkpoint.cpp` 的 `publishSchedule`、`readSchedule`、`Reader`、`LocalIds`，`lib/transform/grhsim-stage2/passes.cpp` 的 `StagePass::run`、`StagePass::selectGraph`，以及 `include/transform/grhsim-stage2/stage2.hpp` 的 `Schedule`、`SessionSchedule::matches`、`scheduleSessionKey`。

## Pass 清单

| Pass | 实现文件（相对 `wolvrix/`） | 当前职责 | 规则 | F55 §9.2 去向 |
| --- | --- | --- | --- | --- |
| `grhsim-stage2-cones` | `lib/transform/grhsim-stage2/cones.cpp` | 选择 Event、Output、Compute 执行域，保留跨相位可见性 | P-01～P-04 | 分图 |
| `grhsim-stage2-coarsen` | `lib/transform/grhsim-stage2/partition.cpp`、`order.cpp`（同目录） | 为每个 Compute 操作建立单运算单位，继承带效果依赖的顺序 | P-05 | 分图 |
| `grhsim-stage2-partition` | `lib/transform/grhsim-stage2/partition.cpp`、`cones.cpp`（同目录） | 选择组合超节点并为写口和调用建节点 | P-01、P-30～P-40、P-42～P-44、P-97 | 分图 |
| `grhsim-stage2-duplicate` | `lib/transform/grhsim-stage2/duplicate.cpp`、`partition.cpp`（同目录） | 有预算时复制或吸收小的组合节点，复用边界构造做统计 | P-41、P-70～P-71 | 分图 |
| `grhsim-stage2-order` | `lib/transform/grhsim-stage2/order.cpp`、`partition.cpp`（同目录） | 处理 NBA、确定顺序、整理写组和私有计算、构造边界 | P-41、P-72～P-80、P-94～P-96 | 分图 |
| `grhsim-stage2-verify` | `lib/transform/grhsim-stage2/verify.cpp`、`checkpoint.cpp`（同目录） | 独立核对调度并可写 GRH 检查点 | P-100～P-110 | 分图 |
| `grhsim-stage2-model` | `lib/transform/grhsim-stage2/partition.cpp`、`passes.cpp`（同目录） | 输出旧版边与超节点统计 | 见「旧模型统计」 | 预定撤下，职责由分图指导模型取代 |

七个阶段二 pass 见 `lib/transform/pass_factory.cpp` 的 `availableTransformPasses`。它们经同文件的 `makePass` 和 `lib/transform/grhsim-stage2/passes.cpp` 的 `makeStage2Pass`、`StagePass::run` 分派。上表与 F55 §9.2 一致。P-92 由 `grhsim-stage3-shape` 选择段界，由 `grhsim-stage3-skeleton` 消费段界。按 §4.2 的结构决定条款，分段规划归分图。按既定段界发射 C++ 对应 E-13。

## 开关清单

每行登记一个控制项。同一控制项的 pass、脚本和 Make 入口写在同行。阶段二 pass 本身从参数读开关，表中 Make 变量或环境变量通过外围入口生效。命令行名采用 `脚本/入口` 下定义的长选项。

| Pass／参数 | 命令行与 Make／环境入口 | 默认、作用与规则 |
| --- | --- | --- |
| 通用 `-top=NAME` | `stage2.py`、`stage3.py run --top`，整机脚本的 `top` 位置参数，`F54_TOP` | pass／脚本省略时推导唯一顶层；整机入口显式传顶层。决定所有规则的目标图。 |
| 通用 `-threads=N` | `stage2.py`、`stage3.py`、`reference.py --threads`，整机 `--flatten-threads`，`F54_THREADS`、`XS_FIRRTL_FLATTEN_THREADS` | pass 默认 1，F54 脚本及 `F54_THREADS` 默认 4，整机参数缺省或取 0 时此流程用 4。只控制并行准备及检查，`parallelFor` 限为 `min(N, 任务数)`。覆盖全流程，`coarsenGraph` 忽略此参数。 |
| 通用 `-in-memory` | `run_stage2(in_memory=…)` | pass 默认关，脚本默认开，`scripts/f54/medium.py` 中阶段二单独重放调用明确传假。作用于所有阶段二规则的调度存取。 |
| cones `-activity-driven-outputs=0/1` | `stage2.py run`、`stage3.py --activity-driven-outputs`，整机 `--event-staged-activity-driven-outputs`，`F54_ACTIVITY_DRIVEN_OUTPUTS` | pass 默认 0，F54 脚本缺省折为 1，Make 变量默认空。切换输出和延迟任务显示实参的根，见 P-02～P-04、P-41 及 P-107。 |
| partition `-capacity=N` | `stage2.py`、`stage3.py`、`reference.py --capacity`，整机 `--max-supernode-nodes`，`F54_CAPACITY` | 正整数，pass／F54 脚本／F54 Make 默认 64。整机脚本参数缺省或为 0 则取 64，`xs_firrtl_grhsim` 在 event-staged 路径通常传入 `F54_CAPACITY`，为空时借用 `XS_GRHSIM_MAX_SUPERNODE_NODES`（默认 35）。限制组合合并、复制与后续写组合并，见 P-31～P-33、P-37～P-44、P-70～P-71、P-77、P-79～P-80、P-94～P-95。 |
| partition `-partition-mode=MODE` | `stage2.py`、`stage3.py`、`reference.py --partition-mode`，整机 `--event-staged-partition-mode`，`F54_PARTITION_MODE` | pass 默认 `legacy`，外围缺省均不传。其余为 `equal/adjacent/graph`。选后半段合并路线并确定缺省代价，见 P-38～P-40、P-42～P-44、P-97。 |
| partition `-partition-profile=PATH` | `stage2.py`、`stage3.py`、`reference.py --partition-profile`，整机 `--event-staged-partition-profile`，`F54_PARTITION_PROFILE` | 默认空；只接受 adjacent／graph。提供节点执行频率画像，见 P-39、P-40、P-42。 |
| partition `-unbounded-same-source` | `stage2.py`、`stage3.py`、`reference.py --unbounded-same-source`，整机 `--event-staged-unbounded-same-source`，`F54_UNBOUNDED_SAME_SOURCE` | 默认关，Make 仅值 1 时传出。放宽初始同源合并的容量，见 P-31、P-32。 |
| partition `-unbounded-writes` | `stage2.py`、`stage3.py`、`reference.py --unbounded-writes`，整机 `--event-staged-unbounded-writes`，`F54_UNBOUNDED_WRITES` | 默认关，Make 仅值 1 时传出。以分图调度标志传至定序，放宽写组和写节点容量，包括私有计算下沉的容量判据，见 P-77、P-79～P-80、P-94～P-95。 |
| partition、duplicate 各自 `-boundary-cost=N` | 分图侧 `stage2.py`、`stage3.py`、`reference.py --boundary-cost`，整机 `--event-staged-boundary-cost`，`F54_BOUNDARY_COST` | 正整数。partition 在 legacy 为 4，其余模式为 8，外围省略时由 pass 决定；duplicate 始终单独默认 4。用于 P-38～P-40、P-42、P-70～P-71。 |
| partition、duplicate 各自 `-fixed-cost=N` | 分图侧 `stage2.py`、`stage3.py`、`reference.py --fixed-cost`，整机 `--event-staged-fixed-cost`，`F54_FIXED_COST`（整机／ROB） | 非负整数。partition 在 legacy 为 0，其余模式为 40，duplicate 单独默认 4。直接 pass 可显式传 0。F54 Make 变量默认 0，Python 的 `partition_arguments` 仅转发非零值，非 legacy 模式因此保留 pass 默认 40。用于 P-38～P-40、P-42、P-44、P-70～P-71。 |
| partition、duplicate 各自 `-wake-cost=N` | 直接 pass 参数 | 两者默认 1；partition 要求正数，duplicate 可取 0。量化陪跑或新唤醒，见 P-38～P-40、P-42、P-70～P-71。 |
| duplicate `-epsilon=X` | `stage2.py run`、`stage3.py`、`reference.py --duplicate-epsilon`，整机 `--event-staged-duplicate-epsilon`，`F54_DUPLICATE_EPSILON`（整机／ROB） | 有限数 `[0,1]`，pass 默认 0，Make 变量缺省未赋值，外围缺省不传。LogPerfEndpoint 入口显式传 0。给出复制预算占旧 `C_op` 的比例，见 P-70、P-71。 |
| duplicate `-max-members=N` | 直接 pass 参数 | 正整数，默认 4，限制候选生产者操作数目，见 P-70、P-71。 |
| duplicate `-decisions-output=PATH` | `stage2.py run --duplicate-decisions` | 默认空。脚本开关默认关，开启写 `duplicate-decisions.csv`；复制关闭时仍可取相同前后统计，见 P-70、P-71。 |
| verify `-checkpoint=PATH` | `run_stage2(checkpoint=…)`、`stage3.py run --no-checkpoints`、`F54_STAGE3_CHECKPOINTS`、整机 `--[no-]store-grh-checkpoints` | pass 默认空。F54 脚本默认写 `stage2.json`，Make 缺省 1，整机缺省写。仅全部检查通过才保存，见「调度在 pass 之间的保存」。 |
| model `-model-output=PATH` | `run_stage2` 传入临时工作目录下的 `model.json` 路径，结束后移入输出目录 | pass 默认空，仅诊断输出。指定后写旧模型统计 JSON。 |
| model `-cross-node-values` | `run_stage2(cross_node_values=…)`，`WOLVRIX_F54_CROSS_NODE_VALUES` | 默认关，完整 F54 流程在环境值恰为 `1` 时开启。模型 JSON 另写至少有一个跨节点读者的已发布值数。 |
| 入口 `event-staged` | 整机 `--simulation-model=event-staged`，`XS_FIRRTL_SIMULATION_MODEL` | 整机脚本按显式配置选路，`xs_firrtl_grhsim` 的 Make 默认 `event`。阶段二要求图上已有 `event-staged` 及阶段一导入标记。决定是否执行整张表的阶段二规则。 |
| 入口 `from-stage2` | `stage3.py run --from-stage2`，`F54_STAGE3_FROM_STAGE2` | 默认关。开启后从已有阶段二检查点开始阶段三，跳过本表阶段二 pass。 |
| 入口来源 | `stage2.py run --input`、`stage3.py run --input`，`F54_INPUT`，整机 `--resume-from-flat-grh` | 两个脚本的 `run` 都要求输入。阶段二单独执行时读阶段一检查点。整机默认从前端导入，打开恢复选项时从已有扁平 GRH 进入阶段一；随后都执行阶段二全流程。 |
| 入口输出目录 | `stage2.py run --output`、`stage3.py run --output`，`F54_STAGE2_OUTPUT`、`F54_STAGE3_OUTPUT` | 两个脚本的 `run` 都要求目录，阶段二写 `timing.json`、`model.json` 和启用的检查点及复制统计。独立 Make 目标用 `$(F54_R02_WORK)/stage2`，完整流程在外层输出目录下用 `stage2/`。 |
| 阶段二 Make 工作目录 | `F54_R02_WORK` | 默认 `$(REPO_ROOT)/ptmp/firrtl-ingest/F54/rounds/R02`，定义独立阶段二生成输出根及临时文件路径。 |
| 入口 `checkpoint-dir` | 整机 `--checkpoint-dir` | 缺省为 final GRH 的父目录下 `event-staged/`，控制阶段二检查点、模型和计时的上级目录。 |
| 入口 `F54_PROVENANCE` | 环境变量 `F54_PROVENANCE`，LogPerf 包装的 `LOGPERF_PROVENANCE` | 进程未设时为关，LogPerf 包装默认传 `1`。值 `1` 启用 FIRRTL 来源，并让完整流程收集各阶段二 pass 的来源覆盖。P-70／P-71 克隆保留来源信息，来源统计也覆盖其他规则。 |
| shape `-segment-large-supernodes=0/1` | `stage3.py --segment-large-supernodes`，整机 `--event-staged-segment-large-supernodes`，`F54_SEGMENT_LARGE_SUPERNODES` | 两个入口缺省均省略，Make 默认空，pass 生效默认 0。skeleton 读取既定段界。见 P-92。 |
| shape、skeleton `-max-function-ops=N` | `stage3.py --max-function-ops`，整机 `--event-staged-max-function-ops`，`F54_MAX_FUNCTION_OPS` | 默认 64，正整数，整机入口上限 `2147483647`。P-92 用它判定超节点是否切段以及段界。 |

入口出处为 `scripts/f54/stage2.py` 的 `main`、`partition_arguments`、`run_stage2`，`scripts/f54/stage3.py` 的 `main`、`add_partition_options`、`generate_staged`，`scripts/f54/reference.py` 的 `main`，`scripts/wolvrix_xs_grhsim.py` 的 `parse_args`、`run_event_staged`，以及 `scripts/f54/{stage1,stage2,stage3,xiangshan,rob-models,logperf}.mk` 和根 `Makefile`。`F54_PROVENANCE` 的开关读取见 `lib/core/wolvrix.cpp` 的 `detail::firrtlProvenanceEnabled`。分图读取画像的入口为 `-partition-profile`。运行时采集画像的参数属于采样流程。

## 现有的日程

| 步 | 启用规则 | 挑选方式 | 停止条件 |
| --- | --- | --- | --- |
| 1. cones | P-01～P-04 | 枚举事件根、效果根、端口和延迟实参；各相位逆数据流遍历，随后按反向拓扑补 Compute，再按前向拓扑记归属和可见值 | 根和待访问项耗尽，补扫一次结束；外层图成环时报错 |
| 2. coarsen | P-05 | 先按稳定的效果及数据依赖排序，再取 Compute 单运算单位 | 遍历完外层操作 |
| 3. partition 建初始节点 | P-30～P-36 | 按效果区间、指纹、单位顺序扫描组合节点；解码族占专用节点；写口和调用按原单位顺序处理 | 扫完初始单位；空单位表直接返回 |
| 4. partition 私有并入 | P-37、P-97 | 逆组合单位顺序处理唯一目的节点的候选，再重建成员 | 逆序扫描一遍，拓扑队列耗尽，未排完存活节点则报错 |
| 5. partition 代价合并 | P-38～P-40、P-42～P-44 | equal 跳过本步；legacy、adjacent、graph 先依拓扑顺序扫描相邻项；graph 再枚举数据邻居和共享值的连续读者、按节点对编号排序去重，按当前 owner 和拓扑 rank 逐个尝试收缩；可用画像替换 adjacent／graph 的静态频次 | 相邻扫描或候选列表耗尽。graph 单对搜索边预算 256；单对因预算耗尽拒绝后仍可处理后续对 |
| 6. duplicate | P-41、P-70、P-71 | 默认关闭；启用后独立评分，按收益/代价降序及生产者编号升序扫描，重新计算冲突过滤后的收益、代价及预算 | 一次候选扫描结束。每个节点最多参与一次接受的变更 |
| 7. order 合法化 | P-72～P-78、P-41、P-94、P-96 | 先剥离事件门交错的状态；每次在依赖环中按代码优先级选一个状态剥离并增量更新依赖。拓扑出队后合并受标注写组、整理成员并生成边界 | 剥离循环在无须再剥离的状态时结束，不能完成全体定序则报错；写组一次扫描 |
| 8. order 整理分区 | P-79～P-80、P-94～P-96、P-41 | 逆序下沉私有计算，在小窗口内推迟兼容写，再合并连续写节点，按最终顺序更新所有权、激活和边界 | 每趟扫描耗尽后推进；跨组合窗口上限 8 |
| 9. verify | P-100～P-110 | 从图和调度重新核对归属、门、依赖、写序、NBA、激活、锥、副本、边界和解码族；成功时可保存检查点 | 全部检查完成，任一错误使 pass 失败，脚本在失败处停 |
| 10. model | 见「旧模型统计」 | 遍历边界、超节点和状态，汇总结果 | 一趟汇总完成 |
| 11. 阶段三分段 | P-92 | stage3 local 之后，shape 对达阈值且允许切段的节点择段界，skeleton 按定界发射 | 已处理全部成员及守卫生产者。该实验默认关闭 |

调用次序见 `scripts/f54/stage2.py` 的 `STEPS`、`run_stage2` 和 `scripts/f54/stage3.py` 的 `STEPS`、`run_stage3`。代价合并可使用静态唤醒代理量或旧节点边际执行频率，F55 §8.4 的全局日程属于后续计划。

## 未归类与待确认

阶段二的结构动作、其输入判据及调度校验均已归类。旧 `model` 是 F55 §9.2 预定撤下的统计 pass，见「旧模型统计」。调度存取和诊断附在相应职责下。

`lib/transform/grhsim-stage2/order.cpp` 的 `optimizeOrderedGraph` 会统计受读先于写约束的写节点与状态唤醒边。`lib/transform/grhsim-stage2/passes.cpp` 的 `StagePass::run` 固定打印 `moved_write_nodes=0`，`PartitionImprovement::mergedCombinational` 也未在该函数内递增。这两个输出字段当前没有对应的变换动作。

`lib/transform/grhsim-stage2/partition.cpp` 的 `PartitionProfile::frequency` 使用边际执行率，并把不同旧节点的事件按独立处理。计数输入无法验证实际共现，公式及输入缺失时的回退见 P-40。
