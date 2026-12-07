# GRHSIM-event 化简规则表

| 编号 | 名称 | 现有 pass | 归属 | 状态 |
| --- | --- | --- | --- | --- |
| S-01 | 四态 Logic 类型投影到二态 | `grhsim-stage1-project-two-state` | 化简 | 已实现 |
| S-02 | 事件列表转成共享检测器及事件门 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-03 | 事件历史初值显式化 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-04 | 寄存器写口显式带事件门 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-05 | 锁存器写保留电平使能 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-06 | 系统任务及 DPI 调用显式带事件门 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-07 | 宽调用条件压为一位归约 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-08 | 数组写索引显式取平面整数视图 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-09 | DPI 实参显式取签名的符号视图 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-10 | 系统函数显式记载副作用及采样身份 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-11 | 缺驱动 Logic 值补域默认常量 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-12 | 状态声明类型和 InitSpec 显式化 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-13 | 语义节点所有权转为来源注记 | `grhsim-stage1-import` | 化简 | 已实现 |
| S-14 | 显式表示锁存器透明读 | `grhsim-stage1-normalize` | 化简 | 已实现 |
| S-15 | 二态锁存器的掩码合并 | `grhsim-stage1-normalize` | 化简 | 已实现 |
| S-16 | 四态锁存器的逐位掩码合并 | `grhsim-stage1-normalize` | 化简 | 已实现 |
| S-17 | 反馈内索引状态读分离为快照和选择 | `grhsim-stage1-normalize` | 化简 | 已实现 |
| S-18 | 按静态位映射拆开伪环 | `grhsim-stage1-normalize` | 化简 | 已实现 |
| S-19 | 常量移位与二次幂除余的静态位投影 | `grhsim-stage1-normalize` | 化简 | 已实现 |
| P-121 | 逐位运算按片段执行 | `grhsim-stage1-normalize` | 分图 | 待迁移至分图 |
| P-122 | 整值多路选择按片段执行 | `grhsim-stage1-normalize` | 分图 | 待迁移至分图 |
| P-123 | 动态数组读取重组为片段数组 | `grhsim-stage1-normalize` | 分图 | 待迁移至分图 |
| P-124 | 有序数组更新拆为每片段的选择链 | `grhsim-stage1-normalize` | 分图 | 待迁移至分图 |
| P-125 | 二态算术按低位前缀求值 | `grhsim-stage1-normalize` | 分图 | 待迁移至分图 |
| P-126 | 动态移位与位切片使用可达窗口 | `grhsim-stage1-normalize` | 分图 | 待迁移至分图 |
| S-20 | 纯组合强连通分量收缩为固定点 | `grhsim-stage1-normalize` | 化简 | 已实现 |
| S-21 | 删除不可达运算和值 | `grhsim-stage1-eliminate` | 化简 | 已实现 |
| S-22 | 折叠全常量的纯运算 | `grhsim-stage1-eliminate` | 化简 | 已实现 |
| S-23 | 共享完全等价的单结果运算 | `grhsim-stage1-share` | 化简 | 已实现 |
| S-24 | 转接无变化的赋值、单输入拼接及单份复制 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-25 | 删除确定的多路选择 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-26 | 消除等宽静态切片或对齐到拼接整字段的切片 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-27 | 消除单个位归约和幂等二元运算 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-28 | 消去二元运算的单位元 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-29 | 以已有吸收常量替代二元运算 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-30 | 把生产者结果接到已声明的复制目标 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-46 | 从拼接的单一字段提取位段 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-47 | 直用数组构造的静态字段 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| P-127 | 将窄切片下推到多路选择的分支 | `grhsim-stage1-cheapen` | 分图 | 待迁移至分图 |
| P-128 | 将拼接或数组比较拆成逐字段比较 | `grhsim-stage1-cheapen` | 分图 | 待迁移至分图 |
| S-48 | 回收提取改写产生的死构造 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| P-129 | 将数组读取结果的多路选择移到下标 | `grhsim-stage1-cheapen` | 分图 | 待迁移至分图 |
| S-49 | 标注数组读的静态下标 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-50 | 标注数组读的动态下标范围 | `grhsim-stage1-cheapen` | 化简 | 已实现 |
| S-51 | 删除恒等标量写 | `grhsim-stage1-state` | 化简 | 已实现 |
| S-52 | 利用已有写使能消去数据 mux | `grhsim-stage1-state` | 化简 | 已实现 |
| S-53 | 把标量自保持 mux 改为显式条件写 | `grhsim-stage1-state` | 化简 | 已实现 |
| S-54 | 删除被后写覆盖或恒假的同组写口 | `grhsim-stage1-state` | 化简 | 已实现 |
| P-130 | 合并具有不同使能的兼容写口 | `grhsim-stage1-state` | 分图 | 待迁移至分图 |
| S-55 | 删除无人读取的状态 | `grhsim-stage1-state` | 化简 | 已实现 |
| S-56 | 把保持初值的寄存器读改为常量 | `grhsim-stage1-state` | 化简 | 已实现 |
| S-57 | 共享转移签名相同的标量寄存器 | `grhsim-stage1-state` | 化简 | 已实现 |
| P-131 | 按同一事件门和使能标记写组 | `grhsim-stage1-state` | 分图 | 待迁移至分图 |
| P-120 | 标注共用输入的等值解码族 | `grhsim-stage1-decode` | 分图 | 待迁移至分图 |

例子使用操作数顺序，分号后的名字或键值表示属性。下标和位段写法是对应 GRH 操作的简写。所有代码位置以 `wolvrix/` 为根。

## 二态投影 · grhsim-stage1-project-two-state

### S-01 四态 Logic 类型投影到二态

- **匹配与结果**　将四态 Logic 值和 `grh.registerDecl`／`grh.latch` 的四态 Logic 状态类型标为二态。保留宽度、符号性、形状及字面量文本。
- **条件**　只可在 `import` 前执行。类型包括端口值、操作结果和成形 Logic 数组。
- **开关与默认**　显式运行 `grhsim-stage1-project-two-state`。`run_stage1(project_two_state=False)` 默认关闭，F54 的 `generate_staged` 与 medium 驱动调用时显式传 `True`。
- **例子**　二态投影前 `constant(){constValue="2'bx1"} -> x:logic<4state,2>`、`registerDecl @q(){width=2,isSigned=false,domain="4state"}`，投影后 `x:logic<2state,2>`、`@q.domain="2state"`，`constValue` 仍为 `"2'bx1"`。
- **代码位置**　`lib/transform/grhsim-stage1/passes.cpp` `projectTwoState`、`StagePass::run`。
- **归属与状态**　化简，已实现。推断为显式选定二态仿真后的输入类型规范化，运算数与复制数均为零，不依赖活动率或分区，也不选运行时结构。投影会丢失 X/Z 区别。

## 导入 · grhsim-stage1-import

### S-02 事件列表转成共享检测器及事件门

- **匹配与结果**　用尾部触发值与 `eventEdge` 配对，按 `(ValueId.index, ValueId.generation, edge)` 排序去重。每对在全图共享一个 `grhsim.edgeDetect(signal)`，产出无符号二态一位脉冲。按排序用 `grh.bitOr(累积脉冲, 当前脉冲)` 左折，缓存键是两个脉冲值的 `index`。单边沿直接使用检测器的脉冲。
- **条件**　每个触发值是一位无形状 Logic，边沿为 `posedge`、`negedge` 或 `both`。检测器固定 `sampleScope="event-round"`、`historyUpdate="unconditional"`，每轮采样，见 F54 §2.1–2.3。
- **开关与默认**　运行 `import` 即启用。
- **例子**　写口尾部 `[rst,clk,rst]` 配 `[negedge,posedge,negedge]`，另一写口尾部 `[clk,rst]` 配 `[posedge,negedge]`。若 `clk` ID 先于 `rst`，两个门均为 `bitOr(edgeDetect(clk){edge=posedge},edgeDetect(rst){edge=negedge})`，共用两个检测器和一个 `bitOr`。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `Event::operator<`、`planConversion`、`importGraph`。
- **归属与状态**　化简，已实现。显式建立原有边沿判断与析取，IR 增加检测器和析取节点，同一检测或 OR 前缀共享，未复制计算。规范门的形成不依赖画像、活动率或分区，也不决定写口同组。

### S-03 事件历史初值显式化

- **匹配与结果**　每个检测器的历史取其触发值的静态初值，并编码成一位十六进制 `prevInit`。求不到值时用 `1'h0`，并置 `prevInitFallback=true`。
- **条件**　Logic 图输入、inout 的输入侧及可解析的外部实例输出以零参与求值。无定义值按二态零／四态 X，常量按值类型解析，普通寄存器或锁存器读须有且仅有一个 `Constant` 初始化步骤。递归计算所有输入有初值的纯 Logic 操作，遇环或无法求值时返回空。支持 `assign`、算术、比较、位运算、逻辑、归约、移位、`mux`、`concat`、`arrayCreate`、`replicate`、静态／动态／数组切片及纯 `clog2`。结果按位宽和符号属性调整，二态清除未知位。
- **开关与默认**　运行 `import` 即启用。
- **例子**　输入 `clk:u1` 初值为 `0`，`sig=bitNot(clk)` 初值为 `1`，`edgeDetect(sig){edge=posedge}` 得 `prevInit="1'h1"`。若 `sig` 改由不支持静态求值的有副作用调用结果驱动，则得 `prevInit="1'h0",prevInitFallback=true`。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `InitialValue::get`、`InitialValue::evaluate`、`literalBits`、`serializeLiteral`、`importGraph`，`lib/transform/const_fold.cpp` `detail::evaluateLogicOperation`。
- **归属与状态**　化简，已实现。常量求值只写历史属性，零个新增或复制的运行时运算。规则按输入和初值选择属性，与画像、活动率、分区及调度结构无关。

### S-04 寄存器写口显式带事件门

- **匹配与结果**　五种 `grh` 寄存器写口转成同名 `grhsim` 写口，移除尾部事件值并在首位加 `fire`，随后是使能、各轴索引（若有）、数据、掩码（若有）。保留状态符号和 `writerOrder`。删除 `eventEdge`、`clkPolarity`、`firrtl.clockOperand`、`firrtl.asyncResetOperand`。
- **条件**　GRH 寄存器写口要求至少一个触发边沿，使能是一位无形状 Logic，同状态 `writerOrder` 非负且唯一。目标声明有效，数据／掩码与目标种类、宽度、逻辑域匹配。数组填充数据在输入 GRH 中为元素宽度。
- **开关与默认**　运行 `import` 即启用。
- **例子**　以下五种模式均设 `eventEdge=[posedge]`，`clk:u1` 替换为 `f=edgeDetect(clk){edge=posedge}`。`en:u1` 是使能，`x:u8` 是写入数据，`m:u8` 是位掩码，`i:u2` 是 `@a`（四个 8 位元素）的索引。

  - `grh.registerWritePort(en,x,clk){regSymbol=q,writerOrder=0}` → `grhsim.registerWritePort(f,en,x){regSymbol=q,writerOrder=0}`。
  - `grh.registerWriteMaskPort(en,x,m,clk){regSymbol=q,writerOrder=1}` → `grhsim.registerWriteMaskPort(f,en,x,m){regSymbol=q,writerOrder=1}`。
  - `grh.registerWriteArrayPort(en,i,x,clk){regSymbol=a,writerOrder=0}` → `grhsim.registerWriteArrayPort(f,en,i,x){regSymbol=a,writerOrder=0}`。
  - `grh.registerWriteArrayMaskPort(en,i,x,m,clk){regSymbol=a,writerOrder=1}` → `grhsim.registerWriteArrayMaskPort(f,en,i,x,m){regSymbol=a,writerOrder=1}`。
  - `grh.registerFillPort(en,x,clk){regSymbol=a,writerOrder=2}` → `grhsim.registerFillPort(f,en,x){regSymbol=a,writerOrder=2}`。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `translatedKind`、`planConversion`、`importGraph`，`lib/dialect/grh/ops.cpp` `verifyRegisterWrite`，`lib/dialect/grhsim/ops.cpp` `writerVerifier`。
- **归属与状态**　化简，已实现。写口一对一且不复制，使能、数据与事件各自显式，F54 P3 的写优先级保留。不依赖画像、活动率或分区，也不选择 Compute/NBA 或写组。

### S-05 锁存器写保留电平使能

- **匹配与结果**　`grh.latchWritePort(enable,data,mask)` 换成 `grhsim.latchWritePort(enable,data,mask)`，三个操作数位置相同，隐含恒真事件门。锁存器声明和读口仍属 GRH。
- **条件**　无边沿列表，使能是一位无形状 Logic，数据与掩码的宽度及域与锁存器一致，`writerOrder` 非负且对该状态唯一。
- **开关与默认**　运行 `import` 即启用。
- **例子**　`grh.latchWritePort(en:u1,new:u8,mask:u8){latchSymbol=l,writerOrder=0}` → `grhsim.latchWritePort(en,new,mask){latchSymbol=l,writerOrder=0}`。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `translatedKind`、`planConversion`、`importGraph`，`lib/dialect/grhsim/ops.cpp` `writerVerifier`。
- **归属与状态**　化简，已实现。固定方言形式，不增加或复制运算，不依赖活动率、画像、分区或调度形态。

### S-06 系统任务及 DPI 调用显式带事件门

- **匹配与结果**　`grh.systemTask` 和 `grh.dpicCall` 转为同名 `grhsim` 操作。去掉尾部事件值，在调用条件前插入 `fire`，后接原调用参数，DPI 结果 ID 保留。`eventDriven` 按事件列表设定。缺省 `procKind` 按是否有事件取 `always` 或 `always_comb`，缺省 `hasTiming` 等于 `eventDriven`。无事件的调用共享零操作数二态一位常量 `1'h1` 作为门。
- **条件**　调用条件是无形状 Logic，宽条件按 S-07 归约。已给出的 `procKind` 和 `hasTiming` 经检查后保留，`procKind` 须为非空字符串，`hasTiming` 须为布尔值。`clkPolarity` 若存在须与唯一边沿匹配，转换后移除 `eventEdge` 和 `clkPolarity`。系统任务的名称非空且无结果。字面格式仅用于 FIRRTL `printf` 导入所得 `write`。DPI 目标须解析为匹配的导入签名。
- **开关与默认**　运行 `import` 即启用。
- **例子**　`grh.systemTask(ok:u1,msg:u8,clk:u1){name=strobe,eventEdge=[posedge]}` → `grhsim.systemTask(fire,ok,msg){name=strobe,eventDriven=true,procKind=always,hasTiming=true}`，其中 `fire:u1=edgeDetect(clk){edge=posedge,prevInit="1'h0",sampleScope=event-round,historyUpdate=unconditional}`，`clk` 是图输入，按 S-03 以零参与初值求值。`grh.dpicCall(ok,a:u8){targetImportSymbol=foreign} → r:u8` → `grhsim.dpicCall(constant(){constValue="1'h1"},ok,a){targetImportSymbol=foreign,eventDriven=false,procKind=always_comb,hasTiming=false} → r:u8`，这里 `foreign` 接收一个无符号 8 位参数并返回无符号 8 位结果。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `planConversion`、`importGraph`，`lib/dialect/grhsim/ops.cpp` `taskVerifier`、`dpiVerifier`。
- **归属与状态**　化简，已实现。调用数相同，复用门和常量，不复制调用。固定形式显式记录调用条件与事件，供后续保持 F54 P5 调用次数。无画像、活动率、分区或调用分组决策。

### S-07 宽调用条件压为一位归约

- **匹配与结果**　系统任务或 DPI 调用的条件宽度大于一时，以 `grh.reduceOr(condition)` 作为一位无符号、同逻辑域的条件。
- **条件**　输入为 Logic 且形状为空。`fire` 和实际调用参数不参与归约。
- **开关与默认**　运行 `import` 即启用。
- **例子**　无事件的 `grh.systemTask(cond:u2,x:u8){name=display}` → `grhsim.systemTask(constant(){constValue="1'h1"},reduceOr(cond),x){name=display,eventDriven=false,procKind=always_comb,hasTiming=false}`。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `planConversion`、`importGraph`、`makeHelper`。
- **归属与状态**　化简，已实现。增加一个显式归约节点，推断其对应源调用隐含的条件真值计算。逐调用生成，多个调用可产生等价归约，当前未在导入时复用。没有按画像、活动率或分区选择形态。

### S-08 数组写索引显式取平面整数视图

- **匹配与结果**　对于带形状的写索引，以 `grh.assign(index)` 取得去掉 `shape` 的 Logic 视图，保留位宽、符号性和逻辑域，张量状态及写入数据仍保留各自形状。
- **条件**　只检查 `registerWriteArrayPort`、`registerWriteArrayMaskPort` 的索引槽。GRH 允许成形索引按平面整数读取，GRHSIM 写口要求无形状 Logic 索引。
- **开关与默认**　运行 `import` 即启用。
- **例子**　`grh.registerWriteArrayMaskPort(en:u1,idx:logic<2,shape=[2]>,x:u8,m:u8,clk:u1){regSymbol=a,writerOrder=0,eventEdge=[posedge]}` → `grhsim.registerWriteArrayMaskPort(edgeDetect(clk){edge=posedge},en,assign(idx):u2,x,m){regSymbol=a,writerOrder=0}`，其中 `@a` 为四个 8 位元素。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `planConversion`、`importGraph`、`makeHelper`，`lib/dialect/grhsim/ops.cpp` `writerVerifier`。
- **归属与状态**　化简，已实现。增加 IR 视图节点，保留原位模式，不复制原值计算。同一源索引在多个写口可得到多个视图。视图规则由槽位语义决定，与画像、活动率、分区无关。

### S-09 DPI 实参显式取签名的符号视图

- **匹配与结果**　对签名符号性不同的 Logic 输入和 inout 输入侧，插入 `grh.assign(actual)` 产生满足声明的符号视图。只改 `isSigned`，入参顺序先普通输入再 inout。
- **条件**　调用的其他签名部分仍需匹配，包含类型、宽度、标量形状、入参／结果数、返回值和输出符号性。导入前验签允许 Logic 输入符号差异，GRHSIM 调用验签要求一致。
- **开关与默认**　运行 `import` 即启用。
- **例子**　`grh.dpicCall(ok:u1,a:u8,clk:u1){targetImportSymbol=f,eventEdge=[posedge]} → r:u8`，`@f` 为单个 `s8` 输入和 `u8` 返回，改为 `grhsim.dpicCall(edgeDetect(clk){edge=posedge},ok,assign(a):s8){targetImportSymbol=f,eventDriven=true,procKind=always,hasTiming=true} → r:u8`。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `planDpi`、`importGraph`、`makeHelper`，`lib/dialect/grhsim/ops.cpp` `dpiSignature`、`verifyDpiSignature`。
- **归属与状态**　化简，已实现。增加逐实参的位模式视图，不复制原始计算。签名唯一确定视图，不依赖画像、活动率或分区。

### S-10 系统函数显式记载副作用及采样身份

- **匹配与结果**　`grh.systemFunction` 转成 `grhsim.systemFunction`，保留参数和结果，设置 `effect=pure`、`sample` 或 `external`。非纯函数若缺 `sampleId`，填 `grhsim.sample/<操作展示名>`，若缺 `sampleScope`，填 `eval`。已有属性保留，非纯函数的 `sampleId`、`sampleScope` 如提供则须为非空字符串。
- **条件**　名称非空、恰一结果、无事件列表。纯函数名白名单要求 `hasSideEffects=false`（缺省也是 `false`），包括 `clog2`、`bits`、计数和类型转换、数学函数。`random`、`urandom`、`urandom_range`、`time`、`realtime` 是 `sample`，其余是 `external`。图的副作用接口对 `sample` 与 `external` 都返回 `OpEffect::External`。
- **开关与默认**　运行 `import` 即启用。
- **例子**　`grh.systemFunction(x:u8){name=clog2} → n:u32` → `grhsim.systemFunction(x){name=clog2,effect=pure} → n:u32`。`grh.systemFunction @rand(){name=random} → v:s32` → `grhsim.systemFunction @rand(){name=random,effect=sample,sampleId="grhsim.sample/rand",sampleScope=eval} → v:s32`。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `planConversion`、`importGraph`，`include/dialect/grh/system_function.hpp` `systemFunctionEffect`、`isPureSystemFunction`、`isSampledSystemFunction`，`lib/dialect/grhsim/ops.cpp` `functionEffect`、`functionVerifier`。
- **归属与状态**　化简，已实现。调用一对一，按名称和副作用属性记录语义，不增加或复制运算，不依赖画像、活动率、分区或调用分组。

### S-11 缺驱动 Logic 值补域默认常量

- **匹配与结果**　无定义但有用户、为输出或 inout 的 Logic 值，直接绑定为零操作数 `grh.constant` 的原 ID 结果。二态用 `W'h0`，四态用 `W'hx`，`W` 为总位宽。无驱动的非 Logic 报错。
- **条件**　排除顶层输入、inout 的输入侧和由 `firrtl.externalInstanceOutputPorts` 指明的可解析外部实例输出。inout 输入侧若有内部驱动，导入报错。
- **开关与默认**　运行 `import` 即启用。`F54_PROVENANCE=1` 另外给新增常量标记合成来源，默认关闭。
- **例子**　无生产者的 `z:logic<4state,8>` 连接输出 `out` → `constant(){constValue="8'hx"} → z → out`。同宽二态改用 `8'h0`。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `importGraph`，`lib/core/wolvrix.cpp` `detail::firrtlProvenanceEnabled`、`detail::markFirrtlSynthetic`。
- **归属与状态**　化简，已实现。增加常量节点，无运行时计算复制。由逻辑域确定表示，与画像、活动率、分区及调度形态无关。

### S-12 状态声明类型和 InitSpec 显式化

- **匹配与结果**　对原 GRH 寄存器和锁存器声明写回 `width`、`isSigned`、`valueType`、`domain` 及非空 `shape`，以类型化的 `initSpec*` 属性保存初始化步骤。缺 `valueType` 时从各读口的相同结果种类推定声明种类。Real/String 归一为宽度一、无符号、四态域字段。
- **条件**　无显式初始化时，无形状用 `constant`，带形状用 `fill`。默认值为二态 Logic 或 Real 的 `0`、四态 Logic 的 `x`、String 的空字符串。数组首步骤为 `readmem`，或首步骤不是 `constant` 且范围不覆盖全数组，先插入默认 `fill`。合法步骤为 `constant`、`fill`、`random`、`readmem`，缺失起点和数量编码为 `-1`，缺失种子编码为 `0` 且 `hasSeed=false`。
- **开关与默认**　运行 `import` 即启用。
- **例子**　`grh.registerDecl @a(){width=32,isSigned=false,shape=[4],domain="2state",init=[readmem(file="a.hex",format=hex,start=1,count=2)]}` → 同声明加 `valueType=logic`，初始化序列为 `[fill(value="0"),readmem(file="a.hex",format=hex,start=1,count=2)]`，二步骤的 `initSpecStarts=[-1,1]`、`initSpecCounts=[-1,2]`。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `importGraph`，`lib/dialect/grh/builders.cpp` `stateLogicalType`、`setStateLogicalType`、`stateInitSpec`、`explicitStateInitSpec`、`setStateInitSpec`、`validateInitSpec`，`lib/core/wolvrix.cpp` `LogicalType::normalized`。
- **归属与状态**　化简，已实现。声明及初始化步骤保存现有的显式和默认语义，无复制运行时图计算，也不依赖画像、活动率、分区或存储布局取舍。

### S-13 语义节点所有权转为来源注记

- **匹配与结果**　操作保存排序去重的源节点全名 `f54.source`，值保存到图级 `f54.value-sources` 的交替 `[值名,源名,…]` 列表。有来源的临时值固化其名字。检测器及事件门合并消费者来源，调用条件与操作数视图继承原操作来源。移除语义树成员和 `semanticPortNames`、`semanticPortNodes`。导入后设置 `f54.stage1-imported=true` 和 `grhsim.model="event-staged"`。
- **条件**　所有成员引用须解析至有效语义节点。导入标记为真时直接返回。FIRRTL 详细来源开启时，给辅助操作加 `f54.firrtl.provenance-synthetic=true`，普通来源记录排序去重后最多保留 8 条，每条依次为文件、模块、实例、行号、Scala 位置，截断数另记。
- **开关与默认**　运行 `import` 即启用一般来源注记。`F54_PROVENANCE` 未设时默认关闭，精确值 `1` 开启 FIRRTL 来源。
- **例子**　`tmp=grh.bitNot(a)`，该操作与 `tmp` 属节点 `cpu`，且 `tmp` 无已登记的符号 → 操作 `f54.source=["cpu"]`，值获以原展示名 `tmp` 登记的符号，图 `f54.value-sources=["tmp","cpu"]`，语义节点成员移除。
- **代码位置**　`lib/transform/grhsim-stage1/import.cpp` `sourceNames`、`storeSources`、`storeValueSources`、`publishHelper`、`importGraph`，`lib/core/wolvrix.cpp` `detail::firrtlProvenanceEnabled`、`detail::mergeFirrtlProvenance`、`detail::addFirrtlProvenance`。
- **归属与状态**　化简，已实现。把来源信息改为扁平图可保存的注记，无计算增加或复制，无画像、活动率、分区或调度结构选择。

## 规范化 · grhsim-stage1-normalize

### S-14 显式表示锁存器透明读

- **匹配与结果**　同一 `latchSymbol` 有写口 `latchWritePort(enable, data, mask)` 的 `latchReadPort()`。读取改成 `mux(enable, updated, saved)`，`saved` 由新增的无操作数状态读取得。保留原读取结果身份及写口。全掩码时 `updated=data`，部分掩码由 S-15／S-16 取得。四态使能先算 `caseEq(enable, 1'b1)`。
- **条件**　每个锁存器最多一个写口，多写口报错，找不到写口的读取保留。两个操作须通过定义校验。全掩码识别直接常量 `'1` 或扩到原位宽后全已知且全为 1 的字面值。
- **开关与默认**　自动执行。首次成功展开后写布尔元数据 `f54.latch-reads-normalized=true`，后续跳过透明读展开。
- **例子**　`L=latchReadPort(){latchSymbol=q}`，`latchWritePort(en,d,2'b11){latchSymbol=q}` → `saved=latchReadPort(){latchSymbol=q}`，`L=mux(en,d,saved)`。这里 `en` 是一位二态使能，`d` 是两位二态数据。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `planTransparentLatchReads`、`isFullLatchMask`、`TransparentLatchRead::expand`。
- **归属与状态**　化简，已实现（推断）。引入选择和状态快照以显式表示原有的透明语义，无纯计算复制，无活动率、画像或分区取舍。

### S-15 二态锁存器的掩码合并

- **匹配与结果**　S-14 的二态部分掩码读取将 `updated` 设为 `bitXor(saved,bitAnd(bitXor(data,saved),mask))`，仍以 `enable` 选择更新值与快照。
- **条件**　读结果为二态，掩码未静态证明全 1。合并使用三次整宽位运算。
- **开关与默认**　随 S-14。
- **例子**　对 `q` 的三位读取 `L` 和写口 `latchWritePort(en,3'b101,3'b011){latchSymbol=q}` → `L=mux(en,bitXor(saved,bitAnd(bitXor(3'b101,saved),3'b011)),saved)`。当 `saved=3'b010` 且 `en=1`，`L=3'b001`。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `TransparentLatchRead::expand`。
- **归属与状态**　化简，已实现（推断）。新增三个显式位运算以表示原有的掩码合并，固定按二态语义选整宽形式。无活动率、画像或分区取舍。

### S-16 四态锁存器的逐位掩码合并

- **匹配与结果**　S-14 的四态部分掩码读取对每位求 `mux(caseEq(mask[i],1'b1),data[i],saved[i])`，从高到低拼回 `updated`。掩码为 X/Z 时该位保持，已选数据的 Z 原样传递。
- **条件**　读结果为四态，掩码未静态证明全 1。一位值直接使用，宽值的每位以 `sliceStatic` 取得。
- **开关与默认**　随 S-14。
- **例子**　两位四态 `latchWritePort(en,2'bz0,2'b1x){latchSymbol=q}` 对应的读取 → `hi=mux(caseEq(1'b1,1'b1),1'bz,saved[1])`，`lo=mux(caseEq(1'bx,1'b1),1'b0,saved[0])`，`L=mux(caseEq(en,1'b1),concat(hi,lo),saved)`，其中 `saved=latchReadPort(){latchSymbol=q}`。当 `en=1` 且 `saved=2'b01`，`L=2'bz1`。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `TransparentLatchRead::expand`、`TransparentLatchRead::slice`。
- **归属与状态**　化简，已实现（推断）。增加逐位操作以显式保留过程式掩码语义，覆盖位固定由四态语义决定。无活动率、画像或分区取舍。

### S-17 反馈内索引状态读分离为快照和选择

- **匹配与结果**　环内 `registerReadArrayPort(i0,…){regSymbol=s}` → 无操作数 `registerReadPort(){regSymbol=s}` 取得完整状态形状，再以 `sliceArray(snapshot,i0,…)` 产生后缀形状。有原平坦结果视图时以 `assign(sliced)` 保留原结果类型。
- **条件**　索引数为 1 至状态秩，否则报错。某轴的有符号索引位宽小于 `bit_width(extent-1)+1` 时，复制符号位拼至该宽度，使负值的无符号位模式越界。改写后重新求强连通分量。
- **开关与默认**　自动执行。
- **例子**　`s` 形状 `[4,2]`，每叶两位，环内 `r=registerReadArrayPort(i){regSymbol=s}` 的 `r` 是四位平坦值，`i` 是两位有符号。得到 `snapshot=registerReadPort(){regSymbol=s}`，`idx=concat(sliceStatic(i){start=1,end=1},i)`，`row=sliceArray(snapshot,idx)` 形状 `[2]`，`r=assign(row)`。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `expandIndexedRead`、`normalizeGraph`。
- **归属与状态**　化简，已实现（推断）。固定分离状态读与纯选择，使反馈内部可只保留纯操作并显式保留状态访问和索引。可以增加视图和符号扩展。依据为类型、索引与环结构，无活动率、画像或分区取舍。

### S-18 按静态位映射拆开伪环

- **匹配与结果**　对环内等宽 `assign`、`concat`、`arrayCreate`、`replicate`、`sliceStatic`、已知合法偏移的 `sliceDynamic` 和已知合法坐标且最终位段落在基值内的 `sliceArray` 建结果区间到输入区间的映射。按片段直接转接对应源。单片复用原操作，多片由原操作按高片至低片的顺序 `concat`，保留整值原结果。跨域转接使用单输入 `concat`。
- **条件**　单结果正宽度 Logic。拼接宽度总和匹配，复制宽度整除，切片范围有效。静态数组切片按前缀坐标逐轴累加 `index * stride`，每轴先以轴长缩小步幅，元素 0 从最低位开始。传播切点直到闭包。物化由 SCC 拆分计划的 `useful` 标志控制，新增内部切点等结构变化会置位。常量索引共用 `boundedConstantIndex`，检查至多 16 个定义，跟踪等宽 `assign`，拒绝未知或负值，超过 64 个有效位时饱和至 `UINT64_MAX`。
- **开关与默认**　自动执行。
- **例子**　`a=arrayCreate(x,h)` 的形状为 `[2]`，`x,h` 均为两位，`low=sliceArray(a,1'b0)`，`h=bitNot(low)` → `p0=assign(x)`，`p1=assign(h)`，`low=assign(p0)`，`h=bitNot(low)`，`a=concat(p1,p0)` 保留原形状。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `arrayOffset`、`planProjection`、`planSplit`、`Materializer::view`、`Materializer::forward`、`Materializer::split`、`Materializer::project`。`lib/transform/constant_index.hpp` 中 `boundedConstantIndex`、`constantIndexImpl`。
- **归属与状态**　化简，已实现（推断）。可以增加别名、切片和拼接，静态位依赖变精确且无计算锥复制。没有活动率、画像或分区选择。这里的切点划分的是值的位区间。

### S-19 常量移位与二次幂除余的静态位投影

- **匹配与结果**　环内 `shl`、`lShr`、`aShr` 的已知移位量构成输入的静态位映射。空区间填零，带符号的 `aShr` 空区间转接或复制符号位。`div(data,2^k)` 转为逻辑右移的位映射，`mod(data,2^k)` 保留低 (k) 位，其余填零。
- **条件**　单结果正宽度 Logic。移位数据与结果等宽，位移量夹到位宽。除余的数据无符号、两输入均二态，数据与结果等宽，常量除数正且仅一位置位，除数宽度至多为结果宽度。
- **开关与默认**　自动执行。
- **例子**　四位环内 `q=shl(d,3'd2)`，`d=concat(q[1:0],x)`，`x` 两位 → `q[1:0]=2'd0`，`q[3:2]=assign(d[1:0])`，`q=concat(q[3:2],q[1:0])`，且分片后的 `d[1:0]` 来自 `x`。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `planProjection`、`planSplit`、`Materializer::project`。
- **归属与状态**　化简，已实现（推断）。静态连线与填充代替原运算，可增加图操作数，无原运算复制、活动率、画像或分区取舍。

### P-121 逐位运算按片段执行

- **动作**　环内 `bitAnd`、`bitOr`、`bitXor`、`bitXnor`、`bitNot` 的每个结果片段以同一运算作用于输入的对应片段，拼接保持整值结果。
- **依据**　单结果正宽度 Logic，所有输入为等宽 Logic。SCC 的静态位映射传播切点至闭包，拆分计划在出现新增切点等情形时生效。当前不读取分图指导模型。
- **约束**　各结果片段只使用对应输入位，保留逻辑域、结果类型和结果身份。复制仅涉及纯运算，拆后重算 SCC。
- **开关与默认**　自动执行。
- **例子**　两位 `a=concat(hi,x)`，`b=bitXor(a,2'b01)`，`hi=sliceStatic(b){sliceStart=0,sliceEnd=0}` → `a0=assign(x)`，`a1=assign(hi)`，`b0=bitXor(a0,1'b1)`，`b1=bitXor(a1,1'b0)`，`hi=assign(b0)`，`a=concat(a1,a0)`，`b=concat(b1,b0)`。`x` 为一位，例中常量片段用其值表示。
- **归属与状态**　分图，待迁移至分图（推断）。拆分可能复制运算结点。当前判据独立于画像和实际分区，拆片后的执行量与活动率及分区有关。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `planProjection`、`planSplit`、`Materializer::split`、`Materializer::project`。

### P-122 整值多路选择按片段执行

- **动作**　将环内 `mux(sel,t,f)` 的两支按相同位区间拆开，各片段共用原选择器，再拼回原结果。
- **依据**　选择器一位，两分支与结果等宽，结果为正位宽 Logic。沿静态 SCC 位关系传播切点，按 S-18 的拆分计划标志决定物化。
- **约束**　保留选择器的逻辑域和四态选择行为，只复制纯运算，拆后重算 SCC。
- **开关与默认**　自动执行。
- **例子**　`pack:u2=concat(tap,x)`，`y:u2=mux(en,pack,c)`，`tap:u1=sliceStatic(y){sliceStart=0,sliceEnd=0}`。`en` 和 `x` 为一位输入，`c:u2=constant(2'b01)`。拆分后 `y0=mux(en,x,sliceStatic(c,0,0))`，`y1=mux(en,tap,sliceStatic(c,1,1))`，`tap=assign(y0)`，`y=concat(y1,y0)`，同时保留 `pack` 的原结果。省略生成的等宽别名。
- **归属与状态**　分图，待迁移至分图（推断）。可由一个整值选择变成多个片段选择。当前仅按静态位依赖决策，片段分开执行的收益取决于活动率与分区。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `planProjection`、`planSplit`、`Materializer::split`、`Materializer::project`。

### P-123 动态数组读取重组为片段数组

- **动作**　对环内未获得静态偏移的 `sliceArray(base,i0,…)`，按各候选行映射同一结果片段。将片段拼成保留原索引前缀形状的新数组，以原索引读取。不可达行填零，消除其数据依赖。若结果仍有形状，先读平坦值再转接，保留原结果形状。
- **依据**　单结果正宽度 Logic。索引数为 1 至数组秩，输入位宽为结果位宽的整数倍，按索引前缀逐轴缩小后的宽度等于结果宽度。`possibleArrayRows` 逐轴用 `旧展平行号 × 本轴长度 + 下标` 扩展候选行。已知轴取常量，未知轴位宽 `w<31` 时取 `0…2^w-1`，否则上界为总行数减 1。累计行号截到总行数范围，单轴范围可以保守包含越界下标。不可达行或新增内部切点可使 SCC 的拆分计划进入物化。
- **约束**　以原展平坐标计算候选行，保留原索引、索引前缀形状及越界行为。拆后重算 SCC。
- **开关与默认**　自动执行。
- **例子**　`a:logic<4,[4]>=arrayCreate(x0,x1,x0,feedback)`，`r:u1=sliceArray(a,idx)`，`feedback:u1=bitNot(r)`，输入 `x0`、`x1`、`idx` 均为 `u1`。`idx` 只可选 0 或 1。省略等宽别名后得到形状 `[4]` 的 `a_read=concat(z,z,x1,x0)`，`z:u1=constant(1'd0)`，`r=sliceArray(a_read,idx)`。`a` 改由高至低拼接四个元素，原数组值保持。若 `r` 被切成多个片段，每片各自构造读取数组。
- **归属与状态**　分图，待迁移至分图（推断）。可增加拼接和动态读取，选择按片段重组。当前依据静态位宽和 SCC，片段读取的收益可受活动率与分区影响。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `possibleArrayRows`、`planProjection`、`planSplit`、`Materializer::project`。

### P-124 有序数组更新拆为每片段的选择链

- **动作**　环内 `combArrayUpdate(base, enable0,indices0…,data0, …){indexCounts}` 按地址范围投影到片段。跳过确定关闭或常量越界的更新。动态坐标构造 `eq(index,coordinate)`，与使能相与。每片段按原顺序用 `mux(guard,payload,prior)` 合并。最后一次静态无条件覆盖以前的值和较早更新可以省去。
- **依据**　操作通过 `verifyCombArrayUpdate`。各轴动态索引位宽 (w<63) 时枚举至 `min(extent,2^w)` 的开区间上界，否则枚举轴长。即使没有新增位切点，SCC 内的数组更新也标为可改写。当前不读取分图指导模型。
- **约束**　每组索引个数取自 `indexCounts`。保持更新顺序、部分数组范围与四态条件经 `bitAnd` 和 `mux` 合并的语义。这里只处理纯组合数组值，无状态写口复制。
- **开关与默认**　自动执行。
- **例子**　`old0=sliceArray(a,1'b0)`，`a=combArrayUpdate(a,1'b1,1'b0,old0,1'b1,1'b0,x,1'b1,1'b1,y){indexCounts=[1,1,1]}`，`a` 形状 `[2]`，`old0,x,y` 各一位 → `a0=assign(x)`，`a1=assign(y)`，`a=concat(a1,a0)`。动态 `(en,i,d)` 对 0 号片段的更新为 `mux(bitAnd(en,eq(i,0)),d,prior0)`。
- **归属与状态**　分图，待迁移至分图（推断）。动态展开可增加比较和选择，是否省下执行取决于活动率与分区。当前按 SCC 结构与位宽决定。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `planArrayWrites`、`planProjection`、`planSplit`、`Materializer::update`。

### P-125 二态算术按低位前缀求值

- **动作**　环内 `add`、`sub`、`mul` 的结果片段 `[lo,hi)` 分别求输入低至多 `hi` 位的算术，再提取 `[lo,hi)`。若输入前缀跨多个现成片段，拼接这些片段取得输入前缀。
- **依据**　两输入为正位宽二态 Logic，单结果为正位宽 Logic。前缀输入宽度取 `min(hi,inputWidth)`。按 S-18 的拆分计划标志决定物化，切点决定实际前缀数。
- **约束**　低位结果只依赖到对应上界的输入位。四态算术的高位 X/Z 可以影响低位，因此四态输入保留整值依赖。拆后重算 SCC，且只复制纯运算。
- **开关与默认**　自动执行。
- **例子**　`a:u2=concat(tap,x)`，`p:u4=mul(a,c)`，`tap:u1=sliceStatic(p){sliceStart=0,sliceEnd=0}`，`x:u1` 为输入，`c:u2=constant(2'b11)`。省略等宽别名后，`p0:u1=mul(x,sliceStatic(c,0,0))`，`tap=assign(p0)`，`pp2:u2=mul(concat(tap,x),c)`，`pp4:u4=mul(concat(tap,x),c)`，`p1=sliceStatic(pp2,1,1)`，`pHigh=sliceStatic(pp4,2,3)`，`p=concat(pHigh,p1,p0)`。两个宽前缀各自从 `a` 的片段重拼输入，原 `a` 的整值仍保留。
- **归属与状态**　分图，待迁移至分图（推断）。多个片段复制前缀算术并可能重算低位。当前按 SCC 位依赖拆分，执行收益可受活动率和分区影响。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `planProjection`、`planSplit`、`Materializer::view`、`Materializer::project`。

### P-126 动态移位与位切片使用可达窗口

- **动作**　环内动态 `shl(data,offset)`、`lShr(data,offset)`、`sliceDynamic(data,offset)` 的每个结果片段只读取能到达该片段的输入窗口。仍用原偏移。宽窗口下的移位再静态截取目标部分，动态切片将 `sliceWidth` 改为结果片段宽度。
- **依据**　数据和偏移均正宽度 Logic。移位输入与结果等宽且同域，仅支持动态逻辑移位。动态切片要求结果位宽不超过输入。最大偏移为 `min(数据宽度,2^偏移宽度-1)`，偏移宽度至少 31 时取数据宽度。对 `[lo,hi)`，左移窗口为 `[max(0,lo-maxOffset),hi)`，右移或动态切片为 `[lo,min(数据宽度,hi+maxOffset))`。当前不读取分图指导模型。
- **约束**　传播的切点包含正反两向可达范围，窗口内保留原偏移及未知、越界行为。只复制纯运算，拆后重算 SCC。
- **开关与默认**　自动执行。
- **例子**　两位 `a=concat(tap,x)`，`r=shl(a,k)`，`tap=sliceStatic(r){sliceStart=0,sliceEnd=0}`，`x,k,tap` 均为一位 → `r0=shl(x,k)`，`tap=assign(r0)`，`a=concat(tap,x)`，`shifted=shl(concat(tap,x),k)`，`r1=sliceStatic(shifted){sliceStart=1,sliceEnd=1}`，`r=concat(r1,r0)`。中间等宽别名省略。
- **归属与状态**　分图，待迁移至分图（推断）。可由一次动态运算变成多个窗口上的运算。当前依据位宽与 SCC，收益可受活动率和分区影响。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `dynamicShiftPlan`、`planProjection`、`planSplit`、`Materializer::project`。

### S-20 纯组合强连通分量收缩为固定点

- **匹配与结果**　透明读展开、索引状态读分离和位投影后剩余的最大循环强连通分量，各自收缩为 `grhsim.fixedPoint(in0,…){bodyGraph=…}`。私有子图仅带 `in0…`、`out0…` 边界端口。外部输入去重，外用、端口和声明结果保留身份，其他成员值收进子图。保留源位置和来源标注。
- **条件**　数据操作数图上存在多节点 SCC 或自环。成员均为纯操作且无嵌套 `fixedPoint`，否则报错。子图置 `f54.fixedPointBody=true`，之后由 `verify` 校验边界类型、值绑定、操作定义，以及整个子图恰为一个循环 SCC。
- **开关与默认**　自动执行。
- **例子**　`x:u1` 为输入，`u:u1=bitXor(x,v)`，`v:u1=bitNot(u)`，`y:u1=assign(u)` 为输出。收缩后外图为 `u=fixedPoint(x){bodyGraph=B}`、`y=assign(u)`。私有 `B` 内 `u'=bitXor(in0,v')`、`v'=bitNot(u')`，一位输出 `out0` 绑定 `u'`，一位输入 `in0` 对应外部 `x`。
- **代码位置**　`lib/transform/grhsim-stage1/normalize.cpp` 中 `cyclicComponents`、`collectBoundary`、`fillBody`、`prepareContraction`、`normalizeGraph`、`verifyFixedPoint`。验证入口为 `lib/transform/grhsim-stage1/verify.cpp` 中的 `verifyGraph`。
- **归属与状态**　化简，已实现（推断）。固定表示保留了必须共同收敛的循环和输入输出边界。原成员从外图移入子图，无运行时副本或活动率、画像、分区取舍。固定点内部的后续调度属于分图和发射。

## 消除 · grhsim-stage1-eliminate

### S-21 删除不可达运算和值

- **匹配与结果**　从有副作用的运算和已声明运算，以及端口、已声明值和外部实例输入、输出、双向端口反向标记定义与操作数。删除标记范围以外的运算和值，删去相应的 `f54.value-sources` 和 `f54.value-activities` 记录。
- **条件**　纯运算和状态读本身可被删除，其他效果成为根。启用 `-require-model-decrease` 时，必须存在待删运算且 `C_op(删后) < C_op(删前)`。`C_op = Σ(activity × 1.0)`，单个运算活动率在 `[0,1]`，缺省为 `1.0`。运行顺序为先删除，再折常量，有折叠后再次删除。
- **开关与默认**　`-require-model-decrease` 在 pass 层默认关闭，`scripts/f54/stage1.py` 的优化循环每次调用 `eliminate` 时都显式开启。
- **例子**　`dead = xor(a:u8, b:u8)` 仅定义未声明的无使用临时值 `dead`，可见输出 `out = add(a:u8, c:u8)`。改写删除 `xor` 及 `dead`，保留端口 `a`、`b`、`c` 和 `out = add(a,c)`。`xor` 率为 `1.0` 时启用门槛也会删除，率为 `0.0` 且它是唯一死运算时启用门槛则保留。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `eliminateGraph`、`eliminateDeadCode`、`externalPortValues`、`pruneValueMetadata`，`lib/transform/grhsim-stage1/activity-model.cpp` 的 `evaluateModel`。
- **归属与状态**　化简，已实现。删除不会新增或复制运算，根和依赖静态决定，与分区无关。可选旧模型门槛用活动率判定是否严格减少代理成本，零率删除的代理成本持平，规则没有增量结构取舍。

### S-22 折叠全常量的纯运算

- **匹配与结果**　按拓扑层求值。把全常量操作数的单结果纯运算原地替换为 `constant`，保留结果 ID、逻辑类型、来源和活动率。已知位写十六进制，含未知位写二进制，两态结果将 X/Z 展平为零。后续死代码消除回收多余的输入常量。
- **条件**　排除已声明运算、`fixedPoint`、`sliceStatic`、`sliceDynamic`、`caseEq/Ne`、`wildcardEq/Ne`。输入与结果为无数组形状的逻辑值，位宽最多 4096，字面值排除空串、字符串和 `$` 开头文本。至少一个操作数只有此处一个使用，定义未声明、值未受保护且定义的活动率大于 0。算术及二元位运算的结果宽度不大于较宽的操作数，`bitNot` 和移位的结果宽度不大于第一个操作数，`mux` 两臂位宽与结果相同。
- **覆盖运算**　`add/sub/mul/div/mod`，`eq/ne/lt/le/gt/ge`，`bitAnd/Or/Xor/Xnor/Not`，`logicAnd/Or/Not`，`reduceAnd/Or/Xor/Nand/Nor/Xnor`，`shl/lShr/aShr`，`assign`、`concat`、`replicate`、`mux`。共享求值器还识别纯 `$clog2` 和 `arrayCreate`、`sliceArray`，通常的数组创建结果和数组切片的基值有 shape，阶段一无 shape 条件筛掉这类数组操作。
- **开关与默认**　执行 `eliminate` 即启用。`-require-model-decrease` 仅控制随后的死代码消除。
- **例子**　两个未保护临时常量 `x = constant(8'h03)`、`y = constant(8'h04)` 只被 `out:u8 = add(x,y)` 使用。先得到 `out:u8 = constant(8'h07)`，再删除 `x`、`y` 的定义和值。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `foldConstants`、`literal`、`protectedValues`，`lib/transform/const_fold.cpp` 的 `evaluateLogicOperation`、`foldOperation`、`isFoldable`。
- **归属与状态**　化简，已实现。常量代替纯计算，没有新增或复制运算，计算含义与分区和负载画像无关。正活动率条件要求至少一个可删除的操作数带来严格的旧模型收益。

## 共享 · grhsim-stage1-share

### S-23 共享完全等价的单结果运算

- **匹配与结果**　找到运算种类、按序排列的代表操作数、完整结果类型和语义属性均相同的两个运算。用当前同类中结果 ID 最小的可用代表替代可删结果，移除重复运算和结果。`f54.source`、`f54.activity` 和 FIRRTL 来源属性不参加等价比较。
- **条件**　拓扑逐层，在每层单独建立哈希代表表。运算仅有一个结果，类型注册允许 CSE、效果为纯计算或状态读，且运算符号未声明，排除 `fixedPoint`。被替换结果须未受保护，运算活动率大于 0，受保护的结果可以充当代表。受保护值含输入、输出、双向端口、已声明和外部实例端口值、`edgeDetect` 或 `fixedPoint` 的操作数。没有扇出阈值。
- **开关与默认**　执行 `share` 即启用。
- **例子**　两条 `x:u8 = add(a:u8,b:u8)`、`y:u8 = add(a,b)` 中，`x`、`y` 都是临时值且 `x` 的 ID 较小。`out:u8 = xor(x,y)` 变为 `out = xor(x,x)`，删除 `y` 和第二条 `add`。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `shareGraph`、`cseCandidate`、`expressionHash`、`equivalent`、`protectedValues`、`commitAliases`，`lib/core/op_definition.cpp` 的 `canCseOperation`。
- **归属与状态**　化简，已实现。删除重复项且不复制运算，使用静态等价判据，没有分区或扇出取舍，活动率只用于拒绝零成本删除。现有实现以拓扑层为代表表边界。

## 化简表达式与读取 · grhsim-stage1-cheapen

### S-24 转接无变化的赋值、单输入拼接及单份复制

- **匹配与结果**　把 `assign(x)`、单操作数 `concat(x)` 和 `replicate(x, rep=1)` 的结果转接到 `x`，折叠连续转接链后删除被替换的运算和值。
- **条件**　以下通用转接条件同样适用 S-25 至 S-29。运算是未声明的单结果纯运算，活动率大于 `0`，结果未受 S-23 所列保护，替代值与结果的完整逻辑类型相同。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`x:u8` 输入，`a:u8 = assign(x)`、`b:u8 = concat(a)`、`t:u8 = replicate(b,rep=1)` 均为临时定义，输出 `out:u8 = xor(t,k:u8)`。改写为 `out = xor(x,k)`，删除三个中间定义。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `cheapenGraph`、`cheaperOperand`、`commitAliases`。
- **归属与状态**　化简，已实现。重复转接删除后运算个数下降，未复制，不使用分区或画像选择形态。正活动率门槛只约束删除。

### S-25 删除确定的多路选择

- **匹配与结果**　`mux(cond,yes,no)` 两臂的代表值相同时转接到该值。选择端为已知常量时，按 OR 归约是否为真转接到 `yes` 或 `no`。
- **条件**　S-24 的通用转接条件。对于选择端常量，`literal` 必须成功解析且无未知位，位宽最多 4096。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`a:u8`、`b:u8` 为输入。`tmp:u8 = mux(1'b0,a,b)` 的消费者 `out:u8 = xor(tmp,a)` 改成 `out = xor(b,a)` 并删除 `tmp`。若 `tmp = mux(c:u1,a,a)`，则改成 `out = xor(a,a)`。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `cheaperOperand`、`literal`、`cheapenGraph`。
- **归属与状态**　化简，已实现。静态唯一的结果替代 mux，减少运算，无复制或分区取舍。正活动率门槛只约束删除。

### S-26 消除等宽静态切片或对齐到拼接整字段的切片

- **匹配与结果**　从零起点取源值全宽时转接到源值。切片的低位偏移和宽度恰好与 `concat` 的一个操作数一致时，从低位遍历拼接，转接到该字段的代表值。
- **条件**　S-24 的通用转接条件。第二种形式要求 `sliceStart >= 0`，字段宽度等于结果宽度。此处只匹配整字段，S-46 还识别字段内部的切片。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`y:u8 = sliceStatic(x:u8,start=0,end=7)` 转接为 `x`。`p:u16 = concat(hi:u8,lo:u8)`，`y:u8 = sliceStatic(p,start=8,end=15)` 转接为 `hi`，其消费者 `out = xor(y,lo)` 改用 `xor(hi,lo)`。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `cheaperOperand`、`cheapenGraph`。
- **归属与状态**　化简，已实现。静态转接直接删切片，不增加或复制运算，不涉及分区或画像。正活动率门槛只约束删除。

### S-27 消除单个位归约和幂等二元运算

- **匹配与结果**　`reduceAnd/Or/Xor` 的单个位操作数直接成为结果。`bitAnd/Or(x,x)` 以及单个位 `logicAnd/Or(x,x)` 都转接到 `x`，匹配用操作数的代表值。
- **条件**　S-24 的通用转接条件。结果及所有操作数是两态、无 shape 的逻辑值。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`t:u8 = bitAnd(a:u8,a)` 且 `out:u8 = xor(t,b:u8)`，改写后 `out = xor(a,b)`。`v:u1 = reduceXor(c:u1)` 转接到 `c`。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `cheaperOperand`、`cheapenGraph`。
- **归属与状态**　化简，已实现。静态恒等关系删运算，未复制运算，不依赖分区或画像。正活动率门槛只约束删除。

### S-28 消去二元运算的单位元

- **匹配与结果**　把下列形式转接到 `x`。`bitOr/bitXor/add(x,0)` 或交换两端，`sub/shl/lShr/aShr(x,0)`，`mul(x,1)` 或交换两端，`bitAnd(x,全一)` 或交换两端，单个位 `x` 的 `logicOr(x,0)` 或 `logicAnd(x,已知非零值)` 及其交换形式。
- **条件**　S-24 的通用转接条件。结果和所有操作数都是两态、无 shape 的逻辑值。`bitAnd` 的全一常量位宽至少为 `x` 的位宽。常量能由 `literal` 解析且满足对应的位模式。两臂都可匹配时先检验右操作数为常量的形式。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`t:u8 = shl(x:u8,8'h00)`、`u:u8 = bitAnd(t,8'hff)`、`v:u8 = mul(8'h01,u)`，消费者 `out = xor(v,y:u8)` 改为 `out = xor(x,y)`，三条定义删除。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `cheaperOperand`、`zero`、`one`、`allOnes`、`cheapenGraph`。
- **归属与状态**　化简，已实现。静态恒等式减少运算，无复制，无分区或画像间取舍。正活动率门槛只约束删除。

### S-29 以已有吸收常量替代二元运算

- **匹配与结果**　`mul(x,0)`、`bitAnd(x,0)` 和 `bitOr(x,全一)` 转接到相应常量值，允许常量在任一端。
- **条件**　S-24 的通用转接条件。结果和所有操作数是两态、无 shape 的逻辑值。`literal` 只解析位宽 ≤4096 的标量常量，并将二态常量字面量中的 X/Z 投影为零。`zero` 和 `allOnes` 检查投影后的位模式。作为替代的常量类型与结果一致。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`z:u8 = constant(8'h00)`，`t:u8 = mul(a:u8,z)`，`out = xor(t,b:u8)`。改写为 `out = xor(z,b)`，删除 `t` 及 `mul`。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `cheaperOperand`、`literal`、`zero`、`allOnes`、`cheapenGraph`。
- **归属与状态**　化简，已实现。纯运算换成已有常量，减少运算，无复制，无分区或画像取舍。正活动率门槛只约束删除。

### S-30 把生产者结果接到已声明的复制目标

- **匹配与结果**　`named = assign(t)` 把生产者的唯一结果从临时值 `t` 换到 `named`，把 `t` 其余使用也换到 `named`，并删除 `assign` 和 `t`，合并来源。
- **条件**　复制运算符号未声明且活动率大于 `0`，目标值符号已声明且不是输入，临时源未受 S-23 所列保护，源目标类型相同。生产者有一个结果并可 CSE，排除 `assign`。同源有多个合格复制目标时只迁到操作列表里第一个。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`t:u8 = xor(a:u8,b:u8)`、已声明输出 `y:u8 = assign(t)`、`out:u8 = add(t,k:u8)`。改写为 `y = xor(a,b)`、`out = add(y,k)`，删除临时 `t` 和复制运算，保留输出 `y` 的 ID。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `removeNamedCopies`、`protectedValues`。
- **归属与状态**　化简，已实现。删除复制运算，生产者不复制，按静态身份选择固定代表，与分区或画像无关。正活动率门槛只约束删除。

### S-46 从拼接的单一字段提取位段

- **匹配与结果**　两态 `sliceStatic(concat(...),start,end)` 的范围完整落在一个字段内时，改为从该字段相对偏移切片。允许经等宽、同逻辑域的 `assign` 视图找到拼接。取整字段时，未保护且同类型的结果直接转接，否则原地改 `assign` 留原结果。
- **条件**　拼接和字段为两态逻辑，各字段宽度为正，宽度和等于拼接结果宽度。最低位从拼接最后一个操作数开始。切片范围必须在界内，`end = start + 结果宽度 - 1`，切片运算符号未声明。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`p:u16 = concat(h:u8,l:u8)`，`out:u4 = sliceStatic(p,start=10,end=13)`，改为 `out = sliceStatic(h,start=2,end=5)`，仅供此处的 `p` 可删除。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `rewriteAssemblies`、`assemblyLayouts`、`throughViews`、`extractionOffset`、`fieldSlice`、`setExtraction`、`setCopy`。
- **归属与状态**　化简，已实现。静态定位字段，切片等量替换或直接删除，无运算复制，不以分区、画像或活动率选择形态。

### S-47 直用数组构造的静态字段

- **匹配与结果**　`sliceArray(base,i,...)` 能用常量下标定位到 `arrayCreate` 或经等宽 `assign` 视图后的拼接字段，以及 `sliceStatic` 对 `arrayCreate` 的位段落在一个字段内时，直接用该字段或其相对静态切片。整字段的保护结果或不同类型结果用 `assign` 留原结果。改写清除旧读下标证明属性。
- **条件**　与 S-46 相同的两态字段布局和未声明提取运算约束。`sliceArray` 下标逐轴为可解析已知常量且小于轴长度，轴数不超过秩，宽度步长逐轴除以长度并累加偏移，末级步长等于结果宽度。数组字段从第一个操作数按低位递增，切片必须在单一字段内。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`A:logic<16,[2]> = arrayCreate(e0:u8,e1:u8)`，`i:u1 = constant(1'b1)`，`tmp:u8 = sliceArray(A,i)`，`out:u8 = xor(tmp,e0)`。改写为 `out = xor(e1,e0)`，删除 `sliceArray`，若 `A` 与 `i` 无其他使用且未保护则一并删除。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `rewriteAssemblies`、`assemblyLayouts`、`throughViews`、`extractionOffset`、`fieldSlice`、`setCopy`、`setExtraction`。
- **归属与状态**　化简，已实现。静态提取已存在字段，没有新增或复制运算，形态由下标和布局确定，不依赖分区或活动率。

### P-127 将窄切片下推到多路选择的分支

- **动作**　`sliceStatic(mux(c,a,b),lo,hi)` 改成 `mux(c,sliceStatic(a,lo,hi),sliceStatic(b,lo,hi))`。能从分支的拼接或数组布局直用字段就复用它，删除旧宽 mux 和符合条件的独占分支定义。
- **依据**　沿用旧活动率，新增切片数乘原切片活动率，须不大于旧 mux 与可删分支定义的活动率和。分支直接复用要求偏移为 0 且字段的完整逻辑类型等于结果。分支独占时只给一次可删成本。
- **约束与条件**　直接由较宽 mux 供未声明静态切片使用，mux 值仅给该切片用且未受保护，定义未声明。两臂须同宽，两态标量逻辑，源和结果均无 shape。提交时再次检查独占关系和字段仍可引用。原操作为纯计算，分图后仍须保持 F54 P1/P2 的可见性和激活。
- **开关与默认**　执行 `cheapen` 即启用，活动率缺省 `1.0`。
- **例子**　`a:u16`、`b:u16`、`c:u1` 为输入。`m:u16 = mux(c,a,b)`，`out:u8 = sliceStatic(m,start=0,end=7)`。当原 `m` 活动率为 `1`、原切片为 `0.5` 时，改写为 `loA = sliceStatic(a,0,7)`、`loB = sliceStatic(b,0,7)`、`out = mux(c,loA,loB)`，删除 `m`，运算从 2 条变成 3 条。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `rewriteAssemblies`、`exclusivelyUsed`、`fieldSlice`、`setExtraction`。
- **归属与状态**　分图，待迁移至分图。切片可能复制到两臂并增加运算数，取舍依赖活动率，现行规则没有查询分区。

### P-128 将拼接或数组比较拆成逐字段比较

- **动作**　同类 `concat` 或 `arrayCreate` 的两侧整体 `eq/ne/caseEq/caseNe/wildcardEq/wildcardNe` 拆为相同种类的逐字段比较。相同代表值的字段对消掉。等类用 `bitAnd` 串联，不等类用 `bitOr`。无剩余字段对时等类产 `1'h1`、不等类产 `1'h0`，仅一对时保持原比较，删除两侧构造。
- **依据**　设 `k` 为未消掉的字段对数。`k=0` 时新增数为 `0`，否则为 `2k-2`。新增数乘原比较活动率不得超过两个构造的活动率之和。
- **约束与条件**　原比较未声明，结果两态且宽度为 1；两侧值不同且完整类型同，提交时直接是同种构造，各至少两个字段且字段数相同。相应字段同类型、无 shape、值尚存在。两构造值都未保护且专供此比较。按 F54 P1/P2 保持拆后纯值的可见性和激活。
- **开关与默认**　执行 `cheapen` 即启用，活动率缺省 `1.0`。
- **例子**　两态 `L:u16 = concat(aHi:u8,aLo:u8)`、`R:u16 = concat(bHi:u8,bLo:u8)` 只供 `out:u1 = eq(L,R)`。活动率均为 `1` 时改为 `eLo = eq(aLo,bLo)`、`eHi = eq(aHi,bHi)`、`out = bitAnd(eLo,eHi)`，删除 `L`、`R`；有三个不同字段对且比较率为 `0.5`、两构造率为 `1` 时，也可把 3 条运算改成 5 条。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `rewriteAssemblies`、`assemblyLayouts`、`exclusivelyUsed`。
- **归属与状态**　分图，待迁移至分图。整体与逐字段之间有结构取舍，可能增加运算，现由活动率决定，未查询实际分区。

### S-48 回收提取改写产生的死构造

- **匹配与结果**　以 S-46、S-47 改写前的操作数定义为待查项，递归删除失去使用的 `concat`、`arrayCreate`、位级 `assign` 视图和 `constant` 及其结果。每删一个定义继续看其操作数。
- **条件**　值未受保护，定义符号未声明，仍存在且无使用。位级 `assign` 视图要求输入和结果都为逻辑、位宽和逻辑域相同。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`A = arrayCreate(a:u8,b:u8)`、`i = constant(1'b0)` 仅供 `t:u8 = sliceArray(A,i)`。`t` 转接 `a` 后，删除 `A` 的构造和 `i` 的常量定义，留下输入 `a`、`b`。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `rewriteAssemblies`、`bitsView`、`assemblyKind`。
- **归属与状态**　化简，已实现。删除已死的运算，无复制，无分区或活动率参与。

### P-129 将数组读取结果的多路选择移到下标

- **动作**　同一基值或状态的数组读形成 mux 树时，把 mux 的两臂从读取结果改为下标，最终使用一个读口，以新的动态下标替换唯一变化的轴，保留根结果。
- **依据**　`Σ(原读活动率 × 1.0) >= 根 mux 活动率 × 1.0`。模型把原选择与下标选择的成本视为相同，新读使用根的活动率。
- **约束与条件**　递归初始深度 `12`，进入节点时已有成员数须小于 `64`。mux 条件为一位、两态、无 shape 的逻辑值，两臂不同，均不同于选择端，与结果同型且各自未保护、专供该 mux，结果为两态。各叶统一为 `sliceArray` 同一基值或 `registerReadArrayPort` 同一状态，轴数相同，发生差异的下标须是同类型的无符号可证明界内常量。常量实际有差异的轴恰有一条。直接状态读的选择端须为输入或字面常量，避免给新读口增加状态前驱，关联 F54 P4 的轮首状态读，分图后还须保持 P1/P2。
- **开关与默认**　执行 `cheapen` 即启用，活动率缺省 `1.0`。
- **例子**　`A:logic<16,[2]>` 和 `s:u1` 输入，`v0:u8 = sliceArray(A,1'b0)`、`v1:u8 = sliceArray(A,1'b1)` 分别仅供 `out:u8 = mux(s,v1,v0)`。改为 `idx:u1 = mux(s,1'b1,1'b0)`、`out = sliceArray(A,idx)`，删除两个固定下标读，活动率全为 `1` 可通过。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `collectArrayMux`、`rewriteArrayMuxes`、`readAxes`、`readIndex`。
- **归属与状态**　分图，待迁移至分图。静态总数减少、无运算复制，但窄下标选择、多个旧读及单个新动态读之间有不同的活动率和结构，采用旧活动率门槛，未查询实际分区。

### S-49 标注数组读的静态下标

- **匹配与结果**　为 `sliceArray(base,index...)` 或 `registerReadArrayPort(index...,regSymbol=state)` 可静态确定的数组轴保留下标数值。用等长的 `f54ReadConstantIndices` 和 `f54ReadInBounds` 附在读口上，每轴未证明为界内常量时记 `-1`，已证明界内记 `1`，没有证明记 `0`。若无任一轴获证则移除两属性。
- **条件**　下标为正位宽的两态标量逻辑，轴长度为正。直接状态读的有符号下标排除负值。`boundedConstantIndex` 跟随至多 `16` 层等宽 `assign` 或常量定义的检查，常量有效位超过 `64` 时饱和为 `uint64_t` 最大值并判界外。位事实也能证明常量，条件和预算见 S-50。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`A:logic<32,[2,2]>`，`i:u1 = constant(1'b1)`，`j:u3` 输入，`out:u8 = sliceArray(A,i,j)` 改为同一读及操作数，标注 `f54ReadConstantIndices=[1,-1]` 与 `f54ReadInBounds=[1,0]`。后续可将第一轴折成 2 个元素的固定地址偏移，第二轴仍做界检查。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `annotateReadAccesses`、`readIndex`、`readAxes`、`verifyReadAccess`，`lib/transform/constant_index.hpp` 的 `boundedConstantIndex`、`constantIndexImpl`。
- **归属与状态**　化简，已实现。以图的静态事实补充索引语义，操作数保持原样，无运算增加、复制或分区取舍，不依赖活动率。C++ 地址发射在后段使用此事实。

### S-50 标注数组读的动态下标范围

- **匹配与结果**　为 S-49 的两种数组读证明动态轴界内，给 `f54ReadInBounds` 该轴标 `1`，`f54ReadConstantIndices` 该轴保留 `-1`。静态范围证明也可发现已知常量。
- **条件**　动态索引为正位宽、最多 `64` 位的两态标量逻辑，轴长为正。`readIndex` 先按 S-49 尝试解析常量。对其余索引，未标记有符号且位宽的无符号最大值小于轴界时直接成功。其余按 `possibleOnes` 和 `knownOnes` 作保守分析，递归深度 `16`、节点预算 `128`，覆盖 `constant/assign/concat/sliceStatic/bitNot/bitAnd/bitOr/bitXor/bitXnor/mux`，未支持时用未知事实。`possibleOnes` 小于轴界才获证明。直接状态读的有符号轴界取轴长度和 `2^(width-1)` 的较小值。`sliceArray` 取无符号位模式。
- **开关与默认**　执行 `cheapen` 即启用。
- **例子**　`A:logic<32,[4]>`，`j:u8` 输入，`k:u8 = bitAnd(j,8'h03)`，`out:u8 = sliceArray(A,k)` 改为同一读及操作数，标注 `f54ReadConstantIndices=[-1]` 和 `f54ReadInBounds=[1]`。可置位掩码 `3` 小于轴长度 `4`，后续不需界检查。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` 的 `annotateReadAccesses`、`readIndex`、`indexBits`、`verifyReadAccess`。消费位置为 `lib/transform/grhsim-stage3/shape.cpp` 的 `appendReadIndexes`、`readAddress`。
- **归属与状态**　化简，已实现。图上补充静态事实，保持操作数，无运算新增和复制，无分区或活动率依赖。C++ 地址发射在后段使用此事实。

## 状态和写口 · grhsim-stage1-state

### S-51 删除恒等标量写

- **匹配与结果**　写入本状态的轮首读值，或带掩码写的掩码为全零，删除写口。
- **条件**　写口无声明符号，限无形状的标量逻辑寄存器全写或掩码写。写回轮首值要求同一状态没有尚可能执行的前序写，或仅剩一条且两个使能是单比特二态的直接互补值。当前值识别可穿过等宽、同域的 Logic `assign` 位视图。排序按目标和 `writerOrder`。
- **开关与默认**　`-identity=1`。
- **例子**　设 `f` 为时钟事件门，`r=registerReadPort(regSymbol=q)`。首写 `registerWritePort(f,en,r; regSymbol=q,writerOrder=0)` 删除。`registerWriteMaskPort(f,en,d,8'h00; regSymbol=q,writerOrder=1)` 也可删除，其中 `d` 为 8 位数据。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` · `currentState`、`planHold`、`rewriteHolds`、`optimizeStateWrites`。
- **归属判定与状态**　化简，已实现。减少一个写口，静态证明其无效果，无复制、活动率、分区或调度形态取舍。

### S-52 利用已有写使能消去数据 mux

- **匹配与结果**　写口使能与数据 mux 的选择端为同一个值时，写数据直接取真臂。
- **条件**　写口无声明符号，选择端为无形状单比特二态逻辑，真臂与 mux 结果类型完全一致。适用于六种规范写口。mux 只有在没有用户且操作和值均未受外部端口、声明符号或显式端口保护时才删除。
- **开关与默认**　`-self-hold=1`。
- **例子**　`registerWriteArrayMaskPort(f,en,i,mux(en,d,e),m; regSymbol=A,writerOrder=0)` → `registerWriteArrayMaskPort(f,en,i,d,m; regSymbol=A,writerOrder=0)`。其中 `f` 为事件门，`en` 为使能，`i` 为一维索引，`d,e` 为元素数据，`m` 为逐位写掩码。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` · `planHold`、`rewriteHolds`、`removableMux`。
- **归属判定与状态**　化简，已实现。复用已有显式使能，运算数持平或减少，无复制、活动率、分区或调度形态取舍。

### S-53 把标量自保持 mux 改为显式条件写

- **匹配与结果**　写数据 mux 有一臂为轮首状态，保留更新臂并把其选择条件接入写使能。原使能为全一时直接使用选择端或其反相，否则将旧使能与选择端按位相与。
- **条件**　写口无声明符号，为标量逻辑寄存器全写或掩码写，写使能与选择端均为无形状单比特二态值，更新臂类型匹配，轮首值通过 S-51 的前序写检查。保持在假臂时，原使能为全一或 mux 为此写口唯一且可删的生产者。保持在真臂时，两项均需成立。
- **开关与默认**　`-self-hold=1`。
- **例子**　设 `f` 为时钟事件门，`r` 是状态 `q` 的标量读，`u` 是同型新值。`registerWritePort(f,1,mux(c,u,r); q,0)` → `registerWritePort(f,c,u; q,0)`。唯一使用的 `mux(c,r,u)` 版本变为 `registerWritePort(f,logicNot(c),u; q,0)`。唯一使用的 `registerWritePort(f,en,mux(c,u,r); q,0)` → `registerWritePort(f,bitAnd(en,c),u; q,0)`。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` · `planHold`、`rewriteHolds`、`addWriteExpression`、`removableMux`。
- **归属判定与状态**　化简，已实现（推断）。需要新一位逻辑运算时，删除原 mux 抵消新增运算。共享 mux 且旧使能恒真时可直接改接。无复制、画像、活动率或分区判据。选定显式使能为规范形式。

### S-54 删除被后写覆盖或恒假的同组写口

- **匹配与结果**　同状态的相邻兼容标量写按顺序归并。后使能恒零时保留累计使能和数据，两个使能同值、后使能全一或累计使能恒零时替换为后写的使能和数据。保留区间末尾写口及其 `writerOrder`。
- **条件**　区间至少两条写，均为无声明符号且尚存在的标量逻辑寄存器全写或掩码写，事件门值相同，数据类型相同，使能均为无形状单比特二态。掩码同值时要求无掩码、二态或确定全一，异值时二者都须无掩码或全一。轮数保护见 S-55，此外无条件 `initial` 系统任务也保护写口归并。启用保护时，累计和后写数据不同、累计使能未证明为零且两个使能未证明为直接互补，则停止归并。恒假后写在轮数判断前跳过。
- **开关与默认**　`-coalesce=1`。
- **例子**　`registerWritePort(f,en,d0; q,0)`、`registerWritePort(f,en,d1; q,1)` → `registerWritePort(f,en,d1; q,1)`。其中 `f` 为同一事件门，`en` 为同一使能，`d0,d1` 为同型数据，且该图允许合并产生的轮次变化。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` · `compatibleMask`、`coalesceWriters`、`optimizeStateWrites`；轮数保护见 `lib/transform/grhsim-stage1/passes.cpp` · `roundProtection`。
- **归属判定与状态**　化简，已实现（推断）。减少写口和输入使用，无新增或复制，无画像、活动率、分区选择。轮数检查是语义约束。

### P-130 合并具有不同使能的兼容写口

- **动作**　同状态同门的相邻兼容标量写共享一个写口，累计使能为两使能的并集，累计数据不同时以较晚使能选择后写数据。区间末尾写口保留，合并条件及来源。直接互补时复用已存在的恒真值，且有这一真值时累加互斥合并计数。
- **依据与条件**　兼容性及中间轮数检查同 S-54。使能并集优先复用累计恒真值、直接互补时的已存在真值、或图上已存在的二态 `bitOr/logicOr`（取最小结果 ID）。数据不同且无法复用并集时停止，数据相同才允许新增 OR。需要数据选择时新增 mux。新运算继承前一写口的活动率作为注记，代码用“每删一写口至多新增一个运算”的 M1 注释解释限制。
- **约束**　同状态写保留后写优先级（F54 P3）。读轮首状态以及可观察的中间轮次受保护（F54 P4、P5）。无真实画像或既有分区参与匹配。
- **开关与默认**　`-coalesce=1`。
- **例子**　`registerWritePort(f,a,d; q,0)`、`registerWritePort(f,b,d; q,1)` → `registerWritePort(f,bitOr(a,b),d; q,1)`。若第二个数据为同型 `e` 且已有 `u=bitOr(a,b)`，则可生成 `registerWritePort(f,u,mux(b,e,d); q,1)`。其中 `f` 为同一事件门，`a,b` 为二态使能，数据不同一例要求轮数保护许可。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` · `coalesceWriters`、`existingEnableUnion`、`complementary`、`addWriteExpression`；`lib/transform/grhsim-stage1/passes.cpp` · `roundProtection`。
- **归属判定与状态**　分图，待迁移至分图（推断）。全图运算数至多持平且无复制，新增 OR 或 mux 与删写发生在不同执行条件下，实际收益可随使能、事件活动率与分区而变。由规则选择写组织及其供数形态。

### S-55 删除无人读取的状态

- **匹配与结果**　无读口且未受保护的寄存器或锁存器，连同所有写口和声明删除。
- **条件**　声明、写口或读口有声明符号，以及读结果被 `fixedPoint` 直接使用时保护该状态。显式初始化有 `random` 标记、`Random` 或 `Readmem` 时保留。启用轮数保护时要求同时无写口。轮数保护来自非事件调用（无条件 `initial` 系统任务例外）、有副作用的系统函数，或图中有带结果的 DPI 调用且任一检测器的输入锥可追到 DPI 调用。
- **开关与默认**　`-unread=1`。
- **例子**　没有读口和公开名称的 `q`，初值 `8'h00`，仅有 `registerWritePort(f,en,d; q,0)`，其中 `f` 是事件门、`en` 是使能、`d` 是 8 位数据。轮数允许时删除声明与写口。
- **代码位置**　`lib/transform/grhsim-stage1/state-declarations.cpp` · `collectStates`、`protectedState`、`optimizeStateDeclarations`、`eraseState`；`lib/transform/grhsim-stage1/passes.cpp` · `roundProtection`、`isUnconditionalInitialTask`。
- **归属判定与状态**　化简，已实现。减少状态与写口，无复制、画像、活动率、分区或调度形态取舍。保留可影响仿真轮数的写入。

### S-56 把保持初值的寄存器读改为常量

- **匹配与结果**　每条写口都可证明保留初值时，所有读口就地改成该初值的 `constant`，删除声明和写口。
- **条件**　未受 S-55 的符号或 `fixedPoint` 保护，标量逻辑寄存器且宽度 ≤4096，所有读口为标量 `registerReadPort`，有效初始化恰一项 `Constant`。允许无写口。每条写须为全写或掩码写，并满足一项静态证明，即已知零使能、写数据与初值逐位精确相同、已知零掩码，或数据／初值／掩码均已知且掩码覆盖位逐位相同。文字按类型解析，二态清除未知位，输出未知常量用二进制、其余用十六进制。
- **开关与默认**　`-invariant=1`。
- **例子**　`q` 初值 `8'hA5`，写口 `registerWriteMaskPort(f,en,8'h15,8'h0f; q,0)`，其中 `f` 为事件门、`en` 为使能。掩码覆盖低四位，写入前后均为 `4'h5`。`registerReadPort(; regSymbol=q)` → `constant(; constValue=8'hA5)`，删除 `q` 与写口。
- **代码位置**　`lib/transform/grhsim-stage1/state-declarations.cpp` · `literalBits`、`constantBits`、`preservesInitialValue`、`optimizeStateDeclarations`。
- **归属判定与状态**　化简，已实现。读变为常量，状态与写口减少，无复制、画像、活动率、分区或调度形态选择。

### S-57 共享转移签名相同的标量寄存器

- **匹配与结果**　相同逻辑类型、格式化初值与转移序列的寄存器共享先遇到且保留的声明。重复状态的读口重指向代表声明，删除重复声明和全部写口。
- **条件**　同 S-56 的声明、初始化与读口条件且至少一条写，候选未选作初值不变状态。按 `writerOrder` 排序后逐条比较操作种类和完整操作数 ID 序列。哈希仅用于查找，确认时重新精确比较；无需两边 `writerOrder` 数值本身一致。
- **开关与默认**　`-duplicate=1`。
- **例子**　两个未受声明符号保护的 8 位状态 `q0,q1` 初值均 `8'h00`，各有 `registerWritePort(f,e,d; q0,0)` 与 `registerWritePort(f,e,d; q1,4)`，分别读取为 `r0,r1`。其中 `f,e,d` 为同一事件门、使能及数据，`r1` 的读口改指 `q0`，删除 `q1` 及其写。
- **代码位置**　`lib/transform/grhsim-stage1/state-declarations.cpp` · `transitionHash`、`sameTransition`、`optimizeStateDeclarations`。
- **归属判定与状态**　化简，已实现（推断）。全图共享相同转移，无复制，无画像、活动率或分区判据，不检查扇出。代表声明选取用于共享同一状态。

### P-131 按同一事件门和使能标记写组

- **动作**　按 `(fire ValueId, enable ValueId)` 标记全部规范写口。锁存写用空 `fire`。组大小至少 2 时，按首次出现顺序从 1 编组并写 `f54.state.write-group`；单成员或关闭时擦除旧标记。
- **依据与条件**　只比较两个值的身份，无画像。下游分图用组号识别共同守卫的写，仍按依赖、写口顺序等合法化。
- **约束**　同组事件门一致（F54 约束三）；分图合组仍须遵守 `writerOrder` 及读轮首状态的约束（P3、P4）。
- **开关与默认**　`-groups=1`。
- **例子**　原有 `registerWritePort(f,e,d0; q,0)`、`registerWriteArrayPort(f,e,i,d1; A,0)` 和 `latchWritePort(e,d2,m; L,0)`。其中 `f` 为事件门，`e` 为使能，`i` 为索引，`d0,d1,d2` 为各自数据，`m` 为锁存写掩码。前两条添同一组号，锁存写单列且无组号。
- **代码位置**　`lib/transform/grhsim-stage1/passes.cpp` · `annotateWriteGroups`、`optimizeState`；使用处 `lib/transform/grhsim-stage2/order.cpp` · `groupWrites`。
- **归属判定与状态**　分图，待迁移至分图。注记无新增或复制运算，判据无活动率或已选分区。按共同守卫建立候选写组是结构决定。

## 解码族 · grhsim-stage1-decode

### P-120 标注共用输入的等值解码族

- **动作**　按 `(输入 ID, 常量位模式, 比较操作 ID)` 排序。每个输入和常量位模式保留一条比较作为候选，同输入的至少八条候选标记零起始的 `f54.decode-family`，并写图级 `f54.decode-family-count`、`f54.decode-comparison-count`。不删除比较。已有族数元数据时，重跑会清理不再入族的 `eq` 标签，计数为零时删除相应元数据。
- **依据与条件**　静态匹配 `grh.eq(a,b) → r`，恰一操作数由 `grh.constant` 定义，两个操作数为宽度 1 至 64 的无形状二态 Logic，结果为一位同类值。`literal` 先将二态常量字面量中的 X/Z 投影为零，`decodeCandidate` 检查所得位模式。只有两个操作数都带符号才符号扩展。按比较宽度扩展的常量需能由输入宽度位模式按同一规则恢复。跳过 `f54.fixedPointBody=true` 的图。`minDecodeRows=8`。
- **约束**　此处只打标签。分图构建调度时再检查全部成员都位于 Compute 且处于同一副作用区间。族内各成员的内部组合供数者须按 `(副作用区间, 唤醒源指纹, Compute 单元序号)` 先于解码族最早成员，非组合生产者和被标为外部的组合生产者通过该检查。对应 F54 §5.1 约束六、七。`readDecodeFamilies` 校验族号、数量、输入一致性和常量唯一性。
- **开关与默认**　无专用开关。F54 阶段一脚本固定在优化循环后运行 `decode`。
- **例子**　设 `i:u3`，`c0…c7` 是零操作数 `constant` 分别产出 `3'h0` 至 `3'h7`。八个 `eq(i,c0)` 至 `eq(i,c7)` 分别产出 `b0…b7:u1`。标注后八个比较和全部操作数仍在，均置 `f54.decode-family=0`，两项计数为 `1`、`8`。若另外有 `eq(c3,i)`，`c3` 只按最低比较操作 ID 标记一次。
- **代码位置**　`lib/transform/grhsim-stage1/eliminate.cpp` `literal`、`decodeCandidate`、`decodeOrder`、`annotateDecodeFamilies`、`readDecodeFamilies`，`include/transform/grhsim-stage1/stage1.hpp` `minDecodeRows`，`lib/transform/grhsim-stage1/passes.cpp` `StagePass::run`。消费位置为 `lib/transform/grhsim-stage2/partition.cpp` 的 `partitionGraph`。
- **归属与状态**　分图，待迁移至分图。标注不增加或复制运算，无画像或活动率输入。推断为结构候选的选择，因为八行门槛和候选选择决定哪些比较可成为同一专用调度节点，能否采用还取决于分图。F55 §9.2 暂列该 pass 归化简。

## Pass 清单

代码路径相对于 `wolvrix/`。`lib/transform/pass_factory.cpp` 的 `makePass` 将注册的 11 个阶段一 pass 分派给 `lib/transform/grhsim-stage1/passes.cpp` 的 `makeStage1Pass`，由 `StagePass::run` 选图和执行。除二态投影与导入本身，其余 pass 均要求 `f54.stage1-imported=true`。

| 现有 pass | 代码位置及入口 | 动作 | 规则 | 建议去向及 F55 §9.2 核对 |
| --- | --- | --- | --- | --- |
| `grhsim-stage1-project-two-state` | `lib/transform/grhsim-stage1/passes.cpp` · `projectTwoState` | 导入前投影逻辑值与状态类型 | S-01 | 化简，一致 |
| `grhsim-stage1-import` | `lib/transform/grhsim-stage1/import.cpp` · `importGraph` | 检查扁平 GRH，建立声明、初值、写口、调用、事件门和来源注记 | S-02～S-13 | 化简，一致 |
| `grhsim-stage1-normalize` | `lib/transform/grhsim-stage1/normalize.cpp` · `normalizeGraph` | 展开透明锁存读，分离环内索引状态读，按位关系拆环，收缩残余纯组合环 | S-14～S-19、P-121～P-126、S-20 | 主体化简。P-121～P-126 待迁移分图，细化 §9.2 |
| `grhsim-stage1-activity` | `lib/transform/grhsim-stage1/activity-model.cpp` · `annotateActivity`、`activity`、`setActivity` | 全部运算和图默认率置 `1.0`，清除逐值覆盖。接口允许设置有限的 `[0,1]` 率 | — | 预定撤下，职责由分图指导模型取代，一致 |
| `grhsim-stage1-eliminate` | `lib/transform/grhsim-stage1/eliminate.cpp` · `eliminateGraph` | 删死代码、折常量，有折叠时再清死代码 | S-21～S-22 | 化简，一致 |
| `grhsim-stage1-share` | `lib/transform/grhsim-stage1/eliminate.cpp` · `shareGraph` | 逐拓扑层共享等价单结果运算 | S-23 | 化简，一致 |
| `grhsim-stage1-cheapen` | `lib/transform/grhsim-stage1/eliminate.cpp` · `cheapenGraph` | 化简构造和提取，转接恒等式和公开副本，改写数组读取并标注下标事实 | S-24～S-30、S-46～S-47、P-127～P-128、S-48、P-129、S-49～S-50 | 主体化简。P-127、P-128、P-129 待迁移分图，细化 §9.2 |
| `grhsim-stage1-state` | `lib/transform/grhsim-stage1/passes.cpp` · `optimizeState`；`lib/transform/grhsim-stage1/eliminate.cpp` · `optimizeStateWrites`；`lib/transform/grhsim-stage1/state-declarations.cpp` · `optimizeStateDeclarations` | 化简写口和声明，标记写组，记录改写计数和前后 M1 | S-51～S-54、P-130、S-55～S-57、P-131 | 主体化简。P-130、P-131 待迁移分图，细化 §9.2 |
| `grhsim-stage1-decode` | `lib/transform/grhsim-stage1/eliminate.cpp` · `annotateDecodeFamilies`、`readDecodeFamilies` | 标注分图可整体调度的比较族，并诊断族及比较数 | P-120 | 分图，§9.2 暂列化简 |
| `grhsim-stage1-verify` | `lib/transform/grhsim-stage1/verify.cpp` · `verifyGraph`、`verifyFire`、`verifyRows`；`lib/transform/grhsim-stage1/passes.cpp` · `StagePass::run`、`writeCheckpoint` | 验证已导入的图、端口和 use-list、操作定义、状态初始化及稳定符号、来源和活动率注记、解码族、索引证明、事件门、唯一写序与检测器身份、固定点子图及外图无环性。任选输出含来源位置的检查点并补记 M1 | — | 化简，一致 |
| `grhsim-stage1-model` | `lib/transform/grhsim-stage1/activity-model.cpp` · `evaluateModel`；`lib/transform/grhsim-stage1/passes.cpp` · `publishModel`、`writeModel` | 按固定 1024 运算分片、顺序汇总 `C_op=Σ(activity×1.0)`，发布 `f54-m1-r01-v1`。任选 JSON 输出运算数、固定点数、构造及读取改写和状态统计 | — | 预定撤下，职责由分图指导模型取代，一致 |

现有驱动 `scripts/f54/stage1.py` 的 `run_stage1`、`optimization_loop` 按需投影，依次导入、规范化、挂活动率注记，再按 `eliminate → share → cheapen → state` 最多两轮运行。无改动提前停止。有改动时检查旧代理成本，成本增长报错，`eliminate`、`share` 有改动且成本持平也报错。最后运行解码标注、验证和模型报告。驱动的两轮上限与 F55 §3.1 规划的运行至无规则可用有出入。

## 开关清单

记录阶段一使用的环境变量和 pass 参数，并列出直接传入阶段一的驱动参数及 Make 入口。下表的脚本和 Makefile 路径以外层仓库为根。

| 类型 | 名称 | 默认 | 作用及影响的规则 | 代码位置 |
| --- | --- | --- | --- | --- |
| 环境变量 | `F54_PROVENANCE` | 进程未设时为关，LogPerf 包装默认传 `1` | 仅 `1` 启用详细 FIRRTL 来源，进程首次读取时缓存。影响 S-02、S-06～S-09、S-11、S-13 和继承、合并或清理来源的规则记录 | `lib/core/wolvrix.cpp` · `detail::firrtlProvenanceEnabled`，`scripts/f54/logperf.mk` · `LOGPERF_PROVENANCE` |
| pass 参数 | `-top=NAME` | 空，自动选图 | 优先显式名称，其次图模式已选图，再次设计全部顶层，唯一图时回退该图。影响全表作用图 | `lib/transform/grhsim-stage1/passes.cpp` · `makeStage1Pass`、`StagePass::selectGraphs` |
| pass 参数 | `-threads=N` | 1 | 正整数。影响使用 `parallelFor` 的规划、测量及验证并行度。decode 接受该参数并串行运行 | `lib/transform/grhsim-stage1/passes.cpp` · `makeStage1Pass`；`include/transform/grhsim-stage1/stage1.hpp` · `parallelFor` |
| pass 参数 | `-require-model-decrease` | 关。F54 驱动每轮显式打开 | 死运算批次仅在旧 M1 严格下降时删除。S-21，间接影响 S-22 的清理 | `lib/transform/grhsim-stage1/passes.cpp` · `makeStage1Pass`；`lib/transform/grhsim-stage1/eliminate.cpp` · `eliminateDeadCode` |
| pass 参数 | `-coalesce=0/1` | 1 | 同一状态、同一事件门下的标量写口归并。S-54、P-130 | `lib/transform/grhsim-stage1/eliminate.cpp` · `coalesceWriters` |
| pass 参数 | `-self-hold=0/1` | 1 | 提取显式使能及写数据。S-52、S-53 | `lib/transform/grhsim-stage1/eliminate.cpp` · `planHold`、`rewriteHolds` |
| pass 参数 | `-identity=0/1` | 1 | 删除恒等写。S-51 | `lib/transform/grhsim-stage1/eliminate.cpp` · `planHold` |
| pass 参数 | `-invariant=0/1` | 1 | 消除保持初值的标量状态。S-56 | `lib/transform/grhsim-stage1/state-declarations.cpp` · `optimizeStateDeclarations` |
| pass 参数 | `-unread=0/1` | 1 | 消除无人读状态。S-55 | `lib/transform/grhsim-stage1/state-declarations.cpp` · `optimizeStateDeclarations` |
| pass 参数 | `-duplicate=0/1` | 1 | 合并转移等价的标量寄存器。S-57 | `lib/transform/grhsim-stage1/state-declarations.cpp` · `optimizeStateDeclarations` |
| pass 参数 | `-groups=0/1` | 1 | 标记共享事件门和使能的候选写组，关时移除旧注记。P-131 | `lib/transform/grhsim-stage1/passes.cpp` · `annotateWriteGroups` |
| pass 参数 | `-checkpoint=PATH` | 空 | verify 成功时写检查点并补记模型。无改写规则，驱动常规调用传阶段一检查点路径 | `lib/transform/grhsim-stage1/passes.cpp` · `StagePass::run`、`writeCheckpoint` |
| pass 参数 | `-model-output=PATH` | 空 | model 将成本及计数另写 JSON。无改写规则，F54 驱动为迭代查询与报告显式传入 | `lib/transform/grhsim-stage1/passes.cpp` · `StagePass::run`、`writeModel` |
| 命令行 | `--simulation-model` | 阶段一独立驱动为唯一值 `event-staged`，香山 Make 入口默认 `event` | 香山切换 `event-staged` 时使用本表流水线并运行 S-01。独立驱动以同名模式运行时默认省略二态投影 | `scripts/f54/stage1.py` · `main`、`run_stage1`；`scripts/wolvrix_xs_grhsim.py` · `main`、`run_event_staged`；`scripts/f54/stage3.py` · `generate_staged` 路径 |
| 命令行 | `--threads` | 4 | F54 驱动传 `-threads`，选择同一套规则的规划并行度 | `scripts/f54/stage1.py` · `main`、`run_stage1`；`scripts/f54/stage3.py` · `main` |
| 命令行 | `--flatten-threads` | 省略或 0 时，`event-staged` 使用 4 | 香山入口将数量传给 F54 驱动，最终传 `-threads` | `scripts/wolvrix_xs_grhsim.py` · `run_event_staged` |
| 命令行 | `--top` | 阶段一 run 自动识别，checkpoint-test 必填 | 选择前端输入顶层，最终传 `-top`。全表作用图 | `scripts/f54/stage1.py` · `main`、`read_input`、`run_stage1` |
| 命令行 | `--input` | run 必填 | 指定独立入口要处理的 SV、FIRRTL 或扁平 GRH JSON。全表输入 | `scripts/f54/stage1.py` · `main`、`read_input` |
| 命令行 | `--output` | run 必填 | 指定独立入口的报告、计时和检查点目录。无改写规则 | `scripts/f54/stage1.py` · `main`、`run_stage1` |
| 命令行 | `--dut-dir` | hdlbits 必填 | 指定阶段一批量输入目录，选取 `dut_*.v`，顶层固定为 `top_module`。全表输入 | `scripts/f54/stage1.py` · `main`、`run_suite` |
| 命令行 | `--inputs` | firrtl 必填 | 指定阶段一批量 FIRRTL 输入，逐设计选图。全表输入 | `scripts/f54/stage1.py` · `main`、`run_suite` |
| 命令行 | `--fixed-points` | 空 | determinism 模式比较检查点字节后可检查固定点个数。检查 S-20 的产物，无图改写 | `scripts/f54/stage1.py` · `main`、`check_determinism` |
| 命令行 | `--sources-manifest` | 空 | 香山入口用混合 FIRRTL/SV 清单供给阶段一前端。全表输入 | `scripts/wolvrix_xs_grhsim.py` · `parse_args`、`run_event_staged` |
| 命令行 | `--resume-from-flat-grh` | 关 | 香山入口以扁平 GRH JSON 为阶段一输入，跳过阶段一驱动的 XMR 解析和层级展开前置处理。全表输入 | `scripts/wolvrix_xs_grhsim.py` · `run_event_staged`；`scripts/f54/stage1.py` · `run_stage1` |
| 命令行 | `--checkpoint-dir` | 空，香山入口使用最终 GRH JSON 同目录的 `event-staged/` | 指定阶段检查点和报告根目录。影响 verify 检查点与 model 报告位置 | `scripts/wolvrix_xs_grhsim.py` · `run_event_staged` |
| 命令行 | `--store-grh-checkpoints`／`--no-store-grh-checkpoints` | 开 | 香山入口控制自动检查点，影响阶段一 verify 是否收到 `-checkpoint` | `scripts/wolvrix_xs_grhsim.py` · `run_event_staged` |
| 命令行 | `--no-checkpoints` | 关 | F54 生成驱动关闭阶段检查点，影响 verify 是否收到 `-checkpoint` | `scripts/f54/stage3.py` · `main` |
| 命令行 | `--from-stage2` | 关 | F54 生成驱动从阶段二检查点开始，跳过阶段一。影响全表执行入口 | `scripts/f54/stage3.py` · `main`、`generate_staged` |
| Make 变量 | `F54_THREADS` | 4 | 向 F54 驱动传线程数 | `scripts/f54/stage1.mk` · `F54_RUN_STAGE1` |
| Make 变量 | `F54_WORK` | `$(REPO_ROOT)/ptmp/firrtl-ingest/F54/rounds/R01` | 阶段一工作目录，决定 `F54_OUTPUT` 缺省值以及临时路径和批量产物路径。影响生成路径 | `scripts/f54/stage1.mk` · `F54_RUN_STAGE1` |
| Make 变量 | `F54_INPUT` | 空，run 需要输入 | 传 `--input`，全表输入 | `scripts/f54/stage1.mk` · `run_f54_stage1` |
| Make 变量 | `F54_TOP` | 空，自动选图 | 非空时传 `--top`，全表作用图 | `scripts/f54/stage1.mk` · `run_f54_stage1` |
| Make 变量 | `F54_OUTPUT` | `$(F54_WORK)/stage1` | 传 `--output`，控制阶段一检查点、模型、计时及日志位置 | `scripts/f54/stage1.mk` · `run_f54_stage1` |
| Make 变量 | `F54_HDLBITS_DUTS` | `$(REPO_ROOT)/testcase/hdlbits/dut` | 传 `--dut-dir`，全表批量输入 | `scripts/f54/stage1.mk` · `run_f54_hdlbits` |
| Make 变量 | `XS_FIRRTL_FLATTEN_THREADS` | 空 | 香山入口传 `--flatten-threads` | `Makefile` · `xs_firrtl_grhsim` |
| Make 变量 | `XS_FIRRTL_SIMULATION_MODEL` | `event` | 香山入口选择模型，`event-staged` 时启用本表流水线 | `Makefile` · `xs_firrtl_grhsim` |

状态参数只接受 `0/1`，默认值见 `include/transform/grhsim-stage1/stage1.hpp` 的 `StateOptions`。二态投影由显式调用 pass 决定。Python 函数参数 `run_stage1(project_two_state=False)` 默认关闭，由 `scripts/f54/stage3.py`、`scripts/f54/medium.py` 的调用方显式开启。旧活动率来自 `f54.activity` 和 `f54.activity-default`，逐值覆盖保存在 `f54.value-activities`。这些是图注记。切片常数上限、解码行数、活动率门槛及最多两轮均为代码常数。

## 规范形式

F55 §3.1 要求在等成本的等价形式间保留显式条件及完整语义。以下符合性按 F55 §3.1 推断。

| 对象 | 现有形式与规则 | 按 F55 §3.1 判定 |
| --- | --- | --- |
| 寄存器写 | `fire`、`enable`、数据、索引、掩码分别占操作数，目标与 `writerOrder` 为属性。二态自保持 mux 满足安全和类型条件时拆出显式使能。S-04、S-51～S-53 | 符合。更新条件和写优先级可直接读取。未满足守卫提取条件时保留数据 mux |
| 事件和调用 | 去重排序的共享边沿检测器接 OR，保留检测沿及前值初值。事件调用显式分出 `fire`、条件和实参，无事件调用的门为常真；锁存写直接用电平使能。S-02、S-03、S-05～S-07 | 符合。边沿、触发和操作使能各自可见。门前缀有共享，宽条件的重复归约仍可在后续合并 |
| 锁存器读取 | 显式保留已存状态读和透明路径。掩码全一直接选数据，局部掩码按逻辑域合并。S-14～S-16 | 符合。状态保持条件、透明条件和 X/Z 行为有明确表示 |
| 数组形状与访问 | 普通数组保留形状与元素索引，整体、索引、掩码及填充写有明确种类。环内可拆成保持原结果身份的平坦位片，重拼时保留原形状。环内索引状态读先读完整快照。S-04、S-08、S-17～S-19、P-121～P-126、S-47、S-49～S-50 | 多维范围、元素来源及界内证明可直接查看。环内的位片依赖也可见。动态数组更新变成每片选择链后，原有整组更新信息分散在选择条件中 |
| 数组读的选择 | 当前会在满足活动率门槛时将对同数组多次读取的 mux 移到下标端。P-129 | 存在取舍，候选归分图 |
| 组合环 | 用静态位关系拆伪环，剩余真环用单个 `grhsim.fixedPoint` 连私有纯运算子图，外图保留边界。S-18、S-19、S-20 | 符合。原反馈和必须共同收敛的区域有显式表示 |
| 初始化、DPI 与系统函数 | 声明保留类型化 InitSpec，DPI 签名决定实参的符号视图。系统函数记录副作用、采样身份和范围。S-09～S-12 | 符合。支持的初始化、转换和副作用直接可见 |
| 逻辑域 | 四态至二态投影只在选定模式下运行。S-01 | 模式选择改变 X/Z 语义。等价表示的判准适用于选定模式内 |
| 常量、别名及等价运算 | 全常量运算替换为同类型常量，省去可删别名或复制，公开身份优先保留。S-22～S-30、S-46～S-47、S-57 | 保留类型和公开绑定，符合共享方向。现有表达式 CSE 有拓扑层边界及零活动率例外，未达到全图最大共享 |
| 来源 | `f54.source` 和 `f54.value-sources` 以文本保存来源，保留声明符号。S-13 | 保留可追溯名字，原 SemanticTree 的所有权和边界不再表示 |
| 同门写序和写组 | 独立写口保留各条件及顺序。满足归并判据时可用合并使能与数据 mux。共同事件与使能另外形成候选组。S-54、P-130、P-131 | 每写的原始条件在独立写口形式中最完整。引入数据选择或成组涉及分图取舍 |

## 未归类、疑点与边界

- `lib/transform/grhsim-stage1/verify.cpp` 的 `verifyGraph`、`verifyFire`、`verifyRows` 只检查规范形式和数据完整性，行为见 pass 清单。`passes.cpp` 的检查点及报告路径和 `activity-model.cpp` 的旧注记、成本计算也见该清单。这些行为未计作改写。
- `lib/transform/grhsim-stage1/import.cpp` 的 `planConversion`、`importGraph` 拒绝未扁平实例、黑盒、XMR、未链接状态或 DPI、冲突结果、重复写序以及已有驱动的 inout 输入侧。`InitialValue::get` 未求出静态值时，`importGraph` 写入 `1'h0` 和回退标志。现有实现未说明该回退能否换成保留更多语义的历史表示。
- `lib/transform/grhsim-stage1/normalize.cpp` 的 `planSplit`、`Materializer::split` 紧接在最终收缩 SCC 前。待迁移的位片运算目前参与区分伪环与真环，代码未给出迁出后在化简阶段保留位依赖的接口。`FeedbackEdits::save`、`FeedbackEdits::rollback` 和 `ValueSources::publish` 分别服务错误恢复和来源注记。
- `lib/transform/grhsim-stage1/eliminate.cpp` 的 `readIndex` 按位解释 `sliceArray` 索引。共享常量识别拒绝有符号负值，后续位事实可恢复部分 ≤64 位情形。实现未单列更宽且有符号的负常量。`rewriteAssemblies` 的字段比较筛选能穿过等宽 `assign`，提交时直接查当前操作数的布局。
- `lib/transform/grhsim-stage1/state-declarations.cpp` 的 `sameTransition` 比较有序写口的种类及操作数，初值和类型另行比较。它合并转移签名相同的声明，范围为标量寄存器。本阶段的静态数组拆分发生在组合构造与反馈值上。按元素拆分状态声明的通用 pass 单独注册为 `split-static-array`，见 `lib/transform/pass_factory.cpp` 的 pass 分派和 `lib/transform/split_static_array.cpp` 的 `SplitStaticArrayPass::run`，位于本轮阶段一范围之外。
