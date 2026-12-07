# GRHSIM-event 发射规则

| 编号 | 名称 | 现在所在的 pass | 归属判定 | 状态 |
| --- | --- | --- | --- | --- |
| S-61 | 去掉同型复制 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| S-62 | 合并相同纯表达式 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| P-61 | 共享同一状态版本的重复读 | `grhsim-stage3-local` | 分图 | 待迁移 → 分图 |
| S-63 | 推导表达式位宽，省掉结果掩码 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| S-64 | 已知位折叠为常量 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| S-65 | 用已知位消去恒等运算 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| S-66 | 折叠同条件的嵌套选择 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| S-67 | 选择常量臂改写为布尔式 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| S-68 | 消去宽表达式上的单用切片 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| S-69 | 常索引选中数组构造的单个输入 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| S-70 | 删除无可见使用的局部结果 | `grhsim-stage3-local` | 化简 | 待迁移 → 化简 |
| P-62 | 从整数组状态快照改为单叶直读 | `grhsim-stage3-local` | 分图 | 待迁移 → 分图 |
| P-63 | 把未发布的行快照拆成消费处投影 | `grhsim-stage3-local` | 分图 | 待迁移 → 分图 |
| P-64 | 选择数组写口的单叶直写形态 | `grhsim-stage3-local` | 分图 | 待迁移 → 分图 |
| P-65 | 按守卫作用域缓存边界装载和选择条件 | `grhsim-stage3-local` | 分图 | 待迁移 → 分图 |
| P-81 | 选择持久槽、锥局部值与超节点局部值 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-82 | 为活动驱动输出选择直写、镜像和收敛后发布 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-83 | 选择边界值发布的变化检测方式 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-84 | 合并超节点内的活动字更新 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-85 | 合并重复的值表或状态表通知 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-86 | 用同组同使能的相邻写建立共享守卫段 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-87 | 将专属生产者移入共享写守卫段 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-88 | 将孤立写的宽数据构造移入写守卫 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-89 | 连续数组写选择表驱动或非内联批 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-92 | 大超节点的函数分段 | `grhsim-stage3-shape`、`grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-91 | 从常量密度选择解码查找结构 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-90 | 选择宽写口的位段比较形态 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-93 | 同型输入镜像的单叶条件写 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| E-70 | 为已选的持久值和状态生成类型池 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-71 | 输入边界归一化采样和变化通告 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-72 | 公开输出转换和脏位扫描 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-73 | 发射已选的值变化检测与活动通知 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-74 | 守卫下的就地标量写与状态通告 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-75 | 地址化数组写、填充与聚合变化通告 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-76 | 已剥离写口的 NBA 发射 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-77 | 对解码结果仅清除旧槽、设置新槽 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-78 | 不动点体的成员引用和变化反馈 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-79 | 写入固定初值、范围填充或确定的随机初值 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-80 | 发射既定的局部别名、装载与谓词缓存 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-81 | 将事件门检测器列表发射为逻辑或 | `grhsim-stage3-shape` | 发射 | 已实现 |
| P-45 | 串接值采用元素表示 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| S-31 | 已知范围的地址折叠与检查省略 | `grhsim-stage3-shape` | 化简 | 待迁移 → 化简 |
| S-32 | 从移位量位宽证明不会越界 | `grhsim-stage3-shape` | 化简 | 待迁移 → 化简 |
| S-33 | 折掉无重叠静态切片 | `grhsim-stage3-shape` | 化简 | 待迁移 → 化简 |
| S-34 | 消去同叶宽的扁平数组转换 | `grhsim-stage3-shape` | 化简 | 待迁移 → 化简 |
| P-46 | 数组读整行展开或借用 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-47 | 元素投影展开或调用位段复制 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-48 | 位串拼接的平铺、字内汇聚与配对树 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-49 | 重复叶的汇编改为填充 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-50 | 大参数系统任务改用描述符表 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| P-51 | 数组常量的零初始化、填充与列举 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| E-31 | 存储和端口类型 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-32 | 常量、位宽清理与标量赋值 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-33 | 加减乘与逐位运算 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-34 | 除法和取余护零 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-35 | 二态关系比较 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-36 | 逻辑运算和归约 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-37 | 动态移位与切片的界外语义 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-38 | 静态切片 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-39 | 多路选择和已有局部表达式 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-40 | 数组读和状态读的扁平索引 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-41 | 位串拼接和位段复制 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-42 | 重复位串构造 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-43 | 数组构造和带条件的组合更新 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-44 | 边沿检测与历史更新 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-45 | 系统函数的值与求值内采样 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-46 | 系统任务的使能、一次性与再武装 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-47 | 延迟显示和监视器的收敛后读取 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-48 | 系统任务的格式与宿主输出 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-49 | DPI 标量导入与结果发布 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-50 | DPI 压缩向量传递 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-51 | 存储器文件初始化与状态显示 | `grhsim-stage3-shape` | 发射 | 已实现 |
| E-52 | 写口位段变化检测 | `grhsim-stage3-shape` | 发射 | 已实现 |
| P-11 | 阶段语句分批和调度树 | `grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-12 | 边界值活动字内联与表回退 | `grhsim-stage3-shape`、`grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-13 | 状态活动字内联与表回退 | `grhsim-stage3-shape`、`grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-14 | 活动表分片和索引实现 | `grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-15 | 计算活动字的遍历形态 | `grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-16 | 活动字事件掩码及无门控专用入口 | `grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-17 | 计算超节点内联或独立函数 | `grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-18 | 顺排活动字的部分函数 | `grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-19 | 局部活动字与共享活动表的函数边界 | `grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-20 | 按后向目标与事件读者精确续轮 | `grhsim-stage3-shape`、`grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-21 | 活动字的局部寄存器与成员数组选择 | `grhsim-stage3-shape`、`grhsim-stage3-skeleton` | 分图 | 待迁移 → 分图 |
| P-22 | 来源追踪的超节点代表语句 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-11 | 求值入口与轮相序 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-12 | 已定输入批与 Event/Output 作用域 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-13 | 已定超节点分段与共享帧 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-14 | 推迟写的 NBA 入口 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-15 | 固定点迭代入口 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-16 | Compute 槽到活动位 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-17 | 边界值唤醒实际读者 | `grhsim-stage3-shape`、`grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-18 | 状态写唤醒读者与其他写者 | `grhsim-stage3-shape`、`grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-19 | 带门控副作用调用再武装 | `grhsim-stage3-shape`、`grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-20 | 初始化与状态导出入口 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-21 | 性能计数器的固定采样点 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-22 | 动态计数插桩与置位统计 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-23 | 来源标记传递到语句和生成作用域 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-24 | 通用模型 API 的兼容入口 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
| E-25 | 精确续轮发布点的静态计数 | `grhsim-stage3-shape`、`grhsim-stage3-skeleton`、`grhsim-stage3-emit` | 发射 | 已实现 |
| P-06 | 函数翻译单元切分 | `grhsim-stage3-emit` | 分图 | 待迁移 → 分图 |
| P-07 | 活动表翻译单元切分 | `grhsim-stage3-emit` | 分图 | 待迁移 → 分图 |
| E-01 | 模型文件角色与清单 | `grhsim-stage3-emit` | 发射 | 已实现 |
| E-02 | 公开类和 Impl 的固定接口 | `grhsim-stage3-emit` | 发射 | 已实现 |
| E-03 | Impl 聚合构造与对齐分配 | `grhsim-stage3-emit` | 发射 | 已实现 |
| E-04 | 活动表声明与常量定义 | `grhsim-stage3-emit` | 发射 | 已实现 |
| E-05 | 动态计数快照与文件协议 | `grhsim-stage3-emit` | 发射 | 已实现 |
| E-06 | 计数节点元数据 | `grhsim-stage3-emit` | 发射 | 已实现 |
| E-07 | 来源位置和分派旁表 | `grhsim-stage3-emit` | 发射 | 已实现 |
| E-08 | 来源集合及用途编码 | `grhsim-stage3-emit` | 发射 | 已实现 |
| E-09 | 生成 Makefile 与可选 PCH | `grhsim-stage3-emit` | 发射 | 已实现 |
| E-90 | 会话输入、计划版本与检查点 | `grhsim-stage3-verify`、`grhsim-stage3-local`、`grhsim-stage3-shape`、`grhsim-stage3-skeleton`、`grhsim-stage3-emit` | 发射 | 已实现 |
| E-91 | 校验局部计划与语句覆盖 | `grhsim-stage3-verify` | 发射 | 已实现 |
| E-92 | 校验精确续轮的活动掩码 | `grhsim-stage3-verify` | 发射 | 已实现 |
| E-93 | 校验解码结果槽和活动表 | `grhsim-stage3-verify` | 发射 | 已实现 |
| E-94 | 校验输出来源与直写绑定 | `grhsim-stage3-verify` | 发射 | 已实现 |
| E-95 | 现行阶段三静态语句成本记录 | `grhsim-stage3-model` | 发射 | 已实现，按计划撤下 |
| P-23 | 按操作数切分 Event 和 Output 锥作用域 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| E-82 | 模型和端口名称与公开复位输入 | `grhsim-stage3-shape` | 发射 | 已实现 |

条目按 F55 第 4.1、4.2 节登记。F54 P1 至 P5 表示正确性性质，带连字符的编号为规则。P-92 在分图表也有登记，沿用同一编号。r60 的短摘录来自 `ptmp/firrtl-ingest/F54/logperf/r60/event-staged/model/`，ROB 的路径相对于 `ptmp/firrtl-ingest/F54/rob/`，其余补充样本来自 F54 对应轮次的已有产物。

## `grhsim-stage3-local` · 局部计划

### S-61 · 去掉同型复制

- **匹配与结果** 同型 `assign(x)` 改用规范化后的 `x`。结果不可见时省略复制并登记别名，结果可见时保留发布。
- **条件** 两端都是无形状二态逻辑，位宽和符号一致且位宽 ≤64，替身在使用位置可用。
- **开关与默认** `-cse=1`，效果节点受 `-effect-nodes=1` 控制。来源追踪开启时为替身的定义附带被省略操作的 provenance 别名。
- **例子** 无符号 8 位 `x` → `u=assign(x)` → `add(u,d)`，其中 `d` 为 8 位。改成 `add(x,d)`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planMember`、`availableIn`。
- **是否固定与归属** 固定等价化简，减少复制。无需画像，作用域限制保证定义可用，无分区成本取舍。
- **状态**　待迁移 → 化简。

### S-62 · 合并相同纯表达式

- **匹配与结果** 同域内按种类、结果宽度与符号、规范操作数的有序列表和附加参数查重，后者改用先定义的结果。附加参数包括物化的常量位型、静态切片起点、重复次数。
- **条件** 单一无形状二态结果、位宽 ≤64。覆盖常量、复制、加减乘除余、位逻辑、三种移位、多路选择、拼接、重复、静态／动态／数组切片、相等与大小比较、逻辑及归约。可见结果仍发布。
- **开关与默认** `-cse=1`、`-effect-nodes=1`。
- **例子** 无符号 16 位 `a,b`，`u=xor(a,b)`、`v=xor(a,b)`、`w=or(u,v)` → 保留 `u`，令 `w=or(u,u)`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`commonExpression`、`NodePlanner::commonValue`、`planMember`、`expressionRegion`。
- **是否固定与归属** 固定共享，不复制运算，无画像或分区成本判据。同节点内等价成员每次随同一活动位执行。
- **状态**　待迁移 → 化简。

### P-61 · 共享同一状态版本的重复读

- **动作** 相同状态声明、读操作种类、索引、结果类型及作用域内，后读使用前读的结果。
- **依据与条件** 静态查重。无形状二态结果 ≤64 位。写、调用节点以不可删除成员划时段，并把最近一次同状态写的位置加 1 作为状态版本。被不同守卫控制的读不视为同域。
- **约束** F54 P1、P4。不能用被另一守卫拦下的值，也不能跨状态版本把新读替成旧读。
- **开关与默认** `-loads=1`、`-effect-nodes=1`。
- **例子** 同一写超节点中的 `a=read(q)`、`b=read(q)`，8 位状态 `q` 尚未发生写入，`add(a,b)` 改为 `add(a,a)`。若中间有 `write(q,fire,en,d)`，版本键不同。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planRegions`、`expressionRegion`、`planMember`、`commonValue`。
- **是否固定与归属** 读取共享由守卫、状态版本和分区决定。当前条件内只减少读，无画像输入。把该规则用于跨节点会改变轮首采样与边界安排。
- **状态**　待迁移 → 分图。

### S-63 · 推导表达式位宽，省掉结果掩码

- **匹配与结果** 证明未归一化表达式最高有效位不超过结果声明宽度时，登记 `expressionWidth` 供发射省去归一化。上界据操作数宽度、已知常量、移位量、切片范围和符号扩展计算。
- **条件** 结果为无形状二态逻辑、位宽 ≤64，且运算可移除。加法通常取两输入上界的最大值加一，任一输入上界为 0 时取最大值。乘法通常取两上界之和，任一为 0 时取 0。按位与取最小，或／异或取最大。两输入均为有符号时，把可能为负的输入上界设为未知。可证明零的常量、无重叠切片及超界左移取 0。右移、复制、拼接、重复、除余、多路选择、归约与比较各按运算计算。基础上界超过结果宽度、且没有其他表达式替换时，可对两端均为 ≤64 位的与／或／异或从前导已知零补证。此补证适用于至少一端无符号的情形。
- **开关与默认** `-widths=1`，已知位附加证明用 `-known-bits=1`，写和调用节点受 `-effect-nodes=1` 控制。
- **例子** 无符号 6 位 `x,y` 的 `u=add(x,y)` 声明为 7 位。表达式最大为 126，上界 7，因此保留 `uint8_t` 转换并省去位掩码 `& 0x7fULL`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::expressionWidth`、`NodePlanner::knownExpressionWidth`、`NodePlanner::planMember`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`Lowering::publish`。
- **是否固定与归属** 固定位宽证明。掩码减少，无复制、活动率和分区成本判断。
- **状态**　待迁移 → 化简。

### S-64 · 已知位折叠为常量

- **匹配与结果** 用二态常量和已知位推导运算结果。可移除的非恒量运算在未选用值替换且结果每位均可证明时，写入显式位宽的无符号十六进制常量。读取常量事实时 X/Z 压为零。
- **条件** 结果和参与分析的操作数为无形状二态逻辑，宽度 ≤4,096。完整结果的置一位最高位置加一最多为 64，允许输出更宽的高零常量。分析覆盖常量、复制、非、与／或／异或／同或、静态切片、拼接、多路选择、已知移位量的移位和动态切片、布尔与／或／非、或／与及取反归约、等与不等及大小比较。无符号扩展产生已知零，可能的符号位按源已知位传播。
- **开关与默认** `-known-bits=1`、`-effect-nodes=1`。
- **例子** 未知的无符号 8 位 `x` 与 `k=8'h00`，`bitAnd(x,k)` → `8'h00`。同一二态值 `eq(x,x)` → `1'h1`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::knownResult`、`NodePlanner::planMember`、`supportsKnownBits`。已知位算子在 `lib/transform/grhsim-stage3/local-bits.hpp`，`KnownBits::resize`、`KnownBits::slice`、`localConstantBits`、`localBitwise`。
- **是否固定与归属** 固定等价改写，减少计算，无复制、活动率、分区成本判断。
- **状态**　待迁移 → 化简。

### S-65 · 用已知位消去恒等运算

- **匹配与结果** 条件可知的 `mux(c,t,f)` 用选中臂替换。按位与／或的常量只有在可能影响的位均已证明不变时消去，异或的另一端必须恒零。
- **条件** 无形状二态，替代值与结果同位宽同符号，已知位分析宽度上限 4,096。全部位已知而可折叠的结果先走 S-64。
- **开关与默认** `-known-bits=1`、`-effect-nodes=1`。
- **例子** `v=concat(4'h0,x)`，`x` 为无符号 4 位，`bitAnd(v,8'h0f)` → `v`。无符号 8 位 `data,hold`，`mux(1'b1,data,hold)` → `data`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::knownIdentity`、`planMember`。
- **是否固定与归属** 固定恒等化简，删运算，无复制、活动率、分区成本判断。
- **状态**　待迁移 → 化简。

### S-66 · 折叠同条件的嵌套选择

- **匹配与结果** 外层和某一臂的内层 `mux` 使用同一规范条件，外层该臂直接取内层在该分支可达的操作数。
- **条件** 同域的内层定义，非整体替代或自定义表达式，选中值同型、无形状二态 ≤64 位且在外层位置可用。支持真臂和假臂。
- **开关与默认** `-selects=1`、`-effect-nodes=1`。
- **例子** `z=mux(c,mux(c,a,b),d)`，`c` 为 1 位，`a,b,d` 为无符号 8 位 → `z=mux(c,a,d)`。内层无其他使用时由 S-70 删除。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planSelect`、`sameRegion`、`availableIn`。
- **是否固定与归属** 固定可达性化简，无运算复制，无画像或分区成本判据。
- **状态**　待迁移 → 化简。

### S-67 · 选择常量臂改写为布尔式

- **匹配与结果** 1 位 `mux(c,t,f)` 的两臂为相异常量，改成 `c` 或 `!c`。仅一臂有常量事实时改成 `c OR f`、`!c AND f`、`!c OR t` 或 `c AND t`。
- **条件** 条件无形状二态 ≤64 位，两臂也满足该类型约束且上界 ≤1。常量来自局部事实表，先应用 S-66 处理同条件内层。
- **开关与默认** `-selects=1`、`-effect-nodes=1`。
- **例子** `mux(c,1'b0,data)` → `!c && data`，`c,data` 为 1 位。 `mux(c,1'b1,1'b0)` → `c`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planSelect`。布尔式消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **是否固定与归属** 固定布尔等式，以逻辑表达式代替选择，不复制图运算，无活动率或分区收益选择。
- **状态**　待迁移 → 化简。

### S-68 · 消去宽表达式上的单用切片

- **匹配与结果** 源为拼接时，仅在切片全部落入一个输入的情况下直接取该输入的切片。源为按位非时先投影后取反。与／或／异或／同或及多路选择只处理低位切片，以免复制非零移位。
- **条件** 源为未改写、未发布、同域且仅由当前切片使用的二态标量，宽度 >64。切片整个在源边界内，参与运算的输入在使用处可用并覆盖请求位段。
- **开关与默认** `-wide-slices=1`、`-effect-nodes=1`。
- **例子** 无符号 64 位 `hi,lo` 的 `wide=concat(hi,lo)`，`sliceStatic(wide,low=72,width=8)` → `sliceStatic(hi,low=8,width=8)`，省略 `wide`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planWideSlice`。
- **是否固定与归属** 固定投影等式。减掉宽构造或缩小位运算，过滤会复制移位的形态，无活动率或分区收益选择。
- **状态**　待迁移 → 化简。

### S-69 · 常索引选中数组构造的单个输入

- **匹配与结果** 等长一维数组由 `arrayCreate` 构造，仅一个读取者以常索引取叶子时，结果替为构造相应的实参并省略数组构造。
- **条件** 先定义的同域、未发布数组构造，无跨效应守卫边界，取值为二态标量，输入形状维度与索引数均为 1，索引小于元素数。索引可从局部事实或原常量取得，后者须为无形状 ≤64 位标量。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** `r=arrayCreate(a,b)`，`a,b` 是 8 位，`sliceArray(r,1)` → `b`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planAggregateRead`。
- **是否固定与归属** 固定消去构造和读取，没有复制、活动率或分区成本取舍。
- **状态**　待迁移 → 化简。

### S-70 · 删除无可见使用的局部结果

- **匹配与结果** 逆序从保留语句的经过改写的操作数标活，省略结果全部未使用且未发布的纯运算或状态读。保留有副作用、无结果成员及不动点。
- **条件** 读替身、局部表达式的条件／底数组／部件与缩短选择的实际操作数。边界、锥可见值、输出和双向端口是根。
- **开关与默认** `-dead=1`、`-effect-nodes=1`。
- **例子** 8 位 `a,b` 形成无使用者的 `t=xor(a,b)`，`a,b` 另给 `out=and(a,b)` → 删 `xor`，保留 `and` 和 `out`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::dropDead`、`operands`、`published`、`removable`。
- **是否固定与归属** 固定死代码消除，无复制、画像或分区收益选择。
- **状态**　待迁移 → 化简。

### P-62 · 从整数组状态快照改为单叶直读

- **动作** 省略 `registerReadPort` 的整个数组快照，将 `sliceArray` 直接绑定原状态声明与索引。
- **依据与条件** 轮首读可用性和数据布局。读口先于消费者且在同域，数组快照不可发布，仅对应 `sliceArray` 使用。索引数与数组秩相等，至少一个索引，结果为二态标量。守卫内还要求两者的副作用时段相同。
- **约束** F54 P1、P4。同一守卫和读有效区域内读写，避免后移跨越会改变状态的写。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** 16×8 位数组状态 `A`，`v=read(A)`、`u=sliceArray(v,i)`，`i` 为 4 位 → `u=readLeaf(A,i)`，省略 `v`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planAggregateRead`、`sameRegion`。发射消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **是否固定与归属** 在合法域内减少拷贝，无额外图运算或画像。决定是否保留快照取决于消费者分区及写入顺序。
- **状态**　待迁移 → 分图。

### P-63 · 把未发布的行快照拆成消费处投影

- **动作** 对状态读或数组切片的行快照，若所有使用均可改写，则省略快照，每个消费者按需从原数组／状态取叶子或范围。覆盖数组索引、边界内静态切片以及等宽数组到标量复制。
- **依据与条件** 同节点、同守卫、同副作用时段中的后续使用，且均使用首操作数、未改写、得到二态标量。快照必须是数组或 >64 位标量，不得发布。静态范围和复制要求存储叶与结果各 ≤131,072 位，同一投影所触及物理叶数 ≤16。
- **约束** F54 P1、P4。为跨域或可能跨写的消费者保留快照。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** `A` 为 4×8 位行，`r=read(A)`，`x=sliceArray(r,i)`、`y=sliceArray(r,j)`，`i,j` 为动态 2 位 → 两处各直接读相应叶子，省略 `r`。两个索引恰好相同时仍可以读同一个叶两次。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planRowReads`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::projectedRead`。
- **是否固定与归属** 以多个投影换掉快照，可能重复地址计算、范围检查和叶读取。同域和发布条件依赖分区，无画像输入。
- **状态**　待迁移 → 分图。

### P-64 · 选择数组写口的单叶直写形态

- **动作** 满足叶索引规则时为写口登记 `directArrayWrite`，由发射改用一个叶子的范围判断、更新及发布代码，其他情况按聚合写路径处理。
- **依据与条件** `registerWriteArrayPort` 或 `registerWriteArrayMaskPort`，索引数等于状态秩。数据为二态标量且正好等宽于叶，有掩码时掩码也须为二态标量。
- **约束** F54 P2、P3。保留写使能、事件门、写序与更新通知。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。代码落地见 `Lowering::write`，直写标记本身没有叶宽上限。
- **例子** `writeArrayMask(A,fire,en,i,j,data,mask)`，`A` 为 2×4×8 位，`i,j` 各为索引，`data,mask` 为 8 位 → 标记单叶更新 `A[i][j]`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planAggregateWrite`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::write`。
- **是否固定与归属** 当前节点计划在聚合循环与单叶更新间选择代码形态，保留原写数量，无画像。收益由存储分片决定，应将单叶更新形态作为分图输出。
- **状态**　待迁移 → 分图。

### P-65 · 按守卫作用域缓存边界装载和选择条件

- **动作** 在首个使用处为多次使用的持久输入／边界标量生成局部装载，给反复使用的选择条件生成局部布尔值。使用已有条件缓存时避免再为后续选择装载该条件。
- **依据与条件** 统计改写后实际操作数。同守卫内使用次数 >1，缓存标量必须是无形状二态 ≤64 位。只分析可删除成员中的装载。条件只收集仍使用原始 `mux` 入口且值在该守卫有效的选择。缓存按首次使用位置排序。
- **约束** F54 P1、P4。缓存局限于拥有同一个写守卫的使用者，不能跨守卫读取未定义的局部结果。
- **开关与默认** `-loads=1` 控制装载，`-selects=1` 控制条件缓存，`-effect-nodes=1` 控制写与调用节点。来源追踪收集各缓存消费者。
- **例子** 输入 `x:u8` 和条件 `c:u1`，同一超节点有 `a=mux(c,x,y)`、`b=mux(c,z,x)`，`y,z:u8` → 两条式子可共用一次 `x` 装载和一次 `c != 0`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planCaches`、`persistentOperand`；`lib/transform/grhsim-stage3/shape.cpp`，`buildShape`。
- **是否固定与归属** 依当前分区、消费者数量与守卫安排决定是否增加局部变量。无图运算复制，无画像输入。
- **状态**　待迁移 → 分图。

## `grhsim-stage3-shape` · 值、状态和操作形态

### P-81 · 选择持久槽、锥局部值与超节点局部值

- **动作** Compute 的跨边界结果、DPI held 结果、采样系统函数结果及采样输入使用持久存储。Event／Output 仅为外部读取或跨函数块的结果保留持久槽，其他值在各块内声明为局部变量。Compute 的普通局部值受别名、删去和守卫计划约束。
- **依据与条件** Event 和 Output 的切块见 P-23。消费者列表、事件门的检测器结果、NBA 写口操作数、输出及延迟显示参数决定持久值。Compute 与 Event 共用操作时各有独立结果槽，Compute 无自有槽的 Event-only 值采用 Event 槽名。
- **约束** F54 P1、P2、P4。跨块值可存活，门控值只在本节点有效，Event 的读仍按轮首采样。
- **开关与默认** `-max-function-ops=64`；Compute 可受 `-segment-large-supernodes=1` 进一步拆分，默认 0。
- **例子** Event 第 1 块末尾计算 `u=xor(clk,reset)`，两个输入均 1 位，第 2 块做 `edgeDetect(u)`。将 `u` 升为同型持久槽。两个成员同块且没有其他用途时，`u` 写入局部值。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`buildShape`、`addConeFields`、`localValues`、`Lowering::storage`。
- **是否固定与归属** 以使用者和函数分区决定存储及跨边界传递。无源图复制，无画像输入，边界传递量随活动率变化。
- **状态**　待迁移 → 分图。

### P-82 · 为活动驱动输出选择直写、镜像和收敛后发布

- **动作** 启用活动驱动输出后，以图值建输出发布记录。能直写时首个同型公开成员兼作主存储，其余为镜像。图中有任意 DPI 调用、`finish`、`stop` 或 `fatal` 时，全部输出使用各值的脏位在收敛后更新。未启用时在 Output 锥后统一写端口。
- **依据与条件** 直写要求没有延迟发布、没有既定直写成员、排除解码结果、公开类型等于私有存储类型。来源按无定义、Event 定义或其他定义分为输入、Event 与 Compute。镜像的多个端口共用源的一个脏位。
- **约束** F54 P1、P2、P5。求值过程中能够终止或进入宿主的回调可能读取公开数据，延迟策略保留上一轮已发布值的可观察性。
- **开关与默认** `schedule.cones.activityDrivenOutputs` 由分图交入，直接调用 cones 时为 0，F54 驱动省略该项时为 1。阶段三沿用调度设置。
- **例子** 无符号 8 位 `r=add(a,b)` 接 `outA,outB`，且无上述副作用。首个可用成员 `model_.outA` 作主槽，结果变化时赋给 `outB`。若增加 `dpi(fire,enable,r)`，`r` 使用私有槽并在收敛后同时赋给两个端口。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`buildShape`、`externallyObservesOutputs`、`mirrorOutputs`、`publishOutputs`、`lowerDeferredOutputs`。
- **是否固定与归属** 在存储共享、立即镜像和收敛后发布之间选择，可能增加复制和脏位操作。布局与活动率影响收益。当前取舍由类型、锥、观察者决定。
- **状态**　待迁移 → 分图。

### P-83 · 选择边界值发布的变化检测方式

- **动作** 有活动读者或 Event 重采样标记的 Compute 边界，窄二态标量可无条件写回并用全零／全一变化掩码。宽值、数组、观察到的公开值用变化分支。借用数组以 `std::equal` 判变、`std::copy` 拷贝。观察到的 Real 端口按位比较。
- **依据与条件** 特化仅用于有超节点位置、标量无形状 Logic ≤64、公开发布未观察该槽。Output、单独存储的 Event 结果、无活动订阅者也无重采样的边界走普通写。动态计数仍可记录持久槽变化。
- **约束** F54 P1、P2。变化才唤醒边界使用者；观察路径须保持写端口的类型变换和发布时机。
- **开关与默认** `-dynamic-counts=0` 只加计数语句。布局与观察者由阶段三计划决定。
- **例子** `r=add(x,y)`，`x,y,r` 均 8 位。对持久 `r`，一种形态为 `change_mask=-uint64_t(next!=r); r=next; active |= change_mask & 4;`。若 `r` 是已观察的直写公开槽，使用 `if (next != r)` 包起保存、镜像与活动发布。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`Lowering::publish`。
- **是否固定与归属** 在条件与无条件写、值式和指针式复制间取舍。无图复制，比较与存储成本随位宽、分区和变化率改变。
- **状态**　待迁移 → 分图。

### P-84 · 合并超节点内的活动字更新

- **动作** 将可合并的窄标量掩码或宽值变化掩码 OR 入本地活动字，在超节点退出时一次发布，分段时累积到共享帧字段。以对该活动字的后向掩码并集处理续轮。
- **依据与条件** 查本节点生产的内联活动行，排除会唤醒本节点自身的行及表回退行。不同目标字不超过 `inlineActivityWords=8` 才启用；超过 8 时整节点放弃这批合并。
- **约束** F54 P2。分派器在节点返回后消费活动字。会唤醒生产者自身的行单独处理以留待下次消费。
- **开关与默认** 无独立开关。分段可由 `-segment-large-supernodes` 启用，精确续轮由 `-round-continuation=precise` 启用，两者默认关闭。
- **例子** 计算 `a=xor(x,y)` 和 `b=and(x,z)`，均为 8 位，分别唤醒字 3 的掩码 `0x4`、`0x8`，无本节点读者。合并两个局部 OR，退出时发布字 3 一次。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`buildShape`、`Lowering::publish`。
- **是否固定与归属** 根据分区、扇出和反向位选择临时聚合，添加局部 OR 以减少活动存储访问，收益取决于活动率。无图运算复制或画像输入。
- **状态**　待迁移 → 分图。

### P-85 · 合并重复的值表或状态表通知

- **动作** 同一超节点内多次引用同一值表回退行或状态活动表行时，累积一个变化布尔值。退出时仅在该值为真时调用通知。分段时布尔值放入帧。
- **依据与条件** 同一表行出现至少两次。值只收集该节点生产的边界。状态收集有表回退的每个写口。受影响的状态仍按各写口当时的值逐次更新。
- **约束** F54 P2、P3。通知的并集不能漏读者，不改写入顺序，也不以最终值覆盖中间的变化判断。
- **开关与默认** 无独立开关，分段开关默认 0。
- **例子** 同节点按顺序有 `write(q,f,e0,d0)`、`write(q,f,e1,d1)`，`q,d0,d1` 为 8 位。两写若共享状态表行，则分别设置同一个 `f54_state_changed_N`，退出后通知该行一次。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`planPublication`、`coalescesPublication`、`appendPublications`、`buildShape`、`Lowering::publish`、`Lowering::write`。
- **是否固定与归属** 根据同节点的重复表行选择合并，可能添加布尔写和分支。收益依赖分区与变化率。无图运算复制和画像输入。
- **状态**　待迁移 → 分图。

### P-86 · 用同组同使能的相邻写建立共享守卫段

- **动作** 写超节点内，连续至少两个具有相同 `f54.state.write-group` 属性及相同使能 ValueId 的写口共用使能守卫，段内不再逐写读使能。分段形态先采样使能到帧或局部变量，后续片段复用。
- **依据与条件** 事件门已由超节点确定。锁存写的使能为第 0 操作数，其他写为第 1 操作数。组 ID、使能或相邻性断开时结束该段。
- **约束** F54 P1、P3、P4。组内写序按原节点；守卫段使能只采样一次，即使段内状态变化；写口的掩码和索引条件仍分别保留。
- **开关与默认** 组由图上 `f54.state.write-group` 属性给出，阶段三无独立共享开关；局部计划无守卫记录时 `buildShape` 重推。
- **例子** 同组 7 的 `write(q,fire,en,d0)`、`write(r,fire,en,d1)` 相邻，`q,r,d0,d1` 为 8 位。原先两次检测 `en`，发射以一个 `if (en != 0)` 包住顺序不变的两次写。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`planGuardedWrites`、`writeGroupId`、`writeEnable`、`buildShape` 中 `lowerWrites`、`Lowering::groupWrite`。
- **是否固定与归属** 选出相邻写段并合并守卫，可能增加跨段临时值，无图运算复制，收益依赖使能活动与分区。
- **状态**　待迁移 → 分图。

### P-87 · 将专属生产者移入共享写守卫段

- **动作** 自节点尾向首，把只供同一共享段的单结果生产者移入该段守卫，按原拓扑次序执行。
- **依据与条件** 排除持久结果、不动点及有副作用的非状态读。所有使用者均在节点同段内且位置靠后，结果也不能为该段使能。状态读只允许在该状态的首条写位置不早于段开头时移动。
- **约束** F54 P1、P4。守卫外不可见被推迟结果。守卫内状态读先于可能更新其状态的写。
- **开关与默认** 有 P-86 共享段即尝试。形态 pass 优先使用局部计划的记录，缺少记录时重算，因此关闭局部 `-effect-nodes` 仍可应用。形态的 `-segment-large-supernodes` 默认 0，开启且超过成员阈值时共享生产者和写复用已采样的使能。
- **例子** 同一共享段中 `write(q,fire,en,u)`、`write(r,fire,en,v)`，独占的 `u=add(x,y)`，`q,r,u,v,x,y` 皆 8 位，`fire` 是事件门，`en` 为一位使能。由守卫前计算 `u` 移到 `if(en)` 内、两次写之前。若 `x=read(s)`，`s` 为 8 位状态，且该读也仅供本段使用、段前无对 `s` 的写，`x` 可随同内移。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`planGuardedWrites`、`buildShape` 的 `lowerWrites`、`emitProducer`；`lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planRegions`。
- **是否固定与归属** 变更执行区域，不复制运算。省下的执行数取决于使能真假频率及写分区，无画像输入。
- **状态**　待迁移 → 分图。

### P-88 · 将孤立写的宽数据构造移入写守卫

- **动作** 在共享段外，沿写口数据输入向上追独占生产者，移动宽复制链和至多一条末端构造。状态读留在原位，推迟的旧位置作为覆盖验证占位。
- **依据与条件** 适用于 Write 超节点内未归入共享守卫段的写口。每个候选结果宽 ≥128、非持久、唯一用途是指定写数据槽或后一复制的第 0 槽，且定义在节点内先于消费者。可移动 `assign`、`concat`、`arrayCreate`、`combArrayUpdate`、`replicate`、`mux`。遇到 `assign` 才继续向上追踪。
- **约束** F54 P1、P3、P4。保持写顺序，写口数据依赖仍引用在原位置采样的状态值。可见的结果不迁入。
- **开关与默认** 无独立开关，有符合条件的写即尝试。形态 pass 优先使用局部计划的记录，缺少记录时重算，因此关闭局部 `-effect-nodes` 仍可应用。
- **例子** `q` 为 128 位状态，`t=concat(hi,lo)`，`hi,lo` 各 64 位；`u=assign(t)` 唯一供 `write(q,fire,en,u)`。将 `t,u` 移进 `en` 守卫并保持顺序。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`planGuardedWrites`、`buildShape` 的 `emitProducer`、`lowerWrites`、`Lowering::guardedWrite`。
- **是否固定与归属** 按阈值、节点与独占使用条件选择延迟执行，不复制运算，省下的计算取决于使能活动率及分区。
- **状态**　待迁移 → 分图。

### P-89 · 连续数组写选择表驱动或非内联批

- **动作** 大节点或 NBA 状态写区间内，识别连续且 C++ 写体相同的数组写。相同形态的连续写可发成表循环，其余按函数操作数上限装入依次调用的 `noinline` 引用捕获 lambda。
- **依据与条件** 原操作总数 > `maxFunctionOps`。非共享组只有连续区间长度 > 上限，或分段且连续写数 >1 时批量发射；共享组中的候选还须留在同一段内，且不跨缓存入口。表最少 8 行，共享守卫时最少 2 行。将 `f54_storage_N[slot]` 中变化的下标作表列，不变槽直接引用；无变化列用重复次数循环。匹配要求替换下标后的操作数名和写体均相同。
- **约束** F54 P2、P3、P4。保持原写序、各参数消费时机、写范围和变化通知；Compute 的事件门与共享使能仍在外面。
- **开关与默认** `-max-function-ops=64`、`-segment-large-supernodes=0`。
- **例子** 同一数组状态 `A:u8[128]` 有 65 个相邻 `writeArray(A,fire,en,i_k,d_k)`，索引与数据各来自同型池的不同槽。由 65 段单独写发射为 `write_rows[][2]`，循环中按行取 `i_k,d_k` 后写 A。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`storageCell`、`Lowering::arrayWrites`、`buildShape` 的 `lowerWrites`。
- **是否固定与归属** 依据写体、布局、区间长度与守卫选择布局，可能加运行时表读取和调用。无图写口复制，体量与执行收益依赖分区和活动率。
- **状态**　待迁移 → 分图。

### P-92 · 大超节点的函数分段

- **动作** 超节点保持一个活动位及事件门，节点内按原成员计数切片。切片后以发射语句中的实际引用判定局部值。跨片段值放进共同帧，仅在一段出现的值局部声明，未被引用的槽不声明。
- **依据与条件** `-segment-large-supernodes=1` 且成员数严格大于 `maxFunctionOps`。解码族走专用发射。按原成员位置每到上限尝试切片，大守卫生产者串也按该上限产生断点。仅在保留多个有效段尾或存在帧字段时实际生成分段调用，单条发射语句保持完整。
- **约束** F54 P1～P4。所有片段沿原顺序作为同一节点执行。跨片的共享写守卫只采样一次。已选择聚合的活动掩码和表通知在节点尾统一发布。
- **开关与默认** `-segment-large-supernodes=0`、`-max-function-ops=64`。
- **例子** 65 成员的节点，成员 63 定义局部 `u=add(a,b)`，成员 64 做 `xor(u,c)`，`a,b,c,u` 为 8 位。开启后 `u` 进入帧；若成员 64 不读 `u`，且 `u` 仍供 63 所在片段其他语句，则在该片段声明。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `SegmentLocals::finish`、`segmentValues`、`buildShape` 中的 `lowerWrites`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `takeComputeBody`、`addCompute`，`lib/transform/grhsim-stage3/verify.cpp` 的 `verifyShape`。
- **是否固定与归属** 在带帧切片与一个函数体之间选择。无图运算复制，可增加参数、字段和调用，收益取决于分区及编译阈值，动态成本随活动率变化。
- **状态**　待迁移 → 分图。

### P-91 · 从常量密度选择解码查找结构

- **动作** 把已识别的互斥比较族的输入翻译成序号（0 表示无命中）。连续常量用偏移直接产生序号，带孔的密集常量用偏移查 `slots`，稀疏常量用压缩二叉树。
- **依据与条件** 排序常量的 `span=最大-最小`。若 `span < 2*行数` 是密集，且 `span+1 == 行数` 用算术路径，否则用含 0 洞的表。树在首尾常量异或的最高置位分支，叶上复核常量。
- **约束** F54 P2。保持每个原相等比较的真假，只有变动的行发布。
- **开关与默认** 阶段三无独立密度参数，解码族由前段给出。
- **例子** `x` 为无符号 16 位，八个一位结果 `q_i=eq(x,c_i)` 使用同宽常量 `10,11,13,14,15,16,17,18`，符合 P-120 的最少八行条件。用 `offset=x-10` 和 `slots={1,2,0,3,4,5,6,7,8}`，`x=12` 的序号为 0，八个比较均为假。末行常量从 18 改成 100 时，跨度为 90，选择稀疏树。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`decoderLookup`、`lowerDecoder`。
- **是否固定与归属** 选择不同计算和数据结构，可能引入查表与比较。开销随命中分布、执行频率及布局变化，无实时画像。
- **状态**　待迁移 → 分图。

### P-90 · 选择宽写口的位段比较形态

- **动作** 状态叶宽 >64 的标量 Logic 写和数组通用途径的写，用 `stateDiffers` 比较旧值与数据、可选掩码，变化时才形成或拷贝新值。单叶直接数组写走既定的 `next != cell`。普通窄写先构造 `next` 再比较。
- **依据与条件** 标量宽写的位偏移为 0。聚合写针对每个叶传入数据与掩码位偏移。无掩码时若数据存储叶与目的叶等宽，直接传入源叶。锁存写视同有掩码写。
- **约束** F54 P2、P3。以同一有效掩码计算变化并更新，维持发布和写序。
- **开关与默认** 位宽阈值 64 固定；聚合计划的直写形态受 `-aggregates=1` 控制。
- **例子** `write(q,fire,en,d)`，`q,d` 为 352 位，比较由 `next!=q` 换成 `stateDiffers<352,352>(q,d,0)`，有效差异才执行 `q=d`。若 `q,d` 为 32 位，先做窄位归一化再比较。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`Lowering::write`；运行时比较映射见 E-52。
- **是否固定与归属** 依据值宽与状态片选择先判差异或先构造候选值，可能增加逐字比较；实际成本随数据变化率和存储形态变化，无图运算复制与画像输入。
- **状态**　待迁移 → 分图。

### P-93 · 同型输入镜像的单叶条件写

- **动作** 对数组输入逐叶采样。若私有目标与一个公开输出复用存储，每个叶只在变化时写入；其他数组输入逐叶写并累计是否变化。两种形态均在采样完成后发布一次活动和值镜像。
- **依据与条件** 是否有活动输出直写记录 `publication.direct`，以及输入有数组形状。标量输入总用比较后写。
- **约束** F54 P2。每次求值采样一次，数组任一叶变化都通告一次，避免漏标。
- **开关与默认** 无独立开关，受分图交入的活动驱动输出及 P-82 布局决定影响。
- **例子** `in:u8[4]` 直连同型 `out:u8[4]`。若已分配直写槽，采样第 `i` 个元素时执行 `if (out[i] != next) { out[i] = next; input_changed = true; }`。若用私有数组 `A`，每个元素更新 `input_changed |= A[i] != next` 后写 `A[i]=next`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`inputCode`、`buildShape`。
- **是否固定与归属** 依据已有存储分区选择值检查与存储形态，无图运算复制。分支和写入频率受输入变化率影响。
- **状态**　待迁移 → 分图。

### E-70 · 为已选的持久值和状态生成类型池

- **图结构与生成的 C++** 每个已选持久槽按 C++ 类型进入连续编号的池，池以首次出现的类型排序，槽按登记顺序分配。状态池名为 `f54_state_N`，值池名为 `f54_storage_N`。生成 `std::array<T,N>{}`，初始化时先 `.fill({})`，再应用各状态的初始化记录。已选自动值以阶段前缀与值 ID 声明。
- **条件与开关** 已有存储类别与类型，阶段三无独立开关。状态、普通值分别建池；数组状态本身可作池的一项。
- **例子** r60 `grhsim_LogPerfEndpoint_internal.hpp` 的 33,037 个 `uint64_t` 状态槽声明 `std::array<std::uint64_t, 33037> f54_state_0{};`，一组 `uint8_t` 持久值声明 `std::array<std::uint8_t, 16475> f54_storage_0{};`。同模型 `grhsim_LogPerfEndpoint_tu0.cpp` 发射 `f54_state_0.fill({});` 和首条状态常量初始化 `f54_state_0[0] = static_cast<std::uint64_t>(0x0ULL);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`Storage::add`、`Storage::declare`、`buildShape`、`addState`、`localValues`。
- **是否固定与归属** 固定承载已确定的槽与类型，无画像、分区取舍或运算复制。
- **状态**　已实现。

### E-71 · 输入边界归一化采样和变化通告

- **图结构与生成的 C++** 每个输入进入采样语句。窄标量先按位宽清理，再与持久槽比较和写回。数组用内到外步幅把嵌套公开下标映射到扁平私有槽，每叶归一化、在整个数组处理完后通知。输入连到镜像时同时发布。inout 拆出 `_in`、`_out`、`_oe`。
- **条件与开关** 每次 eval 的输入阶段运行，活动行缺失则不通知。独立的数组写策略见 P-93，无输入开关。
- **例子** r60 `grhsim_LogPerfEndpoint_tu13.cpp`，1 位公开 `model_.reset` 与私有 `f54_storage_0[1]`。摘录 `const auto next = static_cast<std::uint8_t>(((model_.reset) & 0x1ULL));`、`if (next != f54_storage_0[1]) {`、`f54_storage_0[1] = next;`、`activateValue(0, ~std::uint64_t{0});`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`inputCode`、`activation`、`portCell`、`buildShape`。
- **是否固定与归属** 固定应用端口类型、存储槽和活动行，写与通知不复制图运算，无画像或分区取舍。
- **状态**　已实现。

### E-72 · 公开输出转换和脏位扫描

- **图结构与生成的 C++** 已决定的镜像输出按公开端口类型转换，窄有符号逻辑先转有符号数，数组逐叶还原嵌套下标。延迟输出每 64 源占一个脏字，值变化时置该源位，收敛后按 `countr_zero` 消费置位，写该源的所有镜像。来源追踪为每个镜像标注图值。
- **条件与开关** 脏位路径由 P-82 选定。追踪环境 `F54_PROVENANCE` 未设置时关，设为 `1` 才加来源。
- **例子** ROB r56 on `grhsim_Rob_tu324.cpp`，第 0 个脏字第 0 位关联无符号 1 位 `f54_storage_0[937]`。摘录 `auto dirty = std::exchange(f54_output_dirty_[0], 0);`、`switch (std::countr_zero(dirty)) {`、`case 0:`、`model_.io__DOT__enq__DOT__canAccept = static_cast<bool>(f54_storage_0[937]);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`outputCode`、`publishOutputs`、`mirrorOutputs`、`lowerDeferredOutputs`。
- **是否固定与归属** 固定转换已定的公开表示和发布计划，无画像、活动率或分区取舍，无图运算复制。
- **状态**　已实现。

### E-73 · 发射已选的值变化检测与活动通知

- **图结构与生成的 C++** 普通局部值赋给目的槽。有通知的 Compute 边界按 P-83 已选的掩码或分支方式实现比较保存，并按 P-84／85 的聚合计划写活动字或调用表通知。固定点体比较结果并 OR 到 `changed`。Event 只用自己的局部存储时按普通赋值。
- **条件与开关** 轮续标记由活动计划给出，动态计数为已存持久 Compute 槽维护 `f54_count_changed`，`-dynamic-counts=0`。
- **例子** r60 `grhsim_LogPerfEndpoint_tu51.cpp`，将 65 位中间量 `f54_l_438225` 的低 64 位发布给 `f54_storage_1[8286]`，摘录 `auto next = static_cast<std::uint64_t>((f54_l_438225 >> 0));`、`const auto change_mask = -static_cast<std::uint64_t>(next != f54_storage_1[8286]);`、`f54_storage_1[8286] = next;`、`f54_active_mask_7901_1006 |= change_mask & 1048576ULL;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`Lowering::publish`、`appendPublications`。
- **是否固定与归属** 发射按已选比较方式及目标活动位落实，无图运算复制，形态取舍另见 P-83～85。
- **状态**　已实现。

### E-74 · 守卫下的就地标量写与状态通告

- **图结构与生成的 C++** 在节点事件门已经通过后，写口判各自使能及可选掩码。锁存写无独立 fire 操作数，使能位于第 0 槽。无掩码把数据作候选，有掩码把保留部分与数据覆盖部分 OR 合成。仅变化时写状态、置读者和其他写者的活动、按计划续轮。已合并使能的写口消费共享守卫。
- **条件与开关** 窄值先归一化并比较；宽形态见 P-90。性能计数默认开启，`-elide-perf-counters=1` 可省略，`-dynamic-counts=1` 强制保留。
- **例子** r60 `grhsim_LogPerfEndpoint_tu234.cpp`，使能 `f54_storage_0[13701]`，数据及状态各 64 位。摘录 `if ((f54_storage_0[13701] != 0)) {`、`const auto next = static_cast<std::uint64_t>(f54_storage_1[34760]);`、`if (next != f54_state_0[24639]) {`、`f54_state_0[24639] = next;`。该写的旧续轮路径还设置 `changed = true;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`writeEnable`、`dataOperand`、`Lowering::write`、`groupWrite`、`guardedWrite`。
- **是否固定与归属** 固定实现图的使能、数据、掩码和计划的发布，写入与活动通知无图运算复制、画像或分区取舍。
- **状态**　已实现。

### E-75 · 地址化数组写、填充与聚合变化通告

- **图结构与生成的 C++** 数组索引逐轴校验上界，按行主序求扁平偏移。已决定的直接单叶形态以 `auto& cell` 写一个叶。通用路径对残余子数组从基址连续迭代，按数据与掩码存储类型取叶或移位构造，每个实际变化的叶被更新。填充口可复用标量数据。范围多于一叶时，累积 `write_changed` 后发布状态。
- **条件与开关** 索引位于第 2 槽至数据槽之前，载荷末尾在掩码写中含可选掩码。状态布局、直写计划和比较方式由前述规则决定。
- **例子** ROB r56 on `grhsim_Rob_tu226.cpp`，352 个 1 位叶的 `f54_state_0[0]`，索引 `f54_storage_2[63]`，新叶值 `f54_storage_0[25810]`，使能 `f54_storage_0[84478]`。摘录 `auto& cell = f54_state_0[0][(0 * 352 + static_cast<std::size_t>(f54_storage_2[63]))];`、`const auto& next = f54_storage_0[25810];`、`if (next != cell) {`、`cell = next;`。同一文件的 352 叶更新出现 `bool write_changed = false;` 和 `auto& cell = f54_state_0[0][base + i];`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`address`、`Lowering::write`。
- **是否固定与归属** 对已确定的写范围和存储格式遍历并通知，不新增或复制图写口，发射层无画像或分区取舍。
- **状态**　已实现。

### E-76 · 已剥离写口的 NBA 发射

- **图结构与生成的 C++** 已列入 `schedule.states[i].nba` 的写口在所属状态的 NBA 语句批里执行，取持久 Compute／Event 操作数，非锁存写在写守卫前加 `fire != 0`。写成功走无 Compute 写者位置的状态通告，不在 Compute 里消费活动位。
- **条件与开关** 剥离由分图决定。普通 NBA 写沿状态内给定顺序执行；大型数组写区间可另按 P-89 选批。
- **例子** `a,b` 为 8 位状态，互换时前段剥离 `write(a,fire,en,oldB)`。进入形状前 `oldB` 已由 Compute 发表，生成守卫为 `if ((fire != 0) && (en != 0))`，只在数据变化时更新 `a`。已有 F54 R54 `regression-final/reference/directed/exchange/model/grhsim_top_tu0.cpp` 中事件、使能、数据槽分别为 `f54_storage_0[4]`、`f54_storage_0[3]`、`f54_storage_0[2]`。函数 `nba_state_0` 摘录 `if ((f54_storage_0[4] != 0) && (f54_storage_0[3] != 0)) {`、`if (next != f54_state_0[0]) {`、`f54_state_0[0] = next;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`buildShape` 的 NBA 路径、`Lowering::write`。
- **是否固定与归属** 固定按分图给出的剥离成员加火门并保持写序，无画像或分区取舍，无运算复制。
- **状态**　已实现。

### E-77 · 对解码结果仅清除旧槽、设置新槽

- **图结构与生成的 C++** 已有比较族及选择序号时，结果槽连续保存在同一池。序号 0 代表无命中。序号变化时清旧行并设新行，每个修改的行按预先排列的活动字区间发布，按配置写镜像或脏位，必要时请求 Event 重采样。
- **条件与开关** 遇到已有 `node.decodeFamily`，需有同池连续结果槽。动态计数默认关。
- **例子** ROB r56 on `grhsim_Rob_tu89.cpp`，族号 8，结果自 `f54_storage_0[35698]` 开始。若序号从 2 到 7，逻辑清除第 1 行、设置第 6 行。摘录 `auto& previous = f54_decode_selected_[8];`、`f54_storage_0[35698 + row] = value;`、`if (previous != 0) publish(previous - 1, 0);`、`if (selected != 0) publish(selected - 1, 1);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`planDecoder`、`lowerDecoder`、`buildShape`。
- **是否固定与归属** 直接消费已规划的存储列、命中序号和活动掩码，无额外图运算、复制、画像或分区选择；查找结构另见 P-91。
- **状态**　已实现。

### E-78 · 不动点体的成员引用和变化反馈

- **图结构与生成的 C++** `fixedPoint` 从 `bodyGraph` 取封装子图，逐一把父图操作数复制到子图输入槽，发固定点函数调用，再把子图输出发布给对应结果。子图有阶段专属槽，逐次迭代检测并累计各结果变化。
- **条件与开关** 父子图对应输入／输出顺序确定且值为二态。子图不存在时诊断失败。没有独立的形状开关。
- **例子** F54 R53 `fixed-point-review/original/model/grhsim_top_tu0.cpp`，1 位输入 `f54_storage_0[0]` 进入反馈体的 `v_1`，结果取 `v_3`。摘录 `f54_fixed_c_1_v_1 = f54_storage_0[0];`、`f54_fixed_c_1();`、`changed |= next != f54_fixed_c_1_v_3;`、`f54_fixed_c_1_v_3 = next;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`makeOperation`、`fixedName`、`addScopedValues`、`Lowering::publish`。
- **是否固定与归属** 固定发射现有反馈封装和逐次迭代的变化检查，无额外图运算或复制，无画像、分区取舍。
- **状态**　已实现。

### E-79 · 写入固定初值、范围填充或确定的随机初值

- **图结构与生成的 C++** 状态常量直接归一化后存入。Fill／Random 初始化按图上的起点和数量逐叶执行，缺省是从 0 开始的剩余范围。带 seed 时声明局部 `rng` 并调用 `nextRandom(rng)`，无 seed 使用 `runtime_.random()`。宽叶以 64 位为步长组合随机字。越出声明范围报错。
- **条件与开关** 初值种类和参数来自 `stateInitSpec`，`init.random` 可使 Fill 走随机值。标量只输出一个槽。读内存文件另见 E-51。
- **例子** F54 R54 `regression-final/runtime/model/grhsim_top_tu0.cpp` 的 4 叶无符号 8 位状态数组，填充值 0。摘录 `for (std::size_t i = 0; i < 4; ++i) {`、`f54_state_1[0][i] = static_cast<std::uint8_t>(((0x0ULL) & 0xffULL));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`addState`。
- **是否固定与归属** 固定实现明确的初始化种类和范围，无画像、活动率、分区选择或运算复制。
- **状态**　已实现。

### E-80 · 发射既定的局部别名、装载与谓词缓存

- **图结构与生成的 C++** 按 LocalPlan 的规范值别名寻找已定存储。按首位置声明 `const auto f54_load_…` 和 `const bool f54_condition_…` 给对应操作数或谓词复用，缓存跟随已定守卫。分段时按 P-92 的寿命结果使用帧或单个片段内槽；来源追踪记录缓存消费者。
- **条件与开关** 按 `-loads=1`、`-selects=1` 的局部计划发射。未设置 `F54_PROVENANCE` 时无来源旁信息。
- **例子** r60 `grhsim_LogPerfEndpoint_tu98.cpp`，无符号 8 位选择数据槽 `f54_storage_0[12259]` 和 `f54_storage_0[12260]`，选择条件为 `f54_storage_0[3]`。摘录 `const auto f54_load_365929 = f54_storage_0[12259];`、`const bool f54_condition_5 = (f54_storage_0[3] != 0);`、`f54_l_1171274 = static_cast<std::uint8_t>((f54_condition_5 ? f54_load_485978 : f54_load_365929));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`Lowering::value`、`Lowering::predicate`、`buildShape` 的 `emitCache`、`lowerWrites`。
- **是否固定与归属** 固定消费前置的缓存与别名安排，沿已定作用域发射，无图运算复制、画像或独立的分区取舍。
- **状态**　已实现。

### E-81 · 将事件门检测器列表发射为逻辑或

- **图结构与生成的 C++** 已定的超节点门引用各 `edgeDetect` 的 Event 结果，逐一与零比较并用 `||` 相连。门为空时结果为 `true`。后续按既定调度计划把门值用于活动字筛选。
- **条件与开关** 以 Schedule 的检测器列表为准，无独立开关。
- **例子** F54 R54 `regression-final/traces/event-staged/event/1/model/grhsim_top_tu0.cpp`，两个 1 位边沿脉冲存于 `f54_storage_0[51]` 和 `f54_storage_0[52]`。活动字筛选表达式的一项是 `(((f54_storage_0[51] != 0) || (f54_storage_0[52] != 0)) ? 0x8000000000000ULL : 0ULL)`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`gate`、`buildShape`。
- **是否固定与归属** 固定写出已定事件门，保持 P1–P2，无图运算复制、画像或分区取舍。
- **状态**　已实现。

### P-45 · 串接值采用元素表示

- **动作** 将可分道的宽位串改为等位宽的扁平叶数组表示。沿 `assign` 和 `concat` 的所有用户递归推导共同叶宽，后续相应操作可以直接传递元素。
- **依据、条件与约束** 仅 Logic，原值宽度 >64，有定义及用户，排除外部端口、输出和 inout，定义仅限 `assign` 或 `concat`。`assign` 的源宽和用户结果宽不变，用户只能是这两类，叶宽须一致且整除原宽。已有数组返回其叶宽。固定点封装内部不参与推导。无分图指导模型输入，保持原操作数位序和跨边界含义（F54 P1、P2）。
- **是否固定与归属** 取舍，待迁往分图。无图运算复制，改变复制、打包和解包的数量。实际执行量取决于用户、分区与活动次数，且同时改变存储和边界形态。
- **开关与默认** 无，满足条件即用元素表示。
- **例子** `t : UInt<128> = concat(high:UInt<64>, low:UInt<64>)`，唯一用户 `a : UInt<64>[2] = assign(t)`。原 `t` 是 `unsigned _BitInt(128)`，改为 `std::array<std::uint64_t, 2>`，叶 0 传 `low`、叶 1 传 `high`，后续 `assign` 可直接用元素。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `ElementPlanner::run`、`ElementPlanner::width`、`storageType`、`Lowering::assembly`。
- **状态**　待迁移 → 分图。

### S-31 · 已知范围的地址折叠与检查省略

- **匹配与结果** 将读索引中的范围内常量折叠为常数偏移；对带已在界内标记的动态索引省略检查。有符号状态数组读的边界语义见 E-40。
- **条件** `readConstantIndicesAttr` 的第 i 项须在 `[0, limit)`，`readInBoundsAttr` 的第 i 项为 1 才视为有界；缺属性按动态且未证明处理。每轴按剩余维大小加权，权重 1 省去乘法。
- **是否固定与归属** 固定规则式取舍，待迁往化简。移除运算，不复制，与画像、活动率、分区无关，选择已知等价的简式。
- **开关与默认** 无，依据图上已有属性。
- **例子** `sliceArray(a:UInt<8>[4][8], i:UInt<2>, j=3)`，`i` 标有界。从检查 `i < 4 && j < 8` 后取 `a[i*8+j]`，到直接取 `a[static_cast<std::size_t>(i)*8+3]`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `appendReadIndexes`、`readAddress`。
- **状态**　待迁移 → 化简。

### S-32 · 从移位量位宽证明不会越界

- **匹配与结果** 动态移位或动态切片的移位量最大值一定小于运算宽度时，从守卫和越界结果改为直接移位。
- **条件** `shiftWidth < 32 && (1ULL << shiftWidth) <= width`；左移 `width=max(源宽, 结果宽)`，逻辑右移、算术右移、动态切片用源宽。
- **是否固定与归属** 固定规则式取舍，待迁往化简。省比较和分支，无复制，无画像、活动率、分区依赖，在等价形态中选择。
- **开关与默认** 无。
- **例子** `r:UInt<32> = lShr(x:UInt<32>, s:UInt<5>)`，从 `s < 32 ? x >> s : 0` 到 `x >> static_cast<unsigned>(s)`。若 `s:UInt<6>` 则保留越界检查。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **状态**　待迁移 → 化简。

### S-33 · 折掉无重叠静态切片

- **匹配与结果** 对完全越出源宽的静态切片返回零。
- **条件** `sliceStart >= 源宽` 或 `sliceStart <= -结果宽`。
- **是否固定与归属** 固定规则式取舍，待迁往化简。只删运算，无复制，无画像、活动率、分区依赖，选择按位等价的简式。
- **开关与默认** 无。
- **例子** `sliceStatic(x:UInt<8>, sliceStart=8, width=4)` 返回 `0`，`sliceStatic(x:UInt<8>, sliceStart=-4, width=4)` 也返回 `0`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **状态**　待迁移 → 化简。

### S-34 · 消去同叶宽的扁平数组转换

- **匹配与结果** 源和目标形状不同但位宽及叶宽相同的数组赋值，直接转发扁平叶数组，无需复制位段。
- **条件** 源和目标均有形状，且总宽和叶宽分别相等。
- **是否固定与归属** 固定规则式取舍，待迁往化简。只删搬运运算，无复制。条件中的存储形状可能由分图选出，此时可在分图后局部调用同一化简规则。适用后收益不依赖负载画像、活动率或分区。
- **开关与默认** 无。
- **例子** `assign(x:UInt<8>[2][2]) -> UInt<8>[4]`，从通用位段转换变为直接转发同一个 `std::array<std::uint8_t, 4>`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **状态**　待迁移 → 化简。

### P-46 · 数组读整行展开或借用

- **动作** 单叶直接装载；短行展开逐元素构造；长行先借用源数组的连续指针，越界选择静态全零行，消费方需要实际数组时才拷贝。
- **依据、条件与约束** 行叶数 `type.width / type.leafWidth()` 大于 `inlineReadLanes=16` 借用。借用指针的生命周期受具体发射位置限制，发布和跨分段时由 `Lowering::publish` 复制所需的行，且必须保持 F54 P1、P2 和 P4。
- **是否固定与归属** 取舍，待迁往分图。改变叶装载和物化位置。局部槽中的长行在发布时复制，持久发布可先和借用源比较再复制。收益受分区及活动率影响。
- **开关与默认** 无。
- **例子** `row = sliceArray(a:UInt<8>[4][17], i:UInt<3>)`，选 `i < 4 ? a.data() + i*17 : zero.data()`。尾维 16 时发射 `std::array<std::uint8_t,16>{a[i*16], a[i*16+1], …, a[i*16+15]}`，越界为同型零数组。ROB r56 `grhsim_Rob_tu210.cpp` 摘录长行借用 `const auto* next = f54_l_1017058.data() + (0);`，`std::copy(next, next + f54_l_6609158.size(), f54_l_6609158.begin());`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::arrayRead`、`Lowering::publish`。
- **状态**　待迁移 → 分图。

### P-47 · 元素投影展开或调用位段复制

- **动作** 在元素形态的赋值、静态切片、数组状态读的打包中，在逐叶装载、移位、遮罩和拼接，与零初始化临时量加 `f54_runtime::copyBits` 之间选择。拼接单个数组操作数到位串时也有展开分支。
- **依据、条件与约束** 两端须是 Logic、叶宽均 ≤131072、结果叶数 ≤16、源覆盖叶数 `(from % sourceLeaf + count + sourceLeaf - 1) / sourceLeaf <= 16`。拼接中的数组操作数分支检查结果为原生位串、源叶数 ≤16、源叶宽 ≤131072。复制按叶和最多 64 位的小块操作，保持 LSB 起算的位序。
- **是否固定与归属** 取舍，待迁往分图。选择显式生成运算还是运行时循环，影响生成体量和动态开销，收益受执行频率及分区影响，无源图运算复制。
- **开关与默认** 无。
- **例子** `sliceStatic(a:UInt<8>[4], low=4, width=16)` 的区段从 `a[0] >> 4` 的低 4 位、`a[1]` 全 8 位和 `a[2]` 低 4 位拼成；覆盖 17 个叶时用 `f54_runtime::copyBits(dst, dstLeafWidth, 0, a, 8, 4, width)`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `inlineProjection`、`projectNative`、`Lowering::pure`、`Lowering::assembly`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`、`getWord`、`putWord`。
- **状态**　待迁移 → 分图。

### P-48 · 位串拼接的平铺、字内汇聚与配对树

- **动作** 从按低位到高位的全宽移位或运算，选择先形成相邻配对树，或先汇聚成 64 位字再移入原生宽结果。
- **依据、条件与约束** 结果是原生位串且宽度 >4096、所有输入均为位串时优先用配对树，每级以相邻高低操作数宽和为中间宽，奇数尾项直接晋级。其他原生位串结果宽度 >64、操作数 ≥64 个、均为 ≤64 位的位串时，按低位开始累积 64 位字，跨字溢出部分移到下一字。保持操作数从高位到低位的语义。
- **是否固定与归属** 取舍，待迁往分图。重组并可能增加窄运算、中间量，减少全宽操作；依据是静态宽度和元数，执行收益取决于活动率，形态会改变函数体量与分区成本。
- **开关与默认** 无，两阈值直接生效。
- **例子** 拼接 `(a[0],…,a[64])`，每项 64 位，结果 4160 位，先如 `unsigned _BitInt(128) t0 = (static_cast<unsigned _BitInt(128)>(a[0]) << 64) | static_cast<unsigned _BitInt(128)>(a[1]);`。若 65 项都是 2 位，则先把各项累入 64 位的字，依次并入结果的偏移 0、64、128。F54 R54 `regression-final/reference/directed/very-wide/model/grhsim_top_tu0.cpp` 的真实配对以 `f54_l_4:UInt<79199>` 为高部，`f54_storage_0[0]:UInt<64>` 为低部，生成 `const unsigned _BitInt(79263) f54_c_assembly_2_part_0 = (static_cast<unsigned _BitInt(79263)>(f54_l_4) << 64) | static_cast<unsigned _BitInt(79263)>(f54_storage_0[0]);`。同一组产物中的 `regression-final/reference/directed/native-wide-concat/model/grhsim_top_tu0.cpp` 汇聚低 3 位 `f54_storage_2[0]` 和其上的 64 位 `f54_storage_1[0]`，实际写出 `f54_c_assembly_2_word |= static_cast<std::uint64_t>(f54_storage_1[0]) << 3;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`。
- **状态**　待迁移 → 分图。

### P-49 · 重复叶的汇编改为填充

- **动作** `concat` 或 `arrayCreate` 输出选用元素形态时，把同一叶值的多个逐元素赋值改为一次 `.fill`。
- **依据、条件与约束** 操作数非空、各操作数是同一 ValueId，源是未分形的位串，源宽等于目标叶宽且目标叶数等于操作数数目。保持所有叶的值。
- **是否固定与归属** 取舍，待迁往分图。源图不复制，但由多条发射语句改为库填充。效果随叶数组形态、编译和活动率变化，元素表示本身由分图形态决定。
- **开关与默认** 无。
- **例子** `arrayCreate(x:UInt<8>, x, x, x) -> UInt<8>[4]` 从 `bits[0]=x; bits[1]=x; bits[2]=x; bits[3]=x;` 合成 `bits.fill(x);`。ROB r56 `grhsim_Rob_tu65.cpp` 摘录 `f54_c_assembly_5312858.fill(f54_load_4973635);`，目标是 352 项的 `std::array<std::uint64_t, 352>`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`。
- **状态**　待迁移 → 分图。

### P-50 · 大参数系统任务改用描述符表

- **动作** 将逐实参发出的 `arg` 初始值列表替换为静态来源表、运行时池基址和调用方提供的描述符缓冲区。
- **依据、条件与约束** 任务数据操作数数量加上可选字面格式的存在位达到 128 时，用表。每行记录基址序号、槽号、宽度、符号、装载函数。词法识别 `f54_storage_…[n]` 并按池去重，其他标量用自身地址和索引 0。延迟任务从收敛后的输出作用域取数据（F54 P5）。
- **是否固定与归属** 取舍，待迁往分图。运行时可能增加间接装载，无图运算复制，收益依赖任务次数和可共享存储的分区，静态阈值选择参数形态。
- **开关与默认** 无。
- **例子** `$write(fmt, x0, …, x126)`，格式为字面量且有 127 个 `UInt<8>` 值，得到 `ArgumentSource task_sources[]` 与 `Argument task_values[128]`，随后 `collectArguments(task_values, task_bases, task_sources, 128)`。只有 126 个同型值时以多个 `arg(x_i, 8, false)` 组成初始值列表。r60 `grhsim_LogPerfEndpoint_tu242.cpp` 摘录 `f54_runtime::collectArguments(task_values, task_bases, task_sources, 2001);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemTask`、`Lowering::taskArgumentTable`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `collectArguments`、`loadBitArgument`、`loadStringArgument`、`loadRealArgument`。
- **状态**　待迁移 → 分图。

### P-51 · 数组常量的零初始化、填充与列举

- **动作** 数组常量全零时用值初始化；所有叶相同且非零时用立即调用的 lambda 填充；其余低叶向高叶逐项列举。
- **依据、条件与约束** 把已定宽常量逐叶切分比较，保持每个叶的位模式。无画像输入。
- **是否固定与归属** 取舍，待迁往分图。选择生成形态并可能引入临时数组和运行时填充。没有图运算复制，实际开销取决于存储在何处及其执行频率。
- **开关与默认** 无。
- **例子** `constant(UInt<8>[4], 32'h03030303)` 产生 `[] { std::array<std::uint8_t, 4> data; data.fill(static_cast<std::uint8_t>(((0x3ULL) & 0xffULL))); return data; }()`，若位模式为 `32'h04030201` 则列出叶 1、2、3、4。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `literal(std::string_view, const LogicalType&)`。
- **状态**　待迁移 → 分图。

### E-31 · 存储和端口类型

- **图结构与生成的 C++** 已定宽、符号和数组形状的值映射到 C++ 类型。内部窄 Logic 按 8、16、32、64 位取最小无符号整数类型，算术中间量至少 32 位。原生宽值按精确宽度用 `unsigned _BitInt(N)`，超过 `nativeWidthLimit=131072` 用 `f54_types::LargeBits`，即关闭表达式模板的 Boost `cpp_int`。私有数组扁平为 `std::array<叶类型, 叶数>`。公开数组保留嵌套形状，公开无符号 1 位为 `bool`，公开窄有符号用对应 `std::intN_t`，公开原生宽值向上对齐到 64 位的倍数。Real 为 `double`，String 为 `std::string`。
- **条件与开关** 已定类型和形状，无独立开关。四态 Logic 拒绝发射。
- **是否固定与归属** 固定发射。位宽分界是 C++ 类型对应关系，无图运算增加、复制、画像、活动率或分区选择。元素表示的选择另见 P-45。
- **例子** LogPerfEndpoint 的私有局部 `UInt<65>` 使用精确宽度，公开宽值向上对齐。以下公开片段对应 128 位宿主类型。
  - r60 `grhsim_LogPerfEndpoint_tu51.cpp` 摘录 `unsigned _BitInt(65) f54_l_438222{};`
  - r60 `grhsim_LogPerfEndpoint.hpp` 摘录 `unsigned _BitInt(128) perfCnt_bore_1640{};`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `uintType`、`portableScalarType`、`publicType`、`privateType`、`requireTwoState`。
- **状态** 已实现。

### E-32 · 常量、位宽清理与标量赋值

- **图结构与生成的 C++** 窄常量写成十六进制 `ULL`；原生宽常量按非零 64 位段移位合并，零常量直接转换为目标类型；超宽常量用十六进制字符串构造 `LargeBits`。字符串使用显式字节长度的 `std::string_view`，可见字符和反斜杠、引号转义，其他字节用三位八进制转义；Real 字面量经 `from_chars` 通过后保留原拼写。标量赋值直接传递，Logic 从有符号窄源加宽时先按源宽解释符号；结果窄于 64 位时按位宽掩码再转换，原生 ≥64 位靠转换，超宽用 `modulo`。
- **条件与开关** `'1` 填满目标宽度，其他二态投影用 `SVInt::resize` 后 `flattenUnknowns`，独立的 X/Z/? 等按零。超宽双向转换每 64 位为一段，`signedBits` 按最高位减 `1 << width`。`signedValue` 的 1 位有符号例外用 `-static_cast<int>(x)`。无开关。
- **是否固定与归属** 固定发射。把已知语义和位宽写成对应宿主表达式，没有额外图运算、复制、负载画像、活动率、分区或形态决定。数组常量变体见 P-51。
- **例子** 1 位状态的常量初始值零，在 F54 R54 `regression-final/hdlbits/event-staged/106/model/grhsim_top_module_tu0.cpp` 为 `f54_state_0[0] = static_cast<std::uint8_t>(((0x0ULL) & 0x1ULL));`。r60 `grhsim_LogPerfEndpoint_tu51.cpp` 的标量赋值为 `f54_l_56577 = static_cast<std::uint64_t>(f54_state_0[7229]);`，数据操作数为 `f54_state_0[7229]`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `hexWord`、`quoteCpp`、`stringView`、`literal`、`parseBits`、`mask`、`clean`、`signedValue`、`logicValue`、`Lowering::pure`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `modulo`、`signedBits`、`fromNative`、`toNative`。
- **状态** 已实现。

### E-33 · 加减乘与逐位运算

- **图结构与生成的 C++** 二元 `add/sub/mul/bitAnd/bitOr/bitXor/bitXnor` 对应 `+ - * & | ^ ~(a^b)`，`bitNot` 对应 `~a`。Logic 二元操作取操作数宽度与结果宽度的最大值，两个输入都标有符号才先按符号扩展到此宽度，再转成同宽无符号算术，避免依赖 C++ 有符号溢出。非 Logic 二元直接发射 C++ 运算符。
- **条件与开关** 二态 Logic，超宽计算后按目标宽清理或缩回原生；无开关。
- **是否固定与归属** 固定发射。运算符与宽度由已有模式确定，无图运算增加或复制，与画像、活动率和分区无关。
- **例子** `f54_l_438225 = add(f54_l_438222:UInt<65>, f54_l_438224:UInt<65>)`。r60 `grhsim_LogPerfEndpoint_tu51.cpp` 摘录 `f54_l_438225 = static_cast<unsigned _BitInt(65)>((static_cast<unsigned _BitInt(65)>(f54_l_438222) + static_cast<unsigned _BitInt(65)>(f54_l_438224)));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`logicValue`。
- **状态** 已实现。

### E-34 · 除法和取余护零

- **图结构与生成的 C++** Logic 的 `div/mod(lhs, rhs)` 映射为 `rhs == 0 ? 0 : lhs / rhs` 或 `%`，以两个输入与结果的最大宽度计算。双方均有符号时额外加 1 位且保留有符号，覆盖最小数除以 -1 的情况。非 Logic 二元使用直接的 C++ 运算。
- **条件与开关** 二态 Logic 的除零结果固定为零，无开关。
- **是否固定与归属** 固定发射。比较和守卫是该语义的宿主实现，未增加或复制图运算。无画像、活动率、分区和结构选择。
- **例子** `div(f54_storage_1[28744]:UInt<64>, f54_load_289253:UInt<64>)`。r60 `grhsim_LogPerfEndpoint_tu87.cpp` 摘录 `f54_l_948430 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(f54_load_289253) == 0 ? 0 : (static_cast<std::uint64_t>(f54_storage_1[28744]) / static_cast<std::uint64_t>(f54_load_289253))));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`logicValue`。
- **状态** 已实现。

### E-35 · 二态关系比较

- **图结构与生成的 C++** `eq/caseEq/wildcardEq`、`ne/caseNe/wildcardNe` 各对应 `==`、`!=`，`lt/le/gt/ge` 直接发出其关系运算符。Logic 比较宽度由两个操作数决定，两者都有符号才比较有符号，比较的输出宽度不参与扩宽。
- **条件与开关** 二态 Logic，公开或内部存储的操作数使用同一解释规则；无开关。
- **是否固定与归属** 固定发射。无图运算增加或复制，无画像、活动率、分区或布局选择。
- **例子** `ge(f54_storage_2[2011]:SInt<11>, f54_load_4872954:SInt<11>)`。ROB r56 `grhsim_Rob_tu117.cpp` 摘录 `auto next = static_cast<std::uint8_t>((static_cast<signed _BitInt(11)>(static_cast<signed _BitInt(11)>(f54_storage_2[2011])) >= static_cast<signed _BitInt(11)>(static_cast<signed _BitInt(11)>(f54_load_4872954))));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`logicValue`、`signedValue`。
- **状态** 已实现。

### E-36 · 逻辑运算和归约

- **图结构与生成的 C++** `logicNot(a)` 用 `!a`，`logicAnd/Or(a,b)` 对已存操作数用 `(a != 0) &&/|| (b != 0)`。AND/NAND 归约对应与全 1 掩码的相等/不等，OR/NOR 测非零或取反，数组 OR/NOR 借 `f54_runtime::any`。XOR/XNOR 对工作值按 `shift=1,2,4,…<源宽` 做 `bits ^= bits >> shift`，取最低位，XNOR 再反相。
- **条件与开关** 宽度来自唯一归约操作数，或逻辑运算的两项；无开关。
- **是否固定与归属** 固定发射。未移动或复制图运算。逻辑短路仅作用于已可读值，归约落实固定语义，无画像、活动率、分区或形态选择。
- **例子** `reduceXor(f54_storage_0[0]:UInt<8>)`。F54 R54 `regression-final/hdlbits/event-staged/038/model/grhsim_top_module_tu0.cpp` 摘录 `auto bits = f54_storage_0[0];`、`for (unsigned shift = 1; shift < 8; shift *= 2) bits ^= bits >> shift;` 和 `const auto& next = static_cast<std::uint8_t>((bits & 1u));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `any`。
- **状态** 已实现。

### E-37 · 动态移位与切片的界外语义

- **图结构与生成的 C++** `shl/lShr/aShr/sliceDynamic(x,s)` 把第二操作数缩为 `unsigned` 作为 C++ 位移量，使用原位移值和运算宽度做 `<` 比较。越界左移、逻辑右移和切片返回零。有符号算术右移按源符号返回结果宽度全 1 或 0。
- **条件与开关** 运算宽度左移取源宽与结果宽较大者，右移和切片取源宽；超宽通过 `LargeBits` 转换，能静态证明的守卫省略另见 S-32。无开关。
- **是否固定与归属** 固定发射。检查属于已定运算的语义，无新增或复制图运算、负载画像、活动率或分区选择。
- **例子** `shl(f54_l_5307041, f54_load_1176430) -> UInt<9>`，`f54_load_1176430` 是移位量。ROB r56 `grhsim_Rob_tu221.cpp` 摘录 `f54_load_1176430 < 9 ? static_cast<std::uint16_t>((((static_cast<std::uint32_t>(f54_l_5307041) << static_cast<unsigned>(f54_load_1176430))) & 0x1ffULL)) : 0`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`logicValue`、`signedValue`。
- **状态** 已实现。

### E-38 · 静态切片

- **图结构与生成的 C++** `sliceStatic(x, sliceStart)` 对位串的非负起点右移，负起点左移补低位零。带数组元素表示时按源起点 `max(0, sliceStart)`、目标起点 `max(0, -sliceStart)` 和交集位宽投影；具体投影形态由 P-47 的规则决定。
- **条件与开关** 结果由目标宽裁剪。完全越界的折叠见 S-33。无开关。
- **是否固定与归属** 固定发射。切片偏移和零填充由已有操作数决定，无新增或复制图运算，收益无画像、活动率、分区选择。
- **例子** `sliceStatic(f54_l_1026347:UInt<65>, sliceStart=0, width=64)`。r60 `grhsim_LogPerfEndpoint_tu241.cpp` 摘录 `f54_l_1026348 = static_cast<std::uint64_t>((f54_l_1026347 >> 0));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`projectNative`。
- **状态** 已实现。

### E-39 · 多路选择和已有局部表达式

- **图结构与生成的 C++** `mux(c,t,f)` 发出 `predicate(c) ? t : f`。已定的 `LocalSelect` 标记映射到 `And/Or/AndNot/OrNot/Condition/NotCondition` 对应的 `&`、`|`、取反测试和直接条件。对 `LocalPlan` 的 replacement、常量、位段投影、数组行投影，直接读取选定的源值、区间或索引。投影支持 `concat` 的单段、`bitNot`、`bitAnd/Or/Xor/Xnor`、`mux`。
- **条件与开关** 各形式由已有局部计划明确给出，直接 mux 需要条件和两个数据操作数；无发射开关。
- **是否固定与归属** 固定发射。无新增或复制图运算，活动率和分区相关的选择已由局部计划做出。
- **例子** `mux(c=f54_storage_0[3], t=f54_storage_1[34760], f=f54_storage_1[3135])`。r60 `grhsim_LogPerfEndpoint_tu192.cpp` 摘录 `f54_l_386240 = static_cast<std::uint64_t>(((f54_storage_0[3] != 0) ? f54_storage_1[34760] : f54_storage_1[3135]));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`Lowering::predicate`、`Lowering::projectedRead`。
- **状态** 已实现。

### E-40 · 数组读和状态读的扁平索引

- **图结构与生成的 C++** `sliceArray(array, i0,…)`、数组状态读以各轴索引乘后续维乘积后相加，读取扁平数组。标量寄存器/锁存器读和无索引整数组读直接读取状态成员。数组状态读的已声明有符号索引宽度 1–63 时，检查上限 `min(维长, 1LL<<(宽-1))`，无符号存储中的负索引因此失败。单叶越界返回 0 或宽类型值初始化，整行越界按行形态返回零。
- **条件与开关** 使用操作数对应的维长，常量或已知界内时适用 S-31，行形态见 P-46，投影见 P-47。无开关。
- **是否固定与归属** 固定发射。访问重排和折叠由既有标记决定，该地址语义无图运算增加或复制，无画像、活动率、分区或结构选择。
- **例子** `registerReadArrayPort(i=f54_load_4873008, j=1)` 读取 `f54_state_15[0]`，维长 352 和 8。ROB r56 `grhsim_Rob_tu221.cpp` 摘录 `f54_l_5307004 = static_cast<std::uint8_t>(((f54_load_4873008 < 352) ? f54_state_15[0][static_cast<std::size_t>(f54_load_4873008) * 8 + 1] : 0));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`Lowering::arrayRead`、`Lowering::projectedRead`、`appendReadIndexes`、`readAddress`、`readOrZero`、`cellAt`。
- **状态** 已实现。

### E-41 · 位串拼接和位段复制

- **图结构与生成的 C++** 已定平铺 `concat(msb,…,lsb)` 从零累加器开始，反向遍历操作数，先转成目标无符号宽度，再左移此前低位宽度并 OR。元素形态的同叶宽对齐项直接写槽或 `std::copy`，其他位段在选定后用 `copyBits`。其 7 个参数为目标、目标叶宽、目标起点、源、源叶宽、源起点、位数。每次最多 64 位装入单字并 OR 入目标，数组宽度参数为叶宽。
- **条件与开关** 平铺形态的阈值和元素投影选择见 P-47、P-48，实际复制要求调用侧提供已清零的目标区间。无独立开关。
- **是否固定与归属** 固定发射。只落实已选汇编结构及定位，无新增或复制图运算，无画像、活动率或分区判断。
- **例子** `concat(f54_storage_0[12259]:UInt<1>, f54_l_56577:UInt<64>)`。r60 `grhsim_LogPerfEndpoint_tu51.cpp` 摘录 `f54_c_assembly_160055 |= static_cast<unsigned _BitInt(65)>(f54_l_56577) << 0;` 和 `f54_c_assembly_160055 |= static_cast<unsigned _BitInt(65)>(f54_storage_0[12259]) << 64;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`、`getWord`、`putWord`、`wordMask`。
- **状态** 已实现。

### E-42 · 重复位串构造

- **图结构与生成的 C++** `replicate(x, rep)` 从零累加器起，循环 `i < rep`，把转换到累加器宽度的 `x` 移到第 `i*源宽` 位后 OR，最后发布给结果。
- **条件与开关** `rep` 为操作属性，算术累加器宽度由结果给出；无开关。
- **是否固定与归属** 固定发射。循环反映显式重复语义，未复制或新增源图运算，无画像、活动率、分区或结构选择。
- **例子** `replicate(f54_storage_0[19405]:UInt<1>, rep=10)`。ROB r56 `grhsim_Rob_tu64.cpp` 摘录 `for (unsigned i = 0; i < 10; ++i) bits |= static_cast<std::uint32_t>(f54_storage_0[19405]) << (i * 1);`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **状态** 已实现。

### E-43 · 数组构造和带条件的组合更新

- **图结构与生成的 C++** `arrayCreate(v0,…)` 从零数组开始，标量按 operand 号写槽，子数组按从低到高的累计宽度定位后 `std::copy`。`combArrayUpdate(base, (enable,indices...,data),…)` 从 `base` 初始化累加器，再依次对每条更新比较使能和各轴索引，标量写一个槽，子数组复制到目标段。
- **条件与开关** `CombArrayUpdateView` 提供每条更新的实际操作数和顺序，扁平行偏移乘更新子数组叶数。重复叶填充见 P-49；无其他开关。
- **是否固定与归属** 固定发射。保留已定更新顺序与守卫，无新增或复制图运算，无负载画像、活动率、分区或形态选择。
- **例子** `combArrayUpdate(base=f54_l_1016776, enable=f54_storage_0[4114], index=f54_load_4611079, data=f54_storage_0[876])`。ROB r56 `grhsim_Rob_tu102.cpp` 摘录 `std::array<std::uint8_t, 352> f54_c_assembly_5813114 = f54_l_1016776;`、`if ((f54_storage_0[4114] != 0) && true && (f54_load_4611079 < 352)) {` 和 `f54_c_assembly_5813114[(0 * 352 + static_cast<std::size_t>(f54_load_4611079))] = f54_storage_0[876];`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`、`address`。
- **状态** 已实现。

### E-44 · 边沿检测与历史更新

- **图结构与生成的 C++** `edgeDetect(signal)` 从输入是否非零得 `current`，上升沿用 `!history && current`，下降沿用 `history && !current`，其他沿用 `history != current`。先发布脉冲，再存当前电平到该操作的历史字段。
- **条件与开关** 历史字段按 `prevInit` 解析成 1 位后二态初始化。无开关。
- **是否固定与归属** 固定发射。按已有边沿类型与历史身份原样生成，无图运算增加或复制，无负载画像、活动率、分区或结构选择。
- **例子** `edgeDetect(f54_storage_0[0], edge=posedge)`。r60 `grhsim_LogPerfEndpoint_tu18.cpp` 摘录 `const bool current = (f54_storage_0[0] != 0);`，`f54_storage_0[16474] = static_cast<std::uint8_t>(((!f54_edge_history_1546030 && current) & 0x1ULL));`，`f54_edge_history_1546030 = current;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::make`、`edgeHistory`、`makeOperation`。
- **状态** 已实现。

### E-45 · 系统函数的值与求值内采样

- **图结构与生成的 C++** `$clog2(x)` 将非零工作值减 1，再右移到零并计次。`$countones/$onehot/$onehot0(x)` 循环 `bits &= bits - 1`，分别发布计数、`count == 1`、`count <= 1`。`$isunknown(x)` 映射为二态常量零，`$bits(x)` 映射为宽度，`$signed/$unsigned(x)` 转发位模式。`$time/$realtime()` 使用求值计数，后者转换为 `double`。`$random/$urandom()` 使用运行时状态的异或移位随机数。`$fopen(path[,mode])` 使用 `Runtime::open`。`effect == "sample"` 时比较该操作的 epoch 和求值计数，计数不同时先更新 epoch 再执行并发布。
- **条件与开关** 函数名发射时去掉前导 `$`，其余未列支持项抛出错误。被图标记为采样的函数在每次输入阶段置所在超节点活动位，采样结果保留在持久槽，epoch 初始化为 0。`nextRandom` 的移位依次为 13、7、17，`Runtime::reset` 重置为种子 `0x9e3779b97f4a7c15`。无独立开关。
- **是否固定与归属** 固定发射。guard 来自该函数的采样语义，不复制或新增图运算，无画像、活动率、分区选择。
- **例子** `$fopen(path=f54_storage_1[0], mode=f54_storage_1[1])`。F54 R54 `regression-final/runtime/model/grhsim_top_tu0.cpp` 摘录 `auto next = static_cast<std::uint32_t>(((runtime_.open(f54_storage_1[0], f54_storage_1[1])) & 0xffffffffULL));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemFunction`、`sampleEpoch`、`makeOperation`、`buildShape`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `nextRandom`、`Runtime::random`、`Runtime::evaluationCount`。
- **状态** 已实现。

### E-46 · 系统任务的使能、一次性与再武装

- **图结构与生成的 C++** 系统任务的 operand 0 为事件，operand 1 为调用使能，余项为任务数据。任务发生在外层调度已准许后，用 `if (enable != 0)` 守卫。在初始过程用额外实例标记保证单次，成立时先置标记；其他带事件门的任务执行后设自身活动位，以保留 F54 P5。短参数列表的逻辑、字符串、实数各用对应的 `arg` 描述符，位值描述符借用地址并带位宽和符号。
- **条件与开关** 支持 `display/write/strobe/monitor/fdisplay/fwrite/fstrobe/fmonitor/info/warning/error/fatal/finish/stop/fclose/monitoroff/monitoron`。拒绝 `procKind == "final"` 和其他名称。描述符数组的选择见 P-50。再武装按骨架活动字与续轮配置，采用直接活动字或 `setActive`。
- **是否固定与归属** 固定发射。按事件属性和过程类型实现执行次数，无图运算增加或复制、画像、活动率或分区判断；活动字实现的取舍由骨架条目负责。
- **例子** `systemTask(fire, enable=f54_storage_0[12308], format=f54_storage_9[71], data=f54_storage_1[0]:UInt<64>)` 属于活动节点 70848。r60 `grhsim_LogPerfEndpoint_tu243.cpp` 摘录 `if ((f54_storage_0[12308] != 0)) {`，`runtime_.task("write", {f54_runtime::arg(f54_storage_9[71]), f54_runtime::arg(f54_storage_1[0], 64, false)});`，`setActive(70848);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemTask`、`Lowering::rearm`、`displayArgument`、`initialSite`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `arg`。
- **状态** 已实现。

### E-47 · 延迟显示和监视器的收敛后读取

- **图结构与生成的 C++** `$strobe/$fstrobe` 在有效调用时向本次求值队列追加捕获 `this` 的回调。`$monitor/$fmonitor` 安装或替换持续监视回调。回调按 Output 作用域读取参数。每次 `beginEval` 增计数并清理队列；收敛后 `endEval` 先执行监视器，再按入队顺序执行 strobe。监视器以各参数渲染值的长度和文本构造快照，Real 采用其 64 位位模式；仅启用且待首次刷新或快照变化时显示，随后保存快照。`monitoroff` 清启用位，`monitoron` 同时启用并标为待刷新。
- **条件与开关** 任务名确定调度语义，格式值及数据到回调执行时才读取。无独立开关。
- **是否固定与归属** 固定发射。按已有任务语义确定延迟与顺序，无图运算增加或复制。输出是否发生取决于实参值，不以画像、活动率或分区做决定。
- **例子** `$strobe` 的使能为 `f54_storage_0[3]`，格式为 `f54_storage_1[2]`，数据是收敛后的 `f54_storage_0[12]:UInt<8>`。F54 R54 `regression-final/reference/directed/schedule/model/grhsim_top_tu0.cpp` 摘录 `runtime_.strobe([this] {`，`runtime_.task("strobe", {f54_runtime::arg(f54_storage_1[2]), f54_runtime::arg(f54_storage_0[12], 8, false)});`，`});`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemTask`、`buildShape`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `Runtime::beginEval`、`Runtime::endEval`、`Runtime::monitor`、`Runtime::strobe`、`Runtime::showMonitorArguments`、`Runtime::taskArguments`。
- **状态** 已实现。

### E-48 · 系统任务的格式与宿主输出

- **图结构与生成的 C++** `Runtime::task` 将初始化列表转为 span。首字符串为格式，`%%` 写百分号，`%m` 写作用域，二/八/十六进制、字符、字符串、实数按格式和符号渲染，字段宽度和精度上限 1048576，实数默认精度 6。位值仅在有符号十进制时取符号。除 `write/fwrite` 外显示结果后附新行。日志前置 `[级别]`，`info` 默认标准输出，其余日志默认标准错误。`finish/stop/fatal` 以数值首参或默认状态码退出。
- **条件与开关** 文件任务读取描述符首参。无 mode 的 `open` 用写模式，从 4 起分配单比特描述符；指定 mode 的单文件描述符从 `0x80000003` 起分配。`write/close` 可用精确单文件或多文件位掩码，标准输出和错误输出的低位分别是 1 和 2。无独立开关。
- **是否固定与归属** 固定发射。以任务名和参数解释宿主行为，无新增或复制图运算，未借画像、活动率、分区或形态选择。
- **例子** 用格式 `"%04h"`、数据 `UInt<8>(0x2a)` 调用 `$display` 产生 `002a` 和换行。r60 `grhsim_LogPerfEndpoint_runtime.cpp` 的发射片段为 `if (name != "write" && name != "fwrite") text.push_back('\n');` 和 `write(descriptor, text);`。
- **代码位置** `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `format`、`fieldNumber`、`takeField`、`renderArgument`、`detail::renderBits`、`Runtime::taskArguments`、`Runtime::open`、`Runtime::write`、`Runtime::close`、`Runtime::closeFiles`。
- **状态** 已实现。

### E-49 · DPI 标量导入与结果发布

- **图结构与生成的 C++** 从 `targetImportSymbol` 定位导入，以 `argsDirection/argsWidth/argsSigned/argsType` 生成 `extern "C"` 声明和调用。图上前两项为事件和调用使能，输入操作数在 inout 操作数之前，结果顺序是可选返回值、output、inout。标量 input 传值，output/inout 传指向已声明局部的指针。单比特 Logic 用 `std::uint8_t`，其余用适合位宽、符号的宿主类型；shortreal 用 `float`；字符串输入用 `.c_str()`，字符串 output/inout 的空指针映射到空串。有返回值先发布返回值，再发布 output 和 inout。
- **条件与开关** 运行时调用由使能守卫，initial 额外用一次性标记，事件调用再武装。未声明类型向量时使用 Logic。为固定 difftest 桥接兼容，`v_difftest_*`、`difftest_ram_read/write`、`sd_setaddr/sd_read` 用无符号标量宿主签名。不支持宽度 >64 的 Logic 返回值。无独立开关。
- **是否固定与归属** 固定发射。签名由来源原型和现有宿主 ABI 决定，无图运算增加或复制、画像、活动率或分区选择；发布遵守 F54 P1、P2、P5。
- **例子** `dpiCall(target=sd_read, fire, enable=f54_storage_0[3])`，单个 32 位 output，宿主输出参数没有输入操作数。F54 R05 `difftest/model/grhsim_SimTop_tu3.cpp` 摘录 `std::uint32_t arg_0{};`，`::sd_read(&arg_0);`，`auto next = static_cast<std::uint32_t>(((arg_0) & 0xffffffffULL));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::dpi`、`portableScalarType`、`Lowering::rearm`、`makeOperation`。
- **状态** 已实现。

### E-50 · DPI 压缩向量传递

- **图结构与生成的 C++** 压缩 DPI `bit` 或 `logic` 参数使用调用方局部 `std::array<Word,(width+31)/32>`。每个字按低位到高位装填，`bit` 的 Word 为 `std::uint32_t`，`logic` 为 `t_vpi_vecval{aval,bval}`。输入或 inout 装填时 bval 写零，输出或 inout 解包 `aval & ~bval` 后发布 held 结果。
- **条件与开关** 非 difftest unsigned-host 的 Logic，`width > 1` 且 `argsType=="bit"`，或 `argsType=="logic" && width>64`。input 的宿主签名为指向 const 的指针，output/inout 可写。无独立开关。
- **是否固定与归属** 固定发射。参数打包是固定 ABI 实现，无新增或复制图运算，画像、活动率和分区不参与。
- **例子** `dpiCall(target=r05_packed_logic, fire, enable=f54_storage_0[178], input=f54_storage_5[0]:UInt<96>, output:UInt<96>)`。F54 R05 `difftest/model/grhsim_SimTop_tu3.cpp` 摘录 `f54_runtime::dpiPack(arg_0, f54_storage_5[0]);`，`::r05_packed_logic(arg_0.data(), arg_1.data());`，`auto next = static_cast<unsigned _BitInt(96)>(f54_runtime::dpiUnpack<unsigned _BitInt(96)>(arg_1));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::dpi`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `dpiPack`、`dpiUnpack`。
- **状态** 已实现。

### E-51 · 存储器文件初始化与状态显示

- **图结构与生成的 C++** 已定状态初始化记录中的 readmem 发出目标指针、元素数、路径、进制、原点 0、开始与闭区间结束。解析按空白切词，跳过单行及块注释，`@address` 更新十六进制地址；二/十六进制数据忽略下划线，对 X/Z/? 按二态零，地址含未知位、溢出、非法格式或 I/O 错误时报错。只写原点、目标元素数及范围共同允许的地址，回到生成代码后裁剪到元素宽度。状态显示用 `dump` 或 `dumpArray` 按原声明名输出十六进制，数组按连续位序读取并省略前导零。
- **条件与开关** 进制 2 或 16，空初始化区间省略调用，`readmem` 的未显式末地址默认 `size_t` 最大值。调用侧启用取决于状态初始化记录，无独立开关。
- **是否固定与归属** 固定发射。执行已定初始化与公开调试接口，无新增或复制图运算，无画像、活动率、分区或形态选择。
- **例子** 4 个起始 80 位元素，从文件 `runtime.hex` 的位置 0–3 加载。F54 R54 `regression-final/runtime/model/grhsim_top_tu0.cpp` 摘录 `f54_runtime::readmem(f54_state_0[0].data(), f54_state_0[0].size(), "runtime.hex", 16, 0, 0, 3);` 和 `f54_runtime::dumpArray(stream, "hex_memory", f54_state_0[0], 80);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `addState`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `readmem`、`ReadmemTokens::next`、`detail::visitReadmem`、`detail::parseReadmem`、`detail::readmemDigit`、`readAddress`、`dump`、`dumpArray`。
- **状态** 已实现。

### E-52 · 写口位段变化检测

- **图结构与生成的 C++** 已定使用位段比较的写口调用 `stateDiffers<Width,DataWidth,MaskWidth>(current,data,dataOffset,mask,maskOffset)`。逐最多 64 位将旧值与数据异或计算差异，可选掩码用 AND，发现有效差异立即返回 true。数组按叶宽定位。读取窄值或非小端走移位，原生宽小端在跳过低位后借用 `memcpy` 装 64 位并遮盖未指定填充位，超宽 Boost 值取其 limbs。
- **条件与开关** `MaskWidth=0` 为无掩码。发射器选择此检测形态的条件由写口条目记录。运行时无独立开关。
- **是否固定与归属** 固定发射。写口判据在已有结构上保证变化位正确，无图运算增加或复制，端序和承载类型决定取字方式，无画像或分区判断。
- **例子** `write(current=f54_state_16[0]:UInt<352>, data=f54_l_6616807:UInt<352>, dataOffset=0)`。ROB r56 `grhsim_Rob_tu294.cpp` 摘录 `if (f54_runtime::stateDiffers<352, 352>(f54_state_16[0], f54_l_6616807, 0)) {`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::write`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `stateDiffers`、`stateWord`、`wordMask`。
- **状态** 已实现。

### P-12 · 边界值活动字内联与表回退

- **动作、依据与约束** 边界值按读者所在活动字收集掩码。少量字保留原位掩码，超限放到同构回退表，按边界原顺序为相同 `(word, mask, backward)` 行分配同一索引。
- **条件** 活动字 64 位，字数 `> 8` 才回退，恰好 8 字内联。哈希每字段前旋转 7 位，哈希碰撞后逐行比较。表内普通行按 `(word, mask)`，带后向目标的整行按 `(word, mask, backward)`。
- **开关与默认** 常量 `inlineActivityWords=8`。`-round-continuation=legacy` 默认，`precise` 会影响 `backward` 字段。
- **例子** 输入值 `x:UInt<1>` 的活跃读者为槽 `0,64,128,192,256,320,384,448,512`，发布者无 Compute 槽。九个字各有位掩码 `1` 且 `backward=0`，分配表行 `r`，用 `activateValue(r, ~std::uint64_t{0})`；另一边界值若读者槽全同就复用 `r`。减去最后一个读者后使用 8 条内联置位。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `buildActivityPlan`、`ActivityPlan::valueChanged`、`ActivityPlan::valueTableChanged`、`addActivity`。
- **是否固定与归属** 取舍。不复制 IR 运算，选择展开的置位还是表扫描。表扫描的执行量随边界变化率以及分区后的读者分布而变，归分图。
- **状态**　待迁移 → 分图。

### P-13 · 状态活动字内联与表回退

- **动作、依据与约束** 状态读者和写者逐字合并。小行直接发射掩码，大行使用连续状态活动表，表每个目标字存 `(word, readers|writers)`。调用时按发布者槽屏蔽写者自身并保留自身读者，精确续轮还可分出后向前缀。
- **条件** 活动字 64 位，状态占 `> 8` 个字进入表。索引区间 `[tableBegin, tableBegin + 2*count)`。同字保留掩码为 `~writerBit | readers`。NBA 的写者槽使用无槽哨兵。
- **开关与默认** 常量 `inlineActivityWords=8`。`-round-continuation=legacy` 默认，`-activity-word-registers=0` 默认。
- **例子** 状态 `q:UInt<1>` 的写者槽 `64` 同时读 `q`，另外读者为 `0,128,192,256,320,384,448,512`。选择 9 字表，状态区间含 18 项，写者字仍保留 bit 0。精确模式下越过调用点的后向前缀包含 `word=0,1`，使用 `activateBackwardState(begin, end, begin+4, 1, 1, keepMask)`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `appendStateWordMasks`、`ActivityPlan::stateMask`、`ActivityPlan::stateChanged`、`addActivity`。
- **是否固定与归属** 取舍。不复制 IR 运算，改变每次发布要执行的活动传播。收益受状态写入活动率和分区后的读写槽分布影响，选择内联或表，归分图。
- **状态**　待迁移 → 分图。

### P-20 · 按后向目标与事件读者精确续轮

- **动作、依据与约束** `precise` 为发布行标记不晚于发布槽的读者位，置位时只有新激活的后向目标使 `changed` 为真。状态被 Event 读、NBA 实际写、或可观察脉冲需保守确认轮时强制续轮。计算边界若为 Event 输入且值源本身不在 Event 锥也触发重采样。传统模式的写通知用 `changed=true`。
- **条件** 同字后向掩码含发布槽位，较前字全掩码，较后字无。可观察判据从 `edgeDetect` 沿 Event 锥传播，跳过非锁存事件操作的 operand 0 和 Event 锥内的非 `edgeDetect` 使用，其他使用、输出、双向端口 `out/oe` 都使脉冲可观察。可观察时边界不再挂单独的 `eventResample` 标记。
- **开关与默认** `-round-continuation=legacy` 默认且由 shape 读选项。`-activity-word-registers=0`、`-dynamic-counts=0` 默认。
- **例子** Compute 槽 10 的变化发布值 `d`，槽 4 和 20 读 `d`，则 `mask=(1<<4)|(1<<20)`、`backward=(1<<4)`。若原活动字低两目标均为 0，执行 `activateBackward(0, mask, backward)` 置两位并续轮。若槽 4 原已活动，则单凭本次通知不续轮。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `observesEventPulses`、`throughSlot`、`wordMasks`、`buildActivityPlan`、`ActivityPlan::markComputeActive`、`ActivityPlan::stateChanged`、`addActivity`、`addPublicApi`。
- **是否固定与归属** 取舍。不复制 IR 运算，改变续轮检测和运行轮数。收益取决于活动率和发布者/读者顺序，约束为活动位不漏、读轮首状态、保留可观察事件脉冲语义，归分图。
- **状态**　待迁移 → 分图。

### P-21 · 活动字的局部寄存器与成员数组选择

- **动作、依据与约束** 发布与当前发布者同一活动字且启用局部活动字时写 `activeWord`，其他字更新 `active_[word]` 或计数入口。后向掩码非零时使用对应 `activateBackward*`。`straight` 在节点内把 `activeWord` 绑定为成员数组引用。
- **条件** `word == publisherWord` 才能选择局部路径。动态计数启用时统一走成员数组计数路径，保持置位尝试和转换次数可见。
- **开关与默认** `-activity-word-registers=0`、`-dynamic-counts=0` 默认。`-round-continuation=legacy` 默认。
- **例子** 槽 5 发布者在字 0。掩码 `1<<7` 无后向位时写 `activeWord |= (1ULL<<7)`；另一读者槽 65 在字 1，写 `active_[1] |= 2ULL`。若开启计数，后一路成为 `countActive(1, 2ULL)`，同字路径也走数组计数。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `ActivityPlan::markActive`、`ActivityPlan::markComputeActive`、`ActivityPlan::stateChanged`、`addActivity`、`addCompute`、`addStraightComputeWord`。
- **是否固定与归属** 取舍。不复制 IR 运算。选择活动字存放及发布形式，收益随发布率和发布者/读者分区而变，归分图。
- **状态**　待迁移 → 分图。

### E-17 · 边界值唤醒实际读者

- **图结构与生成的 C++** 发布边界值时只给既定消费者中实际读取该值的节点置活动位。内联掩码和回退表均按同一读者集合发射，表叶将读者掩码与变化掩码取与。
- **条件** 普通操作数逐项计入。非锁存事件操作的 operand 0 是事件门，排除它。延迟显示参数在 Output 读，Compute 只把剩下的首个操作数计入。触发器不以事件命中给节点置位。
- **开关与默认** 无独立开关。P-12 控制内联与表，P-20 控制后向掩码。
- **例子** `registerWrite(fire, en, d)` 的 `fire`、`en` 为 1 位，`d` 为 8 位。边界 `fire` 只接事件门时给该节点的掩码为 0，`en` 或 `d` 的变化可给它置位。现有 `grhsim_LogPerfEndpoint_tu12.cpp` 的值表路径为 `for (auto i = value_readers_offset(value); i < end; i += 2)`，之后 `active_[value_readers_entry(i)] |= changedMask & static_cast<std::uint64_t>(value_readers_entry(i + 1));`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `activityReads`、`buildActivityPlan`、`ActivityPlan::valueChanged`、`addActivity`。
- **是否固定与归属** 固定发射。不复制或增加 IR 运算。用既定分区中的结果使用关系兑现活动位不漏和事件只门控，无运行收益判断。
- **状态** 已实现。

### E-18 · 状态写唤醒读者与其他写者

- **图结构与生成的 C++** 状态实际变化时唤醒全部读者和其他写者。当前写者只有同时是读者时才自己置位。NBA 写者无 Compute 槽，读者与写者都保留。
- **条件** 单字掩码为 `readers | (writers & ~self)`，跨字只有写者所在字需清自己。表路径同字用 `keepMask`，其他字用全一掩码。
- **开关与默认** 无独立开关。P-13、P-20、P-21 控制生成形态。
- **例子** `q:UInt<8>` 在字 0 槽 3 写入。读者为槽 3、4，写者为槽 3、8，处理结果 `mask=0x118`，其中槽 3 因读者身份保留。已有 `r49-precise/model/grhsim_Rob_tu2.cpp` 生成 `active_[word] |= mask & (word == writerWord ? keepMask : ~std::uint64_t{0});`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `appendStateWordMasks`、`ActivityPlan::stateMask`、`ActivityPlan::stateChanged`、`addActivity`。
- **是否固定与归属** 固定发射。不复制 IR 运算。掩码兑现同状态写口互为读者的调度义务，取自分区关系，无画像和结构取舍。
- **状态** 已实现。

### E-19 · 带门控副作用调用再武装

- **图结构与生成的 C++** 调用条件成立并执行带事件门的副作用后，把自身 Compute 槽再次置为活动。事件门恒真路径不加再武装。`setActive(slot)` 按既定活动字布局置位，精确路径可使用后向自身位。
- **条件** 事件门由节点 `gate` 是否为空给定。初始化系统任务走初始化路径。`precise` 且没有可观察脉冲时自置位使用后向计算，否则保留传统行为。
- **开关与默认** `-round-continuation=legacy`、`-activity-word-registers=0`、`-dynamic-counts=0` 默认。
- **例子** ROB 调用槽 20612 的条件是 `f54_storage_0[997] != 0`，`fatal` 参数分别由 `f54_storage_31[1]` 的无符号 32 位值和 `f54_storage_32[0]` 提供。已有 `event-staged/model/grhsim_Rob_tu304.cpp` 的调用下一行是 `setActive(20612);`，仍在调用条件的守卫内。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` · `Lowering::rearm`、`Lowering::systemTask`、`Lowering::dpi`。`lib/transform/grhsim-stage3/skeleton.cpp` · `addActivity`、`ActivityPlan::markComputeActive`。
- **是否固定与归属** 固定发射。不复制 IR 调用，额外置位量由调用发生次数决定。置位条件来自调度正确性 P5 和已定事件门，无成本选择。
- **状态** 已实现。

### E-25 · 精确续轮发布点的静态计数

- **图结构与生成的 C++** 按活动掩码数出 Compute 发布点涉及的前向和后向目标，状态写使用排除仅写者自身的掩码，带事件且会再武装的调用计一个后向目标。计数从形态传到骨架，写入 `manifest.json` 的 `compute_publications`，生成的 C++ 不因该统计增加运行时计数。
- **条件** 仅在 `precise` 下收集。一个发布点有两类目标时两类点数均加一。边界仅统计有 Compute 生产者的条目。状态写逐写口统计，事件调用统计排除 `systemTask` 的 `procKind=initial`。
- **开关与默认** `-round-continuation=legacy` 默认，无 `compute_publications` 项。独立于动态计数构建。
- **例子** 已定写口的状态读者在槽 3、20，发布槽 10，状态有 Event 读者。该点为 `forward_sites`、`backward_sites`、`forward_targets`、`backward_targets`、`event_resample_sites` 和 `backward_state_sites` 各贡献 1。`r49-precise/model/grhsim_Rob_tu2.cpp` 有 `bool GrhSIM_Rob::Impl::activateBackwardState(` 入口，配套 `manifest.json` 记录 `"backward_state_sites": 14051`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `buildActivityPlan`、`countPublication`、`buildSkeleton`。`lib/emit/grhsim-stage3/writer.cpp` · `renderManifest`。
- **是否固定与归属** 固定发射。依分图结果的发布关系机械计数，无画像、运行活动率或结构选择，无 IR 运算增减。
- **状态** 已实现。

### P-23 · 按操作数切分 Event 和 Output 锥作用域

- **动作、依据与约束** 在已有的 Event 或 Output 锥内沿排定操作序作连续块，每块最多 `maxFunctionOps` 个原图操作。块内局部值在块入口声明，跨块结果由 P-81 分配持久槽。保持 Event 在轮首采样，Output 在收敛后执行（F54 P1、P4）。
- **条件** 空锥为零块；块数为向上取整的 `operations / maxFunctionOps`。块结束位置按已发射语句数登记，骨架沿这些位置发射 E-12。
- **是否固定与归属** 有取舍，归分图。无图运算复制，可能引入跨块存储和调用。阈值与已定锥分区决定边界，无画像输入，开销随执行该阶段的频率变化。
- **开关与默认** `-max-function-ops=64`。
- **例子** 设上限为 2，Event 的有序操作为 `u=xor(clk,g)`、`v=or(u,reset)`、`e=edgeDetect(v, posedge)`，`clk,g,reset` 均为 1 位。生成两块，第一块计算 `u,v` 且持久化 `v`，第二块读取 `v` 并更新边沿历史。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`、`lowerCone`、`mergeCone`、`addConeFields`。
- **状态**　待迁移 → 分图。

### E-82 · 模型和端口名称与公开复位输入

- **图结构与生成的 C++** 图符号加 `GrhSIM_` 或 `grhsim_` 形成类与文件名。输入、输出及双向端口公开为成员。双向端口拆成输入值 `_in`、输出值 `_out` 和输出使能 `_oe`。端口成员在声明时及 `initialize_storage()` 中做值初始化。复位信号走一般输入采样，按已有复位相关事件门、使能和写数据发射。
- **条件** `identifier` 把非字母数字且非下划线的字符替换为下划线，空名或数字开头加 `n_`。端口净化后冲突报错。
- **是否固定与归属** 固定映射，归发射。命名与初始化无图运算复制、画像、活动率或分区选择。复位写消费已确定的图语义。
- **开关与默认** 无独立开关。
- **例子** 图名 `LogPerfEndpoint`、一位二态复位输入 `reset`、一位二态时钟输入 `clock`。LogPerf r60 的 `grhsim_LogPerfEndpoint.hpp` 生成 `class GrhSIM_LogPerfEndpoint {`、`bool clock{};` 和 `bool reset{};`。`grhsim_LogPerfEndpoint_tu13.cpp` 读 `model_.reset` 到复位输入影子，见 E-71。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `identifier`、`buildShape`、`addPort`、`inputCode`、`Lowering::write`。
- **状态** 已实现。

## `grhsim-stage3-skeleton` · 调度与函数骨架

### P-11 · 阶段语句分批和调度树

- **动作、依据与约束** 按形态中原子语句的数量切连续批，每个叶保持外层参数、限定符和调用顺序。批调用再超过限制就递归封装。适用输入、存储初始化、状态导出、Compute/NBA 阶段调用列表、固定点迭代体、分段调用列表及 Event/Output 作用域调用列表。
- **条件** 语句数超过 `maxFunctionOps` 才切。首层上限为 `maxFunctionOps`，上一层起为 `max(2, maxFunctionOps)`，从而允许叶上限等于 1。不能跨原子语句共享自动变量，带 `keepScope` 的锥体语句跳过该切分。
- **开关与默认** `-max-function-ops=64`，须为正数。
- **例子** 65 个输入变更原子语句 `s0…s64`，每条写其输入影子和活动位。默认切成 64 条与 1 条两叶，`p_input()` 顺序调用 `p_input_batch_0_0()`、`p_input_batch_0_1()`。已有 LogPerfEndpoint 的同类调用树为 `p_input_batch_1_0();`（`grhsim_LogPerfEndpoint_tu18.cpp`）。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `splitBody`、`addPhase`、`addCone`、`takeComputeBody`、`addCompute`、`addNba`、`addFixedPoints`、`addPublicApi`。
- **是否固定与归属** 取舍。不复制 IR 运算，增加包装调用。依据静态数量，收益随函数实际调用频率变化，并依赖形态中的已有分区。选择函数边界，归分图。
- **状态**　待迁移 → 分图。

### P-14 · 活动表分片和索引实现

- **动作、依据与约束** 按 `shardSize` 连续分片数值表。空表查找直接返回 0，单片直接下标，多片用静态指针表按商和余数取项。值读者表用偏移表加扁平项表。
- **条件** `shardSize=max(65536, maxFunctionOps*maxTuFunctions)`，乘法先检查 `size_t` 溢出。偏移从 0 开始累加每行项数。
- **开关与默认** `-max-function-ops=64`、`-max-tu-functions=32`，均须为正数，默认分片 65536 项。
- **例子** 活动表含条目 `e0…e65536`，默认拆成 65536 项与 1 项，查索引 `65536` 走 `data[65536 / 65536][65536 % 65536]` 得到第二片第一项。已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu12.cpp` 使用 `static constexpr const std::size_t* data[]` 存放各片地址。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addActivity`、`addTable`、`addMaskRows`、`flattenMasks`。
- **是否固定与归属** 取舍。不复制 IR 运算，生成不同查表运算和翻译单元数据结构。编译取舍按静态项数，运行收益受查表活动率及分区决定的项数影响，归分图。
- **状态**　待迁移 → 分图。

### P-15 · 计算活动字的遍历形态

- **动作、依据与约束** 按 Compute 顺序把槽分成 64 位字，选择读数组的 `switch`、以局部活动字运行的 `switch`，或按顺序检查的 `straight`。普通 `switch` 借 `ctzll` 消费最低位并截去此前的 `remaining`，局部活动字变体以 `pending` 扫描后续位，`straight` 先按字节、再按位测试。
- **条件** 局部变体要求 `dispatch=switch` 且 `activityWordRegisters` 生效。`straight` 每组至多 8 个连续槽，组内任一槽受事件门控时，组级测试叠加预先计算的 `eligible`，槽级测试仅对受门控槽叠加。每轮每槽至多执行一次，门关不清位，执行前清位。同字中刚唤醒的靠后槽可在本轮执行，已扫过的槽活动保留下轮。
- **开关与默认** `-dispatch=switch`、`-activity-word-registers=0`、`-dynamic-counts=0` 默认。动态计数关闭局部活动字优化。`-max-function-ops=64` 控制上层调用分批。
- **例子** 活动字 `0` 的槽 0 为组合，槽 1 为 `posedge clk` 写组，`active_[0]=0b11` 且 `clk` 未触发。`eligible=0b01`，三种扫描形态均只清 bit 0、执行槽 0，bit 1 保留。已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu19.cpp` 生成 `while (const auto pending = active_[0] & remaining) {` 与 `const auto bit = __builtin_ctzll(pending);`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addCompute`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`。
- **是否固定与归属** 取舍。不复制 IR 运算，各版使用不同数量的扫描和守卫操作。代码以 R24 活动字稀疏度解释 `straight` 一字节一组，收益依赖活动率和槽分区。选择活动分派结构，归分图。
- **状态**　待迁移 → 分图。

### P-16 · 活动字事件掩码及无门控专用入口

- **动作、依据与约束** 同一活动字内按门条件文本合并槽掩码。`true` 项直接写掩码，其余项生成 `gate ? mask : 0ULL`，按门字符串排序后取或。局部活动字 `switch` 在整字 64 槽都属于 `true` 时省去 `eligible` 和专用函数参数。
- **条件** 掩码由每槽 `1ULL << bit` 汇总。只有 64 槽、一个门文本且为 `true` 才省参，尾字仍按门控形态以屏蔽未分配槽。
- **开关与默认** `-dispatch=switch`、`-activity-word-registers=0`、`-dynamic-counts=0` 默认。门掩码合并适用各形态。
- **例子** 槽 0 门为 `true`，槽 1、2 门为 `clkRise`，按门文本排序产出 `((clkRise) ? 0x6ULL : 0ULL) | 0x1ULL`。活动字 1 若 64 槽均为 `true` 且启用局部活动字 `switch`，入口用 `compute_word_1(pending)`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addCompute`、`addSwitchComputeWord`。
- **是否固定与归属** 取舍。不复制 IR 运算，合并重复门判断并选择入口签名。条件布局依赖超节点和同字槽的分区，运行收益与门和槽活动有关，归分图。
- **状态**　待迁移 → 分图。

### P-17 · 计算超节点内联或独立函数

- **动作、依据与约束** 三类 Compute 超节点走同一入口选择。小节点体嵌入 `case` 或位守卫，否则生成 `[[gnu::noinline]] compute_node_N`。有分段的节点固定用独立函数。
- **条件** 共同预筛为无分段且 `nodeDispatchStatements <= 8`。关闭 `inline-limits` 时还要求没有 `additionalOperations`，`straight` 总是按此预筛并要求带缩进节点正文不超过 2048 字节。`switch` 开启 `inline-limits` 时允许 `additionalOperations`，单节点语句文本总长不超过 4096 字节，且同活动字已内联总字节数不超过 98304。动态计数的普通 `switch` 关闭此字节限制变体。
- **开关与默认** `-dispatch=switch`、`-inline-limits=0`、`-dynamic-counts=0` 默认。
- **例子** 组合槽 0 的正文只有 `z = a ^ b`，操作数为 `a,b:UInt<32>`，计 1 条且无分段、无附加操作，嵌在位 0 的 `case`。槽 1 的 `w = c + d` 及后续共 9 条，另生 `compute_node_N(changed)`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `isSmallComputeNode`、`fitsInlineLimits`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`。
- **是否固定与归属** 取舍。不复制 IR 运算，选择静态语句数或文本长度阈值，改变调用开销。收益受执行频率与节点分区影响，归分图。
- **状态**　待迁移 → 分图。

### P-18 · 顺排活动字的部分函数

- **动作、依据与约束** `straight` 形态把至多 8 个连续槽组成的字节组按文本字节数装入部分函数。仅一部分时保留组在活动字函数体内，多部分时为各部分建 `[[gnu::noinline]]` 函数，外层按该片所有槽的掩码和 `eligible` 跳空。
- **条件** 每片预算 `24*1024` 字节，仅在加下一组会超额且当前片非空时另开一片，单组保持原子。各字节组保持槽序，每位守卫重读当前活动字。
- **开关与默认** `-dispatch=switch` 默认，设为 `straight` 时应用。预算写死。
- **例子** 槽 `0…7` 和 `8…15` 的字节组各发射约 14 KiB，两者合计超过 24 KiB。生成 `_part_0`（掩码 `0xffULL`）和 `_part_1`（掩码 `0xff00ULL`），先检查 `active_[w] & eligible & 0xffULL`，再检查后一片。`changed` 引用跨调用传递。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addStraightComputeWord`。
- **是否固定与归属** 取舍。不复制 IR 运算，会增加函数和外层跳空守卫。收益依赖各片活动率和 Compute 分区，选择函数边界，归分图。
- **状态**　待迁移 → 分图。

### P-19 · 局部活动字与共享活动表的函数边界

- **动作、依据与约束** 局部活动字 `switch` 遇到会使用活动表的节点先把 `activeWord` 写回 `active_[word]`，节点通过引用读写成员数组，随后重载。独立叶使用活动表时返回 `bool changed`，否则按值传入活动字并返回 `(activeWord, changed)`。
- **条件** 适用 `dispatch=switch && activityWordRegisters`。判断取自 `shape.nodeUsesActivityTables`。小节点体内联且使用表时引入子作用域中的 `auto& activeWord`，独立叶带 `[[gnu::noinline]]`。
- **开关与默认** `-activity-word-registers=0`、`-dispatch=switch`、`-dynamic-counts=0` 默认。动态计数禁用局部变体。
- **例子** 槽 3 写九字发布表中的行 `r`，`word=0`。执行前保存 `active_[0] = activeWord;`，独立叶 `changed |= compute_node_N();` 内访问真实字，随后 `activeWord = active_[0];`。另一独立叶只原位更新 `activeWord`，外层取 `result.first` 为活动字、`result.second` 并入 `changed`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addSwitchComputeWord`、`addCompute`。
- **是否固定与归属** 取舍。不复制 IR 运算，增加同步和不同调用 ABI。选型依赖分区后的活动表使用情况，开销随被分派频率变化，归分图。
- **状态**　待迁移 → 分图。

### P-22 · 来源追踪的超节点代表语句

- **图结构与生成的 C++** 为已定超节点的分派标记整理 FIRRTL 来源。按成员的首个来源计票，依票数降序保存来源，同票按 `(file,line,instance,module,scala)` 升序，另登记被截断的来源数。发射器按超节点 ID 查取这组调试元数据。
- **条件** 每节点最多 8 个来源。各操作只有首个来源计票，无来源成员跳过，节点来源标为 `synthetic`。
- **开关与默认** `F54_PROVENANCE` 未设置时关闭，精确值 `1` 开启。LogPerf 包装默认传 1。
- **例子** 节点成员 `xor(a,b)`、`add(c,d)` 首来源同为 `A.fir:10`，`mux(sel,x,y)` 首来源为 `A.fir:20`，保存 `[A.fir:10,A.fir:20]`。若再增加八个不同的单票来源，保留票数及排序前 8 项、截断 2 项。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `collectNodeProvenance`、`nodeOrigin`、`buildSkeleton`，`lib/emit/grhsim-stage3/writer.cpp` 的 `ProvenanceWriter`。
- **是否固定与归属** 发射。按 F55 第 4.2 节第三条，固定排序和截断将已定超节点映射为调试来源，与 E-07、E-08、E-23 同属发射。沿用已有编号 P-22。
- **状态**　已实现。

### E-11 · 求值入口与轮相序

- **图结构与生成的 C++** 阶段入口照固定相序接成 `eval()`，先 `runtime_.beginEval()`、`p_input()`，每轮依次执行 `p_event()`、`p_compute()` 和 `p_nba()`。Compute 和 NBA 均返回假时发布计划要求的输出阶段和延迟效果，随后结束求值。
- **条件** 求值最多 `maxEvalRounds` 轮，达到上限抛 `F54 event schedule did not converge`。根据已定 `activityDrivenOutputs`，走活动驱动且对应阶段为空时省略该阶段的调用和生成。`p_output()` 在 `p_output_effects()` 之前。
- **开关与默认** `-max-eval-rounds=256`，须为正数。`-round-continuation=legacy` 默认为 `computeChanged`，`precise` 对应 `computeAgain`。输出模式来自阶段二 `-activity-driven-outputs`。直接调用 cones 默认 0，F54 驱动省略该项时为 1。
- **例子** 活动驱动的 LogPerfEndpoint 每次采样 `p_input()`，每轮采样由时钟历史产生的事件，再执行组合与状态计算和 NBA。已有 `grhsim_LogPerfEndpoint_tu5.cpp` 的相邻语句为 `p_event();`、`const bool computeChanged = p_compute();`、`const bool nbaChanged = p_nba();`、`if (!computeChanged && !nbaChanged) {`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPublicApi`、`buildSkeleton`。
- **是否固定与归属** 固定发射。不复制或增加 IR 运算。相序和终止由调度契约确定，无负载或分区成本决策。
- **状态** 已实现。

### E-12 · 已定输入批与 Event/Output 作用域

- **图结构与生成的 C++** 输入、输出效果和其他普通阶段把提供的原子语句接入命名入口。输入叶命名 `p_input_batch_*`，无参数。Event/Output 已有 `blocks` 时按它给出的结束位置逐作用域发射，不切开锥体内部自动变量。
- **条件** `blocks.size()<=1` 时完整内置该作用域，多块时叶为 `p_event_scope_N` 或 `p_output_scope_N`，按原顺序调用。阶段分批及阈值另见 P-11。
- **开关与默认** 无额外阶段入口开关。`-max-function-ops=64` 也用来规划锥的块边界，见 P-23。
- **例子** 输入 `model_.reset`，旧值 `f54_storage_0[1]`，边界表行 `0`。ROB `r49-output-phase/event-staged/model/grhsim_Rob_tu2.cpp` 的 `p_input_batch_0_0` 内有 `if (next != f54_storage_0[1]) {`、`f54_storage_0[1] = next;`、`activateValue(0, ~std::uint64_t{0});`。同一目录下 `grhsim_Rob_tu3.cpp` 的 `p_input()` 调用 `p_input_batch_0_0();`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPhase`、`addCone`、`buildSkeleton`。
- **是否固定与归属** 固定发射。不复制或增加 IR 运算。每个已定语句或块按序写入，结果随已有分区，映射与画像或活动率无关。
- **状态** 已实现。

### E-13 · 已定超节点分段与共享帧

- **图结构与生成的 C++** 已定的分段发射为各自的 `[[gnu::noinline]] void compute_node_N_segment_K`，节点体在既定前序与尾序间逐段调用。存在跨段字段时声明 `F54Frame_N` 并逐段传引用。组合、写、调用超节点共用此映射。
- **条件** 段边界取 `shape.nodeSegments[N].ends`，字段取其中 `fields`。基础参数 `bool& changed`，活动字寄存器、动态计数启用时分别附其引用。无字段省略帧。分段的选择由 shape pass 作出。
- **开关与默认** `-segment-large-supernodes=0` 默认，`-max-function-ops=64`。`-activity-word-registers=0`、`-dynamic-counts=0` 默认。
- **例子** ROB 节点 1071 已分两段，参数为续轮布尔引用 `changed` 和含字 16、125 掩码的 `frame`。`r51/adjacent/model/grhsim_Rob_tu19.cpp` 生成 `F54Frame_1071 frame;`、`compute_node_1071_segment_0(changed, frame);`、`compute_node_1071_segment_1(changed, frame);`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `takeComputeBody`、`computeFrame`、`addCompute`。
- **是否固定与归属** 固定发射。不复制 IR 运算，段和字段来自既定形态。映射不按画像或分区收益另行选择，函数调用用于实施已定分段。
- **状态** 已实现。

### E-14 · 推迟写的 NBA 入口

- **图结构与生成的 C++** 每个有推迟写语句的状态生成 `nba_state_N(bool& changed)`，按形态中的状态索引顺序调用，在 `p_nba()` 以 `false` 开始聚合并返回 `changed`。状态叶内部的写口次序按输入形态。
- **条件** 空状态没有调用。没有推迟写时整入口返回 `false`，仍保留每轮调用。外层批切见 P-11。
- **开关与默认** 无额外开关。`-max-function-ops=64` 控制语句/调用分批。
- **例子** 交换例的状态 `reg_a:UInt<8>` 已剥离，写口操作数为 `f54_storage_0[4]`（事件门）、`f54_storage_0[3]`（使能）、`f54_storage_0[2]`（轮起始数据）。F54 R54 `regression-final/reference/directed/exchange/model/grhsim_top_tu0.cpp` 的 `p_nba()` 为 `bool changed = false;`、`nba_state_0(changed);`、`return changed;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addNba`。
- **是否固定与归属** 固定发射。不复制 IR 运算。状态归属和写次序来自已有分区，无成本判断。
- **状态** 已实现。

### E-15 · 固定点迭代入口

- **图结构与生成的 C++** 每个已定固定点形态生成一次迭代体和 `f54_runtime::fixedPoint` 包装，包装每次迭代以 `changed=false` 开始，调用迭代体并返回变化标志。运行时在返回假时结束，在指定额度内持续有变化则抛带单元诊断的错误。
- **条件** 每个固定点独立应用 `maxFixedPointRounds`，大迭代体按 P-11 切分。
- **开关与默认** `-max-fixed-point-rounds=256`，须为正数。`-max-function-ops=64` 影响迭代体分批。
- **例子** R03 `reference/directed/fixed-point/model/grhsim_top_tu0.cpp` 中 `f54_fixed_o_1` 的诊断为 `"tmp_op_1 (f54.fixedpoint.top.1)"`，更新体读取 `f54_fixed_o_1_v_1` 和 `f54_fixed_o_1_v_3`。生成 `f54_runtime::fixedPoint(256, "tmp_op_1 (f54.fixedpoint.top.1)", [this] {`，并调用 `f54_fixed_o_1_iteration(changed);` 后 `return changed;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addFixedPoints`。`lib/emit/grhsim-stage3/runtime_text.hpp` · `fixedPoint`。
- **是否固定与归属** 固定发射。不复制 IR 运算。迭代由固定点语义决定，包装形式与画像、活动率及分区收益无关。
- **状态** 已实现。

### E-16 · Compute 槽到活动位

- **图结构与生成的 C++** Compute 顺序中的槽 `i` 使用 `active_[i / 64]` 的 `i % 64` 位。活动数组元素类型为 `std::uint64_t`，字数为 `ceil(N/64)`，其中 `N` 为调度节点数。进入每个活动字入口时由计划传入门控掩码和续轮参数。
- **条件** 一个节点一个槽。Compute 分派以 `schedule.compute` 的顺序分字。活动数组以 `activity.slots.size()` 计算长度。调度器扫描形态另见 P-15。
- **开关与默认** 活动字宽度 64。`-dynamic-counts=0` 默认，启用时 `setActive` 通过计数入口。
- **例子** 已有 `grhsim_LogPerfEndpoint_internal.hpp` 生成 `std::array<std::uint64_t, 1120> active_{};` 与 `void setActive(std::size_t node) { active_[node / 64] |= std::uint64_t{1} << (node % 64); }`。操作数 `node=65` 定位 `active_[1]` 的 bit 1。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `buildActivityPlan`、`addActivity`、`addCompute`。
- **是否固定与归属** 固定发射。不复制 IR 运算。编号取自已定 Compute 顺序，按固定 64 位装箱，与画像无关。
- **状态** 已实现。

### E-20 · 初始化与状态导出入口

- **图结构与生成的 C++** `init()` 重置运行时，清性能计数，置全部活动字为全一，再运行 `initialize_storage()`，最后清动态计数。运行时复位关文件、清求值次数与延迟队列、清监视器回调和旧快照，恢复默认随机种子和监视器开关。状态导出 `dumpState(std::FILE* stream) const` 在 stream 为空时直接返回，其余依序执行已定导出语句。
- **条件** 初始化存储和导出语句按 P-11 分批。模型运行时以文件名去掉固定前缀 `grhsim_` 设标识。
- **开关与默认** `-max-function-ops=64` 影响分批。`-elide-perf-counters=0`、`-dynamic-counts=0` 默认。
- **例子** `active_` 的每个字初始化为 `~std::uint64_t{0}`，LogPerfEndpoint 的 `grhsim_LogPerfEndpoint_tu5.cpp` 有 `active_.fill(~std::uint64_t{0});`、`initialize_storage();`。`grhsim_LogPerfEndpoint_tu12.cpp` 中 `dumpState` 的 `stream` 是目的文件指针，发射 `if (!stream) return;`、`dumpState_batch_1_0(stream);`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPublicApi`、`buildSkeleton`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `Runtime::reset`。
- **是否固定与归属** 固定发射。不复制 IR 运算。入口按既定初始化和导出次序映射，无负载或分区选择。
- **状态** 已实现。

### E-21 · 性能计数器的固定采样点

- **图结构与生成的 C++** 总是公布 `PerfCounters` 类型和访问器。启用时在骨架各入口固定插入计数：每次 eval、第一轮、第二轮、总轮数、执行的 Compute 槽。存储写的计数由 shape 发射。关闭时不生成成员 `perf_`，访问器返回值初始化对象。
- **条件** `perfCounters = !elidePerfCounters || dynamicCounts`。`round1Count` 与 `round2Count` 测试从零开始的轮索引 `0`、`1`。计 Compute 槽的位置在活动位消费之后、执行节点正文之前。
- **开关与默认** `-elide-perf-counters=0`、`-dynamic-counts=0` 默认。动态计数强制保留性能计数。
- **例子** 对于某次 `eval` 的第二轮 `round=1`，`round2Count` 与 `totalRoundCount` 各加 1。已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu5.cpp` 生成 `perf_.round1Count += round == 0;`、`perf_.round2Count += round == 1;`、`++perf_.totalRoundCount;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPublicApi`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`。`lib/transform/grhsim-stage3/shape.cpp` · `buildShape`、`Lowering::write`。
- **是否固定与归属** 固定发射。不复制 IR 运算，增加明确的仪表操作。计数位置依调度动作固定，实际累计值随活动变化，开启方式由构建配置决定。
- **状态** 已实现。

### E-22 · 动态计数插桩与置位统计

- **图结构与生成的 C++** 启用后每 Compute 节点统计执行次数，`f54_count_changed` 汇总本次发生的值或状态变化。置位路径由 `countActive(word,mask)` 统计掩码的置位尝试数和 0→1 转换数。求值收敛、调用 `runtime_.endEval()` 后执行 `observeDynamicCounts()`。
- **条件** 计数器按节点数分配。一次 `countActive` 的尝试数 `popcount(mask)`，转换数 `popcount(mask & ~active_[word])`。精确续轮变体返回新增掩码；传统变体返回 `void`。初始化时清零。
- **开关与默认** `-dynamic-counts=0` 默认。`-round-continuation=legacy` 默认。生成模型读取 `WOLVRIX_F54_COUNTS_EVAL_OFFSET`（`0`）和 `WOLVRIX_F54_COUNTS_EVALS_PER_CYCLE`（`1`），序列化路径见 emit pass。
- **例子** 旧活动字 `0b0110`、发布掩码 `0b1100` 时，尝试 2 次、转换 1 次、结果 `0b1110`。已有 ROB `r50-final-count/model/grhsim_Rob_internal.hpp` 生成 `f54_count_attempts_ += __builtin_popcountll(mask);`、`f54_count_transitions_ += __builtin_popcountll(mask & ~active_[word]);`、`active_[word] |= mask;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addActivity`、`takeComputeBody`、`addPublicApi`、`ActivityPlan::markActive`。
- **是否固定与归属** 固定发射。不复制 IR 运算，增加固定仪表操作。计数范围依已有分区，插桩位置由已选的计数模式决定，无负载决策。
- **状态** 已实现。

### E-23 · 来源标记传递到语句和生成作用域

- **图结构与生成的 C++** 将 Shape 标出的主操作、附加操作、服务值和内部行位置传给 `ModelStatement`。生成包装继承首个有来源的语句或其内部行来源并标 `synthetic`。节点分派携带节点来源，传给 emit 写 `#line`。
- **条件** `servedValue` 优先于操作来源，产生合成值来源。没有主操作时取 `provenanceOperations.front()`，其余为补充来源。有主操作时附加来源并入。`straight` 缩进复合语句时调整嵌套来源行偏移。
- **开关与默认** `F54_PROVENANCE` 默认关闭，精确值 `1` 开启。
- **例子** 已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu18.cpp` 的入口批调用 `p_input_batch_1_0();` 前为 `#line 260910 "f54_provenance.fir"`，下一批 `p_input_batch_1_1();` 前为 `#line 260974 "f54_provenance.fir"`。端口批入口没有运行时数据操作数，来源取对应批的首个有来源的输入语句。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `makeOrigin`、`takeStatement`、`firstOrigin`、`scaffold`、`nodeOrigin`、`addStraightComputeWord`。
- **是否固定与归属** 固定发射。遵循词法来源和已定结构，超节点代表来源的编码见 P-22。
- **状态** 已实现。

### E-24 · 通用模型 API 的兼容入口

- **图结构与生成的 C++** 声明构造和析构，删除复制构造和复制赋值。运行时 profile 及 waveform 启用入口抛固定 `logic_error`，相应关闭入口保留，状态查询返回固定假，profile 导出体为空。
- **条件** `configure_waveform(bool enabled)` 固定转发 `enabled, nullptr`。带路径的重载当前仅检查 `enabled`，`path` 为兼容参数。
- **开关与默认** 无生成开关。运行时参数 `enabled` 控制是否抛出。
- **例子** 已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu12.cpp` 生成 `configure_waveform(enabled, nullptr);` 和 `if (enabled) throw std::logic_error("F54 waveform capture is unsupported");`。对 `enabled=false` 的调用直接返回，查询使用 `return false;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPublicApi`。
- **是否固定与归属** 固定发射。无图运算或复制，属于固定接口映射，无画像或分区依赖。
- **状态** 已实现。

## `grhsim-stage3-emit` · 模型文件发射

### P-06 · 函数翻译单元切分

- **动作与依据**　在保持 `Skeleton.functions` 顺序的前提下，连续打包成 `<stem>_tuN.cpp`，同时约束函数数与估算源文件字节数。
- **条件与约束**　上限默认 32 个函数和 512 × 1024 字节。估算每函数为 128 加函数名及参数串的长度，每语句加文本长度和 8。直排分派另按语句每个换行加 4 字节。单个超预算函数仍可独占一组。函数处的调用和调度顺序保持。
- **是否固定与归属**　有取舍，归分图。无图运算增加或复制，未用负载画像或活动率，取决于已分图结构的函数形态，实际决定代码分组。
- **开关与默认**　`-max-tu-functions=32`，`-dispatch=switch`。
- **例子**　输入顺序 `A(x), B(y), C(z)`，每个估算 200 KiB 且函数上限 32，输出 TU 0 放 `A,B`，TU 1 放 `C`。LogPerf r60 的清单实际列出 `grhsim_LogPerfEndpoint_tu0.cpp`、`grhsim_LogPerfEndpoint_tu1.cpp`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `functionGroups`、`writeModel`。
- **状态**　待迁移 → 分图。

### P-07 · 活动表翻译单元切分

- **动作与依据**　保持 `ModelTable` 顺序，按表数和表项数对相邻表分组，生成各 `<stem>_tablesN.cpp`。单表超限时报错。
- **条件与约束**　同时受 `maxTuFunctions` 和 `maxTuTableEntries` 约束。结构字段默认 2048，实际由骨架的 `addActivity` 写入分片上限 `max(65536, maxFunctionOps * maxTuFunctions)`。保持表名和内容，以便读者按原下标访问。
- **是否固定与归属**　有取舍，归分图。无图运算增加或复制，无画像或活动率输入，取决于分图后的活动表，决定表的文件边界。
- **开关与默认**　`-max-tu-functions=32`，`-max-function-ops=64`。两者共同决定骨架表分片上限。
- **例子**　输入连续的表 `offsets[894]`、`entries0[65536]`、`entries1[7360]`，在有效上限 65536 时分成三个 TU。实际表长见 LogPerf r60 `grhsim_LogPerfEndpoint_tables.hpp`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `tableGroups`、`writeModel`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addActivity`。
- **状态**　待迁移 → 分图。

### E-01 · 模型文件角色与清单

- **图结构与生成的 C++**　`Skeleton` 的文件名、函数分组、表分组和类型能力标记形成公开头、内部头、运行时头和源、表头和分组源、函数分组源、API 源、归档名与 `manifest.json`。按固定文件顺序列出 `sources`，统计头与源的字节和换行数。普通函数体按签名和语句原有次序落盘，每条非空行加四空格。
- **条件**　使用 `LargeBits` 时额外发射其头。逐文件以二进制写 `.tmp` 后重命名，计行的读取缓冲为 65536 字节。精确续轮将七类发布统计写入清单，来源追踪加入映射文件名，计数文件和来源旁表不计入 `cpp_files`。
- **是否固定与归属**　固定，归发射。无图运算增加或复制，无画像、活动率或分区收益判断，按上游文件分组及能力标记写出文件。
- **开关与默认**　`-output` 必填，`-threads=1`；`-round-continuation=legacy`，`F54_PROVENANCE` 默认未设置。
- **例子**　输入 `fileStem=grhsim_LogPerfEndpoint`、`className=GrhSIM_LogPerfEndpoint`、第 0 组函数，LogPerf r60 的 `grhsim_LogPerfEndpoint_tu0.cpp` 起始为 `#include "grhsim_LogPerfEndpoint_internal.hpp"`，清单含 `"archive": "libgrhsim_LogPerfEndpoint.a"` 及 `"schema": "f54-stage3-model-v1"`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `writeModel`、`writeFile`、`renderFunctions`、`renderManifest`。
- **状态**　已实现。

### E-02 · 公开类和 Impl 的固定接口

- **图结构与生成的 C++**　公开端口、方法和计数类型写入模型类，内部写为带模型引用、字段、方法的嵌套聚合 `Impl`。公开方法按原参数顺序转发给 `impl_`，非 `void` 方法返回转发结果，内部声明把嵌套 `PerfCounters` 的返回类型写成未限定名。
- **条件**　`maxNativeWidth > 64` 时公开头检查 `__BITINT_MAXWIDTH__`。按 `usesLargeBits` 加入大位宽头，活动驱动输出加 `<bit>`，计数构建的内部头额外加 `<string>`。
- **是否固定与归属**　固定，归发射。无图运算增加或复制，不依赖画像、活动率或分区收益，方法与类型已由上游给定。
- **开关与默认**　`-dynamic-counts=0`；活动驱动模式来自阶段二。
- **例子**　输入 `ModelFunction(result=void,name=eval,parameters="",arguments="",isPublic=true)`，LogPerf r60 `grhsim_LogPerfEndpoint_api.cpp` 中生成 `void GrhSIM_LogPerfEndpoint::eval() { impl_->eval(); }`（合并排版）。最大原生宽 384 对应公开头的 `#if !defined(__BITINT_MAXWIDTH__) || __BITINT_MAXWIDTH__ < 384`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `writeSignature`、`renderHeader`、`renderInternal`、`renderApi`。
- **状态**　已实现。

### E-03 · Impl 聚合构造与对齐分配

- **图结构与生成的 C++**　向 `Impl` 聚合传模型引用，独立分配存储，以 `noinline` lambda 作 placement new，接给 `unique_ptr`。构造异常时按匹配的对齐分配方式释放并重抛。
- **条件**　C++ 按 `alignof(Impl) > __STDCPP_DEFAULT_NEW_ALIGNMENT__` 选匹配的分配重载。代码注释说明聚合初始化规避 Clang 的 16 位构造初始化项计数限制，拆出分配可约束优化时间。
- **是否固定与归属**　固定，归发射。无图运算增加或复制，无画像、活动率或分区收益，按 C++ 对齐约定应用统一构造方案。
- **开关与默认**　无独立开关。计数构建的析构见 E-05。
- **例子**　输入 `storage` 为已分配对象空间、`model` 为当前模型引用，LogPerf r60 `grhsim_LogPerfEndpoint_api.cpp` 生成 `return ::new (storage) Impl{model};` 与 `impl_.reset(construct(storage, *this));`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderApi`。
- **状态**　已实现。

### E-04 · 活动表声明与常量定义

- **图结构与生成的 C++**　每个 `ModelTable(name, entries)` 在表头声明为 `extern const std::size_t` 数组，在指定 TU 定义为 `constinit const`，顺序逐项输出。
- **条件**　每行最多 12 项，保留尾逗号。
- **是否固定与归属**　固定，归发射。无图运算增加或复制，无画像、活动率或分区收益判断，内容与边界由活动表及 P-07 提供。
- **开关与默认**　无独立开关。
- **例子**　输入 `name=grhsim_LogPerfEndpoint_value_readers_offset_data_0`、894 个偏移量，前四个为 0、1098、1128、2220。LogPerf r60 `grhsim_LogPerfEndpoint_tables0.cpp` 的起始定义是 `constinit const std::size_t grhsim_LogPerfEndpoint_value_readers_offset_data_0[894] = {`，下一行以 `0, 1098, 1128, 2220,` 起始。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderTableHeader`、`renderTables`。
- **状态**　已实现。

### E-05 · 动态计数快照与文件协议

- **图结构与生成的 C++**　计数模型生成环境读取、周期观察、写快照及析构末次写。快照为本机 `uint64_t` 序列，头含版本 1、节点数、周期数、eval 总数、轮总数、尝试数、变更数，其后按节点依次存执行数组、变更数组。
- **条件**　环境数字须完整解析；步长以 1 为下限。`evalCount >= offset` 且 `(evalCount-offset)%stride==0` 才成样。周期 0、8000、24000 写同名后缀，周期 1 和每 250 周期写 `.latest.bin`，析构也尝试写 `.latest.bin`。无路径跳过，先写 `.tmp` 并成功关闭后重命名。
- **是否固定与归属**　固定，归发射。会额外执行计数采样和 I/O，图运算个数不变且无复制。无画像或活动率参与选择，不依赖分区收益，计数模式下始终遵循同一文件协议。
- **开关与默认**　`-dynamic-counts=0`，`WOLVRIX_F54_COUNTS_PATH` 空，`WOLVRIX_F54_COUNTS_EVAL_OFFSET=0`，`WOLVRIX_F54_COUNTS_EVALS_PER_CYCLE=1`。
- **例子**　路径 `run/counts`、offset=98、stride=2、evalCount=16098 得周期 8000。ROB r53 counts 的 `grhsim_Rob_api.cpp` 生成 `if (cycles == 8000) saveDynamicCounts(".8000.bin");` 和 `if (cycles == 1 || cycles % 250 == 0) saveDynamicCounts(".latest.bin");`，因此该轮写两个后缀。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderDynamicCounts`、`renderApi`。
- **状态**　已实现。

### E-06 · 计数节点元数据

- **图结构与产物**　按超节点 ID 将类别、成员数、按名称排序的操作类型计数、说明样本、成员在图操作数组中的 1 起序号写入 `dynamic-count-nodes.tsv`。
- **条件**　计数构建才写，示例去重后最多 3 个。先列状态读写或调用，再列有名结果和操作，最后按成员补齐。示例中的制表、换行、回车替换为空格。
- **是否固定与归属**　固定，归发射。无图运算增加或复制，无画像、活动率或分区收益判断，按既定成员记录调试元数据。
- **开关与默认**　`-dynamic-counts=0`。
- **例子**　ROB r53 counts 中节点 2 是仅含 `grh.eq` 的组合节点，成员 `tmp_op_1177` 的序号为 545。文件一行是 `2    combinational    1    grh.eq=1    grh.eq tmp_op_1177    545`（字段用制表符）。
- **代码位置**　`lib/transform/grhsim-stage3/passes.cpp` 的 `writeDynamicCountMetadata`、`StagePass::run`。
- **状态**　已实现。

### E-07 · 来源位置和分派旁表

- **图结构与生成的 C++**　`CppOrigin` 的操作、供值、节点、合并成员与合成标志映射到 `#line ID "f54_provenance.fir"`。函数签名、左花括号、非空语句行、右花括号均标记，直排嵌套语句用 `sites` 偏移切换来源。
- **条件**　启用追踪后仅函数 TU 中加指令。每 TU 预留互不冲突的 ID 范围，每函数预留 3 个结构行和每语句的行数，尾段按 Compute 槽生成 `compute_word_<slot/64>` 到节点的旁表。虚拟行受 `INT32_MAX` 限制，其余记录 ID 由 `uint32_t` 表示。每个物理位置存三个小端 32 位整数，共 12 字节。行 ID 在同 TU 以来源集、用途、合成标志去重，Call/Dispatch 另纳入节点。
- **是否固定与归属**　固定，归发射。无图运算增加或复制，无画像/活动率输入，不依赖分区收益。按现有函数和语句来源生成调试位置。
- **开关与默认**　`F54_PROVENANCE=1` 开启，默认关。
- **例子**　输入函数 `initialize_storage_batch_0_0` 的起始标记及其第一条 `f54_state_0.fill({});`，LogPerf r60 `grhsim_LogPerfEndpoint_tu0.cpp` 实际生成 `#line 1 "f54_provenance.fir"` 和 `#line 2 "f54_provenance.fir"`，旁表中 `1  1  call  1    4`（制表符分隔）把虚拟行 1 对到 C++ 第 4 行。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderFunctions`、`ProvenanceWriter::mark`、`lineId`、`writeDispatch`、`writeSite`、`writeModel`。
- **状态**　已实现。

### E-08 · 来源集合及用途编码

- **图结构与动作**　优先按所供值取 FIRRTL 来源，其次取原操作，只有节点时用节点来源。额外操作合并时按文件、行、实例、模块、Scala 位置排序去重，累加截断数。先按 TU 内首次出现分配局部字典，再按 TU 顺序汇总成全局字典。用途依语句文本、操作类型与所在函数按固定优先级归为 10 类，依次检查活动、调用、边界、分派、持久值、状态、数组和一般运算等特征。switch 的分派 case 专门标为 `dispatch`。
- **条件**　`sources.tsv` 字段转义反斜杠、制表、换行和回车，`sets.tsv` 保留截断数和有序来源 ID。生成 `units.tsv`、各 TU 的 `.lines.tsv/.sites.bin/.functions.tsv`，`provenance.tsv` 标记 `f54-compact-v1`。
- **是否固定与归属**　固定的调试映射，归发射。用途匹配影响调试标签，无仿真写法取舍、图运算增加或复制，无画像、活动率或分区收益判断。
- **开关与默认**　`F54_PROVENANCE` 默认关。
- **例子**　输入 LogPerf r60 的 `f54_state_0[0] = static_cast<std::uint64_t>(0x0ULL);` 及其 FIRRTL 位置，`provenance/0.lines.tsv` 将虚拟行 3 记为 `operation`、来源集 1。该集关联的来源 1 为 LogPerfEndpoint FIRRTL 的第 13212 行。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `ProvenanceWriter::lookup`、`linePurpose`、`purposeName`、`writeDictionaries`、`Dictionary::intern`。
- **状态**　已实现。

### E-09 · 生成 Makefile 与可选 PCH

- **图结构与产物**　按 `Skeleton` 给定源与头生成对象依赖、静态库 `all` 和 `clean`。归档先写 `.tmp` 再替换。PCH 路线将内部头编为预编译头，仅 API 和 `_tu*.o` 复用。
- **条件**　生成 Makefile 的 `F54_MODEL_PCH` 精确为 1 时启用；`CXX` 未定义或为 make 内建默认时用 `clang++`。默认 `CXXFLAGS=-std=c++20 -O1 -Wno-psabi`，`AR` 默认 `ar`，`CPPFLAGS` 默认空。
- **是否固定与归属**　固定，归发射。PCH 由使用者选定，影响宿主编译依赖，无图运算增加或复制，不依赖画像、活动率或分区收益。
- **开关与默认**　`F54_MODEL_PCH` 在生成文件中默认关，香山 F54 构建包装默认设置为 1。支持 make 变量 `CXX`、`CPPFLAGS`、`CXXFLAGS`、`AR`。
- **例子**　输入 `INTERNAL_HEADER=grhsim_LogPerfEndpoint_internal.hpp`、`F54_MODEL_PCH=1`。LogPerf r60 `Makefile` 写出 `PCH := $(INTERNAL_HEADER).pch` 与 `PCH_OBJECTS := $(filter $(MODEL_STEM)_tu%.o $(MODEL_STEM)_api.o,$(OBJECTS))`。活动表和运行时对象仍使用普通对象规则。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderMakefile`。
- **状态**　已实现。

## `grhsim-stage3-verify` · 校验

### E-90 · 会话输入、计划版本与检查点

- **图结构与动作**　local/shape 从同一导入的 `event-staged` 图接已验证的阶段二会话调度，或读取检查点中的调度。修改局部计划或形态时失效旧校验及骨架。verify 先调阶段二校验，再校验可选 LocalPlan 和必需 Shape。通过后发布已验证标记，可额外写 GRH 检查点。
- **条件**　计划绑定 Design 实例、GraphId 和设计 revision。校验失败输出诊断并停止；Skeleton 消费 Shape，复验需重建 Shape。写检查点时必要则先发布调度元数据。Emit 需要 Skeleton，计数设置须与骨架一致。
- **是否固定与归属**　固定的 pass 输入与验收协议，归发射。无图运算增加或复制，不依赖画像、活动率或分区收益，无结构取舍。
- **开关与默认**　`-top` 省略时从单一 graph kernel、单一顶层或单一图定位。 `-threads=1`、`-checkpoint` 缺省不落盘。
- **例子**　选 `-top=Rob`，当前 revision 的 `shape` 验证通过且提供 `-checkpoint=stage3.json` 时，可读取该检查点中的阶段二调度。直接在 shape 前执行 verify 则以 `Run grhsim-stage3-shape on the current checkpoint in this session first` 报错。
- **代码位置**　`lib/transform/grhsim-stage3/passes.cpp` 的 `StagePass::run`、`StagePass::selectGraph`。
- **状态**　已实现。

### E-91 · 校验局部计划与语句覆盖

- **图结构与动作**　按原图与冻结分区重导出可选 LocalPlan 并比较每个超节点计划、总统计和三种超节点统计。比对 Compute（计入局部省略及解码合并）、Event、Output、NBA、固定点体的有序操作与语句来源。校验门、分段、边界值及固定点实例的数量和身份。
- **条件**　语句须非空，连续同来源语句只消费一个成员，`additionalOperations` 逐一消费成员；有分段时端点严格递增，最后端点等于语句数。空 gate 以 `true` 表示，固定点体须有独立 body graph 及诊断信息。
- **是否固定与归属**　固定校验，归发射。无仿真图运算增加或复制，无画像、活动率或分区收益判断，验证既定成员及顺序（F54 约束三、七）。
- **开关与默认**　`-threads=1`；存在 LocalPlan 时校验其快照所存开关。
- **例子**　节点成员为 `a=x+y`、`b=a^mask`，按词法顺序有来源 `a,a,b` 的三条语句可通过。交换来源 `b,a` 时产生 `Compute node … expected shape for …`。已由 local 省略的 `a` 从预期成员顺序剔除。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkStatements`、`verifyShape`，`lib/transform/grhsim-stage3/local.cpp` 的 `verifyLocalPlan`。
- **状态**　已实现。

### E-92 · 校验精确续轮的活动掩码

- **图结构与动作**　从 Compute 顺序、图的值使用以及状态读者/写者重新计算每个活动字的目标位和向后位，比较已发射计划的活动行、回退索引、Event 重采样标志。
- **条件**　仅精确续轮。每个节点有唯一槽，字宽 64，定性比较消费槽与发布槽。边界值忽略本节点、事件门 fire（锁存器写例外）、延迟显示的数据参数。状态的目标位是读者和其他写者，当前写者若为读者仍保留。向后包含本槽。可观察事件脉冲模式省去边界值重采样条件，Event 锥里实际读状态仍需重采样。
- **是否固定与归属**　固定校验，归发射。无图运算增加或复制，不用画像或活动率，也不按分区收益择形，复核指定分区的活动位不漏（F54 P2）。
- **开关与默认**　`-round-continuation=legacy`，`-threads=1`，事件脉冲标志来自 Shape 活动计划（P-20）。
- **例子**　发布槽 10 的 `v=x+y` 被槽 1、70 的节点消费，期望字 0 的 mask/backward 为 `0x2/0x2`，字 1 为 `0x40/0`。字 1 缺项报 `Incorrect forward/backward activity for v`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkActivity`、`verifyShape`。
- **状态**　已实现。

### E-93 · 校验解码结果槽和活动表

- **图结构与动作**　比对解码族数量、节点归属、输入与结果池、每条结果的活动字区间和 Event 重采样标志，检查各族的结果槽范围无重叠。
- **条件**　每族须对应一个节点、一条形态语句和一条分派语句。槽按基址加行号编号，活动字结束索引单调且总量吻合。
- **是否固定与归属**　固定校验，归发射。无图运算增加或复制，无负载/活动率或分区收益判断，复核现有解码布局（F54 P2、约束七）。
- **开关与默认**　无阶段三独立开关。
- **例子**　解码输入 `index` 的两行 `index==0` 和 `index==1`，池基址 8，期望结果落槽 8、9。若后一族同池基址 9，则报告 `Decoder result slots overlap`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkDecoders`、`verifyShape`。
- **状态**　已实现。

### E-94 · 校验输出来源与直写绑定

- **图结构与动作**　校验输出绑定数量、顺序、值、模型成员唯一性和来源。传统输出按 Output 锥校验，活动驱动输出绑定 Compute 边界值、Event 值或输入直通。检查延迟发布对应的 Output effects。
- **条件**　每个输出一条、每个双向端口两条（`_out` 与 `_oe`）。Compute 来源必须为有生产者的输出边界。直写成员不可共享一个值，延迟发布禁用直写。
- **是否固定与归属**　固定校验，归发射。无图运算增加或复制，无负载、活动率或分区收益判断，复核既定输出映射。
- **开关与默认**　活动驱动输出取自阶段二调度。
- **例子**　输入 `a,b` 由 Compute 得 `x=a^b`，绑定 `model_.out`。活动驱动下 `x` 必须记在有生产者的输出边界。给 `model_.out2` 同时登记对 `x` 的第二个直写时产生 `Invalid activity-driven binding for output port out2`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkOutputPorts`、`verifyShape`。
- **状态**　已实现。

## `grhsim-stage3-model` · 阶段三旧模型

### E-95 · 现行阶段三静态语句成本记录

- **图结构与产物**　`f54-m3-r37-v1` 按原 Compute 成员数作分母，拿 LocalPlan 静态估计的前后成本作分子。日志报告 `I_op=before -> after`，可选 JSON 记录两项估计、每节点数据、三类节点局部改写和 Shape 改写计数。
- **条件**　无 Compute 成员时值为 0；无 LocalPlan 则以全部九个局部选项关闭重算。排除分派、Event、Output、NBA 与固定点循环。Shape 已消费时 Shape 改写统计为空值初始化。
- **估算常数**　每成员起始为 1，窄结果归一化加 1，常规 mux、除余和动态移位／切片加 2，非零起点的静态切片加 1，拼接或数组构造每个操作数加 2。每个发布结果加 3，每个持久操作数装载加 1。改写后跳过已省略成员，按选择和投影形态调整，扣除被消掉的装载和条件判断，最低为 0。
- **是否固定与归属**　固定的旧诊断输出。无图运算增加或复制，无画像或活动率，按已有分区聚合，无分图决策输入。归发射范围内的旧模型记录。
- **开关与默认**　`-model-output` 缺省只记日志，`-threads=1`。
- **例子**　LogPerf r60 的 `event-staged/model.json` 输入 382186 个原 Compute 成员、成本前 1579642、后 1380772，输出 `"i_op_before": 4.133175992841182` 和 `"i_op_after": 3.612827262118445`。
- **代码位置**　`lib/transform/grhsim-stage3/passes.cpp` 的 `StagePass::run`、`evaluateModel`、`writeModelRecord`、`writeLocalStats`，`lib/transform/grhsim-stage3/local.cpp` 的 `NodePlanner::operationCost`、`NodePlanner::estimate`。
- **状态**　已实现，按 F55 计划撤下。

## Pass 清单

| Pass | 所在文件（相对 `wolvrix/`） | 现有职责 | 规则 | F55 第 9.2 节去向 |
| --- | --- | --- | --- | --- | --- |
| `grhsim-stage3-local` | `lib/transform/grhsim-stage3/local.cpp`、`lib/transform/grhsim-stage3/local-bits.hpp`、`lib/transform/grhsim-stage3/passes.cpp` | 按调度生成局部等价改写、读取及缓存计划 | S-61、S-62、P-61、S-63、S-64、S-65、S-66、S-67、S-68、S-69、S-70、P-62、P-63、P-64、P-65、E-90 | 等价改写迁至化简，依赖当前超节点和状态版本的规划迁至分图。 |
| `grhsim-stage3-shape` | `lib/transform/grhsim-stage3/shape.cpp`、`lib/transform/grhsim-stage3/skeleton.cpp`、`lib/transform/grhsim-stage3/passes.cpp` | 选择存储、写守卫、分段、活动表和表达式形态并构造语句 | P-81、P-82、P-83、P-84、P-85、P-86、P-87、P-88、P-89、P-92、P-91、P-90、P-93、E-70、E-71、E-72、E-73、E-74、E-75、E-76、E-77、E-78、E-79、E-80、E-81、P-45、S-31、S-32、S-33、S-34、P-46、P-47、P-48、P-49、P-50、P-51、E-31、E-32、E-33、E-34、E-35、E-36、E-37、E-38、E-39、E-40、E-41、E-42、E-43、E-44、E-45、E-46、E-47、E-48、E-49、E-50、E-51、E-52、P-12、P-13、P-20、P-21、E-17、E-18、E-19、E-25、E-90、P-23、E-82 | 按条目迁至化简或分图，固定映射归发射。 |
| `grhsim-stage3-skeleton` | `lib/transform/grhsim-stage3/skeleton.cpp`、`lib/transform/grhsim-stage3/passes.cpp` | 建立求值阶段、超节点入口、活动表、固定点入口和公开 API | P-92、P-11、P-12、P-13、P-14、P-15、P-16、P-17、P-18、P-19、P-20、P-21、P-22、E-11、E-12、E-13、E-14、E-15、E-16、E-17、E-18、E-19、E-20、E-21、E-22、E-23、E-24、E-25、E-90 | 形态取舍迁至分图，固定骨架归发射。 |
| `grhsim-stage3-emit` | `lib/emit/grhsim-stage3/writer.cpp`、`lib/emit/grhsim-stage3/runtime_text.hpp`、`lib/transform/grhsim-stage3/passes.cpp` | 按模型骨架发出 C++ 源、头、Makefile、清单及辅助数据 | E-25、P-06、P-07、E-01、E-02、E-03、E-04、E-05、E-06、E-07、E-08、E-09、E-90 | 固定映射归发射。函数和表的翻译单元分组由代码现状补登记为分图决定。 |
| `grhsim-stage3-verify` | `lib/transform/grhsim-stage3/verify.cpp`、`lib/transform/grhsim-stage3/local.cpp`、`lib/transform/grhsim-stage3/passes.cpp` | 校验调度、局部计划和形态，按需写检查点 | E-90、E-91、E-92、E-93、E-94 | 发射。迁移局部规则时随相应规则迁移其专属校验。 |
| `grhsim-stage3-model` | `lib/transform/grhsim-stage3/passes.cpp`、`lib/transform/grhsim-stage3/local.cpp` | 用旧静态成本统计 Compute 成员的 I_op | E-95 | 按计划撤下。分图指导模型另按 F55 第 7 节建立。 |

## 开关清单

默认值按直接 pass、生成模型运行时、外层入口分别记载。外层别名与底层开关指向同一行为时合计一个开关。正数参数须完整解析且大于零，布尔 pass 参数只接受 `0` 或 `1`。pass 参数语法为 `-key=value`，同一 pass 重复传同一个键会报错。

| pass 参数、环境变量或编译配置 | 命令行与 Make 别名 | 默认值 | 作用及所涉规则 |
| --- | --- | --- | --- |
| `-top` | 独立入口 `--top`、`F54_TOP`，香山入口位置参数 `top` | pass 参数缺省为空，自动从单一 graph kernel、单一顶层或单一图定位 | 选取各 pass 处理的图，E-90 及全部规则的输入 |
| `-threads` | 独立入口 `--threads`，香山 `--flatten-threads`、`XS_FIRRTL_FLATTEN_THREADS`，`F54_THREADS` | pass 1，独立入口及 F54 包装默认 4，香山省略或传 0 时用 4，LogPerf 包装以 `LOGPERF_THREADS` 传 16 | 局部计划、形态、校验、骨架与文件发射的并行度，E-01、E-90～92、E-95 及各 pass 的批处理 |
| `-widths` | 局部 pass 直接指定 | 1 | 省略已证冗余的结果掩码，S-63 |
| `-cse` | 局部 pass 直接指定 | 1 | 同型复制和纯表达式共享，S-61～62 |
| `-dead` | 局部 pass 直接指定 | 1 | 删无可见使用的局部计算，S-70 |
| `-selects` | 局部 pass 直接指定 | 1 | 折叠同条件选择、改写常量臂并缓存重复谓词，S-66～67、P-65、E-80 |
| `-loads` | 局部 pass 直接指定 | 1 | 建边界装载并共享同版本状态读，P-61、P-65、E-80 |
| `-known-bits` | 局部 pass 直接指定 | 1 | 已知位宽界、常量与恒等式，S-63～65、S-67、E-39 |
| `-wide-slices` | 局部 pass 直接指定 | 1 | 宽表达式的局部位段投影，S-68 |
| `-aggregates` | 局部 pass 直接指定 | 1 | 常索引选臂、聚合读取、单叶直写，S-69、P-62～64、P-90、E-40、E-75 |
| `-effect-nodes` | 局部 pass 直接指定 | 1 | 允许局部规则应用于写和调用超节点，影响 S-61～70、P-61～65 |
| `-checkpoint` | 控制检查点的入口选项见下方 | pass 空即不写，外层默认自动写 | 指定 verify 检查点，或控制外层 checkpoint 读取、写入和往返校验，E-90 |
| `-model-output` | 包装固定传 `<output>/model.json` | pass 空即只记日志 | 旧模型记录路径，E-95 |
| emit `-output` | 模型目录由下列外层选项决定后传入 | pass 必填 | 发射目录，E-01、E-06～09 |
| 独立流程输出目录 | 独立入口 `--output`、Make `F54_STAGE3_OUTPUT` | 独立入口必填，`run_f54_stage3` 默认 `$(F54_R03_WORK)/design` | 阶段检查点、模型统计、计时及生成模型的上级目录，模型放在其中的 `model/`。E-01、E-06～09、E-90、E-95 |
| 香山模型输出目录 | `--emit-cpp-dir` | 缺省为 `<阶段产物目录>/model` | 设定生成模型目录，E-01、E-06～09 |
| 香山阶段产物目录 | `--checkpoint-dir`、`F54_XS_GENERATION`（F54 香山包装） | 香山入口缺省为最终 GRH 同目录的 `event-staged/`；F54 香山包装传 `$(F54_XS_WORK)/generation` | 阶段检查点和统计的目录，并为模型目录提供默认上级。E-01、E-90、E-95 |
| `-max-function-ops` | `--max-function-ops`、`--event-staged-max-function-ops`、`F54_MAX_FUNCTION_OPS` | 64，香山入口接受 1～2147483647 | 函数批、作用域、表分片及超节点分段，P-07、P-11、P-14、P-23、P-89、P-92、E-12～15 |
| `-max-tu-functions` | `--max-tu-functions`、`--event-staged-max-tu-functions`、`F54_MAX_TU_FUNCTIONS`，`LOGPERF_TU_FUNCTIONS` | 32，LogPerf 包装默认传 256，香山入口接受 1～2147483647 | 翻译单元的函数／表个数及活动表分片，P-06～07、P-14 |
| `-max-eval-rounds` | `--max-eval-rounds`、香山 `--max-round`、`F54_MAX_EVAL_ROUNDS` | pass 和独立入口 256，香山脚本通用入口 100000，F54 香山、ROB 及 LogPerf 包装传 256 | 求值收敛上限，E-11 |
| `-max-fixed-point-rounds` | 骨架 pass 直接指定 | 256 | 固定点迭代上限，E-15 |
| `-dispatch` | `--dispatch`、`--event-staged-dispatch`、`F54_DISPATCH` | `switch` | 选 `switch` 或 `straight`，影响扫描、内联、活动字和 TU 字节估计，P-06、P-15～19、P-21、E-23 |
| `-round-continuation` | `--round-continuation`、`--event-staged-round-continuation`、`F54_ROUND_CONTINUATION` | `legacy` | 选 `legacy` 或 `precise`，P-12～13、P-20～21、P-84～85、E-01、E-11、E-17～19、E-22、E-25、E-73、E-77、E-92 |
| `-dynamic-counts` | `--dynamic-counts`、`--event-staged-dynamic-counts`、`F54_DYNAMIC_COUNTS` | 0 | 三个 pass 传同一值。加入计数，强制保留性能计数并关闭活动字局部寄存器形态，P-15～17、P-19、P-21、E-02、E-05～06、E-21～22、E-73～75、E-77、E-90 |
| `-inline-limits` | `--inline-limits`、`--event-staged-inline-limits`、`F54_INLINE_LIMITS` | 0 | 启用带字节预算的 switch 内联选型，P-17 |
| `-activity-word-registers` | `--activity-word-registers`、`--event-staged-activity-word-registers`、`F54_ACTIVITY_WORD_REGISTERS` | 0 | 在允许的位置用局部活动字，P-15～16、P-19～21、P-84、E-19 |
| `-elide-perf-counters` | `--elide-perf-counters`、`--event-staged-elide-perf-counters`、`F54_ELIDE_PERF_COUNTERS` | 0 | 去掉性能计数存储与自增，动态计数构建强制保留，E-21、E-74～75 |
| `-segment-large-supernodes` | `--segment-large-supernodes`、`--event-staged-segment-large-supernodes`、`F54_SEGMENT_LARGE_SUPERNODES` | pass 0，外层脚本缺省不传，Make 默认空 | 启用大节点分段和跨段帧，P-17、P-81、P-87、P-89、P-92、E-13 |
| 阶段二 `-activity-driven-outputs` | `--activity-driven-outputs`、`--event-staged-activity-driven-outputs`、`F54_ACTIVITY_DRIVEN_OUTPUTS` | 直接调用 cones 为 0，F54 驱动省略时为 1，Make 变量空 | 阶段三消费 checkpoint 的输出模式，P-81～83、P-93、E-02、E-11～12、E-71～73、E-94 |
| `F54_PROVENANCE` | LogPerf 包装的 `LOGPERF_PROVENANCE` | 未设置，精确值 `1` 开；LogPerf 包装默认传 1 | 保留来源、映射虚拟行和附表，S-61～62、P-22、E-01、E-07～08、E-23、E-72、E-80、E-95 |
| `WOLVRIX_F54_COUNTS_PATH` | 生成模型运行环境 | 空 | 动态计数快照基路径，E-05 |
| `WOLVRIX_F54_COUNTS_EVAL_OFFSET` | 生成模型运行环境 | 0 | 动态计数对齐起点，E-05、E-22 |
| `WOLVRIX_F54_COUNTS_EVALS_PER_CYCLE` | 生成模型运行环境 | 1 | 每周期的 eval 数，实际按至少 1 处理，E-05、E-22 |
| `F54_MODEL_PCH` | 生成 Makefile，香山构建包装同名变量 | 生成 Makefile 默认关，香山包装默认 1 | 生成模型编译时复用内部头，E-09 |
| `CXX` | 独立入口 `--cxx`、`F54_STAGE3_CXX` | `clang++` | 构建发射的 C++，E-09、E-31 |
| `CXXFLAGS` | 独立入口 `--cxxflags`、`F54_STAGE3_CXXFLAGS` | 生成 Makefile `-std=c++20 -O1 -Wno-psabi`，独立包装将 `-O1` 换为 `-O2` | 编译与 PCH 共用的标志，E-09 |
| `CPPFLAGS` | 生成 Makefile | 空 | 编译与 PCH 共用的预处理标志，E-09 |
| `AR` | 生成 Makefile | `ar` | 归档生成对象，E-09 |
| `VPI_VECVAL` | 生成运行时编译宏 | 未定义时运行时声明 `t_vpi_vecval` 并定义该宏 | 有宿主声明时复用它，E-50 |
| `__BITINT_MAXWIDTH__` | 编译器预定义能力宏 | 由编译器给定 | 公开头检查最大原生位宽，E-02、E-31 |
| 执行模型选择 | 独立入口 `--model`，香山 `--simulation-model=event-staged` | 独立入口 `event-staged`，香山需显式指定 `event-staged` 才走此链 | 选择此 pass 链，E-90 |
| 检查点持久化 | 独立入口 `--no-checkpoints`，香山 `--[no-]store-grh-checkpoints`，Make `F54_STAGE3_CHECKPOINTS`、`XS_GRHSIM_STORE_GRH_CHECKPOINTS` | 独立入口和香山入口默认开，Make 默认 1，F54 香山和 ROB 专用生成目标显式关闭 | 开启时外层自动传 `-checkpoint`，E-90 |
| 从检查点进入 | 独立入口 `--from-stage2` 与 `F54_STAGE3_FROM_STAGE2`，香山 `--resume-from-flat-grh` | 两个入口默认关 | 独立入口从已检查的阶段二图开始，香山入口从扁平图开始，E-90 |
| 检查点往返校验 | 香山 `--[no-]roundtrip-verify`、`XS_GRHSIM_ROUNDTRIP_VERIFY` | `event-staged` 默认关，根 Make 缺省 1 时由脚本取其默认 | 重放已写阶段三检查点并比较稳定 GRH JSON，E-90 |
| 已有模型目录替换 | 香山 `--[no-]overwrite-emit-cpp`、`XS_GRHSIM_OVERWRITE_CPP` | 开 | 外层发射包装控制替换已有产物，E-01 |
| 模型源路径 | 独立入口 `--input`、`F54_INPUT`，香山输入位置参数、`--sources-manifest`、F54 香山包装 `F54_XS_SOURCES` | 独立和香山入口由调用者提供，F54 香山包装缺省为仓库内 `ptmp/firrtl-ingest/F49/inputs/event-sources.json` | 选择源或检查点，E-90 与各规则输入 |
| 阶段三和香山工作根 | `F54_R03_WORK`、`F54_XS_WORK` | 默认分别为 `$(REPO_ROOT)/ptmp/firrtl-ingest/F54/rounds/R03`、同路径下 `R06` | 确定相应生成输出根和暂存路径，E-01、E-90 |
| 阶段三探针输入 | `F54_FLAT_PROBE` | `$(REPO_ROOT)/ptmp/firrtl-ingest/F50/complete/xiangshan_flat_grh.json` | 供 `probe_f54_xiangshan` 读取，影响该入口的全流程输入 |
| SRAM 组件入口 | `F54_MEDIUM_INPUT`、`F54_MEDIUM_ROUTE` | 源为 `testcase/xs-components/build/no0193_runtime_profile_real100_4m_20260613/$(F54_MEDIUM_CASE)/chisel-sv/$(F54_MEDIUM_CASE).sv`，`F54_MEDIUM_CASE=XsReal044SramSramtemplateLarge`，路线为 `event-staged` | 选择组件源与执行路线，影响该入口的全流程输入 |
| trace 批量生成 | `--cases`、`--capacities`，`F54_TRACE_CASES`、`F54_TRACE_CAPACITIES` | 命令行必填，Make 分别为 `event pending`、`1 35` | 选择 trace 用例和各次生成使用的 P-31 等容量，见分图表 |
| 独立生成类型 | `run --kind` | 省略。可用 `hdlbits`、`trace`、`fixture` | `hdlbits` 时另写模型宿主别名，E-01、E-02 |
| F54 香山生成超时 | `F54_XS_GENERATION_TIMEOUT`、`F54_XS_GENERATION_TIMEOUT_FLAGS` | `15m`、`--kill-after=5s` | 控制 `generate_f54_xiangshan` 超时及终止宽限 |
| 阶段三生成后编译 | `--generate-only`、`F54_STAGE3_COMPILE` | 选项默认关，Make 变量为 1。Make 取 0 时加 `--generate-only` | 决定是否在发射后进入模型编译，E-09 |
| 阶段三构建准备及并行度 | `F54_STAGE3_SKIP_BUILD`、`--compile-jobs`／`F54_STAGE3_COMPILE_JOBS`、`--case-jobs`／`F54_STAGE3_CASE_JOBS` | 分别为 0、1、独立 CLI 的 1 或 HDLBits Make 目标的 8 | 跳过生成器构建、控制产物编译并行和 HDLBits 批量生成并行 |

开关的定义见 `lib/transform/grhsim-stage3/passes.cpp` 的 `applyOption`、`makeStage3Pass`，以及 `include/transform/grhsim-stage3/{local,shape,skeleton}.hpp` 的默认定义。入口转发核对自仓库根的 `scripts/f54/stage3.py`、`scripts/f54/stage3.mk`、`scripts/f54/xiangshan.mk`、`scripts/wolvrix_xs_grhsim.py`。阶段二容量、画像、合并和复制参数见分图规则表。`WOLVRIX_F54_CROSS_NODE_VALUES` 默认关，开启只在阶段二旧模型的 JSON 增加跨节点值记录，LogPerf 包装传 1。

## 待迁移清单

下表的逐字节判断均为推断，按 F55 第 9.1 节的默认配置评估。迁移时保留现有阈值、语句顺序以及名称分配方式。

| 类别 | 规则 | 去向 | 逐字节一致的条件 |
| --- | --- | --- | --- |
| 局部等价改写 | S-61～70、S-31～34 | 化简 | 单独传递等价证明及原发射别名时可保留。同一计算提前改写进 GRH 可能改变成员集合、分图结果、槽名和来源，直接全图启用时难以保留。 |
| 读取缓存、存储布局和表达式形态 | P-45～51、P-61～65、P-81～83、P-90～91、P-93 | 分图 | 传递相同叶布局、地址、可见性、缓存位置、解码槽与语句形态可保留。直接改写 GRH 或重建命名顺序可能改变文本。 |
| 守卫、写批和活动通知 | P-12～13、P-20～21、P-84～89 | 分图 | 传递相同运行区域、成员顺序、写组边界、活动字行和续轮标记可保留。重新按使能或活动率切组可能改变函数、帧和掩码。 |
| 运行入口及代码边界 | P-06～07、P-11、P-14～19、P-23、P-92 | 分图 | 保持函数名、签名、修饰符、列表次序、计算字节的输入及文件分组即可保留。来源 TU 的虚拟行分配同时受分组影响。 |

## 运行时保留分支

- `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `Runtime::taskArguments` 保留 `fflush` 分支，用单文件描述符匹配或按多文件位掩码选择文件后调用 `std::fflush(file)`。LogPerf r60 的 `grhsim_LogPerfEndpoint_runtime.cpp` 带有这段运行时文本。正常阶段三系统任务入口由 `lib/transform/grhsim-stage3/shape.cpp` 的 `makeOperation` 调用 `Lowering::systemTask`，其白名单会对 `$fflush` 报 `Unsupported stage-three system task $fflush`。
