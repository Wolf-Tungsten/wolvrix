# GRHSIM-event 化简规则表

按规则在流水线中的首次执行位置编号。全图与局部调用共用的化简只登记一次，执行位置见 [Pass 清单](#pass-清单)。旧编号见[规则编号对照](rule-id-map.md)。例子按操作数顺序列出参数。代码路径相对于 `wolvrix/`，驱动和 Makefile 路径相对于仓库根。

**声明保护范围**

Staged 驱动在读入源码或清单后以 `-sym-protect=stateful` 展平，保留寄存器、锁存器、系统任务、系统函数及黑盒的层次操作名。子模块端口在父图中的未声明映射不会因此新增声明。例如未接出的 `u.probe` 没有其他读者时，S-11 可删除其驱动，S-20 再回收无人读的状态写及私有锥。

下文 S-11 至 S-16、S-20、S-21、S-26 中的声明保活与改写限制均以 `Pass::keepDeclaredSymbols()` 为前提。直接调用、独立化简与 JSON 检查点默认保留声明。二态 Staged 从源码或清单建模时传入 `keep_declared_symbols=False`，内部 `DontTouch` 及其他声明不单独构成根，S-16 也跳过已声明目标的反向改接。顶层输入、输出、双向端口、外部实例端口、固定点及有副作用的操作仍受保护。删除不可观察的状态写仍须满足状态规则的初始化、读口与轮次约束。

| 编号 | 名称 | 一句话 |
| --- | --- | --- |
| S-01 | 将 Logic 值和状态投影到二态 | 用二态域记录四态 Logic 值与声明。 |
| S-02 | 显式构造写口与调用的触发条件 | 共享事件检测器与门，显式区分触发和使能。 |
| S-03 | 按接口调整操作数的位视图 | 按消费槽平面化索引或调整 DPI 实参符号性。 |
| S-04 | 显式标记系统函数的副作用 | 按函数分类记录副作用和采样身份。 |
| S-05 | 为缺驱动的 Logic 值补默认常量 | 按逻辑域为无驱动的有用值补默认常量。 |
| S-06 | 显式记录状态类型与初始化 | 把声明和初值写成完整的类型化属性。 |
| S-07 | 展开锁存器透明读 | 从写使能、数据、掩码和快照构造透明路径。 |
| S-08 | 将反馈中的索引状态读分解为快照和选择 | 把环内的索引状态读拆成快照与纯选择。 |
| S-09 | 沿位依赖拆开组合伪环 | 由位依赖传播切点并拆解反馈片段。 |
| S-10 | 将剩余组合环收缩为固定点 | 把剩余纯组合循环收缩到私有固定点子图。 |
| S-11 | 删除不可达定义 | 按全图或局部的可见根删除死定义。 |
| S-12 | 折叠常量和无符号零边界 | 把可静态求值的纯运算原地折叠为常量。 |
| S-13 | 共享等价单结果运算 | 在各自作用域内复用等价表达式，保留独立寄存器索引读口。 |
| S-14 | 将取值下推到字段或运算实参 | 在全图或局部直接取得需要的字段或位段。 |
| S-15 | 按字段比较复合值 | 把复合值比较化为同型字段的比较。 |
| S-16 | 消除等价复制和恒等运算 | 复用已有等价值、复制目标或等价的扁平存储。 |
| S-17 | 用逐轴下标证明化简数组读 | 用逐轴证明改写数组读的选择并记录索引事实。 |
| S-18 | 用写条件去掉冗余写入 | 删恒等写，复用使能或从数据 mux 提取写条件。 |
| S-19 | 归并有序同门标量写 | 按写序累计同门写，使末尾写保留后写优先。 |
| S-20 | 删除无需保存的状态 | 删除无人观察或只返回初值的状态。 |
| S-21 | 共享转移等价的寄存器 | 用同型、同初值和同转移签名共享寄存器。 |
| S-22 | 标注同门同使能的候选写组 | 为同门同使能的写建立分图候选标签。 |
| S-23 | 由静态位事实省去求值或掩码 | 用静态位事实避免局部求值或结果掩码。 |
| S-24 | 用条件化简选择臂 | 用可达条件和布尔关系缩减局部选择。 |
| S-25 | 按静态范围化简地址和位操作 | 按静态范围折叠地址、检查或越界位段。 |
| S-26 | 拆分纯定址寄存器数组并清理死读口 | 将静态可定位的数组状态投影为标量寄存器，并让 S-20 删除无人读取的叶。 |

## 导入前二态投影 · `grhsim-simplify-two-state-map`

纯 FIRRTL 的私有二态入口在未请求波形、覆盖率、重建、快照或后门访问时加 `-all-graphs -prune-local`。仅在不要求保留全部声明、FIRRTL 模块通过局部环检查且没有语义树时，按端口、受保护声明和副作用保留依赖，投影前删除无用的局部驱动链。删除超过半数操作时压紧图。展平后的简化循环若只有共享和状态两步都还在变化，先交替执行这两步；任一步稳定后恢复完整扫描，最后一轮仍完整执行，总轮数上限不变。

普通二态 FIRRTL 模型生成不建立仅用于来源追溯的 SemanticTree；调试表达式重建仍按原请求独立导入。仅单线程、无调试和后门访问的私有模型对 `-all-graphs` 加 `-simplify-leaves`，在展平前复用恒等转接、死码消除、常量折叠和公共表达式共享，避免提前共享改变多线程分区。仅处理投影前已通过局部无环检查、无语义树、无实例且全部运算为纯运算的 FIRRTL 图；保留端口，不在保护声明符号时执行。状态和跨实例优化仍在展平后进行。

`-packed-logic=1` 在单模型四态中把部分 1 到 32 位内部标量和残余 X 寄存器编码为
`{aval ^ bval, aval}`。低 W 位存 aval，高 W 位存 aval 与 bval 的异或。
取高低两半的同一位组成一对，0、1、X、Z 分别是 00、11、01、10。
例如 `4'b10xz` 在端口用 `aval=4'b1010` 和 `bval=4'b0011` 表示，内部为
`8'b1001_1010`。已知选择和路由保留 Z，按位与、或先把 Z 归一为 X，再对编码值运算。
写掩码的每个有效位复制两份。零时刻填充仍按原状态名和逻辑位号取随机位。

该 pass 默认关闭打包。发布入口在单模型四态启用 `-randomize-initial-x=1`
且没有波形、回门、快照和调试重建时默认传入 `-packed-logic=1`，分区容量取 8。
打包只改变内部表示。设置 `-packed-logic=0` 时，值与掩码分离传递。

纯操作 `grhsim.packedLogic` 的 `packedOpcode` 取自 `grhsim_packed::Op`。
所有实参和结果均为二态标量。下表中 P、Q 是等宽的编码字，W 是原逻辑位数。

| 名称 | 操作数，按顺序排列 | 结果 |
| --- | --- | --- |
| Pack | W 位 aval、W 位 bval | 2W 位 P |
| Value、Mask、Known | P | W 位 aval、bval 或确定为 1 的位 |
| Normalize、Invert | P | 2W 位编码的 Z 转 X 或逻辑位取反 |
| Select、SelectX | 2 位编码条件、真臂 P、假臂 Q | 2W 位结果。条件未知时只保留相同的已知位。SelectX 要求全部实参不含 Z |
| Xor、Xnor | P、Q | 2W 位异或或同或 |
| Equal、Unequal | P、Q | 2 位比较结果。已知位有差异时直接确定结果 |
| ReduceAnd、ReduceNand、ReduceOr、ReduceNor | P | 2 位归约结果 |
| Add、Sub、Mul | P、Q | 2W 位结果。任一操作数有 X/Z 时返回全 X |
| Less、LessEqual、SignedLess、SignedLessEqual | P、Q | 2 位比较结果。按逻辑位宽 W 比较，遇 X/Z 返回 X |
| ReduceXor、ReduceXnor | P | 2 位奇偶归约结果。遇 X/Z 返回 X |

为保留原有的逐位依赖分析，映射前位于组合反馈环中的操作沿用分离表示。
若条件 c 和数据 d 都不含 Z，`c ? d : 0` 可以把 c 的编码重复 W 次，与 d 的编码按位相与。
例如 `c=X`、`d=2'b10`，按高低两半分别重复条件，计算为 `0011 & 1010 = 0010`，解码得到 `2'bx0`。
同样可处理真臂为零或任一臂全一的情况。任一实参可能含 Z 时保留通用选择运算。

发布入口使用 `-logic-domain=2state`（默认）或 `-logic-domain=4state`。旧名称 `grhsim-simplify-two-state` 保留为兼容别名。四态模式在前端导入完成后、GRHSIM 图导入前将逻辑值映射为等宽的两态 aval 和 bval，01 表示 Z，11 表示 X。端口原名传 aval，原名追加 `__bval` 传 bval。实现见 `lib/transform/grhsim-simplify/two-state-map.cpp` 的 `mapFourState`。下面的有损投影仅用于默认模式。

四态入口先在原图上求可能出现的值域。每个值从已知开始，最多提升到可能含 X、可能含 X/Z 两级。四态输入允许 X/Z，未初始化的四态状态按 X 处理。写口将数据的值域传到状态，再传到全部读口，直到反馈不再改变值域。除零和越界读即使操作数已知也可能产生 X。精确比较和两态 DPI 返回值已知。四态 DPI 结果允许 X/Z。逻辑运算消耗 Z，选择器的数据分支和切片可以传递 Z。

单模型四态的 DPI 调用保留参数个数、次序、条件和触发事件。传给 C 的 `logic` 标量用
`svLogic`，编码 0、1、Z、X 依次为 0、1、2、3。`logic [W-1:0]` 和 `integer`
在调用节点上用 2W 位无符号 `{bval, aval}`，与上表的内部编码分开。
发射时按低字在前拆成 `svLogicVecVal` 数组，每个元素依次存 32 位 aval 和 32 位 bval。
例如 `4'b10xz` 在调用节点是 `8'b0011_1010`，C 看到首字 `{10, 3}`。输出按相反顺序合并，
屏蔽不足一字的填充位。单元素 packed 向量也通过指针传递，导入属性 `sv.dpiPacked`
在存在这种形参时按声明顺序标出各参数是否为 packed 数组。

已证明掩码为零的内部值和状态复用两态运算及存储，原四态输出仍提供零掩码端口。例如已知初值的自增计数器只需一份寄存器，即使其时钟可能是 X/Z。已知选择信号的 mux 只分别选择数据和掩码。所有使能和索引均已知的 `combArrayUpdate(base, enable, indices…, data, …)` 在掩码侧复用相同的使能和索引，以 base 和各组 data 的掩码代替对应数据，保留分组顺序。四态读索引只绕过导入器标记的 `sv.packedIndexClamp`，保留 RTL 的显式位选。

保留 aval 和 bval 两路。需要时局部计算可能为 1 的位 P 和确定为 1 的位 K。有 Z 时 `P = aval | bval`、`K = aval & ~bval`，只有 X 时 `P = aval`、`K = aval ^ bval`。已知位直接复用 aval。拼接、静态切片、重复和等宽赋值传递原始两路，已知选择的三目运算保留选中分支的 Z。未知选择只保留两支相同的已知位，Z 与 Z 也合并成 X。异宽相等比较在求差、合并掩码或取反前对两路作相同扩展，仅在双方都有符号时作符号扩展。

归约与、或及其取反形式若由同一字的 4 到 64 个一位静态切片组成，映射前记录每个位置需要的 1 和 0。源字可以是至多 64 位的拼接，允许等宽赋值与取反。用已知位上的不匹配和参与位上的未知掩码各做一次归约。例如 `&{w[3],~w[2],w[1],w[0]}` 要求 `1011`。输入 `10x1` 得 X，输入 `00x1` 得 0。重复位置若同时要求 1 和 0，仅在该位已知时判定冲突。未匹配的结构按常规四态运算处理。

`-randomize-uninitialized=1` 和 `-randomize-initial-x=1` 只适用于四态，二者互斥。前者在 init 时填隐式存储初值，显式赋值优先。后者要求单模型，在零时刻驱动和 NBA 静止后按存储当前值一次性填充 `aval & bval` 所选的位，保留 Z、已知位及边沿历史。例中 `4'b1xz0` 可变为 `4'b10z0` 或 `4'b11z0`。运行期写 X 不再填充。FIRRTL 随机初值在该模式下先呈现 X。只有标记为可折叠、无复位且同一原始声明在所有实例中的全部写使能都可证明关闭的 FIRRTL 标量寄存器才按 firtool 规则取零。`-guarded-variant=fast` 和 `fallback` 仅供独立的双模型实验使用。

状态数组读写逐维检查地址。宽度为 w 的有符号状态端口把位模式按无符号数与 `min(轴长, 2^(w-1))` 比较，覆盖负数和正向越界。越界或含 X/Z 的地址读出 X，写使能为零。例如深度 4 的寄存器数组用 `2'sb11` 读第 −1 行得到 X，同一位模式作为无符号下标则访问第 3 行。组合 `grh.sliceArray` 的坐标始终按无符号解释。

### S-01 将 Logic 值和状态投影到二态

展平前可用 `-all-graphs` 投影整个设计。字级重构后保留二态域，导入允许通过定义校验的纯字级算子。常量折叠和局部已知位分析须保留计数的无命中值、打包位序及选择器的全零结果。

- **做什么**　将四态 Logic 值及寄存器、锁存器声明的逻辑域改为二态。保留位宽、符号性、形状和字面量文本，声明写回 `width`、`isSigned`、`valueType`、`domain` 及非空 `shape`。投影后的仿真域不再区分 X/Z。
- **何时适用**　导入前遍历所选图的所有值，包括端口、操作结果和成形数组。先解析状态类型，宽度须在 `[1, INT32_MAX]`，`isSigned` 须为布尔值，种类和域须可解析，缺省为 Logic 和四态。非空形状限 Logic 寄存器，约束见 S-06。没有四态 Logic 值、声明或待处理的常量通配符比较时报告无改动。
- **参数**　直接调用须显式运行本 pass。独立化简入口的 `run_simplify(project_two_state=False)` 和 `run_grhsim_simplify` 默认关闭，`generate_staged`、其专用 Make 生成目标和 medium 驱动显式开启。从分图检查点重放时跳过化简。根 Make 的 `XS_FIRRTL_SIMULATION_MODEL` 默认为 `event`，香山设为 `event-staged` 时经 staged 入口投影。
- **例子**　`constant(){constValue="2'bx1"} → x:四态无符号 Logic<2>` → 保留字面量和结果 ID，`x` 变为二态。
- **通配符**　`wildcardEq(lhs, rhs)` 与 `wildcardNe(lhs, rhs)` 的等宽常量右操作数在投影时保留 X/Z 所在的无关位。左操作数为待比较值，右操作数为匹配模式。例如 `x ==? 4'b1?0?` 变为 `(x & 4'b1010) == 4'b1000`，不改变其他使用者读取的字面量。
- **相关代码**　`lib/transform/grhsim-simplify/passes.cpp` · `imported`、`SimplifyPass::run`。
- **代码位置**　`lib/transform/grhsim-simplify/two-state-map.cpp` · `projectTwoState`、`projectWildcard`、`mapFourState`。
- **相关代码**　`lib/dialect/grh/builders.cpp` · `stateLogicalType`、`setStateLogicalType`。

## 导入 · `grhsim-simplify-import`

已导入的图直接返回。其余输入须是普通扁平 GRH，并通过文末导入校验。GRHSIM 驱动固定调用，直接运行 pass 即应用本节规则。

### S-02 显式构造写口与调用的触发条件

- **做什么**　将写口和调用转成 GRHSIM 操作，分别显式记录触发及操作使能。事件消费者共享按信号和边沿构造的检测器及事件门。
- **化简后**　S-13 和 S-16 可合并检测器。寄存器写口和事件驱动调用的第 0 个操作数 `fire` 按代表检测器的操作索引递增去重。例如 `d4` 合并到 `d1` 后，原有贡献者 `[d2,d3,d4]` 变成 `bitOr(bitOr(d1,d2),d3)`，左操作数累积前缀，右操作数加入新脉冲。单叶直接用该脉冲。无事件调用和锁存器写口保持原样。
- **何时适用**　寄存器写口、锁存器写口、系统任务和 DPI 调用。换方言的操作移除 `eventEdge`、`clkPolarity`、`firrtl.clockOperand`、`firrtl.asyncResetOperand`。`firrtl.eventExempt` 只允许单时钟图，staged 导入要求普通图。旧触发注记见校验清单。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 寄存器写、系统任务或 DPI 调用有非空 `eventEdge`。项数小于操作数总数，尾部逐项对应无形状一位 Logic 触发值，符号性、域均不限，边沿为 `posedge`、`negedge` 或 `both` | 以 `(ValueId.index, ValueId.generation, edge)` 排序去重。每对在图内共享无符号二态一位 `edgeDetect(signal)`，单项直接作为 `fire`，多项按排序左折 `bitOr(累积脉冲,当前脉冲)`，以这两个脉冲的有序 `index` 为键复用已有前缀。每轮采样，`sampleScope="event-round"`、`historyUpdate="unconditional"`，对应 F54 §§2.1–2.3 |
  | `registerWritePort`、`registerWriteMaskPort`、`registerWriteArrayPort`、`registerWriteArrayMaskPort`、`registerFillPort` 须有事件、无结果。非空 `regSymbol` 解析到寄存器声明，`writerOrder` 非负且每状态唯一，`enable` 为一位无形状 Logic | 尾部事件值换成首位 `fire`，随后为 `enable, indices…, data[, mask]`，保留符号及写序。整写、填充写原事件尾部前恰为使能和数据，整值掩码写另有掩码。数据与声明同种类同域，掩码为同域 Logic。整写的数据及掩码取总位宽。索引写的数据及掩码取总宽逐轴除以所索引的轴长，索引为 1 至秩个 Logic 值并按 S-03 平面化。填充写要求数组，GRH 输入数据为叶宽，GRHSIM 校验另接受总宽 |
  | `latchWritePort` 的 `eventEdge` 缺省或为空，无结果。非空 `latchSymbol` 解析到无形状锁存器声明，`writerOrder` 非负且每状态唯一 | 保留三个操作数 `enable,data,mask` 及符号、写序，以一位无形状 Logic `enable` 为电平条件。数据与声明同种类、同宽、同域，掩码为同宽同域 Logic |
  | `systemTask`、`dpicCall` 的首操作数是无形状 Logic 调用条件。提供的 `procKind` 须为非空字符串，`hasTiming` 须为布尔值。任务 `name` 非空、无结果，`grhsim.literalFormat` 只用于 `name="write"` 且 `firrtl.effectKind="printf"`，提供的 `hierScope` 须为非空字符串。DPI 使用 S-03 的签名 | 去事件尾部，操作数改为 `fire, condition, arguments…`，保留 DPI 结果 ID。条件宽于一位时逐调用生成无符号、同域的 `reduceOr(condition)`，一位直接用。无事件（属性缺省或为空）时共享零操作数、二态一位的 `1'h1` 门。`eventDriven` 表示有无事件，缺省 `procKind` 分别为 `always`／`always_comb`，缺省 `hasTiming=eventDriven` |

  检测器的 `prevInit` 在换方言前求值，按触发值符号性编码成带宽度的一位十六进制字面量。

  | 初值来源或条件 | 结果 |
  | --- | --- |
  | 图输入、inout 输入侧和已解析的 `firrtl.externalInstanceOutputPorts`。其他无定义 Logic 与 Logic 常量也可直接求值 | 外部输入取零。其他无定义值按域取二态零或四态 X。常量解析支持独立 X/Z、`?` 和无尺寸 `'0`、`'1`，解析异常中止导入 |
  | 寄存器、锁存器整值读的有效 InitSpec 恰一 `const` 步骤 | 读取该初始化字面量。索引状态读没有这条路径 |
  | 纯操作且全部输入均可求值 | 单输入 `assign` 直接转接，其他调用单 Logic 结果的求值器，覆盖算术、比较、位运算、逻辑、归约、移位、`mux`、`concat`、`arrayCreate`、`replicate` 及静态、动态、数组切片。复制次数及动态切片宽度须为正，静态切片须满足 `0 ≤ sliceStart ≤ sliceEnd`。数组切片的源须成形，须有 1 至秩个可转为 `uint64_t` 的坐标，结果宽度等于截取的子数组宽度 |
  | 遇环、非 Logic、非纯操作（包括导入前的 `grh.systemFunction`）、未支持操作或求值器无结果 | 写 `prevInit="1'h0"` 并置 `prevInitFallback=true`。成功结果按值的位宽和符号性调整，二态清除未知位 |

  无定义的四态内部触发值能成功求得 X，历史保留 X。只有求值无结果才回退为 `1'h0` 并设置回退标记。

  导入同时保留来源。操作和辅助操作有来源才写排序去重的原 SemanticNode 全名 `grhsim.simplify.source`，有值来源时写图级 `grhsim.simplify.value-sources=[值名,源名,…]`，有来源且未绑定符号的值固化展示名。共享检测器、OR 门和常量一合并消费者来源，归约和操作数视图继承原操作来源，缺驱动常量继承结果来源。语义树有成员时清除成员。对原操作统一移除 `semanticPortNames` 和 `semanticPortNodes`。成功后置 `grhsim.simplify.imported=true`、`grhsim.model="event-staged"`。

- **参数**　一般来源固定启用。`-gen-track-provenance`（未设时关，仅设置为 `1` 时开启）控制详细 FIRRTL 来源，并给新增辅助操作加 `grhsim.firrtl.provenance-synthetic=true`。每条详细来源以文件、模块、实例、可解析为 `uint32_t` 的行号、Scala 位置五字段保存。实例注记回退要求换行分隔，位置回退只取 `ingest-firrtl` 且行号非零。按文件、行号、实例、模块、Scala 位置排序去重，最多保留 8 条并累计截断数。已有详细来源必须按五字段编码。Python 驱动显式传参，LogPerf 包装默认以 `LOGPERF_PROVENANCE=1` 设置 `-gen-track-provenance`。
- **例子**　`grh.systemTask(cond:u2,msg:u8,clk:u1){name=strobe,eventEdge=[posedge]}` → `grhsim.systemTask(fire,reduceOr(cond),msg){name=strobe,eventDriven=true,procKind=always,hasTiming=true}`。图输入 `clk` 对应的 `fire=edgeDetect(clk){edge=posedge,prevInit="1'h0",sampleScope="event-round",historyUpdate="unconditional"}`，同沿寄存器写口也以该 `fire` 为首操作数。
- **代码位置**　`lib/transform/grhsim-simplify/import.cpp` · `Event::operator<`、`translatedKind`、`planConversion`、`InitialValue::get`、`InitialValue::evaluate`、`literalBits`、`serializeLiteral`、`makeHelper`、`sourceNames`、`canonicalize`、`storeSources`、`storeValueSources`、`publishHelper`、`importGraph`。
- **相关代码**　`lib/transform/const_fold.cpp` · `detail::evaluateLogicOperation`、`foldOperation`；`lib/dialect/grh/ops.cpp` · `verifyRegisterWrite`、`LatchWritePortDefination::verify`；`lib/dialect/grhsim/ops.cpp` · `edgeVerifier`、`writerVerifier`、`taskVerifier`、`dpiVerifier`、`validConsumerFire`；`lib/core/wolvrix.cpp` · `detail::firrtlProvenanceEnabled`、`detail::firrtlProvenance`、`detail::mergeFirrtlProvenance`、`detail::addFirrtlProvenance`、`detail::markFirrtlSynthetic`、`Graph::replaceSemanticNodes`。

### S-03 按接口调整操作数的位视图

- **做什么**　以等宽 `grh.assign` 将操作数适配到消费槽声明的类型视图，保留原位模式。
- **何时适用**　S-02 的索引寄存器写或 DPI 调用，操作数槽需要改变形状或符号性。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `registerWriteArrayPort`、`registerWriteArrayMaskPort` 的 Logic 索引位于使能与数据之间，按轴排列，数量为 1 至秩。索引带形状 | 去掉索引 `shape`，保留位宽、符号性和域。其他索引及状态、数据原样使用 |
  | DPI 目标非空且解析为 `grh.dpicImport`。方向为 `input`、`output` 或 `inout`，宽度、符号、名称列表同方向等长，`argsType` 缺省或为空时取 Logic，其余须同长。各入参、结果的数量与种类匹配、均无形状，Logic 宽度须一致。入参先普通输入再 inout，结果为可选返回、普通输出、inout 输出侧，结果的 Logic 符号性须一致。签名 `hasReturn` 缺省为假，提供的调用 `hasReturn` 须与之相符。返回种类、宽度、符号性缺省为 Logic、1、无符号 | 只对符号性不同的 Logic 输入及 inout 输入侧建立 `assign`，只改 `isSigned`。导入前验签允许该差异，导入后要求相同 |

- **例子**　`@f` 接收一项 `s8`，返回 `u8`。`grh.dpicCall(ok:u1,a:u8){targetImportSymbol=f} → r:u8` → `grhsim.dpicCall(constant(1'h1),ok,assign(a):s8){targetImportSymbol=f,eventDriven=false,procKind=always_comb,hasTiming=false} → r:u8`。
- **代码位置**　`lib/transform/grhsim-simplify/import.cpp` · `planConversion`、`planDpi`、`makeHelper`、`importGraph`。
- **相关代码**　`lib/dialect/grh/ops.cpp` · `verifyRegisterWrite`；`lib/dialect/grhsim/ops.cpp` · `writerVerifier`、`parseDpiValueType`、`dpiSignature`、`verifyDpiSignature`、`dpiVerifier`。

### S-04 显式标记系统函数的副作用

- **做什么**　将 `grh.systemFunction` 转成 `grhsim.systemFunction`，保留操作数和结果，用固定分类记录副作用和采样身份。
- **何时适用**　非空名称、恰一结果、无事件。已有 `hasSideEffects` 须为布尔值，已有 `sampleId`、`sampleScope` 须为字符串，非纯函数还须非空；提供的 `hierScope` 须为非空字符串。与写口、任务一样，换方言时移除原触发注记。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `isPureSystemFunction` 白名单（`clog2`、`bits`、计数、类型转换及数学函数等）且 `hasSideEffects=false`（缺省） | `effect="pure"` |
  | `random`、`urandom`、`urandom_range`、`time`、`realtime` | `effect="sample"` |
  | 其他函数 | `effect="external"` |

  `sample`、`external` 在图的副作用接口均为 `OpEffect::External`，缺省 `sampleId="grhsim.sample/<操作展示名>"`、`sampleScope="eval"`。

- **例子**　`grh.systemFunction @rand(){name=random} → v:s32` → `grhsim.systemFunction @rand(){name=random,effect=sample,sampleId="grhsim.sample/rand",sampleScope=eval} → v:s32`。
- **代码位置**　`lib/transform/grhsim-simplify/import.cpp` · `planConversion`、`importGraph`。
- **相关代码**　`include/dialect/grh/system_function.hpp` · `systemFunctionEffect`、`isPureSystemFunction`、`isSampledSystemFunction`；`lib/dialect/grhsim/ops.cpp` · `functionEffect`、`functionVerifier`。

### S-05 为缺驱动的 Logic 值补默认常量

- **做什么**　将需要生产者的无驱动值绑定为同一 ID 的零操作数 `grh.constant` 结果。
- **何时适用**　Logic 值无定义，且有用户、是输出或有 inout 标记之一。排除图输入、inout 输入侧以及从 `firrtl.externalInstanceOutputPorts` 名单解析到的值，略过名单中无法解析的名称。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 总宽 `W` 的二态 Logic | `W'h0` |
  | 总宽 `W` 的四态 Logic | `W'hx` |

- **参数**　新增常量的详细 FIRRTL 合成来源由 S-02 的 `-gen-track-provenance` 控制。
- **例子**　无生产者的八位四态 Logic 值 `z` 连接输出 → `constant(){constValue="8'hx"} → z`，保留输出绑定。
- **代码位置**　`lib/transform/grhsim-simplify/import.cpp` · `importGraph`。
- **相关代码**　`lib/core/wolvrix.cpp` · `detail::markFirrtlSynthetic`。

### S-06 显式记录状态类型与初始化

- **做什么**　将状态声明及其初始化步骤写成可直接读取的类型化属性，按状态类型补全缺省和未覆盖的初始值。
- **何时适用**　导入 `grh.registerDecl` 及 `grh.latch` 时应用。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `grh.registerDecl` 或 `grh.latch`。宽度在 `[1, INT32_MAX]`、`isSigned` 为布尔值，种类和域可解析，缺省为 Logic 和四态。锁存器无 `shape` 属性。寄存器的可选 `shape` 须为非空正整数列表且状态为 Logic，轴长积能以 `int64_t` 表示并整除总位宽 | 写回 `width`、`isSigned`、`valueType`、`domain` 及非空 `shape`。普通读、索引读和锁存读中，指向同一声明的结果种类须一致，声明缺 `valueType` 时从读口推定后重新归一化和验初值。Real/String 归一为宽度一、无符号、四态 |
  | 声明不带 `initSpec*` | 标量写入 `const`、数组写入 `fill`。二态 Logic 或 Real 的默认值为 `0`，四态 Logic 为 `x`，String 为空字符串 |
  | 声明带显式 `initSpec*`，步骤通过下列校验 | 以类型化的九组属性写入 `const`、`fill`、`random`、`readmem` 或条件 plusarg 步骤。数组首步为 `readmem`，或首步是其他非 `const` 且起点非 0 或数量非 `N` 时，前置默认 `fill`。此处 `N` 是叶元素数，缺省起点和数量按 0 和 `N` 计算 |
  | 标量 `plusarg-match`、`plusarg-miss`、`plusarg-value` | 首步有条件时前置默认 `const`。不得按无写口常量折叠。四态映射时条件字面量分别编码数据和掩码；运行时读取命中时写入已知数据并清掩码，未命中则保留原值及掩码。 |

  九组属性为 `initSpecKinds`、`initSpecValues`、`initSpecFiles`、`initSpecFormats`、`initSpecStarts`、`initSpecCounts`、`initSpecSeeds`、`initSpecHasSeeds`、`initSpecRandom`，均须类型正确、等长、至少一项。范围以叶元素计，`0≤start≤N`、`0≤count≤N−start`，校验数量时缺省起点取 0。起点和数量以 `-1` 编码缺省，拒绝更小值。缺省种子用 `0` 和 `initSpecHasSeeds=false`。仅数组允许 `fill` 或 `readmem`，后者须有非空文件及 `hex` 或 `bin` 格式。随机填充标记只用于 `fill`，种子只用于 `random` 或随机 `fill`。`const` 和非随机 `fill` 须有值，String 可为空。
- **例子**　四个二态 8 位元素的 `registerDecl @a` 声明只有 `readmem(file="a.hex",format=hex,start=1,count=2)` → 补 `valueType="logic"`，初始化步骤为 `[fill(value="0"), readmem(file="a.hex",format=hex,start=1,count=2)]`。起点、数量字段分别为 `[-1,1]`、`[-1,2]`。
- **代码位置**　`lib/transform/grhsim-simplify/import.cpp` · `importGraph`。
- **相关代码**　`lib/dialect/grh/builders.cpp` · `stateLogicalType`、`setStateLogicalType`、`stateInitSpec`、`explicitStateInitSpec`、`setStateInitSpec`、`validateInitSpec`、`parseKind`、`kindName`；`lib/core/wolvrix.cpp` · `LogicalType::validate`、`LogicalType::normalized`、`LogicalType::leafWidth`。

## 规范化 · `grhsim-simplify-normalize`

导入后、化简迭代前固定执行，无单条规则开关。

### S-07 展开锁存器透明读

- **做什么**　在有同目标写口的读上显式区分更新数据和状态快照，从而暴露透明路径的组合反馈。新增无操作数的 `saved=latchReadPort(){latchSymbol=q}`，原读改为 `mux(enable,updated,saved)`，仍定义原结果，写口保留。
- **何时适用**　按 `latchSymbol` 解析匹配同一锁存器声明的唯一写口，环内外均处理，无对应写口的读原样保留。读须无操作数、单结果，与声明等宽，种类和域匹配声明的显式属性。写须无结果，操作数恰为 `enable,data,mask`，使能为一位无形状 Logic、符号性和域不限，数据与声明同种类同宽同域，掩码为同宽同域 Logic，`writerOrder` 非负。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 掩码直接来自 `constant` 且为 `'1`，或按其符号性和位宽调整后每位均为已知 1 | `updated=data`。四态读仍用 `caseEq(enable,1'b1)` 作选择条件 |
  | 非全掩码，二态读 | `updated=bitXor(saved,bitAnd(bitXor(data,saved),mask))`，三个中间值沿用完整读结果类型 |
  | 非全掩码，四态读 | 外层用 `caseEq(enable,1'b1)`，每位取 `mux(caseEq(mask[i],1'b1),data[i],saved[i])`，高到低拼接。掩码 X/Z 保持该位，选中数据为 Z 时保留 Z。辅助位为无符号平面四态，宽值用 `sliceStatic`，宽 1 直接取原操作数并单输入拼接 |

  变量、`assign` 转接的掩码、`'0`、`x`、`z`、`'x`、`'z`、未知值的大写形式及 `?` 均走非全掩码分支。

- **参数**　规范化时自动应用，成功展开至少一个读后写 `grhsim.simplify.latch-reads-normalized=true`，已有布尔真标记时跳过。
- **例子**　四态二位锁存器的 `read(q)` 和同目标的 `write(en,2'bz0,2'b1x)` → `mux(caseEq(en,1'b1),concat(mux(caseEq(1'b1,1'b1),1'bz,saved[1]),mux(caseEq(1'bx,1'b1),1'b0,saved[0])),saved)`。`en=1`、`saved=2'b01` 时读到 `2'bz1`。
- **代码位置**　`lib/transform/grhsim-simplify/normalize.cpp` · `aTrueMetadata`、`planTransparentLatchReads`、`isFullLatchMask`、`TransparentLatchRead::expand`、`TransparentLatchRead::bitType`、`TransparentLatchRead::slice`、`TransparentLatchRead::emit`、`normalizeGraph`。
- **相关代码**　`lib/dialect/grh/ops.cpp` · `LatchReadPortDefination::verify`；`lib/dialect/grhsim/ops.cpp` · `writerVerifier`、`writerTarget`。

### S-08 将反馈中的索引状态读分解为快照和选择

- **做什么**　将环内 `registerReadArrayPort(i0,…){regSymbol=s}` 改成无操作数的整状态快照 `registerReadPort(){regSymbol=s}` 及纯选择 `sliceArray(snapshot,i0,…)`，随后重算强连通分量。
- **何时适用**　透明读展开后的循环 SCC 内，`regSymbol` 指向寄存器，索引数为 1 至状态秩。原单结果的种类和域匹配声明的显式属性，宽度为总宽逐轴除以已索引轴长，形状为平面或后缀形状。成形索引按平面整数使用，GRH 校验可警告。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 整读及结果视图 | 快照使用声明总宽和形状，继承原读结果的种类、域及符号性。切片采用未索引的后缀形状，原结果为平面视图而形状不同时再经 `assign` 保留原类型 |
  | 任一轴索引有符号且宽度小于 `bit_width(轴长−1)+1` | 将最高位重复拼到原索引高侧，得到目标宽度、同域无符号的平面索引，使负值位模式至少为轴长。其余索引直接使用 |

- **例子**　`s` 的形状为 `[4,2]`，每叶两位，四位平面 `r=registerReadArrayPort(i){regSymbol=s}` 和两位有符号 `i=r[1:0]` 成环 → `snapshot=registerReadPort(){regSymbol=s}`、`row=sliceArray(snapshot,concat(i[1],i))`、`r=assign(row)`，其中 `row` 的形状为 `[2]`。
- **代码位置**　`lib/transform/grhsim-simplify/normalize.cpp` · `expandIndexedRead`、`normalizeGraph`、`cyclicComponents`。
- **相关代码**　`lib/dialect/grh/ops.cpp` · `RegisterReadArrayPortDefination::verifyInGraph`、`RegisterReadPortDefination::verifyInGraph`、`SliceArrayDefination::verifyInGraph`。

### S-09 沿位依赖拆开组合伪环

- **做什么**　为循环 SCC 内可投影的单结果正宽 Logic 建位区间依赖，传播切点并物化有用拆分。用片段直接表达实际依赖，重算 SCC 后再收缩仍存在的环。
- **何时适用**　切点表限 SCC 内可投影结果，映射两端都可投影时双向传播映射内侧切点至闭包。新增内部切点、存在不可达数组行、遇数组更新或无数据映射的静态移位型投影（含全符号位填充及 `mod(data,1)`），任一满足即将该 SCC 的 `SplitPlan::useful` 置为真，并物化全部已规划的投影。单片复用原操作，多片由原操作从高到低 `concat`，保留原结果身份与类型。新结果片段为同域无符号平面值，保留可用来源，等域用 `assign` 转接，跨域用单输入 `concat`。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `assign` 单输入等宽。`concat`、`arrayCreate` 的输入均为正宽 Logic，总宽等于结果宽度。`replicate` 单输入正宽且整除结果宽 | 片段直取源位区间。从高到低按 `concat` 输入顺序、`arrayCreate` 输入逆序布线，或重复映射源区间 |
  | 静态切片属性为非负 `sliceStart≤sliceEnd`，含两端长度等于结果宽。动态切片有两个操作数，偏移已知且在 `[0,输入宽−结果宽]`。静态数组读索引数不超过秩且每个坐标已知、非负、小于对应轴长。所选位段均须完整在输入范围 | 直接映射到静态源区间。数组从基值宽开始逐轴 `stride/=轴长`、`offset+=坐标×stride`，元素 0 在最低位 |
  | `shl`、`lShr`、`aShr` 恒定移位，恰两输入且数据和结果等宽。用有界常量解析取得移位量，位移取 `min(移位量,结果宽)` | 位移小于结果宽时布线，剩余位填零。有符号 `aShr` 且位移非零时，转接或复制最高位填充。可跨域转接 |
  | `div`、`mod` 恰有两个二态输入，数据无符号且与结果等宽，除数宽不大于结果宽。除数是无饱和 `constantIndex` 证明的单置位 `uint64_t` 值（可来自非负有符号类型） | 除以 `2^k` 映射为逻辑右移。求余保留低 `k` 位并填零高位。除数为 1 时分别全转接、全零 |
  | **待迁移**　`bitAnd`、`bitOr`、`bitXor`、`bitXnor` 取两输入，`bitNot` 取单输入，输入与结果为等宽 Logic | 每片做同一运算，对应位传播切点。独立分析须保留逐位映射边 |
  | **待迁移**　`mux(sel,t,f)` 三操作数，选择器一位，两支等于结果宽 | 两支按相同区间拆分，逐片复用原选择器及其域。独立分析须保留两臂及公共选择器边 |
  | **待迁移**　`sliceArray` 的索引为 1 至秩，基值宽是结果宽的正整数倍，逐前缀轴除轴长得结果宽，结果形状为后缀形状。例如至少一坐标未知或单轴越界，导致没有合法静态偏移 | 从每个可达行取同一位片，按高行至低行组成前缀形状数组，不可达行共享同片宽零值。保留原索引，必要时读取平面结果后转回结果形状。可达行从 0 起按 `旧行×轴长+下标` 更新，已知轴取有界常量，未知轴宽 `w<31` 时取 `[0,2^w−1]`，否则取 `[0,总行数−1]`，每步裁到 `[0,总行数)`，可保守包含单轴界外下标。独立分析须保留可达行和索引边 |
  | **待迁移**　`combArrayUpdate(base,enable0,indices0…,data0,…){indexCounts}` 的基值为有效成形 Logic，结果类型完全相同。分组恰与非空 `indexCounts` 匹配，每组从 0 个索引（整数组）到秩个索引。使能为无符号一位标量 Logic，索引为无符号正宽标量 Logic，基值二态时两者均须二态，数据须匹配选中后缀的完整类型 | 无饱和常量识别使能 0/1，跳过恒假或任一已知坐标越界的组。动态轴枚举 `[0,min(轴长,2^w))`（`w<63`）或整轴。每片从后向前收集覆盖组，最近静态无条件组取代基值并截去更早更新。其余按原序做 `mux(guard,payload,prior)`，`guard` 把使能与各动态轴 `eq(index,coordinate)` 以 `bitAnd` 逐项相与，四态沿用这些操作的语义。无选择则直接转接，即使所有组跳过仍可触发拆分。独立分析须按写序保留基值、数据、使能和索引边 |
  | **待迁移**　`add`、`sub`、`mul` 恰两正宽二态 Logic 输入。四态输入保留整值依赖，因为高位 X/Z 可影响低位 | 每输入映射低 `min(输入宽,结果宽)` 位。每结果片 `[lo,hi)` 用两输入的低 `min(hi,输入宽)` 位算 `hi` 位前缀。低段直接使用，其他切出 `[lo,hi−1]`。输入范围恰由若干既有片段覆盖时从高到低重拼。独立分析须保留前缀依赖和四态整值回退 |
  | **待迁移**　`shl`、`lShr`、`sliceDynamic` 的两输入均为正宽 Logic，偏移未获证。移位的数据和结果等宽同域，切片结果宽不大于数据宽。已知越界的切片偏移、未知偏移的 `aShr` 均跳过 | 偏移宽 `w<31` 时最大偏移 `M=min(数据宽,2^w−1)`，否则 `M=数据宽`。对结果 `[lo,hi)`，左移窗口 `[max(0,lo−M),hi)`，右移及动态切片窗口 `[lo,min(数据宽,hi+M))`。原偏移不变，移位在窗口比片段宽时再做静态切片，动态切片直接用片段宽作 `sliceWidth`。仅当数据也可投影时双向传播切点，整值端点也参与，新增点限宽度内侧。独立分析须保留可达窗口、切点和偏移依赖 |

  六个待迁移变体当前与静态投影共用 SCC 的切点和物化。片段可能增加运算，运行时收益取决于片段所在分区的激活情况，归分图。迁移前须以只读分析重现各变体的边，保留识别伪环和 S-10 收缩所需的最小物化。

- **参数**　随规范化启用。常量下标和偏移最多检查 16 层定义，穿透等宽单输入 Logic `assign`。按生产者的符号性和宽度调整字面值，按最终索引符号性解释。缺定义、缺字符串、解析失败、X/Z、有符号负值均未获证。有界版本将已知非负且有效位超过 64 位的常量饱和到 `UINT64_MAX`，无饱和版本要求可表达为 `uint64_t`。
- **例子**　`a=arrayCreate(x,h)` 的形状为 `[2]`、`x,h` 各两位，`low=sliceArray(a,1'b0)`、`h=bitNot(low)` → `p0=assign(x)`、`p1=assign(h)`、`low=assign(p0)`、`h=bitNot(low)`、`a=concat(p1,p0)`。原 `a` 的形状不变，`h` 只依赖 `x`。
- **代码位置**　`lib/transform/grhsim-simplify/normalize.cpp` · `arrayOffset`、`dynamicShiftPlan`、`possibleArrayRows`、`planArrayWrites`、`planProjection`、`planSplit`、`AddedCuts::add`、`Materializer::split`、`Materializer::view`、`Materializer::forward`、`Materializer::project`、`Materializer::update`、`Materializer::constant`、`Materializer::emit`、`ValueSources::copy`、`normalizeGraph`。
- **相关代码**　`lib/transform/constant_index.hpp` · `constantIndex`、`boundedConstantIndex`、`constantIndexImpl`；`lib/dialect/grh/ops.cpp` · `verifyCombArrayUpdate`、`CombArrayUpdateView`、`checkEntry`。

### S-10 将剩余组合环收缩为固定点

- **做什么**　每个剩余最大循环 SCC 收缩成一个引用私有子图的 `grhsim.fixedPoint(in0,…){bodyGraph=…}`，显式保留一组共同收敛的操作和出入边界。
- **何时适用**　透明读、索引读和位投影完成后的多节点 SCC 或自环。成员须为已注册的纯操作且无嵌套固定点。外部输入去重。结果被分量外使用、绑定图端口、登记为 FIRRTL 外部实例端口或有声明符号时，保留外图结果身份，其他结果只留子图。子图标记 `grhsim.simplify.fixed-point-body=true`，图符号以 `grhsim.simplify.fixedpoint.` 开头，端口按顺序命名 `in0…`、`out0…`，外图操作数和结果分别与其逐项同型，输入输出均可为空。操作和值保留来源位置，固定点汇总成员来源，私有值来源迁入子图。
  准备收缩失败时删除本次创建的私有图并回滚改动。成功提交后清理私有值、发布来源，按需写锁存读的已展开标志。
- **例子**　`x:u1` 为图输入，`u=bitXor(x,v)`、`v=bitNot(u)`、`y=assign(u)` 为外图输出 → 外图 `u=fixedPoint(x){bodyGraph=B}`、`y=assign(u)`，私有 `B` 内 `u'=bitXor(in0,v')`、`v'=bitNot(u')`，`out0` 绑定 `u'`。
- **代码位置**　`lib/transform/grhsim-simplify/normalize.cpp` · `cyclicComponents`、`externalValue`、`collectBoundary`、`fillBody`、`prepareContraction`、`FeedbackEdits::save`、`FeedbackEdits::rollback`、`normalizeGraph`、`ValueSources::copy`、`ValueSources::erase`、`ValueSources::publish`；`lib/transform/grhsim-simplify/eliminate.cpp` · `externalPortValues`。

## 折叠与共享 · `grhsim-simplify-fold`、`grhsim-simplify-share`

已导入的图在每轮化简中先执行删死和常量折叠，再共享等价运算。

### S-11 删除不可达定义

- **做什么**　从可观察的根标记活值和依赖，删除未标记的定义。范围可以是全图或已定序超节点的局部计划。
- **何时适用**　全图变体处理已导入的目标图。固定点、除 Pure、ReadState 外的运算及启用声明保护时的已声明运算是活运算根。活运算的全部操作数和结果保留。先删除，再折常量，折叠发生后再删一次。初次删除后仍有外图环时，折叠的拓扑检查报错。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 全图 `fold` 由活运算、端口、已声明值和可解析外部实例端口逆向标记 | 删除未标记的运算和值，按被删值的展示名清理 `grhsim.simplify.value-sources` |
  | `grhsim-partition-local` 在行投影后、缓存规划前逆序扫描。只考虑仍保留、有结果的纯运算和状态读。边界、锥可见值、输出及双向端口为发布根 | 按实际替身、局部表达式的条件、底数组和部件、改写后的选择等操作数标活。全部结果均未使用且未发布时将成员标为省略。固定点、无结果成员和副作用成员保留 |

- **参数**　`-require-dead-operation` 直接 pass 默认关，此时也可单独回收无定义、无使用且不保留的值。GRHSIM Python 驱动的 `optimization_loop` 每轮显式打开，此时两次扫描均须发现死运算才删除，Make 沿用驱动且无对应变量。局部删死默认 `-dead=1`，写和调用节点由 `-effect-nodes=1` 控制。
- **例子**　无声明、无使用的 `t = bitXor(a,b)` → 删除该运算及 `t`，保留输入端口 `a,b`。
- **代码位置**　`lib/transform/grhsim-simplify/eliminate.cpp` · `eliminateGraph`、`eliminateDeadCode`、`externalPortValues`、`pruneValueMetadata`；`lib/transform/grhsim-simplify/passes.cpp` · `makeSimplifyPass`、`SimplifyPass::run`；`lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::dropDead`、`published`、`removableLocally`；`lib/transform/grhsim-simplify/local-rules.hpp` · `localOperands`。
- **相关代码**　`lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`lowerWrites`。

### S-12 折叠常量和无符号零边界

纯操作 `grhsim.packedLogic` 的所有输入都为常量时，允许折叠共享输入，不要求有可删除的生产者。
例如多个打包操作共用一位零掩码，`Pack(1, 0)` 可以直接折叠为 `2'b11`。
折叠和生成代码使用相同的 `grhsim_packed::apply` 实现。

发布版私有二态 FIRRTL 模型仅在首次折叠时传入 `-gen-ingest-incremental-local`，补偿模块内提前共享的字面量。此时可用不受保护且不含 X/Z 的直接 `constant` 满足下面的单次使用条件，其他输入仍须可求值。例如 `a:u8 = 8'h03` 有两个用户，首轮的 `bitNot(a)` 仍可变成 `8'hfc`。全图共享之后，若相同表达式刚被暴露且没有可回收的输入，常规折叠保留该表达式。扁平重构后和分区前也沿用常规条件。

- **做什么**　按拓扑层求值，原地改成 `constant`，保留结果 ID、逻辑类型、`grhsim.simplify.source` 和 FIRRTL 来源。按结果宽度和符号性写 `constValue`，二态先将 X/Z 投影为零，已知值用十六进制，含未知位用二进制。死代码消除随后回收多余的输入常量。
- **何时适用**　初次删死代码后的无环外图。候选为符号未声明、至少一个操作数的单结果 Pure 运算，排除 `fixedPoint`、`sliceStatic/Dynamic` 和 `caseEq/Ne`、`wildcardEq/Ne`。所有输入及结果均为无形状 Logic，宽度至多 4096 位。通常每个输入须是可解析的直接常量或前序折叠结果。至少一个输入恰有一次使用，值不受 S-13 所列保护，且定义运算的符号未声明。受保护的结果可以原地折叠。
- **无符号零边界**　此特例允许另一个输入为变量，且无需回收生产者。两个输入须为二态标量 Logic，至少一个无符号，结果为一位二态标量。零操作数由 `constantZero` 识别，可经过至多 16 层 `assign`，各层保留位宽和符号性。设 `x` 为比较时按无符号解释的输入，则 `lt(x,0)`、`gt(0,x)` 得零，`ge(x,0)`、`le(0,x)` 得一。例中 `x` 是 97 位无符号输入，`zero` 是其他运算仍在使用的八位常量零。折叠 `ge(x,zero)` 后结果为 `1'h1`，即使运算总数不变也报告修改。两侧均为有符号时保留关系比较。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `add/sub/mul/div/mod`、`bitAnd/Or/Xor/Xnor`，结果不宽于最宽输入 | 按输入定宽求值 |
  | `bitNot`、`shl/lShr/aShr`，结果不宽于首输入 | 按首输入的宽度求值 |
  | `mux` 两臂等于结果宽度，或 `replicate` 有正整数 `rep` | 按选择或重复语义求值 |
  | `eq/ne/lt/le/gt/ge`、`logicAnd/Or/Not`、`reduceAnd/Or/Xor/Nand/Nor/Xnor`、`assign`、`concat` | 按对应语义求值 |

  常量解析排除空串和以 `"` 或 `$` 开头的文本，数字解析异常会报错。求值器必须返回结果。共享求值器的系统函数分支只识别 `grh.systemFunction` 的 `clog2`，导入后为 `grhsim.systemFunction`。有形状的 `arrayCreate` 结果或 `sliceArray` 基值受无形状条件约束。
- **例子**　各仅使用一次的临时常量 `a:u8 = 8'h03`、`b:u8 = 8'h04` 及 `out:u8 = add(a,b)` → `out:u8 = constant(8'h07)`，随后回收 `a,b`。
- **代码位置**　`lib/transform/grhsim-simplify/eliminate.cpp` · `eliminateGraph`、`foldConstants`、`topologicalLevels`、`literal`、`protectedValues`；`lib/transform/grhsim-simplify/local-rules.cpp` · `unsignedZeroComparison`、`constantZero`。
- **相关代码**　`lib/transform/const_fold.cpp` · `detail::evaluateLogicOperation`、`foldOperation`、`isFoldable`；`lib/transform/scalar-logic.hpp` · `scalarLogicLiteral`。

### S-13 共享等价单结果运算

- **做什么**　按表达式等价键复用已有定义。全图按拓扑层查重，局部计划还按守卫和效果区间限制复用。
- **何时适用**　全图变体处理已导入的无环外图。候选为符号未声明且定义允许 CSE 的单结果 Pure 或 ReadState 运算，排除 `fixedPoint`。`registerReadArrayPort` 的常量或动态下标读、宽读及其下游纯运算均参与全图共享。分图 P-04、P-06 可以按合法的事件需求将窄、固定下标数组读吸收到消费者或复制到同事件消费者。输入、输出、双向端口、已声明值、可解析的外部实例端口及 `fixedPoint` 的操作数均受保护。满足候选条件的受保护值可以充当代表，被取代的结果须未受保护。`share` 固定启用，GRHSIM 驱动每轮调用，Make 沿用驱动。
- **检测器身份**　单独按根值索引、代数、边沿及历史属性 `prevInit`、`prevInitFallback`、`sampleScope`、`historyUpdate` 判等。提交别名前也检查 CSE 后的根。同根同边沿的历史属性冲突，或检测器及其结果受声明或端口保护时，保留该组各自的直接输入。其余组取操作索引最小的检测器，合并有序去重的来源和已启用的 FIRRTL 溯源，重建 S-02 事件门并重连数据用途。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
| 全图 `share` 在同一拓扑层，以种类、有序代表操作数、完整结果类型及语义属性判等 | 等价 Pure 运算和 ReadState 运算重连到已登记代表中结果 ID 索引最小者，移除重复定义、值及图级值来源。`grhsim.simplify.source` 和 FIRRTL 来源不参与比较 |

  局部变体要求可移除的单结果运算，结果为 ≤64 位无形状二态。发布根在原位置用替身发布，其他结果登记规范别名并省略原成员。

  | 局部适用条件 | 结果 |
  | --- | --- |
  | 除已按 S-16 处理的复制外，同域且操作种类、结果位宽及符号、有序规范操作数、参数相同。范围为常量、复制、加减乘除余、位逻辑、三种移位、选择、拼接、重复、静态／动态／数组切片、普通／case／wildcard 相等族、关系比较、逻辑和归约 | 按键复用首个定义。常量须有可物化的 `constValue`，键取位型。静态切片取起点，重复取次数，数组索引随操作数入键 |

- **参数**　`-cse=1`、`-effect-nodes=1`。`-gen-track-provenance=1` 时，若省略的未发布结果有带定义的替身，将原操作来源挂到该定义。本节点常规路径发射该定义时将来源附到语句。该参数缺省为关，LogPerf Make 包装默认传 `1`。
- **例子**　已先登记临时值 `x = add(a,b)`，同层另有 `y = add(a,b)` → `out = bitXor(x,y)` 改接为 `out = bitXor(x,x)`，删除 `y` 的定义和值。同理，`a = registerReadArrayPort(i){regSymbol=q}`、`b = registerReadArrayPort(i){regSymbol=q}` 中 `i` 为同一个数组下标，`q` 为同一状态，结果同型时 `bitNot(a)` 与 `bitNot(b)` 也可共享。
- **代码位置**　`lib/transform/grhsim-simplify/eliminate.cpp` · `shareGraph`、`topologicalLevels`、`cseCandidate`、`expressionHash`、`equivalent`、`canonical`、`semanticAttribute`、`protectedValues`、`commitAliases`、`pruneValueMetadata`；`lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyMember`、`simplifyExpression`、`availableIn`、`published`、`sameNativeType`、`commonExpression`、`booleanResult`、`constantBits`、`commonValue`、`expressionRegion`。
- **相关代码**　`lib/core/op_definition.cpp` · `canCseOperation`；`lib/core/wolvrix.cpp` · `Graph::replaceAllUses`；`lib/transform/grhsim-partition/local.cpp` · `NodePlanner::planRegions`、`planMember`；`lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`lowerWrites`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::value`、`pure`。

## 表达式和读取 · `grhsim-simplify-cheapen`

已导入的图在每轮化简中运行本 pass，别名和读选择遍历要求外图无环。选择分发、逐字段比较和读选择按每个运算固定成本 1 比较，等成本允许改写，无逐规则开关。

二态 FIRRTL 生产模型传入 `-compact-sparse`。本轮发生改写且最大存活操作 ID 超过存活数两倍时，重排存活的值和操作为连续 ID，回收失效行及负载。调用方不得跨此边界缓存旧 ID。此处保留端口顺序，不替代最终按名称排序的 freeze。

<a id="s-71-将窄切片下推到多路选择的分支"></a>

### S-14 将取值下推到字段或运算实参

- **只读快照**　S-12、S-13、S-14 共用的拓扑分层先按操作并行取单结果的用户列表视图，多结果仍依次遍历每个结果。只在图不变期间使用视图，入队次序保持操作顺序及各自用户顺序。低前缀分析与后续恒等运算消除之间若无改写，可复用层序和保护位。前缀收窄、字段重写或零扩展改写都使层序失效；需要时先重新计算保护位，再做下一项分析。 对每个结果只区分未请求、部分宽和全宽请求。全宽用最大 `int32_t` 标记，部分宽才按请求的位数收窄。例如 5 位值收到 7 位和 3 位两个请求时仍保留 5 位。空替换表不提交，空字段计划不分配别名表；仅在需要重建含多个不同边沿的合并门时，才按原图顺序索引已有二元或门。

- **做什么**　只计算提取实际使用的位段或元素。全图改写 GRH，局部改写在原提取成员的位置记录替身或投影。
- **何时适用**　全图变体允许穿过等宽同域且可能改变符号和形状的 Logic `assign`。构造和字段均为二态 Logic，构造非空，各字段正宽且总宽与构造宽一致。拼接从末操作数低位计，数组构造按操作数顺序从低位计。原取值运算的符号未声明，结果为二态 Logic。静态位片须满足 `0 <= sliceStart <= base.width - result.width`，且 `sliceEnd = sliceStart + result.width - 1`。单叶数组到标量的 `assign` 仅用于非输出二态 Logic 数组，各轴长度均为 1，输入、结果同宽，结果无 shape。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 无环图中 `add/sub/mul/bitAnd/bitOr/bitXor/bitXnor` 的两个数据输入、`bitNot` 的输入或 `shl(x,s)` 的 `x` 和结果均为二态 Logic 标量。结果宽 N > 1，未受 S-13 保护，所有用户的最大低位需求 W 满足 0 < W < N | `narrowPrefixes` 单遍逆拓扑传递需求。合法静态切片需要最高位加一位，已选模运算的数据及同域等宽标量 `assign` 传递 W，二态标量 `concat` 从末项向前扣除已占低位，夹到各项宽度范围。其他用途（含移位量）要求全宽。正向改写时复用同宽窄结果，受影响的视图同步输入宽度之和，保留低位偏移。若有比 W 窄的有符号数据输入则跳过。其余数据输入宽于 W 或等宽有符号时取无符号低 W 位，`s` 原样保留。原运算改为无符号 W 位，保留来源。同型完整切片变为 `assign`，局部切片偏移不变。例 `add(concat(0,a64),concat(0,b64))[63:0]` 化为 `add(a64,b64)`，同时读取 `[31:0]` 与 `[63:32]` 时共享该结果。 |
  | 单叶数组到标量 `assign` 只有一个用户，且数组不是输出 | 作为偏移 0 的整叶投影，穿过等宽视图后复用二态标量或布局中的单字段。若结果类型不同则保留标量复制。数组选择仍须满足独占 `mux` 的条件。 |
  | 单叶数组到标量 `assign` 有多个用户，数组不是输出或保留声明，且没有受保护值 | 仅当数组的全部用户都是未声明、未保护、无 shape 的二态标量 `assign` 或零下标 `sliceArray`，且底层视图解析为二态标量或 `assemblyLayouts` 的字段切片时，才在同一扫描中折叠全部用户并退休包装。底层为 `mux` 或存在数组消费者时保留共享包装。 |
  | `sliceStatic` 的整个范围落在 `concat` 或 `arrayCreate` 的单字段内 | 从该字段相对偏移切片 |
  | `sliceArray` 自 `concat` 或 `arrayCreate` 静态取值，索引数不超过原基值秩，各轴为可解析的标量 Logic 常量，至多 4096 位，二态投影后须无未知位、可转 `uint64_t` 且严格小于轴长 | 从原基值位宽起，每轴步长除以轴长并累加 `index × stride`，末级步长须等于结果宽度，整段须落在单字段内。原地改写时清除两项旧下标证明 |
  | 等宽同域视图后的 `sliceStatic` 或常量 `sliceArray`，底层与结果均为二态标量 Logic，范围合法且无自引用 | 可直接取顶层输入。未定位构造字段时，保留覆盖整个底层 `mux` 的视图和多用户视图的 `sliceStatic`。其余整宽按类型转接或复制，部分宽度改为 `sliceStatic`，静态位切片遇标量字面量直接取位。共享视图的部分数组投影先让 S-17 合并下标，下一轮利用剩余常量下标事实继续折叠。 |
  | 常量 `sliceArray` 或单叶数组到标量 `assign` 从独占二态数组 `mux` 取标量，双臂与选择结果形状及位宽相同 | 保留条件并改写为标量选择。两臂均须解析为无 shape 的二态 Logic 标量、字段或常量位段。任一臂仍为数组时保留原选择与投影。常量及切片均计入新增成本。清除旧下标属性并回收死下标。 |
  | `sliceStatic` 直接读取仅供它使用的宽二态 `mux`，结果严格更窄。宽结果未保护且定义未声明，宽结果和窄结果无 shape，双臂为与宽结果等宽的二态标量 Logic | 改写成原条件的窄 `mux`。每臂可经视图定位同一范围的字段，已删代表值回退为原臂切片。字段偏移为零且类型与结果相同可直接使用，否则新建切片 |

  单字段的定义不能是原取值，且取用宽度须小于底层构造宽度，或取用的字段须不同于原基值。取整字段且结果未保护、完整类型相同时转接，否则原地保留结果并改成 `assign`。随后从旧基值及各下标回收已死构造、等宽同域 Logic `assign` 和常量，逐项确认定义未声明、仍与候选匹配、值仍存在且未保护、无使用，递归检查被删定义的操作数，按被删值的展示名清理 `grhsim.simplify.value-sources`。

  窄选择提交时重新确认宽选择及独占关系，新增切片与常量总数至多为 `1 + 可删臂定义数`。可删臂未保护、定义未声明、仅供旧宽选择，且新双臂和条件均无需它，同一个旧值只计一次。删旧宽选择及可删臂。分图后仍须满足 F54 P1/P2 的可见性和激活。

  局部变体要求中间值未发布，图中的唯一用户为同节点同域的提取。提取结果为无形状二态，尚无替身或自定义表达式。

  | 局部适用条件 | 结果 |
  | --- | --- |
  | 可移除的单结果 `sliceStatic`，源为 >64 位无形状二态，源定义有局部事实且未省略、无替身或自定义表达式、未改为布尔式。范围满足 `0 ≤ low < 源宽`、`结果宽 ≤ 源宽 − low`，源运算的实参是可用的无形状二态值 | 拼接在一个输入覆盖全段时改取相对位段。按位非先切再取反。按位与／或／异或／同或及选择只下推零起点的切片，避免复制移位。除拼接外，每个数据实参须覆盖全段，选择条件只作类型和可用性检查。投影取原实参的规范值 |
  | 保留的 `sliceArray` 读取同域中先定义的一维 `arrayCreate`，仅一个索引，若在守卫内还需同一效果区间。先取规范索引的局部常量事实，缺失时取直接定义原索引的常量（索引为 ≤64 位无形状二态，定义可在他节点）。索引按无符号位型解释，须小于构造实参数 | 取选中实参的规范值，保留原读取结果位置，记录替身及声明宽度 `expressionWidth`，省略原构造成员 |

- **参数**　`-gen-track-provenance` 启用时，窄选择合并被删定义的详细 FIRRTL 来源，新切片继承该来源。局部宽切片用 `-wide-slices=1`，数组构造读取用 `-aggregates=1`，局部写和调用节点用 `-effect-nodes=1`。
- **例子**　`a:u16 = concat(aHi:u8,aLo:u8)` 仅供 `m:u16 = mux(c:u1,a,b:u16)`，`m` 仅供 `out:u8 = sliceStatic(m,0,7)` → `loB:u8 = sliceStatic(b,0,7)`、`out = mux(c,aLo,loB)`，删除原宽选择和构造 `a`。
- **代码位置**　`lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`rewriteAssemblies`、`assemblyLayouts`、`bitsView`、`throughViews`、`extractionOffset`、`fieldSlice`、`exclusivelyUsed`、`protectedValues`、`literal`、`canonical`、`setExtraction`、`setCopy`、`commitAliases`、`assemblyKind`、`pruneValueMetadata`；`lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyExpression`、`planWideSlice`、`simplifyArrayCreateRead`、`published`、`availableIn`、`fact`、`constantBits`；`lib/transform/grhsim-simplify/local-rules.hpp` · `saveLocalExpression`。
- **相关代码**　`lib/transform/grhsim-partition/local.cpp` · `NodePlanner::planAggregateRead`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`。

<a id="s-72-将拼接或数组比较拆成逐字段比较"></a>

### S-15 按字段比较复合值

- **做什么**　将同种构造的整体比较改为同种逐字段比较，跳过代表值相同的字段对。等类 `eq/caseEq/wildcardEq` 用 `bitAnd` 串联各字段结果，不等类 `ne/caseNe/wildcardNe` 用 `bitOr`。剩 0 对时改成等类真 `1'h1` 或不等类假 `1'h0`，剩 1 对时直接比较。保留原结果，删除两侧构造。
- **何时适用**　比较运算符号未声明，结果为一位二态。两侧值不同但完整类型相同，未保护、定义未声明且专供该比较。初筛可穿过 S-14 的等宽视图，提交时直接查当前输入的布局。两侧同为 `concat` 或同为 `arrayCreate`，等数量且至少两字段，布局与 S-14 相同。对应字段的代表值仍存活且完整类型相同、无 shape。剩 `k` 对时新增 `max(0, 2k-2)` 个运算，由两侧构造支付，须至多为 2。分图后仍须满足 F54 P1/P2。
- **参数**　`-gen-track-provenance` 启用时，将两侧构造的详细来源并入原结果运算，新增运算继承该来源。
- **例子**　专供 `out = eq(concat(ah:u8,al:u8),concat(bh:u8,bl:u8))` 的两处未声明构造 → `out = bitAnd(eq(al,bl),eq(ah,bh))`。
- **代码位置**　`lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`rewriteAssemblies`、`assemblyLayouts`、`throughViews`、`exclusivelyUsed`、`protectedValues`、`canonical`。

### S-16 消除等价复制和恒等运算

对二态标量编码的四态值，`Mask(Pack(A, B))` 直接取 B。
若 P 为 2W 位，`Pack(P[W-1:0], Mask(P))` 可复用 P，要求两个来源在别名消除后相同。
替换值与结果的类型必须一致。`Select` 和 `SelectX` 遇到常量条件 00 或 11
分别取假臂或真臂。仅无 Z 的 `SelectX` 可在两臂相同时直接取任一臂。
例如条件 X、两臂 Z 时，`Select` 仍应返回 X。

- **私有移位网络**　检查一个形状为 `[S+1]` 的二态无符号拼接，2 ≤ S ≤ 12，每行宽度为 W，4 ≤ W ≤ 4096。它只能供 `sliceArray(rows, S)` 读取最后一行，数组和读结果未保护。第 0 行从低位起逐一切取完整的 W 位标量 x。每个后续行由 W 个私有的一位 `mux(c, t, f)` 构成，三个操作数依次为条件、真臂和假臂。整行的条件均为同一无符号 S 位距离 d 的第 k 位，各行恰使用一次 0 至 S−1 的每个 k。假臂为上一行同位置的位，真臂为上一行沿同一方向逻辑移位 2^k 位后的对应位，要求 2^k < W。所有移入位都是同一位 b，允许直接重复或取自 `mux(b, 全一, 全零)` 的完整连续切片。所有操作数都须为二态，除数组外各值为无符号标量，行内结果不可保护、复用为另一行定义或在网络之外使用。

  数组读下标必须是已知的二态无符号标量常量。每个数据、距离和移入位的静态切片只能有一个结果，首尾下标相同，且无其他语义属性。数组读取只允许读分析标注，拼接和选择器无语义属性。见 `plainBitSlice` 和 `scalarWord`。

  同方向的定填充值移位可相加。令 M 为 b 重复 W 次，替换结果为 `((x ^ M) << d) ^ M`，右移时改用逻辑右移。d ≥ W 时结果为 M，已知 b 为 0 则仅需一次移位。例如 W=5，按 2、4、1 顺序右移，`x=5'b10110`、`d=3`、`b=1` 时得到 `5'b11110`。见 `lib/transform/grhsim-simplify/eliminate.cpp` 的 `shiftNetwork`、`shiftFill`、`packShiftNetworks`。

- **并行一位掩码归约**　对 4～64 位未保护的二态无符号标量 `concat`，按高位在前的顺序检查全部一位输入。每位均须为同构的二元 `bitOr` 树，叶为 `bitAnd(e, x[i])` 或统一交换两操作数。每个叶列的 `e` 为同一一位值，`x` 与拼接结果同型，`x[i]` 为首尾下标均为 i 的静态切片，i 从最高位到 0，序列完整。每个与、或结果都仅有一次使用、未保护，输入输出都是同型二态无符号一位标量。树深含叶至多 64，除切片下标外，拼接、与、或和切片均无语义属性。保留树形，将每列的与改成 `mux(e, x, 0)`，三个操作数依次为使能、数据和同宽零。原拼接改为整字按位或。允许多个使能同时有效，其他用户仍可读取原切片，按存活性回收无用定义。例 `y = concat(t[3], t[2], t[1], t[0])`，其中 `t[i] = (a & x[i]) | (b & z[i])`，改为 `y = mux(a, x, 4'h0) | mux(b, z, 4'h0)`，a 和 b 同为 1 时得到 `x | z`。见 `lib/transform/grhsim-simplify/eliminate.cpp` 的 `collectMaskedWords`、`packMaskedWords`。

- **位模式归约**　对 4～64 个二态单比特拼接的与、或及其反相归约，沿静态切片、拼接、等宽视图和取反追踪原始位。每个源字生成掩码和期望值。例如 `reduceAnd(concat(x[7], ~x[4], x[2], x[0]))` 化为 `(x & 8'h95) == 8'h85`。与归约检查全一，或归约检查并反转全零匹配，NAND 和 NOR 再取反。每个源字至多 64 位，源字至多 4 个，平均每个源字至少 2 个拼接位。遇到同一位要求互相矛盾时保留原式。见 `lib/transform/grhsim-simplify/eliminate.cpp` 的 `matchPatternBit`、`packReductions`。

- **一位选择器**　`mux(c, t, f)` 依次为条件、真臂、假臂。三者和结果均为同型二态无符号一位标量，结果未保护且运算无语义属性时，`f` 为已知零或 `c` 可改为 `bitAnd(c, t)`；`t` 为已知一或 `c` 可改为 `bitOr(c, f)`。例如 `mux(c, data, c)` 在假分支上 `c` 必为零，不要求 `data` 为常量。

- 二态无符号标量 `x` 前接一个或多个已知二态零且结果也是无符号二态标量时，将拼接改为按结果宽度零扩展的赋值。例如 `concat(2'b00, 1'b0, x[4:0])` 改成 `assign(x)`，保留 8 位结果。

- **做什么**　证明结果等于已有值后转接使用并去掉冗余步骤。公开目标可通过改接生产者保留身份，等价的扁平存储可直接转发。
- **何时适用**　在 S-14 和 S-15 后按拓扑层查找。全图转接要求符号未声明的单结果 Pure 运算，排除 `fixedPoint`，结果未受 S-13 的保护。替代值须与结果种类、位宽、符号、逻辑域及 shape 一致。操作数匹配用当前代表值。涉及数字常量时用 S-12 的直接字面量解析，宽度至多 4096 位，二态 X/Z 投影为零。
- **时钟和复位复制**　检测器沿无形状、二态、1 位 Logic 单输入 `assign` 追到根，遇端口停止，拒绝循环。例 `b=assign(a)`、`a=assign(clk)` 在历史兼容时使 `edgeDetect(b)` 改读 `clk`。移除无读者且不受保护的复制链和旧 OR 门，清理已删值的来源和活动注记。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `assign(x)`、单输入 `concat(x)`、`replicate(x,rep=1)` | 取 `x` |
  | `mux(c,a,b)` 双臂代表值相同，或 `c` 的代表值为直接定义且解析后全已知的标量 Logic 常量 | 先试同臂，否则按条件 OR 归约取真臂或假臂 |
  | `sliceStatic` 从零起且源代表值与结果等宽，或源代表值由 `concat` 定义且非负偏移与一个等宽整字段对齐 | 优先取源，否则取该字段代表值，两态和四态均可。后者自拼接末操作数向前扫描，越过起点即停。此处按 `sliceStart` 和结果宽度匹配 |
  | 单操作数、输入一位的 `reduceAnd/Or/Xor`，或两操作数的代表值相同的 `bitAnd/Or`、共同代表值为一位的 `logicAnd/Or` | 取共同输入。结果及原操作数须为二态标量 Logic |
  | 二态标量 Logic 二元运算中，`bitOr/bitXor/add` 另一端为零，`mul` 另一端转 `uint64_t` 等于 1，`bitAnd` 另一端全一且至少与变量等宽，或一位变量的 `logicOr` 另一端为零、`logicAnd` 另一端为已知非零 | 取变量，可交换操作数。右端为零的 `sub/shl/lShr/aShr` 只取左端 |
  | 二态标量 Logic 二元运算 `mul/bitAnd` 有零操作数，或 `bitOr` 有完整类型等于结果的全一操作数 | 取已有吸收常量 |
  | 转接后剩下的未声明 `assign(t)` 写入已声明且非输入的同型目标。源未保护，生产者有单结果、允许 CSE、效果为 Pure 或 ReadState，种类排除 `assign` | 把生产结果接到目标，重连对 `t` 的所有使用。同源有多个合格目标时按图序选首个，删除复制与临时值，清理已有值来源 |
  | `grhsim-partition-local` 中可移除的单结果 `assign(x)`，源与结果同宽同符号且同为 ≤64 位无形状二态。无守卫表，或规范源无本节点定义、在本节点的定义无守卫、定义与复制同守卫 | 直接取规范源。发布根在原位置取替身值，其余登记别名并省略复制成员 |
  | `grhsim-partition-shape` 处理普通 `assign`，两侧发射存储形状（含分图选定的形状）均非空且彼此不同，总位宽与叶位宽分别相同 | 直接转发同一个扁平叶数组。形状相同沿普通赋值，其他形状转换由分图选择搬运形态 |

  幂等匹配优先于常量匹配。先试右侧常量，同一侧先试单位元再试吸收元，右侧没有候选才换边。外层完整类型检查拒绝所选候选时停止。切片别名分支直接读取整数 `sliceStart`，缺失或类型不符时报错。
- **参数**　`-gen-track-provenance` 启用时，移动生产者也合并复制运算的详细 FIRRTL 来源。局部同型复制消除用 `-cse=1`，写和调用节点用 `-effect-nodes=1`，被省略复制的详细来源按 S-13 的局部替身路径登记。形态规划的布局转发无独立开关。
- **例子**　`t:u8 = add(a:u8,8'h00)`、`out:u8 = bitXor(t,b:u8)` → `out = bitXor(a,b)`，删除 `t`。
- **代码位置**　`lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`cheaperOperand`、`removeNamedCopies`、`literal`、`zero`、`one`、`allOnes`、`topologicalLevels`、`protectedValues`、`canonical`、`compress`、`commitAliases`、`pruneValueMetadata`；`lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyExpression`、`availableIn`、`published`、`sameNativeType`；`lib/transform/grhsim-simplify/shape-rules.hpp` · `sameFlatArrayLayout`。
- **相关代码**　`lib/core/op_definition.cpp` · `canCseOperation`；`lib/core/wolvrix.cpp` · `Graph::sameValueType`、`Graph::replaceResult`、`Graph::replaceAllUses`、`detail::mergeFirrtlProvenance`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`。

<a id="s-73-将数组读取结果的多路选择移到下标"></a>

### S-17 用逐轴下标证明化简数组读

- **做什么**　从 `sliceArray(base,index...)` 的基值形状或 `registerReadArrayPort(index...,regSymbol=state)` 的状态形状取得轴界。先用逐轴证明将同源数组读的选择移到变化轴，随后为保留和新建的读记录静态下标与界内证明。
- **何时适用**　轴长为正，下标是正位宽二态标量 Logic。普通数组读按无符号位模式取下标，界为轴长。直接状态读的有符号下标在宽度至多 64 位时界为 `min(轴长, 2^(width-1))`。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 共享解析沿至多 15 层单输入等宽 Logic `assign` 查常量，共检查至多 16 个定义 | 按常量生产值的符号定宽，再按最终索引符号解释。遇 X/Z、有符号负值或解析失败返回无结果，超过 64 个有效位时返回 `uint64_t` 最大值。有数值即以严格小于界裁定，界外不继续分析 |
  | 共享解析无结果，宽度至多 64 位。无符号类型的最大位模式严格小于界 | 记录动态界内证明 |
  | 共享解析无结果，宽度至多 64 位，其余情形走位事实 | 可置位掩码严格小于界才给出界内证明，与已知置位掩码相同时还给出唯一静态下标。二态常量先投影 X/Z。共享解析因有符号负值失败时，普通数组读可继续以无符号位模式证明界内，直接状态读的收紧边界排除符号位为 1 的模式 |
  | 逆拓扑找到同源读的 mux 树，所有不同 ID 的下标能逐轴证明唯一界内，恰一轴有不同数值 | 用原条件构建对应的下标 mux 树。用一次读替代根运算，保留根结果。新读沿用首叶的其他轴，并删去其余成员。启用详细 FIRRTL 来源时，下标 mux 继承对应原 mux 的来源，原根合并其余被删成员的来源 |

  位事实从深度 16 开始，递归减一，共享 128 次合格值访问。无法分析时可置位取位宽内全一，已知置位取零。支持 `constant/assign/concat/sliceStatic/bitNot/bitAnd/bitOr/bitXor/bitXnor/mux`。扩宽 `assign` 的输入和结果符号须相同，拼接总宽须匹配且移位偏移在 0～63。静态切片的源至多 64 位、切片偏移在 0～63。逐位非结果不宽于输入，二元逐位结果不宽于最宽输入，两端均有符号才符号扩展。mux 双臂须与结果等宽，可置位取并集，已知置位取交集。

  读选择的根递归深度预算为 12，逐层减一，入节点时剩余深度须为正且已加入成员少于 64。成员后序加入，祖先返回时仍可追加。mux 为一位二态标量条件、二态结果，双臂各异且与条件不同，类型与结果相同，均未保护、定义未声明且专供父 mux。各叶读须同一种类、同一基值或状态及相同下标数。与首叶逐轴比较，ID 不同时须为同型无符号二态标量，且两者均有唯一界内证明。直接状态读的 mux 条件须为输入或 `literal` 可识别的常量，避免增加状态顺序前驱。每条旧叶读成本 1，至少抵消一次新读成本 1。分图后还须保持 F54 P1/P2 及 P4 的状态读顺序。

  `grhsim.simplify.read.constant-indices` 逐轴记录有证明的下标，未知为 `-1`。`grhsim.simplify.read.in-bounds` 逐轴记录界内为 `1`、未证明为 `0`。两表长度等于下标数，无任何证明时清除两属性。后续用这些事实折叠地址或省略范围检查。
- **参数**　`-gen-track-provenance` 控制详细 FIRRTL 来源。深度、成员预算和成本为上述固定值。
- **例子**　`v0 = sliceArray(A:logic<16,[2]>,1'b0)` 和 `v1 = sliceArray(A,1'b1)` 仅供 `out:u8 = mux(s:u1,v1,v0)` → `i = mux(s,1'b1,1'b0)`、`out = sliceArray(A,i)`，下标恒在界内，记录 `[-1]`、`[1]`。
- **代码位置**　`lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`topologicalLevels`、`collectArrayMux`、`rewriteArrayMuxes`、`exclusivelyUsed`、`protectedValues`、`annotateReadAccesses`、`readAxes`、`readIndex`、`indexBits`、`scalarIndex`、`literal`、`indexMask`。
- **相关代码**　`lib/transform/constant_index.hpp` · `boundedConstantIndex`、`constantIndexImpl`；`lib/transform/grhsim-simplify/shape-rules.cpp` · `appendReadIndexes`；`lib/transform/grhsim-emit/shape.cpp` · `readAddress`、`Lowering::pure`、`Lowering::projectedRead`。

## 状态和写口 · `grhsim-simplify-state`

每轮依次改写写口、化简声明、标记写组。七个状态布尔开关只接受 `0/1`，直接 pass 默认均为 `1`。GRHSIM Python 驱动省略，Make 无逐项变量。

### S-18 用写条件去掉冗余写入

- **做什么**　复用现有写使能，或从数据选择中显式提取更新条件。证明某写不改变状态时删除该写。
- **何时适用**　写口运算符号未声明。轮首值匹配从目标相同的 `registerReadPort` 开始，可经连续同域等宽 Logic `assign`。按目标与 `writerOrder` 查看所有前序写，涵盖不同事件门。忽略已计划删除或使能获证全零的写，剩零条，或仅一条且前后使能为无形状一位二态值、其中一侧直接由另一侧的 `logicNot` 或 `bitNot` 定义，才可使用轮首值证明。标量写指 `registerWritePort` 或 `registerWriteMaskPort`，数据为无形状 Logic，目标 shape 缺失或为空。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | R-06a，单个无掩码标量寄存器写，数据与使能为二态。数据树展开至多 64 个同型二态 mux，选择端均为一位二态，至少一个叶子为本声明的直接整读 | 自读叶返回“保持”，其他叶返回“写入”。逐层选择两臂的有效条件，两臂均有效时按原选择保留数据优先级，只有一臂含更新时直接取该臂的数据。最终使能为旧使能与有效条件之交。全保持时置使能和数据为零。只改写端口，保留共享原值 |
  | 标量写回轮首值且通过前序写检查，或标量掩码获证全零 | 删除写口。全零掩码可独立判定 |
  | 六种规范写口中，写数据直接来自 `mux`，选择端为同一个一位二态无形状使能，真臂与 mux 结果完整类型相同 | 保留原使能并直接写真臂 |
  | 标量写数据直接来自 `mux`，选择端和写使能均为一位二态无形状 Logic，更新臂与 mux 结果同型。保持臂为轮首值且通过前序写检查 | 假臂保持时先匹配，须旧使能获证全一或 mux 仅供本写且可删。真臂保持时两项都须成立。假臂保持直接取选择端，真臂保持取 `logicNot`。新条件与旧使能不同且后者并非恒一时用 `bitAnd` 相与，数据改为更新臂 |

  变体按表中次序尝试。全零、全一证明用直接定义的至多 4096 位无形状 Logic 数字常量，按二态规则投影 X/Z，再要求无未知位并检查位模式。写改接后，mux 结果无使用、其定义和结果符号未声明、结果未接图端口或可解析的外部实例端口时回收该定义和值，清理有符号名的值来源。
- **参数**　`-identity=1` 启用恒等写删除，`-self-hold=1` 启用其余变体。`-gen-track-provenance` 启用时，新运算和改写后的写口合并写口与 mux 的详细来源。
- **嵌套示例**　`(f,e,rst?0:clear?0:en?d:q)` 改为 `(f,e & (rst | clear | en),rst?0:clear?0:d)`，`(f,1,stall?q:d)` 改为 `(f,!stall,d)`。三项依次是事件、使能和写数据，`q` 是目标寄存器的轮首读。实现见 `nestedHold` 和 `extractHold`。
- **例子**　对共同事件门 `f`、选择端 `c:u1`、同型更新值 `u`、目标 `q` 的轮首读 `r`，首写 `registerWritePort(f,1'b1,mux(c,u,r); q,0)` → `registerWritePort(f,c,u; q,0)`，操作数依次为事件门、写使能、数据。
- **代码位置**　`lib/transform/grhsim-simplify/eliminate.cpp` · `optimizeStateWrites`、`rewriteHolds`、`planHold`、`currentState`、`throughViews`、`bitsView`、`binaryBit`、`complementary`、`literal`、`zero`、`allOnes`、`addWriteExpression`、`externalPortValues`、`removableMux`、`pruneValueMetadata`。
- **相关代码**　`lib/dialect/grhsim/ops.cpp` · `isWriter`、`writerDataOperandIndex`。

### S-19 归并有序同门标量写

- **做什么**　逐条累计同状态、同门的兼容写，结果保留在最后成功折入的写口，沿用其目标、掩码和 `writerOrder`，合并来源并删除其前的写。`grhsim.simplify.source` 合并后排序去重，详细 FIRRTL 来源按开关合并。遵守 F54 P3 的后写优先、P4 的轮首读和 P5 的可观察轮次。
- **何时适用**　按目标及 `writerOrder` 排序后，至少两条实际存在、未声明符号的标量寄存器写连续成段。标量及全零、全一证明见 S-18。已删写的位置中断成段。同段各写与段首事件门 ID、数据完整类型一致，使能为无形状一位二态 Logic。掩码相同可为无掩码、二态掩码或可证全一掩码。掩码不同时各自须缺失或全一。S-26 标记 `grhsim.simplify.state.keep-guards` 的单叶多写表保留独立使能，避免把有整读的回流与复位合为无条件写。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 后写使能恒零 | 跳过该次更新，保留累计使能和数据 |
  | 轮数保护生效，累计和后写数据 ID 不同，累计使能未证恒零且两使能非直接互补 | 结束当前归并。后写使能恒零的分支优先 |
  | 使能同值、后写恒一或累计恒零 | 使用后写使能及数据 |
  | **待迁移**　其余不同使能，两个均未证恒零且后写未证恒一 | 取使能并集。数据 ID 同则沿用原值，否则用 `mux(后写使能,后写数据,累计数据)`。每折入一条写口至多新增一个运算 |

  并集先用已有的恒一累计使能。在两使能直接互补时，改查一位二态无形状恒一值，优先查排序后尚存写口的使能，再按图序查常量结果，缓存首次查询的有无和结果。仍无并集则可用已有的同操作数 `bitOr` 或 `logicOr`，顺序任意，结果须为一位二态无形状，多个取最小值 ID 索引。无并集且数据 ID 相同时新建 `bitOr`，数据 ID 不同时在该写口停止并从该口继续。直接互补且实际采用查到的恒一值才计入互斥合并。启用详细来源时，新增运算记录后写及它之前一条写口的来源。

  轮数保护见 S-20。非事件驱动的无条件 `initial` 系统任务也保护本规则。
- **参数**　`-coalesce=1`。
- **例子**　`registerWritePort(f,a,d; q,0)`、`registerWritePort(f,b,d; q,1)` → `registerWritePort(f,bitOr(a,b),d; q,1)`。两写同门 `f`、同数据 `d`，`a,b` 为不同二态一位使能且无已有并集。
- **代码位置**　`lib/transform/grhsim-simplify/eliminate.cpp` · `optimizeStateWrites`、`coalesceWriters`、`compatibleMask`、`binaryBit`、`literal`、`zero`、`allOnes`、`existingEnableUnion`、`complementary`、`addWriteExpression`、`isAlwaysEnabled`；`lib/transform/grhsim-simplify/passes.cpp` · `optimizeState`、`roundProtection`、`isUnconditionalInitialTask`。
- **待迁移**　不同使能归并待迁移至分图。额外 OR 或 mux 与省掉的写在不同条件下运行，收益取决于各自所在分区的激活情况。同一趟归并的覆盖分支消费累计使能和数据，后续声明化简消费改后的写数据和转移签名，下一轮还可能消除或共享新增 OR、mux。迁移须保留有序归并决策和各处消费结果。

### S-20 删除无需保存的状态

- **与活动通知的关系**　S-20 只根据逻辑读写和可观察性判断状态是否保留。P-25 和 E-19 在分区完成后决定通知字节的归属及合并方式。即使多个发布者分组写入不同字节，原状态的读者、写者和初值均不变。

- 启用不变状态优化时，先删除未保护声明上使能恒为二态零的写口。寄存器写的第 0 项为事件、第 1 项为使能，锁存器写的第 0 项为使能，其余索引、数据和掩码不影响判定。仍有读者时保留初值语义，符合下述不变状态条件时可继续折叠读口。

- **做什么**　无观察者的状态直接删除。能证明恒定的状态以初值替代各读口后删除。两种形式均删除声明及全部剩余写口。
- **级联清理**　S-20、S-21 将被删写口的全部操作数加入工作队列。沿定义逆向回收未声明且不属于固定点的 Pure 运算、寄存器读和锁存读。每个结果都须没有用户、未声明且不被端口或外部映射保护。一起删除结果值并按展示名裁剪 `grhsim.simplify.value-sources` 和 `f54.value-activities`。例如末级写消失后，若其数据仅由 `not(read(q))` 提供，依次回收反相和读口，下一趟即可删除无人读取的 `q`。
- **收敛**　单次 state 最多执行 16 趟数组拆分与死读清理、写口优化、声明优化。每趟重算轮数保护，拆分清理和声明优化都无改动时停止。入口和出口各计一次规模，命中数跨趟累计，写组在末尾标注。全部独立开关关闭时直接返回。
- **何时适用**　写口改写后收集状态引用。声明、写口或读口的运算符号已声明，或读结果直接供给 `fixedPoint`，均保护该状态。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 寄存器或锁存器无读口，显式 InitSpec 无 `random` 标记、`Random` 或 `Readmem`。轮数保护生效时还须无剩余写口 | 删除状态 |
  | 时间零残余 X 初始化使用 `grhsim.initialXMask` 和 `grhsim.initialXShadow` 关联同类型声明。启用 `-unread-pairs=1` 和 `-unread=1`，引用一对一，两侧都满足上一行且无受保护符号 | 同时删除两侧。每对有独立的随机流。仅一侧无读者时保留两侧 |
  | 未开启 `-gen-bindings` 的无形状二态一位锁存器，唯一写口 `latchWritePort(!ck,D,1)` 依次给出使能、数据和全掩码。读口 `L` 仅经 `ck & mux(!ck,D,L)` 或 `ck & L` 供普通上升沿检测器使用。允许 `ck` 为另一层同构门，逐层回溯至图输入。各层使能限纯运算、常量和同根上升沿寄存器。使能源寄存器的每个写口须包含同根上升沿，附加上升沿只允许导入时标注的异步复位或已证明的常量复位，不接受异域、锁存反馈或外部输入 | 从叶向根折叠。两层使能 `a,b` 下的写口 `write(posedge(g2),en,x)` 变为 `write(posedge(ck),en & a & b,x)`，三个操作数依次为触发、使能、写数据。信号公开、读者不匹配或检测器兼作初始复位时保留原电路。多沿写口要求其余上升沿对应的复位有效时原使能为零，或同一触发下最高优先级的整状态写口必定覆盖为常量。后者保持复位优先级，数据使能合取门控条件，复位写保留复位通路 |
  | 无形状 Logic 寄存器，宽度至多 4096，读口全为结果无形状的 `registerReadPort`，有效 InitSpec 恰一个 `Constant`，每个写口都能证明保持初值 | 读口原地改成 `constant`，保留结果 ID，移除 `regSymbol`，删除状态。读口、写口均可为空 |

  保持初值证明仅接受标量普通或带掩码寄存器写。写使能为已知零，或数据与初值精确相等时通过，精确比较区分 X/Z。掩码写也可用已知全零掩码通过，或在数据、初值及掩码均已知时证明覆盖位相等。操作数常量须由无形状 Logic 的直接 `constant` 定义并带 `constValue`。按声明类型解析初值和操作数，二态投影 X/Z。未明示的标量初值默认二态零、四态 X，含 X/Z 的初值格式化为二进制，其余用十六进制。

  启用 `-coalesce` 或 `-unread` 时检查轮数保护。任一未标记 `grhsim.stateless=true` 的非事件驱动 DPI 调用、非事件驱动且未证明为无条件 `initial` 的系统任务，或非 Pure 系统函数均触发保护。存在带结果的 DPI 调用（包括无状态调用）且边沿检测输入的定义链可追到 DPI 调用时也触发。轮数保护约束删除无人读状态及 S-19 的写口归并。非事件驱动且 `procKind=initial` 的系统任务，条件用 S-18 的字面量解析获证已知非零时，仅保护 S-19。
- **参数**　`-unread=1`、`-invariant=1`，先试删除无人读状态。`-unread-pairs` 默认关闭。发布入口只在无回门、快照、波形及调试重建的残余 X 模式开启。统计 `unread-pairs` 以对为单位，`unread` 包含每对的两项声明。
- **例子**　`q` 初值 `8'hA5`，仅有 `registerWriteMaskPort(f,en,8'h15,8'h0f; q,0)`，其中 `f` 为事件门、`en` 为写使能，低四位经掩码写后仍为 `4'h5`。`registerReadPort(; regSymbol=q)` → `constant(8'hA5)`，删除声明及写。
- **代码位置**　`lib/transform/grhsim-simplify/state-declarations.cpp` · `collectStates`、`protectedState`、`literalBits`、`constantBits`、`preservesInitialValue`、`optimizeStateDeclarations`、`eraseState`；`lib/transform/grhsim-simplify/passes.cpp` · `optimizeState`、`roundProtection`、`isUnconditionalInitialTask`；`lib/transform/grhsim-simplify/eliminate.cpp` · `isAlwaysEnabled`、`foldClockGates`。
- **相关代码**　`lib/dialect/grh/builders.cpp` · `explicitStateInitSpec`、`stateInitSpec`。

### S-26 拆分纯定址寄存器数组并清理死读口

- **做什么**　把满足静态寻址条件的 `registerDecl` 数组拆成按行优先顺序命名的标量寄存器，按原写口顺序将整数组、部分轴和单叶写投影到各叶。先删除无外部观察且无消费者的寄存器与锁存器读口，使同轮 S-20 能删除拆分后无人读取的叶。
- **何时适用**　Logic 寄存器数组各轴为正，1～64 叶，每叶 1～4096 位。初值为一次覆盖全部叶的常量或填充，不带随机种子。保留受保护声明、固定点依赖、动态下标状态口、RAM 和锁存器。
- **二态单叶**　整读和整写不限制下游用户或写表达式，各轴寻址只接受常量零。写数据与掩码分别解出唯一叶，符号不同时插入 `assign`。解开同宽视图、单项构造、常量和单用户选择，共享选择及其他未解开的数组经等宽 `assign` 取唯一叶。整读且写口多于一个时，在新声明标记 `grhsim.simplify.state.keep-guards`，保留 S-19 之前的写使能。整读的零下标标量投影直接读取新寄存器，其他用户经等宽 `assign` 恢复原形状。例如 `b[1,1] ← mux(c,a[1,1],d)` 可写成 `b$0 ← mux(c,a$0,d[0,0])`，其中 `c` 是选择条件，`a` 是另一状态，`d` 是数组输入。
- **单叶有序更新**　非输出、非双向且只有一个用户的 `combArrayUpdate`，各更新项启用条件均为二态、所有下标可证明为零、数据均为同符号标量时，按原序逐项选择。首操作数为旧数组，其后每组依次为使能、各轴下标与新数据。例如 `update(q,e0,0,x,e1,0,y)` 取唯一叶得到 `mux(e1,y,mux(e0,x,q$0))`，两次同时使能时后写优先。动态下标保留原更新。
- **多叶**　保留动态更新、无法静态分解的数据或掩码、外部观察的整读。静态越界读置零，越界写删除。整读可直接接常量投影。同形状 `assign` 或 `mux` 回流的每个中间值只能通往本状态的整写数据或掩码，所有写口的数据及掩码中参与分解的数组选择合计至多四个，按运算去重。例如 `write(fire,en,mux(c,16'ha51b,read(q)))` 将事件、使能和数据依次传给写口，`q` 有两个字节，叶 0 的真臂是 `8'h1b`。若同一选择还供外部切片使用，保留整个数组。按用户清零顺序回收旧数据锥与读口，最后删除声明。
- **提取与顺序**　行优先叶 `i` 使用初值及数组常量位区间 `[(i+1)*leafWidth-1 : i*leafWidth]`。多叶静态聚合源提取至多递归 8 层。单叶写入已有等叶宽的无形状标量时直接复用其值，无需展开标量生产者。常量叶按字面量复用，非恒定打包数据按 `(值,叶)` 复用静态切片，`arrayCreate` 直接取子项，`mux` 逐叶投影。各新声明、读口、写口、合成常量及辅助切片继承源位置和 `grhsim.simplify.source`；开启 FIRRTL 溯源时同时保留 provenance。输出统计含 `split-arrays` 和 `split-array-leaves`。
- **参数**　`-split-arrays=1` 默认开启，`-split-arrays=0` 关闭此规则，其他状态规则仍按原设置执行。
- **例子**　`RegInit(VecInit(8'h12, 8'hA5))` 的常量下标写与读 → 两个标量寄存器，初值分别为 `8'h12`、`8'hA5`；若第二叶无读口，下一步由 S-20 删除第二叶及其写锥。
- **代码位置**　`lib/transform/grhsim-simplify/state-declarations.cpp` · `splitStateArrays`、`copyableAggregateValue`、`StaticAggregate`、`removeDeadStateReadPorts`、`rewriteState`；`lib/transform/grhsim-simplify/passes.cpp` · `optimizeState`、`stateCounters`。
- **相关代码**　`lib/transform/constant_index.hpp` · `boundedConstantIndex`、`boundedSimulationConstantIndex`。

### S-21 共享转移等价的寄存器

- **做什么**　完整逻辑类型、格式化初值及有序写序列相同的标量寄存器共用较早保留的声明。改接重复状态读口的 `regSymbol`，删除重复声明和写口。
- **转移比较**　同一寄存器的同型标量普通读在签名哈希及精确比较中共用首个读结果的 ID。只在比较时替换 ID。上游合并后，下一趟可识别分别使用两个读口的等价下游状态。
- **何时适用**　沿用 S-20 恒定寄存器的符号和固定点保护、声明、读口及初值条件。状态未命中 S-20 的任一删除变体，写口改写后至少有一条写。以哈希索引此前保留的声明，再精确比较完整类型、格式化初值和写序列。序列按 `writerOrder` 排序，序号仅决定顺序，逐条比较写口种类及全部操作数的规范 ID（事件门、使能、数据，以及适用的索引、掩码）。
- **参数**　`-duplicate=1`。关闭 `-invariant` 后，能证明保持初值的状态也可参与共享。
- **例子**　两个同型寄存器 `q0,q1` 初值均为 `8'h00`，分别仅有 `registerWritePort(f,en,d; q0,0)` 和 `registerWritePort(f,en,d; q1,4)`，同用事件门 `f`、使能 `en` 和非恒定数据 `d`。图序先保留 `q0`，`q1` 的读口改指 `q0`，删除 `q1` 及其写口。
- **代码位置**　`lib/transform/grhsim-simplify/state-declarations.cpp` · `collectStates`、`protectedState`、`literalBits`、`transitionHash`、`sameTransition`、`optimizeStateDeclarations`、`eraseState`。

### S-22 标注同门同使能的候选写组

- **物理打包**　可选 `-pack-narrow=1` 在标组前按相同事件和使能分组。仅处理无符号、二态、常量初值、宽度至多 8 位的单写标量，沿用符号及固定点保护，有调试绑定时跳过。每组至少四项、总宽至多 64 位。例中四个 8 位数据按高至低拼成 `{d3,d2,d1,d0}`，新写口的三个操作数为触发脉冲、使能及拼接结果，读口 0 改读低 8 位。可选 `-bitplanes=1`（默认 0）进一步对无形状二态单比特标量状态按事件门、写口结构与跨岛消费者签名做至多 64 位的结构化位平面转置，并在图元数据中保留逻辑状态反向投影表，确保 `dumpState`、回门与波形输出保持原逻辑状态视图。

- **做什么**　为同一事件门和使能的剩余写打候选组标签，供分图定序、复制限制和共享守卫规划使用。
- **何时适用**　写口及声明化简后，六种规范写口可按 `(fire ValueId, enable ValueId)` 跨状态和写种类分组，锁存器的 fire 键为空。至少两成员时，按首成员图序从 1 编号，写 `grhsim.simplify.state.write-group`。开关关或成员落单时移除已有整数注记。实际合组还受容量、`writerOrder`、轮首读、依赖、终止调用边界和 F54 的同组事件门约束。定序据此选候选组，含已标注写口的节点不能接收复制，同组同使能的相邻写可共享守卫。
- **参数**　`-groups=1`。
- **例子**　`registerWritePort(f,en,d0; q,0)` 与 `registerWriteArrayPort(f,en,i,d1; A,0)` 取得同一组号。同使能的 `latchWritePort(en,d2,m; L,0)` 使用空事件门键，单独出现时无组号。
- **代码位置**　`lib/transform/grhsim-simplify/passes.cpp` · `annotateWriteGroups`、`optimizeState`、`SimplifyPass::run`。
- **相关代码**　`lib/dialect/grhsim/ops.cpp` · `isWriter`；`lib/transform/grhsim-partition/order.cpp` · `groupWrites`、`optimizeOrderedGraph`；`lib/transform/grhsim-partition/duplicate.cpp` · `canReceive`；`lib/transform/grhsim-partition/shape.cpp` · `writeGroupId`、`planGuardedWrites`。
- **待迁移**　候选标注待迁移至分图。标签改动参与化简循环的收敛判断，组数和成员数进入逐轮统计。迁移要保留收敛判断和统计，并保持最终标签。

## 超节点局部化简 · 由 `grhsim-partition-local` 调用

在已定序的 Compute 超节点生成局部计划，含固定点的节点跳过，组合节点成员须可移除，写和调用节点由 `-effect-nodes=1` 控制。在 `-widths`、`-cse`、`-dead`、`-selects`、`-loads`、`-known-bits`、`-wide-slices`、`-aggregates` 中至少开启一项才扫描。每项缺省为 `1`。先建立守卫、效果区间及状态版本，再按原成员序交错应用规则。同守卫成员共域，无守卫的组合成员共域，其他无守卫成员由不可移除成员分隔效果区间。随后行投影、删死和缓存规划。已在上文登记的局部变体见 S-11、S-13、S-14 和 S-16。直接 pass 的局部布尔参数以 `-key=0/1` 指定，GRHSIM Python 驱动和 Make 沿用默认值。

<a id="超节点局部化简--由-grhsim-partition-local-调用"></a>

### S-23 由静态位事实省去求值或掩码

- **跨箱常量**　两层事件模式的 Compute 消费者可从箱外引入 `constant`，以及经最多 16 层 `assign(src) → dst` 的常量。每一步都须是 1～4,096 位无形状二态 Logic。按常量声明的符号和宽度定宽，X/Z 压零。再逐步按源符号扩展或截断，下一步用新源的符号。例中有符号 4 位 `4'hf` 转无符号 8 位再转 16 位，得到 `16'h00ff`。引入全部已知位、有效位数和不超过 64 位的数值，供位推导、S-24 和一维数组构造读使用。解码保留值除外。外部事实没有箱内成员位置，不能参与局部切片或嵌套选择的定义查找。
- **做什么**　在成员扫描中传播有效位宽上界和已知零、一位。优先用整值常量或等价值代替运算，也可用上界证明省去结果掩码。C++ 转换和清理由发射表的标量映射处理。
- **何时适用**　可移除的运算只有一个无形状二态结果。已省略的别名提前退出。已知位分析支持结果及普通运算的所有操作数各 ≤4,096 位且有操作数，原常量和已有替身单独提供事实。原常量的 X/Z 在位分析中压为零。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 常量、替身、复制、与／或／异或／同或、按位非、静态切片、拼接、选择 | 提供已知位。复制按源符号位扩展，按位非要求结果宽 ≤ 源宽。选择条件未知时保留两臂共有的已知零、一位 |
  | 动态移位或动态切片且移位量完全已知 | 左移以源宽与结果宽的最大值为上界，其余以源宽为上界。有符号算术右移越界复制符号位，其余越界补零 |
  | 布尔与／或／非、与／或归约及其取反，或比较 | 用已知位推出真值。相等族遇同规范值判相等，遇相反已知位判不等，两端完全已知且无相反位判相等。关系比较仅两端完全已知才求值，双有符号时用有符号比较。异或／同或归约只给未知布尔位 |
  | 非常量且无替身，各位已知且最高置一位的零基位置加一 ≤64 | 物化为带显式宽度的无符号十六进制常量。全零的有效位数为 0 |
  | 上一变体未物化且已有位事实，候选替身与结果同宽同符号 | 选择的条件有已知置一位或全部为零时取所选臂。与／或可各试两端，另一端完全已知且可能强制修改的位已分别为零／一，异或的另一端须恒零。常量按结果宽调整，仅两输入皆有符号时符号扩展。替身在原位置赋值或发布，后续可删去无用成员 |
  | 结果 ≤64 位，已有替身、布尔式、普通选择、状态读或常量 | 上界分别为替身的界、比较／逻辑／归约及布尔式的 1 位、改写后两臂界的较大者、状态读的声明宽度、常量的实际有效位数 |
  | 结果 ≤64 位，静态切片或拼接、重复的可推导情形 | 无重叠切片界为 0。其余用 ≤64 位无形状二态源的界减切片起点并下限截到零，负起点的零源仍取零。拼接各输入须为同类标量，从低端累加各段声明宽度，取非零段的最高有效位。重复取末次偏移加源界，非正次数或零源取 0 |
  | 结果及首操作数为 ≤64 位无形状二态，复制、逻辑右移、动态切片、算术右移或左移 | 复制、逻辑右移、动态切片及非负算术右移沿用源界，可能为负且增宽的复制或可能为负的算术右移无上界证明。左移零源或局部常量移位量 ≥ 源宽与结果宽最大值时取 0，其余已知移位量加到源界，未知量无上界证明 |
  | 结果及两操作数均为 ≤64 位无形状二态，与／或／异或、加、乘、除余 | 与取较小界，或／异或取较大界。加取较大界加 1，任一界为 0 时取较大界。乘取两界之和，任一界为 0 时取 0。除余取左界。双有符号时，可能为负的操作数视为界未知，除余任一端可能为负即界未知 |
  | 基础界超过声明宽度，有已知位事实且无替身或自定义表达式，运算为与／或／异或，两输入均为 ≤64 位无形状二态且至少一端无符号 | 在结果及两输入宽度的最大值下数前导已知零，补证表达式上界 |
  | ≤64 位结果的表达式上界不超过声明宽度 | 记录 `expressionWidth` 后，发布 ≤64 位无形状逻辑存储时只做目标类型转换。普通 `concat` 经拼接汇编路径发布，该路径不传标记 |

- **参数**　`-known-bits=1` 控制已知位分析，`-widths=1` 控制补证及记录供发射用的 `expressionWidth`。基础位宽推导仍给后续成员提供事实。写和调用节点用 `-effect-nodes=1`。
- **例子**　`v=concat(4'h0,x:UInt<4>)`，`bitAnd(v,8'h0f)` → `v`。另一个 7 位结果 `add(a:UInt<6>,b:UInt<6>)` 由上界 7 证明只需 `std::uint8_t` 转换，省去 `& 0x7fULL`。
- **代码位置**　`lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyExpression`、`expressionWidth`、`knownExpressionWidth`、`width`、`knownResult`、`knownIdentity`、`bits`、`supportsKnownBits`、`constantBits`、`boundedWidth`、`booleanResult`；`lib/transform/grhsim-simplify/local-bits.hpp` · `KnownBits::constant`、`complete`、`truth`、`resize`、`slice`、`localConstantBits`、`localBitwise`。
- **相关代码**　`lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`publish`、`makeOperation`、`addAssembly`、`literal`。

### S-24 用条件化简选择臂

- **相同优先选择臂**　在启用选择和局部死值消除且关闭来源跟踪时，`LocalRules::foldPriorityRun` 逆序检查同一区域内 4–64 项 `mux(c, K, previous)`。各 `c` 为可在末项求值的单比特二态控制，`K` 是相同的无符号原生宽度常量，`previous` 是同型回退值。遇到持久、可见、保留或多用户的中间结果即停止。例：四次优先置 3 等价于 `mux(c3|c2|c1|c0, 3, base)`。局部操作数保留控制及回退值，优先级不同的常量不能跨越。

- **常量来源**　两层事件模式也使用 S-23 引入的跨箱事实。例中 `mux(c,one,x)` 的 `one` 来自另一箱的 1 位常量 1，`x` 是 1 位变量，结果为 `(c!=0) | x`。常量条件本身不建谓词缓存。
- **做什么**　利用重复条件排除嵌套选择中的不可达臂。对布尔结果，再用常量臂把选择缩成条件或布尔式。
- **何时适用**　`mux(c,t,f)` 是可移除成员，单结果为 ≤64 位无形状二态，尚无值替身或自定义表达式。先检查内层，再应用常量臂形式。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 外层一臂在事实表中有同域内层 `mux` 定义，规范条件相同且内层无替身或自定义表达式。外层原臂和内层对应可达臂同宽同符号、各为 ≤64 位无形状二态，选中的值在外层可用 | 分别改写两臂，普通内层选择沿用已改写的对应臂，布尔化内层取原对应臂 |
  | 结果宽 1 位，条件与当前两臂为 ≤64 位无形状二态，两臂的有效界各 ≤1 位，常量来自局部事实表。令 `p=(c!=0)` | 两臂为 `(1,0)` 或 `(0,1)` 时分别取 `p` 或 `!p`。真臂为 1 或 0 时分别取 `p \| f` 或 `!p & f`，假臂为 1 或 0 时分别取 `!p \| t` 或 `p & t`。相同常量臂仍走到此处时取真臂常量形式 |

- **参数**　`-selects=1`、`-effect-nodes=1`。默认开启的 `-known-bits` 可先折叠同值常量臂或已知条件。
- **例子**　同域的 `mux(c,mux(c,a,b),d)` → `mux(c,a,d)`，`c` 为 1 位，三种数据均为无符号 8 位。
- **代码位置**　`lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyExpression`、`planSelect`、`fact`、`sameRegion`、`availableIn`、`sameNativeType`、`width`。
- **相关代码**　`lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`predicate`。

## 形态规划中的化简 · 由 `grhsim-partition-shape` 调用

形态扫描在已定分图上应用 S-25 的范围简化及 S-16 的扁平布局转发。

### S-25 按静态范围化简地址和位操作

- **做什么**　用已知索引、位宽或位段位置判定取值范围，折叠常量地址项、省去可证多余的检查，或在位段完全越界时直接取零。
- **何时适用**　形态规划进入普通地址、移位或切片分支，按操作形态取静态范围信息。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `sliceArray`、带索引的状态读以及局部直读和行投影。行投影依序拼接原行读与消费者的索引属性。常量下标缺项取 `-1`，界内证明缺项按未证明。轴上界 `limit` 通常为轴长，有符号 `registerReadArrayPort` 的索引宽 `w` 为 1～63 位时取 `min(轴长, 2^(w-1))`，比较用私有无符号位型 | `0 ≤ c < limit` 的常量下标乘后续轴长之积并计入常数偏移，跳过本轴动态项和检查。其余保留动态项，仅 `readInBoundsAttr` 恰为 1 时省检查。步长为 1 省乘法，常数偏移为 0 省加法，空偏移为 `0`。有符号状态数组读的边界语义见 [E-13](emit-rules.md#e-13-扁平数组读取构造和组合更新) |
  | 普通 `shl/lShr/aShr/sliceDynamic`。省检查的判据为 `shiftWidth < 32 && (1ULL << shiftWidth) <= width`。左移的 `width` 为源与结果的最大宽度，其余为源宽，均以位计。移位量按无符号位型 | 直接移位，仍转换并发布结果。条件不成立时保留 `shift < width` 检查，越界的有符号 `aShr` 由源符号决定全 1 或全 0，其余取 0 |
  | 普通 `sliceStatic` 无优先应用的局部替身或投影，`sliceStart ≥ 源宽` 或 `sliceStart ≤ -结果宽` | 无形状位串发布 `0`，有元素形状时发布目标私有类型的 `{}` |

- **参数**　无独立开关，使用已有属性与位宽。
- **例子**　`lShr(x:UInt<32>,s:UInt<5>)` → 直接右移。若 `s:UInt<6>`，保留 `s < 32`，越界取 0。
- **代码位置**　`lib/transform/grhsim-simplify/shape-rules.cpp` · `appendReadIndexes`；`lib/transform/grhsim-simplify/shape-rules.hpp` · `foldReadAddress`、`shiftAlwaysInRange`、`sliceHasNoOverlap`。
- **相关代码**　`lib/transform/grhsim-emit/shape.cpp` · `readAddress`、`Lowering::pure`、`projectedRead`。

## Pass 清单

`lib/transform/pass_factory.cpp` 的 `makePass` 将 8 个 `grhsim-simplify-*` pass 交给 `lib/transform/grhsim-simplify/passes.cpp` 的 `makeSimplifyPass`，由 `SimplifyPass::run` 选图执行。除投影与导入，各化简 pass 均要求 `grhsim.simplify.imported=true`。化简统计由 `grhsim-stats` 的 `-part=simplify` 选择。下表同时列出化简阶段运行的分图准备和分图阶段的局部化简入口。

| Pass | 入口 | 日程与行为 | 规则 |
| --- | --- | --- | --- |
| `grhsim-simplify-two-state-map` | `lib/transform/grhsim-simplify/two-state-map.cpp` · `projectTwoState` | 按入口选择在导入前投影逻辑域。 | S-01 |
| `grhsim-simplify-import` | `lib/transform/grhsim-simplify/import.cpp` · `importGraph` | 建立声明、初值、写口、调用、事件门和来源注记。已导入时直接返回。 | S-02～S-06 |
| `grhsim-simplify-normalize` | `lib/transform/grhsim-simplify/normalize.cpp` · `normalizeGraph` | 依次展开透明读、分离环内索引状态读、拆解位依赖、收缩残余组合环。 | S-07～S-10 |
| `grhsim-simplify-fold` | `lib/transform/grhsim-simplify/eliminate.cpp` · `eliminateGraph` | 删除不可达代码、折叠常量，有折叠时再清死代码。 | S-11、S-12 |
| `grhsim-simplify-share` | `lib/transform/grhsim-simplify/eliminate.cpp` · `shareGraph` | 逐拓扑层共享等价单结果运算。 | S-13 的全图共享 |
| `grhsim-simplify-cheapen` | `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph` | 化简构造与提取、转接恒等式与公开副本、改写数组读取并标注下标事实。 | S-14～S-17 |
| `grhsim-simplify-state` | `lib/transform/grhsim-simplify/passes.cpp` · `optimizeState`；`lib/transform/grhsim-simplify/eliminate.cpp` · `optimizeStateWrites`；`lib/transform/grhsim-simplify/state-declarations.cpp` · `optimizeStateDeclarations` | 先按 S-26 拆分纯定址数组，再化简写口和声明、标记写组，记录改写计数与前后的状态数及写口数。 | S-26、S-18～S-22 |
| `grhsim-partition-decode` | `lib/transform/grhsim-partition/decode.cpp` · `annotateDecodeFamilies` | 化简迭代结束后标记解码族。 | [P-01](partition-rules.md#p-01-准备解码候选并建立初始组合节点) |
| `grhsim-simplify-verify` | `lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph`；`lib/transform/grhsim-simplify/passes.cpp` · `SimplifyPass::run`、`writeCheckpoint` | 按表末清单校验，全部通过且指定路径时保存含来源位置的检查点。 | — |
| `grhsim-stats`（`-part=simplify`） | `lib/transform/grhsim-simplify/passes.cpp` · `makeSimplifyStatsPass`、`SimplifyPass::run`、`writeStats` | 汇总运算、固定点、构造和读取改写及状态统计。 | — |
| `grhsim-partition-local` | `lib/transform/grhsim-partition/local.cpp` · `buildLocalPlan` | 在已定序节点内执行局部化简，供读写和缓存规划使用。 | S-13、S-14、S-16、S-23、S-24 交错应用，收尾时 S-11 |
| `grhsim-partition-shape` | `lib/transform/grhsim-simplify/shape-rules.cpp` · `appendReadIndexes`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`Lowering::projectedRead` | 在形态扫描中调用化简规则并落实到计划。 | S-16 的布局转发、S-25 的范围化简 |

`scripts/grhsim/simplify.py` 的 `run_simplify` 和 `optimization_loop` 按 `fold → share → cheapen → state` 循环，最多 16 轮。全轮无改动时以 `fixed-point` 结束。若第 16 轮仍有改动则记录 `round-limit`，末次 state 有改动时追加一次带 `-require-dead-operation` 的 fold（迭代编号 17）。驱动采集规范化后和每轮 state 后的统计及各 pass 的改动结果。开启详细 FIRRTL 来源时，也在其余改动的 pass 之后采集来源统计。计时 `simplify/timing.json` 使用 `wolvrix.grhsim.simplify-timing.v1`，计时和来源中的各 pass 标签采用注册名，统计探针与最终统计均用 `grhsim-stats/simplify`。迭代后依次执行 `grhsim-partition-decode`、`grhsim-simplify-verify` 和 `grhsim-stats -part=simplify`。F55 §3.1 的目标是运行至无规则可用。

## 开关清单

单条改写参数随所属规则登记。本节保留作用于整个化简过程、检查点与报告的入口。库路径以 `wolvrix/` 为根，脚本和 Makefile 路径以仓库根为根。

化简统计写到 `simplify/model.json`，版本为 `grhsim-simplify-stats-v1`。

`-balance-mux` 和 `-mode` 分别用于 canonical 和 wordmatch pass。发布入口默认不调用这两个 pass。

| 入口及参数 | 默认 | 行为 | 代码位置 |
| --- | --- | --- | --- |
| `-gen-wordmatch-debug` | 关 | 设为 1 时输出匹配诊断，不启用匹配。 | `lib/transform/grhsim-simplify/wordmatch.cpp` |
| `-gen-bitplane-stats` | 关 | 配合 `-bitplanes=1` 时设为 1 输出位平面转置筛选与分组诊断。 | `lib/transform/grhsim-simplify/bitplane-transpose.cpp` |
| `-gen-p8-local-reduce`、`-gen-p8-local-reduce-min` | 1、4 | 局部归约开关与最小扇入。0 关闭归约；扇入低于 2 或解析失败时回退到 4。 | `lib/transform/grhsim-simplify/local-rules.cpp` |
| `-gen-p8-shannon-exit` | 1 | 0 关闭 Shannon 提前退出改写。 | `lib/transform/grhsim-simplify/local-rules.cpp` |
| `-gen-p8-shannon-min-cost`、`-gen-p8-shannon-cold-cost`、`-gen-p8-shannon-mask-cost`、`-gen-p8-shannon-shared-cost`、`-gen-p8-shannon-two-min` | 40、32、40、40、20 | 分别控制普通、冷谓词、掩码、共享及双侧分支的代价门槛。低于 4 或解析失败时回退到各自默认值。 | `lib/transform/grhsim-simplify/local-rules.cpp` |
| `-balance-mux` | 0 | 仅 canonical 首轮使用；只认 0、1。 | `lib/transform/grhsim-simplify/passes.cpp`、`lib/transform/grhsim-simplify/canonical.cpp` |
| `-mode` | `off` | 按参数顺序应用预设与单项设置，参数无效则报错。仅设单项不会开启匹配；先给预设，再给单项可覆盖预设。 | `lib/transform/grhsim-simplify/passes.cpp`、`lib/transform/grhsim-simplify/wordmatch.cpp` |
| `-sharing`、`-concat-reduce`、`-prefix-factor`、`-and-lift`、`-cube-min`、`-boundary-safe` | 依预设 | 按列顺序，`region` 为 region、0、0、1、1、0；`safe` 为 region、0、0、1、0、1；`legacy` 为 global、1、1、1、1、0。前缀提取依赖拼接归约。 | `lib/transform/grhsim-simplify/passes.cpp` |
| `-h1`、`-h23`、`-max-overrides` | 1、1、3 | H1 识别选择器回写自身；H2/H3 对加、减、按位或、异或要求能提取增量的零值条件。覆盖深度上限 4，不允许绕过增量证明。其余参数见[开关汇总](README.md#开关汇总)。 | `lib/transform/grhsim-simplify/canonical.cpp` |
| `-top=NAME`，`--top`，`GRHSIM_PIPELINE_TOP` | pass 与 Make 空。化简 `run` 自动识别，`checkpoint-test` 必填。 | 优先显式名，其次图模式已选图、设计顶层。只有一个图时回退到该图。Make 非空时转发。 | `lib/transform/grhsim-simplify/passes.cpp` · `SimplifyPass::selectGraphs`、`makeSimplifyPass`；`scripts/grhsim/simplify.py` · `main`、`read_input`、`run_simplify`；`scripts/grhsim/simplify.mk` · `run_grhsim_simplify` |
| `-threads=N`，`--threads`，`GRHSIM_PIPELINE_THREADS`，`--flatten-threads`，`XS_FIRRTL_FLATTEN_THREADS`，`LOGPERF_THREADS` | 直接 pass 为 1，GRHSIM 驱动和 Make 为 4，LogPerf 包装为 16。香山 Make 变量空，`--flatten-threads` 省略或为 0 时，`event-staged` 用 4。 | 正整数传给 `-threads`，控制 `parallelFor` 的规划、测量与校验并行度。 | `lib/transform/grhsim-simplify/passes.cpp` · `makeSimplifyPass`；`include/transform/grhsim-simplify/simplify.hpp` · `parallelFor`；`scripts/grhsim/simplify.py` · `main`、`run_simplify`；`scripts/grhsim/emit.py` · `main`；`scripts/wolvrix_xs_grhsim.py` · `run_event_staged`；`scripts/grhsim/simplify.mk` · `GRHSIM_RUN_SIMPLIFY`；`scripts/grhsim/emit.mk` · `GRHSIM_RUN_EMIT`、`GRHSIM_EVENT_ENTRY_FLAGS`；`scripts/grhsim/logperf.mk` · `_logperf_generate`；`Makefile` · `xs_firrtl_grhsim` |
| `--input`，`GRHSIM_PIPELINE_INPUT`，`--sources-manifest` | 独立 `run` 必须指定输入，两个可选变量和选项缺省为空。 | 选择 SV、FIRRTL、扁平 GRH JSON 或香山混合 FIRRTL/SV 清单。香山的 `--resume-from-flat-grh` 默认关，开启时从扁平 GRH JSON 进入化简，略过 XMR 解析及层级展开。 | `scripts/grhsim/simplify.py` · `main`、`read_input`、`run_simplify`；`scripts/grhsim/simplify.mk` · `run_grhsim_simplify`；`scripts/wolvrix_xs_grhsim.py` · `parse_args`、`run_event_staged` |
| `--dut-dir`，`GRHSIM_HDLBITS_DUTS`，`--inputs` | 批量 `hdlbits` 和 `firrtl` 子命令各须提供对应参数。Make 的 HDLBits 目录为 `$(REPO_ROOT)/testcase/hdlbits/dut`。 | HDLBits 选 `dut_*.v`，顶层为 `top_module`。FIRRTL 逐输入选图。 Make 分别写入工作目录的 `hdlbits/` 和 `firrtl/`。对应日志为 `run-grhsim-simplify-hdlbits.log` 和 `test-grhsim-simplify-firrtl.log`。 | `scripts/grhsim/simplify.py` · `main`、`run_suite`；`scripts/grhsim/simplify.mk` · `run_grhsim_simplify_hdlbits` |
| `GRHSIM_BUILD_JOBS` | 8。 | 控制化简、分图、发射工具及参考程序构建的并行度。 | `scripts/grhsim/simplify.mk`、`scripts/grhsim/partition.mk`、`scripts/grhsim/emit.mk`、`scripts/grhsim/reference.mk` |
| `--output`，`GRHSIM_SIMPLIFY_WORK`，`GRHSIM_SIMPLIFY_OUTPUT`，`--checkpoint-dir` | 独立 `run` 的输出必填。Make 为 `$(GRHSIM_SIMPLIFY_WORK)/simplify`，`GRHSIM_SIMPLIFY_WORK` 为 `$(REPO_ROOT)/ptmp/firrtl-ingest/F54/rounds/R01`。香山目录缺省为最终 GRH JSON 同级的 `event-staged/`。 | 指定报告、计时、日志和检查点根目录，`GRHSIM_SIMPLIFY_WORK` 同时用于临时和批量产物路径。 | `scripts/grhsim/simplify.py` · `main`、`run_simplify`；`scripts/grhsim/simplify.mk` · `GRHSIM_RUN_SIMPLIFY`、`run_grhsim_simplify`；`scripts/wolvrix_xs_grhsim.py` · `run_event_staged` |
| `-checkpoint=PATH`，`--store-grh-checkpoints`／`--no-store-grh-checkpoints`，`--no-checkpoints`，`GRHSIM_PIPELINE_STORE_CHECKPOINTS`、`XS_GRHSIM_STORE_GRH_CHECKPOINTS` | pass 路径空，常规驱动和香山默认写，Make 变量均为 1。香山、ROB、LogPerf 专用包装显式关闭。 | 控制是否向 verify 传化简检查点路径，默认文件名为 `simplify.json`。GRHSIM 生成驱动的 `--no-checkpoints` 缺省为关。 | `lib/transform/grhsim-simplify/passes.cpp` · `SimplifyPass::run`、`writeCheckpoint`；`scripts/grhsim/emit.py` · `main`；`scripts/grhsim/emit.mk` · `run_grhsim_emit`；`scripts/grhsim/rob-models.mk`；`scripts/grhsim/logperf.mk`；`Makefile` · `xs_firrtl_grhsim` |
| `-model-output=PATH` | pass 路径空，GRHSIM 驱动显式传入化简报告 `model.json` 路径。 | `grhsim-stats -part=simplify` 将结构计数另写 JSON。 | `lib/transform/grhsim-simplify/passes.cpp` · `SimplifyPass::run`、`writeStats`；`scripts/grhsim/simplify.py` · `run_simplify`、`optimization_loop` |
| `--from-partition`，`GRHSIM_EMIT_FROM_PARTITION` | 关，Make 为 0，显式置 1 时转发。 | GRHSIM 生成入口从 `partition.json` 加载，跳过化简。 | `scripts/grhsim/emit.py` · `main`、`generate_staged`；`scripts/grhsim/emit.mk` · `run_grhsim_emit` |

独立化简驱动的 `--simulation-model` 只接受 `event-staged`，香山脚本必填，香山根 Make 默认为 `event`。投影入口见 S-01。

## 校验清单

以下为导入、规范化、化简验证和驱动校验的失败条件。带 `…` 的诊断含对象名或底层错误。

| 检查什么 | 失败时报告 | 代码位置 |
| --- | --- | --- |
| 顶层可选中，pass 参数合法且无重复，投影发生在导入前，后续 pass 已有导入标志 | `Unknown stage-one top …`、`Stage one requires a top graph or -top=NAME`、`Invalid … option: …`、`Two-state mapping requires a graph before stage-one import` 或 `Stage-one import is required for …`。 | `lib/transform/grhsim-simplify/passes.cpp` · `SimplifyPass::selectGraphs`、`makeSimplifyPass`、`SimplifyPass::run` |
| 导入输入是普通扁平 GRH。无 `grhsim.model`、未链接黑盒、实例、XMR 或已分图操作，结果定义无冲突 | `Stage one requires an ordinary flattened GRH graph`、`Unsupported blackbox module … requires a linked implementation`、`Import requires a fully flattened and resolved graph`、`Import requires an unpartitioned GRH operation` 或 `Result … has a conflicting defining operation`。 | `lib/transform/grhsim-simplify/import.cpp` · `importGraph`、`planConversion` |
| 值类型、use-list、输入外部绑定、操作数与定义完整。已用的无驱动值可补默认值，inout 输入侧无内部生产者 | 非 Logic 缺驱动为 `undriven non-Logic value`。其余报告 `Inout port … input is already driven by …`、`Invalid input/output/inout port …`、`references an absent producer`、`has no producer or external source`、`operand is absent from the graph`、`result does not reference this operation` 或底层类型、use-list 错误。 | `lib/transform/grhsim-simplify/import.cpp` · `importGraph`。`lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph` |
| 语义节点引用有效。导入后的图声明为 `event-staged`，无待转换操作及语义所有权、绑定或边界 | `Invalid SemanticNode source`、`Expected an imported event-staged graph`、`unconverted operation in stage-one graph`、`… retains SemanticNode ownership` 或 `Stage one retains semantic bindings or boundaries`。 | `lib/transform/grhsim-simplify/import.cpp` · `sourceNames`、`planConversion`、`importGraph`。`lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph` |
| 操作定义与图内引用有效，含状态目标、初始化、DPI 签名与调用元数据。声明有稳定符号，读口种类一致，写数据及掩码与声明匹配 | `state declaration has no stable symbol`、`incompatible state reader types`、`write data kind/domain differs from the declaration`、`write mask kind/domain differs from the declaration` 或具体定义、图内和 InitSpec 错误。导入生成的无效操作以 `Stage-one import generated an invalid operation …` 报告。 | `lib/transform/grhsim-simplify/import.cpp` · `planDpi`、`planConversion`、`importGraph`。`lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph`。`lib/dialect/grh/builders.cpp` · `validateInitSpec`、`explicitStateInitSpec`。`lib/dialect/grhsim/ops.cpp` · `writerVerifier`、`taskVerifier`、`functionVerifier`、`dpiVerifier`、`verifyDpiSignature` |
| 状态类型、InitSpec 各字段、步骤和范围有效 | `State requires valid width and isSigned attributes`、`Unknown state kind/domain`、`Incomplete typed InitSpec attributes`、`Invalid InitSpec range encoding`、`Initializer start is outside the state`、`Initializer count is outside the state` 或其他类型、步骤诊断。 | `lib/dialect/grh/builders.cpp` · `stateLogicalType`、`explicitStateInitSpec`、`validateInitSpec` |
| 过程属性、任务名称和字面格式、DPI 签名及函数的副作用和采样信息有效 | `Call process kind is empty`、`System task needs a name and no results`、`Literal task format requires a FIRRTL printf write`、`DPI target import is missing`、DPI 签名诊断、`System function needs a name, one result and no events` 或 `Non-pure function requires sample identity and scope`。 | `lib/transform/grhsim-simplify/import.cpp` · `planConversion`、`planDpi`。`lib/dialect/grhsim/ops.cpp` · `taskVerifier`、`verifyDpiSignature`、`functionVerifier` |
| 换方言的操作无 `event_edges`、`TriggerSpec` 或 `triggerMode`。`clkPolarity` 只用于单事件的系统任务和 DPI 调用且须匹配其沿。事件、使能、调用条件及检测器参数有效 | `Unsupported trigger annotation …`、`clkPolarity must agree with the call event edge`、`Missing enable or call condition`、`Expected a scalar Logic condition`、`Event requires one scalar Logic bit and posedge, negedge or both`、`Latch write uses its enable as a level condition` 或检测器定义错误。 | `lib/transform/grhsim-simplify/import.cpp` · `planConversion`。`lib/dialect/grhsim/ops.cpp` · `edgeVerifier` |
| 规范事件门由顺序正确、各出现一次的检测器和二元 OR 构成。无事件调用门为字面常量一 | `eventless call requires the constant true gate`、`event gate has a missing or repeated contributor`、`event detectors are not in canonical order` 或 `event gate must consist of edge detectors joined by OR`。 | `lib/transform/grhsim-simplify/verify.cpp` · `verifyFire` |
| 对同一目标的写序非负且唯一，检测器的 `(信号,沿)` 唯一 | `writerOrder must be nonnegative`、`duplicate writerOrder for …`、`duplicate writerOrder with …` 或 `duplicate edge detector identity`。 | `lib/transform/grhsim-simplify/import.cpp` · `planConversion`、`importGraph`。`lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph` |
| 透明读的目标和唯一写口有效，索引状态读的前缀秩有效，有序数组更新可解析出完整合法的分组 | `… has multiple latch write ports`、`… has invalid indexed state read rank` 或具体读写目标、操作定义和布局错误。数组更新的诊断包含 `grh.combArrayUpdate requires indexCounts:int[]` 及 `operand groups exceed the operand list`。 | `lib/transform/grhsim-simplify/normalize.cpp` · `planTransparentLatchReads`、`expandIndexedRead`、`planProjection`。`lib/dialect/grh/ops.cpp` · `verifyCombArrayUpdate`、`CombArrayUpdateView`、`checkEntry` |
| 详细 FIRRTL 来源行及回退实例注记的编码有效 | `Malformed FIRRTL provenance`、`Malformed FIRRTL provenance line` 或 `Malformed FIRRTL provenance instance`。 | `lib/core/wolvrix.cpp` · `detail::firrtlProvenance` |
| `grhsim.simplify.value-sources` 以存在的值名与非空来源成对记录，无重复的值名和来源组合。`grhsim.simplify.source` 的操作来源有序、去重且无空项 | `Invalid annotation rows in …`、`invalid or repeated annotation in …` 或 `invalid operation source annotation`。 | `lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph`、`verifyRows` |
| 解码族普查、比较的输入和常量及行计数一致 | `Invalid stage-one decode family census`、`Invalid stage-one decoder comparison …`、`Stage-one decoder family inputs differ`、`Stage-one decoder comparison count disagrees with annotations` 或 `Stage-one decoder family requires distinct inputs and constants`。 | `lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph`。`lib/transform/grhsim-partition/decode.cpp` · `readDecodeFamilies` |
| 数组每轴下标证明的属性配对、秩、哨兵与静态事实一致 | `invalid array read proof attributes`、`array read proof rank differs from its index rank` 或 `array read proof does not follow from its index`。 | `lib/transform/grhsim-simplify/eliminate.cpp` · `verifyReadAccess` |
| 残余反馈仅含纯操作且无嵌套固定点 | `… is effectful and lies in combinational feedback`。 | `lib/transform/grhsim-simplify/normalize.cpp` · `collectBoundary` |
| 固定点子图存在，和外图不同，带 `grhsim.simplify.fixed-point-body=true` 且是非顶层私有图。在该外图中只有一个所有者，子图无 SemanticTree、inout 或声明 | `missing fixed-point body graph`、`fixed-point body must be private`、`fixed-point body carries a SemanticTree, an inout, or declarations` 或 `fixed-point body has multiple owning operations`。 | `lib/transform/grhsim-simplify/normalize.cpp` · `verifyFixedPoint`。`lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph` |
| 固定点子图输入、输出按顺序命名，分别和外图操作数、结果同数同型。输入绑定无定义且有内部用户的值，内外各自唯一。输出绑定不同的内部已定义值 | `fixed-point boundary count mismatch`、`invalid fixed-point input …` 或 `invalid fixed-point output …`。 | `lib/transform/grhsim-simplify/normalize.cpp` · `verifyFixedPoint` |
| 固定点子图操作已注册、纯且无嵌套，通过操作定义和图内校验。所有操作数在子图定义或绑定输入，值类型有效，成员恰为一个循环 SCC | `invalid fixed-point member …`、操作定义诊断、`unbound operand in fixed-point member …`、`unbound fixed-point value …` 或 `fixed-point body must contain exactly one cyclic strong component`。 | `lib/transform/grhsim-simplify/normalize.cpp` · `verifyFixedPoint`。`lib/transform/grhsim-simplify/passes.cpp` · `FixedPointOperation::verify` |
| 优化时能对外图做拓扑分层，最终化简外图无环 | `Stage-one optimization requires an acyclic outer graph` 或 `outer graph contains a data dependency cycle`。 | `lib/transform/grhsim-simplify/eliminate.cpp` · `topologicalLevels`。`lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph` |
| 状态端口指向已收集的声明，值元数据能按键值对清理 | `State port has no declaration: …` 或 `Invalid stage-one value metadata: …`。 | `lib/transform/grhsim-simplify/state-declarations.cpp` · `collectStates`。`lib/transform/grhsim-simplify/eliminate.cpp` · `pruneValueMetadata` |
| 指定的检查点和统计文件可写 | `Cannot write F54 checkpoint to …` 或 `Cannot write stage-one statistics to …`。 | `lib/transform/grhsim-simplify/passes.cpp` · `writeCheckpoint`、`writeStats` |
| 独立 `determinism` 比较单线程和多线程检查点字节。指定 `--fixed-points` 时再对比固定点数，默认空 | 报告 `checkpoint comparison … failed`，固定点数不同另报 `Expected … fixed-point operations, found …`，返回 1。多线程数须至少为 2。 | `scripts/grhsim/simplify.py` · `main`、`check_determinism` |
| 独立 `checkpoint-test` 校验一个固定点与一个私有子图，重放时对比序列化图和统计 | `Expected one fixed-point operation and one private body graph` 或 `Checkpoint replay changed the serialized graph or statistics`。 | `scripts/grhsim/simplify.py` · `main`、`check_checkpoint_replay` |
