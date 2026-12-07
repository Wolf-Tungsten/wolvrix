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
| P-52 | 选择拼接操作数的叶搬运形态 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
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
| E-26 | Compute 入口合并活动字的续轮请求 | `grhsim-stage3-skeleton` | 发射 | 已实现 |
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
| E-10 | 系统文件描述符分配与输出路由 | `grhsim-stage3-shape`、`grhsim-stage3-emit` | 发射 | 已实现 |
| E-90 | 会话输入、计划版本与检查点 | `grhsim-stage3-verify`、`grhsim-stage3-local`、`grhsim-stage3-shape`、`grhsim-stage3-skeleton`、`grhsim-stage3-emit` | 发射 | 已实现 |
| E-91 | 校验局部计划与语句覆盖 | `grhsim-stage3-verify` | 发射 | 已实现 |
| E-92 | 校验精确续轮的活动掩码 | `grhsim-stage3-verify` | 发射 | 已实现 |
| E-93 | 校验解码结果槽和活动表 | `grhsim-stage3-verify` | 发射 | 已实现 |
| E-94 | 校验输出来源与直写绑定 | `grhsim-stage3-verify` | 发射 | 已实现 |
| E-95 | 现行阶段三静态语句成本记录 | `grhsim-stage3-model` | 发射 | 已实现，按计划撤下 |
| P-23 | 按操作数切分 Event 和 Output 锥作用域 | `grhsim-stage3-shape` | 分图 | 待迁移 → 分图 |
| E-82 | 模型和端口名称与公开复位输入 | `grhsim-stage3-shape` | 发射 | 已实现 |

**复核记录**　2026-12-07 复核原表 119 条。范围为 S-31～S-34、S-61～S-70，P-06～P-07、P-11～P-23、P-45～P-51、P-61～P-65、P-81～P-93，E-01～E-09、E-11～E-25、E-31～E-52、E-70～E-82、E-90～E-95。修订 117 条，补录 3 条。

条目按 F55 第 4.1、4.2 节登记。F54 P1 至 P5 表示正确性性质，带连字符的编号为规则。P-92 在分图表也有登记，沿用同一编号。r60 的短摘录来自 `ptmp/firrtl-ingest/F54/logperf/r60/event-staged/model/`，ROB 的路径相对于 `ptmp/firrtl-ingest/F54/rob/`，其余补充样本来自 F54 对应轮次的已有产物。

## `grhsim-stage3-local` · 局部计划

以下规则按已调度的 Compute 超节点建立局部计划。启用至少一个局部改写选项才进入规划。组合节点须全部为可移除成员，写及调用节点受 `-effect-nodes` 控制，含不动点的节点跳过。可移除成员指纯运算或状态读，不含不动点。常规 Compute 节点消费局部计划，解码族节点走独立的解码发射，Event、Output 和 NBA 各走独立路径。

直接 pass 的局部布尔选项默认均为 1，F54 Python 驱动省略这些选项，F54 Make 无对应转发变量，实际沿用 pass 默认。统一入口见 `lib/transform/grhsim-stage3/passes.cpp` 的 `StagePass::run`、`applyOption`，`lib/transform/grhsim-stage3/local.cpp` 的 `buildLocalPlan`、`NodePlanner::run`、`removable`，消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`。默认值见 `include/transform/grhsim-stage3/local.hpp` 的 `LocalOptions`。

### S-61 · 去掉同型复制

- **匹配与结果** 同型 `assign(x)` 改用规范化后的 `x`。未发布结果登记别名并省略复制，已发布结果用替身执行原发布。
- **条件** 单结果。原操作数和结果都是无形状二态逻辑，同位宽同符号且各 ≤64 位。没有守卫表时规范源可用。有守卫表时，规范源没有本节点定义（如输入或其他节点的结果），或其本节点定义无守卫或与复制同守卫，才可用。发布根为边界、锥可见值、输出和双向端口。
- **开关与默认** `-cse=1`、`-effect-nodes=1`。`F54_PROVENANCE=1` 且未发布结果的替身有定义时，局部计划登记被省略操作的来源。若替身定义由本节点的常规路径发射，来源附到该定义的语句。环境变量省略时默认关闭，LogPerf 的 Make 包装默认传 1。
- **例子** 输入 `x,d:UInt<8>`，节点内部未发布的 `u=assign(x)` 只供 `add(u,d)` 使用，改用 `add(x,d)`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planMember`、`sameNativeType`、`availableIn`、`published`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::value`、`pure`、`buildShape` 内的 `lowerWrites`。
- **是否固定与归属** 固定等价化简，省一份复制。作用域限制保证定义可用。
- **状态**　待迁移 → 化简。

### S-62 · 合并相同纯表达式

- **匹配与结果** 同超节点用操作种类、结果宽度及符号、作用域、有序规范操作数和附加参数查重。附加参数是常量物化后的位型、静态切片起点或重复次数。后定义用已有结果，发布根照常发布。
- **条件** 可移除的单一无形状二态结果，宽度 ≤64 位。覆盖常量、复制、加减乘除余、位逻辑、三种移位、选择、拼接、重复、三种切片、普通／case／wildcard 相等比较、关系比较、逻辑和归约。常量须有可物化的 `constValue`。同守卫共用查重域，无守卫按不可移除成员隔开的时间段查重。
- **开关与默认** `-cse=1`、`-effect-nodes=1`。被省略操作的来源按 S-61 附到已有定义。
- **例子** 无符号 16 位 `a,b`，同域且未发布的 `u=xor(a,b)`、`v=xor(a,b)` 原供 `w=or(u,v)` 使用，保留 `u` 并改用 `or(u,u)`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`commonExpression`、`booleanResult`、`constantBits`、`NodePlanner::commonValue`、`planMember`、`published`、`planRegions`、`expressionRegion`。消费处同 S-61。
- **是否固定与归属** 固定共享同域的等价纯运算，省去重复求值。
- **状态**　待迁移 → 化简。

### P-61 · 共享同一状态版本的重复读

- **动作** 后读使用同超节点内已有读的结果。查重键含状态声明、读口种类、有序规范索引、结果位宽与符号、作用域和状态版本。未发布结果登记别名并省略，已发布结果仍发布。
- **依据与条件** 读口为 `registerReadPort`、`registerReadArrayPort` 或 `latchReadPort`，有且仅有一个无形状二态结果且 ≤64 位。组合节点的作用域、版本均为 0。其他节点中不可移除成员每经过一个就开启下一时间段，无守卫读以时间段作作用域，有守卫读以守卫作作用域。版本为最近同状态写的零基成员位置加 1，初版为 0。
- **约束** F54 P1、P4。依靠守卫、状态版本和既定超节点顺序保证读取值有效。
- **开关与默认** `-loads=1`、`-effect-nodes=1`。被省略操作的来源按 S-61 附到已有定义。
- **例子** 同一写节点、同域内先做两次无索引的 `read(q)`，8 位状态 `q` 在两读之间未被写，未发布的两读结果供 `add(a,b)` 使用，改用 `add(a,a)`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planRegions`、`expressionRegion`、`planMember`、`commonValue`、`published`。读口分类见 `lib/transform/grhsim-stage2/cones.cpp` 的 `isRead`，消费处同 S-61。
- **是否固定与归属** 读取复用依赖已调度节点、守卫和状态版本。
- **状态**　待迁移 → 分图。

### S-63 · 推导表达式位宽，省掉结果掩码

- **匹配与结果** 可证明未归一化表达式的有效位宽上界不超过声明位宽时登记 `expressionWidth`，发射使用目标类型转换，省位掩码。
- **条件** 可移除的单一无形状二态结果，宽度 ≤64 位。替代值用其上界，比较、逻辑、归约和选择的布尔式用 1，普通选择取两臂上界最大值，状态读用声明宽度，常量用实际有效位数。静态切片无重叠用 0，源 ≤64 位时按起点平移源界并将负界截为 0。拼接逐段累加声明宽度作为位偏移，取非零段的最高有效位，重复取末次偏移加源界，非正次数或零源取 0。复制可能需要符号扩展时界未知。逻辑右移、动态切片及非负算术右移沿用源界。左移零值取 0，已知移位量达到源和结果宽度的较大者时取 0，其余已知移位量加到源界。两输入均 ≤64 位时，按位与取较小界，或／异或取较大界，加法取较大界加一（有零操作数时直接取较大界），乘法取两界之和（有零操作数时取 0），除余取左界。双有符号情形下可能为负的源按界未知处理，除余任一可能为负即界未知。
- **条件补证** 基础界超过结果宽度且存在已知位事实、未选择值替换或自定义表达式时，可对 ≤64 位双操作数的与／或／异或补证。至少一端无符号，在结果及两操作数宽度的最大值下计前导已知零。
- **开关与默认** `-widths=1`，附加证明用 `-known-bits=1`，写和调用节点由 `-effect-nodes=1` 控制。
- **例子** 无符号 6 位 `x,y` 的 `u=add(x,y)` 声明为 7 位。表达式最大为 126，上界为 7，因此保留 `std::uint8_t` 转换并省位掩码 `& 0x7fULL`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::expressionWidth`、`knownExpressionWidth`、`width`、`planMember`、`boundedWidth`、`booleanResult`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`publish`。
- **是否固定与归属** 由静态位宽上界固定消去冗余掩码。归化简的是等价证明，C++ 的转换和清理由 E-32 发射。
- **状态**　待迁移 → 化简。

### S-64 · 已知位折叠为常量

- **匹配与结果** 以已知零位、已知一位推导结果。可移除的非恒量运算尚无值替换且每位均已知时，用显式位宽的无符号十六进制常量替代。原常量的 X/Z 在分析中压为零。
- **条件** 结果和参与分析的操作数为无形状二态逻辑，宽度各 ≤4,096 位。结果置一位最高位置加一 ≤64，允许更宽的高零常量。分析覆盖常量、复制、结果不比源宽的按位非、与／或／异或／同或、静态切片、拼接、多路选择、移位量全部已知的三种移位和动态切片、布尔与／或／非、或／与及其取反归约、相等／不等及大小比较。相等族可凭同一规范值或一对相反已知位证明，大小比较要求两端完全已知。带符号右移越界时重复符号位，其余越界移位补零。
- **开关与默认** `-known-bits=1`、`-effect-nodes=1`。
- **例子** 未知无符号 8 位 `x` 与 `k=8'h00`，`bitAnd(x,k)` → `8'h00`。同一二态值 `eq(x,x)` → `1'h1`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::knownResult`、`bits`、`planMember`、`supportsKnownBits`、`constantBits`。`lib/transform/grhsim-stage3/local-bits.hpp`，`KnownBits::{constant,complete,truth,resize,slice}`、`localConstantBits`、`localBitwise`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`literal`。
- **是否固定与归属** 固定等价改写，用常量消去求值。
- **状态**　待迁移 → 化简。

### S-65 · 用已知位消去恒等运算

- **匹配与结果** 条件有已知置一位或全部已知为零的 `mux(c,t,f)` 使用选中臂。对与／或，另一端完全已知，且该常量可能强制修改的位已分别证明为零／一时，使用原值。对异或，另一端须恒零。
- **条件** 单一结果，结果及分析操作数各为 ≤4,096 位无形状二态逻辑，替代值与结果同宽同符号。另一端常量按结果宽度调整，仅两输入皆有符号时使用符号扩展。有可物化常量时优先走 S-64。替换仍在原成员位置赋值或发布，后续 S-70 可省去无使用的结果。
- **开关与默认** `-known-bits=1`、`-effect-nodes=1`。
- **例子** `x` 为无符号 4 位，`v=concat(4'h0,x)` 声明为无符号 8 位，`bitAnd(v,8'h0f)` → `v`。无符号 8 位 `data,hold`，`mux(1'b1,data,hold)` → `data`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::knownIdentity`、`knownResult`、`planMember`。`lib/transform/grhsim-stage3/local-bits.hpp`，`KnownBits::{truth,resize,complete}`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **是否固定与归属** 由静态位信息证明恒等，省去原运算。
- **状态**　待迁移 → 化简。

### S-66 · 折叠同条件的嵌套选择

- **匹配与结果** 外层一臂由同条件的内层 `mux` 定义，外层该臂改用内层对应的可达操作数，两臂分别检查。内层仍为普通选择且已折叠该臂时，沿用已折叠的臂。
- **条件** 外层有单一无形状二态结果且 ≤64 位，无值替换及自定义表达式。内层定义须能由事实表找到，与外层同域，使用同一规范条件，无值替换及自定义表达式。外层原臂和选中操作数均为 ≤64 位无形状二态，位宽与符号相同，选中操作数在外层位置可用。
- **开关与默认** `-selects=1`、`-effect-nodes=1`。
- **例子** `z=mux(c,mux(c,a,b),d)`，`c` 为 1 位，`a,b,d` 为无符号 8 位，内外两选择同域，改用 `z=mux(c,a,d)`。内层无其他使用时由 S-70 省略。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planMember`、`planSelect`、`fact`、`sameRegion`、`availableIn`、`sameNativeType`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **是否固定与归属** 固定可达性化简，可消除内层选择。
- **状态**　待迁移 → 化简。

### S-67 · 选择常量臂改写为布尔式

- **匹配与结果** 对 1 位 `mux(c,t,f)`，以 `p=(c!=0)` 表示条件。两臂是相异的 1、0 时改用 `p`，反序改用 `!p`。真臂为 1 或 0 时分别取 `p | f` 或 `!p & f`，假臂为 1 或 0 时分别取 `!p | t` 或 `p & t`。两臂为相同常量且仍走此分支时，使用真臂为常量的形式。
- **条件** 外层无值替代及自定义表达式，先处理 S-66。条件和两臂均为 ≤64 位无形状二态，两臂有效位宽上界各 ≤1 位。常量来自局部事实表。已知位可先将同值常量臂整体折叠。
- **开关与默认** `-selects=1`、`-effect-nodes=1`。默认启用的 `-known-bits` 可提前消费部分匹配。
- **例子** 节点内先定义 `k=1'b0`，`c,data` 为未知 1 位值，`mux(c,k,data)` 计划为 `!(c!=0) & data`。两臂各引用节点内 1、0 常量且条件未知时计划为 `c!=0`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planMember`、`planSelect`、`width`、`fact`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`predicate`。
- **是否固定与归属** 以固定布尔等式缩短一个选择。
- **状态**　待迁移 → 化简。

### S-68 · 消去宽表达式上的单用切片

- **匹配与结果** 拼接的切片完全落在一个输入时取该输入的相对位段。按位非先取位段再取反。按位与／或／异或／同或及选择只下推低位切片。省去原宽表达式。
- **条件** 消费者为尚无值替换和自定义表达式的静态切片，产生无形状二态单结果。源为 >64 位无形状二态、未发布且唯一用户是该切片。源有同域的局部事实，源计划未省略、无值替换和自定义表达式，且未改成布尔式。切片须满足 `0 ≤ low < 源宽` 且 `结果宽 ≤ 源宽 − low`。源运算各实参均为可用的无形状二态值，非拼接时参与切片的数据臂均覆盖请求位段。
- **开关与默认** `-wide-slices=1`、`-effect-nodes=1`。
- **例子** 无符号 64 位 `hi,lo` 组成未发布的 `wide=concat(hi,lo)`，唯一用户 `sliceStatic(wide,low=72,width=8)` 改为 `sliceStatic(hi,low=8,width=8)`，省略 `wide`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planMember`、`planWideSlice`、`saveExpression`、`published`、`availableIn`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **是否固定与归属** 只改写可省去宽构造或缩小位运算的单用表达式。对双输入和选择限零起点，避免重复引入移位。
- **状态**　待迁移 → 化简。

### S-69 · 常索引选中数组构造的单个输入

- **匹配与结果** 一维 `arrayCreate` 仅有一个常索引 `sliceArray` 使用时，取读取位置对应的构造实参的规范值，省略原构造。
- **条件** `sliceArray` 尚未省略或登记值替换、自定义表达式，产生无形状二态结果。构造结果未发布、秩与索引数均为 1，构造先于读取且在同域，守卫内还要求两者的副作用时间段相同。索引须有局部常量事实，或为原始常量定义且是 ≤64 位无形状二态，解析后无符号索引小于实参数。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** 同节点内未发布的 `r=arrayCreate(a,b)`，`a,b` 是 8 位，唯一用户 `sliceArray(r,1'b1)` 直接用 `b`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planAggregateRead`、`constantBits`、`fact`、`sameRegion`、`published`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **是否固定与归属** 以静态索引选择等价操作数并消去构造。
- **状态**　待迁移 → 化简。

### S-70 · 删除无可见使用的局部结果

- **匹配与结果** 逆序走访仍保留的成员，从使用位置标活操作数。至少有一个结果、所有结果均未使用且未发布的纯运算或状态读可省略。不动点、无结果成员及副作用成员保留。
- **条件** 读入实际使用的值替身、局部表达式条件／底数组／部件和已缩短选择的操作数。边界、锥可见值、输出和双向端口是根。
- **开关与默认** `-dead=1`、`-effect-nodes=1`。
- **例子** 8 位 `a,b` 形成未发布的 `t=xor(a,b)`，另有 `out=and(a,b)`。`t` 无使用时省略 `xor`，保留输出及 `and`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::dropDead`、`operands`、`published`、`removable`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape` 内 `lowerWrites`。
- **是否固定与归属** 删除无可观察结果的求值。
- **状态**　待迁移 → 化简。

### P-62 · 从整数组状态快照改为单叶直读

- **动作** 省略 `registerReadPort` 的整个数组快照，将 `sliceArray` 绑定到原状态声明与规范化后的索引。
- **依据与条件** `sliceArray` 已有的局部计划须未省略且无值替换或自定义表达式，结果为无形状二态逻辑。索引至少一个，个数等于快照视图的数组秩。数组快照未发布且仅有该使用，读口在同节点先定义、同域，守卫内还要求同副作用时间段。地址按原状态声明的形状发射。
- **约束** F54 P1、P4。延后读取至使用处仍须处于快照有效的守卫和时间段。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** 16×8 位数组状态 `A`，`v=registerReadPort(A)` 的唯一用户为同域的 `u=sliceArray(v,i)`，`i` 为 4 位。省略 `v`，`u` 按 `i` 直接读状态叶。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planAggregateRead`、`planRegions`、`sameRegion`、`published`、`saveExpression`。`lib/transform/grhsim-stage3/shape.cpp`，`Lowering::pure`、`arrayRead`、`appendReadIndexes`、`readAddress`。
- **是否固定与归属** 消费者是否在同一分区、读取是否可以延后，决定整数组快照的存储形态。
- **状态**　待迁移 → 分图。

### P-63 · 把未发布的行快照拆成消费处投影

- **动作** 若全部使用均可投影，省略行快照，每处从原数组或状态按合并后的索引取叶，或按位段直接拼装。覆盖 `sliceArray`、`sliceStatic` 和等宽数组到标量的 `assign`。
- **依据与条件** 来源是数组切片或状态读，结果为逻辑数组或 >64 位逻辑标量，未发布且有用户。源及消费者均未省略且无值替换和自定义表达式。每个用户在同节点稍后、同域和同副作用时间段，按槽 0 使用快照并产生无形状二态结果。静态切片须满足 `0 ≤ low < 快照宽`、`结果宽 ≤ 快照宽 − low`。静态切片和复制还要求物理叶宽、结果宽各 ≤131,072 位，`ceil((low % 叶宽 + 结果宽) / 叶宽) ≤ 16`。若源是产生标量的 `registerReadArrayPort`，预算用原状态叶宽。
- **约束** F54 P1、P4。按所有使用统一选择，任一消费者跨作用域、跨时间段或超出预算就保留快照。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** 状态 `A` 的形状为 4×2，单叶 56 位，`i` 为 3 位行索引。`r=registerReadArrayPort(A,i)` 产生未发布的 112 位标量行，唯一用户为同域的 `sliceStatic(r,low=48,width=24)`。投影从同一行的两叶取 8 位和 16 位重拼，省略 `r`。对应现有 `partial-flat-array-read` 用例。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planRowReads`、`planRegions`、`sameRegion`、`published`。`lib/transform/grhsim-stage3/shape.cpp`，`Lowering::pure`、`projectedRead`、`arrayRead`、`appendReadIndexes`、`readAddress`、`projectNative`、`readOrZero`。常数在 `include/transform/grhsim-stage3/shape.hpp`。
- **是否固定与归属** 可用多个消费处投影换掉快照，可能重复地址计算、界检查和读叶，收益依当前分区。
- **状态**　待迁移 → 分图。

### P-64 · 选择数组写口的单叶直写形态

- **动作** 为有全秩索引和同叶宽标量数据的写口标记 `directArrayWrite`。普通写路径通过扁平地址直接比较并更新一个叶，变化时通知。
- **依据与条件** 仅 `registerWriteArrayPort` 或 `registerWriteArrayMaskPort`。操作数槽 0、1 分别是事件门与写使能，后接索引、数据、可选掩码。索引数等于状态秩。数据为无形状二态逻辑且等于状态叶宽，有掩码时只要求掩码也是无形状二态逻辑。计划本身无叶宽上限。连续数组写按 P-89 选择写批形态。
- **约束** F54 P2、P3。保持运行守卫、地址检查、写序和变化后通知。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** `writeArrayMask(A,fire,en,i,j,data,mask)`，`A` 为 2×4×8 位，`i,j` 是 1、2 位索引，`data,mask` 为 8 位。标记单叶更新扁平槽 `i*4+j`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planAggregateWrite`。`lib/transform/grhsim-stage3/shape.cpp`，`Lowering::write`、`groupWrite`、`guardedWrite`、`makeOperation`、`buildShape` 内的 `lowerWrites`。
- **是否固定与归属** 依据数据表示、索引和叶布局选择写入形态。
- **状态**　待迁移 → 分图。

### P-65 · 按守卫作用域缓存边界装载和选择条件

- **动作** 每个守卫内在首次使用位置缓存重复使用的持久输入／边界值及选择谓词。已由谓词缓存服务的后续选择条件省去重复装载。
- **依据与条件** 各缓存分别按规范值与守卫归组，无守卫成员归一组，使用次数严格 >1。持久装载按改写后的实际操作数出现次数统计，仅检查仍保留的可移除成员，操作数为 ≤64 位无形状二态输入或边界值。条件只收集仍保留、无值替换及自定义表达式的 `mux`，规范条件为 ≤64 位无形状二态且在该守卫可用。按首次成员位置排序，开启来源追踪时记录消费者。
- **约束** F54 P1、P4。按当前超节点和守卫的可用性引用局部缓存。
- **开关与默认** `-loads=1` 控制装载，`-selects=1` 控制条件缓存，`-effect-nodes=1` 控制写与调用节点。
- **例子** 输入 `x:u8`、条件 `c:u1`，同域有两条保留的 `a=mux(c,x,y)`、`b=mux(c,z,x)`，其中 `y,z:u8`。两条式子共用首次 `x` 装载和首次 `c != 0`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planCaches`、`operands`、`persistentOperand`、`availableIn`、`guardOf`、`Uses::add`。`lib/transform/grhsim-stage3/shape.cpp`，`Lowering::value`、`predicate`、`buildShape` 内的 `lowerWrites`、`emitCache`。固定发射见 E-80。
- **是否固定与归属** 局部变量的收益取决于分区后的实际使用次数及守卫安排。
- **状态**　待迁移 → 分图。

## `grhsim-stage3-shape` · 值、状态和操作形态

### P-81 · 选择持久槽、锥局部值与超节点局部值

- **动作** Compute 的跨边界结果、DPI held 结果、采样系统函数结果及采样输入使用持久存储。Event／Output 仅为外部读取或跨函数块的结果保留持久槽，其他值在各块内声明为局部变量。Compute 的普通局部值受别名、删去和守卫计划约束。
- **依据与条件** Compute 按边界和 held 标记分配持久槽，解码行单独分配。Event 和 Output 各自按外读集合与块间使用分配持久槽，Event 另保留阶段二边界。Event 外读含门检测结果、NBA 全部操作数，以及活动驱动时的输出和延迟显示数据。Compute 只在无既有同值槽时沿用 Event 槽。分段时按实际生成语句的引用跨度定位帧字段，见 P-92。
- **约束** F54 P1、P2、P4。跨块值可存活，门控值只在本节点有效，Event 的读仍按轮首采样。
- **开关与默认** `-max-function-ops` 在直接 pass、F54 Python 和 Make 均默认 64 个原图操作。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。
- **例子** Event 第 1 块末尾计算 `u=xor(clk,reset)`，两个输入均 1 位，第 2 块做 `edgeDetect(u)`。将 `u` 升为同型持久槽。两个成员同块且没有其他用途时，`u` 写入局部值。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`、`addConeFields`、`localValues`、`segmentValues`、`SegmentLocals::finish`、`Lowering::storage`。
- **是否固定与归属** 以使用者和函数分区决定存储及跨边界传递。无源图复制，无画像输入，边界传递量随活动率变化。
- **状态**　待迁移 → 分图。

### P-82 · 为活动驱动输出选择直写、镜像和收敛后发布

- **动作** 启用活动驱动输出后，以图值建输出发布记录。能直写时首个同型公开成员兼作主存储，其余为镜像。图中有任意 DPI 调用、`finish`、`stop` 或 `fatal` 时，全部输出使用各值的脏位在收敛后更新。未启用时在 Output 锥后统一写端口。
- **依据与条件** 直写要求没有延迟发布、没有既定直写成员、排除解码结果、公开类型等于私有存储类型。来源按无定义、Event 定义或其他定义分为输入、Event 与 Compute。镜像的多个端口共用源的一个脏位。
- **约束** F54 P1、P2、P5。求值过程中能够终止或进入宿主的回调可能读取公开数据，延迟策略保留上一轮已发布值的可观察性。
- **开关与默认** `schedule.cones.activityDrivenOutputs` 由分图交入。直接 cones 默认 0，F54 Python 省略时为 1，`F54_ACTIVITY_DRIVEN_OUTPUTS` 默认空。
- **例子** 无符号 8 位 `r=add(a,b)` 接 `outA,outB`，且无上述副作用。首个可用成员 `model_.outA` 作主槽，结果变化时赋给 `outB`。若增加 `dpi(fire,enable,r)`，`r` 使用私有槽并在收敛后同时赋给两个端口。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`、`externallyObservesOutputs`、`mirrorOutputs`、`publishOutputs`、`lowerDeferredOutputs`、`Lowering::publish`、`inputCode`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`。
- **是否固定与归属** 在存储共享、立即镜像和收敛后发布之间选择，可能增加复制和脏位操作。布局与活动率影响收益。当前取舍由类型、锥、观察者决定。
- **状态**　待迁移 → 分图。

### P-83 · 选择边界值发布的变化检测方式

- **动作** 有活动读者或 Event 重采样标记的 Compute 边界，窄二态标量可无条件写回并以 `0 − 比较结果` 形成零或全一掩码。其他类型、已观察的公开源槽在变化分支内写回。借用数组经 `std::equal` 判变、`std::copy` 拷贝。已观察的 Real 槽按 64 位表示比较。
- **依据与条件** 无条件写回要求有效 Compute 槽、无形状 Logic 宽 ≤64 位，而且该目标槽没有输出发布记录观察。Output、存储独立于 Compute 的 Event 结果、无活动通知也无需重采样的边界按普通路径写入。该路径仍对公开源槽做判差异和发布，动态计数时也对 Compute 持久槽记录变化。
- **约束** F54 P1、P2。变化才唤醒边界使用者；观察路径须保持写端口的类型变换和发布时机。
- **开关与默认** `-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。
- **例子** `r=add(x,y)`，`x,y,r` 均为 8 位。持久 `r` 无公开观察者且读者掩码为 4 时，形态为 `const auto change_mask = -static_cast<std::uint64_t>(next != r); r = next;`，通知掩码为 `change_mask & 4ULL`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`Lowering::publish`。
- **是否固定与归属** 在条件与无条件写、值式和指针式复制间取舍。无图复制，比较与存储成本随位宽、分区和变化率改变。
- **状态**　待迁移 → 分图。

### P-84 · 合并超节点内的活动字更新

- **动作** 把值发布的变化掩码 OR 入 `f54_active_mask_<槽>_<字>`。节点退出逐字发布，分段时以帧字段累积。精确续轮使用该字所有聚合行的后向掩码并集。
- **依据与条件** 只在普通节点收集该节点生产的边界，解码族使用专用发射。排除回退表行和阶段二 `boundary.consumers` 含生产者的整行。不同目标字至多 8 个时聚合，出现第 9 个时取消该节点全部字的聚合。
- **约束** F54 P2。分派器在节点返回后消费活动字。会唤醒生产者自身的行单独处理以留待下次消费。
- **开关与默认** 无独立开关。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。`-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。发布代码按活动字寄存器和动态计数设置变化，两者默认均为 0，见 P-15。
- **例子** LogPerf r60 `grhsim_LogPerfEndpoint_tu51.cpp` 的节点 7901 用 `f54_active_mask_7901_1006 |= change_mask & 1048576ULL;` 累积字 1006 第 20 位，退出用 `active_[1006] |= f54_active_mask_7901_1006;`。输入结果见 E-73。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`、`Lowering::publish`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildActivityPlan`、`ActivityPlan::markComputeActive`。
- **是否固定与归属** 根据分区、扇出和反向位选择临时聚合，添加局部 OR 以减少活动存储访问，收益取决于活动率。无图运算复制或画像输入。
- **状态**　待迁移 → 分图。

### P-85 · 合并重复的值表或状态表通知

- **动作** 同一超节点内多次引用同一值表回退行或状态活动表行时，累积一个变化布尔值。退出时仅在该值为真时调用通知。分段时布尔值放入帧。
- **依据与条件** 同一个值回退行或同一个需表回退的状态出现至少两次。状态按声明索引计数，每个写口照常写入并判断变化。值只收集该节点生产的边界。NBA 从独立作用域发射。
- **约束** F54 P2、P3。通知的并集不能漏读者，不改写入顺序，也不以最终值覆盖中间的变化判断。
- **开关与默认** 无独立开关。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。`-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。
- **例子** 同节点按顺序有 `write(q,f,e0,d0)`、`write(q,f,e1,d1)`，`q,d0,d1` 为 8 位。两写若共享状态表行，则分别设置同一个 `f54_state_changed_N`，退出后通知该行一次。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`planPublication`、`coalescesPublication`、`appendPublications`、`buildShape`、`Lowering::publish`、`Lowering::write`。
- **是否固定与归属** 根据同节点的重复表行选择合并，可能添加布尔写和分支。收益依赖分区与变化率。无图运算复制和画像输入。
- **状态**　待迁移 → 分图。

### P-86 · 用同组同使能的相邻写建立共享守卫段

- **动作** 写超节点内，连续至少两个具有相同 `f54.state.write-group` 属性及相同使能 ValueId 的写口共用使能守卫，段内不再逐写读使能。分段形态先采样使能到帧或局部变量，后续片段复用。
- **依据与条件** 仅限 `NodeKind::Write` 的连续成员。写操作须有同一 `int64_t` 组 ID 和同一使能值。锁存写使能为 operand 0，非锁存写为 operand 1。组 ID、使能、写口相邻性任一断开即结束。
- **约束** F54 P1、P3、P4。组内写序按原节点；守卫段使能只采样一次，即使段内状态变化；写口的掩码和索引条件仍分别保留。
- **开关与默认** 无阶段三独立开关。局部计划缺少守卫记录时由 shape 重算。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。
- **例子** Write 节点内，`write(q,fire,en,d0)`、`write(q,fire,en,d1)` 相邻并共用组 7，`d0,d1,q` 为 8 位。生成一个 `if (en != 0)` 包住按原顺序分别判变的两次写。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `planGuardedWrites`、`writeGroupId`、`writeEnable`、`buildShape` 内 `lowerWrites`、`Lowering::groupWrite`、`Lowering::write`，`lib/transform/grhsim-stage3/local.cpp` 的 `NodePlanner::planRegions`。
- **是否固定与归属** 选出相邻写段并合并守卫，可能增加跨段临时值，无图运算复制，收益依赖使能活动与分区。
- **状态**　待迁移 → 分图。

### P-87 · 将专属生产者移入共享写守卫段

- **动作** 自节点尾向首，把只供同一共享段的单结果生产者移入该段守卫，按原拓扑次序执行。
- **依据与条件** 排除持久结果、不动点及有副作用的非状态读。所有使用者均在节点同段内且位置靠后，结果也不能为该段使能。状态读只允许在该状态的首条写位置不早于段开头时移动。
- **约束** F54 P1、P4。守卫外不可见被推迟结果。守卫内状态读先于可能更新其状态的写。
- **开关与默认** 有 P-86 共享段即尝试。优先使用局部守卫记录，缺少记录时由 shape 重算。`-effect-nodes` 直接 local pass 默认 1，F54 Python 与 Make 无独立转发。分段形态及三层默认见 P-92。
- **例子** 同一共享段中，8 位数据 `u=add(a,b)` 和 `v` 分别供同一状态 `q` 的两次相邻 `write(q,fire,en,u)`、`write(q,fire,en,v)`。若 `u` 的全部使用都在此段内且不持久化，就把其计算移到共享 `en` 守卫内并先于两次写。若 `a=read(s)` 也只供该段且段前无对 `s` 的写，则可一并移动。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`planGuardedWrites`、`buildShape` 的 `lowerWrites`、`emitProducer`；`lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planRegions`。
- **是否固定与归属** 变更执行区域，不复制运算。省下的执行数取决于使能真假频率及写分区，无画像输入。
- **状态**　待迁移 → 分图。

### P-88 · 将孤立写的宽数据构造移入写守卫

- **动作** 在共享段外，沿写口数据输入向上追独占生产者，移动宽复制链和至多一条末端构造。状态读留在原位，推迟的旧位置作为覆盖验证占位。
- **依据与条件** 适用于 Write 超节点内未归入共享守卫段的写口。每个候选结果宽 ≥128、非持久、唯一用途是指定写数据槽或后一复制的第 0 槽，且定义在节点内先于消费者。可移动 `assign`、`concat`、`arrayCreate`、`combArrayUpdate`、`replicate`、`mux`。遇到 `assign` 才继续向上追踪。
- **约束** F54 P1、P3、P4。保持写顺序，写口数据依赖仍引用在原位置采样的状态值。可见的结果不迁入。
- **开关与默认** 无独立开关，优先用 local 记录，缺少记录时由 shape 重算。`-effect-nodes` 直接 local pass 默认 1，F54 Python 和 Make 无独立转发。
- **例子** `q` 为 128 位状态，`t=concat(hi,lo)`，`hi,lo` 各 64 位；`u=assign(t)` 唯一供 `write(q,fire,en,u)`。将 `t,u` 移进 `en` 守卫并保持顺序。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `planGuardedWrites`、`dataOperand`、`buildShape` 内 `emitProducer`、`lowerWrites` 及 `Lowering::guardedWrite`。`lib/transform/grhsim-stage3/local.cpp` 的 `NodePlanner::planRegions`。
- **是否固定与归属** 按阈值、节点与独占使用条件选择延迟执行，不复制运算，省下的计算取决于使能活动率及分区。
- **状态**　待迁移 → 分图。

### P-89 · 连续数组写选择表驱动或非内联批

- **动作** 大节点或 NBA 状态写区间内，识别连续且 C++ 写体相同的数组写。相同形态的连续写可发成表循环，其余按函数操作数上限装入依次调用的 `noinline` 引用捕获 lambda。
- **依据与条件** 仅当当前节点或某一状态的 NBA 列表总操作数严格大于 `maxFunctionOps`。候选限有形状状态的连续写。非共享组从普通写口开始，遇共享段、需延迟计算数据的写口、外层缓存入口或段界截止。连续长度大于上限，或已分段且长度至少 2，才选批。共享组在同一守卫段及片段内连续收集，遇守卫缓存入口截止。替换持久池槽索引后，操作数名列表和生成写体均相同的最长子段，普通至少 8 行、共享至少 2 行才发成表。仅变化的槽索引入表，无变化列时用重复次数循环。其余每批最多 `maxFunctionOps` 条，表和普通批均用立即调用的 `noinline` lambda。
- **约束** F54 P2、P3、P4。保持原写序、各参数消费时机、写范围和变化通知；Compute 的事件门与共享使能仍在外面。
- **开关与默认** `-max-function-ops` 在直接 pass、F54 Python 和 Make 均默认 64 个原图操作。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。
- **例子** ROB r56 on `grhsim_Rob_tu309.cpp` 的 8 行 `static constexpr std::size_t write_rows[][2]` 从 `{84478,63,}` 到 `{84485,70,}`，每行从 `f54_storage_0[row[0]]` 取使能、`f54_storage_2[row[1]]` 取索引。数据槽 `f54_storage_1[1150]` 各行相同，写体直接引用。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `storageCell`、`Lowering::arrayWrite`、`Lowering::arrayWrites`、`Lowering::write`、`buildShape` 内 `lowerWrites`。
- **是否固定与归属** 依据写体、布局、区间长度与守卫选择布局，可能加运行时表读取和调用。无图写口复制，体量与执行收益依赖分区和活动率。
- **状态**　待迁移 → 分图。

### P-92 · 大超节点的函数分段

- **动作** 超节点保持一个活动位及事件门，节点内按原成员计数切片。切片后以发射语句中的实际引用判定局部值。跨片段值放进共同帧，仅在一段出现的值局部声明，未被引用的槽不声明。
- **依据与条件** 启用分段且成员数严格大于 `maxFunctionOps`。解码族绕过常规切片。逐成员在上限的倍数尝试结束片段，重复或空断点不记。共享守卫的生产者数达到上限时，采样前尝试切段，随后每满上限个生产者尝试断开。只有多个有效段尾或存在帧字段时登记分段。单条发射语句保持完整。
- **约束** F54 P1～P4。所有片段沿原顺序作为同一节点执行。跨片的共享写守卫只采样一次。已选择聚合的活动掩码和表通知在节点尾统一发布。
- **开关与默认** `-max-function-ops` 在直接 pass、F54 Python 和 Make 均默认 64 个原图操作。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。
- **例子** 65 成员的节点，成员 63 定义局部 `u=add(a,b)`，成员 64 做 `xor(u,c)`，`a,b,c,u` 为 8 位。开启后 `u` 进入帧；若成员 64 不读 `u`，且 `u` 仍供 63 所在片段其他语句，则在该片段声明。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `SegmentLocals::finish`、`segmentValues`、`buildShape` 中的 `lowerWrites`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `takeComputeBody`、`addCompute`，`lib/transform/grhsim-stage3/verify.cpp` 的 `verifyShape`。
- **是否固定与归属** 在带帧切片与一个函数体之间选择。无图运算复制，可增加参数、字段和调用，收益取决于分区及编译阈值，动态成本随活动率变化。
- **状态**　待迁移 → 分图。

### P-91 · 从常量密度选择解码查找结构

- **动作** 把已识别的互斥比较族的输入翻译成序号（0 表示无命中）。连续常量用偏移直接产生序号，带孔的密集常量用偏移查 `slots`，稀疏常量用压缩二叉树。
- **依据与条件** `input` 转为 `std::uint64_t`，按升序常量求跨度 `span=最大−最小`。`span < 2*行数` 为密集，连续时用偏移加一，有孔时用 `uint32_t` 槽表。两条路径都要求无符号 `offset <= span`，否则序号为 0。稀疏树按区间首尾异或的最高置位降序分叉，抵达叶后再比较完整常量。
- **约束** F54 P2。保持每个原相等比较的真假，只有变动的行发布。
- **开关与默认** 阶段三无独立密度参数，解码族由前段给出。
- **例子** `x` 为无符号 16 位，八个一位结果 `q_i=eq(x,c_i)` 使用同宽常量 `10,11,13,14,15,16,17,18`，符合 P-120 的最少八行条件。用 `offset=x-10` 和 `slots={1,2,0,3,4,5,6,7,8}`，`x=12` 的序号为 0，八个比较均为假。末行常量从 18 改成 100 时，跨度为 90，选择稀疏树。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`decoderLookup`、`lowerDecoder`。
- **是否固定与归属** 选择不同计算和数据结构，可能引入查表与比较。开销随命中分布、执行频率及布局变化，无实时画像。
- **状态**　待迁移 → 分图。

### P-90 · 选择宽写口的位段比较形态

- **动作** 标量 Logic 写和数组通用途径均在目的叶宽严格大于 64 位时先调用 `stateDiffers`，随后在变化分支内赋值。其余一般写先构造 `next` 再比较。由 P-64 选出的单叶直写始终对 `next != cell` 判变。
- **依据与条件** 标量宽写的数据和掩码位偏移为 0。数组通用途径按目的叶片计算数据、掩码位偏移。单叶或单叶广播填充的数据偏移为 0。无掩码且数据存储叶宽等于目的叶宽时，变化分支直接赋源叶。锁存写始终有掩码。
- **约束** F54 P2、P3。以同一有效掩码计算变化并更新，维持发布和写序。
- **开关与默认** 64 位为固定界限。`-aggregates` 直接 local pass 默认 1，F54 Python 和 Make 无独立转发。
- **例子** `write(q,fire,en,d)`，`q,d` 为 352 位，比较由 `next!=q` 换成 `stateDiffers<352,352>(q,d,0)`，有效差异才执行 `q=d`。若 `q,d` 为 32 位，先做窄位归一化再比较。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`Lowering::write`；运行时比较映射见 E-52。
- **是否固定与归属** 依据值宽与状态片选择先判差异或先构造候选值，可能增加逐字比较；实际成本随数据变化率和存储形态变化，无图运算复制与画像输入。
- **状态**　待迁移 → 分图。

### P-93 · 同型输入镜像的单叶条件写

- **动作** 对数组输入逐叶采样。若私有目标与一个公开输出复用存储，每个叶只在变化时写入；其他数组输入逐叶写并累计是否变化。两种形态均在采样完成后发布一次活动和值镜像。
- **依据与条件** 存在活动输出直写记录 `publication.direct`，输入有数组形状，且公开和私有 C++ 类型相同。叶按公开数组各轴展开，目的槽按扁平索引写入。标量输入总用比较后写。
- **约束** F54 P2。每次求值采样一次，数组任一叶变化都通告一次，避免漏标。
- **开关与默认** 无独立开关。活动驱动输出直接 cones 默认 0，F54 Python 省略时为 1，`F54_ACTIVITY_DRIVEN_OUTPUTS` 默认空。
- **例子** `in,out` 均为 `UInt<8>[4]` 且直连。采样每一叶后发射 `if (model_.out[i] != next) { model_.out[i] = next; input_changed = true; }`。未直写时，私有数组每叶走 `input_changed |= ...` 和赋值。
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

- **图结构与生成的 C++** 每个公开输入按私有类型归一化到持久槽。无形状值用 `next != destination` 判变；数组按后续维长的乘积从扁平叶号算各轴下标，逐叶清理，数组全体采完后通知一次。若有活动输出发布记录，同步镜像或置脏位。
- **条件与开关** 每次 eval 的输入阶段运行，活动行缺失则不通知。独立的数组写策略见 P-93，无输入开关。
- **例子** r60 `grhsim_LogPerfEndpoint_tu13.cpp`，1 位公开 `model_.reset` 与私有 `f54_storage_0[1]`。摘录 `const auto next = static_cast<std::uint8_t>(((model_.reset) & 0x1ULL));`、`if (next != f54_storage_0[1]) {`、`f54_storage_0[1] = next;`、`activateValue(0, ~std::uint64_t{0});`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `inputCode`、`clean`、`activation`、`portCell`、`buildShape`、`publishOutputs`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::valueChanged`、`buildSkeleton`、`addPublicApi`。
- **是否固定与归属** 固定应用端口类型、存储槽和活动行，写与通知不复制图运算，无画像或分区取舍。
- **状态**　已实现。

### E-72 · 公开输出转换和脏位扫描

- **图结构与生成的 C++** 镜像端口按公开类型转换，≤64 位有符号 Logic 先按实际位宽解释符号，数组逐叶还原原下标。延迟输出每 64 个源占用一个 `uint64_t` 脏字。收敛后 `std::exchange` 清字，按 `countr_zero` 选择置位，写该源的所有端口，再用 `dirty &= dirty - 1` 消掉最低置位。
- **条件与开关** 延迟布局由 P-82 选择，无延迟源时不建脏位数组。`F54_PROVENANCE` 缺省关，精确值 `1` 标注值来源，LogPerf Make 包装默认传 1。
- **例子** ROB r56 on `grhsim_Rob_tu324.cpp`，第 0 个脏字第 0 位关联无符号 1 位 `f54_storage_0[937]`。摘录 `auto dirty = std::exchange(f54_output_dirty_[0], 0);`、`switch (std::countr_zero(dirty)) {`、`case 0:`、`model_.io__DOT__enq__DOT__canAccept = static_cast<bool>(f54_storage_0[937]);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `outputCode`、`signedValue`、`portCell`、`publishOutputs`、`mirrorOutputs`、`lowerDeferredOutputs`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`、`buildSkeleton`。
- **是否固定与归属** 固定转换已定的公开表示和发布计划，无画像、活动率或分区取舍，无图运算复制。
- **状态**　已实现。

### E-73 · 发射已选的值变化检测与活动通知

- **图结构与生成的 C++** 普通局部值赋给目的槽。有通知的 Compute 边界按 P-83 已选的掩码或分支方式实现比较保存，并按 P-84／85 的聚合计划写活动字或调用表通知。固定点体比较结果并 OR 到 `changed`。Event 只用自己的局部存储时按普通赋值。
- **条件与开关** Event 与 Compute 共用存储时可发既定边界通知，Output 和独立 Event 槽走普通存储路径。动态计数只标有超节点且目的地为该结果的 Compute 持久槽时的变化。`-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。 `-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。
- **例子** r60 `grhsim_LogPerfEndpoint_tu51.cpp`，将 65 位中间量 `f54_l_438225` 的低 64 位发布给 `f54_storage_1[8286]`，摘录 `auto next = static_cast<std::uint64_t>((f54_l_438225 >> 0));`、`const auto change_mask = -static_cast<std::uint64_t>(next != f54_storage_1[8286]);`、`f54_storage_1[8286] = next;`、`f54_active_mask_7901_1006 |= change_mask & 1048576ULL;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::publish`、`appendPublications`、`publishOutputs`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::markComputeActive`、`ActivityPlan::valueChanged`、`ActivityPlan::valueTableChanged`、`addActivity`。
- **是否固定与归属** 发射按已选比较方式及目标活动位落实，无图运算复制，形态取舍另见 P-83～85。
- **状态**　已实现。

### E-74 · 守卫下的就地标量写与状态通告

- **图结构与生成的 C++** 在节点事件门已经通过后，写口判各自使能及可选掩码。锁存写无独立 fire 操作数，使能位于第 0 槽。无掩码把数据作候选，有掩码把保留部分与数据覆盖部分 OR 合成。仅变化时写状态、置读者和其他写者的活动、按计划续轮。已合并使能的写口消费共享守卫。
- **条件与开关** 起始守卫取写使能，可选的标量掩码须非零，共享守卫内省去逐口使能判断。窄值先归一化并比较，宽形态见 P-90。变化的标量状态写会同时计 `touchedScalarStateCount` 和 `touchedWriteCount`。`-elide-perf-counters` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ELIDE_PERF_COUNTERS` 默认空。动态计数开启时保留计数。 `-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。
- **例子** r60 `grhsim_LogPerfEndpoint_tu234.cpp`，使能 `f54_storage_0[13701]`，数据及状态各 64 位。摘录 `if ((f54_storage_0[13701] != 0)) {`、`const auto next = static_cast<std::uint64_t>(f54_storage_1[34760]);`、`if (next != f54_state_0[24639]) {`、`f54_state_0[24639] = next;`。该写的旧续轮路径还设置 `changed = true;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `writeEnable`、`dataOperand`、`Lowering::write`、`Lowering::groupWrite`、`Lowering::guardedWrite`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::stateChanged`。
- **是否固定与归属** 固定实现图的使能、数据、掩码和计划的发布，写入与活动通知无图运算复制、画像或分区取舍。
- **状态**　已实现。

### E-75 · 地址化数组写、填充与聚合变化通告

- **图结构与生成的 C++** 数组索引逐轴校验上界，按行主序求扁平偏移。已决定的直接单叶形态以 `auto& cell` 写一个叶。通用路径对残余子数组从基址连续迭代，按数据与掩码存储类型取叶或移位构造，每个实际变化的叶被更新。填充口可复用标量数据。范围多于一叶时，累积 `write_changed` 后发布状态。
- **条件与开关** 仅索引写口取第 2 槽到数据槽前为索引，数据为最后一项，有掩码时数据在倒数第二项。行首为扁平部分地址乘剩余叶数。数据或掩码来自位串时以目的叶宽取位偏移，整叶广播 Fill 的数据偏移为 0。有掩码时须至少一位有效。仅变化后的数组写计一次 `touchedWriteCount`。`-elide-perf-counters` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ELIDE_PERF_COUNTERS` 默认空。动态计数开启时保留计数。 `-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。
- **例子** ROB r56 on `grhsim_Rob_tu226.cpp`，352 个 1 位叶的 `f54_state_0[0]`，索引 `f54_storage_2[63]`，新叶值 `f54_storage_0[25810]`，使能 `f54_storage_0[84478]`。摘录 `auto& cell = f54_state_0[0][(0 * 352 + static_cast<std::size_t>(f54_storage_2[63]))];`、`const auto& next = f54_storage_0[25810];`、`if (next != cell) {`、`cell = next;`。同一文件的 352 叶更新出现 `bool write_changed = false;` 和 `auto& cell = f54_state_0[0][base + i];`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `address`、`dataOperand`、`Lowering::write`、`Lowering::arrayWrites`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::stateChanged`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `any`、`stateDiffers`。
- **是否固定与归属** 对已确定的写范围和存储格式遍历并通知，不新增或复制图写口，发射层无画像或分区取舍。
- **状态**　已实现。

### E-76 · 已剥离写口的 NBA 发射

- **图结构与生成的 C++** 已列入 `schedule.states[i].nba` 的写口在所属状态的 NBA 语句批里执行，取持久 Compute／Event 操作数，非锁存写在写守卫前加 `fire != 0`。写成功走无 Compute 写者位置的状态通告，不在 Compute 里消费活动位。
- **条件与开关** 依状态内原顺序与已持久化的操作数发射。NBA 成功修改状态在传统和精确模式下均请求下一轮。批选择见 P-89。`-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。
- **例子** `a,b` 为 8 位状态，互换时前段剥离 `write(a,fire,en,oldB)`。进入形状前 `oldB` 已由 Compute 发表，生成守卫为 `if ((fire != 0) && (en != 0))`，只在数据变化时更新 `a`。已有 F54 R54 `regression-final/reference/directed/exchange/model/grhsim_top_tu0.cpp` 中事件、使能、数据槽分别为 `f54_storage_0[4]`、`f54_storage_0[3]`、`f54_storage_0[2]`。函数 `nba_state_0` 摘录 `if ((f54_storage_0[4] != 0) && (f54_storage_0[3] != 0)) {`、`if (next != f54_state_0[0]) {`、`f54_state_0[0] = next;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape` 内 `lowerWrites`、`Lowering::write`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::stateChanged`、`addNba`、`addPublicApi`。
- **是否固定与归属** 固定按分图给出的剥离成员加火门并保持写序，无画像或分区取舍，无运算复制。
- **状态**　已实现。

### E-77 · 对解码结果仅清除旧槽、设置新槽

- **图结构与生成的 C++** 已有比较族及选择序号时，结果槽连续保存在同一池。序号 0 代表无命中。序号变化时清旧行并设新行，每个修改的行按预先排列的活动字区间发布，按配置写镜像或脏位，必要时请求 Event 重采样。
- **条件与开关** `node.decodeFamily` 需要同池连续的持久 `std::uint8_t` 结果槽。若家族任一目标字有后向位，读者表均带 `backward`；有任一重采样行时才发 `resample[]`。序号变化在动态计数下置 `f54_count_changed`。`-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。 `-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。
- **例子** ROB r56 on `grhsim_Rob_tu89.cpp`，族号 8，结果自 `f54_storage_0[35698]` 开始。若序号从 2 到 7，逻辑清除第 1 行、设置第 6 行。摘录 `auto& previous = f54_decode_selected_[8];`、`f54_storage_0[35698 + row] = value;`、`if (previous != 0) publish(previous - 1, 0);`、`if (selected != 0) publish(selected - 1, 1);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `planDecoder`、`lowerDecoder`、`publishOutputs`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::valueMasks`、`ActivityPlan::markActive`、`addActivity`，`lib/transform/grhsim-stage3/verify.cpp` 的 `verifyShape`。
- **是否固定与归属** 直接消费已规划的存储列、命中序号和活动掩码，无额外图运算、复制、画像或分区选择；查找结构另见 P-91。
- **状态**　已实现。

### E-78 · 不动点体的成员引用和变化反馈

- **图结构与生成的 C++** `fixedPoint` 从 `bodyGraph` 取封装子图，逐一把父图操作数复制到子图输入槽，发固定点函数调用，再把子图输出发布给对应结果。子图有阶段专属槽，逐次迭代检测并累计各结果变化。
- **条件与开关** 按父图操作数／结果和子图端口的各自顺序对应。找不到 `bodyGraph` 即报错，子图中全部 Logic 值须为二态。形态无独立开关，迭代轮数见 E-15。
- **例子** F54 R53 `fixed-point-review/original/model/grhsim_top_tu0.cpp`，1 位输入 `f54_storage_0[0]` 进入反馈体的 `v_1`，结果取 `v_3`。摘录 `f54_fixed_c_1_v_1 = f54_storage_0[0];`、`f54_fixed_c_1();`、`changed |= next != f54_fixed_c_1_v_3;`、`f54_fixed_c_1_v_3 = next;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `makeOperation`、`fixedName`、`requireTwoState`、`addScopedValues`、`addField`、`addAssembly`、`Lowering::publish`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addFixedPoints`。
- **是否固定与归属** 固定发射现有反馈封装和逐次迭代的变化检查，无额外图运算或复制，无画像、分区取舍。
- **状态**　已实现。

### E-79 · 写入固定初值、范围填充或确定的随机初值

- **图结构与生成的 C++** 常量以状态总类型解析并存入。Fill／Random 的数组初始化遍历 `[start,start+count)`；默认 `start=0`、`count=叶数−start`。随机窄叶清理到叶宽，宽叶按 `shift=0,64,…<叶宽` 拼接随机字后赋给叶。
- **条件与开关** `start > 叶数` 或 `count > 叶数−start` 报错。标量 Fill／Random 输出一条写，数组按范围循环。`init.random` 可使 Fill 取随机值；有 seed 的记录用局部 `rng`，其余用运行时 RNG。无独立开关，文件初始化见 E-51。
- **例子** F54 R54 `regression-final/runtime/model/grhsim_top_tu0.cpp` 的 4 叶无符号 8 位状态数组，填充值 0。摘录 `for (std::size_t i = 0; i < 4; ++i) {`、`f54_state_1[0][i] = static_cast<std::uint8_t>(((0x0ULL) & 0xffULL));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `addState`、`literal`、`clean`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `nextRandom`、`Runtime::random`、`Runtime::reset`。
- **是否固定与归属** 固定实现明确的初始化种类和范围，无画像、活动率、分区选择或运算复制。
- **状态**　已实现。

### E-80 · 发射既定的局部别名、装载与谓词缓存

- **图结构与生成的 C++** 按 LocalPlan 的规范值别名寻找已定存储。按首位置声明 `const auto f54_load_…` 和 `const bool f54_condition_…` 给对应操作数或谓词复用，缓存跟随已定守卫。分段时按 P-92 的寿命结果使用帧或单个片段内槽；来源追踪记录缓存消费者。
- **条件与开关** 直接 local pass 的 `-loads`、`-selects` 均默认 1，F54 Python 与 Make 无独立转发。来源由 `F54_PROVENANCE` 控制，未设置时关，精确值 `1` 开，LogPerf 包装默认传 1。
- **例子** r60 `grhsim_LogPerfEndpoint_tu98.cpp`，无符号 8 位选择数据槽 `f54_storage_0[12259]` 和 `f54_storage_0[12260]`，选择条件为 `f54_storage_0[3]`。摘录 `const auto f54_load_365929 = f54_storage_0[12259];`、`const bool f54_condition_5 = (f54_storage_0[3] != 0);`、`f54_l_1171274 = static_cast<std::uint8_t>((f54_condition_5 ? f54_load_485978 : f54_load_365929));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::value`、`Lowering::predicate`、`Lowering::storage`、`SegmentLocals::finish` 以及 `buildShape` 内 `emitCache`、`lowerWrites`，`include/transform/grhsim-stage3/local.hpp` 的 `LocalNode::canonical`。
- **是否固定与归属** 固定消费前置的缓存与别名安排，沿已定作用域发射，无图运算复制、画像或独立的分区取舍。
- **状态**　已实现。

### E-81 · 将事件门检测器列表发射为逻辑或

- **图结构与生成的 C++** 已定的超节点门引用各 `edgeDetect` 的 Event 结果，逐一与零比较并用 `||` 相连。门为空时结果为 `true`。后续按既定调度计划把门值用于活动字筛选。
- **条件与开关** 以 Schedule 的检测器列表为准，无独立开关。
- **例子** F54 R54 `regression-final/traces/event-staged/event/1/model/grhsim_top_tu0.cpp`，两个 1 位边沿脉冲存于 `f54_storage_0[51]` 和 `f54_storage_0[52]`。活动字筛选表达式的一项是 `(((f54_storage_0[51] != 0) || (f54_storage_0[52] != 0)) ? 0x8000000000000ULL : 0ULL)`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `gate`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addCompute`。
- **是否固定与归属** 固定写出已定事件门，保持 P1–P2，无图运算复制、画像或分区取舍。
- **状态**　已实现。

### P-45 · 串接值采用元素表示

- **动作** 将可分道的宽位串改为等位宽的扁平叶数组表示。沿 `assign` 和 `concat` 的所有用户递归推导共同叶宽，后续相应操作可以直接传递元素。
- **依据、条件与约束** 仅 Logic，位串宽度 >64 位，有 `assign` 或 `concat` 定义且有用户，排除外部端口、输出、inout。定义为 `assign` 时源须为同总宽 Logic；用户仅 `assign` 或 `concat`，`assign` 用户的结果须同总宽。递归所得用户叶宽须一致、非零且整除原宽。已有 Logic 数组直接给出其叶宽。固定点内图不参与。保持位序和跨边界语义（F54 P1、P2）。
- **是否固定与归属** 取舍，待迁往分图。无图运算复制，改变复制、打包和解包的数量。实际执行量取决于用户、分区与活动次数，且同时改变存储和边界形态。
- **开关与默认** 无，满足条件即用元素表示。
- **例子** `t : UInt<128> = concat(high:UInt<64>, low:UInt<64>)`，唯一用户 `a : UInt<64>[2] = assign(t)`。原 `t` 是 `unsigned _BitInt(128)`，改为 `std::array<std::uint64_t, 2>`，叶 0 传 `low`、叶 1 传 `high`，后续 `assign` 可直接用元素。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `ElementPlanner::run`、`ElementPlanner::width`、`storageType`、`buildShape`、`localValues`、`segmentValues`、`Lowering::pure`、`Lowering::assembly`。
- **状态**　待迁移 → 分图。

### S-31 · 已知范围的地址折叠与检查省略

- **匹配与结果** 将读索引中的范围内常量折叠为常数偏移；对带已在界内标记的动态索引省略检查。有符号状态数组读的边界语义见 E-40。
- **条件** 按轴取属性，缺项分别视为非常量和未证明。常量仅在 `0 <= c < limit` 时折进偏移，即使同轴未标界内也省检查；否则走动态路径，`readInBoundsAttr` 的值恰为 1 才省检查。`limit` 通常为轴长，有符号状态数组索引的上限见 E-40。每轴步长是后续维长之积，步长为 1 省乘法，常量偏移为 0 省加法。
- **是否固定与归属** 固定规则式取舍，待迁往化简。移除运算，不复制，与画像、活动率、分区无关，选择已知等价的简式。
- **开关与默认** 无，依据图上已有属性。
- **例子** `sliceArray(a:UInt<8>[4][8], i:UInt<2>, j=3)`，`i` 标有界。从检查 `i < 4 && j < 8` 后取 `a[i*8+j]`，到直接取 `a[static_cast<std::size_t>(i)*8+3]`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `appendReadIndexes`、`readAddress`，`Lowering::pure` 内 `indexed` 及 `Lowering::projectedRead`。
- **状态**　待迁移 → 化简。

### S-32 · 从移位量位宽证明不会越界

- **匹配与结果** 动态移位或动态切片的移位量最大值一定小于运算宽度时，从守卫和越界结果改为直接移位。
- **条件** `shiftWidth < 32 && (1ULL << shiftWidth) <= width`，两个宽度均以位计。左移 `width=max(源宽, 结果宽)`，逻辑右移、算术右移、动态切片用源宽。证明按位移操作数的无符号位模式取上界。
- **是否固定与归属** 固定规则式取舍，待迁往化简。省比较和分支，无复制，无画像、活动率、分区依赖，在等价形态中选择。
- **开关与默认** 无。
- **例子** `r:UInt<32> = lShr(x:UInt<32>, s:UInt<5>)`。生成的移位子表达式为 `(static_cast<std::uint32_t>(x) >> static_cast<unsigned>(s))`。若 `s:UInt<6>` 则另生成 `s < 32 ? … : 0`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **状态**　待迁移 → 化简。

### S-33 · 折掉无重叠静态切片

- **匹配与结果** 静态切片与源范围无交集时，位串发布 `0`，有元素形状时发布目标私有数组类型的 `{}`。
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
- **依据、条件与约束** `Lowering::arrayRead` 对无形状结果直读单叶。有形状结果的叶数 `type.width / type.leafWidth()` ≤16 时展开，>16 时借用。地址带守卫才生成越界零行；长行的零行由 lambda 内的 `static const` 数组提供。指针只用于当次发布，局部及跨段存储复制实际叶，持久槽可先比较再复制。保持 F54 P1、P2、P4。
- **是否固定与归属** 取舍，待迁往分图。改变叶装载和物化位置。局部槽中的长行在发布时复制，持久发布可先和借用源比较再复制。收益受分区及活动率影响。
- **开关与默认** 无。
- **例子** `row = sliceArray(a:UInt<8>[4][17], i:UInt<3>)`，选 `i < 4 ? a.data() + i*17 : zero.data()`。尾维 16 时发射 `std::array<std::uint8_t,16>{a[i*16], a[i*16+1], …, a[i*16+15]}`，越界为同型零数组。ROB r56 `grhsim_Rob_tu210.cpp` 摘录长行借用 `const auto* next = f54_l_1017058.data() + (0);`，`std::copy(next, next + f54_l_6609158.size(), f54_l_6609158.begin());`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`Lowering::projectedRead`、`Lowering::arrayRead`、`Lowering::publish`、`readOrZero`、`cellAt`。
- **状态**　待迁移 → 分图。

### P-47 · 元素投影展开或调用位段复制

- **动作** 在元素形态的赋值、静态切片、数组状态读的打包中，在逐叶装载、移位、遮罩和拼接，与零初始化临时量加 `f54_runtime::copyBits` 之间选择。拼接单个数组操作数到位串时也有展开分支。
- **依据、条件与约束** 两端须是 Logic，叶宽各 ≤131072 位，目标叶数和源覆盖叶数各 ≤16。源覆盖叶数为 `(from % sourceLeaf + count + sourceLeaf - 1) / sourceLeaf`（整数除法）。`assign` 的展开使用两端总宽较小值，回退传目标总宽；`sliceStatic` 使用重叠范围；有索引的状态行读在无形状结果宽大于源叶时打包。`concat` 的数组操作数展开另要求原生位串结果、源叶数 ≤16、源叶宽 ≤131072 位。
- **是否固定与归属** 取舍，待迁往分图。选择显式生成运算还是运行时循环，影响生成体量和动态开销，收益受执行频率及分区影响，无源图运算复制。
- **开关与默认** 无。
- **例子** `sliceStatic(a:UInt<8>[4], sliceStart=4) -> UInt<16>` 展开源叶 0 的高 4 位、叶 1 和叶 2 的低 4 位。若 `a:UInt<8>[32]` 且结果为 `UInt<132>`，覆盖 17 叶，发射 `f54_runtime::copyBits(sliced, 132, 0, a, 8, 4, 132);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `inlineProjection`、`projectNative`、`Lowering::pure`、`Lowering::assembly`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`、`getWord`、`putWord`。
- **状态**　待迁移 → 分图。

### P-48 · 位串拼接的平铺、字内汇聚与配对树

- **动作** 从按低位到高位的全宽移位或运算，选择先形成相邻配对树，或先汇聚成 64 位字再移入原生宽结果。
- **依据、条件与约束** 位串结果宽 >4096 且 ≤131072 位、所有操作数均为位串时先用配对树，每级结合相邻高低项，奇数尾项直接晋级。其他位串结果宽 >64 且 ≤131072 位、操作数至少 64 个且均为 ≤64 位位串时，按低位起汇聚为 64 位字，跨字携带剩余高位。其余走平铺或逐操作数的元素转换。
- **是否固定与归属** 取舍，待迁往分图。重组并可能增加窄运算、中间量，减少全宽操作；依据是静态宽度和元数，执行收益取决于活动率，形态会改变函数体量与分区成本。
- **开关与默认** 无，两阈值直接生效。
- **例子** 拼接 `(a[0],…,a[64])`，每项 64 位，结果 4160 位，先如 `unsigned _BitInt(128) t0 = (static_cast<unsigned _BitInt(128)>(a[0]) << 64) | static_cast<unsigned _BitInt(128)>(a[1]);`。若 65 项都是 2 位，则先把各项累入 64 位的字，依次并入结果的偏移 0、64、128。F54 R54 `regression-final/reference/directed/very-wide/model/grhsim_top_tu0.cpp` 的真实配对以 `f54_l_4:UInt<79199>` 为高部，`f54_storage_0[0]:UInt<64>` 为低部，生成 `const unsigned _BitInt(79263) f54_c_assembly_2_part_0 = (static_cast<unsigned _BitInt(79263)>(f54_l_4) << 64) | static_cast<unsigned _BitInt(79263)>(f54_storage_0[0]);`。同一组产物中的 `regression-final/reference/directed/native-wide-concat/model/grhsim_top_tu0.cpp` 汇聚低 3 位 `f54_storage_2[0]` 和其上的 64 位 `f54_storage_1[0]`，实际写出 `f54_c_assembly_2_word |= static_cast<std::uint64_t>(f54_storage_1[0]) << 3;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`。
- **状态**　待迁移 → 分图。

### P-49 · 重复叶的汇编改为填充

- **动作** `concat` 或 `arrayCreate` 输出选用元素形态时，把同一叶值的多个逐元素赋值改为一次 `.fill`。
- **依据、条件与约束** `concat` 或 `arrayCreate` 的目标存储有形状，操作数非空且各项为同一 ValueId。源存储必须是位串，宽度等于目标叶宽，重复数等于目标总宽除以源宽。保持所有叶的位模式。
- **是否固定与归属** 取舍，待迁往分图。源图不复制，但由多条发射语句改为库填充。效果随叶数组形态、编译和活动率变化，元素表示本身由分图形态决定。
- **开关与默认** 无。
- **例子** `arrayCreate(x:UInt<8>, x, x, x) -> UInt<8>[4]` 从 `bits[0]=x; bits[1]=x; bits[2]=x; bits[3]=x;` 合成 `bits.fill(x);`。ROB r56 `grhsim_Rob_tu65.cpp` 摘录 `f54_c_assembly_5312858.fill(f54_load_4973635);`，目标是 352 项的 `std::array<std::uint64_t, 352>`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`。
- **状态**　待迁移 → 分图。

### P-50 · 大参数系统任务改用描述符表

- **动作** 将逐实参发出的 `arg` 初始值列表替换为静态来源表、运行时池基址和调用方提供的描述符缓冲区。
- **依据、条件与约束** `opOperands().subspan(2)` 的长度加可选 `sim::kLiteralFormat` 存在位，和 ≥128 时用表，运行时格式操作数已经计在 `subspan(2)` 内。按基址表达式去重，`f54_storage_N[k]` 用池基址和槽号，其他值用自身地址和槽 0。按 Logic、String、Real 选择装载函数。监视器和 strobe 从 Output 作用域读（F54 P5）。
- **是否固定与归属** 取舍，待迁往分图。运行时可能增加间接装载，无图运算复制，收益依赖任务次数和可共享存储的分区，静态阈值选择参数形态。
- **开关与默认** 无。
- **例子** `$write(fmt, x0, …, x126)`，格式为字面量且有 127 个 `UInt<8>` 值，得到 `ArgumentSource task_sources[]` 与 `Argument task_values[128]`，随后 `collectArguments(task_values, task_bases, task_sources, 128)`。只有 126 个同型值时以多个 `arg(x_i, 8, false)` 组成初始值列表。r60 `grhsim_LogPerfEndpoint_tu242.cpp` 摘录 `f54_runtime::collectArguments(task_values, task_bases, task_sources, 2001);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemTask`、`Lowering::taskArgumentTable`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `collectArguments`、`loadBitArgument`、`loadStringArgument`、`loadRealArgument`。
- **状态**　待迁移 → 分图。

### P-51 · 数组常量的零初始化、填充与列举

- **动作** 数组常量全零时用值初始化；所有叶相同且非零时用立即调用的 lambda 填充；其余低叶向高叶逐项列举。
- **依据、条件与约束** 目标存储带数组形状，逐个比较已按总宽解析并二态化的叶。全零优先于均一判定，其他常量按低叶到高叶列举。
- **是否固定与归属** 取舍，待迁往分图。选择生成形态并可能引入临时数组和运行时填充。没有图运算复制，实际开销取决于存储在何处及其执行频率。
- **开关与默认** 无。
- **例子** `constant(UInt<8>[4], 32'h03030303)` 产生 `[] { std::array<std::uint8_t, 4> data; data.fill(static_cast<std::uint8_t>(((0x3ULL) & 0xffULL))); return data; }()`，若位模式为 `32'h04030201` 则列出叶 1、2、3、4。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `literal(std::string_view, const LogicalType&)`。
- **状态**　待迁移 → 分图。

### P-52 · 选择拼接操作数的叶搬运形态

- **动作** 拼接结果已采用元素表示时，逐操作数选择直接赋叶、复制连续叶或复制位段。
- **依据与条件** 从最低位操作数开始累积位偏移。偏移为目标叶宽的整数倍且源存储叶宽等于目标叶宽时，位串源赋一个叶，元素源用 `std::copy` 从该叶开始写入。其他元素结果拼接项使用 `copyBits`，以位计的复制宽度为该源总宽。位串结果中对数组操作数的展开另见 P-47。
- **约束** 保持拼接的低位到高位顺序和每项的位宽。
- **是否固定与归属** 叶搬运的选择依赖存储形态及对齐关系，影响执行的拷贝操作与函数体量，归分图。
- **开关与默认** 无独立开关，消费 P-45 的表示选择。
- **例子** ROB r56 on 的 `grhsim_Rob_tu131.cpp` 中，`f54_storage_34[0]` 是 352 位低部，其上的一叶数组 `f54_l_6041336` 拷入叶 1。代码为 `f54_c_assembly_6486422[0] = f54_storage_34[0];` 及 `std::copy(f54_l_6041336.begin(), f54_l_6041336.end(), f54_c_assembly_6486422.data() + 1);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `storageType`、`Lowering::assembly`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`。
- **状态** 待迁移 → 分图。

### E-31 · 存储和端口类型

- **图结构与生成的 C++** 已定 Logic 形态按叶宽映射。内部 1–64 位取能容纳的最小 `std::uint8_t/16_t/32_t/64_t`，运算上下文至少 32 位。内部 65–131072 位用精确位宽的 `unsigned _BitInt(N)`，更宽用关闭表达式模板的 `f54_types::LargeBits`。私有 Logic 数组扁平为 `std::array<叶类型, 总位宽/叶宽>`。公开 Logic 数组按轴嵌套，窄无符号 1 位为 `bool`、窄有符号为对应的 `std::intN_t`，公开原生宽值进位到 64 位的倍数并用无符号承载。Real、String 分别用 `double`、`std::string`。
- **条件与开关** 根图及被发射的固定点体和状态声明拒绝四态 Logic。`buildShape` 在整个设计内按各 Logic 值的叶宽统计已进位的原生宽度，在当前调度内按状态叶宽统计精确原生宽度。所需宽度超过 64 才在公开头检查 `__BITINT_MAXWIDTH__`，任一值或状态需要 `LargeBits` 时包含对应头。无独立开关。
- **是否固定与归属** 固定发射。位宽分界是 C++ 类型对应关系，无图运算增加、复制、画像、活动率或分区选择。元素表示的选择另见 P-45。
- **例子** LogPerfEndpoint 的私有局部 `UInt<65>` 使用精确宽度，公开宽值向上对齐。以下公开片段对应 128 位宿主类型。
  - r60 `grhsim_LogPerfEndpoint_tu51.cpp` 摘录 `unsigned _BitInt(65) f54_l_438222{};`
  - r60 `grhsim_LogPerfEndpoint.hpp` 摘录 `unsigned _BitInt(128) perfCnt_bore_1640{};`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `storageType`、`largeWidth`、`uintType`、`portableScalarType`、`publicType`、`privateType`、`requireTwoState`、`buildShape`、`addState`、`makeOperation`，`include/transform/grhsim-stage3/shape.hpp` 的 `nativeWidthLimit`，`lib/emit/grhsim-stage3/writer.cpp` 的 `renderHeader`、`writeModel`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `largeBitsHeader`。
- **状态** 已实现。

### E-32 · 常量、位宽清理与标量赋值

- **图结构与生成的 C++** ≤64 位常量发出十六进制 `ULL`，原生宽常量以非零 64 位段移位合并，原生宽零常量转换为目标类型。超宽常量用十六进制字符串构造。String 显式保留字节长度，引号和反斜杠转义，其他非可见 ASCII 字节用三位八进制。Real 须由 `from_chars` 消费完整文本。标量有符号 Logic 源向更宽目标赋值时先按源宽解释符号。结果 <64 位通常掩码后转换，原生 ≥64 位靠转换，超宽用 `modulo`，已证窄值见 S-63。
- **条件与开关** `'1` 填满目标宽度，`'0` 及独立的 X/Z/? 等按零，其他 Logic 字面量先设有符号性、调整到目标宽度，再清未知位。`signedValue` 的原生符号解释用精确宽度 `_BitInt`，唯 1 位用 `(-static_cast<int>(x))`。超宽双向转换每段 64 位，`signedBits` 最高位为 1 时减 `1 << width`。无开关。
- **是否固定与归属** 固定发射。把已知语义和位宽写成对应宿主表达式，没有额外图运算、复制、负载画像、活动率、分区或形态决定。数组常量变体见 P-51。
- **例子** 1 位状态的常量初始值零，在 F54 R54 `regression-final/hdlbits/event-staged/106/model/grhsim_top_module_tu0.cpp` 为 `f54_state_0[0] = static_cast<std::uint8_t>(((0x0ULL) & 0x1ULL));`。r60 `grhsim_LogPerfEndpoint_tu51.cpp` 的标量赋值为 `f54_l_56577 = static_cast<std::uint64_t>(f54_state_0[7229]);`，数据操作数为 `f54_state_0[7229]`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `hexWord`、`quoteCpp`、`stringView`、`literal`、`parseBits`、`mask`、`clean`、`signedValue`、`logicValue`、`asLarge`、`narrowLarge`、`Lowering::pure`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `modulo`、`signedBits`、`fromNative`、`toNative`。
- **状态** 已实现。

### E-33 · 加减乘与逐位运算

- **图结构与生成的 C++** Logic 二元 `add/sub/mul/bitAnd/bitOr/bitXor/bitXnor` 对应 `+ - * & | ^ ~(a^b)`，`bitNot` 直接发 `~(a)`。二元逻辑位宽取两个输入和结果的最大值，两输入都有符号时先按源宽解释符号，并在该工作宽使用无符号原生类型做运算。超宽路径用 `LargeBits` 表示和运算，发布时按结果清理。
- **条件与开关** `binary` 以左操作数的 `ValueType::Logic` 选类型转换路径。非 Logic 直接使用 C++ 运算符。原生无符号算术承载类型至少 32 位，超过 64 位才精确使用 `_BitInt`，超过 131072 位走 `LargeBits`。无独立开关。
- **是否固定与归属** 固定发射。运算符与宽度由已有模式确定，无图运算增加或复制，与画像、活动率和分区无关。
- **例子** `f54_l_438225 = add(f54_l_438222:UInt<65>, f54_l_438224:UInt<65>)`。r60 `grhsim_LogPerfEndpoint_tu51.cpp` 摘录 `f54_l_438225 = static_cast<unsigned _BitInt(65)>((static_cast<unsigned _BitInt(65)>(f54_l_438222) + static_cast<unsigned _BitInt(65)>(f54_l_438224)));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure` 内 `binary` 和 `unary`、`logicValue`、`signedValue`、`uintType`、`narrowLarge`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `signedBits`、`fromNative`、`toNative`、`modulo`。
- **状态** 已实现。

### E-34 · 除法和取余护零

- **图结构与生成的 C++** Logic 的 `div/mod(lhs, rhs)` 映射为 `rhs == 0 ? 0 : lhs / rhs` 或 `%`，以两个输入与结果的最大宽度计算。双方均有符号时额外加 1 位且保留有符号，覆盖最小数除以 -1 的情况。非 Logic 二元使用直接的 C++ 运算。
- **条件与开关** `binary` 按左操作数类型进入 Logic 路径，右操作数按公共工作宽转换后作为零检查与运算的除数。双方有符号且两个输入和结果的最大宽度恰为原生上限时，加一位会选 `LargeBits`。非 Logic 直接发 C++ 除法或取余。无开关。
- **是否固定与归属** 固定发射。比较和守卫是该语义的宿主实现，未增加或复制图运算。无画像、活动率、分区和结构选择。
- **例子** `div(f54_storage_1[28744]:UInt<64>, f54_load_289253:UInt<64>)`。r60 `grhsim_LogPerfEndpoint_tu87.cpp` 摘录 `f54_l_948430 = static_cast<std::uint64_t>((static_cast<std::uint64_t>(f54_load_289253) == 0 ? 0 : (static_cast<std::uint64_t>(f54_storage_1[28744]) / static_cast<std::uint64_t>(f54_load_289253))));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure` 内 `binary`、`logicValue`、`signedValue`、`narrowLarge`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `signedBits`、`fromNative`、`toNative`。
- **状态** 已实现。

### E-35 · 二态关系比较

- **图结构与生成的 C++** `eq/caseEq/wildcardEq`、`ne/caseNe/wildcardNe` 各对应 `==`、`!=`，`lt/le/gt/ge` 直接发出其关系运算符。Logic 比较宽度由两个操作数决定，两者都有符号才比较有符号，比较的输出宽度不参与扩宽。
- **条件与开关** 左操作数为 Logic 时，工作宽度为 `max(左宽, 右宽, 1)`。原生无符号承载类型至少 32 位，原生有符号工作宽至少 2 位，有符号 1 位源用取负解释为 0 或 −1。工作宽度 >131,072 时用 `LargeBits`，有符号时按源位宽解释符号位。比较结果按发布路径处理。左操作数为非 Logic 时直接比较宿主操作数。无独立开关。
- **是否固定与归属** 固定发射。无图运算增加或复制，无画像、活动率、分区或布局选择。
- **例子** `ge(f54_storage_2[2011]:SInt<11>, f54_load_4872954:SInt<11>)`。ROB r56 `grhsim_Rob_tu117.cpp` 摘录 `auto next = static_cast<std::uint8_t>((static_cast<signed _BitInt(11)>(static_cast<signed _BitInt(11)>(f54_storage_2[2011])) >= static_cast<signed _BitInt(11)>(static_cast<signed _BitInt(11)>(f54_load_4872954))));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure` 内 `binary`、`logicValue`、`signedValue`、`uintType`、`Lowering::publish`，`include/transform/grhsim-stage3/shape.hpp` 的 `nativeWidthLimit`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `signedBits`、`fromNative`。
- **状态** 已实现。

### E-36 · 逻辑运算和归约

- **图结构与生成的 C++** `logicNot(a)` 用 `!a`，`logicAnd/Or(a,b)` 对已存操作数用 `(a != 0) &&/|| (b != 0)`。AND/NAND 归约对应与全 1 掩码的相等/不等，OR/NOR 测非零或取反，数组 OR/NOR 借 `f54_runtime::any`。XOR/XNOR 对工作值按 `shift=1,2,4,…<源宽` 做 `bits ^= bits >> shift`，取最低位，XNOR 再反相。
- **条件与开关** XOR/XNOR 的循环上限为源操作数的总位宽，严格小于该宽度才折叠。数组路径仅在 OR/NOR 使用 `any`，条件为操作数存储形状非空。无独立开关。
- **是否固定与归属** 固定发射。未移动或复制图运算。逻辑短路仅作用于已可读值，归约落实固定语义，无画像、活动率、分区或形态选择。
- **例子** `reduceXor(f54_storage_0[0]:UInt<8>)`。F54 R54 `regression-final/hdlbits/event-staged/038/model/grhsim_top_module_tu0.cpp` 摘录 `auto bits = f54_storage_0[0];`、`for (unsigned shift = 1; shift < 8; shift *= 2) bits ^= bits >> shift;` 和 `const auto& next = static_cast<std::uint8_t>((bits & 1u));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure` 内 `unary`、`shortCircuit`、`condition`、`mask`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `any`。
- **状态** 已实现。

### E-37 · 动态移位与切片的界外语义

- **图结构与生成的 C++** `shl/lShr/aShr/sliceDynamic(x,s)` 发射移位，以原位移值和运算宽度做 `<` 界限检查。界外左移、逻辑右移、动态切片为零。有符号 `aShr` 界外按源符号在结果宽返回全一或零。移位结果按结果类型清理。
- **条件与开关** 左移上限是源宽与结果宽的最大值，其余为源宽，恰等于上限也视为越界。位移量在原生路径转换为 `unsigned`，量本身为超宽值时经 `toNative` 取低 32 位；界限比较继续用原位移值。仅有符号源 `aShr` 走符号路径，源为原生而结果超宽时，移完先清至源宽再按源宽解释符号。守卫省略见 S-32。无独立开关。
- **是否固定与归属** 固定发射。检查属于已定运算的语义，无新增或复制图运算、负载画像、活动率或分区选择。
- **例子** `shl(f54_l_5307041, f54_load_1176430) -> UInt<9>`。ROB `r56/off/model/grhsim_Rob_tu221.cpp` 摘录 `f54_load_1176430 < 9 ? static_cast<std::uint16_t>((((static_cast<std::uint32_t>(f54_l_5307041) << static_cast<unsigned>(f54_load_1176430))) & 0x1ffULL)) : 0`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`logicValue`、`signedValue`、`narrowLarge`、`asLarge`、`mask`、`clean`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `toNative`、`fromNative`、`signedBits`。
- **状态** 已实现。

### E-38 · 静态切片

- **图结构与生成的 C++** `sliceStatic(x, sliceStart)` 的非负起点发右移，负起点将源视为无符号并扩至源和结果中较大的宽度后左移。源或目的有数组形态时用源起点 `max(0, sliceStart)`、目的起点 `max(0, -sliceStart)` 和 `min(源宽-源起点, 结果宽-目的起点)` 位投影。
- **条件与开关** 源、目的宽和起点以位计。完全越界检查见 S-33，数组投影形态见 P-47。标量右移按源原生或超宽类型发射，发布时再按结果宽转换或清理。无独立开关。
- **是否固定与归属** 固定发射。切片偏移和零填充由已有操作数决定，无新增或复制图运算，收益无画像、活动率、分区选择。
- **例子** `sliceStatic(f54_l_1026347:UInt<65>, sliceStart=0, width=64)`。r60 `grhsim_LogPerfEndpoint_tu241.cpp` 摘录 `f54_l_1026348 = static_cast<std::uint64_t>((f54_l_1026347 >> 0));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`projectNative`、`inlineProjection`、`logicValue`、`asLarge`、`narrowLarge`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`。
- **状态** 已实现。

### E-39 · 多路选择和已有局部表达式

- **图结构与生成的 C++** `mux(c,t,f)` 发 `predicate(c) ? t : f`。局部计划能替换两臂并指定 `And/Or/AndNot/OrNot/Condition/NotCondition`，按固定模板取条件、反条件或与真臂按位运算。`LocalMember::replacement` 优先直接发布源；否则依计划使用常量模板、状态单叶读取、数组行投影或定宽位片表达式。
- **条件与开关** `predicate` 优先读已缓存条件，回退为值与零比较。普通 mux 需要条件和两个数据操作数。局部投影用各 `part.low/width` 选择位片，再按 `concat` 单段、逐位运算或 mux 对应模板组装。无独立发射开关。
- **是否固定与归属** 固定发射。无新增或复制图运算，活动率和分区相关的选择已由局部计划做出。
- **例子** `mux(c=f54_storage_0[3], t=f54_storage_1[34760], f=f54_storage_1[3135])`。r60 `grhsim_LogPerfEndpoint_tu192.cpp` 摘录 `f54_l_386240 = static_cast<std::uint64_t>(((f54_storage_0[3] != 0) ? f54_storage_1[34760] : f54_storage_1[3135]));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`Lowering::predicate`、`Lowering::arrayRead`、`Lowering::projectedRead`、`Lowering::publish`、`condition`。
- **状态** 已实现。

### E-40 · 数组读和状态读的扁平索引

- **图结构与生成的 C++** `sliceArray(array,i...)` 与索引状态读把每轴索引乘该轴之后各维长度之积再求和，索引扁平数组。标量状态和无索引整数组直接读状态成员。存在显式界检查时，越界单叶落入零或目标类型值初始化，数组行返回零行。
- **条件与开关** `sliceArray` 的 operand 0 是源数组，余项是索引。数组状态读取的显式操作数全为索引。仅 `registerReadArrayPort` 的 1–63 位有符号索引轴用 `min(轴长, 1LL<<(宽-1))` 作严格上界，否则用轴长。常量及合法界证明见 S-31。数组状态读的标量 Logic 结果宽大于状态叶宽时从位偏移 `扁平下标*叶宽` 打包。读行与投影取舍见 P-46、P-47、P-62、P-63。无独立开关。
- **是否固定与归属** 固定发射。访问重排和折叠由既有标记决定，该地址语义无图运算增加或复制，无画像、活动率、分区或结构选择。
- **例子** `registerReadArrayPort(i=f54_load_4873008, j=1)` 读取形状 `352×8` 的 `f54_state_15[0]`。ROB `r56/off/model/grhsim_Rob_tu221.cpp` 摘录 `f54_l_5307004 = static_cast<std::uint8_t>(((f54_load_4873008 < 352) ? f54_state_15[0][static_cast<std::size_t>(f54_load_4873008) * 8 + 1] : 0));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`Lowering::arrayRead`、`Lowering::projectedRead`、`appendReadIndexes`、`readAddress`、`readOrZero`、`cellAt`、`projectNative`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`。
- **状态** 已实现。

### E-41 · 位串拼接和位段复制

- **图结构与生成的 C++** 已定平铺 `concat(msb,…,lsb)` 从零累加器开始，反向遍历操作数，先转成目标无符号宽度，再左移此前低位宽度并 OR。元素形态的同叶宽对齐项直接写槽或 `std::copy`，其他位段在选定后用 `copyBits`。其 7 个参数为目标、目标叶宽、目标起点、源、源叶宽、源起点、位数。每次最多 64 位装入单字并 OR 入目标，数组宽度参数为叶宽。
- **条件与开关** 平铺、字内汇聚与配对树的选型见 P-48。扁平目标的实参为小数组、源叶和目标均可原生表示时，代码也可按 P-47 投影后并入累加器。同叶宽且起点与叶宽对齐可直接写数组元素或复制该段。`copyBits` 以位计偏移并 OR 写入，调用方先准备目标值，尾段按实际位数掩码。无独立开关。
- **是否固定与归属** 固定发射。落实已选汇编结构和位段定位。元素形态的搬运选择见 P-52。
- **例子** `concat(f54_storage_0[12259]:UInt<1>, f54_l_56577:UInt<64>)`。r60 `grhsim_LogPerfEndpoint_tu51.cpp` 摘录 `f54_c_assembly_160055 |= static_cast<unsigned _BitInt(65)>(f54_l_56577) << 0;` 和 `f54_c_assembly_160055 |= static_cast<unsigned _BitInt(65)>(f54_storage_0[12259]) << 64;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`、`projectNative`、`addAssembly`、`makeOperation`、`Lowering::publish` 及 `buildShape` 内 `emitProducer`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`、`getWord`、`putWord`、`wordMask`。
- **状态** 已实现。

### E-42 · 重复位串构造

- **图结构与生成的 C++** `replicate(x, rep)` 从零累加器起，循环 `i < rep`，把转换到累加器宽度的 `x` 移到第 `i*源宽` 位后 OR，最后发布给结果。
- **条件与开关** `rep` 为属性，循环索引 `i` 从 0 开始，`i < rep`。位移步长是源总位宽，累加器由结果宽决定，原生算术类型至少 32 位，超宽时先把源换成 `LargeBits`。无独立开关。
- **是否固定与归属** 固定发射。循环反映显式重复语义，未复制或新增源图运算，无画像、活动率、分区或结构选择。
- **例子** `replicate(f54_storage_0[19405]:UInt<1>, rep=10)`。ROB `r56/off/model/grhsim_Rob_tu64.cpp` 摘录 `for (unsigned i = 0; i < 10; ++i) bits |= static_cast<std::uint32_t>(f54_storage_0[19405]) << (i * 1);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`uintType`、`asLarge`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `fromNative`。
- **状态** 已实现。

### E-43 · 数组构造和带条件的组合更新

- **图结构与生成的 C++** `arrayCreate(v0,…)` 从零数组开始，标量按 operand 号写槽，子数组按从低到高的累计宽度定位后 `std::copy`。`combArrayUpdate(base, (enable,indices...,data),…)` 从 `base` 初始化累加器，再依次对每条更新比较使能和各轴索引，标量写一个槽，子数组复制到目标段。
- **条件与开关** `CombArrayUpdateView` 给出每条更新的使能、各轴索引和数据。地址按 `offset=offset*轴长+索引` 累进，每轴生成 `索引 < 轴长`，使能和全部检查成立时才写。子数组写的起点为扁平行偏移乘子数组叶数。重复叶填充见 P-49。无独立开关。
- **是否固定与归属** 固定发射。保留已定更新顺序与守卫，无新增或复制图运算，无负载画像、活动率、分区或形态选择。
- **例子** `combArrayUpdate(base=f54_l_1016776, enable=f54_storage_0[4114], index=f54_load_4611079, data=f54_storage_0[876])`。ROB `r56/off/model/grhsim_Rob_tu102.cpp` 摘录 `std::array<std::uint8_t, 352> f54_c_assembly_5813114 = f54_l_1016776;`、`if ((f54_storage_0[4114] != 0) && true && (f54_load_4611079 < 352)) {`、`f54_c_assembly_5813114[(0 * 352 + static_cast<std::size_t>(f54_load_4611079))] = f54_storage_0[876];`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`、`address`、`addAssembly`、`makeOperation` 及 `buildShape` 内 `emitProducer`。
- **状态** 已实现。

### E-44 · 边沿检测与历史更新

- **图结构与生成的 C++** `edgeDetect(signal)` 从输入是否非零得 `current`，上升沿用 `!history && current`，下降沿用 `history && !current`，其他沿用 `history != current`。先发布脉冲，再存当前电平到该操作的历史字段。
- **条件与开关** `edge` 决定表达式，`prevInit` 解析成二态 1 位来初始化每个检测器的独立 `bool` 历史字段。检测器的脉冲先经过正常发布路径再更新历史。无独立开关。
- **是否固定与归属** 固定发射。按已有边沿类型与历史身份原样生成，无图运算增加或复制，无负载画像、活动率、分区或结构选择。
- **例子** `edgeDetect(f54_storage_0[0], edge=posedge)`。r60 `grhsim_LogPerfEndpoint_tu18.cpp` 摘录 `const bool current = (f54_storage_0[0] != 0);`，`f54_storage_0[16474] = static_cast<std::uint8_t>(((!f54_edge_history_1546030 && current) & 0x1ULL));`，`f54_edge_history_1546030 = current;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::make`、`Lowering::publish`、`condition`、`edgeHistory`、`parseBits`、`makeOperation`。
- **状态** 已实现。

### E-45 · 系统函数的值与求值内采样

- **图结构与生成的 C++** `$clog2(x)` 将非零工作值减 1，再右移到零并计次。`$countones/$onehot/$onehot0(x)` 循环 `bits &= bits - 1`，分别发布计数、`count == 1`、`count <= 1`。`$isunknown(x)` 映射为二态常量零，`$bits(x)` 映射为宽度，`$signed/$unsigned(x)` 转发位模式。`$time/$realtime()` 使用求值计数，后者转换为 `double`。`$random/$urandom()` 使用运行时状态的异或移位随机数。`$fopen(path[,mode])` 使用 `Runtime::open`。`effect == "sample"` 时比较该操作的 epoch 和求值计数，计数不同时先更新 epoch 再执行并发布。
- **条件与开关** 函数名去掉一个前导 `$`，白名单外名称报错。`effect == "sample"` 的结果持久化，每个操作的 epoch 初始化为 0，`beginEval()` 先加求值计数，输入阶段将含至少一个采样函数的 Compute 节点置位一次。`$fopen` 的首参为路径，有第二项时转发模式。随机生成器依次以左移 13、右移 7、左移 17 和状态异或，重置种子为 `0x9e3779b97f4a7c15`。无独立开关。
- **是否固定与归属** 固定发射。guard 来自该函数的采样语义，不复制或新增图运算，无画像、活动率、分区选择。
- **例子** `$fopen(path=f54_storage_1[0], mode=f54_storage_1[1])`。F54 R54 `regression-final/runtime/model/grhsim_top_tu0.cpp` 摘录 `auto next = static_cast<std::uint32_t>(((runtime_.open(f54_storage_1[0], f54_storage_1[1])) & 0xffffffffULL));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemFunction`、`Lowering::publish`、`sampleEpoch`、`makeOperation`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`、`addActivity`、`ActivityPlan::markActive`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `nextRandom`、`Runtime::random`、`Runtime::evaluationCount`、`Runtime::beginEval`、`Runtime::reset`、`Runtime::open`。
- **状态** 已实现。

### E-46 · 系统任务的使能、一次性与再武装

- **图结构与生成的 C++** 任务 operand 0 为事件、operand 1 为使能、后续为数据。外层调度门通过后，任务正文检查使能，`initial` 额外检查每个实例的执行标记，并在执行前置真。其他带门任务在调用正文之后按 E-19 再武装。短参数列表按固定模板用 `arg` 包装值；显式格式属性有值时放在参数列表首项。
- **条件与开关** 任务名去掉一个前导 `$`。支持 `display/write/strobe/monitor/fdisplay/fwrite/fstrobe/fmonitor/info/warning/error/fatal/finish/stop/fclose/monitoroff/monitoron`，其余名称或 `procKind=final` 报错。任务参数数加显式格式项达到 128 时选表形态，见 P-50。延迟任务见 E-47。无独立开关。
- **是否固定与归属** 固定发射。按事件属性和过程类型实现执行次数，无图运算增加或复制、画像、活动率或分区判断；活动字实现的取舍由骨架条目负责。
- **例子** `systemTask(fire, enable=f54_storage_0[12308], format=f54_storage_9[71], data=f54_storage_1[0]:UInt<64>)` 属于活动节点 70848。r60 `grhsim_LogPerfEndpoint_tu243.cpp` 摘录 `if ((f54_storage_0[12308] != 0)) {`，`runtime_.task("write", {f54_runtime::arg(f54_storage_9[71]), f54_runtime::arg(f54_storage_1[0], 64, false)});`，`setActive(70848);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemTask`、`Lowering::rearm`、`Lowering::argument`、`condition`、`displayArgument`、`initialSite`、`makeOperation`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `arg`、`Runtime::task`、`Runtime::taskArguments`。
- **状态** 已实现。

### E-47 · 延迟显示和监视器的收敛后读取

- **图结构与生成的 C++** `$strobe/$fstrobe` 在有效调用时向本次求值队列追加捕获 `this` 的回调。`$monitor/$fmonitor` 安装或替换持续监视回调。回调按 Output 作用域读取参数。每次 `beginEval` 增计数并清理队列；收敛后 `endEval` 先执行监视器，再按入队顺序执行 strobe。监视器以各参数渲染值的长度和文本构造快照，Real 采用其 64 位位模式；仅启用且待首次刷新或快照变化时显示，随后保存快照。`monitoroff` 清启用位，`monitoron` 同时启用并标为待刷新。
- **条件与开关** 任务名确定调度。显式格式字面量可直接嵌入，值参数读取延至回调执行。监视快照即使禁用也更新，处理后清待刷新位。无独立开关。
- **是否固定与归属** 固定发射。按已有任务语义确定延迟与顺序，无图运算增加或复制。输出是否发生取决于实参值，不以画像、活动率或分区做决定。
- **例子** `$strobe` 的使能为 `f54_storage_0[3]`，格式为 `f54_storage_1[2]`，数据是收敛后的 `f54_storage_0[12]:UInt<8>`。F54 R54 `regression-final/reference/directed/schedule/model/grhsim_top_tu0.cpp` 摘录 `runtime_.strobe([this] {`，`runtime_.task("strobe", {f54_runtime::arg(f54_storage_1[2]), f54_runtime::arg(f54_storage_0[12], 8, false)});`，`});`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemTask`、`Lowering::taskArgumentTable`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `Runtime::reset`、`Runtime::beginEval`、`Runtime::endEval`、`Runtime::monitor`、`Runtime::strobe`、`Runtime::showMonitor`、`Runtime::showMonitorArguments`、`Runtime::taskArguments`。
- **状态** 已实现。

### E-48 · 系统任务的格式与宿主输出

- **图结构与生成的 C++** `Runtime::task` 将初始化列表转为 span。首字符串供格式解析，`%%` 和 `%m` 分别输出百分号、作用域。位值按进制、`%c/%s` 或十进制渲染，只有有符号十进制会输出负号，`%u/%t` 用无符号值。Real 默认精度 6。宽度和精度各允许到 1048576，超过报错。`write/fwrite` 不换行，其他实际显示追加换行。
- **条件与开关** 文件输出先移除描述符，路由详见 E-10。日志 `info` 用标准输出，`warning/error/fatal` 用标准错误。终止任务只显示非空消息，位值首参可作退出码，默认 `fatal` 失败、`finish/stop` 成功。无独立开关。
- **是否固定与归属** 固定发射。以任务名和参数解释宿主行为，无新增或复制图运算，未借画像、活动率、分区或形态选择。
- **例子** 用格式 `"%04h"`、数据 `UInt<8>(0x2a)` 调用 `$display` 产生 `002a` 和换行。r60 `grhsim_LogPerfEndpoint_runtime.cpp` 的发射片段为 `if (name != "write" && name != "fwrite") text.push_back('\n');` 和 `write(descriptor, text);`。
- **代码位置** `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `format`、`fieldNumber`、`takeField`、`renderArgument`、`detail::renderBits`、`Runtime::taskArguments`、`Runtime::open`、`Runtime::write`、`Runtime::close`、`Runtime::closeFiles`。
- **状态** 已实现。

### E-49 · DPI 标量导入与结果发布

- **图结构与生成的 C++** 生成 `extern "C"` 原型及调用，宿主参数按原型顺序。图 operand 0、1 为事件和使能，其后依次是全部 input、全部 inout。图结果依次为可选返回值、全部 output、全部 inout；调用后先发布返回值，再按原型顺序发布 output/inout。标量 input 传值，output/inout 传局部地址，String 输入转 `.c_str()`、输出空指针转空串。
- **条件与开关** 使能守卫调用，`initial` 再用一次性标记；带门调用按 E-19 再武装。空类型向量按 `logic`，缺省 `returnType` 为 `logic`，`hasReturn` 为 false。单比特 Logic 用 `std::uint8_t`，shortreal 用 `float`。固定 difftest 桥接 `v_difftest_*`、`difftest_ram_read/write`、`sd_setaddr/sd_read` 的宿主 Logic 签名用无符号类型，并排除向量封装。Logic 返回宽度大于 64 位直接拒绝。无独立开关。
- **是否固定与归属** 固定发射。签名由来源原型和现有宿主 ABI 决定，无图运算增加或复制、画像、活动率或分区选择；发布遵守 F54 P1、P2、P5。
- **例子** `dpiCall(target=sd_read, fire, enable=f54_storage_0[3])`，单个 32 位 output，宿主输出参数没有输入操作数。F54 R05 `difftest/model/grhsim_SimTop_tu3.cpp` 摘录 `std::uint32_t arg_0{};`，`::sd_read(&arg_0);`，`auto next = static_cast<std::uint32_t>(((arg_0) & 0xffffffffULL));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::dpi`、`identifier`、`portableScalarType`、`signedValue`、`condition`、`initialSite`、`Lowering::publish`、`Lowering::rearm`、`makeOperation`、`finishBatch`。
- **状态** 已实现。

### E-50 · DPI 压缩向量传递

- **图结构与生成的 C++** 用局部 `std::array<Word,(width+31)/32>` 从低到高承载压缩向量，向宿主传 `.data()`。`bit` 的 Word 为 `std::uint32_t`，`logic` 用 `t_vpi_vecval{aval,bval}`，输入填充时 `bval=0`，输出解包时用 `aval & ~bval` 做二态投影，结果走正常发布。
- **条件与开关** 排除 E-49 的固定 difftest 无符号桥接。Logic 形态且 `width > 1`，声明种类为 `bit` 或为 `logic` 且 `width > 64` 才用此映射。input 原型为指向 const 的指针，output/inout 可写。未定义 `VPI_VECVAL` 时运行时头提供类型和宏。无独立 pass、Python 或 Make 开关。
- **是否固定与归属** 固定发射。参数打包是固定 ABI 实现，无新增或复制图运算，画像、活动率和分区不参与。
- **例子** `dpiCall(target=r05_packed_logic, fire, enable=f54_storage_0[178], input=f54_storage_5[0]:UInt<96>, output:UInt<96>)`。F54 R05 `difftest/model/grhsim_SimTop_tu3.cpp` 摘录 `f54_runtime::dpiPack(arg_0, f54_storage_5[0]);`，`::r05_packed_logic(arg_0.data(), arg_1.data());`，`auto next = static_cast<unsigned _BitInt(96)>(f54_runtime::dpiUnpack<unsigned _BitInt(96)>(arg_1));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::dpi`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `dpiPack`、`dpiUnpack`。
- **状态** 已实现。

### E-51 · 存储器文件初始化与状态显示

- **图结构与生成的 C++** 非空 readmem 发出目标叶数组指针、叶数、路径、进制、地址原点 0、闭区间首末地址，之后对整个状态数组逐叶清理位宽。运行时按空白切词、跳过行及块注释、用 `@address` 设十六进制地址。数据词忽略下划线，X/Z/? 当零。标量 `dump` 和数组 `dumpArray` 输出 `名称=值` 后换行。标量 Logic 以十六进制输出，Real 和 String 用各自的格式。数组按扁平位序从最高位起输出十六进制，省前导零，全零输出 `0`。
- **条件与开关** GRH 的 readmem 初始化要求数组、非空路径和 `hex` 或 `bin` 格式。缺省首地址为 0，缺省数量为 `rows-first`，要求 `0 <= first <= rows`、`0 <= count <= rows-first`。`count==0` 时不发 readmem，`hex` 选 16，`bin` 选 2，运行时只接受两种进制。地址从 `max(origin,start)` 起，满足 `address>=origin`、`address-origin<count`、`start<=address<=end` 才解析对应数据。地址可达 `size_t` 最大值，再推进后停止访问直至下一条显式地址。非法、未知、空或溢出的地址，以及允许范围内的非法数据、未结束注释、I/O 失败时报错。无独立开关。
- **是否固定与归属** 固定发射。执行已定初始化与公开调试接口，无新增或复制图运算，无画像、活动率、分区或形态选择。
- **例子** 4 个起始 80 位元素，从文件 `runtime.hex` 的位置 0–3 加载。F54 R54 `regression-final/runtime/model/grhsim_top_tu0.cpp` 摘录 `f54_runtime::readmem(f54_state_0[0].data(), f54_state_0[0].size(), "runtime.hex", 16, 0, 0, 3);` 和 `f54_runtime::dumpArray(stream, "hex_memory", f54_state_0[0], 80);`。
- **代码位置** `lib/dialect/grh/builders.cpp` 的 `stateInitSpec`、`explicitStateInitSpec`、`validateInitSpec`，`lib/transform/grhsim-stage3/shape.cpp` 的 `addState`、`clean`、`quoteCpp`、`displayArgument`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `readmem`、`ReadmemTokens::next`、`detail::visitReadmem`、`detail::parseReadmem`、`detail::readmemDigit`、`readAddress`、`dump`、`renderArgument`、`dumpArray`。
- **状态** 已实现。

### E-52 · 写口位段变化检测

- **图结构与生成的 C++** 已选位段比较的写口调用 `stateDiffers<Width,DataWidth,MaskWidth>(current,data,dataOffset,mask,maskOffset)`。以 64 位为步长读旧值和新值并异或，可选掩码相与，末组按目的剩余位数掩码，发现有效差异即返回真。
- **条件与开关** 三项宽度分别是目的、源数据和源掩码的叶宽，偏移量以位计。`MaskWidth=0` 时不读掩码。读取标量时越过声明宽取零，数组按叶编号及叶内偏移跨叶拼合。原生小端宽值从首个相关字节复制至多 8 字节，非字节对齐且还有字节时补一个后继字节，排除填充位。窄值或其他端序移位取字，`LargeBits` 读 limbs。选型见 P-90，无独立开关。
- **是否固定与归属** 固定发射。写口判据在已有结构上保证变化位正确，无图运算增加或复制，端序和承载类型决定取字方式，无画像或分区判断。
- **例子** `write(current=f54_state_16[0]:UInt<352>, data=f54_l_6616807:UInt<352>, dataOffset=0)`。ROB `r56/off/model/grhsim_Rob_tu294.cpp` 摘录 `if (f54_runtime::stateDiffers<352, 352>(f54_state_16[0], f54_l_6616807, 0)) {`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::write`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `stateDiffers`、`stateWord`、`wordMask`。
- **状态** 已实现。

### P-12 · 边界值活动字内联与表回退

- **动作、依据与约束** 边界值按读者所在活动字收集掩码。少量字保留原位掩码，超限放到同构回退表，按边界原顺序为相同 `(word, mask, backward)` 行分配同一索引。
- **条件** 活动字 64 位，实际读者占用的字数严格大于 8 才回退。按字排序；回退索引按边界顺序分配，旋转 7 位再异或各字段散列，碰撞后比较整行。普通表每字 2 项，任一字有后向目标的行每字 3 项。
- **开关与默认** 固定 `inlineActivityWords=8` 个字。`-round-continuation` 直接 pass 默认 `legacy`；F54 Python 缺省不转发；`F54_ROUND_CONTINUATION` 默认空。
- **例子** 输入值 `x:UInt<1>` 的活跃读者为槽 `0,64,128,192,256,320,384,448,512`，发布者无 Compute 槽。九个字各有位掩码 `1` 且 `backward=0`，分配表行 `r`，用 `activateValue(r, ~std::uint64_t{0})`；另一边界值若读者槽全同就复用 `r`。减去最后一个读者后使用 8 条内联置位。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `activityReads`、`buildActivityPlan`、`wordMasks`、`ActivityPlan::valueChanged`、`ActivityPlan::valueTableChanged`、`addActivity`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::publish`。
- **是否固定与归属** 取舍。不复制 IR 运算，选择展开的置位还是表扫描。表扫描的执行量随边界变化率以及分区后的读者分布而变，归分图。
- **状态**　待迁移 → 分图。

### P-13 · 状态活动字内联与表回退

- **动作、依据与约束** 状态读者和写者逐字合并。小行直接发射掩码，大行使用连续状态活动表，表每个目标字存 `(word, readers|writers)`。调用时按发布者槽屏蔽写者自身并保留自身读者，精确续轮还可分出后向前缀。
- **条件** 活动字 64 位，状态的读写者并集占用字数严格大于 8 时使用表。表索引区间为 `[tableBegin, tableBegin + 2*count)`。同字保留掩码是 `~writerBit | readers`。NBA 使用无槽哨兵。精确路径仅在有较前字或同字有后向位时选 `activateBackwardState`，表前缀只含这些字。
- **开关与默认** 固定 `inlineActivityWords=8` 个字。`-round-continuation` 直接 pass 默认 `legacy`；F54 Python 缺省不转发；`F54_ROUND_CONTINUATION` 默认空。`-activity-word-registers` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ACTIVITY_WORD_REGISTERS` 默认空；动态计数关闭该形态，其三层默认均关闭。
- **例子** 状态 `q:UInt<1>` 的写者槽 `64` 同时读 `q`，另外读者为 `0,128,192,256,320,384,448,512`。选择 9 字表，状态区间含 18 项，写者字仍保留 bit 0。精确模式下越过调用点的后向前缀包含 `word=0,1`，使用 `activateBackwardState(begin, end, begin+4, 1, 1, keepMask)`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildActivityPlan`、`appendStateWordMasks`、`ActivityPlan::stateMask`、`ActivityPlan::stateChanged`、`addActivity`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::write`。
- **是否固定与归属** 取舍。不复制 IR 运算，改变每次发布要执行的活动传播。收益受状态写入活动率和分区后的读写槽分布影响，选择内联或表，归分图。
- **状态**　待迁移 → 分图。

### P-20 · 按后向目标与事件读者精确续轮

- **动作、依据与约束** 精确续轮对普通 Compute 发布只在有效后向位从未激活变为激活时置 `changed`。计算边界如有 Compute 生产者、被 Event 读取且定义在 Event 锥外，可加重采样标记。状态变化在 NBA、状态有 Event 读者或脉冲可观察时强制续轮。传统写通知直接置 `changed=true`。
- **条件** 后向位包含发布槽自身，较前字全取，较后字无。沿 Event 锥传播检测器脉冲，非锁存事件操作的 operand 0 及 Event 锥内非检测器消费不算外部观察。其余使用、输出、inout 的 `out/oe` 使脉冲可观察。此时普通边界省单独重采样标记，状态变化和门控调用再武装维持确认轮。
- **开关与默认** `-round-continuation` 直接 pass 默认 `legacy`；F54 Python 缺省不转发；`F54_ROUND_CONTINUATION` 默认空。`-activity-word-registers` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ACTIVITY_WORD_REGISTERS` 默认空；动态计数关闭该形态，其三层默认均关闭。
- **例子** Compute 槽 10 的变化发布值 `d`，槽 4 和 20 读 `d`，则 `mask=(1<<4)|(1<<20)`、`backward=(1<<4)`。若原活动字低两目标均为 0，执行 `activateBackward(0, mask, backward)` 置两位并续轮。若槽 4 原已活动，则单凭本次通知不续轮。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `observesEventPulses`、`throughSlot`、`wordMasks`、`buildActivityPlan`、`ActivityPlan::markComputeActive`、`ActivityPlan::stateChanged`、`addActivity`、`addPublicApi`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::publish`、`Lowering::write`、`Lowering::rearm`、`lowerDecoder`。
- **是否固定与归属** 取舍。不复制 IR 运算，改变续轮检测和运行轮数。收益取决于活动率和发布者/读者顺序，约束为活动位不漏、读轮首状态、保留可观察事件脉冲语义，归分图。
- **状态**　待迁移 → 分图。

### P-21 · 活动字的局部寄存器与成员数组选择

- **动作、依据与约束** 发布与当前发布者同一活动字且启用局部活动字时写 `activeWord`，其他字更新 `active_[word]` 或计数入口。后向掩码非零时使用对应 `activateBackward*`。`straight` 在节点内把 `activeWord` 绑定为成员数组引用。
- **条件** 有效 `activityWordRegisters` 为请求值且动态计数关闭。同字内联通知才能更新 `activeWord`。表通知走对应 helper，其调用点的数组同步见 P-19。非 Compute 发布直接使用成员活动表。
- **开关与默认** `-activity-word-registers` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ACTIVITY_WORD_REGISTERS` 默认空；动态计数关闭该形态，其三层默认均关闭。 `-round-continuation` 直接 pass 默认 `legacy`；F54 Python 缺省不转发；`F54_ROUND_CONTINUATION` 默认空。
- **例子** 槽 5 发布者在字 0。掩码 `1<<7` 无后向位时写 `activeWord |= (1ULL<<7)`；另一读者槽 65 在字 1，写 `active_[1] |= 2ULL`。若开启计数，后一路成为 `countActive(1, 2ULL)`，同字路径也走数组计数。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `ActivityPlan::markActive`、`ActivityPlan::markComputeActive`、`ActivityPlan::stateChanged`、`addActivity`、`addCompute`、`addStraightComputeWord`。
- **是否固定与归属** 取舍。不复制 IR 运算。选择活动字存放及发布形式，收益随发布率和发布者/读者分区而变，归分图。
- **状态**　待迁移 → 分图。

### E-17 · 边界值唤醒实际读者

- **图结构与生成的 C++** 边界发布只给既定消费者中实际读该值的节点置活动位。普通值表将读者掩码与变化掩码相与。精确续轮中含后向目标的表行在判变后按完整读者掩码置位，再检查新增后向位。
- **条件** 普通操作数逐项计入。非锁存事件操作的 operand 0 是事件门，排除它。延迟显示参数在 Output 读，Compute 只把剩下的首个操作数计入。触发器不以事件命中给节点置位。
- **开关与默认** 无独立开关。P-12 控制内联与表，P-20 控制后向掩码。
- **例子** `registerWrite(fire, en, d)` 的 `fire`、`en` 为 1 位，`d` 为 8 位。边界 `fire` 只接事件门时给该节点的掩码为 0，`en` 或 `d` 的变化可给它置位。现有 `grhsim_LogPerfEndpoint_tu12.cpp` 的值表路径为 `for (auto i = value_readers_offset(value); i < end; i += 2)`，之后 `active_[value_readers_entry(i)] |= changedMask & static_cast<std::uint64_t>(value_readers_entry(i + 1));`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `activityReads`、`buildActivityPlan`、`wordMasks`、`ActivityPlan::valueChanged`、`ActivityPlan::valueTableChanged`、`addActivity`，`lib/transform/grhsim-stage3/shape.cpp` 的 `activation`、`inputCode`、`Lowering::publish`、`lowerDecoder`。
- **是否固定与归属** 固定发射。不复制或增加 IR 运算。用既定分区中的结果使用关系兑现活动位不漏和事件只门控，无运行收益判断。
- **状态** 已实现。

### E-18 · 状态写唤醒读者与其他写者

- **图结构与生成的 C++** 状态实际变化时唤醒全部读者和其他写者。当前写者只有同时是读者时才自己置位。NBA 写者无 Compute 槽，读者与写者都保留。
- **条件** 单字掩码为 `readers | (writers & ~self)`，跨字只有写者所在字需清自己。表路径同字用 `keepMask`，其他字用全一掩码。
- **开关与默认** 无独立开关。P-13、P-20、P-21 控制生成形态。
- **例子** `q:UInt<8>` 在字 0 槽 3 写入。读者为槽 3、4，写者为槽 3、8，处理结果 `mask=0x118`，其中槽 3 因读者身份保留。已有 `r49-precise/model/grhsim_Rob_tu2.cpp` 生成 `active_[word] |= mask & (word == writerWord ? keepMask : ~std::uint64_t{0});`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `appendStateWordMasks`、`ActivityPlan::stateMask`、`ActivityPlan::stateChanged`、`addActivity`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::write`。
- **是否固定与归属** 固定发射。不复制 IR 运算。掩码兑现同状态写口互为读者的调度义务，取自分区关系，无画像和结构取舍。
- **状态** 已实现。

### E-19 · 带门控副作用调用再武装

- **图结构与生成的 C++** 调用条件成立并执行带事件门的副作用后，把自身 Compute 槽再次置为活动。事件门恒真路径不加再武装。`setActive(slot)` 按既定活动字布局置位，精确路径可使用后向自身位。
- **条件** 只有节点 `gate` 非空时生成。`initial` 系统任务走一次性路径，DPI 在同一个调用体内追加再武装后套初始过程守卫。精确且脉冲不可观察时用后向自身位；否则执行普通置位。
- **开关与默认** `-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。`-activity-word-registers` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ACTIVITY_WORD_REGISTERS` 默认空。`-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。
- **例子** ROB 调用槽 20612 的条件是 `f54_storage_0[997] != 0`，`fatal` 参数分别由 `f54_storage_31[1]` 的无符号 32 位值和 `f54_storage_32[0]` 提供。已有 `event-staged/model/grhsim_Rob_tu304.cpp` 的调用下一行是 `setActive(20612);`，仍在调用条件的守卫内。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` · `Lowering::rearm`、`Lowering::systemTask`、`Lowering::dpi`。`lib/transform/grhsim-stage3/skeleton.cpp` · `addActivity`、`ActivityPlan::markComputeActive`。
- **是否固定与归属** 固定发射。不复制 IR 调用，额外置位量由调用发生次数决定。置位条件来自调度正确性 P5 和已定事件门，无成本选择。
- **状态** 已实现。

### E-25 · 精确续轮发布点的静态计数

- **图结构与生成的 C++** 按活动掩码数出 Compute 发布点涉及的前向和后向目标，状态写使用排除仅写者自身的掩码，带事件且会再武装的调用计一个后向目标。计数从形态传到骨架，写入 `manifest.json` 的 `compute_publications`，生成的 C++ 不因该统计增加运行时计数。
- **条件** 仅精确模式。一个发布点同时有前、后向目标时两类点数均加一，目标数按掩码置位数统计。值只计有 Compute 生产者的边界，状态只计 Compute 写口；`backward_state_sites` 只数有后向位的写口。带门控调用各计一个后向点、一个后向目标和一个 `rearm_sites`，排除 `initial` 系统任务。
- **开关与默认** `-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。仅为 `precise` 时写 `compute_publications`，与动态计数无关。
- **例子** 已定写口的状态读者在槽 3、20，发布槽 10，状态有 Event 读者。该点为 `forward_sites`、`backward_sites`、`forward_targets`、`backward_targets`、`event_resample_sites` 和 `backward_state_sites` 各贡献 1。`r49-precise/model/grhsim_Rob_tu2.cpp` 有 `bool GrhSIM_Rob::Impl::activateBackwardState(` 入口，配套 `manifest.json` 记录 `"backward_state_sites": 14051`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildActivityPlan`、`countPublication`、`ActivityPlan::valueMasks`、`ActivityPlan::stateMask`、`buildSkeleton`，`lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`，`lib/emit/grhsim-stage3/writer.cpp` 的 `renderManifest`。
- **是否固定与归属** 固定发射。依分图结果的发布关系机械计数，无画像、运行活动率或结构选择，无 IR 运算增减。
- **状态** 已实现。

### P-23 · 按操作数切分 Event 和 Output 锥作用域

- **动作、依据与约束** 在已有的 Event 或 Output 锥内沿排定操作序作连续块，每块最多 `maxFunctionOps` 个原图操作。块内局部值在块入口声明，跨块结果由 P-81 分配持久槽。保持 Event 在轮首采样，Output 在收敛后执行（F54 P1、P4）。
- **条件** 空锥为零块；块数为向上取整的 `operations / maxFunctionOps`。块结束位置按已发射语句数登记，骨架沿这些位置发射 E-12。
- **是否固定与归属** 有取舍，归分图。无图运算复制，可能引入跨块存储和调用。阈值与已定锥分区决定边界，无画像输入，开销随执行该阶段的频率变化。
- **开关与默认** `-max-function-ops` 在直接 pass、F54 Python 和 Make 均默认 64 个原图操作。
- **例子** 设上限为 2，Event 的有序操作为 `u=xor(clk,g)`、`v=or(u,reset)`、`e=edgeDetect(v, posedge)`，`clk,g,reset` 均为 1 位。生成两块，第一块计算 `u,v` 且持久化 `v`，第二块读取 `v` 并更新边沿历史。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape` 内 `lowerCone`、`mergeCone`、`addConeFields`、`localValues`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addCone`。
- **状态**　待迁移 → 分图。

### E-82 · 模型和端口名称与公开复位输入

- **图结构与生成的 C++** 图符号加 `GrhSIM_` 或 `grhsim_` 形成类与文件名。输入、输出及双向端口公开为成员。双向端口拆成输入值 `_in`、输出值 `_out` 和输出使能 `_oe`。端口成员在声明时及 `initialize_storage()` 中做值初始化。复位信号走一般输入采样，按已有复位相关事件门、使能和写数据发射。
- **条件** `identifier` 把非字母数字且非下划线的字符替换为下划线，空名或数字开头加 `n_`。端口净化后冲突报错。
- **是否固定与归属** 固定映射，归发射。命名与初始化无图运算复制、画像、活动率或分区选择。复位写消费已确定的图语义。
- **开关与默认** 无独立开关。
- **例子** 图名 `LogPerfEndpoint`、一位二态复位输入 `reset`、一位二态时钟输入 `clock`。LogPerf r60 的 `grhsim_LogPerfEndpoint.hpp` 生成 `class GrhSIM_LogPerfEndpoint {`、`bool clock{};` 和 `bool reset{};`。`grhsim_LogPerfEndpoint_tu13.cpp` 读 `model_.reset` 到复位输入影子，见 E-71。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `identifier`、`buildShape` 内 `addPort`、`inputCode`、`Lowering::write`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`，`lib/emit/grhsim-stage3/writer.cpp` 的 `renderHeader`。
- **状态** 已实现。

## `grhsim-stage3-skeleton` · 调度与函数骨架

### P-11 · 阶段语句分批和调度树

- **动作、依据与约束** 按形态原子语句或已有调用的数量切连续批，先建 `*_batch_0_N` 叶，再按需递归分批调用。用于输入、初始化存储、状态导出、Compute 活动字调用、NBA 写语句及状态调用、固定点迭代体、Compute 分段调用、Event/Output 多作用域调用及输出效果。批内保留语句次序及参数，状态导出叶保留 `const`。
- **条件** 仅当待分批项数严格大于当前上限才切。叶上限为正数 `maxFunctionOps` 项，之后各层为 `max(2, maxFunctionOps)` 项。原子语句及单个 Event/Output 作用域内部保持整体。预算以传入 `splitBody` 的项数为单位，包装入口的变量初始化、返回和空流检查另计。
- **开关与默认** pass `-max-function-ops=64`，F54 Python `--max-function-ops=64`，F54 Make `F54_MAX_FUNCTION_OPS=64`。
- **例子** 65 条各自采样的输入原子语句在默认预算下形成 64 条、1 条两叶。已有 LogPerfEndpoint 的更深调用树在 `grhsim_LogPerfEndpoint_tu18.cpp` 生成 `p_input_batch_1_0();` 和 `p_input_batch_1_1();`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `splitBody`、`addPhase`、`addCone`、`takeComputeBody`、`addCompute`、`addNba`、`addFixedPoints`、`addPublicApi`、`buildSkeleton`。
- **是否固定与归属** 函数边界由项数作取舍，归分图。增加的调用随已定分区和实际调用频率而变。
- **状态**　待迁移 → 分图。

### P-14 · 活动表分片和索引实现

- **动作、依据与约束** 数值表按 `shardSize` 连续分片。空表查找返回 0，单片直接下标，多片生成静态指针表并按商和余数取项。值读者表把各行首尾累计项数存入偏移表，各行项顺序连接。普通行每字两项，后向行每字三项。
- **条件** `shardSize=max(65536, maxFunctionOps*maxTuFunctions)` 个 `std::size_t` 元素。乘法超出 `size_t` 上限时报错。偏移首项为 0，空行与下一行共享偏移。状态活动表仅有扁平项表，区间由 P-13 给出。
- **开关与默认** pass 的 `-max-function-ops`／`-max-tu-functions` 为 64／32，F54 Python `--max-function-ops`／`--max-tu-functions` 同值，F54 Make `F54_MAX_FUNCTION_OPS`／`F54_MAX_TU_FUNCTIONS` 同值。LogPerf 包装的 `LOGPERF_TU_FUNCTIONS=256` 覆盖 TU 函数上限，两参数均须为正数。
- **例子** 默认分片大小 65536。已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu12.cpp` 的 `value_readers_entry(index)` 生成值表两片的指针数组与 `return data[index / 65536][index % 65536];`。索引 65536 读第二片的首项。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addActivity`、`addTable`、`addMaskRows`、`flattenMasks`、`buildSkeleton`。翻译单元装箱见 P-07。
- **是否固定与归属** 分片改变查表运算与生成的数据结构，归分图。阈值以静态项数为依据，运行开销随查表频率而变。
- **状态**　待迁移 → 分图。

### P-15 · 计算活动字的遍历形态

- **动作、依据与约束** Compute 顺序按 64 槽分字，活动字入口以当前活动位和门掩码跳空。普通 `switch` 取 `active_[w] & remaining` 的最低置位，通过 `remaining` 排除到该位为止的槽。局部活动字版用该槽之后的位重建 `pending`。 `straight` 按字节、再按位依次测试。
- **条件** 局部 `switch` 需启用活动字寄存器且动态计数关闭。`straight` 每组至多 8 槽，任一槽有门控时组守卫用 `eligible`，位守卫只对有门的槽叠加 `eligible`。三者均在执行前清选中位。每轮每槽至多执行一次，门关保留活动位，同字刚唤醒的靠后槽可能在本轮执行。
- **开关与默认** pass `-dispatch=switch`、`-activity-word-registers=0`、`-dynamic-counts=0`，F54 Python 前两项省略并沿用 pass 默认，动态计数默认关闭。F54 Make `F54_DISPATCH`、`F54_ACTIVITY_WORD_REGISTERS` 为空，`F54_DYNAMIC_COUNTS=0`。上层调用按 P-11 分批。
- **例子** 活动字 0 槽 0 为无门组合，槽 1 为未触发的上升沿写组，两槽活动位均置位时执行并清除 bit 0，bit 1 保留。已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu19.cpp` 生成 `while (const auto pending = active_[0] & remaining) {`、`const auto bit = __builtin_ctzll(pending);`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addCompute`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`。`lib/transform/grhsim-stage3/shape.cpp` · `buildShape`。
- **是否固定与归属** 分派结构的取舍归分图。源码用 R24 活动字稀疏度解释 `straight` 的一字节分组，实际开销取决于活动率及槽分区。
- **状态**　待迁移 → 分图。

### P-16 · 活动字事件掩码及无门控专用入口

- **动作、依据与约束** 同字内将门文本相同的槽合并成一个掩码，按文本顺序用 `|` 连接。`true` 项直接写掩码，其余项写成 `((gate) ? mask : 0ULL)`。满字且所有门为 `true` 的局部活动字 `switch` 用仅有 `pending` 的入口。
- **条件** 每槽贡献 `1ULL << bit`。省参要求 `dispatch=switch`、局部活动字生效、整字 64 槽且门文本集合恰为 `{"true"}`。尾字保留 `eligible` 来屏蔽未分配槽。
- **开关与默认** 门掩码合并适用三种遍历形态，`dispatch`、`activity-word-registers`、`dynamic-counts` 三层默认见 P-15。
- **例子** 槽 0 的门为 `true`、槽 1 和 2 的门文本为 `clkRise` 时模板给出 `((clkRise) ? 0x6ULL : 0ULL) | 0x1ULL`。已有 ROB `r49-output-combined/event-staged/model/grhsim_Rob_tu255.cpp` 的满字入口为 `if (const auto pending = active_[0])` 后接 `changed |= compute_word_0(pending);`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `wordMask`、`addCompute`、`addSwitchComputeWord`、`addStraightComputeWord`。`lib/transform/grhsim-stage3/shape.cpp` · `gate`、`buildShape`。
- **是否固定与归属** 合并门判断和选择专用入口属于分派结构决定，归分图。门和槽的分区、活动率影响收益。
- **状态**　待迁移 → 分图。

### P-17 · 计算超节点内联或独立函数

- **动作、依据与约束** 选中的节点体内联到 `switch` 的 `case` 或 `straight` 的位守卫。其余写出带 `[[gnu::noinline]]` 的 `compute_node_N`。普通 `switch` 和 `straight` 发出 `void compute_node_N(bool& changed)`。局部活动字版 `switch` 中，用活动表的节点发出 `bool compute_node_N()` 返回续轮标记，其余节点传入 `std::uint64_t activeWord`，返回 `std::pair<std::uint64_t, bool>` 表示新活动字与续轮标记。
- **条件** 三种 Compute 分派形态都要求内联节点段界为空且 `nodeDispatchStatements <= 8` 项。普通节点计已产出语句加局部省略项再减缓存语句，解码族计 1。常规预筛还要求各语句的 `additionalOperations` 为空。`straight` 采用常规预筛且节点体连缩进换行不超过 2048 字节。`switch` 在 `-inline-limits=1` 且动态计数关闭时使用字节预算，允许附加操作，节点体各文本长度之和不超过 4096 字节，当前活动字先前累计内联长度加本体不超过 98304 字节，两者均含等号。其余 `switch` 使用常规预筛。
- **开关与默认** pass `-inline-limits=0`，F54 Python 省略并沿用 pass 默认，F54 Make `F54_INLINE_LIMITS` 为空。分派及计数默认见 P-15。
- **例子** LogPerfEndpoint `grhsim_LogPerfEndpoint_tu19.cpp` 的字 0 在 `case 0: {` 内直接执行节点 0 正文，槽 60 生成 `case 60: compute_node_60(changed); break;`。该调用把续轮标记 `changed` 按引用传给节点。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `isSmallComputeNode`、`fitsInlineLimits`、`takeComputeBody`、`addCompute`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`。`lib/transform/grhsim-stage3/shape.cpp` · `buildShape`、`localValues`、`lowerWrites`。
- **是否固定与归属** 取舍静态语句数、正文大小及函数调用开销，归分图。收益随节点分区和执行频率变化。
- **状态**　待迁移 → 分图。

### P-18 · 顺排活动字的部分函数

- **动作、依据与约束** `straight` 的字节组按生成文本大小装入部分函数。仅一部分时保留在活动字函数体内，多部分时为每片发射 `[[gnu::noinline]]` 函数，外层对当前活动字、该片槽掩码和 `eligible` 取交集以跳空。
- **条件** 各组含 1 至 8 个连续槽。当前片已有组且并入下一组后文本总长度严格大于 24 KiB（24576 字节）时另开一片，单组保持整体。预算包括组守卫及其正文。`straight` 单槽内联的 2048 字节上限见 P-17。组保持槽序，各位守卫重读实时活动字。
- **开关与默认** 设 `dispatch=straight` 时应用，三层默认见 P-15，字节预算为常量。
- **例子** ROB `r49-straight/model/grhsim_Rob_tu4.cpp` 的字 0 分三片。其第一片入口为 `if (active_[0] & eligible & 0xffffffffULL)` 后接 `compute_word_0_part_0(eligible, changed);`，掩码覆盖槽 0 至 31。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addCompute`、`addStraightComputeWord`。
- **是否固定与归属** 片边界改变函数调用和跳空守卫，归分图。收益取决于各片活动率与 Compute 分区。
- **状态**　待迁移 → 分图。

### P-19 · 局部活动字与共享活动表的函数边界

- **动作、依据与约束** 局部活动字 `switch` 执行需同步的节点前将清除选中位后的 `activeWord` 写回成员字，节点通过引用访问该字，执行后重载。同步的独立叶返回 `bool changed`。其余独立叶按值接收活动字并返回 `std::pair<std::uint64_t, bool>`。
- **条件** 要求 `dispatch=switch` 且局部活动字生效。同步由 `shape.nodeUsesActivityTables[N]` 决定，普通节点在有已规划的值表或状态表发布时为真，解码族在其活动字列表非空时为真。同步且内联时另开作用域，令其中的 `activeWord` 引用成员字。独立叶一律带 `[[gnu::noinline]]`。
- **开关与默认** `dispatch`、`activity-word-registers`、`dynamic-counts` 三层默认见 P-15，动态计数使局部活动字关闭。
- **例子** ROB `r49-output-combined/event-staged/model/grhsim_Rob_tu14.cpp` 的字 10 槽 0 写出 `active_[10] = activeWord;`、`changed |= compute_node_640();`、`activeWord = active_[10];`。同目录 `grhsim_Rob_tu19.cpp` 的字 20 槽 0 写出 `const auto result = compute_node_1280(activeWord);`、`activeWord = result.first;`、`changed |= result.second;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addCompute`、`addSwitchComputeWord`、`takeComputeBody`。`lib/transform/grhsim-stage3/shape.cpp` · `buildShape`、`planDecoder`、`planPublication`。
- **是否固定与归属** 同步和调用形式是分派结构取舍，归分图。代价随超节点的发布形态和执行频率变化。
- **状态**　待迁移 → 分图。

### P-22 · 来源追踪的超节点代表语句

- **图结构与生成的 C++** 已定超节点各成员的首个 FIRRTL 来源各得一票，按票数降序、同票按 `(file,line,instance,module,scala)` 升序保存，标为 `synthetic`。发射器使用节点 ID 查取这一来源并写出分派旁表和 `#line`。
- **条件** 每节点最多保留 8 个不同来源，记录超出的不同来源数，无来源成员不投票。带成员的节点生成节点来源对象。
- **开关与默认** pass 与 F54 Python 共同读取进程环境 `F54_PROVENANCE`，未设置时关，精确值 `1` 开。F54 Make 通用目标继承环境，LogPerf 包装用 `LOGPERF_PROVENANCE=1`。
- **例子** 若成员 `xor` 和 `add` 首来源均为 `A.fir:10`，另 9 个成员首来源各异，则 `A.fir:10` 排首，保留投票排序的前 8 项并记截断数 2。已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu19.cpp` 的字 0 槽 0 在 `case 0: {` 前写 `#line 274733 "f54_provenance.fir"`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `collectNodeProvenance`、`nodeOrigin`、`buildSkeleton`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`。`lib/emit/grhsim-stage3/writer.cpp` · `ProvenanceWriter::lookup`、`mark`、`writeDispatch`。
- **是否固定与归属** 已定超节点成员的调试来源采用固定排序与截断，归发射，沿用已有编号 P-22。
- **状态**　已实现。

### E-11 · 求值入口与轮相序

- **图结构与生成的 C++** `eval()` 先 `runtime_.beginEval()` 和 `p_input()`，每轮依次调用 `p_event()`、`p_compute()`、`p_nba()`。Compute 与 NBA 返回均为假时按需调用 `p_output()`、`p_output_effects()`，再调用 `runtime_.endEval()` 并返回。动态计数采样见 E-22。
- **条件** 上限为正数 `maxEvalRounds` 轮，从 `round=0` 到 `round=maxEvalRounds-1`，最后一轮仍可正常收敛。用完额度仍需续轮时抛 `std::runtime_error("F54 event schedule did not converge")`。活动驱动输出模式下，Output 和输出效果各自为空时省去对应入口和调用；普通模式下保留两入口。
- **开关与默认** pass `-max-eval-rounds=256`，F54 Python 独立驱动 `--max-eval-rounds=256`，F54 Make `F54_MAX_EVAL_ROUNDS=256`。香山脚本 `--max-round` 缺省 100000，F54 专用香山、ROB、LogPerf 包装传 256。续轮的 shape pass 默认 `legacy`，F54 Python 省略，Make `F54_ROUND_CONTINUATION` 为空，`precise` 用 `computeAgain` 命名 Compute 返回值。活动驱动输出直接 cones 默认 0，F54 Python 生成默认 1，Make `F54_ACTIVITY_DRIVEN_OUTPUTS` 为空。
- **例子** 活动驱动输出且两类输出语句都为空的 LogPerfEndpoint，`grhsim_LogPerfEndpoint_tu5.cpp` 写出 `p_event();`、`const bool computeChanged = p_compute();`、`const bool nbaChanged = p_nba();`，然后在 `if (!computeChanged && !nbaChanged) {` 内调用 `runtime_.endEval();`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPublicApi`、`buildSkeleton`。`lib/emit/grhsim-stage3/runtime_text.hpp` · `Runtime::beginEval`、`Runtime::endEval`。
- **是否固定与归属** 固定发射。相序与收敛条件由调度契约及已有续轮模式、输出形态给定。
- **状态** 已实现。

### E-12 · 已定输入批与 Event/Output 作用域

- **图结构与生成的 C++** 输入和输出效果的语句按序接入无参的 `p_input()` 和 `p_output_effects()`。Event/Output 按形态的块结束下标划定作用域，多块时生成 `p_event_scope_N()` 或 `p_output_scope_N()` 并按序调用。
- **条件** 块数小于等于 1 时正文直接放入阶段入口，保留其完整作用域。两块及以上时每块形成无参叶，待分批项为这些叶的调用。输出阶段入口的省略条件见 E-11，批切见 P-11。
- **开关与默认** 无独立阶段开关。三层函数预算见 P-11，Event/Output 块规划见 P-23。
- **例子** ROB `r49-output-phase/event-staged/model/grhsim_Rob_tu2.cpp` 的输入批用 `model_.reset` 的低位生成 `next`，在 `if (next != f54_storage_0[1]) {` 内更新影子并调用 `activateValue(0, ~std::uint64_t{0});`。同目录 `grhsim_Rob_tu323.cpp` 的输出批写出 `p_output_scope_0();`、`p_output_scope_1();`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPhase`、`addCone`、`buildSkeleton`。
- **是否固定与归属** 固定发射。按已有阶段与作用域边界写出各语句和调用。
- **状态** 已实现。

### E-13 · 已定超节点分段与共享帧

- **图结构与生成的 C++** 按 `shape.nodeSegments[N].ends` 发射 `[[gnu::noinline]] void compute_node_N_segment_K`。外层在前序之后、尾序之前逐段调用。 `fields` 非空时定义 `F54Frame_N`，节点体构造帧并逐段传引用。
- **条件** 段参数包含 `[[maybe_unused]] bool& changed`，局部活动字或动态计数生效时分别追加 `activeWord` 或 `f54_count_changed` 引用。有字段时在末尾带 `F54Frame_N& frame`。段调用本身按 P-11 分批。
- **开关与默认** 分段由 shape 选择。pass `-segment-large-supernodes=0`，F54 Python 省略，F54 Make `F54_SEGMENT_LARGE_SUPERNODES` 为空。函数预算及活动字、动态计数的三层默认分别见 P-11、P-15。
- **例子** ROB `r51/adjacent/model/grhsim_Rob_tu19.cpp` 的节点 1071 写出 `F54Frame_1071 frame;`、`compute_node_1071_segment_0(changed, frame);`、`compute_node_1071_segment_1(changed, frame);`。尾序读取帧的字 16、125 掩码。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `computeFrame`、`takeComputeBody`、`addCompute`、`addLegacyComputeWord`、`addStraightComputeWord`、`addSwitchComputeWord`。字段与段界生产位置见 P-92。
- **是否固定与归属** 固定发射。依照已定段界、帧字段和续轮参数生成调用。
- **状态** 已实现。

### E-14 · 推迟写的 NBA 入口

- **图结构与生成的 C++** `shape.nba[N]` 非空时生成 `nba_state_N(bool& changed)`，保留写顺序。 `p_nba()` 以 `changed=false` 开始，按状态索引升序调用这些叶并返回聚合标记。
- **条件** 只为空状态省略状态叶。无推迟写时 `p_nba()` 仍存在，`changed` 保持初值并被返回。状态内语句与状态叶调用分别按 P-11 分批。
- **开关与默认** 无独立开关，三层函数预算见 P-11。
- **例子** 交换例的状态 `reg_a:UInt<8>` 已剥离，其写口带事件门 `f54_storage_0[4]`、使能 `f54_storage_0[3]`、轮起始数据 `f54_storage_0[2]`。F54 R54 `regression-final/reference/directed/exchange/model/grhsim_top_tu0.cpp` 的 `p_nba()` 写出 `bool changed = false;`、`nba_state_0(changed);`、`return changed;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addNba`、`addPhase`、`addPublicApi`、`buildSkeleton`。
- **是否固定与归属** 固定发射。状态归属和写次序来自已有分区。
- **状态** 已实现。

### E-15 · 固定点迭代入口

- **图结构与生成的 C++** 每个已定固定点生成无参入口和带 `bool& changed` 的迭代体。入口调用 `f54_runtime::fixedPoint`，回调每次从 `changed=false` 开始，调用一次迭代体并返回变化标记。
- **条件** 每个固定点独立应用正数 `maxFixedPointRounds`，最多如此多次调用迭代体。任一次返回假即成功，用完额度仍变化时抛出带该固定点诊断的 `std::runtime_error`。迭代体按 P-11 分批。
- **开关与默认** skeleton pass `-max-fixed-point-rounds=256`，F54 Python 和 Make 无单独参数，沿用 256。函数预算见 P-11。
- **例子** F54 R03 `reference/directed/fixed-point/model/grhsim_top_tu0.cpp` 的固定点读取 `f54_fixed_o_1_v_1`、`f54_fixed_o_1_v_3`。入口写出 `f54_runtime::fixedPoint(256, "tmp_op_1 (f54.fixedpoint.top.1)", [this] {`，回调调用 `f54_fixed_o_1_iteration(changed);` 后执行 `return changed;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addFixedPoints`、`addPhase`、`buildSkeleton`。`lib/emit/grhsim-stage3/runtime_text.hpp` · `fixedPoint`。
- **是否固定与归属** 固定发射。迭代及耗尽处理来自已定固定点语义。
- **状态** 已实现。

### E-16 · Compute 槽到活动位

- **图结构与生成的 C++** 从零开始的 Compute 槽 `i` 对应 `active_[i / 64]` 的 `i % 64` 位。`active_` 为 `std::array<std::uint64_t, ceil(N/64)>`，其中 `N=activity.slots.size()`。`setActive(i)` 置该位。
- **条件** 以 `schedule.compute` 次序给节点编号并分字，以 `schedule.nodes.size()` 分配槽映射和活动数组。数组无槽时长度为 0。启用动态计数时 `setActive` 经 `countActive` 执行。
- **开关与默认** 字宽固定 64 位，遍历形态见 P-15，动态计数见 E-22。
- **例子** LogPerfEndpoint `grhsim_LogPerfEndpoint_internal.hpp` 生成 `std::array<std::uint64_t, 1120> active_{};` 和 `void setActive(std::size_t node) { active_[node / 64] |= std::uint64_t{1} << (node % 64); }`。参数 `node=65` 定位字 1 的 bit 1。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `buildActivityPlan`、`addActivity`、`addCompute`、`ActivityPlan::markActive`。`include/transform/grhsim-stage3/shape.hpp` · `activityWordBits`。
- **是否固定与归属** 固定发射。编号由已定 Compute 顺序给出，按固定字宽装箱。
- **状态** 已实现。

### E-20 · 初始化与状态导出入口

- **图结构与生成的 C++** `init()` 依序重置运行时、按需清性能计数、将活动字置为全一、调用 `initialize_storage()`、按需清动态计数。 `dumpState(std::FILE* stream) const` 在指针为空时返回，其余按给定导出语句写入。
- **条件** 运行时标识来自文件名去掉 `grhsim_` 前缀。 `Runtime::reset` 关闭已开文件、归零求值次数、恢复种子 `0x9e3779b97f4a7c15`，启用监视并清其待刷新标记、回调、旧快照及 strobe 队列。初始化与导出主体按 P-11 分批。
- **开关与默认** 三层函数预算见 P-11，计数条件及三层默认见 E-21、E-22。
- **例子** LogPerfEndpoint `grhsim_LogPerfEndpoint_tu5.cpp` 生成 `active_.fill(~std::uint64_t{0});`、`initialize_storage();`。其 `grhsim_LogPerfEndpoint_tu12.cpp` 的导出入口写出 `if (!stream) return;`、`dumpState_batch_1_0(stream);`，`stream` 是目的文件指针。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPublicApi`、`addPhase`、`buildSkeleton`。`lib/emit/grhsim-stage3/runtime_text.hpp` · `Runtime::reset`、`Runtime::closeFiles`。
- **是否固定与归属** 固定发射。初始化与导出按既定次序映射。
- **状态** 已实现。

### E-21 · 性能计数器的固定采样点

- **图结构与生成的 C++** 总是生成 `PerfCounters` 和 `perf_counters() const`。保留计数时在每次 eval、进入每轮和消费 Compute 活动位后计数，并在实际状态写的通知处累加写计数。关闭时省去 `perf_`，访问器返回 `{}`。
- **条件** `perfCounters = !elidePerfCounters || dynamicCounts`。第一、第二轮对应零基轮索引 0、1。 `computeBatchExecCount` 在消费每槽后、执行正文前加一。兼容字段 `commitBatchExecCount`、`commitEnableWordSkips`、`commitShadowExecCount` 在阶段三仅作值初始化。
- **开关与默认** pass `-elide-perf-counters=0`，F54 Python 省略，F54 Make `F54_ELIDE_PERF_COUNTERS` 为空，动态计数的三层默认见 E-22。
- **例子** LogPerfEndpoint `grhsim_LogPerfEndpoint_tu5.cpp` 生成 `perf_.round1Count += round == 0;`、`perf_.round2Count += round == 1;`、`++perf_.totalRoundCount;`。第二轮对应的后两项各加 1。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPublicApi`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`、`buildSkeleton`。`lib/transform/grhsim-stage3/shape.cpp` · `buildShape`、`Lowering::write`。
- **是否固定与归属** 固定发射。采样点随已定调度动作和计数设置落实。
- **状态** 已实现。

### E-22 · 动态计数插桩与置位统计

- **图结构与生成的 C++** 动态计数为每个节点分配执行和变化计数。Compute 入口增加节点执行数，并以本次执行的 `f54_count_changed` 布尔量累加变化次数。置位经 `countActive(word,mask)` 统计尝试及 0→1 转换，eval 收敛且完成 `runtime_.endEval()` 后调用 `observeDynamicCounts()`。
- **条件** 变化量由 Compute 中选定的持久结果、实际改变的状态写及解码结果变化产生。置位前统计 `popcount(mask)` 与 `popcount(mask & ~active_[word])`，随后按位或入活动字。精确模式返回新增掩码，传统模式返回 `void`。 `init()` 清两数组及两种置位计数。
- **开关与默认** pass `-dynamic-counts=0`，F54 Python 默认关闭，F54 Make `F54_DYNAMIC_COUNTS=0`。续轮三层默认见 E-11。生成模型的计数路径、偏移和步长见 E-05。
- **例子** ROB `r50-final-count/model/grhsim_Rob_internal.hpp` 生成 `f54_count_attempts_ += __builtin_popcountll(mask);`、`f54_count_transitions_ += __builtin_popcountll(mask & ~active_[word]);`、`active_[word] |= mask;`。参数掩码 `0b1100` 发布到旧字 `0b0110` 时分别加 2 和 1，活动字变成 `0b1110`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addActivity`、`takeComputeBody`、`addPublicApi`、`ActivityPlan::markActive`。`lib/transform/grhsim-stage3/shape.cpp` · `Lowering::publish`、`Lowering::write`、`lowerDecoder`。采样文件见 `lib/emit/grhsim-stage3/writer.cpp` · `renderDynamicCounts`。
- **是否固定与归属** 固定发射。按已有分区和计数设置写入固定仪表操作。
- **状态** 已实现。

### E-23 · 来源标记传递到语句和生成作用域

- **图结构与生成的 C++** Shape 的操作及值来源转换为 `ModelStatement` 的主来源和内部行来源。分批及锥体包装借首个有来源的语句或内部行设置来源。Compute 分派和段调用可使用节点来源，writer 据这些来源发射 `#line`。
- **条件** 来源开启时，`servedValue` 优先并产生合成值来源，同时直接返回该语句。否则有主操作就合并附加操作与 `provenanceOperations`，只有后者时取首项为主、其余为辅并标为合成。均无时继承所给的回退来源。包装继承的非合成来源标成合成。 `valueSites` 保存内部行的值来源，`straight` 嵌入正文时调整行偏移。
- **开关与默认** 三层来源开关见 P-22。
- **例子** LogPerfEndpoint `grhsim_LogPerfEndpoint_tu18.cpp` 的 `p_input_batch_1_0();` 与 `p_input_batch_1_1();` 前分别有 `#line 260910 "f54_provenance.fir"` 和 `#line 260974 "f54_provenance.fir"`。无参数的批调用继承各自批次首个有来源的语句或内部行。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `makeOrigin`、`takeStatement`、`takeCode`、`firstOrigin`、`scaffold`、`nodeOrigin`、`splitBody`、`addPhase`、`addCone`、`addNba`、`takeComputeBody`、三个 Compute 字扫描函数。`lib/emit/grhsim-stage3/writer.cpp` · `renderFunctions`、`ProvenanceWriter::lookup`、`mark`。
- **是否固定与归属** 固定发射。采用已定语句的词法来源及包装作用域，节点代表来源见 P-22。
- **状态** 已实现。

### E-24 · 通用模型 API 的兼容入口

- **图结构与生成的 C++** 公开类声明构造、析构并删除复制构造与赋值。兼容接口中，`set_runtime_profile_enabled(true)` 和 `configure_waveform(true, path)` 分别抛出对应的 `std::logic_error`，传假直接返回。 `dump_runtime_profile() const` 为空，`waveform_enabled() const` 返回假。
- **条件** `configure_waveform(bool enabled)` 固定转发 `enabled, nullptr`，路径重载只检查 `enabled`。
- **开关与默认** 无生成开关。运行时参数 `enabled` 控制是否抛出。
- **例子** LogPerfEndpoint `grhsim_LogPerfEndpoint_tu12.cpp` 生成 `configure_waveform(enabled, nullptr);` 和 `if (enabled) throw std::logic_error("F54 waveform capture is unsupported");`。 `waveform_enabled() const` 中生成 `return false;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPublicApi`。`lib/emit/grhsim-stage3/writer.cpp` · `renderHeader`、`renderApi`、`renderFunctions`。
- **是否固定与归属** 固定发射。按既定兼容接口生成公开声明、转发和实现。
- **状态** 已实现。

### E-26 · Compute 入口合并活动字的续轮请求

- **图结构与生成的 C++** `p_compute()` 将 `bool changed` 初始化为假，按活动字索引升序接入已经选定的字语句，最后返回该标记。普通 `switch` 和 `straight` 字入口通过引用更新它，局部活动字 `switch` 的返回值经 `changed |= ...` 并入。
- **条件** 字入口由 P-15、P-16 预先产生，调用列表可按 P-11 分批，批入口透传 `bool& changed`。空 Compute 列表直接返回仍为假的标记。
- **开关与默认** 无独立开关。函数预算、分派形态和续轮模式默认分别见 P-11、P-15、E-11。
- **例子** ROB `r49-output-combined/event-staged/model/grhsim_Rob_tu255.cpp` 的 `p_compute()` 生成 `bool changed = false;`、`p_compute_batch_0_0(changed);` 等批调用及 `return changed;`。首批在 `active_[0]` 非零时调用 `changed |= compute_word_0(pending);`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addCompute`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`、`splitBody`、`addPublicApi`。
- **是否固定与归属** 固定发射。字的扫描形态已选定，入口依照原索引和函数签名合并返回的续轮请求。
- **状态** 已实现。

## `grhsim-stage3-emit` · 模型文件发射

### P-06 · 函数翻译单元切分

- **动作与依据**　沿 `Skeleton.functions` 的顺序贪心打包相邻函数，给各组命名为 `<stem>_tuN.cpp`，组号从 0 起。
- **条件与约束**　每组至多 `maxTuFunctions` 个函数，估算源代码累计至多 512 KiB，恰等于预算可入组。每函数估算 128 字节加函数名、参数串的字节长度，每语句加文本长度和 8 字节。直排分派每个语句内换行另加 4 字节，来源指令的字节数不纳入。每组首个函数可单独超过字节预算，函数数上限必须为正。此切分保留函数、调用和调度顺序。
- **是否固定与归属**　决定函数的文件分组，当前登记为待迁分图。该分组是否属于 F55 的分图结构决定待定。
- **开关与默认**　骨架 pass 的 `-max-tu-functions=32`、`-dispatch=switch`。F54 独立驱动 `--max-tu-functions=32`、`--dispatch` 省略时沿用 pass。Make 的 `F54_MAX_TU_FUNCTIONS=32`、`F54_DISPATCH` 空，LogPerf 包装默认传 256 个函数。
- **例子**　函数依次为 `A(x), B(y), C(z)`，各估算 200 KiB，函数数上限为 32。第一组收 `A,B`，第二组收 `C`，分别写到 `<stem>_tu0.cpp`、`<stem>_tu1.cpp`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `functionGroups`、`writeModel`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildSkeleton`，`lib/transform/grhsim-stage3/passes.cpp` 的 `applyOption`。
- **状态**　待迁移 → 分图。

### P-07 · 活动表翻译单元切分

- **动作与依据**　沿 `Skeleton.tables` 的顺序贪心打包相邻表，按表数和总表项数限制 `<stem>_tablesN.cpp` 的大小，组号从 0 起。
- **条件与约束**　每组至多 `maxTuFunctions` 张表、`maxTuTableEntries` 个表项，恰等于上限可入组。两个上限必须为正，单表项数超限时报错。结构字段 `maxTuTableEntries` 的初值为 2048，正常骨架入口以 `max(65536, maxFunctionOps * maxTuFunctions)` 覆盖该值，先检查乘积是否超过 `size_t` 上限。表名、表内顺序及索引保持。
- **是否固定与归属**　决定活动表的文件分组，当前登记为待迁分图。该分组是否属于 F55 的分图结构决定待定。
- **开关与默认**　骨架 pass、F54 独立驱动和 Make 的函数操作数及 TU 函数数上限分别为 64 和 32。对应 `-max-function-ops`、`-max-tu-functions`，`--max-function-ops`、`--max-tu-functions`，`F54_MAX_FUNCTION_OPS`、`F54_MAX_TU_FUNCTIONS`。LogPerf 包装的 TU 函数数上限默认传 256。
- **例子**　LogPerf r60 的值读者表依次有 894 个偏移、65536 个读者项、7360 个剩余读者项。65536 项的上限令三张表分别从 `grhsim_LogPerfEndpoint_tables0.cpp`、`grhsim_LogPerfEndpoint_tables1.cpp`、`grhsim_LogPerfEndpoint_tables2.cpp` 开始。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `tableGroups`、`writeModel`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addActivity`、`buildSkeleton`，`lib/transform/grhsim-stage3/passes.cpp` 的 `applyOption`。
- **状态**　待迁移 → 分图。

### E-01 · 模型文件角色与清单

- **图结构与生成的 C++**　`Skeleton` 的名称、函数组、活动表组和类型能力标记形成公开头、内部头、运行时头和源、表头和分组源、函数组源和 API 源。普通函数体沿签名和语句顺序输出，语句的每条非空行增加四空格。生成 `Makefile` 和 `manifest.json`，清单的 `sources` 依次列函数组、表组、运行时和 API，`archive` 为拟归档的 `lib<stem>.a`。
- **条件**　`usesLargeBits` 时多写大位宽头。逐文件以二进制写 `.tmp` 后改名，计行缓冲为 65536 字节。C++ 统计只含生成的头与源。精确续轮写七类发布统计，来源追踪写四个来源字段。F54 驱动在模型目录同级暂存，发射成功后替换旧模型，发布改名失败时尝试恢复旧目录。目标为符号链接、已有非目录、检查点目录或其祖先，或者已有非空目录且关闭覆盖时拒绝。
- **是否固定与归属**　按给定分组和能力标记写产物，归发射。函数、活动表的分组决定见 P-06、P-07。
- **开关与默认**　emit 的 `-output` 必填、`-threads=1`。F54 独立驱动默认 4 线程并发布到 `<output>/model`，Make 对应 `F54_THREADS=4`、`F54_STAGE3_OUTPUT=$(F54_R03_WORK)/design`。香山入口默认 `<阶段产物目录>/model`，允许覆盖，根 Make `XS_GRHSIM_OVERWRITE_CPP=1`。续轮及来源默认见 E-25、E-07。
- **例子**　输入 `fileStem=grhsim_LogPerfEndpoint`、`className=GrhSIM_LogPerfEndpoint`、第 0 组函数。LogPerf r60 的 `grhsim_LogPerfEndpoint_tu0.cpp` 以 `#include "grhsim_LogPerfEndpoint_internal.hpp"` 起始，清单含 `"archive": "libgrhsim_LogPerfEndpoint.a"` 和 `"schema": "f54-stage3-model-v1"`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `writeModel`、`writeFile`、`indent`、`renderFunctions`、`renderManifest`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `runtimeHeader`、`runtimeSource`、`largeBitsHeader`。仓库根 `scripts/f54/stage3.py` 的 `generate_staged`、`publish_model`、`write_hdlbits_alias`、`generate_from_existing_entry`，以及 `scripts/wolvrix_xs_grhsim.py` 的模型目录与覆盖参数。
- **状态**　已实现。

### E-02 · 公开类和 Impl 的固定接口

- **图结构与生成的 C++**　`publicMembers` 及 `isPublic` 的方法写入公开类。内部声明和所有模型函数签名写入带模型引用及私有成员的嵌套聚合 `Impl`，内部签名将以 `::PerfCounters` 结尾的返回类型写为 `PerfCounters`。公开方法沿 `arguments` 顺序转发到 `impl_`，非 `void` 返回转发结果。
- **条件**　`maxNativeWidth > 64` 时公开头要求 `__BITINT_MAXWIDTH__` 已定义且至少达到该宽度。按 `usesLargeBits` 加入大位宽头，活动驱动输出的内部头增加 `<bit>`，计数构建的内部头增加 `<string>`，API 源增加 `<charconv>` 和 `<cstdlib>`。
- **是否固定与归属**　按上游给定的接口、签名和能力标记发射。
- **开关与默认**　计数在直接 pass 为 0，F54 驱动默认关闭，Make `F54_DYNAMIC_COUNTS=0`。活动驱动输出来自阶段二调度，直接 cones 为 0，F54 驱动省略时用 1，Make `F54_ACTIVITY_DRIVEN_OUTPUTS` 空。
- **例子**　输入无参的公开 `void eval()`、最大原生位宽 384。LogPerf r60 的 API 源生成 `void GrhSIM_LogPerfEndpoint::eval() { impl_->eval(); }`（合并排版），公开头生成 `#if !defined(__BITINT_MAXWIDTH__) || __BITINT_MAXWIDTH__ < 384`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `writeSignature`、`renderHeader`、`renderInternal`、`renderApi`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildSkeleton`、`addPublicApi`。
- **状态**　已实现。

### E-03 · Impl 聚合构造与对齐分配

- **图结构与生成的 C++**　为 `Impl` 单独分配存储，以 `noinline` lambda 作 placement new 并将模型引用用作聚合初始化实参，接给 `unique_ptr`。构造异常时按匹配的对齐分配方式释放并重抛。
- **条件**　按 `alignof(Impl) > __STDCPP_DEFAULT_NEW_ALIGNMENT__` 选择对齐分配重载，等于默认对齐时走普通重载。代码注释注明聚合初始化规避 Clang 的 16 位构造初始化项计数限制，单独分配用于约束优化时间。
- **是否固定与归属**　按统一的宿主构造方案发射。
- **开关与默认**　无独立开关。动态计数析构见 E-05。
- **例子**　`storage` 为已分配的对象空间，`model` 为当前模型引用。LogPerf r60 的 API 源生成 `return ::new (storage) Impl{model};` 和 `impl_.reset(construct(storage, *this));`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderApi`。
- **状态**　已实现。

### E-04 · 活动表声明与常量定义

- **图结构与生成的 C++**　每个 `ModelTable(name, entries)` 在表头声明为外部链接的 `const std::size_t` 数组，在对应表组 TU 包含表头后以 `constinit const std::size_t` 定义，保留给定表项顺序。
- **条件**　每行至多 12 个初始化项，每项后保留逗号。
- **是否固定与归属**　按已定表内容和 P-07 的组边界发射。
- **开关与默认**　无独立开关。
- **例子**　LogPerf r60 有 894 个值读者偏移量，前四个为 0、1098、1128、2220。`grhsim_LogPerfEndpoint_tables0.cpp` 生成 `constinit const std::size_t grhsim_LogPerfEndpoint_value_readers_offset_data_0[894] = {`，第一行数据以 `0, 1098, 1128, 2220,` 起始。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderTableHeader`、`renderTables`、`writeModel`。
- **状态**　已实现。

### E-05 · 动态计数快照与文件协议

- **图结构与生成的 C++**　计数模型的 API 源生成环境读取、周期观察、快照写入及析构末次快照尝试。文件为本机字节序的 `uint64_t` 序列，先写 7 项头（版本 1、执行数组长度、对齐周期号、eval 总数、轮总数、尝试数、变更数），再完整写执行数组和变更数组。两个数组各自按超节点 ID 排序。
- **条件**　环境数字按完整的无符号十进制解析，失败用缺省值，步长至少按 1 处理。路径非空且 `evalCount >= offset`、`(evalCount - offset) % stride == 0` 时可写，周期号为 `(evalCount - offset) / stride`。周期 0、8000、24000 写各自后缀，周期 1 或周期号被 250 整除时写 `.latest.bin`，含周期 0。析构只尝试 `.latest.bin`，仍检查对齐。先写 `.tmp`，完整写入并成功关闭才尝试重命名，失败时诊断并尝试清除临时文件。
- **是否固定与归属**　按启用的计数模式发射固定文件协议，归发射。
- **开关与默认**　直接 pass `-dynamic-counts=0`，F54 驱动默认关闭，Make `F54_DYNAMIC_COUNTS=0`。运行时 `WOLVRIX_F54_COUNTS_PATH` 默认空，`WOLVRIX_F54_COUNTS_EVAL_OFFSET=0`，`WOLVRIX_F54_COUNTS_EVALS_PER_CYCLE=1`。
- **例子**　路径 `run/counts`、offset=98、stride=2、evalCount=16098 得周期 8000。ROB r53 counts 的 API 源生成 `if (cycles == 8000) saveDynamicCounts(".8000.bin");` 和 `if (cycles == 1 || cycles % 250 == 0) saveDynamicCounts(".latest.bin");`，两条均执行。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderDynamicCounts`、`renderApi`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addActivity`、`addPublicApi`。
- **状态**　已实现。

### E-06 · 计数节点元数据

- **图结构与产物**　按从 0 起的超节点 ID 逐行写 `dynamic-count-nodes.tsv`，含类别、成员数、按名称排序的操作类型计数、说明样本、按成员顺序排列的图操作序号。序号按 `graph.operations()` 的顺序从 1 起，与节点 ID 及 Compute 槽区别开。
- **条件**　只有 emit 与骨架的动态计数设置一致且开启时写表。样本先列带有效状态声明的读写与调用，再列带符号的结果和操作，最后由成员补齐。把制表、换行、回车换为空格后去重，最多 3 项。
- **是否固定与归属**　按既定成员记录计数元数据，归发射。
- **开关与默认**　直接 pass `-dynamic-counts=0`，F54 驱动默认关闭，Make `F54_DYNAMIC_COUNTS=0`。
- **例子**　ROB r53 counts 的节点 2 仅含 `grh.eq`，成员 `tmp_op_1177` 的图操作序号为 545。文件行是 `2    combinational    1    grh.eq=1    grh.eq tmp_op_1177    545`（字段用制表符）。
- **代码位置**　`lib/transform/grhsim-stage3/passes.cpp` 的 `writeDynamicCountMetadata`、`StagePass::run`。
- **状态**　已实现。

### E-07 · 来源位置和分派旁表

- **图结构与生成的 C++**　函数入口 `entryOrigin` 标记签名和两侧花括号，语句来源标记每个非空文本行，直排嵌套语句以 `sites` 的行偏移切换来源，写成 `#line ID "f54_provenance.fir"`。每次标记的 `.sites.bin` 记录虚拟行、下一行的物理行、节点 ID 加 1（缺省为 0），为 3 个小端 32 位整数，共 12 字节。
- **条件**　追踪只给函数 TU 加指令。自 1 起按 TU 预留各函数 3 行及每语句 `1 + 换行数`，剩余段按 Compute 槽发射 `compute_word_<slot/64>`、节点 ID 和虚拟行。预留尾端（首个未分配编号）加 Compute 槽数须 `<= INT32_MAX`，各记录 ID 转换时须 `<= UINT32_MAX`。行 ID 在同一 TU 按来源集、用途和合成标记去重，Call 和 Dispatch 签入节点。每个 ID 在 `.lines.tsv` 保留首次的位置。
- **是否固定与归属**　将已有函数和语句来源映射到虚拟行，归发射。
- **开关与默认**　直接 pass 和 F54 驱动读取环境 `F54_PROVENANCE`，精确值 `1` 开，未设置时关。LogPerf Make 包装通过 `LOGPERF_PROVENANCE` 默认传 1。
- **例子**　LogPerf r60 的 `grhsim_LogPerfEndpoint_tu0.cpp` 开头为函数 `initialize_storage_batch_0_0()` 及其语句 `f54_state_0.fill({});` 分别生成 `#line 1 "f54_provenance.fir"` 和 `#line 2 "f54_provenance.fir"`，`0.lines.tsv` 把虚拟行 1 的首次出现记在 C++ 第 4 行。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderFunctions`、`ProvenanceWriter::mark`、`ProvenanceWriter::lineId`、`ProvenanceWriter::writeDispatch`、`provenanceId`、`nodeId`、`writeSite`、`writeProvenanceFile`、`writeModel`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildSkeleton`。
- **状态**　已实现。

### E-08 · 来源集合及用途编码

- **图结构与动作**　按供值、原操作、节点依次查来源，均缺省时用空来源集。含额外操作时合入它们的来源，累加已有截断数，并按文件、行、实例、模块、Scala 位置排序去重。各 TU 按首次出现分配局部字典，然后按 TU 顺序合并为从 1 起的全局来源和集合 ID。
- **条件**　用途按语句文本、操作种类和所属函数的固定次序匹配。活动、调用、边界及特定分派匹配优先，其后匹配持久装载、写口内的状态守卫／写入／数组、其他调用和数组、读取、边界、调度、普通运算及其他。形如 `case …: compute_node_…(); break;` 的行直接标记 `dispatch`。有原来源的语句继续保留合成标记，空来源指针记合成。字典保留截断数及有序来源 ID，文本字段转义反斜杠、制表、换行和回车，格式标记 `f54-compact-v1`。
- **是否固定与归属**　按固定的调试映射发射来源字典与用途。
- **开关与默认**　同 E-07 的 `F54_PROVENANCE`。
- **例子**　LogPerf r60 `grhsim_LogPerfEndpoint_tu0.cpp` 的 `f54_state_0[0] = static_cast<std::uint64_t>(0x0ULL);` 对应 `provenance/0.lines.tsv` 中虚拟行 3 的 `operation`、来源集 1。该集的来源 1 为 LogPerfEndpoint FIRRTL 第 13212 行。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `ProvenanceWriter::lookup`、`ProvenanceWriter::intern`、`linePurpose`、`purposeName`、`writeDictionaries`、`Dictionary::intern`、`writeField`、`renderFunctions`、`writeModel`。
- **状态**　已实现。

### E-09 · 生成 Makefile 与可选 PCH

- **图结构与产物**　沿模型文件清单写源、头、从源派生的对象文件列表及构建规则，默认目标 `all` 构建静态库，`clean` 清除归档、对象、PCH 和相应临时文件。归档及 PCH 先写 `.tmp` 再替换。普通对象依赖各声明头，复用 PCH 的对象依赖内部头对应的 PCH。
- **条件**　生成 Makefile 的 `F54_MODEL_PCH` 精确为 `1` 时 API 和函数 TU 复用内部头 PCH。某些外围构建包装也可传 PCH 覆盖文件。只有 `CXX` 来源为 make 内建默认或未定义时赋 `clang++`，`CPPFLAGS` 未指定时为空。
- **是否固定与归属**　按给定文件和使用者的构建选项发射宿主构建规则，归发射。
- **开关与默认**　生成 Makefile 未设置 `F54_MODEL_PCH`（实际关），香山 F54 构建包装默认 1。生成文件 `CXXFLAGS=-std=c++20 -O1 -Wno-psabi`、`AR?=ar`。F54 独立脚本及 Stage 3 Make 包装默认传 `clang++` 和 `-std=c++20 -O2 -Wno-psabi`。独立 `--generate-only` 默认关，Make `F54_STAGE3_COMPILE=1`，传 0 时打开 `--generate-only`。
- **例子**　LogPerf r60 的 `Makefile` 写出 `PCH := $(INTERNAL_HEADER).pch` 和 `PCH_OBJECTS := $(filter $(MODEL_STEM)_tu%.o $(MODEL_STEM)_api.o,$(OBJECTS))`。内部头为 `grhsim_LogPerfEndpoint_internal.hpp`，当 `F54_MODEL_PCH=1` 时只有 API 和函数组对象获 PCH 依赖。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderMakefile`、`writeModel`。仓库根 `scripts/f54/stage3.py` 的 `compile_command`、`compile_model`、`run_case`、`main`，`scripts/f54/stage3.mk` 和 `scripts/f54/xiangshan-build.mk`。
- **状态**　已实现。

### E-10 · 系统文件描述符分配与输出路由

- **图结构与生成的 C++**　`$fopen(path[, mode])` 调用 `Runtime::open`。省略 mode 时尝试按 `"w"` 打开，以最小空闲单比特值 `4, 8, …, 0x40000000` 作描述符。指定 mode 时从 `0x80000003` 找到最小空闲编号。两者在打开失败或编号用尽时返回 0。
- **条件**　描述符高位 `0x80000000` 为 1 时按完整值选一个文件，标准输出和标准错误分别认 `0x80000001`、`0x80000002`。高位为 0 时，低位 1、2 选标准输出和标准错误，其他位与已打开的低位描述符相交即选中。文件任务首参必须为可转换成 `uint32_t` 的位值。显式关闭删除所选文件项，写文件短写或显式关闭失败均报错。运行时复位、析构和终止任务关闭剩余文件。
- **是否固定与归属**　按系统函数签名和运行时描述符解释规则发射。
- **开关与默认**　无独立开关。
- **例子**　无文件占用且 `path` 打开成功，`$fopen(path)` 返回 4，将 `1 | 4` 交给 `$fwrite` 同时写标准输出和该文件。LogPerf r60 的运行时源生成 `for (std::uint32_t descriptor = 4; descriptor < singleFile; descriptor <<= 1) {`，输出时按 `if (selected && std::fwrite(text.data(), 1, text.size(), file) != text.size())` 检查短写。
- **代码位置**　`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemFunction`、`Lowering::systemTask`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `asDescriptor`、`Runtime::open`、`Runtime::taskArguments`、`Runtime::write`、`Runtime::close`、`Runtime::closeFiles`、`Runtime::reset`、`Runtime::~Runtime`。
- **状态**　已实现。

## `grhsim-stage3-verify` · 校验

### E-90 · 会话输入、计划版本与检查点

- **图结构与动作**　阶段三要求图具有阶段一导入标记与 `grhsim.model=event-staged`。Local 或 Shape 在当前会话优先取得与图匹配且已验证的阶段二会话调度，以它建立新计划并移除该缓存。无这类会话调度时复用已有的有效阶段三计划，否则从图元数据读调度并建计划。Local 或 Shape 重新运行时丢弃旧 Shape、骨架和已验证标记。Verify 汇总阶段二调度、可选 LocalPlan 和当次 Shape 的诊断。
- **条件**　计划绑定 Design 实例、GraphId 和设计 revision。校验开始先清已验证标记及旧骨架，三个校验均通过才可设标记。传检查点路径且图缺少阶段二检查点元数据时，先写调度元数据，再写该顶层及其设计检查点，成功后同步 revision。Model 和 Skeleton 先要求已验证标记，Skeleton 消费 Shape，再构建或复验须重跑 Shape。Shape 与骨架的动态计数、有效活动字寄存器和有效性能计数开关应匹配，emit 必须有骨架且动态计数一致。
- **是否固定与归属**　按固定的输入、失效和验收协议消费现有结构，归发射。
- **开关与默认**　pass 的 `-top` 缺省时依序尝试单图 kernel、唯一设计顶层、唯一工作图，否则报错。`-threads=1`，`-checkpoint` 缺省为空。F54 驱动默认 4 线程并写 `stage3.json`，`--from-stage2`、`--no-checkpoints` 缺省关。Make 默认 `F54_THREADS=4`、`F54_STAGE3_FROM_STAGE2=0`、`F54_STAGE3_CHECKPOINTS=1`。香山入口默认写检查点，staged 往返校验默认关，专用香山与 ROB 生成目标显式关闭检查点。
- **例子**　`-top=Rob`、当前 revision 的 Shape 已构建，Verify 全部通过且提供 `-checkpoint=stage3.json`，导出的 `stage3.json` 含阶段二调度。当前会话没有适用计划时 Verify 报 `Run grhsim-stage3-shape on the current checkpoint in this session first`。香山启用往返时另在新会话重放 Local、Shape、Verify，逐字节比较新旧检查点。F54 驱动在来源追踪开且 Verify 报告有来源缺失时停止发射。
- **代码位置**　`lib/transform/grhsim-stage3/passes.cpp` 的 `StagePass::run`、`StagePass::selectGraph`、`applyOption`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildSkeleton`。仓库根 `scripts/f54/stage3.py` 的 `run_stage3`、`generate_staged`、`generate_from_existing_entry`，`scripts/wolvrix_xs_grhsim.py` 的 `run_event_staged`。
- **状态**　已实现。

### E-91 · 校验局部计划与语句覆盖

- **图结构与动作**　按原图、冻结分区和快照选项重新导出可选 LocalPlan，比较各超节点计划、总统计及三类节点统计。按既定成员比对 Compute、Event、Output、各状态 NBA 和固定点体的语句来源。Compute 的省略成员仅在有局部计划且节点属非解码族时从预期集合剔除，合并语句通过 `additionalOperations` 继续消费成员。
- **条件**　各节点对应语句、门、分段、分派语句数及活动表使用标志，NBA 行数与状态数一致，边界值按原数量与顺序保留，类名和文件名非空。门文本非空，且恰在节点无事件门时为 `true`。分段首端点大于 0，严格递增且末端等于语句数，无段时共享帧字段须为空。语句代码非空，连续同主来源只消费一次，未标主来源的语句可充当骨架。固定点名须唯一且非空，实例数须与 Compute、Event、Output 中各固定点操作的出现次数一致，每个实例须有诊断文本及可查找的 `bodyGraph`。
- **是否固定与归属**　固定验收既定成员、顺序和语句覆盖，归发射（F54 约束三、七）。
- **开关与默认**　直接 pass `-threads=1`，F54 驱动及 Make 默认 4。局部校验使用快照里的开关值。
- **例子**　Compute 节点依次有 `a = x + y` 和 `b = a ^ mask`，无局部省略。连续三条有来源的形态语句依次标为 `a,a,b` 时通过，先标 `b` 则报 `Compute node … expected shape for …`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkStatements`、`verifyShape`，`lib/transform/grhsim-stage3/local.cpp` 的 `verifyLocalPlan`、`NodePlanner::run`，`lib/transform/grhsim-stage3/passes.cpp` 的 `StagePass::run`。
- **状态**　已实现。

### E-92 · 校验精确续轮的活动掩码

- **图结构与动作**　按 Compute 顺序从图上重新计算边界值及状态活动掩码。核对每节点唯一的 Compute 槽、边界和状态行数量、值回退索引范围、状态字区间与事件重采样标记。
- **条件**　仅在 Shape 启用精确续轮时运行。每字 64 位，分别以槽号除以 64、模 64 作字索引和位索引。边界值跳过无所属 Compute 节点及同一生产节点的使用、事件操作的 operand 0（锁存写口例外）、延迟显示的 operand 2 及以后。比较值掩码时要求 `readsProducer=false`。值重采样要求无可观察事件脉冲、边界有生产者且供 Event，且该值定义不在 Event 锥内。状态重采样取决于 Event 锥是否读此状态。状态以读者和其他写者为目标，发布者若同时为读者仍保留。向后位包含槽号 `<=` 发布槽的目标，边界无发布槽时向后掩码为 0。
- **是否固定与归属**　固定校验既定分区的活动位和续轮语义，归发射（F54 P2）。
- **开关与默认**　Shape 的 `-round-continuation=legacy`，F54 驱动省略时沿用，Make `F54_ROUND_CONTINUATION` 空。直接校验 pass `-threads=1`，F54 驱动及 Make 默认 4。
- **例子**　值 `v=x+y` 的发布槽为 10，槽 1、70 中的普通 Compute 运算均消费 `v`。字 0 的目标、向后掩码为 `0x2, 0x2`，字 1 为 `0x40, 0`。漏字 1 则报 `Incorrect forward/backward activity for v`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkActivity`、`verifyShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::valueMasks`、`ActivityPlan::stateMasks`、`ActivityPlan::stateMask`。
- **状态**　已实现。

### E-93 · 校验解码结果槽和活动表

- **图结构与动作**　逐族核对数量、节点归属、输入和结果池名称、行数，再按结果边界值检查活动字及事件重采样标志。将各族结果范围按池分组，核对同池各范围无重叠。
- **条件**　输入和结果池名称非空，节点归属该族，节点各有一条形态语句和一条分派语句。使用活动表标志须与本族活动字数组非空一致。第 `i` 行结果槽为 `resultBase + i`，活动字半开区间从上一行末端起，末端允许相同且不得超数组长度，最终须覆盖全部活动字。无结果边界时该行活动字为空且无需重采样。同池结果半开区间可首尾相接。
- **是否固定与归属**　核对已定的解码布局，归发射（F54 P2、约束七）。
- **开关与默认**　无阶段三独立开关。
- **例子**　同池第一族以 `x` 比较 0 到 7，基址 8，输出占槽 8 至 15。另一族以 `y` 比较 0 到 7，基址 16 时不相交，改为 15 则报 `Decoder result slots overlap in …`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkDecoders`、`verifyShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::valueMasks`。
- **状态**　已实现。

### E-94 · 校验输出来源与直写绑定

- **图结构与动作**　传统输出核对 Output 锥语句，并要求活动驱动的绑定及延迟发布标志为空。活动驱动路径的 Output 锥及其作用域边界必须为空，只有开启延迟发布且存在输出绑定时才有收敛后的发布语句。
- **条件**　绑定顺序为普通输出在先，然后每个双向端口依次取 `_out` 和 `_oe`，总数等于输出数加双向端口数的两倍。绑定值须一致，成员名以 `model_.` 起始且后缀非空，所有绑定的成员名唯一。Compute 来源需定义归 Compute 且有生产者的输出边界，Event 来源需定义归 Event，输入直通需无定义且为输入或双向输入值。直写要求未启用延迟发布，每个值至多一个直写绑定。
- **是否固定与归属**　固定校验既定的输出源和绑定，归发射。
- **开关与默认**　活动驱动输出取自阶段二调度，直接 cones 为 0，F54 驱动省略时用 1，Make `F54_ACTIVITY_DRIVEN_OUTPUTS` 空。
- **例子**　若 `x=a^b` 由 Compute 产生，要作为活动驱动的 `model_.out` 的源，`x` 须是有生产者的输出边界。同值已经绑定 `model_.out` 直写时再绑定 `model_.out2` 直写，报 `Invalid activity-driven binding for output port out2`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkOutputPorts`、`verifyShape`。
- **状态**　已实现。

## `grhsim-stage3-model` · 阶段三旧模型

### E-95 · 现行阶段三静态语句成本记录

- **图结构与产物**　`f54-m3-r37-v1` 用 LocalPlan 的前后静态成本分别除以原 Compute 成员数，成员数为 0 时返回 0。日志报告 `I_op=before -> after`。可选 JSON 保留两个比率、成本和逐节点成员数及成本，局部改写总量和组合／写／调用三类统计，以及 Shape 改写统计。分派、独立 Event／Output／NBA 和固定点内部迭代均不计。
- **条件**　要求计划已通过 Verify。无 LocalPlan 时将九项局部选项全部关闭重新估算。Skeleton 消费了 Shape 时 JSON 的 Shape 统计各字段为 0。F54 完整驱动在 Skeleton 前写 `model.json`，来源追踪启用时另附各 pass 的来源覆盖统计。
- **估算常数**　每成员成本从 1 起。第一结果为小于 64 位的原生标量且基线或未省掩码时加 1。普通 mux、带反相的布尔选择、除余、动态移位和动态切片加 2，其他布尔选择加 1，直接取条件加 0。静态切片的起点非零加 1，拼接或数组构造每操作数加 2。改写为局部投影表达式时 mux 加 2，每个非零低位的片段另加 1，已有替代值时省该运算种类附加费。每个已发布结果加 3，每个持久操作数加 1。改写后略过省掉的成员，合计扣除省掉的操作数装载和条件检查，最低为 0。
- **是否固定与归属**　按既定分区记录固定静态估算，属于发射登记范围内的旧诊断。F55 §9.2 将撤下该 pass。
- **开关与默认**　pass `-model-output` 缺省为空（只记日志），`-threads=1`。F54 驱动固定写 `<output>/model.json`，线程默认 4，Make 以 `F54_STAGE3_OUTPUT` 设独立入口产物目录，`F54_THREADS=4`。
- **例子**　LogPerf r60 的 `event-staged/model.json` 记录 382186 个原 Compute 成员，成本前 1579642、后 1380772，实际 `"i_op_before": 4.133175992841182`、`"i_op_after": 3.612827262118445`。
- **代码位置**　`include/transform/grhsim-stage3/stage3.hpp` 的 `modelVersion`，`lib/transform/grhsim-stage3/passes.cpp` 的 `StagePass::run`、`evaluateModel`、`Model::perOperation`、`writeModelRecord`、`writeLocalStats`，`lib/transform/grhsim-stage3/local.cpp` 的 `NodePlanner::operationCost`、`NodePlanner::estimate`、`buildLocalPlan`。仓库根 `scripts/f54/stage3.py` 的 `run_stage3`。
- **状态**　已实现，按 F55 计划撤下。

## Pass 清单

| Pass | 所在文件（相对 `wolvrix/`） | 现有职责 | 规则 | F55 第 9.2 节去向 |
| --- | --- | --- | --- | --- | --- |
| `grhsim-stage3-local` | `lib/transform/grhsim-stage3/local.cpp`、`lib/transform/grhsim-stage3/local-bits.hpp`、`lib/transform/grhsim-stage3/passes.cpp` | 按调度生成局部等价改写、读取及缓存计划 | S-61、S-62、P-61、S-63、S-64、S-65、S-66、S-67、S-68、S-69、S-70、P-62、P-63、P-64、P-65、E-90 | 等价改写迁至化简，依赖当前超节点和状态版本的规划迁至分图。 |
| `grhsim-stage3-shape` | `lib/transform/grhsim-stage3/shape.cpp`、`lib/transform/grhsim-stage3/skeleton.cpp`、`lib/transform/grhsim-stage3/passes.cpp` | 选择存储、写守卫、分段、活动表和表达式形态并构造语句 | P-81、P-82、P-83、P-84、P-85、P-86、P-87、P-88、P-89、P-92、P-91、P-90、P-93、E-70、E-71、E-72、E-73、E-74、E-75、E-76、E-77、E-78、E-79、E-80、E-81、P-45、S-31、S-32、S-33、S-34、P-46、P-47、P-48、P-49、P-50、P-51、P-52、E-31、E-32、E-33、E-34、E-35、E-36、E-37、E-38、E-39、E-40、E-41、E-42、E-43、E-44、E-45、E-46、E-47、E-48、E-49、E-50、E-51、E-52、E-10、P-12、P-13、P-20、P-21、E-17、E-18、E-19、E-25、E-90、P-23、E-82 | 按条目迁至化简或分图，固定映射归发射。 |
| `grhsim-stage3-skeleton` | `lib/transform/grhsim-stage3/skeleton.cpp`、`lib/transform/grhsim-stage3/passes.cpp` | 建立求值阶段、超节点入口、活动表、固定点入口和公开 API | P-92、P-11、P-12、P-13、P-14、P-15、P-16、P-17、P-18、P-19、P-20、P-21、P-22、E-11、E-12、E-13、E-14、E-15、E-16、E-17、E-18、E-19、E-20、E-21、E-22、E-23、E-24、E-25、E-26、E-90 | 形态取舍迁至分图，固定骨架归发射。 |
| `grhsim-stage3-emit` | `lib/emit/grhsim-stage3/writer.cpp`、`lib/emit/grhsim-stage3/runtime_text.hpp`、`lib/transform/grhsim-stage3/passes.cpp` | 按模型骨架发出 C++ 源、头、Makefile、清单及辅助数据 | E-25、P-06、P-07、E-01、E-02、E-03、E-04、E-05、E-06、E-07、E-08、E-09、E-10、E-90 | 固定映射归发射。函数和表的翻译单元分组由代码现状补登记为分图决定。 |
| `grhsim-stage3-verify` | `lib/transform/grhsim-stage3/verify.cpp`、`lib/transform/grhsim-stage3/local.cpp`、`lib/transform/grhsim-stage3/passes.cpp` | 校验调度、局部计划和形态，按需写检查点 | E-90、E-91、E-92、E-93、E-94 | 发射。迁移局部规则时随相应规则迁移其专属校验。 |
| `grhsim-stage3-model` | `lib/transform/grhsim-stage3/passes.cpp`、`lib/transform/grhsim-stage3/local.cpp` | 用旧静态成本统计 Compute 成员的 I_op | E-95 | 按计划撤下。分图指导模型另按 F55 第 7 节建立。 |

## 开关清单

默认值按直接 pass、F54 Python、Make 以及生成模型的运行时分别记载。仅列直接入口的局部开关在 Python 和 Make 中没有独立转发。外层别名与底层开关指向同一行为时合计一个开关。正数参数须完整解析且大于零，布尔 pass 参数只接受 `0` 或 `1`。pass 参数语法为 `-key=value`，同一 pass 重复传同一个键会报错。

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
| `-dispatch` | `--dispatch`、`--event-staged-dispatch`、`F54_DISPATCH` | pass `switch`，F54 Python 缺省不转发，Make 空 | 选 `switch` 或 `straight`，影响扫描、内联、活动字和 TU 字节估计，P-06、P-15～19、P-21、E-23 |
| `-round-continuation` | `--round-continuation`、`--event-staged-round-continuation`、`F54_ROUND_CONTINUATION` | pass `legacy`，F54 Python 缺省不转发，Make 空 | 选 `legacy` 或 `precise`，P-12～13、P-20～21、P-84～85、E-01、E-11、E-17～19、E-22、E-25、E-73、E-77、E-92 |
| `-dynamic-counts` | `--dynamic-counts`、`--event-staged-dynamic-counts`、`F54_DYNAMIC_COUNTS` | 0 | 三个 pass 传同一值。加入计数，强制保留性能计数并关闭活动字局部寄存器形态，P-15～17、P-19、P-21、E-02、E-05～06、E-21～22、E-73～75、E-77、E-90 |
| `-inline-limits` | `--inline-limits`、`--event-staged-inline-limits`、`F54_INLINE_LIMITS` | pass 0，F54 Python 缺省不转发，Make 空 | 启用带字节预算的 switch 内联选型，P-17 |
| `-activity-word-registers` | `--activity-word-registers`、`--event-staged-activity-word-registers`、`F54_ACTIVITY_WORD_REGISTERS` | pass 0，F54 Python 缺省不转发，Make 空 | 在允许的位置用局部活动字，P-15～16、P-19～21、P-84、E-19 |
| `-elide-perf-counters` | `--elide-perf-counters`、`--event-staged-elide-perf-counters`、`F54_ELIDE_PERF_COUNTERS` | pass 0，F54 Python 缺省不转发，Make 空 | 去掉性能计数存储与自增，动态计数构建强制保留，E-21、E-74～75 |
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

下表的逐字节判断均为推断，按 F55 第 9.1 节的默认配置评估。迁移时保留现有阈值、语句顺序以及名称分配方式。当前发射表共有 54 条待迁移，14 条归化简、40 条归分图。P-92 在分图表共用编号，跨表统计只计一次。

| 类别 | 规则 | 去向 | 逐字节一致的条件 |
| --- | --- | --- | --- |
| 局部等价改写 | S-61～70、S-31～34 | 化简 | 单独传递等价证明及原发射别名时可保留。同一计算提前改写进 GRH 可能改变成员集合、分图结果、槽名和来源，直接全图启用时难以保留。 |
| 读取缓存、存储布局和表达式形态 | P-45～52、P-61～65、P-81～83、P-90～91、P-93 | 分图 | 传递相同叶布局、地址、可见性、缓存位置、解码槽与语句形态可保留。直接改写 GRH 或重建命名顺序可能改变文本。 |
| 守卫、写批和活动通知 | P-12～13、P-20～21、P-84～89 | 分图 | 传递相同运行区域、成员顺序、写组边界、活动字行和续轮标记可保留。重新按使能或活动率切组可能改变函数、帧和掩码。 |
| 运行入口及代码边界 | P-11、P-14～19、P-23、P-92 | 分图 | 保持函数名、签名、修饰符、成员和调用顺序，保留活动字及共享帧的传递方式。 |
| 翻译单元切分 | P-06～07 | 分图，归属待定 | 保持文件分组、字节估算和表项预算。来源 TU 的虚拟行分配随分组改变。 |

## 运行时保留分支

- `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `Runtime::taskArguments` 保留 `fflush` 分支，用单文件描述符匹配或按多文件位掩码选择文件后调用 `std::fflush(file)`。LogPerf r60 的 `grhsim_LogPerfEndpoint_runtime.cpp` 带有这段运行时文本。正常阶段三系统任务入口由 `lib/transform/grhsim-stage3/shape.cpp` 的 `makeOperation` 调用 `Lowering::systemTask`，其白名单会对 `$fflush` 报 `Unsupported stage-three system task $fflush`。
