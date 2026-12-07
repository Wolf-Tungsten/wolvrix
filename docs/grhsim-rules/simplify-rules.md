# GRHSIM-event 化简规则表

| 编号 | 名称 | 现有 pass | 归属 | 状态 |
| --- | --- | --- | --- | --- |
| S-01 | 四态 Logic 类型投影到二态 | `grhsim-simplify-project-two-state` | 化简 | 已实现 |
| S-02 | 事件列表转成共享检测器及事件门 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-03 | 事件历史初值显式化 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-04 | 寄存器写口显式带事件门 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-05 | 锁存器写保留电平使能 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-06 | 系统任务及 DPI 调用显式带事件门 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-07 | 宽调用条件压为一位归约 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-08 | 数组写索引显式取平面整数视图 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-09 | DPI 实参显式取签名的符号视图 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-10 | 系统函数显式记载副作用及采样身份 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-11 | 缺驱动 Logic 值补域默认常量 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-12 | 状态声明类型和 InitSpec 显式化 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-13 | 语义节点所有权转为来源注记 | `grhsim-simplify-import` | 化简 | 已实现 |
| S-14 | 显式表示锁存器透明读 | `grhsim-simplify-normalize` | 化简 | 已实现 |
| S-15 | 二态锁存器的掩码合并 | `grhsim-simplify-normalize` | 化简 | 已实现 |
| S-16 | 四态锁存器的逐位掩码合并 | `grhsim-simplify-normalize` | 化简 | 已实现 |
| S-17 | 反馈内索引状态读分离为快照和选择 | `grhsim-simplify-normalize` | 化简 | 已实现 |
| S-18 | 按静态位映射拆开伪环 | `grhsim-simplify-normalize` | 化简 | 已实现 |
| S-19 | 常量移位与二次幂除余的静态位投影 | `grhsim-simplify-normalize` | 化简 | 已实现 |
| P-121 | 逐位运算按片段执行 | `grhsim-simplify-normalize` | 分图 | 待迁移至分图 |
| P-122 | 整值多路选择按片段执行 | `grhsim-simplify-normalize` | 分图 | 待迁移至分图 |
| P-123 | 动态数组读取重组为片段数组 | `grhsim-simplify-normalize` | 分图 | 待迁移至分图 |
| P-124 | 有序数组更新拆为每片段的选择链 | `grhsim-simplify-normalize` | 分图 | 待迁移至分图 |
| P-125 | 二态算术按低位前缀求值 | `grhsim-simplify-normalize` | 分图 | 待迁移至分图 |
| P-126 | 动态移位与位切片使用可达窗口 | `grhsim-simplify-normalize` | 分图 | 待迁移至分图 |
| S-20 | 纯组合强连通分量收缩为固定点 | `grhsim-simplify-normalize` | 化简 | 已实现 |
| S-21 | 删除不可达运算和值 | `grhsim-simplify-eliminate` | 化简 | 已实现 |
| S-22 | 折叠全常量的纯运算 | `grhsim-simplify-eliminate` | 化简 | 已实现 |
| S-23 | 共享完全等价的单结果运算 | `grhsim-simplify-share` | 化简 | 已实现 |
| S-24 | 转接无变化的赋值、单输入拼接及单份复制 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-25 | 删除确定的多路选择 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-26 | 消除等宽静态切片或对齐到拼接整字段的切片 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-27 | 消除单个位归约和幂等二元运算 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-28 | 消去二元运算的单位元 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-29 | 以已有吸收常量替代二元运算 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-30 | 把生产者结果接到已声明的复制目标 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-46 | 从拼接的单一字段提取位段 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-47 | 直用数组构造的静态字段 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-71 | 将窄切片下推到多路选择的分支 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-72 | 将拼接或数组比较拆成逐字段比较 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-48 | 回收提取改写产生的死构造 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-73 | 将数组读取结果的多路选择移到下标 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-49 | 标注数组读的静态下标 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-50 | 标注数组读的动态下标范围 | `grhsim-simplify-cheapen` | 化简 | 已实现 |
| S-51 | 删除恒等标量写 | `grhsim-simplify-state` | 化简 | 已实现 |
| S-52 | 利用已有写使能消去数据 mux | `grhsim-simplify-state` | 化简 | 已实现 |
| S-53 | 把标量自保持 mux 改为显式条件写 | `grhsim-simplify-state` | 化简 | 已实现 |
| S-54 | 删除被后写覆盖或恒假的同组写口 | `grhsim-simplify-state` | 化简 | 已实现 |
| P-130 | 合并具有不同使能的兼容写口 | `grhsim-simplify-state` | 分图 | 待迁移至分图 |
| S-55 | 删除无人读取的状态 | `grhsim-simplify-state` | 化简 | 已实现 |
| S-56 | 把保持初值的寄存器读改为常量 | `grhsim-simplify-state` | 化简 | 已实现 |
| S-57 | 共享转移签名相同的标量寄存器 | `grhsim-simplify-state` | 化简 | 已实现 |
| P-131 | 按同一事件门和使能标记写组 | `grhsim-simplify-state` | 分图 | 待迁移至分图 |

| S-61 | 去掉同型复制 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-62 | 合并相同纯表达式 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-63 | 推导表达式位宽，省掉结果掩码 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-64 | 已知位折叠为常量 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-65 | 用已知位消去恒等运算 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-66 | 折叠同条件的嵌套选择 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-67 | 选择常量臂改写为布尔式 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-68 | 消去宽表达式上的单用切片 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-69 | 常索引选中数组构造的单个输入 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-70 | 删除无可见使用的局部结果 | `grhsim-partition-local` 调用化简规则集 | 化简 | 已实现 |
| S-31 | 已知范围的地址折叠与检查省略 | `grhsim-partition-shape` 调用化简规则集 | 化简 | 已实现 |
| S-32 | 从移位量位宽证明不会越界 | `grhsim-partition-shape` 调用化简规则集 | 化简 | 已实现 |
| S-33 | 折掉无重叠静态切片 | `grhsim-partition-shape` 调用化简规则集 | 化简 | 已实现 |
| S-34 | 消去同叶宽的扁平数组转换 | `grhsim-partition-shape` 调用化简规则集 | 化简 | 已实现 |

**复核记录**　2026-12-07 复核 S-01～S-30、S-46～S-57、P-120～P-131，共 54 条，修订 53 条。F55 R17 另复核并迁入 S-61～S-70。F55 R18 复核并迁入 S-31～S-34。F55 R21 复核 P-127～P-129，三条规则改用静态成本并分别登记为 S-71～S-73。F55 R22 复核九条待迁移规则，P-120 已迁入分图表。

例子使用操作数顺序，分号后的名字或键值表示属性。下标和位段写法是对应 GRH 操作的简写。所有代码位置以 `wolvrix/` 为根。

## 二态投影 · grhsim-simplify-project-two-state

### S-01 四态 Logic 类型投影到二态

- **匹配与结果**　将四态 Logic 值和 `grh.registerDecl`／`grh.latch` 的四态 Logic 状态类型标为二态。保留宽度、符号性、形状及字面量文本。声明经 `setStateLogicalType` 写回 `width`、`isSigned`、`valueType`、`domain` 及非空 `shape`。
- **条件**

  - 所选图带 `f54.stage1-imported=true` 时拒绝执行。投影遍历图的所有值，包括端口值、操作结果和成形 Logic 数组。
  - 对寄存器和锁存器声明先解析逻辑类型。声明须有 `[1, INT32_MAX]` 范围内的 `width` 和布尔 `isSigned`，种类及域须可解析，缺省分别按 Logic 和四态识别。非空形状只用于 Logic 寄存器，须满足 S-12 的轴长约束。
  - 仅四态 Logic 值及声明参与改写，无匹配时报告未改动。
- **开关与默认**　直接入口须显式运行 `grhsim-simplify-project-two-state`。F54 Python 独立阶段一的 `run_simplify(project_two_state=False)` 默认关，`generate_staged` 和 medium 驱动显式传 `True`；从阶段二重放时跳过阶段一。`run_f54_stage1` 沿用独立阶段一默认，专用 staged 生成目标沿用 `generate_staged` 默认；根 Make 的 `XS_FIRRTL_SIMULATION_MODEL` 默认为 `event`，设为 `event-staged` 才走该投影入口。
- **例子**　`constant(){constValue="2'bx1"}` 的结果 `x` 从两位无符号四态 Logic 变成同宽无符号二态 Logic，字面量文本保持 `"2'bx1"`。`registerDecl @q(){width=2,isSigned=false,domain="4state"}` 写回 `width=2,isSigned=false,valueType=logic,domain="2state"`。
- **代码位置** `lib/transform/grhsim-simplify/passes.cpp` · `projectTwoState`、`imported`、`StagePass::run`。
- **相关代码** `lib/dialect/grh/builders.cpp` · `stateLogicalType`、`setStateLogicalType`。
- **归属与状态**　化简，已实现。推断为显式选定二态仿真后的输入类型规范化，运算数与复制数均为零，不依赖活动率或分区，也不选运行时结构。投影会丢失 X/Z 区别。

## 导入 · grhsim-simplify-import

已有 `f54.stage1-imported=true` 时直接返回，其余图须没有 `grhsim.model`。导入校验 use-list、值的逻辑类型和语义节点引用。运算须为未分图的合法 GRH，结果必须由当前运算定义，黑盒、未展开实例及未解析 XMR 均被拒绝。换方言的操作拒绝 `event_edges`、`TriggerSpec`、`triggerMode` 旧注记。`clkPolarity` 若存在，仅系统任务及 DPI 调用可用，值须与唯一边沿一致。直接运行 `import` 时开启下列规则，F54 Python 阶段一直接调用该 pass，Make 沿用所调用的 Python 入口。FIRRTL 详细来源的控制见 S-13。

### S-02 事件列表转成共享检测器及事件门

- **匹配与结果**　用尾部触发值与 `eventEdge` 配对，按 `(ValueId.index, ValueId.generation, edge)` 排序去重。每对在全图共享一个 `grhsim.edgeDetect(signal)`，产出无符号二态一位脉冲。按排序用 `grh.bitOr(累积脉冲, 当前脉冲)` 左折，缓存键是两个脉冲值的 `index`。单边沿直接使用检测器的脉冲。
- **条件**

  - 匹配寄存器写、系统任务或 DPI 调用的非空 `eventEdge` 列表，还须满足 S-04 或 S-06 的写口或调用条件。边沿项数须小于操作数总数，首位留给使能或调用条件。
  - 每个触发值是一位无形状 Logic，域和符号性均不限。边沿须为 `posedge`、`negedge` 或 `both`。
  - 检测器的 `prevInit` 依 S-03 生成，固定 `sampleScope="event-round"` 和 `historyUpdate="unconditional"`，每轮采样，见 F54 §2.1–2.3。
- **开关与默认**　运行 `import` 即启用。
- **例子**　对同一寄存器 `@q` 的两条 `registerWritePort`，首条操作数为 `(en,d0,rst,clk,rst)`、`eventEdge=[negedge,posedge,negedge]`、`writerOrder=0`，次条为 `(en,d1,clk,rst)`、`eventEdge=[posedge,negedge]`、`writerOrder=1`。`en,clk,rst` 为一位无形状 Logic 图输入，`d0,d1` 与 `q` 同型。若 `clk` 的 ID 先于 `rst`，两条分别改成 `(fire,en,d0)`、`(fire,en,d1)`，共用 `fire=bitOr(edgeDetect(clk){edge=posedge},edgeDetect(rst){edge=negedge})`。两检测器的历史初值均为零，采样范围和更新策略取本条固定值。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `Event::operator<`、`planConversion`、`importGraph`、`makeHelper`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `edgeVerifier`、`isFire`。
- **归属与状态**　化简，已实现。显式建立原有边沿判断与析取，IR 增加检测器和析取节点，同一检测或 OR 前缀共享，未复制计算。规范门的形成不依赖画像、活动率或分区，也不决定写口同组。

### S-03 事件历史初值显式化

- **匹配与结果**　每个检测器的历史取其触发值的静态初值，并以带宽度、保留符号性的一位十六进制字面量写入 `prevInit`。求不到值时用 `1'h0`，并置 `prevInitFallback=true`。
- **条件**

  - Logic 图输入、inout 输入侧及按元数据解析到的外部实例输出优先按零求值。其余无定义值按二态零或四态 X。`constant` 的数值文本须可解析，支持独立的 X/Z、`?` 及无尺寸 `'0`、`'1`。解析异常中止导入。
  - 普通寄存器或锁存器的整值读要求声明的有效初始化恰有一个 `const` 步骤。索引状态读不进入这条路径。
  - 递归求值要求纯运算及全部操作数均可求值。单输入 `assign` 直接取位串，其余经过单 Logic 结果的求值器，支持算术、比较、位运算、逻辑、归约、移位、`mux`、`concat`、`arrayCreate`、`replicate` 和静态、动态、数组切片。
  - 复制次数须为正，静态切片须满足 `0 ≤ sliceStart ≤ sliceEnd`，动态切片宽度须为正。数组切片的源值须带形状，索引数须为 1 至数组秩，且各索引须可转为 `uint64_t`，结果宽度须等于所取子数组的位宽。
  - 遇环、非 Logic、非纯运算、未支持的操作或求值器无结果时回退。求值发生在转换前，`grh.systemFunction` 此时属于外部效果。成功结果按值的位宽和符号性调整，二态清除未知位。
- **开关与默认**　运行 `import` 即启用。
- **例子**　输入 `clk:u1` 初值为 `0`，`sig=bitNot(clk)` 初值为 `1`，`edgeDetect(sig){edge=posedge}` 得 `prevInit="1'h1"`。若 `sig` 改由不支持静态求值的有副作用调用结果驱动，则得 `prevInit="1'h0",prevInitFallback=true`。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `InitialValue::get`、`InitialValue::evaluate`、`literalBits`、`serializeLiteral`、`importGraph`。
- **相关代码** `lib/transform/const_fold.cpp` · `detail::evaluateLogicOperation`、`foldOperation`；`lib/dialect/grh/ops.cpp` · `SystemFunctionDefination`；`lib/dialect/grhsim/ops.cpp` · `edgeVerifier`。
- **归属与状态**　化简，已实现。常量求值只写历史属性，零个新增或复制的运行时运算。规则按输入和初值选择属性，与画像、活动率、分区及调度结构无关。

### S-04 寄存器写口显式带事件门

- **匹配与结果**　五种 `grh` 寄存器写口转成同名 `grhsim` 写口，移除尾部事件值并在首位加 `fire`，随后是使能、各轴索引（若有）、数据、掩码（若有）。保留状态符号和 `writerOrder`。删除 `eventEdge`、`clkPolarity`、`firrtl.clockOperand`、`firrtl.asyncResetOperand`。
- **条件**

  - `regSymbol` 须为非空且解析到 `grh.registerDecl`，写口无结果，`writerOrder` 非负且对同一目标唯一。使能是一位无形状 Logic。
  - `eventEdge` 至少一项，尾部触发操作数逐项满足 S-02。整写和填充写在事件尾部前恰有使能及数据，带掩码的整写另有一项掩码。`firrtl.eventExempt` 仅可用于 `single-clock` 图，导入要求普通 GRH 图。
  - 数据种类及域须与导入后的声明一致，掩码须为同域 Logic。整写的数据和掩码等于状态总位宽。
  - 索引写有 1 至数组秩个 Logic 索引，成形索引按 S-08 转成平面视图。数据和掩码位宽等于状态总位宽依次除以每个已索引轴的长度。
  - 填充写要求数组，源 GRH 数据恰为叶元素位宽。GRHSIM 写口的验证器也接受整数组位宽的填充数据。
- **开关与默认**　运行 `import` 即启用。
- **例子**　设 `@q` 为 8 位二态 Logic 寄存器，`@a` 为四个 8 位二态 Logic 元素的寄存器。`en:u1` 是使能，`x:u8` 是写入数据，`m:u8` 是位掩码，`i:u2` 是索引，`clk:u1` 是图输入。以下五种模式的源操作均有 `eventEdge=[posedge]`，共用输出 `f=edgeDetect(clk){edge=posedge,prevInit="1'h0",sampleScope=event-round,historyUpdate=unconditional}`。

  - `grh.registerWritePort(en,x,clk){regSymbol=q,writerOrder=0}` → `grhsim.registerWritePort(f,en,x){regSymbol=q,writerOrder=0}`。
  - `grh.registerWriteMaskPort(en,x,m,clk){regSymbol=q,writerOrder=1}` → `grhsim.registerWriteMaskPort(f,en,x,m){regSymbol=q,writerOrder=1}`。
  - `grh.registerWriteArrayPort(en,i,x,clk){regSymbol=a,writerOrder=0}` → `grhsim.registerWriteArrayPort(f,en,i,x){regSymbol=a,writerOrder=0}`。
  - `grh.registerWriteArrayMaskPort(en,i,x,m,clk){regSymbol=a,writerOrder=1}` → `grhsim.registerWriteArrayMaskPort(f,en,i,x,m){regSymbol=a,writerOrder=1}`。
  - `grh.registerFillPort(en,x,clk){regSymbol=a,writerOrder=2}` → `grhsim.registerFillPort(f,en,x){regSymbol=a,writerOrder=2}`。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `translatedKind`、`planConversion`、`importGraph`。
- **相关代码** `lib/dialect/grh/ops.cpp` · `verifyRegisterWrite`、`verifyStateTarget`；`lib/dialect/grhsim/ops.cpp` · `writerVerifier`、`validConsumerFire`、`writerTarget`。
- **归属与状态**　化简，已实现。写口一对一且不复制，使能、数据与事件各自显式，F54 P3 的写优先级保留。不依赖画像、活动率或分区，也不选择 Compute/NBA 或写组。

### S-05 锁存器写保留电平使能

- **匹配与结果**　`grh.latchWritePort(enable,data,mask)` 换成 `grhsim.latchWritePort(enable,data,mask)`，以原使能为电平条件，保留三个操作数、`latchSymbol` 和 `writerOrder`。删除空 `eventEdge` 和旧 `clkPolarity`、`firrtl.clockOperand`、`firrtl.asyncResetOperand` 注记。
- **条件**

  - `latchSymbol` 须为非空且解析到无形状的 `grh.latch`，`writerOrder` 非负且对该状态唯一。写口恰有三个操作数且无结果，`eventEdge` 缺省或为空。
  - 使能是一位无形状 Logic。数据与导入后的声明的值种类、总位宽及域一致，掩码是同宽同域的 Logic。
- **开关与默认**　运行 `import` 即启用。
- **例子**　设 `@l` 为 8 位二态 Logic 锁存器。`grh.latchWritePort(en:u1,new:u8,mask:u8){latchSymbol=l,writerOrder=0}` → `grhsim.latchWritePort(en,new,mask){latchSymbol=l,writerOrder=0}`。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `translatedKind`、`planConversion`、`importGraph`。
- **相关代码** `lib/dialect/grh/ops.cpp` · `LatchWritePortDefination::verify`；`lib/dialect/grhsim/ops.cpp` · `writerVerifier`、`writerTarget`。
- **归属与状态**　化简，已实现。固定方言形式，不增加或复制运算，不依赖活动率、画像、分区或调度形态。

### S-06 系统任务及 DPI 调用显式带事件门

- **匹配与结果**　`grh.systemTask` 和 `grh.dpicCall` 转为同名 `grhsim` 操作。去掉尾部事件值，在调用条件前插入 `fire`，后接原调用参数，DPI 结果 ID 保留。`eventDriven` 按事件列表设定。缺省 `procKind` 按是否有事件取 `always` 或 `always_comb`，缺省 `hasTiming` 等于 `eventDriven`。无事件的调用共享零操作数二态一位常量 `1'h1` 作为门。
- **条件**

  - 首操作数为无形状 Logic 调用条件，宽条件按 S-07 归约。`eventEdge` 缺省或为空时允许无事件调用，有事件时按 S-02 检查尾部。`firrtl.eventExempt` 仅可用于 `single-clock` 图，导入要求普通 GRH 图。
  - `procKind` 和 `hasTiming` 如提供，分别须是非空字符串和布尔值。`clkPolarity` 如提供，须与唯一边沿匹配。转换移除 `eventEdge`、`clkPolarity`、`firrtl.clockOperand`、`firrtl.asyncResetOperand`。
  - 系统任务的 `name` 非空且无结果。若提供字符串 `grhsim.literalFormat`，任务须同时满足 `name="write"` 和 `firrtl.effectKind="printf"`。
  - DPI 的 `targetImportSymbol` 须非空、可解析到 `grh.dpicImport` 且签名匹配。参数和结果的数量、顺序和类型按 S-09 校验。
- **开关与默认**　运行 `import` 即启用。
- **例子**　`grh.systemTask(ok:u1,msg:u8,clk:u1){name=strobe,eventEdge=[posedge]}` → `grhsim.systemTask(fire,ok,msg){name=strobe,eventDriven=true,procKind=always,hasTiming=true}`，其中 `fire:u1=edgeDetect(clk){edge=posedge,prevInit="1'h0",sampleScope=event-round,historyUpdate=unconditional}`，`clk` 是图输入，按 S-03 以零参与初值求值。`grh.dpicCall(ok,a:u8){targetImportSymbol=foreign} → r:u8` → `grhsim.dpicCall(constant(){constValue="1'h1"},ok,a){targetImportSymbol=foreign,eventDriven=false,procKind=always_comb,hasTiming=false} → r:u8`，这里 `foreign` 接收一个无符号 8 位参数并返回无符号 8 位结果。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `translatedKind`、`planConversion`、`planDpi`、`makeHelper`、`importGraph`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `taskVerifier`、`dpiVerifier`、`validConsumerFire`。
- **归属与状态**　化简，已实现。调用数相同，复用门和常量，不复制调用。固定形式显式记录调用条件与事件，供后续保持 F54 P5 调用次数。无画像、活动率、分区或调用分组决策。

### S-07 宽调用条件压为一位归约

- **匹配与结果**　系统任务或 DPI 调用的条件宽度大于一时，以 `grh.reduceOr(condition)` 作为一位无符号、同逻辑域的条件。
- **条件**　调用通过 S-06 的导入检查，首位条件为大于一位的无形状 Logic。已有一位的条件直接沿用。归约结果占第二位，`fire` 占首位。
- **开关与默认**　运行 `import` 即启用。
- **例子**　无事件的 `grh.systemTask(cond:u2,x:u8){name=display}` → `grhsim.systemTask(constant(){constValue="1'h1"},reduceOr(cond),x){name=display,eventDriven=false,procKind=always_comb,hasTiming=false}`。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `planConversion`、`importGraph`、`makeHelper`。
- **归属与状态**　化简，已实现。增加一个显式归约节点，推断其对应源调用隐含的条件真值计算。逐调用生成，多个调用可产生等价归约，当前未在导入时复用。没有按画像、活动率或分区选择形态。

### S-08 数组写索引显式取平面整数视图

- **匹配与结果**　对于带形状的写索引，以 `grh.assign(index)` 取得去掉 `shape` 的 Logic 视图，保留位宽、符号性和逻辑域，张量状态及写入数据仍保留各自形状。
- **条件**

  - 写口通过 S-04 的导入检查。仅 `registerWriteArrayPort`、`registerWriteArrayMaskPort` 的索引槽参与，索引位于使能与数据之间，按轴顺序排列，数量为 1 至数组秩。
  - 每个索引须为 Logic，带形状时生成视图，无形状时直接沿用。写口验证要求转换后的索引均为无形状 Logic。
- **开关与默认**　运行 `import` 即启用。
- **例子**　设 `@a` 有四个 8 位二态 Logic 元素，`clk:u1` 为图输入，`idx` 为两位无符号二态 Logic 且 `shape=[2]`，`f=edgeDetect(clk){edge=posedge,prevInit="1'h0",sampleScope=event-round,historyUpdate=unconditional}`。`grh.registerWriteArrayMaskPort(en:u1,idx,x:u8,m:u8,clk){regSymbol=a,writerOrder=0,eventEdge=[posedge]}` → `grhsim.registerWriteArrayMaskPort(f,en,assign(idx):u2,x,m){regSymbol=a,writerOrder=0}`。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `planConversion`、`importGraph`、`makeHelper`。
- **相关代码** `lib/dialect/grh/ops.cpp` · `verifyRegisterWrite`；`lib/dialect/grhsim/ops.cpp` · `writerVerifier`。
- **归属与状态**　化简，已实现。增加 IR 视图节点，保留原位模式，不复制原值计算。同一源索引在多个写口可得到多个视图。视图规则由槽位语义决定，与画像、活动率、分区无关。

### S-09 DPI 实参显式取签名的符号视图

- **匹配与结果**　对签名符号性不同的 Logic 输入和 inout 输入侧，插入 `grh.assign(actual)` 产生满足声明的符号视图。只改 `isSigned`，入参顺序先普通输入再 inout。
- **条件**　目标必须解析为 `grh.dpicImport`。方向仅为 `input`、`output`、`inout`。宽度、符号和名称列表与方向等长。`argsType` 省略或为空时按 Logic，非空时也须与方向等长。调用的实参及结果数量须与签名一致，逐项匹配已解析的种类且无形状，Logic 宽度须一致。结果依次为可选返回值、普通输出、inout 输出侧，三者的 Logic 符号性都须一致。签名的 `hasReturn` 缺省为假，返回值种类、宽度、符号性缺省分别为 Logic、1、无符号。调用若给出 `hasReturn`，须与签名一致。导入前允许 Logic 入参的符号差异，转换后验签要求一致。
- **开关与默认**　运行 `import` 即启用。详细 FIRRTL 来源随 `F54_PROVENANCE` 写入视图，默认见 S-13。
- **例子**　`grh.dpicCall(ok:u1,a:u8,clk:u1){targetImportSymbol=f,eventEdge=[posedge]} → r:u8`，`@f` 为单个 `s8` 输入和 `u8` 返回，改为 `grhsim.dpicCall(edgeDetect(clk){edge=posedge},ok,assign(a):s8){targetImportSymbol=f,eventDriven=true,procKind=always,hasTiming=true} → r:u8`。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `planConversion`、`planDpi`、`importGraph`、`makeHelper`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `parseDpiValueType`、`dpiSignature`、`verifyDpiSignature`、`dpiVerifier`。
- **归属与状态**　化简，已实现。增加逐实参的位模式视图，不复制原始计算。签名唯一确定视图，不依赖画像、活动率或分区。

### S-10 系统函数显式记载副作用及采样身份

- **匹配与结果**　`grh.systemFunction` 转成 `grhsim.systemFunction`，保留参数和结果，按分类写入 `effect`。非纯函数若缺 `sampleId`，填 `grhsim.sample/<操作展示名>`，若缺 `sampleScope`，填 `eval`。
- **条件**

  - 名称非空，恰一结果，`eventEdge` 缺省或为空。`hasSideEffects` 若提供须为布尔值。`sampleId` 和 `sampleScope` 若提供须为字符串，非纯函数还要求非空。转换后校验 `effect` 与分类一致。
  - 函数名在纯函数白名单且 `hasSideEffects=false`（含缺省）时分类为 `pure`。白名单包括 `clog2`、`bits`、计数和类型转换、数学函数。
  - `random`、`urandom`、`urandom_range`、`time`、`realtime` 分类为 `sample`，其余未归入 `pure` 的函数分类为 `external`。图的副作用接口对 `sample` 和 `external` 均返回 `OpEffect::External`。
- **开关与默认**　运行 `import` 即启用。
- **例子**　`grh.systemFunction(x:u8){name=clog2} → n:u32` → `grhsim.systemFunction(x){name=clog2,effect=pure} → n:u32`。`grh.systemFunction @rand(){name=random} → v:s32` → `grhsim.systemFunction @rand(){name=random,effect=sample,sampleId="grhsim.sample/rand",sampleScope=eval} → v:s32`。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `planConversion`、`importGraph`。
- **相关代码** `include/dialect/grh/system_function.hpp` · `systemFunctionEffect`、`isPureSystemFunction`、`isSampledSystemFunction`；`lib/dialect/grhsim/ops.cpp` · `functionEffect`、`functionVerifier`。
- **归属与状态**　化简，已实现。调用一对一，按名称和副作用属性记录语义，不增加或复制运算，不依赖画像、活动率、分区或调用分组。

### S-11 缺驱动 Logic 值补域默认常量

- **匹配与结果**　无定义但有用户、为输出或 inout 的 Logic 值，直接绑定为零操作数 `grh.constant` 的原 ID 结果。二态用 `W'h0`，四态用 `W'hx`，`W` 为总位宽。无驱动的非 Logic 报错。
- **条件**

  - 值须无定义，且有用户、为图输出或有 inout 标记，任一即符合使用条件。没有这些用途的无定义值不补常量。
  - 图输入、inout 输入侧和由 `firrtl.externalInstanceOutputPorts` 字符串列表解析到的外部实例输出均排除。外部名称解析不到值时略过该项。inout 输入侧已有内部驱动时，导入报错。
- **开关与默认**　运行 `import` 即启用。新增常量的 FIRRTL 合成来源受 `F54_PROVENANCE` 控制，三层默认见 S-13。
- **例子**　无生产者的 `z:logic<4state,8>` 连接输出 `out` → `constant(){constValue="8'hx"} → z → out`。同宽二态改用 `8'h0`。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `importGraph`。
- **相关代码** `lib/core/wolvrix.cpp` · `detail::firrtlProvenanceEnabled`、`detail::markFirrtlSynthetic`。
- **归属与状态**　化简，已实现。增加常量节点，无运行时计算复制。由逻辑域确定表示，与画像、活动率、分区及调度形态无关。

### S-12 状态声明类型和 InitSpec 显式化

- **匹配与结果**　对原 GRH 寄存器和锁存器声明写回 `width`、`isSigned`、`valueType`、`domain` 及非空 `shape`，以类型化的 `initSpec*` 属性保存初始化步骤。缺 `valueType` 时从各读口的相同结果种类推定声明种类。Real/String 归一为宽度一、无符号、四态域字段。
- **声明条件**

  - 声明宽度须在 `[1, INT32_MAX]`，须有布尔 `isSigned`。`valueType` 和 `domain` 如提供须可解析，缺省分别为 Logic 和四态。
  - 锁存器无 `shape` 属性。寄存器若提供 `shape`，须为非空正整数列表且为 Logic，各轴长度之积须能以 `int64_t` 表示并整除总位宽。
  - 同一声明的普通及索引寄存器读或锁存器读的结果种类须一致。推定种类后再次归一化状态类型并校验 InitSpec。
- **初始化条件**

  - 未提供任何 `initSpec*` 属性时，标量用 `const`，数组用 `fill`。默认值为二态 Logic 或 Real 的 `0`、四态 Logic 的 `x`、String 的空字符串。
  - 提供显式 InitSpec 时，`initSpecKinds` 及其余八组属性均须存在、类型正确且长度相同，至少一个初始化步骤。种类为 `const`、`fill`、`random`、`readmem`。
  - 设叶元素数为 `N`，每个显式起点须满足 `0 ≤ start ≤ N`，每个显式数量须满足 `0 ≤ count ≤ N-start`，单位均为叶元素，校验数量时缺省起点按 0。起点和数量均以 `-1` 表示缺省，小于 `-1` 的编码被拒绝。缺省种子编码为 `0` 且 `initSpecHasSeeds=false`。
  - `fill` 和 `readmem` 限数组，`readmem` 需非空文件及 `hex` 或 `bin`。随机填充标记限 `fill`，种子限 `random` 或随机 `fill`。`const` 和非随机 `fill` 须提供值，String 可为空。
  - 数组首步为 `readmem` 时先补默认 `fill`。首步为其他非 `const` 且起点不为 0 或数量不为 `N` 时也补默认 `fill`，判定时缺省起点和数量分别按 0 和 `N`。
- **开关与默认**　运行 `import` 即启用。
- **例子**　`grh.registerDecl @a` 声明 `width=32,isSigned=false,shape=[4],domain="2state"`，其 InitSpec 是 `[readmem(file="a.hex",format=hex,start=1,count=2)]`。导入后声明加 `valueType=logic`，`initSpecKinds=[fill,readmem]`、`initSpecValues=["0",""]`、`initSpecStarts=[-1,1]`、`initSpecCounts=[-1,2]`，其余字段保留原 readmem 信息并为首步补默认字段。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `importGraph`。
- **相关代码** `lib/dialect/grh/builders.cpp` · `stateLogicalType`、`setStateLogicalType`、`stateInitSpec`、`explicitStateInitSpec`、`setStateInitSpec`、`validateInitSpec`、`parseKind`、`kindName`；`lib/core/wolvrix.cpp` · `LogicalType::validate`、`LogicalType::normalized`、`LogicalType::leafWidth`。
- **归属与状态**　化简，已实现。声明及初始化步骤保存现有的显式和默认语义，无复制运行时图计算，也不依赖画像、活动率、分区或存储布局取舍。

### S-13 语义节点所有权转为来源注记

- **匹配与结果**　操作保存排序去重的源节点全名 `f54.source`，值保存到图级 `f54.value-sources` 的交替 `[值名,源名,…]` 列表。有来源且尚未绑定符号的值固化其展示名。边沿检测器、OR 事件门和无事件调用共用的常量一合并消费者来源，调用条件和操作数视图继承原操作来源，缺驱动常量继承其结果值的节点来源。移除语义树成员和 `semanticPortNames`、`semanticPortNodes`。导入后设置 `f54.stage1-imported=true` 和 `grhsim.model="event-staged"`。
- **条件**

  - 所有成员引用须解析到具有非空全名的语义节点。操作和值有来源时才写入对应来源行，有至少一行值来源时才写图级属性。语义树有成员时才执行成员清除。
  - FIRRTL 详细来源开启时，新增辅助操作标记 `f54.firrtl.provenance-synthetic=true`。已有明细属性须按每条五字段编码，行号须可解析为 `uint32_t`。回退的实例注记须含换行分隔符，回退位置仅取 `ingest-firrtl` 且行号非零的条目。
  - 合并的 FIRRTL 来源按文件、行号、实例、模块、Scala 位置排序去重，最多保留 8 条，每条序列化为文件、模块、实例、行号、Scala 位置，有截断时另计截断数。
- **开关与默认**　运行 `import` 即启用一般来源注记。进程未设 `F54_PROVENANCE` 时关闭 FIRRTL 详细来源，首次读取时缓存，仅 `1` 开启。F54 Python 继承进程环境。阶段一 Make 目标沿用环境，LogPerf staged 包装另有 `LOGPERF_PROVENANCE`，默认为 `1` 并传给 `F54_PROVENANCE`。
- **例子**　`grh.bitNot(a)` 的结果还未绑定符号，展示名为 `tmp_val_42`。该操作和结果同属节点 `cpu`。导入后操作带 `f54.source=["cpu"]`，结果获内部符号 `tmp_val_42`，图带 `f54.value-sources=["tmp_val_42","cpu"]`，语义节点成员移除。
- **代码位置** `lib/transform/grhsim-simplify/import.cpp` · `sourceNames`、`canonicalize`、`storeSources`、`storeValueSources`、`publishHelper`、`importGraph`。
- **相关代码** `lib/core/wolvrix.cpp` · `detail::firrtlProvenanceEnabled`、`detail::firrtlProvenance`、`detail::mergeFirrtlProvenance`、`detail::addFirrtlProvenance`、`detail::markFirrtlSynthetic`、`Graph::replaceSemanticNodes`。
- **归属与状态**　化简，已实现。把来源信息改为扁平图可保存的注记，无计算增加或复制，无画像、活动率、分区或调度结构选择。

## 规范化 · grhsim-simplify-normalize

直接 pass 要求图带 `f54.stage1-imported=true`，按通用 `-top` 选图，`-threads` 缺省为 1。F54 Python `run_simplify` 在导入后、活动率标注前固定运行本 pass，独立 CLI 和 F54 Make 的 `F54_THREADS` 均默认 4。三个入口均无单条改写开关。参见 `lib/transform/grhsim-simplify/passes.cpp` 的 `StagePass::run`、`makeSimplifyPass`，`scripts/f54/simplify.py` 的 `run_simplify`、`main`，以及 `scripts/f54/simplify.mk` 的 `F54_RUN_STAGE1`。

### S-14 显式表示锁存器透明读

- **匹配与结果**　将有同目标 `grhsim.latchWritePort(enable,data,mask)` 的 `grh.latchReadPort(){latchSymbol=q}` 原地改成 `mux(enable,updated,saved)`。新增无操作数状态读取得 `saved`。保留原读取结果及写口，全掩码时 `updated=data`，部分掩码由 S-15／S-16 合并。四态读结果使选择条件改用 `caseEq(enable,1'b1)`。
- **条件**
  - 按字符串 `latchSymbol` 解析出的目标匹配。任何锁存器写口目标缺失或找不到、多个写口解析到同一目标，均报错。读口缺少字符串 `latchSymbol` 也报错。有对应写口的读即使在 SCC 外也会展开，无对应写口的读原样保留。
  - 成对的读必须无操作数、单结果，目标必须是锁存器声明，读结果宽度须等于声明宽度。声明提供 `valueType` 或 `domain` 时，读结果须分别匹配值种类或逻辑域。
  - 写口恰有 `enable,data,mask` 三个操作数且无结果。`enable` 为一位无形状 Logic，可带符号，可为任一逻辑域。`data` 与声明同种类、同宽、同域。`mask` 为与声明同宽同域的 Logic。`writerOrder` 为非负整数。
  - 全掩码只认直接 `constant`。`'1` 直接视为全一。`'0`、`x`、`z`、`'x`、`'z`、这些未知字面值的大写形式和 `?` 直接走部分掩码路径。其余字面值按掩码符号性和位宽调整后须全已知且全为 1。
- **开关与默认**　随规范化 pass 自动执行。至少展开一个读且规范化成功后写布尔图注记 `f54.latch-reads-normalized=true`，已有该注记时跳过透明读步骤。
- **例子**　二态两位 `L=latchReadPort(){latchSymbol=q}`，同声明有 `latchWritePort(en,d,2'b11){latchSymbol=q,writerOrder=0}`，`en` 为一位 → `saved=latchReadPort(){latchSymbol=q}`，`L=mux(en,d,saved)`。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `aTrueMetadata`、`planTransparentLatchReads`、`isFullLatchMask`、`TransparentLatchRead::expand`、`TransparentLatchRead::emit`、`normalizeGraph`。
- **相关代码** `lib/dialect/grh/ops.cpp` · `LatchReadPortDefination::verify`；`lib/dialect/grhsim/ops.cpp` · `writerVerifier`、`writerTarget`。
- **实现说明** 方言定义校验透明锁存器读及其写口。
- **归属与状态**　化简，已实现（推断）。显式表示透明语义并暴露反馈边，按语义固定展开。

### S-15 二态锁存器的掩码合并

- **匹配与结果**　S-14 的二态部分掩码读取将 `updated` 设为 `bitXor(saved,bitAnd(bitXor(data,saved),mask))`，外层仍以 `enable` 选择更新值或快照。
- **条件**　须满足 S-14 的配对和校验条件，读结果为二态且 `isFullLatchMask` 返回假。变量掩码和任何经 `assign` 转接的掩码均走该路径。三个中间位运算沿用原读结果的完整类型。
- **开关与默认**　随 S-14。
- **例子**　声明 `q` 为三位二态，`L=latchReadPort(){latchSymbol=q}`，`latchWritePort(en,3'b101,3'b011){latchSymbol=q,writerOrder=0}` → `L=mux(en,bitXor(saved,bitAnd(bitXor(3'b101,saved),3'b011)),saved)`，其中 `saved=latchReadPort(){latchSymbol=q}`。当 `saved=3'b010` 且 `en=1` 时，`L=3'b001`。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `isFullLatchMask`、`TransparentLatchRead::expand`、`TransparentLatchRead::emit`。
- **归属与状态**　化简，已实现（推断）。三次整宽位运算显式表示二态掩码合并，按逻辑域固定选择。

### S-16 四态锁存器的逐位掩码合并

- **匹配与结果**　S-14 的四态部分掩码读取对每位求 `mux(caseEq(mask[i],1'b1),data[i],saved[i])`，从高到低 `concat` 为 `updated`。掩码为 X/Z 时保持该位，选中的 Z 数据沿所选分支传递。
- **条件**　须满足 S-14 的配对和校验条件，读结果为四态且 `isFullLatchMask` 返回假。变量掩码和任何经 `assign` 转接的掩码均走该路径。新建的位级辅助值为一位无符号平面四态 Logic。宽值用 `sliceStatic` 逐位提取，读结果宽度为 1 时直接使用原操作数并生成单输入 `concat`。
- **开关与默认**　随 S-14。
- **例子**　`L=latchReadPort(){latchSymbol=q}`，`q` 为两位四态，写口为 `latchWritePort(en,2'bz0,2'b1x){latchSymbol=q,writerOrder=0}`。得到 `hi=mux(caseEq(1'b1,1'b1),1'bz,saved[1])`、`lo=mux(caseEq(1'bx,1'b1),1'b0,saved[0])`、`L=mux(caseEq(en,1'b1),concat(hi,lo),saved)`。其中 `saved=latchReadPort(){latchSymbol=q}`，例中以其值表示 `mask` 和 `data` 的静态切片。`en=1` 且 `saved=2'b01` 时 `L=2'bz1`。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `isFullLatchMask`、`TransparentLatchRead::expand`、`TransparentLatchRead::bitType`、`TransparentLatchRead::slice`、`TransparentLatchRead::emit`。
- **归属与状态**　化简，已实现（推断）。四态过程式掩码语义决定每位的保持和选择条件。

### S-17 反馈内索引状态读分离为快照和选择

- **匹配与结果**　将环内 `registerReadArrayPort(i0,…){regSymbol=s}` 改为从无操作数 `registerReadPort(){regSymbol=s}` 的整状态快照 `sliceArray(snapshot,i0,…)`。快照继承原读结果的种类、域和符号性，并采用声明的总宽度和形状。切片采用后缀形状，有原平坦结果视图时用 `assign(sliced)` 保留原结果类型。改写后重算 SCC。
- **条件**
  - 运算须在透明读展开后检测出的循环 SCC 内。规范化要求索引数为 1 至状态秩，含两端，超出时报错。
  - 按 GRH 定义，`regSymbol` 须指向寄存器声明，单一读结果的值种类和逻辑域分别匹配声明中显式给出的 `valueType` 和 `domain`。结果宽度为声明总宽逐轴除以已索引各轴的长度，形状可平坦或等于未索引的后缀形状。带形状索引按平面整数使用，验证器可给出警告。
  - 每轴只扩展宽度严格小于 `bit_width(轴长-1)+1` 位的有符号索引。重复最高位并拼在原索引高侧，得到同域、无符号的平面索引，使扩展后的负值位模式大于等于轴长。其余索引直接沿用。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　`s` 形状 `[4,2]`、每叶两位。`r=registerReadArrayPort(i){regSymbol=s}` 为四位平坦值，`i=sliceStatic(r){sliceStart=0,sliceEnd=1}` 为两位有符号值，二者成环。分离状态读后得到 `snapshot=registerReadPort(){regSymbol=s}`、`idx=concat(sliceStatic(i){sliceStart=1,sliceEnd=1},i)`、`row=sliceArray(snapshot,idx)`、`r=assign(row)`，`row` 形状为 `[2]`，后续仍会处理组合环。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `expandIndexedRead`、`normalizeGraph`、`cyclicComponents`。
- **相关代码** `lib/dialect/grh/ops.cpp` · `RegisterReadArrayPortDefination::verifyInGraph`、`RegisterReadPortDefination::verifyInGraph`、`SliceArrayDefination::verifyInGraph`。
- **实现说明** GRH 操作定义校验原读、索引读与切片的图内约束。
- **归属与状态**　化简，已实现（推断）。固定分开状态访问和纯选择，使反馈可显式表示为纯组合子图。

### S-18 按静态位映射拆开伪环

- **匹配与结果**　对环内 `assign`、`concat`、`arrayCreate`、`replicate`、`sliceStatic`、已知合法偏移的 `sliceDynamic` 和已知合法坐标的 `sliceArray` 建立结果区间到输入区间的映射。物化时片段直接取对应源，单片复用原操作，多片由原操作按高至低 `concat` 保留原结果和类型。跨域转接用单输入 `concat`，同域用 `assign`。新片段为同域无符号平面值，保留可用来源。
- **条件**
  - 投影要求单结果正宽 Logic。`assign` 单输入且等宽。`concat`／`arrayCreate` 各输入为正宽 Logic，总宽等于结果宽度。按高位到低位依次取 `concat` 的输入、逆序取 `arrayCreate` 的输入。`replicate` 单输入，其正宽度可整除结果宽度。
  - 静态位切片需要两个整数属性 `sliceStart`、`sliceEnd`，起点非负，终点大于等于起点，含两端的长度等于结果宽度。动态位切片有两个操作数，获证常量偏移在 `0…输入宽度−结果宽度` 内，含两端。
  - 静态数组切片的索引数不得超过数组秩。所有前缀坐标须获证为非负且小于对应轴长。逐轴计算 `stride/=轴长`、`offset+=坐标×stride`，元素 0 在最低位。三种切片所选的整段均须在输入范围内。
  - 常量偏移至多检查 16 层定义，穿透等宽单输入 Logic `assign`。在生产者宽度、符号性下调整字面值，再按最终索引的符号性解释。缺定义、缺少字符串字面值、解析失败、X/Z 或有符号负值均无法证明常量。超过 64 个有效位的已知非负值饱和到 `UINT64_MAX`。
- **物化判据**　只为能建投影的 SCC 内结果维护切点。映射两端都可建投影时，在映射区间内部双向传播切点至闭包。新增内部切点、不可达数组行、数组更新或没有数据位映射的 `Shift` 投影均可使整个 SCC 的 `SplitPlan::useful` 置真，包括 S-19 的全符号位填充和 `mod(data,1)`。此时物化其中所有已规划投影并重算 SCC。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　`a=arrayCreate(x,h)` 的形状为 `[2]`，`x,h` 均为两位，`low=sliceArray(a,1'b0)`，`h=bitNot(low)` → `p0=assign(x)`，`p1=assign(h)`，`low=assign(p0)`，`h=bitNot(low)`，`a=concat(p1,p0)` 保留原形状。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `arrayOffset`、`planProjection`、`planSplit`、`Materializer::split`、`Materializer::view`、`Materializer::forward`、`Materializer::project`、`Materializer::emit`、`ValueSources::copy`、`normalizeGraph`。
- **相关代码** `lib/transform/constant_index.hpp` · `boundedConstantIndex`、`constantIndexImpl`。
- **实现说明** 切点和物化使用共享的有界常量下标判定。
- **归属与状态**　化简，已实现（推断）。用更精确的固定位依赖显式表示拼接、复制和已定位的切片，可引入别名及拼接以保留整值接口。

### S-19 常量移位与二次幂除余的静态位投影

- **匹配与结果**　为环内静态 `shl`、`lShr`、`aShr` 建立移位后的输入位映射。无输入映射的片段填零，或在带符号输入的 `aShr` 中转接／复制符号位。`div(data,2^k)` 采用逻辑右移的位映射，`mod(data,2^k)` 仅使用低 `k` 位，其余填零。除数为 1 时余数全零。
- **条件**
  - 单结果正宽 Logic，恰有两个操作数，数据与结果等宽。与 S-18 共用 SCC 物化判据。
  - 移位量以 S-18 的有界常量解析取得。实际位移 `min(移位量,结果位宽)` 严格小于结果位宽时才有数据位映射。`aShr` 同时满足数据带符号且位移非零时，用最高位填充。静态移位的数据与结果可跨域，映射片段按 S-18 转接。
  - 除余的数据须无符号，两输入须二态，除数宽度 ≤ 结果宽度。`constantIndex` 取出的除数须为已知非负、可用 `uint64_t` 表示且恰有一个置位。允许值非负的有符号除数。`k=0` 时 `div` 转接全部数据，`mod` 无数据位映射。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　`q:u4=shl(d,3'd2)`，`tap:u2=sliceStatic(q){sliceStart=0,sliceEnd=1}`，`d:u4=concat(tap,x)`，输入 `x:u2`。拆分后 `q0=constant(2'd0)`、`tap=assign(q0)`、`d0=assign(x)`、`d1=assign(tap)`、`q1=assign(d0)`、`d=concat(d1,d0)`、`q=concat(q1,q0)`。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `planProjection`、`planSplit`、`Materializer::split`、`Materializer::project`、`Materializer::view`、`Materializer::forward`、`Materializer::constant`。
- **相关代码** `lib/transform/constant_index.hpp` · `constantIndex`、`boundedConstantIndex`、`constantIndexImpl`。
- **归属与状态**　化简，已实现（推断）。以固定的静态连线和填充替代求值并暴露真实的位依赖。

### P-121 逐位运算按片段执行

- **动作**　对环内 `bitAnd`、`bitOr`、`bitXor`、`bitXnor`、`bitNot` 的每个结果片段，以同一运算处理对应的输入片段。多片按高至低拼接为整值原结果。
- **依据**　单结果正宽 Logic，所有输入为与结果等宽的 Logic。按操作定义，`bitNot` 为一输入，其余为两输入。沿一一对应的位区间双向传播切点，按 S-18 的 SCC 物化判据决定是否改写。
- **约束**　片段保留逻辑域，整值保留类型和结果身份。所拆运算为纯操作，拆后重算 SCC。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　两位 `a=concat(hi,x)`、`b=bitXor(a,c)`，`hi=sliceStatic(b){sliceStart=0,sliceEnd=0}`，`x` 为一位输入、`c=constant(2'b01)` → `a0=assign(x)`、`a1=assign(hi)`、`b0=bitXor(a0,c[0])`、`b1=bitXor(a1,c[1])`、`hi=assign(b0)`、`a=concat(a1,a0)`、`b=concat(b1,b0)`。`c[0]` 和 `c[1]` 由静态切片取得。
- **归属与状态**　分图，待迁移至分图（推断）。各片分别执行可能增加运算，执行收益取决于活动率和分区。当前仅按 SCC 位依赖处理。
- **迁移阻碍**　S-18 重算 SCC 时读取逐位运算物化后的片段边。需先用只读位依赖分析重现这些边，再保留消环和 S-20 收缩所需的最小物化。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `planProjection`、`planSplit`、`Materializer::split`、`Materializer::view`、`Materializer::project`、`normalizeGraph`。

### P-122 整值多路选择按片段执行

- **动作**　将环内 `mux(sel,t,f)` 的两支按相同位区间拆开，各片段共用原选择器，再拼回原结果。
- **依据**　恰有三个操作数和一个正宽 Logic 结果。选择器一位，两分支与结果等宽。沿两支的一一位关系传播切点，选择器直接复用，按 S-18 的 SCC 物化判据决定是否改写。
- **约束**　保留原选择器及其逻辑域和选择语义。所拆运算为纯操作，拆后重算 SCC。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　`pack:u2=concat(tap,x)`，`y:u2=mux(en,pack,c)`，`tap:u1=sliceStatic(y){sliceStart=0,sliceEnd=0}`。`en` 和 `x` 为一位输入，`c:u2=constant(2'b01)`。拆分后 `y0=mux(en,x,c[0])`，`y1=mux(en,tap,c[1])`，`tap=assign(y0)`，`y=concat(y1,y0)`，同时保留 `pack` 的原结果。`c[0]` 和 `c[1]` 由静态切片取得，例中省略等宽别名。
- **归属与状态**　分图，待迁移至分图（推断）。按片复制选择运算，执行收益取决于活动率和分区。当前仅按 SCC 位依赖处理。
- **迁移阻碍**　S-18 重算 SCC 时依赖各片的真臂、假臂及公共选择器边。需先让独立位依赖分析表达这三类边，并保留解除伪环所需的最小物化。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `planProjection`、`planSplit`、`Materializer::split`、`Materializer::view`、`Materializer::project`、`normalizeGraph`。

### P-123 动态数组读取重组为片段数组

- **动作**　对环内未获得静态偏移的 `sliceArray(base,i0,…)`，从每个可达行提取同一结果片段，高行至低行拼成原索引前缀形状的新数组。不可达行共享该片段宽度的零值。沿用原索引读取，若片段结果带形状，先读平面值，再转接到原形状。
- **依据**
  - `arrayOffset` 未得到静态偏移时进入本路径，包括至少一轴无法证明为常量、已知坐标单轴越界两种情形。已获得合法坐标时走 S-18 的静态映射。
  - 单结果正宽 Logic，索引数为 1 至数组秩。基值位宽为结果宽度的正整数倍，沿索引前缀逐轴除以轴长后等于结果宽度。原操作的 GRH 校验还要求结果形状等于未索引的后缀形状。
  - 可达行从 0 起，逐轴计算 `旧行号×轴长+下标`。已知轴取有界常量。未知轴宽 `w<31` 位时取 `0…2^w−1`，其余取 `0…总行数−1`，两端均含。每步按 `[0,总行数)` 裁剪展平行号，允许保守包含单轴界外下标。按 S-18 的 SCC 物化判据决定是否改写。
- **约束**　保留前缀坐标几何和原索引，重算 SCC。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　`a=arrayCreate(x0,x1,x0,feedback)`，`a` 形状 `[4]`、每叶一位，`r=sliceArray(a,idx)`，`feedback=bitNot(r)`，`x0`、`x1`、`idx` 为一位二态输入。`idx` 可取 0 或 1。省略等宽别名后，`a_read=concat(z,z,x1,x0)`，`z=constant(1'd0)`，`r=sliceArray(a_read,idx)`，`a=concat(feedback,x0,x1,x0)` 保留原形状。
- **归属与状态**　分图，待迁移至分图（推断）。按片构造数组和读取，执行收益取决于活动率和分区。当前依据 SCC 和索引可达范围处理。
- **迁移阻碍**　S-18 重算 SCC 时依赖片段数组只读可达行形成的边。需先独立表达可达行和原索引依赖，并保留解除伪环所需的最小物化。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `arrayOffset`、`possibleArrayRows`、`planProjection`、`planSplit`、`Materializer::split`、`Materializer::view`、`Materializer::project`、`Materializer::forward`、`Materializer::constant`、`normalizeGraph`。
- **相关代码** `lib/transform/constant_index.hpp` · `boundedConstantIndex`、`constantIndexImpl`。

### P-124 有序数组更新拆为每片段的选择链

- **动作**　环内 `combArrayUpdate(base,enable0,indices0…,data0,…){indexCounts}` 按坐标将每组数据映射到一个数组区间。跳过使能已知为 0 或任一坐标已知越界的组。对每片从后向前搜集覆盖该片的组，遇最后一个静态无条件覆盖时用其数据替代基值并截去更早更新。其余组按原顺序构造 `mux(guard,payload,prior)`、每个动态轴以 `eq(index,coordinate)` 逐项与原使能相与。无须选择时直接转接。
- **依据**
  - 单结果正宽 Logic。基值为有效的有形状 Logic，结果与基值类型完全相同。`indexCounts` 必须为非空整数列表，每项为零至秩，操作数须恰好是基值及列表指定的全部 `enable,indices…,data` 组。零索引组选中整数组。布局或类型校验失败时报错。
  - 使能为无符号一位标量 Logic，索引为无符号正宽标量 Logic。基值二态时两者须二态，数据须与选中后缀的完整类型一致。
  - 使能以无饱和的 `constantIndex` 识别 0 和 1。按 S-18 的有界常量识别索引，动态轴宽 `w<63` 位时遍历 `[0,min(轴长,2^w))`，其余遍历整轴。数组更新本身即可触发该 SCC 的物化，包括所有更新组均被跳过时。
- **约束**　保留更新顺序和片段内的数据对应关系。四态路径使用 `eq`、`bitAnd` 和 `mux` 表达原条件。更新对象为纯组合数组值，拆后重算 SCC。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　`old0=sliceArray(a,1'b0)`，`a=combArrayUpdate(a,1'b1,1'b0,old0,1'b1,1'b0,x,1'b1,1'b1,y){indexCounts=[1,1,1]}`，`a` 为形状 `[2]` 的二态无符号 Logic，`old0,x,y` 为同类型的单叶值 → `a0=assign(x)`、`a1=assign(y)`、`a=concat(a1,a0)`，`old0=assign(a0)`。若末尾再有动态组 `(en,i,d)`，把 `indexCounts` 改为 `[1,1,1,1]`，三者均为一位同域无符号输入，第 0 片改为 `a0=mux(bitAnd(en,eq(i,1'b0)),d,x)`。
- **归属与状态**　分图，待迁移至分图（推断）。展开可增加比较和选择，执行收益取决于活动率和分区。当前依据 SCC 与静态地址范围处理。
- **迁移阻碍**　S-18 依赖最后静态无条件覆盖截断旧值依赖后的图。需先在只读分析里按更新顺序建立基值、数据、使能和索引边，并保留解除伪环所需的最小物化。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `planArrayWrites`、`planProjection`、`planSplit`、`Materializer::split`、`Materializer::project`、`Materializer::update`、`Materializer::view`、`Materializer::forward`、`Materializer::constant`、`normalizeGraph`。
- **相关代码** `lib/dialect/grh/ops.cpp` · `verifyCombArrayUpdate`、`CombArrayUpdateView`、`checkEntry`；`lib/transform/constant_index.hpp` · `constantIndex`、`boundedConstantIndex`、`constantIndexImpl`。

### P-125 二态算术按低位前缀求值

- **动作**　环内 `add`、`sub`、`mul` 的每个结果片段 `[lo,hi)` 分别用两输入的低 `min(hi,输入宽度)` 位求 `hi` 位前缀。`lo=0` 时直接得到片段，其余做静态切片 `[lo,hi-1]`。输入前缀恰好由多个已有片段覆盖时，按高至低拼出输入前缀。
- **依据**　两输入均为正宽二态 Logic，单结果为正宽 Logic。每条输入映射覆盖 `min(输入宽度,结果宽度)` 个低位，由 S-18 的 SCC 物化判据和实际切点决定前缀数。
- **约束**　四态算术输入中的高位 X/Z 可能影响低位，因此四态输入保留整值依赖。所拆运算为纯操作，拆后重算 SCC。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　`a:u2=concat(tap,x)`、`p:u4=mul(a,c)`、`tap:u1=sliceStatic(p){sliceStart=0,sliceEnd=0}`，`x:u1` 为输入、`c:u2=constant(2'b11)`。省略等宽别名后，`p0:u1=mul(x,c[0])`、`tap=assign(p0)`、`pp2:u2=mul(concat(tap,x),c)`、`pp4:u4=mul(concat(tap,x),c)`、`p1=pp2[1]`、`pHigh=pp4[3:2]`、`p=concat(pHigh,p1,p0)`。位段由静态切片取得，两个宽前缀各自从 `a` 的片段重拼输入，原 `a` 整值仍保留。
- **归属与状态**　分图，待迁移至分图（推断）。多个片段可能重算低位算术，执行收益取决于活动率和分区。当前仅按 SCC 位依赖处理。
- **迁移阻碍**　S-18 重算 SCC 时依赖物化后的低位前缀边。需先独立表达各前缀依赖和四态整值回退，再保留解除伪环所需的最小物化。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `planProjection`、`planSplit`、`Materializer::split`、`Materializer::view`、`Materializer::project`、`normalizeGraph`。

### P-126 动态移位与位切片使用可达窗口

- **动作**　环内 `shl(data,offset)`、`lShr(data,offset)`、`sliceDynamic(data,offset)` 的每个结果片段只读可到达该片段的数据窗口，沿用原偏移。窗口比结果片段宽时，移位后以静态切片取对应位段。动态切片总是直接以片段宽度作 `sliceWidth`。
- **依据**
  - 单结果正宽 Logic，恰有两个操作数且均为正宽 Logic。偏移经 S-18 的有界常量识别未得值。已知但越界的 `sliceDynamic` 偏移和偏移未获证的 `aShr` 均跳过本投影。
  - `shl`、`lShr` 要求数据和结果等宽同域。`sliceDynamic` 要求结果宽度 ≤ 数据宽度。偏移宽 `w<31` 位时，最大偏移为 `min(数据宽度,2^w−1)` 位，其余取数据宽度。
  - 对 `[lo,hi)`，左移数据窗口为 `[max(0,lo−最大偏移),hi)`，逻辑右移或动态切片为 `[lo,min(数据宽度,hi+最大偏移))`。
- **约束**　仅当数据也可建投影时，为数据和结果建立双向切点传播边。边两端的整值外端点也会参与传播，新增目标切点始终限于宽度内侧。物化由 S-18 的判据控制，拆后重算 SCC。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　两位 `a=concat(tap,x)`、`r=shl(a,k)`、`tap=sliceStatic(r){sliceStart=0,sliceEnd=0}`，`x,k,tap` 均为一位 → `r0=shl(x,k)`、`tap=assign(r0)`、`a=concat(tap,x)`、`shifted=shl(concat(tap,x),k)`、`r1=sliceStatic(shifted){sliceStart=1,sliceEnd=1}`、`r=concat(r1,r0)`。例中省略等宽别名。
- **归属与状态**　分图，待迁移至分图（推断）。按窗口可引入多次移位或切片，执行收益取决于活动率和分区。当前依据 SCC、位宽和偏移的静态可达范围处理。
- **迁移阻碍**　S-18 重算 SCC 时依赖物化后的可达窗口和偏移边。需先独立计算窗口、切点及偏移依赖，再保留解除伪环所需的最小物化。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `dynamicShiftPlan`、`planProjection`、`planSplit`、`AddedCuts::add`、`Materializer::split`、`Materializer::view`、`Materializer::project`、`normalizeGraph`。
- **相关代码** `lib/transform/constant_index.hpp` · `boundedConstantIndex`、`constantIndexImpl`。

### S-20 纯组合强连通分量收缩为固定点

- **匹配与结果**　对透明读展开、索引读分离和位投影后剩余的每个最大循环 SCC，生成 `grhsim.fixedPoint(in0,…){bodyGraph=…}`。外部输入去重。被分量外使用、绑定图端口、登记为 FIRRTL 外部实例端口或带声明符号的结果保留外图身份，其余结果只留在私有子图。子图边界按顺序命名 `in0…`、`out0…`，操作和值保留来源位置，汇总运算来源并转移私有值来源。
- **条件**
  - 数据依赖图上的多节点 SCC 或自环。成员须是已注册的纯操作，禁止嵌套固定点。子图写 `f54.fixedPointBody=true`。
  - 阶段一 `verify` 要求子图存在、区别于外图、未列为顶层图、在当前外图中只有一个所有者，且无 SemanticTree、inout 或声明。
  - 子图输入按顺序命名为 `in0`、`in1` 等，须与外图操作数逐项同型且数量一致。输入绑定到无定义且有内部使用的值，内外两侧均要求唯一。子图输出按顺序命名为 `out0`、`out1` 等，须与外图结果逐项同型且数量一致，并绑定不同的内部已定义值。输入与输出均可为空。
  - 每个成员须通过操作定义和图内校验，所有操作数均为本子图内已定义或已绑定输入的值。全部值类型有效，且所有成员恰好构成一个循环 SCC。
- **开关与默认**　随规范化 pass 自动执行。
- **例子**　`x:u1` 为输入，`u:u1=bitXor(x,v)`，`v:u1=bitNot(u)`，`y:u1=assign(u)` 为输出。收缩后外图为 `u=fixedPoint(x){bodyGraph=B}`、`y=assign(u)`。私有 `B` 内 `u'=bitXor(in0,v')`、`v'=bitNot(u')`，一位输出 `out0` 绑定 `u'`，一位输入 `in0` 对应外部 `x`。
- **代码位置** `lib/transform/grhsim-simplify/normalize.cpp` · `cyclicComponents`、`externalValue`、`collectBoundary`、`fillBody`、`prepareContraction`、`normalizeGraph`、`ValueSources::copy`、`ValueSources::erase`、`ValueSources::publish`、`verifyFixedPoint`；`lib/transform/grhsim-simplify/passes.cpp` · `StageOperation::verify`；`lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph`；`lib/transform/grhsim-simplify/eliminate.cpp` · `externalPortValues`。
- **实现说明** `StageOperation::verify` 对接操作定义校验，`verifyGraph` 调用并检查所有者，`externalPortValues` 枚举端口。
- **归属与状态**　化简，已实现（推断）。每个残余循环用固定的规范形式表示，共同收敛的成员及出入边界在图上显式可见。固定点内部的后续调度属于分图和发射。

## 消除 · grhsim-simplify-eliminate

### S-21 删除不可达运算和值

- **匹配与结果**　以除 Pure／ReadState 外的运算和已声明运算为运算根，以端口、已声明值和可解析外部实例端口为值根。保留活值的定义、活运算的全部操作数和结果。删除其余运算及值，并清理已删值的 `f54.value-sources` 和 `f54.value-activities` 记录。
- **条件**　图须已导入，并选中为 pass 的目标图。运行顺序为先删除、再折常量，发生折叠后再次删除。
  - 默认可单独删除失去定义和使用的未保留值，即使本批没有待删运算。
  - 启用 `-require-dead-operation` 时，两次删除均须有待删运算。
  - 删除沿依赖回溯。若删除后仍有外图环，后续折叠会报错。
- **开关与默认**　直接 pass 的 `-require-dead-operation` 默认关。F54 Python 的 `optimization_loop` 每次调用 `eliminate` 都显式打开，Make 沿用该驱动，无对应变量。
- **例子**　`dead = bitXor(a:u8,b:u8)` 仅定义未声明且无使用的临时值 `dead`，输出为 `out = add(a,c:u8)`。删去 `bitXor` 和 `dead`，保留端口 `a`、`b`、`c` 及 `out = add(a,c)`。启用 `-require-dead-operation` 时，批次只有无定义的死值则保留这些值。
- **代码位置** `lib/transform/grhsim-simplify/passes.cpp` · `makeSimplifyPass`、`StagePass::run`；`lib/transform/grhsim-simplify/eliminate.cpp` · `eliminateGraph`、`eliminateDeadCode`、`externalPortValues`、`pruneValueMetadata`。
- **归属与状态**　化简，已实现。删除不会新增或复制运算，根和依赖静态决定，与分区无关。

### S-22 折叠全常量的纯运算

- **匹配与结果**　按拓扑层求值。把全常量操作数的单结果纯运算原地替换为 `constant`，保留结果 ID、逻辑类型和 `f54.source`、`f54.activity`、FIRRTL 来源属性。按结果宽度和符号性写 `constValue`，全已知值用十六进制，含未知位的值用二进制，两态结果先将 X/Z 展平为零。后续死代码消除回收多余的输入常量。
- **条件**　已导入的外图须在初次删除后无环。常量定义先登记字面值，待折叠运算另须满足以下条件。
  - 运算符号未声明，恰有一个结果，至少有一个操作数，效果为 Pure。排除 `fixedPoint`、`sliceStatic`、`sliceDynamic`、`caseEq/Ne`、`wildcardEq/Ne`。结果可为受保护值，其 ID 保留。
  - 输入与结果均为无形状 Logic，宽度至多 4096 位。每个输入须有可解析的常量字面值或由前序折叠得到。字面值排除空串和以 `"` 或 `$` 开头的文本，数值解析异常会使 pass 报错。
  - 至少一个操作数恰有一次使用，值未受 S-23 所列保护，有定义且定义运算的符号未声明。
  - 算术和二元位运算的结果宽度至多为较宽操作数的位宽，`bitNot` 和移位结果宽度至多为首操作数的位宽，`mux` 两臂位宽与结果相同。`replicate` 还须有正整数 `rep`。求值器须返回结果。
- **覆盖运算**　`add/sub/mul/div/mod`，`eq/ne/lt/le/gt/ge`，`bitAnd/Or/Xor/Xnor/Not`，`logicAnd/Or/Not`，`reduceAnd/Or/Xor/Nand/Nor/Xnor`，`shl/lShr/aShr`，`assign`、`concat`、`replicate`、`mux`。共享求值器的系统函数分支仅接受 `grh.systemFunction` 的 `clog2`，导入后是 `grhsim.systemFunction`。`arrayCreate` 的结果和 `sliceArray` 的基值有形状，在此受无形状条件约束。
- **开关与默认**　执行 `eliminate` 即启用。F54 Python 固定在优化循环调用，Make 沿用其默认。`-require-dead-operation` 作用于 S-21 的两次死代码删除。
- **例子**　两个未保护临时常量 `x:u8 = constant(8'h3)`、`y:u8 = constant(8'h4)` 各只被 `out:u8 = add(x,y)` 使用一次。先得到 `out:u8 = constant(8'h7)`，再删除 `x`、`y` 的定义和值。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `eliminateGraph`、`foldConstants`、`topologicalLevels`、`literal`、`protectedValues`。
- **相关代码** `lib/transform/const_fold.cpp` · `detail::evaluateLogicOperation`、`foldOperation`、`isFoldable`。
- **归属与状态**　化简，已实现。折叠使至少一个输入定义可由死代码消除回收。

## 共享 · grhsim-simplify-share

### S-23 共享完全等价的单结果运算

- **匹配与结果**　同一拓扑层内按运算种类、按序排列的代表操作数、完整结果类型和语义属性判等。以当前已登记的等价代表中结果 ID 索引最小者替换可删结果，重连后移除重复定义、结果和该值的图级注记。`f54.source`、`f54.activity` 和 FIRRTL 来源属性不参加等价比较。
- **条件**　已导入的外图须无环。
  - 运算恰有一个结果，注册定义允许 CSE，效果为 Pure 或 ReadState，运算符号未声明，并且种类不是 `fixedPoint`。
  - 被替换结果须未受保护，且本层已登记完全等价的代表。符合候选条件的受保护结果可登记为代表。
  - 输入、输出、双向端口、已声明值、可解析外部实例端口值，以及用作 `edgeDetect` 或 `fixedPoint` 操作数的值均受保护。
- **开关与默认**　执行 `share` 即启用。F54 Python 固定在优化循环调用，Make 沿用其默认。
- **例子**　两条 `x:u8 = add(a:u8,b:u8)`、`y:u8 = add(a,b)` 中，`x`、`y` 都是临时值，且 `x` 的定义先进入当前层的代表表。`out:u8 = bitXor(x,y)` 变为 `out = bitXor(x,x)`，删除 `y` 和第二条 `add`。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `shareGraph`、`topologicalLevels`、`cseCandidate`、`expressionHash`、`equivalent`、`canonical`、`semanticAttribute`、`protectedValues`、`commitAliases`、`pruneValueMetadata`。
- **相关代码** `lib/core/op_definition.cpp` · `canCseOperation`；`lib/core/wolvrix.cpp` · `Graph::replaceAllUses`。
- **归属与状态**　化简，已实现。现有实现以拓扑层为代表表边界。

## 化简表达式与读取 · grhsim-simplify-cheapen

本节规则直接运行 `cheapen` 时均启用，须先完成阶段一导入，别名和读选择遍历要求外图无环。F54 Python 驱动每轮执行此 pass，Make 入口随驱动，无逐规则开关。S-71～S-73 按每个运算固定成本 `1` 比较，等成本时允许改写。入口见 `lib/transform/grhsim-simplify/passes.cpp` 的 `StagePass::run`、`scripts/f54/simplify.py` 的 `run_simplify`、`optimization_loop` 和 `scripts/f54/simplify.mk` 的 `F54_RUN_STAGE1`。

### S-24 转接无变化的赋值、单输入拼接及单份复制

- **匹配与结果**　把 `assign(x)`、单操作数 `concat(x)` 和 `replicate(x, rep=1)` 的结果转接到 `x` 的代表值，压缩转接链，删除被替换的运算和值。
- **条件**　以下通用转接条件同样适用 S-25 至 S-29。按外图拓扑层查找，运算为未声明的单结果纯运算，排除 `fixedPoint`，结果未受 S-23 所列保护。替代值与结果的种类、位宽、符号、逻辑域和 shape 一致。
- **开关与默认**　见本节入口约定。
- **例子**　`x:u8` 输入，`a:u8 = assign(x)`、`b:u8 = concat(a)`、`t:u8 = replicate(b,rep=1)` 均为临时定义，输出 `out:u8 = bitXor(t,k:u8)`。改写为 `out = bitXor(x,k)`，删除三个中间定义。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`topologicalLevels`、`protectedValues`、`cheaperOperand`、`canonical`、`compress`、`commitAliases`。
- **相关代码** `lib/core/wolvrix.cpp` · `Graph::sameValueType`、`Graph::replaceAllUses`。
- **归属与状态**　化简，已实现。

### S-25 删除确定的多路选择

- **匹配与结果**　`mux(cond,yes,no)` 两臂的代表值相同时转接到该值。选择端的代表值为已知常量时，按 OR 归约是否为真转接到对应臂。
- **条件**　S-24 的通用转接条件。先检查两臂的代表值，命中后只对该候选做完整类型检查。两臂代表值不同时，选择端的代表值须由 `constant` 直接定义，类型为标量 Logic、位宽至多 4096 位。`literal` 排除空串和以 `"` 或 `$` 开头的文本。按声明位宽与符号调整后，二态值将 X/Z 投影为零，随后须无未知位。
- **开关与默认**　见本节入口约定。
- **例子**　`a:u8`、`b:u8` 为输入，`c0:u1 = constant(1'b0)`。临时 `tmp:u8 = mux(c0,a,b)` 的消费者 `out:u8 = bitXor(tmp,a)` 改成 `out = bitXor(b,a)` 并删除 `tmp`。若 `tmp = mux(c:u1,a,a)`，则改为 `out = bitXor(a,a)`。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheaperOperand`、`literal`。
- **实现说明** 转接路径见 S-24。
- **归属与状态**　化简，已实现。

### S-26 消除等宽静态切片或对齐到拼接整字段的切片

- **匹配与结果**　从零起点取源值全宽时转接到源值的代表值。若该代表值由 `concat` 定义，从最低位对应的末操作数往前找，对齐到单一字段完整宽度时返回该字段的代表值。
- **条件**　S-24 的通用转接条件。两种形式均可处理四态值。进入切片转接分支后，`sliceStart` 缺失或类型不是整数时会报错。
  - 全宽形式优先。`sliceStart = 0` 且源代表值和结果等宽时直接选源，交给通用的完整类型检查。
  - 整字段形式要求源代表值由 `concat` 定义，`sliceStart >= 0`，字段起点等于 `sliceStart`，字段宽度等于结果宽度。扫描越过起点即停止。
  - 两种形式均以 `sliceStart` 和结果宽度判断。S-46 的构造提取另外校验 `sliceEnd`，且在本规则前运行。
- **开关与默认**　见本节入口约定。
- **例子**　临时 `y:u8 = sliceStatic(x:u8,start=0,end=7)` 转接为 `x`。另设 `hi`、`lo`、`y` 均为八位无符号四态 Logic，`p` 为十六位无符号四态 Logic。`p = concat(hi,lo)` 后，临时 `y = sliceStatic(p,start=8,end=15)` 转接为 `hi`，其消费者 `out = bitXor(y,lo)` 改用 `bitXor(hi,lo)`。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheaperOperand`。
- **实现说明** 转接路径见 S-24。
- **归属与状态**　化简，已实现。

### S-27 消除单个位归约和幂等二元运算

- **匹配与结果**　`reduceAnd/Or/Xor` 的单个位操作数直接成为结果。`bitAnd/Or(x,x)` 以及单个位 `logicAnd/Or(x,x)` 都转接到 `x`，二元形式比较操作数的代表值。
- **条件**　S-24 的通用转接条件。结果及原操作数均为二态标量 Logic。归约恰有一个操作数，原操作数宽度为 1。幂等分支恰有两个操作数，`logicAnd/Or` 的共同代表值宽度为 1。
- **开关与默认**　见本节入口约定。
- **例子**　临时 `t:u8 = bitAnd(a:u8,a)` 且 `out:u8 = bitXor(t,b:u8)`，改写后 `out = bitXor(a,b)`。临时 `v:u1 = reduceXor(c:u1)` 转接到 `c`。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheaperOperand`。
- **实现说明** 转接路径见 S-24。
- **归属与状态**　化简，已实现。

### S-28 消去二元运算的单位元

- **匹配与结果**　`bitOr/bitXor/add(x,0)`、`mul(x,1)`、`bitAnd(x,全一)`，以及单个位 `x` 的 `logicOr(x,0)`、`logicAnd(x,已知非零值)` 均可转接到 `x`，也可交换两端。`sub/shl/lShr/aShr(x,0)` 仅接受右侧为零。
- **条件**　S-24 的通用转接条件。结果和两个原操作数均为二态标量 Logic。
  - 用 `literal` 解析常量操作数的代表值，位宽至多 4096 位。X/Z 投影为零后再判位模式。`one` 要求转换为 `uint64_t` 后等于 1。
  - `bitAnd` 的全一常量位宽至少等于 `x` 的位宽。逻辑运算的另一端代表值须为一位。
  - S-27 的幂等分支优先。随后先以右操作数为常量试单位元和 S-29 的吸收元，没找到候选才交换两端再试。已有候选由外层做完整类型检查，类型不合即放弃这条运算。
- **开关与默认**　见本节入口约定。
- **例子**　`t:u8 = shl(x:u8,8'h00)`、`u:u8 = bitAnd(t,8'hff)`、`v:u8 = mul(8'h01,u)` 均为临时定义，三个字面量各由 `constant` 定义。消费者 `out = bitXor(v,y:u8)` 改为 `out = bitXor(x,y)`。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheaperOperand`、`literal`、`zero`、`one`、`allOnes`。
- **实现说明** 转接路径见 S-24。
- **归属与状态**　化简，已实现。

### S-29 以已有吸收常量替代二元运算

- **匹配与结果**　`mul(x,0)`、`bitAnd(x,0)` 和 `bitOr(x,全一)` 转接到相应常量值，允许常量在任一端。
- **条件**　沿用 S-28 的二态、标量、操作数个数、常量解析及候选顺序。`zero`、`allOnes` 检查 X/Z 投影为零后的位模式。`bitOr` 在选候选时即检查常量与结果的完整类型。`mul`、`bitAnd` 的零吸收元由外层检查常量与结果的完整类型，同一端先试单位元。
- **开关与默认**　见本节入口约定。
- **例子**　`z:u8 = constant(8'h00)`，临时 `t:u8 = mul(a:u8,z)`，`out = bitXor(t,b:u8)`。改写为 `out = bitXor(z,b)`，删除 `t` 及 `mul`。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheaperOperand`、`literal`、`zero`、`allOnes`。
- **实现说明** 转接路径见 S-24。
- **归属与状态**　化简，已实现。

### S-30 把生产者结果接到已声明的复制目标

- **匹配与结果**　`named = assign(t)` 把生产者的唯一结果换为 `named`，转接 `t` 的全部使用，删除 `assign` 和 `t`，按名称清理被删值的来源和活动率元数据。启用详细来源时将复制运算的 FIRRTL 来源并入生产者。
- **条件**　`assign` 符号未声明。目标值符号已声明且目标不是输入，源未受 S-23 所列保护且与目标完整类型一致。生产者有且仅有一个结果，种类允许 CSE、效果为纯计算或状态读，排除 `assign`。同源有多个合格目标时按操作列表选第一个。
- **开关与默认**　见本节入口约定。详细来源由 `F54_PROVENANCE` 控制，见开关清单。
- **例子**　临时 `t:u8 = bitXor(a:u8,b:u8)`、已声明输出值 `y:u8 = assign(t)`、`out:u8 = add(t,k:u8)`。改写为 `y = bitXor(a,b)`、`out = add(y,k)`，保留 `y` 的 ID。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`removeNamedCopies`、`protectedValues`、`pruneValueMetadata`。
- **相关代码** `lib/core/op_definition.cpp` · `canCseOperation`；`lib/core/wolvrix.cpp` · `Graph::replaceResult`、`Graph::replaceAllUses`、`detail::mergeFirrtlProvenance`。
- **归属与状态**　化简，已实现。

### S-46 从拼接的单一字段提取位段

- **匹配与结果**　两态 `sliceStatic(concat(...),start,end)` 的范围落在一个字段内时，改为从该字段相对偏移切片。取整字段时，结果未保护且完整类型一致则直接转接，否则原地改为 `assign` 留原结果。沿等宽、同逻辑域的 Logic `assign` 链查找拼接，链上可改变符号或 shape。
- **条件**
  - 拼接非空，结果和各字段为二态 Logic，各字段位宽为正，其和等于拼接宽度。最低位从拼接末操作数计，切片须完整落在一个字段内。
  - 切片结果为二态 Logic，切片运算符号未声明。`0 <= sliceStart <= base.width - result.width`，`sliceEnd = sliceStart + result.width - 1`。
  - 字段的定义不能是该切片。须缩窄相对底层构造的取值宽度，或改用不同于原基值的字段。
- **开关与默认**　见本节入口约定。
- **例子**　`p:u16 = concat(h:u8,l:u8)`，`out:u4 = sliceStatic(p,start=10,end=13)`，改为 `out = sliceStatic(h,start=2,end=5)`，仅供此处的未保护 `p` 可按 S-48 回收。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`rewriteAssemblies`、`assemblyLayouts`、`bitsView`、`throughViews`、`extractionOffset`、`fieldSlice`、`protectedValues`、`setExtraction`、`setCopy`、`commitAliases`。
- **归属与状态**　化简，已实现。静态定位字段，切片等量替换或删除，无活动率或分区取舍。

### S-47 直用数组构造的静态字段

- **匹配与结果**　`sliceArray(base,index...)` 对 `arrayCreate` 或 `concat` 做静态取值时，改取单一字段或其相对静态切片。`sliceStatic` 对 `arrayCreate` 也可定位单一字段。查找两种底层构造时均可沿 S-46 的等宽 `assign` 视图。整字段按 S-46 的类型和保护条件转接或改为 `assign`。原地替换数组读时清除旧下标证明。
- **条件**　沿用 S-46 的布局、保护和匹配约束，数组构造按操作数顺序从低位计。`sliceArray` 使用原基值的 shape，索引数至多为秩。每轴索引须是 `literal` 可解析的至多 4096 位标量 Logic 常量，处理二态 X/Z 后须无未知位、可转为 `uint64_t` 且严格小于轴长度。从基值位宽开始，每轴将步长除以轴长度并加 `index × 步长` 到偏移，末级步长须等于结果宽度，整段落在单一字段内。
- **开关与默认**　见本节入口约定。
- **例子**　`A:logic<16,[2]> = arrayCreate(e0:u8,e1:u8)`，`i:u1 = constant(1'b1)`，临时 `tmp:u8 = sliceArray(A,i)`，`out:u8 = bitXor(tmp,e0)`。改为 `out = bitXor(e1,e0)`，删除数组读，`A` 和 `i` 可按 S-48 回收。若同形状的 `A` 直接由 `concat(e1,e0)` 定义，结果相同。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `literal`。
- **实现说明** 构造提取路径见 S-46。
- **归属与状态**　化简，已实现。形态由静态下标和布局确定，无活动率或分区取舍。

### S-71 将窄切片下推到多路选择的分支

- **动作**　`sliceStatic(mux(c,a,b),lo,hi)` 在原结果位置改为窄 `mux`，各臂取相同范围的位段。可沿等宽视图找到构造中含整段的字段，按相对偏移取值。删除旧宽 mux，符合独占条件的旧臂定义一并删除。启用详细 FIRRTL 来源时，将被删定义的来源合并到改写后的运算，新切片也继承该来源。
- **依据**　每个非直接复用的臂新增一个切片，要求 `新增切片数 <= 1 + 可删臂定义数`。右侧的 `1` 来自删除原宽 mux，原切片运算槽留给窄 mux。直接复用要求字段偏移为 0 且完整类型等于结果。可删臂未保护、定义未声明、仅由旧 mux 使用，且新两臂和条件都无需它。同一旧值只记一次。新切片继承原切片的活动率注记。
- **约束与条件**
  - 未声明的静态切片直接取二态宽 mux，范围满足 S-46 的静态偏移检查且结果严格小于源宽。mux 值未保护、定义未声明且仅供该切片。提交时重查 mux 和独占关系。
  - 两臂为等于 mux 结果宽度的二态标量 Logic，源与切片结果无 shape。若臂内字段的代表值已被前序改写删除，回退到从原臂切片，再计算新增和可删除的代价。
  - 分图后需保持 F54 P1/P2 的可见性和激活。
- **开关与默认**　见本节入口约定。详细来源随 `F54_PROVENANCE` 传播，默认见 S-13。
- **例子**　临时 `a:u16 = concat(aHi:u8,aLo:u8)` 仅供 `m:u16 = mux(c:u1,a,b:u16)`，`m` 仅供 `out:u8 = sliceStatic(m,start=0,end=7)`。改为 `loB:u8 = sliceStatic(b,start=0,end=7)`、`out = mux(c,aLo,loB)`，新增一个切片，删除旧 mux 和 `a` 的构造。两臂都直接取 16 位输入时须新增两个切片，只有旧 mux 可删，保留原式。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`rewriteAssemblies`、`extractionOffset`、`exclusivelyUsed`、`protectedValues`、`assemblyLayouts`、`throughViews`、`fieldSlice`、`canonical`、`setExtraction`。
- **归属与状态**　化简，已实现。P-127 已并入 S-71，旧编号停用。

### S-72 将拼接或数组比较拆成逐字段比较

- **动作**　同类 `concat` 或 `arrayCreate` 的整体 `eq/ne/caseEq/caseNe/wildcardEq/wildcardNe` 拆为同类逐字段比较，跳过代表值相同的字段对。等类用 `bitAnd` 串联，不等类用 `bitOr`。剩 0 对时用常量 `1'h1` 或 `1'h0`，剩 1 对时直接比较该对。保留原结果并删除两侧构造。启用详细 FIRRTL 来源时，两侧构造的来源合并到改写后的运算，新比较和连接运算也继承该来源。
- **依据**　剩 `k` 对时，新增运算数为 `max(0, 2k-2)`，原比较的运算槽保留。新增运算数至多为 `2`，由删除两侧构造抵消。新增运算继承原比较的活动率注记。
- **约束与条件**　原比较未声明，结果宽 1 位、二态。两侧值不同、完整类型相同，均未保护，定义未声明且专供该比较。初筛可沿等宽视图找构造，提交时直接查当前两操作数的布局，要求构造同种、字段数相同且至少 2。布局按低位到高位记录字段，构造和字段均为二态 Logic，各字段位宽为正且总宽度等于构造宽度。对应字段的代表值仍存活、完整类型一致且无 shape。分图后需保持 F54 P1/P2 的可见性和激活。
- **开关与默认**　见本节入口约定。详细来源随 `F54_PROVENANCE` 传播，默认见 S-13。
- **例子**　`L:u16 = concat(aHi:u8,aLo:u8)`、`R:u16 = concat(bHi:u8,bLo:u8)` 为临时值，只供 `out:u1 = eq(L,R)`。改为 `eLo:u1 = eq(aLo,bLo)`、`eHi:u1 = eq(aHi,bHi)`、`out = bitAnd(eLo,eHi)`，两条新增比较抵消两个构造。若有 3 对不同值的同型字段，需新增 4 条运算，保留原式。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`rewriteAssemblies`、`assemblyLayouts`、`throughViews`、`exclusivelyUsed`、`protectedValues`、`canonical`。
- **归属与状态**　化简，已实现。P-128 已并入 S-72，旧编号停用。

### S-48 回收提取改写产生的死构造

- **匹配与结果**　以 S-46、S-47 改写前的基值和各下标的定义为待查项。递归删除失去使用的构造、位级赋值视图和常量及其结果，每删一个定义继续查它的操作数。若图中有 `f54.value-sources` 或 `f54.value-activities`，按被删值的显示名清理对应记录。
- **条件**　值在保护快照中未受保护，当前定义与待查项一致，值仍存在且无使用，定义符号未声明。仅接受 `concat`、`arrayCreate`、`constant` 或输入与结果均为 Logic 且位宽和逻辑域相同的 `assign`。
- **开关与默认**　见本节入口约定。
- **例子**　`A:logic<16,[2]> = arrayCreate(a:u8,b:u8)`、`i:u1 = constant(1'b0)` 为临时值，仅供未受保护的 `t:u8 = sliceArray(A,i)`。转接到 `a` 后删除 `A` 的构造和 `i` 的常量定义。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`rewriteAssemblies`、`protectedValues`、`bitsView`、`assemblyKind`、`pruneValueMetadata`。
- **归属与状态**　化简，已实现。删除已死定义，独立于分区和活动率。

### S-73 将数组读取结果的多路选择移到下标

- **动作**　逆拓扑查找数组读构成的 mux 树。每个原 mux 在下标上建立同条件的新 mux，原根运算改为一次读并保留其结果和活动率，使用新下标替换唯一变化的轴，删去其余树成员。
- **依据**　每个下标 mux 取代一个原 mux 并继承其活动率注记。每个旧叶读记成本 `1`，要求总成本至少抵消一次新读的成本 `1`。
- **约束与条件**　根的递归预算为 12，每向下一层减 1，进入任一节点须剩余深度大于 0 且已加入成员少于 64。成员按后序加入，祖先可在子树返回后继续加入。mux 条件是一位二态标量 Logic，结果为二态，两臂互异且都不同于条件，与结果完整类型相同。两臂值未保护、定义未声明且专供该 mux。叶读须同为 `sliceArray` 且基值相同，或同为 `registerReadArrayPort` 且状态相同，索引数相同。各轴与首个叶比较，下标 ID 不同的轴要求两个下标均为同型、无符号、二态标量 Logic，且 `readIndex` 能证明各自为唯一界内值。证明可来自常量定义或已知位分析（S-49、S-50）。恰一轴允许获证数值不同。直接读状态时，每个 mux 的条件须为输入或 `literal` 能识别的常量，避免增加状态顺序前驱。分图后需保持 F54 P1/P2 和 P4 的状态读顺序。
- **开关与默认**　见本节入口约定。
- **例子**　`A:logic<16,[2]>` 和 `s:u1` 为输入，临时 `v0:u8 = sliceArray(A,1'b0)`、`v1:u8 = sliceArray(A,1'b1)` 仅供 `out:u8 = mux(s,v1,v0)`。改为 `idx:u1 = mux(s,1'b1,1'b0)`、`out = sliceArray(A,idx)`，两个旧读抵消一个新读。直接运行 `cheapen` 时，若下标改为二位的 `i0 = mux(t:u1,z0:u2,z1:u2)` 与 `2'd1`，其中 `t` 为输入，`z0,z1` 是不同值 ID 的零常量，已知位分析也能证明 `i0` 为零，新选择的两臂为 `2'd1,i0`。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`topologicalLevels`、`rewriteArrayMuxes`、`collectArrayMux`、`exclusivelyUsed`、`protectedValues`、`literal`、`readAxes`、`readIndex`、`annotateReadAccesses`。
- **归属与状态**　化简，已实现。P-129 已并入 S-73，旧编号停用。

### S-49 标注数组读的静态下标

- **匹配与结果**　对 `sliceArray(base,index...)` 或 `registerReadArrayPort(index...,regSymbol=state)`，在 `f54ReadConstantIndices` 记录每个获证界内的静态下标，未知记 `-1`。同时以 `f54ReadInBounds` 记录每轴是否获证界内，成立为 `1`。两个列表长度等于下标数，所有轴均无证明时清除两属性。
- **条件**
  - 索引为正位宽的二态标量 Logic，轴长为正，取基值或状态声明的 shape。普通 `sliceArray` 的界为轴长，直接状态读的有符号索引按 S-50 收紧。
  - 共享解析检查至多 16 个定义，即至多 15 层单输入等宽 Logic `assign` 加常量。按常量生产值的符号调整位宽，再按最终下标的符号解释位模式。该解析拒绝 X/Z 和有符号负值，超过 64 个有效位时返回 `uint64_t` 最大值。所得数值须严格小于界。
  - 共享解析没有返回数值时，S-50 的位事实仍可证明静态下标。该路径可把二态常量的 X/Z 投影为零，也可用无符号位模式认定普通 `sliceArray` 的有符号索引。
- **开关与默认**　见本节入口约定。
- **例子**　`A:logic<32,[2,2]>`，`i:u1 = constant(1'b1)`，`j:u3` 输入，`out:u8 = sliceArray(A,i,j)` 添加 `f54ReadConstantIndices=[1,-1]` 与 `f54ReadInBounds=[1,0]`。第一轴构成 2 个元素的固定偏移。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`annotateReadAccesses`、`readIndex`、`readAxes`、`verifyReadAccess`。
- **相关代码** `lib/transform/constant_index.hpp` · `boundedConstantIndex`、`constantIndexImpl`。
- **实现说明** 验证入口及消费位置见 S-50。
- **归属与状态**　化简，已实现。补充静态事实，操作数保持原样，无分区或活动率取舍。

### S-50 标注数组读的动态下标范围

- **匹配与结果**　用 S-49 的两属性记录界内证明。若只证明动态轴界内，记 `f54ReadConstantIndices` 该轴为 `-1`、`f54ReadInBounds` 为 `1`。位分析中可置位与已知置位掩码相同则记录常量。
- **条件**
  - 与 S-49 共用轴和索引条件。直接状态读的有符号下标在宽度 `<= 64` 时将界收紧为 `min(轴长, 2^(width-1))`，普通数组切片的界为轴长。
  - 共享常量解析先行。一旦返回数值就用严格小于界的比较直接裁定。没有数值时，仅继续分析宽度 `<= 64` 的索引。无符号类型的最大位模式严格小于界时，直接给出动态界内证明。
  - 其余用 `possibleOnes`、`knownOnes` 分析，初始深度 16，每次递归减 1，共享预算 128 次合格的值访问。无法分析时以该宽度内任意位可为 1、无位已知为 1 作为回退。可置位掩码严格小于界才获证。
- **位事实**　处理 `constant/assign/concat/sliceStatic/bitNot/bitAnd/bitOr/bitXor/bitXnor/mux`。常量取投影后的位模式。扩宽 `assign` 若改变符号性则回退，拼接宽度须精确匹配，静态切片要求源宽至多 64 位且偏移在 `[0,63]`。逐位非结果不能宽于输入，二元逐位结果不能宽于最宽操作数，两端均有符号时才符号扩展。mux 两臂须与结果等宽，可置位取并集、已知置位取交集。
- **开关与默认**　见本节入口约定。
- **例子**　`A:logic<32,[4]>`，`j:u8` 输入，`k:u8 = bitAnd(j,8'h03)`，`out:u8 = sliceArray(A,k)` 添加 `f54ReadConstantIndices=[-1]` 及 `f54ReadInBounds=[1]`。可置位掩码 `3` 严格小于轴长 `4`，发射可省去该轴界检查。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph`、`annotateReadAccesses`、`readAxes`、`readIndex`、`indexBits`、`scalarIndex`、`literal`、`indexMask`、`verifyReadAccess`；`lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `appendReadIndexes`、`readAddress`、`Lowering::pure`、`Lowering::projectedRead`。
- **归属与状态**　化简，已实现。补充保守静态事实，操作数保持原样，发射按证明省去对应范围检查。

## 状态和写口 · grhsim-simplify-state

### S-51 删除恒等标量写

- **匹配与结果**　写数据是本状态的轮首值且前序写检查通过，或带掩码写的掩码可证明全零时，删除写口。
- **条件**
  - 写口操作符号须未声明，种类为 `registerWritePort` 或 `registerWriteMaskPort`，数据为无形状 Logic，目标声明的 `shape` 缺省或为空。
  - 轮首值是引用同一寄存器的 `registerReadPort`，可穿过连续的同域等宽 Logic `assign`。按目标和 `writerOrder` 检查所有前序写，涵盖不同事件门。跳过已计划删除和使能可证明全零的前序写。剩余前序写为零条，或恰有一条且两个使能均为无形状单比特二态 Logic，一侧由直接作用于另一侧的 `logicNot` 或 `bitNot` 定义。
  - 可证明全零的写掩码单独足以删除写口。全零证明要求直接定义的无形状 Logic 数字常量，宽度 ≤ 4096 位。二态 X/Z 投影为零后判断，要求无未知位且所有位为零。
- **开关与默认**　直接 pass 的 `-identity=1`。F54 Python 省略该参数，Make 无对应变量。
- **例子**　设 `f` 为事件门，`en` 为写使能，`r=registerReadPort(regSymbol=q)` 为轮首读。首写 `registerWritePort(f,en,r; regSymbol=q,writerOrder=0)` 可删。另有 8 位数据 `d` 时，`registerWriteMaskPort(f,en,d,8'h00; regSymbol=q,writerOrder=1)` 也可删。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `optimizeStateWrites`、`rewriteHolds`、`planHold`、`currentState`、`throughViews`、`bitsView`、`binaryBit`、`complementary`、`literal`、`zero`。
- **归属判定与状态**　化简，已实现。前序写检查保证写口无效果，删除后减少写入工作。

### S-52 利用已有写使能消去数据 mux

- **匹配与结果**　写使能与数据 mux 的选择端为同一值时，写口直接取 mux 真臂，写使能保留。
- **条件**
  - 六种规范写口均可匹配，操作符号须未声明，且该写口未按 S-51 删除。写数据须由 `mux` 直接定义。
  - 选择端为无形状单比特二态 Logic，真臂与 mux 结果的种类、位宽、符号性、域和形状均相同。
  - 改接后，mux 结果无用户，且操作和结果无声明符号、结果不接图端口或已记录的外部实例端口时，删除 mux 及结果。被删结果有符号时，清理其值名对应的来源与活动率元数据。
- **开关与默认**　直接 pass 的 `-self-hold=1`。F54 Python 省略该参数，Make 无对应变量。
- **例子**　`registerWriteArrayMaskPort(f,en,i,mux(en,d,e),m; regSymbol=A,writerOrder=0)` → `registerWriteArrayMaskPort(f,en,i,d,m; regSymbol=A,writerOrder=0)`。`f` 是事件门，`en` 是二态使能，`i` 是一维索引，`d,e` 是同型元素数据，`m` 是逐位写掩码。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `optimizeStateWrites`、`planHold`、`binaryBit`、`rewriteHolds`、`externalPortValues`、`removableMux`、`pruneValueMetadata`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `isWriter`、`writerDataOperandIndex`。
- **实现说明** 方言操作定义提供写口分类和数据槽。
- **归属判定与状态**　化简，已实现。复用已有显式使能，直接取写入值，使用计数与运算数持平或减少。

### S-53 把标量自保持 mux 改为显式条件写

- **匹配与结果**　写数据 mux 的一臂为轮首状态时，将写数据改接更新臂。保持值在假臂用选择端，在真臂用 `logicNot`。旧使能可证明全一时直接接该条件，否则以 `bitAnd` 与旧使能相与。新运算继承 mux 的活动率。启用详细 FIRRTL 来源时合并写口与 mux 的来源。
- **条件**
  - 写口须满足 S-51 的标量、未声明符号及轮首值前序写检查，且未由 S-51 或 S-52 处理。保持臂按 S-51 的读口及 `assign` 链识别。
  - 写数据须由 `mux` 直接定义。写使能与选择端均为无形状单比特二态 Logic，更新臂与 mux 结果的种类、位宽、符号性、域和形状均相同。
  - 保持值在假臂时，旧使能可证明全一或 mux 结果恰有一个用户且满足 S-52 的端口及符号删除条件。保持值在真臂时，两项均须成立。全一证明用 S-51 的常量解析，要求无未知位且所有位为一。假臂分支先匹配。
- **开关与默认**　直接 pass 的 `-self-hold=1`。F54 Python 省略该参数，Make 无对应变量。
- **例子**　设 `f` 为事件门，`r` 为状态 `q` 的标量轮首读，`u` 为同型新值，`c,en` 为两个不同的无形状二态一位图输入。首写 `registerWritePort(f,1'b1,mux(c,u,r); q,0)` → `registerWritePort(f,c,u; q,0)`，其中 `1'b1` 为二态常量。原 mux 仅供本写口且可删时，真臂为 `r` 的版本改用 `logicNot(c)` 作使能，假臂为 `r` 且旧使能为 `en` 的版本改用 `bitAnd(en,c)`。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `optimizeStateWrites`、`rewriteHolds`、`planHold`、`binaryBit`、`currentState`、`literal`、`allOnes`、`addWriteExpression`、`externalPortValues`、`removableMux`。
- **归属判定与状态**　化简，已实现（推断）。按 F55 §3.1 显式保留写条件。新增一位逻辑运算时要求原 mux 可删，图上改写成本由局部静态条件限定。

### S-54 删除被后写覆盖或恒假的同组写口

- **匹配与结果**　同状态的相邻兼容标量写逐条累计。后使能恒零时沿用累计使能和数据。使能同值、后使能恒一或累计使能恒零时改用后写的使能和数据。保留已成功折入段的最后写口，沿用其目标、掩码和 `writerOrder`，合并来源并删除其前面的写口。
- **条件**　以目标和 `writerOrder` 排序，至少两条实际存在、未声明操作符号的 `registerWritePort` 或 `registerWriteMaskPort` 连续成段。数据必须为无形状 Logic，目标声明的 `shape` 必须缺省或为空。S-51 删除后的写口位置也中断成段。各写与段首的事件门 ID、数据完整类型一致，使能均为无形状单比特二态 Logic。掩码同值时允许无掩码、二态掩码或可证明全一的掩码。掩码异值时分别要求无掩码或全一。全一和全零用 S-51 的常量解析。触发 S-55 所述轮数保护或存在非事件驱动的无条件 `initial` 系统任务时，如果累计与后写数据 ID 不同、累计使能未证明恒零且两使能非直接互补，则停止折入。后使能恒零优先于该检查。
- **开关与默认**　直接 pass 的 `-coalesce=1`。F54 Python 省略该参数，Make 无对应变量。
- **例子**　`registerWritePort(f,en,d0; q,0)`、`registerWritePort(f,en,d1; q,1)` → `registerWritePort(f,en,d1; q,1)`。`f` 是共同事件门，`en` 是共同二态使能，`d0,d1` 是同型数据，图未触发归并的轮数保护。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `optimizeStateWrites`、`coalesceWriters`、`compatibleMask`、`binaryBit`、`literal`、`zero`、`allOnes`、`complementary`、`isAlwaysEnabled`；`lib/transform/grhsim-simplify/passes.cpp` · `optimizeState`、`roundProtection`、`isUnconditionalInitialTask`。
- **实现说明** `optimizeState`、`roundProtection` 和 `isUnconditionalInitialTask` 提供保护。
- **归属判定与状态**　化简，已实现（推断）。通过静态条件消除恒假或被覆盖的写，无需额外供数运算。轮数检查保护可观察效果。

### P-130 合并具有不同使能的兼容写口

- **动作**　S-54 的归并中，两个不同且均未证明恒零的使能可归并为并集。数据 ID 不同时，以后写使能作 mux 条件，后写数据为真臂、累计数据为假臂。保留该段已成功折入的最后写口及其掩码和写序，合并来源。新运算取当前后写之前一条写口的活动率。启用详细 FIRRTL 来源时记录这两条写的来源。
- **依据与条件**
  - 沿用 S-54 的段兼容性及轮数检查。使能 ID 须不同，累计使能和后写使能均未证明恒零，后写使能也未证明恒一。否则走 S-54 的特例或结束当前归并。
  - 累计使能可证明恒一时复用该值。两使能直接互补时，改查已有的无形状单比特二态恒一值，先查排序后的写口使能（跳过 S-51 删除的位置），再按图序查 `constant` 的结果。首次查询的结果供本次归并复用。
  - 尚无并集时，查已有 `bitOr` 或 `logicOr`，要求两个操作数为上述使能，次序任意，结果为无形状单比特二态 Logic。多个结果取最小值 ID。
  - 无可复用并集时，数据 ID 相同可新建 `bitOr`，数据 ID 不同时结束当前归并并从拒绝的写口继续。每折入一条写口至多新建一个运算。仅在直接互补且实际选用查得的恒一值时计入互斥合并。
- **约束**　遵循同状态后写优先级（F54 P3），保留轮首读语义及可观察轮次（F54 P4、P5）。匹配使用现有值 ID 和静态常量事实。
- **开关与默认**　直接 pass 的 `-coalesce=1`。F54 Python 省略该参数，Make 无对应变量。
- **例子**　`registerWritePort(f,a,d; q,0)`、`registerWritePort(f,b,d; q,1)` → `registerWritePort(f,bitOr(a,b),d; q,1)`。`f` 是共同事件门，`a,b` 是两个不同的无形状二态一位图输入，且无可复用并集，`d` 是同一数据。若第二条改写入不同 ID 的同型数据 `e` 且只有一个已有并集 `u=bitOr(a,b)`，图未触发归并的轮数保护时得到 `registerWritePort(f,u,mux(b,e,d); q,1)`。
- **代码位置** `lib/transform/grhsim-simplify/eliminate.cpp` · `optimizeStateWrites`、`coalesceWriters`、`compatibleMask`、`binaryBit`、`literal`、`zero`、`allOnes`、`existingEnableUnion`、`complementary`、`addWriteExpression`。
- **实现说明** 保护入口见 S-54。
- **归属判定与状态**　分图，待迁移至分图（推断）。新增 OR 或 mux 与删掉的写口处于不同执行条件，实际收益可随使能、事件活动率与分区而变。
- **迁移阻碍**　同一趟 `coalesceWriters` 内，S-54 的零使能、同使能或恒一覆盖分支读取本规则生成的累计使能和数据。S-55～S-57 的 `optimizeStateDeclarations` 随后读取归并后的写口，S-56 与 S-57 分别使用写数据和完整转移签名。后续轮的 `eliminateGraph`、`shareGraph` 还可处理新建 OR 或 mux。迁移需拆出并保持有序归并决策，复现声明化简和后续迭代结果。

### S-55 删除无人读取的状态

- **匹配与结果**　寄存器或锁存器在图中没有读口且未受保护时，删除声明与全部写口。
- **条件**
  - 写口改写完成后收集引用该状态的端口。存在任一读口时保留该状态。声明的操作符号或任一写口的操作符号已声明时也保留。S-56 和 S-57 还沿用 `protectedState` 对已声明读口操作及直接供给 `fixedPoint` 的读结果的保护。
  - 显式 InitSpec 含带 `random` 标记的步骤、`Random` 或 `Readmem` 时保留。
  - 触发删除规则的轮数保护时，只能删除没有剩余写口的状态。图中任一非事件驱动的 DPI 调用、任一非事件驱动且未证明无条件 `initial` 的系统任务，或任一效果非 `Pure` 的系统函数都会触发保护。图中存在带结果的 DPI 调用且任一 `edgeDetect` 的输入沿定义链可追到 DPI 调用时也触发。
  - 非事件驱动、`procKind=initial` 且调用条件为已知非零的系统任务只保护归并（S-54、P-130）。调用条件使用 S-51 的常量解析，要求无未知位。
- **开关与默认**　直接 pass 的 `-unread=1`。F54 Python 省略该参数，Make 无对应变量。
- **例子**　`q` 为无读口、无声明符号保护的 8 位状态，初值 `8'h00`，仅有 `registerWritePort(f,en,d; q,0)`。`f` 是事件门，`en` 是使能，`d` 是 8 位数据。图未触发轮数保护时删除该写口及 `q`。
- **代码位置** `lib/transform/grhsim-simplify/state-declarations.cpp` · `collectStates`、`protectedState`、`optimizeStateDeclarations`、`eraseState`；`lib/transform/grhsim-simplify/passes.cpp` · `optimizeState`、`roundProtection`、`isUnconditionalInitialTask`；`lib/transform/grhsim-simplify/eliminate.cpp` · `isAlwaysEnabled`。
- **相关代码** `lib/dialect/grh/builders.cpp` · `explicitStateInitSpec`。
- **实现说明** `explicitStateInitSpec` 提供初始化入口，保护见 S-54，`isAlwaysEnabled` 判断恒真写。
- **归属判定与状态**　化简，已实现。静态检查排除可观察的状态、初始化和轮次效果，再减少状态与写口。

### S-56 把保持初值的寄存器读改为常量

- **匹配与结果**　每条写口均可证明保留初值时，将所有读口就地改成该初值的 `constant`，保留读结果身份并移除 `regSymbol`，删除声明及写口。
- **条件**
  - 未受 S-55 的符号或 `fixedPoint` 保护，且未按 S-55 删除。S-55 的轮数保护只约束删除无人读取的状态及写口归并。
  - 目标为无形状 Logic 寄存器，宽度 ≤ 4096 位。各读口均为无形状结果的 `registerReadPort`，读口可以为空。有效 InitSpec 恰一项 `Constant`，标量未明示时默认为二态零或四态 X。
  - 写口可为空。每条写须为 `registerWritePort` 或 `registerWriteMaskPort`。已知零使能或数据与初值精确相等（X 和 Z 分别比较）均足以通过。掩码写还可凭已知全零掩码通过，或在掩码、数据和初值均无未知位时证明掩码覆盖位相同。
  - 写操作数证明取直接定义、有 `constValue` 的无形状 Logic 常量。字面量按类型解析，二态将 X/Z 投影为零。格式化初值含 X/Z 时用二进制，其余用十六进制。
- **开关与默认**　直接 pass 的 `-invariant=1`。F54 Python 省略该参数，Make 无对应变量。
- **例子**　`q` 初值 `8'hA5`，只有 `registerWriteMaskPort(f,en,8'h15,8'h0f; q,0)`。`f` 是事件门，`en` 是使能。掩码覆盖低四位，写前后均是 `4'h5`。原 `registerReadPort(; regSymbol=q)` → `constant(; constValue=8'hA5)`，删除声明与写口。
- **代码位置** `lib/transform/grhsim-simplify/state-declarations.cpp` · `collectStates`、`protectedState`、`literalBits`、`constantBits`、`preservesInitialValue`、`optimizeStateDeclarations`、`eraseState`。
- **相关代码** `lib/dialect/grh/builders.cpp` · `stateInitSpec`。
- **实现说明** `stateInitSpec` 提供有效初值。
- **归属判定与状态**　化简，已实现。静态证明读等于初值，改常量后删除状态与写口。

### S-57 共享转移签名相同的标量寄存器

- **匹配与结果**　逻辑类型、格式化初值及有序转移签名相同的寄存器共用图序中先保留的声明。重复状态的读口改指代表声明，删除重复声明及全部写口。
- **条件**
  - 沿用 S-56 的符号和 `fixedPoint` 保护、声明、初始化及读口条件。候选须未按 S-55 或 S-56 选中，且写口优化后至少有一条写。关闭 `-invariant` 时，能证明各写保留初值的状态也可参与共享。
  - 各状态按 `writerOrder` 排序，写序数值只用于排序。写口数量须相同，并逐条比较写口种类及完整操作数 ID 序列（含事件门、使能、数据和适用时的索引、掩码等）。
  - 哈希用于索引，命中后再精确比较完整逻辑类型、格式化初值及上述写口序列。只和图序更早且已保留的候选比较。
- **开关与默认**　直接 pass 的 `-duplicate=1`。F54 Python 省略该参数，Make 无对应变量。
- **例子**　无声明符号保护的两个 8 位寄存器 `q0,q1` 均初始化为 `8'h00`，各有一条写 `registerWritePort(f,e,d; q0,0)`、`registerWritePort(f,e,d; q1,4)`，分别读取为 `r0,r1`。`f,e,d` 分别是同一事件门、使能和非恒定数据。图序中的 `q0` 先保留，`r1` 的读口改指 `q0`，删除 `q1` 及其写口。
- **代码位置** `lib/transform/grhsim-simplify/state-declarations.cpp` · `collectStates`、`protectedState`、`literalBits`、`transitionHash`、`sameTransition`、`optimizeStateDeclarations`、`eraseState`。
- **实现说明** 有效初值入口见 S-56。
- **归属判定与状态**　化简，已实现（推断）。按全图静态等价共享状态，判据与扇出、画像和分区无关。

### P-131 按同一事件门和使能标记写组

- **动作**　状态及写口化简后，遍历剩余六种规范写口，按 `(fire ValueId, enable ValueId)` 分组。锁存写的 `fire` 键为空。至少两条写口的组按首成员的图中遍历顺序从 1 编号，写入 `f54.state.write-group`。开关关闭或成员已落单时移除已有整数注记。
- **依据与条件**　只比较门和使能的值 ID，可跨状态及写口种类。下游分图根据标签安排 P-77 的候选写组，P-70、P-71 的复制不落入含已标注写的节点，P-86 用同组同使能的相邻写建立共享守卫段。
- **约束**　同组事件门一致（F54 约束三）。P-77 的实际合组还受容量、`writerOrder`、读轮首状态、依赖和终止调用边界约束。
- **开关与默认**　直接 pass 的 `-groups=1`。F54 Python 省略该参数，Make 无对应变量。
- **例子**　保留下来的 `registerWritePort(f,e,d0; q,0)`、`registerWriteArrayPort(f,e,i,d1; A,0)` 和 `latchWritePort(e,d2,m; L,0)` 中，`f` 为同一事件门，`e` 为使能，`i` 为索引，`d0,d1,d2` 为各自数据，`m` 为锁存写掩码。前两条加同一组号，锁存写无组号。
- **代码位置** `lib/transform/grhsim-simplify/passes.cpp` · `annotateWriteGroups`、`optimizeState`、`StagePass::run`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `isWriter`；`lib/transform/grhsim-partition/order.cpp` · `groupWrites`、`optimizeOrderedGraph`；`lib/transform/grhsim-partition/duplicate.cpp` · `canReceive`；`lib/transform/grhsim-partition/shape.cpp` · `writeGroupId`、`planGuardedWrites`。
- **实现说明** 定序、复制和形态规划读取写组注记。
- **归属判定与状态**　分图，待迁移至分图。共同事件门与守卫的注记决定候选写组。
- **迁移阻碍**　`optimizeState` 把 `annotateWriteGroups` 的改动并入 `changed`，`optimization_loop` 用它决定是否再跑一轮 S-21～S-30 等化简规则，组数和成员数也进入每轮状态统计。迁移需先保留原收敛判定和逐轮统计，再证明最终标注与结果一致。

## 超节点局部化简 · 由 `grhsim-partition-local` 调用

分图日程在已定序的 Compute 超节点内调用本规则集，记录供后续使用的局部改写。共享的进入条件和成员扫描次序见[分图表](partition-rules.md#局部化简与读写规划)。

### S-61 · 去掉同型复制

- **匹配与结果** 同型 `assign(x)` 改用规范化后的 `x`。未发布结果登记别名并省略复制，已发布结果用替身执行原发布。替身在局部计划内解析，发布值仍保留原定义位置。
- **条件** 单结果。运算须可移除，原操作数和结果都是无形状二态逻辑，同位宽同符号且各 ≤64 位。没有守卫表时规范源可用。有守卫表时，规范源没有本节点定义（如输入或其他节点的结果），或其本节点定义无守卫或与复制同守卫，才可用。发布根为边界、锥可见值、输出和双向端口。
- **开关与默认** `-cse=1`、`-effect-nodes=1`。`F54_PROVENANCE=1` 且未发布结果的替身有定义时，局部计划登记被省略操作的来源。若替身定义由本节点的常规路径发射，来源附到该定义的语句。环境变量省略时默认关闭，LogPerf 的 Make 包装默认传 1。
- **例子** 输入 `x,d:UInt<8>`，节点内部未发布的 `u=assign(x)` 只供 `add(u,d)` 使用，改用 `add(x,d)`。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyMember`、`simplifyExpression`、`availableIn`、`published`、`sameNativeType`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::value`、`pure`；`lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`lowerWrites`。
- **实现说明** `Lowering::value`、`Lowering::pure` 与 `planStorageAndScopes` 的 `lowerWrites` 消费局部化简结果。
- **是否固定与归属** 固定等价化简，省一份复制。作用域限制保证定义可用。
- **状态**　已实现。

### S-62 · 合并相同纯表达式

- **匹配与结果** 同超节点用操作种类、结果宽度及符号、作用域、有序规范操作数和附加参数查重。附加参数是常量物化后的位型、静态切片起点或重复次数。数组切片的键包含有序规范索引，以操作数记录。后定义用已有结果，发布根照常发布。
- **条件**
  - 可移除的单一无形状二态结果，宽度 ≤64 位。支持常量、复制、加减乘除余、位逻辑、三种移位、选择、拼接、重复、三种切片、普通／case／wildcard 相等比较、关系比较、逻辑和归约。
  - 常量须有可物化的 `constValue`。`assign` 若已按 S-61 直接替换，跳过表达式查重。
  - 同守卫共用查重域。其他成员在组合节点共用一个域，在其余节点按不可移除成员分隔时间段。
- **开关与默认** `-cse=1`、`-effect-nodes=1`。被省略操作的来源按 S-61 附到已有定义。
- **例子** 无符号 16 位 `a,b`，同域且未发布的 `u=bitXor(a,b)`、`v=bitXor(a,b)` 原供 `w=bitOr(u,v)` 使用，保留 `u` 并改用 `bitOr(u,u)`。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `commonExpression`、`booleanResult`、`constantBits`、`LocalRules::commonValue`、`simplifyMember`、`simplifyExpression`、`published`、`expressionRegion`。
- **实现说明** 消费处见 S-61。
- **是否固定与归属** 固定共享同域的等价纯运算，省去重复求值。
- **状态**　已实现。

### S-63 · 推导表达式位宽，省掉结果掩码

- **匹配与结果** 可证明表达式的有效位宽上界不超过声明位宽时登记 `expressionWidth`。使用该标记发布 ≤64 位无形状逻辑存储时，采用目标类型转换。普通 `concat` 经拼接汇编路径发布，未传入此标记。
- **条件**
  - 运算可移除且仅有一个 ≤64 位无形状二态结果。已经登记别名并省略的结果提前退出。位宽证明也用于后续成员的事实表，`-widths` 控制是否把证明登记到该成员的 `expressionWidth` 供发射使用。
  - 替身用其上界。比较、逻辑、归约和选择的布尔式用 1，普通选择取改写后两臂上界的最大值。状态读用声明宽度，原常量或物化的已知位常量用实际有效位数。
  - 无重叠的静态切片取 0。其余仅 ≤64 位标量二态源按起点平移上界，负界归 0。拼接要求所有输入均为 ≤64 位无形状二态值，逐段累加声明宽度并取非零段最高有效位。同类源上的重复取末次偏移加源界，非正次数或零源取 0。
  - 以下分支均要求首操作数是 ≤64 位无形状二态值。复制仅在可能为负且结果增宽时视为界未知。逻辑右移、动态切片及非负算术右移沿用源界。左移零值取 0，局部常量事实给出的移位量 ≥ 源与结果宽度最大值时取 0，其余已知量加到源界，未知量无上界证明。
  - 以下二元分支也要求第二操作数是 ≤64 位无形状二态值。与取较小界，或／异或取较大界，加法取较大界加一（任一界为 0 时取较大界），乘法取两界之和（任一界为 0 时取 0），除余取左界。两端都有符号时，可能为负的操作数视为界未知，除余任一可能为负即界未知。
  - 基础界超过结果位宽、有已知位事实，而且既无替身也无自定义表达式时，可以补证。仅支持两操作数均为 ≤64 位无形状二态值且至少一端无符号的与／或／异或，在结果及两操作数宽度的最大值下计前导已知零。
- **开关与默认** `-widths=1`，附加证明用 `-known-bits=1`，写和调用节点由 `-effect-nodes=1` 控制。
- **例子** 无符号 6 位 `x,y` 的 `u=add(x,y)` 声明为 7 位。表达式最大为 126，上界为 7，因此保留 `std::uint8_t` 转换并省位掩码 `& 0x7fULL`。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::expressionWidth`、`knownExpressionWidth`、`width`、`simplifyExpression`、`boundedWidth`、`booleanResult`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`publish`、`makeOperation`、`addAssembly`。
- **实现说明** 发射按推导出的位宽处理纯运算、发布和汇编。
- **是否固定与归属** 由静态位宽上界固定消去冗余掩码。归化简的是等价证明，C++ 的转换和清理由 E-32 发射。
- **状态**　已实现。

### S-64 · 已知位折叠为常量

- **匹配与结果** 以已知零位、已知一位推导结果。可移除的非恒量运算尚无值替换且每位均已知时，用显式位宽的无符号十六进制常量替代。原常量的 X/Z 在分析中压为零。
- **条件**
  - 单一结果及普通运算的每个操作数均为 ≤4,096 位无形状二态逻辑，且有操作数。原常量和已有值替身单独提供位事实。仅当每位均已知且最高置一位的零基位置加一 ≤64 时，生成替代常量。全零值的有效位数为 0。
  - 常量、复制、与／或／异或／同或、静态切片、拼接和选择可提供位事实，复制按源符号位扩展，按位非另要求结果宽 ≤ 源宽。选择条件未知时，仅保留两臂共有的已知零或一。
  - 三种移位和动态切片要求移位量全部已知，左移以源宽和结果宽的最大值为上界，其余以源宽为上界。带符号算术右移越界时重复符号位，其余越界补零。
  - 布尔与／或／非、与／或及其取反归约可根据已知位推导真值。相等族在同一规范值时判等，出现一对相反的已知位时判不等，双方完全已知且无相反位时判等。关系比较只在两端完全已知时求值，且仅在双有符号时作有符号比较。异或／同或归约在这里仅产生未知的布尔位事实。
- **开关与默认** `-known-bits=1`、`-effect-nodes=1`。
- **例子** 未知无符号 8 位 `x` 与 `k=8'h00`，`bitAnd(x,k)` → `8'h00`。同一二态值 `eq(x,x)` → `1'h1`。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::knownResult`、`bits`、`simplifyExpression`、`supportsKnownBits`、`constantBits`；`lib/transform/grhsim-simplify/local-bits.hpp` · `KnownBits::constant`、`KnownBits::complete`、`KnownBits::truth`、`KnownBits::resize`、`KnownBits::slice`、`localConstantBits`、`localBitwise`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`literal`。
- **实现说明** 已知位由 `KnownBits` 表示，发射用 `Lowering::pure` 和 `literal` 消费折叠结果。
- **是否固定与归属** 固定等价改写，用常量消去求值。
- **状态**　已实现。

### S-65 · 用已知位消去恒等运算

- **匹配与结果** 条件有已知置一位或全部已知为零的 `mux(c,t,f)` 使用选中臂。对与／或，另一端完全已知，且该常量可能强制修改的位已分别证明为零／一时，使用原值。对异或，另一端须恒零。
- **条件**
  - 运算可移除，只有一个结果，结果及所有操作数均为 ≤4,096 位无形状二态逻辑。需要已知位事实，且尚未选出值替身。有可物化常量时优先走 S-64。
  - 替身与结果同宽同符号。位运算可各试一次两端，另一端按结果宽度调整，仅两输入皆有符号时使用符号扩展。选择的条件必须能由已知位判真或判假。
  - 替换仍在原成员位置赋值或发布，后续 S-70 可省去无使用的结果。
- **开关与默认** `-known-bits=1`、`-effect-nodes=1`。
- **例子** 本节点先定义常量 `4'h0` 和 `8'h0f`。无符号 4 位输入 `x` 与高零拼成无符号 8 位 `v=concat(4'h0,x)`，`bitAnd(v,8'h0f)` → `v`。本节点先定义 1 位常量 `1'b1`，未知的无符号 8 位 `data,hold` 参与 `mux(1'b1,data,hold)` → `data`。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::knownIdentity`、`knownResult`、`simplifyExpression`；`lib/transform/grhsim-simplify/local-bits.hpp` · `KnownBits::truth`、`KnownBits::resize`、`KnownBits::complete`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`。
- **实现说明** `Lowering::pure` 消费已知位化简结果。
- **是否固定与归属** 由静态位信息证明恒等，省去原运算。
- **状态**　已实现。

### S-66 · 折叠同条件的嵌套选择

- **匹配与结果** 外层一臂由同条件的内层 `mux` 定义，外层该臂改用内层对应的可达操作数，两臂分别检查。内层仍为普通选择且已折叠该臂时，沿用已折叠的臂。内层已有布尔形态时，检查原始对应臂。
- **条件** 外层有单一无形状二态结果且 ≤64 位，无值替换及自定义表达式。内层定义须能由事实表找到，与外层同域，使用同一规范条件，无值替换及自定义表达式。外层原臂和选中操作数均为 ≤64 位无形状二态，位宽与符号相同，选中操作数在外层位置可用。
- **开关与默认** `-selects=1`、`-effect-nodes=1`。
- **例子** `z=mux(c,mux(c,a,b),d)`，`c` 为 1 位，`a,b,d` 为无符号 8 位，内外两选择同域，改用 `z=mux(c,a,d)`。内层无其他使用时由 S-70 省略。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyExpression`、`planSelect`、`fact`、`sameRegion`、`availableIn`、`sameNativeType`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`。
- **实现说明** `Lowering::pure` 消费选择化简结果。
- **是否固定与归属** 固定可达性化简，可消除内层选择。
- **状态**　已实现。

### S-67 · 选择常量臂改写为布尔式

- **匹配与结果** 对 1 位 `mux(c,t,f)`，以 `p=(c!=0)` 表示条件。真臂为 1、假臂为 0 时改用 `p`，真臂为 0、假臂为 1 时改用 `!p`。真臂为 1 或 0 时分别取 `p | f` 或 `!p & f`，假臂为 1 或 0 时分别取 `!p | t` 或 `p & t`。两臂为相同常量且仍走此分支时，使用真臂为常量的形式。
- **条件** 外层无值替代及自定义表达式，先处理 S-66。条件和两臂均为 ≤64 位无形状二态，两臂有效位宽上界各 ≤1 位。常量来自局部事实表。已知位可先将同值常量臂整体折叠。
- **开关与默认** `-selects=1`、`-effect-nodes=1`。默认启用的 `-known-bits` 可提前消费部分匹配。
- **例子** 节点内先定义 `k=1'b0`，`c,data` 为未知 1 位值，`mux(c,k,data)` 计划为 `!(c!=0) & data`。真、假臂分别引用节点内的一位 `1`、`0` 常量且条件未知时，计划为 `c!=0`。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyExpression`、`planSelect`、`width`、`fact`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`predicate`。
- **实现说明** `Lowering::pure` 和 `Lowering::predicate` 消费化简结果。
- **是否固定与归属** 以固定布尔等式缩短一个选择。
- **状态**　已实现。

### S-68 · 消去宽表达式上的单用切片

- **匹配与结果** 拼接的切片完全落在一个输入时取该输入的相对位段。按位非先取位段再取反。按位与／或／异或／同或及选择只下推低位切片。省去原宽表达式。
- **条件**
  - 消费者为可移除的静态切片，产生无形状二态单结果且无值替身及自定义表达式。
  - 源为 >64 位无形状二态且未发布，图中的唯一使用来自该切片。源有同域的局部事实，源计划未省略、无值替身及自定义表达式，且未改成布尔式。投影使用源运算的原始操作数，再解析其规范值。
  - `0 ≤ low < 源宽` 且 `结果宽 ≤ 源宽 − low`。源运算各实参均为可用的无形状二态值。拼接要求单个输入覆盖全段，其他支持的运算要求每个数据实参覆盖全段，选择条件仅参加类型和可用性检查。
- **开关与默认** `-wide-slices=1`、`-effect-nodes=1`。
- **例子** 无符号 64 位 `hi,lo` 组成未发布的 `wide=concat(hi,lo)`，唯一用户 `sliceStatic(wide,low=72,width=8)` 改为 `sliceStatic(hi,low=8,width=8)`，省略 `wide`。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyExpression`、`planWideSlice`、`published`、`availableIn`；`lib/transform/grhsim-simplify/local-rules.hpp` · `saveLocalExpression`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`。
- **实现说明** `Lowering::pure` 消费切片化简结果。
- **是否固定与归属** 只改写可省去宽构造或缩小位运算的单用表达式。对双输入和选择限零起点，避免重复引入移位。
- **状态**　已实现。

### S-69 · 常索引选中数组构造的单个输入

- **匹配与结果** 一维 `arrayCreate` 仅有一个常索引 `sliceArray` 使用时，取读取位置对应的构造实参的规范值，省略原构造。替身写入 `sliceArray` 的成员计划，读取仍保留原结果位置。
- **条件**
  - `sliceArray` 尚未省略，且无值替身和自定义表达式，产生无形状二态结果。
  - 构造结果未发布，秩与索引数均为 1，只在该读取处使用。构造定义在本节点内、先于读取且与之同域。守卫内还要求副作用时间段相同。
  - 优先取规范索引的局部常量事实。没有该事实时，认直接由原始 `constant` 定义的 ≤64 位无形状二态索引，定义可以在其他节点。索引按无符号位型读取，须小于构造实参数。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** 同节点内未发布的 `r=arrayCreate(a,b)`，`a,b` 是 8 位，唯一用户 `u=sliceArray(r,1'b1)` 原位从 `b` 取值，省略 `r`。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::simplifyArrayCreateRead`、`fact`、`constantBits`。
- **相关代码** `lib/transform/grhsim-partition/local.cpp` · `NodePlanner::planAggregateRead`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`。
- **实现说明** `NodePlanner::planAggregateRead` 复用匹配，`Lowering::pure` 消费结果。
- **是否固定与归属** 以静态索引选择等价操作数并消去构造。
- **状态**　已实现。

### S-70 · 删除无可见使用的局部结果

- **匹配与结果** 在 P-63 行投影之后、P-65 缓存规划之前，逆序走访仍保留的成员，从使用位置标活操作数。至少有一个结果、所有结果均未使用且未发布的纯运算或状态读可省略。不动点、无结果成员及副作用成员保留。
- **条件** 读入实际使用的值替身、局部表达式条件／底数组／部件和已缩短选择的操作数。边界、锥可见值、输出和双向端口是根。
- **开关与默认** `-dead=1`、`-effect-nodes=1`。
- **例子** 8 位 `a,b` 形成未发布的 `t=bitXor(a,b)`，另有 `out=bitAnd(a,b)`。`t` 无使用时省略 `bitXor`，保留输出及 `bitAnd`。
- **代码位置** `lib/transform/grhsim-simplify/local-rules.cpp` · `LocalRules::dropDead`、`published`、`removableLocally`；`lib/transform/grhsim-simplify/local-rules.hpp` · `localOperands`。
- **相关代码** `lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`lowerWrites`。
- **实现说明** `planStorageAndScopes` 的 `lowerWrites` 按剩余成员规划。
- **是否固定与归属** 删除无可观察结果的求值。
- **状态**　已实现。


## 形态规划时的局部化简 · 由 `grhsim-partition-shape` 调用

### S-31 · 已知范围的地址折叠与检查省略

- **匹配与结果** 将范围内的常量读索引折叠为常数偏移，对已有界内证明的动态索引省略检查。有符号状态数组读的边界语义见 E-40。
- **条件**
  - `sliceArray` 和有索引的状态读适用，也包括局部计划选中的直读和行投影。行投影分别取原行读和消费操作的属性，按索引顺序拼接。
  - 缺项分别取常量哨兵 `-1` 和未证明。常量仅在 `0 <= c < limit` 时计入常数偏移并跳过该轴的动态检查。其他情形保留动态索引，只有 `readInBoundsAttr` 的值恰为 1 才省该轴检查。
  - `limit` 通常为轴长。有符号 `registerReadArrayPort` 索引宽 `w` 在 1–63 位时取 `min(轴长, 2^(w-1))`，比较以私有无符号位模式为准。每轴步长为后续维长之积，步长为 1 省乘法，常量偏移为 0 省加法。所有项省去时发出偏移 `0`。
- **是否固定与归属** 化简。移除运算，不复制，与画像、活动率、分区无关，选择已知等价的简式。
- **开关与默认** 无，依据图上已有属性。
- **例子** `sliceArray(a:UInt<8>[4][8], i:UInt<2>, j=3)`，`i` 标有界。从检查 `i < 4 && j < 8` 后取 `a[i*8+j]`，到直接取 `a[static_cast<std::size_t>(i)*8+3]`。
- **代码位置** `lib/transform/grhsim-simplify/shape-rules.cpp` · `appendReadIndexes`；`lib/transform/grhsim-simplify/shape-rules.hpp` · `foldReadAddress`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`Lowering::projectedRead`。
- **实现说明** `Lowering::pure` 和 `Lowering::projectedRead` 按折叠结果拼出地址。
- **状态**　已实现。

### S-32 · 从移位量位宽证明不会越界

- **匹配与结果** 动态移位或动态切片的移位量最大值一定小于运算宽度时，从守卫和越界结果改为直接移位。
- **条件**
  - 进入普通 `shl/lShr/aShr/sliceDynamic` 分支后，条件为 `shiftWidth < 32 && (1ULL << shiftWidth) <= width`，两个宽度均以位计。左移取 `width=max(源宽, 结果宽)`，其余取源宽。移位量按无符号位模式计算上界。
  - 条件不满足时保留 `shift < width` 检查。越界分支对有符号源的 `aShr` 按源符号产生全 1 或 0，其余产生 0。省去检查后仍按结果形态转换并发布。
- **是否固定与归属** 化简。省比较和分支，无复制，无画像、活动率、分区依赖，在等价形态中选择。
- **开关与默认** 无。
- **例子** `r:UInt<32> = lShr(x:UInt<32>, s:UInt<5>)`。生成的移位子表达式为 `(static_cast<std::uint32_t>(x) >> static_cast<unsigned>(s))`。若 `s:UInt<6>` 则另生成 `s < 32 ? … : 0`。
- **代码位置** `lib/transform/grhsim-simplify/shape-rules.hpp` · `shiftAlwaysInRange`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`。
- **实现说明** `Lowering::pure` 消费范围证明。
- **状态**　已实现。

### S-33 · 折掉无重叠静态切片

- **匹配与结果** 静态切片与源范围无交集时，位串发布 `0`，有元素形状时发布目标私有数组类型的 `{}`。
- **条件** 进入普通 `sliceStatic` 分支后，`sliceStart >= 源宽` 或 `sliceStart <= -结果宽` 时折为零。已有局部值替换或投影时先按其形态发射。
- **是否固定与归属** 化简。只删运算，无复制，无画像、活动率、分区依赖，选择按位等价的简式。
- **开关与默认** 无。
- **例子** 无局部替换或投影时，`sliceStatic(x:UInt<8>, sliceStart=8, width=4)` 和 `sliceStatic(x:UInt<8>, sliceStart=-4, width=4)` 均发布 `0`。
- **代码位置** `lib/transform/grhsim-simplify/shape-rules.hpp` · `sliceHasNoOverlap`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`。
- **实现说明** `Lowering::pure` 消费无重叠证明。
- **状态**　已实现。

### S-34 · 消去同叶宽的扁平数组转换

- **匹配与结果** 源和目标形状不同但总宽及叶宽分别相同的数组赋值，直接转发扁平叶数组。
- **条件** 进入普通 `assign` 分支后，按发射存储形状比较（含 P-45 选出的形状）。两端的形状均非空且彼此不同，总宽、叶宽分别相等时直接转发。相同形状沿普通赋值路径发射。其余形状转换见 P-47。
- **是否固定与归属** 化简。只删搬运运算，无复制。条件中的存储形状可能由分图选出，此时可在分图后局部调用同一化简规则。适用后收益不依赖负载画像、活动率或分区。
- **开关与默认** 无。
- **例子** `assign(x:UInt<8>[2][2]) -> UInt<8>[4]`，从通用位段转换变为直接转发同一个 `std::array<std::uint8_t, 4>`。
- **代码位置** `lib/transform/grhsim-simplify/shape-rules.hpp` · `sameFlatArrayLayout`。
- **相关代码** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`。
- **实现说明** `Lowering::pure` 消费布局证明。
- **状态**　已实现。

## Pass 清单

代码路径相对于 `wolvrix/`。`lib/transform/pass_factory.cpp` 的 `makePass` 将注册的 10 个化简 pass 分派给 `lib/transform/grhsim-simplify/passes.cpp` 的 `makeSimplifyPass`，由 `StagePass::run` 选图和执行。除二态投影与导入本身，下表各 pass 均要求 `f54.stage1-imported=true`。

| 现有 pass | 代码位置及入口 | 动作 | 规则 | 建议去向及 F55 §9.2 核对 |
| --- | --- | --- | --- | --- |
| `grhsim-simplify-project-two-state` | `lib/transform/grhsim-simplify/passes.cpp` · `projectTwoState` | 导入前投影逻辑值与状态类型 | S-01 | 化简，一致 |
| `grhsim-simplify-import` | `lib/transform/grhsim-simplify/import.cpp` · `importGraph` | 检查扁平 GRH，建立声明、初值、写口、调用、事件门和来源注记 | S-02～S-13 | 化简，一致 |
| `grhsim-simplify-normalize` | `lib/transform/grhsim-simplify/normalize.cpp` · `normalizeGraph` | 展开透明锁存读，分离环内索引状态读，按位关系拆环，收缩残余纯组合环 | S-14～S-19、P-121～P-126、S-20 | 主体化简。P-121～P-126 待迁移分图，细化 §9.2 |
| `grhsim-guide-static-activity` | `lib/transform/grhsim-guide/static-activity.cpp` · `makeGuideStaticActivityPass`、`StaticActivityPass::run`、`guide::annotateActivity` | 全部运算和图默认率置 `1.0`，清除逐值覆盖。`guide::setActivity` 接受有限的 `[0,1]` 率 | — | 分图指导模型，在规范化与消除之间运行 |
| `grhsim-simplify-eliminate` | `lib/transform/grhsim-simplify/eliminate.cpp` · `eliminateGraph` | 删死代码、折常量，有折叠时再清死代码 | S-21～S-22 | 化简，一致 |
| `grhsim-simplify-share` | `lib/transform/grhsim-simplify/eliminate.cpp` · `shareGraph` | 逐拓扑层共享等价单结果运算 | S-23 | 化简，一致 |
| `grhsim-simplify-cheapen` | `lib/transform/grhsim-simplify/eliminate.cpp` · `cheapenGraph` | 化简构造和提取，转接恒等式和公开副本，改写数组读取并标注下标事实 | S-24～S-30、S-46～S-50、S-71～S-73 | 化简，一致 |
| `grhsim-simplify-state` | `lib/transform/grhsim-simplify/passes.cpp` · `optimizeState`；`lib/transform/grhsim-simplify/eliminate.cpp` · `optimizeStateWrites`；`lib/transform/grhsim-simplify/state-declarations.cpp` · `optimizeStateDeclarations` | 化简写口和声明，标记写组，记录改写计数和前后的状态及写口数 | S-51～S-54、P-130、S-55～S-57、P-131 | 主体化简。P-130、P-131 待迁移分图，细化 §9.2 |
| `grhsim-simplify-verify` | `lib/transform/grhsim-simplify/verify.cpp` · `verifyGraph`、`verifyFire`、`verifyRows`；`lib/transform/grhsim-simplify/passes.cpp` · `StagePass::run`、`writeCheckpoint` | 验证已导入的图、端口和 use-list、操作定义、状态初始化及稳定符号、来源和活动率注记、解码族、索引证明、事件门、唯一写序与检测器身份、固定点子图及外图无环性。任选输出含来源位置的检查点 | — | 化简，一致 |
| `grhsim-simplify-stats` | `lib/transform/grhsim-simplify/passes.cpp` · `StagePass::run`、`writeStats` | 任选 JSON 输出运算数、固定点数、构造及读取改写和状态统计。F54 驱动沿用 `stage1/model.json` 及报告版本字段 | — | 化简统计 |
| `grhsim-partition-shape` 内局部调用 | `lib/transform/grhsim-simplify/shape-rules.hpp`、`shape-rules.cpp` | 按已有索引事实折叠地址、按位宽省越界检查或折零、直用同布局扁平数组 | S-31～S-34 | 化简。按分图形态规划的原扫描就地调用 |

现有驱动 `scripts/f54/simplify.py` 的 `run_simplify`、`optimization_loop` 按需投影，依次导入、规范化、运行 `grhsim-guide-static-activity`，再按 `eliminate → share → cheapen → state` 最多运行两轮。全轮无改动时提前结束。驱动记录规范化后的计数、每轮改动结果和 `state` 的结构统计，最后调用分图准备步 [P-120](partition-rules.md#p-120-标注共用输入的等值解码族)，随后运行化简验证和统计。F55 §3.1 的目标是运行至无规则可用。

## 开关清单

记录阶段一使用的环境变量和 pass 参数，并列出直接传入阶段一的驱动参数及 Make 入口。下表的脚本和 Makefile 路径以外层仓库为根。

| 类型 | 名称 | 默认 | 作用及影响的规则 | 代码位置 |
| --- | --- | --- | --- | --- |
| 环境变量 | `F54_PROVENANCE` | 进程未设时为关，LogPerf 包装默认传 `1` | 仅 `1` 启用详细 FIRRTL 来源，进程首次读取时缓存。影响 S-02、S-06～S-09、S-11、S-13、S-71～S-73 和其他继承、合并或清理来源的规则记录 | `lib/core/wolvrix.cpp` · `detail::firrtlProvenanceEnabled`，`scripts/f54/logperf.mk` · `LOGPERF_PROVENANCE` |
| pass 参数 | `-top=NAME` | 空，自动选图 | 优先显式名称，其次图模式已选图，再次设计全部顶层，唯一图时回退该图。影响全表作用图 | `lib/transform/grhsim-simplify/passes.cpp` · `makeSimplifyPass`、`StagePass::selectGraphs`，`lib/transform/grhsim-guide/static-activity.cpp` · `makeGuideStaticActivityPass`、`StaticActivityPass::selectGraphs` |
| pass 参数 | `-threads=N` | 1 | 正整数。影响使用 `parallelFor` 的规划、测量及验证并行度 | `lib/transform/grhsim-simplify/passes.cpp` · `makeSimplifyPass`，`lib/transform/grhsim-guide/static-activity.cpp` · `makeGuideStaticActivityPass`，`include/transform/grhsim-simplify/simplify.hpp` · `parallelFor` |
| pass 参数 | `-require-dead-operation` | 关。F54 驱动每轮显式打开 | 批次有死运算时才执行删除。S-21，间接影响 S-22 的清理 | `lib/transform/grhsim-simplify/passes.cpp` · `makeSimplifyPass`；`lib/transform/grhsim-simplify/eliminate.cpp` · `eliminateDeadCode` |
| pass 参数 | `-coalesce=0/1` | 1 | 同一状态、同一事件门下的标量写口归并。S-54、P-130 | `lib/transform/grhsim-simplify/eliminate.cpp` · `coalesceWriters` |
| pass 参数 | `-self-hold=0/1` | 1 | 提取显式使能及写数据。S-52、S-53 | `lib/transform/grhsim-simplify/eliminate.cpp` · `planHold`、`rewriteHolds` |
| pass 参数 | `-identity=0/1` | 1 | 删除恒等写。S-51 | `lib/transform/grhsim-simplify/eliminate.cpp` · `planHold` |
| pass 参数 | `-invariant=0/1` | 1 | 消除保持初值的标量状态。S-56 | `lib/transform/grhsim-simplify/state-declarations.cpp` · `optimizeStateDeclarations` |
| pass 参数 | `-unread=0/1` | 1 | 消除无人读状态。S-55 | `lib/transform/grhsim-simplify/state-declarations.cpp` · `optimizeStateDeclarations` |
| pass 参数 | `-duplicate=0/1` | 1 | 合并转移等价的标量寄存器。S-57 | `lib/transform/grhsim-simplify/state-declarations.cpp` · `optimizeStateDeclarations` |
| pass 参数 | `-groups=0/1` | 1 | 标记共享事件门和使能的候选写组，关时移除旧注记。P-131 | `lib/transform/grhsim-simplify/passes.cpp` · `annotateWriteGroups` |
| pass 参数 | `-checkpoint=PATH` | 空 | verify 成功时写检查点。无改写规则，驱动常规调用传阶段一检查点路径 | `lib/transform/grhsim-simplify/passes.cpp` · `StagePass::run`、`writeCheckpoint` |
| pass 参数 | `-model-output=PATH` | 空 | stats 将结构计数另写 JSON。无改写规则，F54 驱动为阶段一统计显式传入 | `lib/transform/grhsim-simplify/passes.cpp` · `StagePass::run`、`writeStats` |
| 命令行 | `--simulation-model` | 阶段一独立驱动为唯一值 `event-staged`，香山脚本必填，香山根 Make 默认 `event` | 香山切换 `event-staged` 时使用本表流水线并运行 S-01。独立阶段一驱动以同名模式运行时默认省略二态投影 | `scripts/f54/simplify.py` · `main`、`run_simplify`，`scripts/wolvrix_xs_grhsim.py` · `parse_args`、`run_event_staged`，`scripts/f54/emit.py` · `generate_staged` |
| 命令行 | `--threads` | 4 | F54 驱动传 `-threads`，选择同一套规则的规划并行度 | `scripts/f54/simplify.py` · `main`、`run_simplify`；`scripts/f54/emit.py` · `main` |
| 命令行 | `--flatten-threads` | 省略或 0 时，`event-staged` 使用 4 | 香山入口将数量传给 F54 驱动，最终传 `-threads` | `scripts/wolvrix_xs_grhsim.py` · `run_event_staged` |
| 命令行 | `--top` | 阶段一 run 自动识别，checkpoint-test 必填 | 选择前端输入顶层，最终传 `-top`。全表作用图 | `scripts/f54/simplify.py` · `main`、`read_input`、`run_simplify` |
| 命令行 | `--input` | run 必填 | 指定独立入口要处理的 SV、FIRRTL 或扁平 GRH JSON。全表输入 | `scripts/f54/simplify.py` · `main`、`read_input` |
| 命令行 | `--output` | run 必填 | 指定独立入口的报告、计时和检查点目录。无改写规则 | `scripts/f54/simplify.py` · `main`、`run_simplify` |
| 命令行 | `--dut-dir` | hdlbits 必填 | 指定阶段一批量输入目录，选取 `dut_*.v`，顶层固定为 `top_module`。全表输入 | `scripts/f54/simplify.py` · `main`、`run_suite` |
| 命令行 | `--inputs` | firrtl 必填 | 指定阶段一批量 FIRRTL 输入，逐设计选图。全表输入 | `scripts/f54/simplify.py` · `main`、`run_suite` |
| 命令行 | `--fixed-points` | 空 | determinism 模式比较检查点字节后可检查固定点个数。检查 S-20 的产物，无图改写 | `scripts/f54/simplify.py` · `main`、`check_determinism` |
| 命令行 | `--sources-manifest` | 空 | 香山入口用混合 FIRRTL/SV 清单供给阶段一前端。全表输入 | `scripts/wolvrix_xs_grhsim.py` · `parse_args`、`run_event_staged` |
| 命令行 | `--resume-from-flat-grh` | 关 | 香山入口以扁平 GRH JSON 为阶段一输入，跳过阶段一驱动的 XMR 解析和层级展开前置处理。全表输入 | `scripts/wolvrix_xs_grhsim.py` · `run_event_staged`；`scripts/f54/simplify.py` · `run_simplify` |
| 命令行 | `--checkpoint-dir` | 空，香山入口使用最终 GRH JSON 同目录的 `event-staged/` | 指定阶段检查点和报告根目录。影响 verify 检查点与 stats 报告位置 | `scripts/wolvrix_xs_grhsim.py` · `run_event_staged` |
| 命令行 | `--store-grh-checkpoints`／`--no-store-grh-checkpoints` | 开 | 香山入口控制自动检查点，影响阶段一 verify 是否收到 `-checkpoint` | `scripts/wolvrix_xs_grhsim.py` · `run_event_staged` |
| 命令行 | `--no-checkpoints` | 关 | F54 生成驱动关闭阶段检查点，影响 verify 是否收到 `-checkpoint` | `scripts/f54/emit.py` · `main` |
| 命令行 | `--from-stage2` | 关 | F54 生成驱动从阶段二检查点开始，跳过阶段一。影响全表执行入口 | `scripts/f54/emit.py` · `main`、`generate_staged` |
| Make 变量 | `F54_THREADS` | 4，LogPerf 包装以 `LOGPERF_THREADS` 覆盖，缺省为 16 | 向 F54 驱动传线程数 | `scripts/f54/simplify.mk` · `F54_RUN_STAGE1`，`scripts/f54/emit.mk` · `F54_RUN_STAGE3`、`F54_ENTRY_FLAGS`，`scripts/f54/logperf.mk` · `_logperf_generate` |
| Make 变量 | `F54_WORK` | `$(REPO_ROOT)/ptmp/firrtl-ingest/F54/rounds/R01` | 阶段一工作目录，决定 `F54_OUTPUT` 缺省值以及临时路径和批量产物路径。影响生成路径 | `scripts/f54/simplify.mk` · `F54_RUN_STAGE1` |
| Make 变量 | `F54_INPUT` | 空，run 需要输入 | 传 `--input`，全表输入 | `scripts/f54/simplify.mk` · `run_f54_stage1` |
| Make 变量 | `F54_TOP` | 空，自动选图 | 非空时传 `--top`，全表作用图 | `scripts/f54/simplify.mk` · `run_f54_stage1` |
| Make 变量 | `F54_OUTPUT` | `$(F54_WORK)/stage1` | 传 `--output`，控制阶段一检查点、模型、计时及日志位置 | `scripts/f54/simplify.mk` · `run_f54_stage1` |
| Make 变量 | `F54_HDLBITS_DUTS` | `$(REPO_ROOT)/testcase/hdlbits/dut` | 传 `--dut-dir`，全表批量输入 | `scripts/f54/simplify.mk` · `run_f54_hdlbits` |
| Make 变量 | `XS_FIRRTL_FLATTEN_THREADS` | 空 | 香山入口传 `--flatten-threads` | `Makefile` · `xs_firrtl_grhsim` |
| Make 变量 | `XS_FIRRTL_SIMULATION_MODEL` | `event` | 香山入口选择模型，`event-staged` 时启用本表流水线 | `Makefile` · `xs_firrtl_grhsim` |
| Make 变量 | `F54_STAGE3_CHECKPOINTS`、`XS_GRHSIM_STORE_GRH_CHECKPOINTS` | 均为 1，F54 香山、ROB 和 LogPerf 专用包装显式关闭 | 控制 Python 是否向阶段一 verify 传 `-checkpoint` | `scripts/f54/emit.mk` · `run_f54_stage3`，`Makefile` · `xs_firrtl_grhsim`，`scripts/f54/rob-models.mk`、`scripts/f54/logperf.mk` |
| Make 变量 | `F54_STAGE3_FROM_STAGE2` | 0 | 值为 1 时传 `--from-stage2`，跳过阶段一 | `scripts/f54/emit.mk` · `run_f54_stage3` |

七个状态参数只接受 `0/1`，直接 pass 的默认值均为 `1`，见 `include/transform/grhsim-simplify/simplify.hpp` 的 `StateOptions`。F54 Python 省略这些参数，Make 无对应变量。二态投影的入口见 S-01。运算和图的活动率注记分别保存在 `f54.activity` 和 `f54.activity-default`，逐值覆盖保存在 `f54.value-activities`。切片常数上限、S-71～S-73 的静态成本及最多两轮均由代码规定。

## 规范形式

F55 §3.1 要求在等成本的等价形式间保留显式条件及完整语义。以下符合性按 F55 §3.1 推断。

| 对象 | 现有形式与规则 | 按 F55 §3.1 判定 |
| --- | --- | --- |
| 寄存器写 | `fire`、`enable`、各轴索引、数据、掩码依序占操作数，索引和掩码随写口种类出现，目标与 `writerOrder` 为属性。S-04、S-51～S-53 | 符合。更新条件和写优先级可直接读取。符合 S-53 的自保持 mux 改为显式条件写 |
| 事件和调用 | 去重排序的共享边沿检测器接 OR，保留检测沿、历史初值及求值失败时的回退标志。调用显式分出 `fire`、一位条件和实参，无事件调用使用常真门。锁存写直接用电平使能。S-02、S-03、S-05～S-07 | 边沿和操作使能各自可见，门前缀共享。各调用独立生成宽条件的归约 |
| 锁存器读取 | 有对应写口时保留状态快照和透明路径。可证全一的掩码直接选数据，部分掩码用二态整值位运算或四态逐位选择。S-14～S-16 | 符合。状态保持、透明条件和四态 X/Z 行为均显式表示 |
| 数组形状与访问 | 普通数组保留形状与元素索引，写口区分整写、索引写、掩码写和填充。环内索引状态读先取完整快照。拆出的平坦位片重拼后保留整值身份和形状。S-04、S-08、S-17～S-19、P-121～P-126、S-47、S-49～S-50 | 多维范围、位依赖及获证轴的常量下标或界内事实可直接查看。动态数组更新拆片后，整组更新信息分散到各片的选择链 |
| 数组读的选择 | 对同一数组值或同一状态做多次读取，且恰一轴的获证界内下标数值变化时，可将结果 mux 移到下标，并用一次新读替代旧叶读。S-73 | 静态运算数减少，归化简 |
| 组合环 | 透明锁存读和环内索引状态读先显式化，沿静态位关系和可达窗口拆片。每个残余纯组合循环 SCC 收缩为一个引用私有子图的 `grhsim.fixedPoint`，保留外图边界。S-14、S-17～S-20、P-121～P-126 | 固定点记录共同收敛的成员及边界。位片改写提供伪环判定所需的依赖，部分改写会增加运算 |
| 初始化、DPI 与系统函数 | 声明保留类型化 InitSpec，DPI 签名决定实参的符号视图。系统函数记录副作用、采样身份和范围。S-09～S-12 | 符合。支持的初始化、转换和副作用直接可见 |
| 逻辑域 | 四态至二态投影只在选定模式下运行。S-01 | 模式选择改变 X/Z 语义。等价表示的判准适用于选定模式内 |
| 常量、别名及等价运算 | 满足运算种类、类型和位宽条件且至少有一个输入定义可删除的全常量运算折为同类型常量。省去可删别名或复制，保留受保护的值。S-22～S-30、S-46～S-47 | 保留类型和公开绑定。表达式 CSE 的共享范围受拓扑层和值保护限制 |
| 标量寄存器 | 能证明保持初值时将读改为常量。符合类型、初值和转移签名条件的声明在全图共享。S-56～S-57 | 静态事实直接反映为常量或同一状态，保留读取结果身份 |
| 来源 | `f54.source` 和 `f54.value-sources` 以文本保存来源，保留声明符号。S-13 | 保留可追溯名字，原 SemanticTree 的所有权和边界不再表示 |
| 同门写序和写组 | 满足条件时删除恒假或被覆盖的写。不同使能的兼容写可合并使能并使用数据 mux，保留段尾写序。剩余写口按共同门和使能标记为候选组。S-54、P-130、P-131 | 删除无效果的写归化简。合并和成组涉及分图取舍，实际共用守卫还受写序和依赖约束 |

## 未归类、疑点与边界

- `lib/transform/grhsim-simplify/verify.cpp` 的 `verifyGraph`、`verifyFire`、`verifyRows` 只检查规范形式和数据完整性，行为见 pass 清单。`passes.cpp` 的检查点及统计报告路径和 `lib/transform/grhsim-guide/static-activity.cpp` 的活动率注记也见该清单。这些行为未计作改写。
- `lib/transform/grhsim-simplify/import.cpp` 的 `planConversion`、`importGraph` 拒绝未扁平实例、黑盒、XMR、未链接状态或 DPI、冲突结果、重复写序以及已有驱动的 inout 输入侧。`InitialValue::get` 未求出静态值时，`importGraph` 写入 `1'h0` 和回退标志。现有实现未说明该回退能否换成保留更多语义的历史表示。
- `lib/transform/grhsim-simplify/normalize.cpp` 的 `planSplit`、`Materializer::split` 紧接在最终收缩 SCC 前。待迁移的位片运算目前参与区分伪环与真环，代码未给出迁出后在化简阶段保留位依赖的接口。`FeedbackEdits::save`、`FeedbackEdits::rollback` 和 `ValueSources::publish` 分别服务错误恢复和来源注记。
- `lib/transform/grhsim-simplify/eliminate.cpp` 的 `readIndex` 按位解释 `sliceArray` 索引。共享常量识别拒绝有符号负值，后续位事实可恢复部分 ≤64 位情形。实现未单列更宽且有符号的负常量。`rewriteAssemblies` 的字段比较筛选能穿过等宽 `assign`，提交时直接查当前操作数的布局。
- `lib/transform/grhsim-simplify/state-declarations.cpp` 的 `sameTransition` 比较有序写口的种类及操作数，初值和类型另行比较。它合并转移签名相同的声明，范围为标量寄存器。本阶段的静态数组拆分发生在组合构造与反馈值上。按元素拆分状态声明的通用 pass 单独注册为 `split-static-array`，见 `lib/transform/pass_factory.cpp` 的 pass 分派和 `lib/transform/split_static_array.cpp` 的 `SplitStaticArrayPass::run`，位于本轮阶段一范围之外。
