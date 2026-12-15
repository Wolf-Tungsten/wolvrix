# split-static-array

F29 已接入 F28 的单一叶 Node。正常 pass 同步修改实际 op、anchor 和叶 Node，
无需导出后重建 SemanticTree。静态数组对象被拆分时，父 Node 被删除，所有
标量成员成为同一父路径下的新具名叶 Node；只改内部实现的 consumer 保持 Node ID。
无新树图的既有数组优化继续适用。旧 `semanticBindings` 和物理 op/value trace
是兼容设施，不参与新版 Node 的生成或对应判定。

## F29 Node 演化

数组 Node `a` 的 shape 来自实际 anchor／状态声明，不存储另一份来源投影。
以 `a: UInt<8>[2]` 为例，只有 `a[0]` 被使用也会建立 `a_0`、`a_1` 两个
同层叶 Node，分配新 ID，并移除 `a`。成员 anchor 指向真实 scalar value；
current／next 分别建立 `r_0/r_1`、`r$NEXT_0/r$NEXT_1`，成员 state port 只属于
相应坐标。大小为 1 的维度不进入名字，例如 shape `[1,2]` 使用 `_0/_1`。

原位静态读改写保留结果 value 与 consumer Node ID，仅更新其实际实现。
如果目标数组 Node 因动态索引等原因保留，静态 consumer 也保留对该 Node 的
真实读边界，不穿透具名 alias 直接引用其上游成员。
新建选择运算按所服务的成员登记；选中的已有具名输入仍是边界，不吞并输入
Node 的实现。旧 packed／重组 helper 只按真实依赖归属：在成员实际实现锥中
才登记到该成员；仍供未拆 consumer 使用时转移给该 consumer；本次替换产生的
无用纯 scaffold 在 pass 内局部回收。不会将未被选择的旧实现分配给全部成员。
共享关系、成员子图和物理 op 数分别统计。

动态或无效数组读、输入／输出端口数组、memory 及不支持的数组 producer
保留原 Node；组合数组静态成员化所需的上游 whole-array 边界尚未拆分时也保留。
普通状态数组的动态索引、复杂初始化和声明保留策略仍按下述完整 family 门槛
执行。单元素数组不建立新的成员 Node。公开 SemanticNode 的名称分配不改名
任何既有 Node，包括较早拆分创建的成员和端口 Node；碰撞处理保持它们的
ID、name 和 op 归属。只有新成员避让：从上述索引名开始，反复追加 `_0`，直到同一
父路径下没有活跃 Node、本批待生成成员或本 pass 已退休父 Node 占用该名字。
例如原有 `r_3`、`r_3_0` 时，新的 `r[3]` 使用 `r_3_0_0`，原两者保持不变。
父 Node 正常退休后，其名字仍保留到本 pass 结束，不能被后拆的无关成员重用。
退休集合只记录实际退休的名字，不复制整棵树；名字查询使用索引，避免每个
成员扫描整个树。

整个状态 family 的 current／next／别名 owner 一次预演并立即预留全部新名字
后发布，不能第一个 owner 拆到一半才发现第二个 owner 的新名字冲突。
成员分配意外异常时，局部 journal 撤销已发布的空成员，无需恢复既有 Node
的名字。若仍有无法归属的存活实现（包括作为输出存活、又没有独立 consumer
Node 的聚合重组视图），则保留明确的原 Node residual 并单列计数，不把它
算作已完整消除的父对象。
已知不支持条件及内部状态符号无法安全改名的冲突在变更前跳过；递归 selection
失败撤销本次临时视图。内部 op／value 的符号处理独立于公开 Node 名称，见下述
状态数组规则，不能反向改名公开 SemanticNode。
任意异常发生时不承诺整张 IR 回滚；失败 pass 的 trace 不会写完整成功 footer。

开启 `trace_semantic_nodes="ptmp/.../nodes.jsonl"` 可记录正常变换的可选证据。
统一事件只有 `add`、`delete`、`replace`；数组替换采用一个或多个旧 Node 到
所有新成员的 `replace`，原位 consumer 改写采用保留 ID 的 `replace`。
`reason` 解释 `array_split`、`state_array_split` 或静态读改写等实际原因；
before／after payload 保存完整 ID、parent、name、实际 op 和 anchor 引用。
依次对 before 库存执行事件即可重建 after Node 库存，after 库存只用于核对。
关闭 trace 时照常维护树。多图 trace 路径须含 `{graph}`。

公共 `SemanticNodeExchange` 的 TSV 事务覆盖完整 pass，reason 为
`complete-pass:split-static-array`。每次原生修改仍现场通知 touch、added 和
parent→member 坐标 lineage；state、静态读取及旧 packed-view 清理全部完成后，
在 pass 返回前一次提交公开 Node 和连接差量。避免在物理 slice 仍指向整条数组的
中间态导出跨所有成员的临时依赖。上述 JSONL 的各阶段 reason 和提交保持不变。
公共 lineage 的旧端点必须存在于 pass 前，新端点必须存在于 pass 后；
不满足时失败，不按最终名称推断或丢弃关系。TSV 格式和全图测量见 F29 文档。
公共 pass 的最后提交使用 `commitFinal()`：公开 Node/连接、ID 和 journal
仍当场固定，供下一事务查询的 incoming/consumer 派生索引停止维护。
结束校验和导出不需要这些索引；若同一 session 后续又开始事务，则先从
已提交公开连接补建索引，不改连接 ID，也不重新推断历史记录。

连接遍历还记录实际 fallback 读取的 value→target，包括当时没有 owner 的
value。owner 或物理实现变化时，Graph 通知这些读者；不能仅按直接用户的
op owner 推断，否则会漏掉穿过无 owner 中间 op 的目标。普通提交会替换
所有受影响 target 的读集合，即使公开连接没有变化。最终提交保留本次捕获的
读集合，在下一事务开始前应用到反向索引；结束核验仍独立遍历实际 IR。

```python
session.run_pass("split-static-array", design="design.main",
                 trace_semantic_nodes="ptmp/split-nodes.jsonl")
```

静态索引解析与 `dead-code-elim` 共用私有 `constant_index.hpp`：字面量先使用
`slang::SVInt` 读取，再按常量 producer 的 width/signedness 投影；等宽 assign
仅改变最后索引的 signedness 解释。下划线、字面量宽度和 GRH value 宽度都参与实际
数值，未知位或负数保守保留动态路径。回归同时覆盖 `4'b1_0`、`8'h12` 投影为 2 bits，
以及 signed/unsigned assign 前后的零扩展、符号扩展和越界索引。

`split-static-array` 把可静态定位的组合数组和状态数组按成员拆开，避免 op 级 DCE 因一个静态读而保活整个聚合 value 或完整 `regSymbol` 状态族。它对应 GSIM `splitOptionalArray` 的全局静态成员化目标，但保持 GRH 的 op/value 表示，不复制 GSIM 的 Node/ENode 分析。

pass 名称为 `split-static-array`，实现位于 `lib/transform/split_static_array.cpp`。
既有 FIRRTL/mixed 流程顺序为 `comb-loop-elim → split-static-array → dead-code-elim`；
F29 新树支持范围先截止 split，后续 DCE 另行迁移。本 pass 不运行全图 DCE，
只回收本次具名替换后失去实际 users／anchors 的旧纯 scaffold，也不进入 simplify 迭代。

## 组合数组重写

- 穿过等宽 `grh.assign`、常量前缀索引的 `grh.sliceArray` 和合法区间的 `grh.sliceStatic`；
- 从 `grh.arrayCreate` 选择单个或连续多个元素，支持多维行主序索引；连续成员组重新生成 `grh.arrayCreate`，与原切片结果类型不同则增加显式 `grh.assign` 视图；
- 从 `grh.concat` 选择单个操作数或跨多个操作数的连续位段，并按原高低位顺序重建 `grh.concat`；跨段选择目前要求扁平结果类型；
- 将 shaped `grh.mux` 的静态选择分配到两个分支，并复用相同选择结果。

原静态读的结果 value 保持不变，读取 op 改为 `grh.assign`。选择所需的视图使用
`grh.assign`、`grh.arrayCreate`、`grh.concat`、`grh.sliceStatic` 或 `grh.mux`。
无新树的既有路径按需处理静态读，未读取元素不会预先物化，原聚合驱动交后续
独立 DCE；有新树的路径还会物化具名数组的全部 scalar 成员和实际 anchor，
并局部回收本次替换留下的无用纯 scaffold。两者使用相同的真实数组选择逻辑，
只有一种 Node 结构。

动态或越界索引、端口数组、非扁平结果类型的跨 concat 操作数选择以及不满足 node 共享约束的情况保持原样。MUX 分支选择失败会回滚该次新建成员，不留下临时节点。

具名静态数组视图也可成为完整拆分的对象。资格检查、上游输入检查、成员
selection 和来源绑定共用静态切片几何：`grh.sliceArray` 的常量前缀选择保留
剩余数组轴，`grh.sliceStatic` 使用实际起始位和宽度，嵌套选择累加位偏移。
例如 shape `[2,1,3]` 的 `a[1][0]` 产生 shape `[3]` 的视图，随后选择
其中 `[1]` 对应原数组 `[1,0,1]`；大小为 1 的轴保留在几何中，仅从生成名
中省略。静态位切片可以跨原成员边界，selection 按实际位序重组。

具名上游数组仍须先满足拆分条件；本次支持静态视图不等于绕过保留的
whole-array 边界。沿无独立具名边界的静态视图继续检查 consumer，真实
动态 `grh.sliceArray` 仍阻止源 Node 的 optional split。

当静态连接只读取具名上游成员的低位时，拆分保留该成员上的 `grh.sliceStatic`。
例如把 8 位的 `source[i]` 接到 7 位的 `target[i]`，拆分后的 `target_i`
对 `source_i` 取低 7 位。具名标量 Mux 的低位消费者同样保留原切片边界。
`used-bits` 可以在高位无人读取时缩窄上游并把切片改为直连。

## 状态数组重写

### F30 有序数组更新

`grh.combArrayUpdate(base, enable0, indices0..., data0, ...) {indexCounts=[...]}`
的每组 operand 和四态语义见 `docs/grh/grh-ir.md`。pass 保留其索引结构，
不把更新降为整数组 shift/mask。全部有效目标索引为静态时，将所选位区间按
更新边界分段，再按原组顺序投影 data 和 enable，生成局部 `grh.mux`；确定
覆盖的后写会切断对原 base 和被覆盖旧 data 的依赖。恒假或确定越界组跳过，
包含大于 64 位且确定越界的索引。确定的整数组覆盖还会消除前面的动态写。

例如 shape `[2,3]`、8 位叶数组，先写 `a[0]=row`、再写 `a[0][1]=byte`：
成员 `[0,1]` 先读取 row 的第 1 个 8 位元素，再由后一组 enable 选择 byte；
成员 `[1,2]` 保持 base 的原值。部分子数组选择跨越更新边界时按原位序拼接，
不会广播 scalar data。未知 enable 按四态 Mux 合并，确定写入保留 data 的 Z。

仍存活的动态目标索引使目标数组保持聚合，作为 optional split 的边界。
data 是输入快照，其来源 Node 不因目标索引动态而自动保留。base 作为另一
具名目标 Node 的整个旧值输入时也属于快照：`target = CombArrayUpdate(source,
enable, dynamicIndex, data)` 可保留 target，同时拆分静态 source。动态写的
目标坐标不等于对 source 的动态索引读取。若更新仍属于 source 自身的
实现，或 source 还有真正的动态数组读，仍保持原动态边界。
组合数组的具名上游尚未拆分时，仍保留该边界，不能越过它偷换投影。
状态 whole-write 的 data 和 shaped mask 则是写入快照：目标状态族满足
静态端口几何时，不要求这些快照的来源 Node 先拆分。不能递归展开的来源
保留聚合值，由目标成员的 `grh.sliceStatic` 静态选择对应区间；动态
`grh.combArrayUpdate` 及其具名 Node 保留，不能复制其更新或把动态索引改成
shift/mask。快照来源仍通过实际 value 和连接指向原边界，目标状态的动态
读写、复杂初始化及声明保护检查继续执行。分类结果在 pass 内缓存，避免
逐成员重复读取属性和解析索引字面量。

公开五文件 trace 增加可选 `decision` 行，`seq=0`，位于 mutation events
之前；`subject=node, side=before, object_id=<原 Node ID>`。reason 描述
`static_array_split`、`dynamic_update_index`、`unsplit_upstream_array`、
`unsupported_state_family` 等实际决定，detail 记录 pass、retain/replace outcome、
`blocker_node_ids`，动态写必要时附 `update_ordinal/axis`。decision 是 pass
运行时记录的解释，库存变化仍由 add/delete/replace events 和 lineage 表达。
回滚的事务不发布 decision，footer 的 `decisionCount` 只计已提交记录。
未开启 trace 时不构建这些解释记录。状态族在资格判断前收集 current
owners 及全部 writer 的 next owners；失败时对两侧都记录 retain 理由，
包括导致失败的动态 indexed writer。不得把某个写口的 data 当作完整
next-state anchor 来补齐该解释。decision 反映实际各次尝试，不保证同一父
在整个 pass 中只出现一次。

pass 先按 `regSymbol` 收集完整状态族，只有整族满足条件才改写：

- 至少存在一个读口；数组读写支持在界内的完整常量索引和常量前缀索引。后者选择剩余轴构成的连续子数组，读结果及写入 data/mask 必须符合该范围的几何。真正动态、越界或不支持的几何会使整个状态族保持原样。`arrayEntryNum<=1` 的状态族不拆，带 `firrtl.memory` 属性的存储也不进入普通状态数组拆分。
- 完整静态索引的 `grh.registerReadArrayPort` 和数组写口直接改接对应标量成员的 `grh.registerReadPort`、`grh.registerWritePort` 或 `grh.registerWriteMaskPort`。静态前缀读由范围内成员读重建原剩余 shape；静态前缀写为范围内每个成员生成标量写口，从局部 data/mask 选择对应叶元素。
- whole read 用成员读逐层重建 `grh.arrayCreate`，保持原多维形状；原结果是扁平或其他 tiling view 时，通过 `grh.assign` 保留原 result value。沿等宽 `grh.assign`、`grh.concat`、`grh.arrayCreate`、数据分支等宽的 `grh.mux`、`grh.sliceArray` 和嵌套 `grh.sliceStatic` 找到的静态位切片也会继续按成员重写。
- whole write 按成员选择 next-value 和 mask。选择可穿过 `grh.assign`、`grh.arrayCreate`、`grh.concat`、静态 `grh.sliceArray`、`grh.sliceStatic` 和 `grh.mux`，递归上限为 256；不能展开时保留普通 `grh.sliceStatic` 视图，并登记到本次 pass 末尾统一重写，使后拆分的来源状态族也能继续成员化。data/mask 来自输入端口、动态组合更新或保留的另一状态族，不单独阻止目标状态拆分；fallback 只读取原快照，不内联其具名实现。切片遍历使用增量工作队列，重写期间新建的 fallback 也会入队；选择失败回滚时取消对应登记。缓存命中当前切片自身 result 时先失效重算，不得形成自赋值。
- `grh.registerFillPort` 复制为各成员的普通写口。enable、事件操作数、`eventEdge` 和原 `writerOrder` 均保留；不同成员状态各自维持原写口优先级。
- 声明的 `Constant` 初始化按行主序切片；覆盖全数组且非随机的 `Fill` 初始化转换为成员 `Constant`。Readmem、随机或复杂多段初始化使整族跳过。
- 内部状态 op／value 的成员 symbol 按行主序索引生成，忽略大小为 1 的维度，例如 `[1,3]` 使用 `_0/_1/_2` 而非 `_0_0/_0_1/_0_2`。这一内部符号分配仍沿用既有 alpha-renaming：与既有实体冲突时，非端口 value 或寄存器声明先加 `_0` 后缀，并同步更新 `regSymbol`、声明标记及受影响状态族的候选成员 symbol。端口、其他 op 类型或后缀仍冲突的对象使当前状态族保守跳过。该处理不改变公开 SemanticNode 的 ID／name；公开成员名按前述只给新 Node 加后缀的规则独立分配。

FIRRTL 两态仿真可以启用 `-split-mixed-state-arrays`。对于使用至多 64 位无符号标量下标的
一维普通 FIRRTL 寄存器数组，静态读直接连接标量成员，所有动态读共享一个
`arrayCreate` 视图，再各自用原下标做 `sliceArray`。例如
`r: UInt<8>[3]` 的 `r[i]` 读取 `sliceArray(arrayCreate(r_0, r_1, r_2), i)`。
原输入的越界读保护和 invalid 值仍作用在这个读结果上。
`registerWriteArrayMaskPort(en, i, data, mask, clk)` 给每个可寻址成员 `j`
生成 `registerWriteMaskPort(en & (i == j), data, mask, clk)`。
若 `i` 只有一位，只有成员 0 和 1 生成这个写口。事件下标随移除的索引操作数
前移，原事件边沿、掩码、写优先级和初值均保留。

该选项要求静态索引读写数之和达到动态索引读写数。一般要求 2–128 个成员和至少一个静态索引读。
若存在静态索引写且所有索引写的目标均已知，以下两类也可拆分。

- 所有索引读均为动态时，最多 8 个成员且总宽度至多 64 位。例如 6 × 7 位的表由 6 个静态写口更新，
  3 个动态读口共用 42 位成员视图。
- 129–256 个成员的表要求至少一个静态索引读，且每个成员平均至少有一次静态索引访问。
  例如 160 × 2 位的表可将 `write(en, table, data, clk)` 投影为 160 个带原优先级的整行写口，
  将 `write(en2, table[159], data2, clk)` 只接到成员 159。

所有混合索引状态族仍限 4096 位、256 个动态读口，动态及整数组写口数乘以成员数最多为 1024。
声明来源或写口元数据须表明这是 FIRRTL 寄存器。
`firrtl.memory`、存储器流水寄存器、不支持的初始化或绑定仍按原规则处理。日志计数
`stateMixedSplit` 给出实际完成此转换的状态族数。

原数组声明在全部读写改接完成后删除。成员声明和写口只在可拆状态族中物化，未读成员及其写口、自保持逻辑和独占输入锥由后续独立 DCE 删除。拆分不能提高删除能力时仍保持等价的状态行为。

以 shape `[2,3]`、8 位叶状态 `r` 为例，`r[1]` 是三个叶元素组成的
子数组，覆盖全局线性成员 **3、4、5**，对应 `r_1_0/r_1_1/r_1_2`。
若原写口为 `grh.registerWriteArrayPort(enable, 1, rowData, clock)`，
`rowData` 的 shape 为 `[3]`、宽度为 24，则三个标量写口分别选择
`rowData` 的局部成员 **0、1、2**，位偏移为 **0、8、16**。掩码口同样从
局部 mask 选择对应区间，不能使用全局成员 3、4、5 作为 payload 偏移。
全局坐标用于状态目标、current/next 成员和 lineage；前缀读表达式自身的
owner 使用局部坐标。原读 result value 与剩余 shape 保持不变。

拆出的范围写口完整保留 enable、事件操作数、`eventEdge` 和原
`writerOrder`，mask 的逻辑域也随实际 scalar 选择保留。例如后续更高顺序
的 `r[1][2]` 写仍只覆盖 `r_1_2`，不改变同一前缀内其他成员的优先级；
初值仍由整个声明按相同的全局行主序拆分。前缀写支持不放开真正的动态
索引，不改变复杂初始化、memory、声明保护及组合数组的具名上游门槛。

默认不保护声明符号，原声明标记会转移到各成员声明。显式 `keep_declared_symbols=True` 时，声明状态族不做替换，以保留原聚合声明；组合数组仍按上述规则拆分，其原声明 value 和驱动锥继续受保护。

## 来源与 SemanticTree

新版 SemanticTree 采用上面的 F29 Node 演化合约。下列 `semanticBindings` 说明
记录旧来源端点兼容接口；不得把父来源 ID 的投影当成新版成员 Node。

组合视图的新 op 合并原读和直接生产者的 `originModules` 与 FIRRTL node 属性；
未处于具名成员物化上下文时，成员关系沿用原读，原读没有归属才回退到直接
生产者。具名成员物化上下文明确登记相应的新成员 ID。

状态成员声明和读写复制原声明或端口的操作属性、来源位置，但新版 Node 成员
关系替换为对应坐标的新叶 ID；父 Node 在本 pass 中删除。后续 DCE 的迁移
独立推进，本 pass 不借助 DCE 完成 Node 拆分。

`semanticBindings` 同时跟随真实端点迁移。成员 current 绑定到实际成员读结果，包含保留 ID 的 indexed read；成员 next 绑定到实际 scalar data 和对应 writer operation。原 writer 被复用为所选范围的第一个成员时，其旧 next/clock/reset 上下文原子替换，其他成员 writer 克隆相应上下文；whole write 的首成员为 0，前缀写的首成员可大于 0。属于本状态族的 current/next 绑定同步改接相应的新成员 Node，避免父退休时丢失实际 scalar 端点。原 source shape、shapeFieldDepths 和已固定 projection 保持不变，只将本次选中的开放轴固定为成员坐标。例如源 `[2,1]` 的第二个 scalar 成员仍记录 `shape=[2,1], projection=[1,0]`，不会变成无数组轴的新源对象。

组合静态读从 base 的原生 binding 投影到实际 read result；位序保持的 `grh.assign`、`grh.arrayCreate`、`grh.concat`、静态 `grh.sliceArray` 和 `grh.sliceStatic` 连接可以继续追溯到上游 source。端口数组保留 `grh.sliceArray` 时也维护该读关系。成功选择已有 scalar operand 时，selected value 同样获得对应 source projection。状态前缀读写的 binding 保留原固定前缀，仅把剩余开放轴投影为所选局部成员，最终端点绑定到实际 scalar value/port。无法解释的几何不补造来源；递归选择失败回滚时不污染已有 value 的绑定。

## 可选原生演化记录

本节的 `trace_node_evolution` 是 F27 物理 operation/value 兼容流；带新版树时
应使用上面的 `trace_semantic_nodes`。普通 pass 默认不写 trace。
通过 C++ `SplitStaticArrayOptions` 或 Python 参数启用物理兼容流：

```python
session.run_pass("split-static-array", design="design.main",
                 trace_node_evolution="ptmp/split.jsonl",
                 trace_input_sha256=firrtl_sha256,
                 trace_source_endpoints=False)
```

`trace_source_endpoints=False` 记录全部存活 operation/value；`True` 记录来源端点及 writer 上下文，前序已绑定且仍存活的实体即使丢失最后一条绑定也保留在 after 库存中。多图路径必须含 `{graph}`。SHA256 是调用方验证的输入身份，producer 不把传入字符串当成自行计算的证明。

公共 `GraphEvolutionTrace` 输出 `wolvrix.node-evolution.v1` JSONL。typed ref 包含原生 ID 与 generation，库存内的 `sources` 表示源端点，`structure` 记录实际操作数、结果、属性、定义及 owner；writer 的绑定上下文保留在其 operation 上。pass 内步骤记录静态选择、成员化、重组、保留、符号冲突及事务回滚的原因。共享实体关联的步骤归并为唯一边界事件，原始步骤保留在 `steps`，不会把回滚临时对象作为最终 after 成员。成功完成才写完整 footer。

trace 开关不参与绑定传递或优化决策。来源覆盖、成员投影与库存完整性分别核验；这些记录不声明行为等价。零宽/空数组且无物理端点的 SemanticTree 节点不在物理库存分母中。

## 示例

组合数组：

```text
array = grh.assign(packed)                         // shape=[3], width=24
packed = grh.concat(e2, e1, e0)
out = grh.sliceArray(array, 0)                    // width=8
```

拆分后：

```text
out = grh.assign(e0)
```

若 `array` 没有其他用户，独立 DCE 删除 `array`、`packed` 以及未被其他逻辑使用的 `e1/e2` 驱动。

状态数组及其自保持写入：

```text
r: grh.registerDecl, shape=[3], width=24
current = grh.registerReadPort(r)
next = grh.concat(e2, e1, current[7:0])
grh.registerWritePort(r, enable, next, clock)
out = grh.registerReadArrayPort(r, 1)
```

拆分后形成 `r_0/r_1/r_2`，分别写入 `current_0`、`e1`、`e2`，`out` 直接读取 `r_1`。若 `r_2` 没有其他读者，独立 DCE 删除其声明、写口及 `e2` 的独占驱动。

## 原生演化与后态重放

`trace_node_evolution` 可选输出 pass 前后的全部存活 operation／value，以及 graph context。完整库存声明 `inventoryScope=all-live` 和 `replayContract=native-field-delta.v1`；仅来源端点模式不宣称完整图可重放。trace 关闭时同样维护正常 semantic bindings，trace 不改变普通 pass 输出。

原生步骤解释实际拆分、保留、删除和改写；边界 `mutation` 以 `eventSeq` 关联真实事件，记录 `create/erase/update` 与 `expect/set/unset`。消费者从 before 库存和 mutation 独立生成后态；实际 after 只用于逐字段核对。未被事件解释的变化，或者只用 retain 解释的内容修改，使 `replayComplete=false`，不能作为通过证据。

`steps[].seq` 是 recorder 接收步骤时的全局顺序，组件归并后仍保留，不能使用 event 顺序代替实际步骤顺序。静态选择步骤原生记录 `geometry.kind=packed-selection`、`base` typed ref、变换当时的 `physicalShape` 和从低位起算的 `offset/width`（位）；状态成员步骤记录 `kind=array-member`、原声明 `base`、原物理数组形状、行优先 `element/coordinates` 及其位区间。例如 `[2,3]` 的 8 位成员 `[1,2]` 为 `element=5, offset=40, width=8`。这些是物理选择位置，不替代 `sources[]` 的 FIRRTL 来源 projection。所有步骤与组件的 `partition` 仍保守为 false，不将重叠视图宣称为无重叠划分。

完整节点载荷包含真实 symbol、位置、类型／domain、operands／results、attrs、完整 binding context 与 state target。graph context 包含 metadata、端口引用、declared symbols 和 generate groups。反向 uses 可由 operands 重建；分配器／intern pool 和静态来源树节点不属于本合约的活跃节点范围，header 明示排除项。GRH ref 同时保留 ID 和 generation，禁止因 ID 重用而混淆实体。

全节点重放和跨端测量的阶段记录统一见 `pdocs/firrtl-ingest/F27-node-evolution.md`；来源对应、结构重放及电路行为等价是分别验证的结论。
