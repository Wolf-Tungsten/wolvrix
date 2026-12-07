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
- **条件**
  - 可移除的单一无形状二态结果，宽度 ≤64 位。支持常量、复制、加减乘除余、位逻辑、三种移位、选择、拼接、重复、三种切片、普通／case／wildcard 相等比较、关系比较、逻辑和归约。
  - 常量须有可物化的 `constValue`。`assign` 若已按 S-61 直接替换，跳过表达式查重。
  - 同守卫共用查重域。其他成员在组合节点共用一个域，在其余节点按不可移除成员分隔时间段。
- **开关与默认** `-cse=1`、`-effect-nodes=1`。被省略操作的来源按 S-61 附到已有定义。
- **例子** 无符号 16 位 `a,b`，同域且未发布的 `u=bitXor(a,b)`、`v=bitXor(a,b)` 原供 `w=bitOr(u,v)` 使用，保留 `u` 并改用 `bitOr(u,u)`。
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

- **匹配与结果** 可证明表达式的有效位宽上界不超过声明位宽时登记 `expressionWidth`。使用该标记发布 ≤64 位无形状逻辑存储时，采用目标类型转换。普通 `concat` 经拼接汇编路径发布，未传入此标记。
- **条件**
  - 运算可移除且仅有一个 ≤64 位无形状二态结果。已经登记别名并省略的结果提前退出。
  - 替身用其上界。比较、逻辑、归约和选择的布尔式用 1，普通选择取改写后两臂上界的最大值。状态读用声明宽度，原常量或物化的已知位常量用实际有效位数。
  - 无重叠的静态切片取 0。其余仅 ≤64 位标量二态源按起点平移上界，负界归 0。拼接要求所有输入均为 ≤64 位无形状二态值，逐段累加声明宽度并取非零段最高有效位。同类源上的重复取末次偏移加源界，非正次数或零源取 0。
  - 以下分支均要求首操作数是 ≤64 位无形状二态值。复制仅在可能为负且结果增宽时视为界未知。逻辑右移、动态切片及非负算术右移沿用源界。左移零值取 0，已知移位量 ≥ 源与结果宽度最大值时取 0，其余已知量加到源界，未知量无上界证明。
  - 以下二元分支也要求第二操作数是 ≤64 位无形状二态值。与取较小界，或／异或取较大界，加法取较大界加一（任一界为 0 时取较大界），乘法取两界之和（任一界为 0 时取 0），除余取左界。两端都有符号时，可能为负的操作数视为界未知，除余任一可能为负即界未知。
  - 基础界超过结果位宽、有已知位事实，而且既无替身也无自定义表达式时，可以补证。仅支持两操作数均为 ≤64 位无形状二态值且至少一端无符号的与／或／异或，在结果及两操作数宽度的最大值下计前导已知零。
- **开关与默认** `-widths=1`，附加证明用 `-known-bits=1`，写和调用节点由 `-effect-nodes=1` 控制。
- **例子** 无符号 6 位 `x,y` 的 `u=add(x,y)` 声明为 7 位。表达式最大为 126，上界为 7，因此保留 `std::uint8_t` 转换并省位掩码 `& 0x7fULL`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::expressionWidth`、`knownExpressionWidth`、`width`、`planMember`、`boundedWidth`、`booleanResult`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`publish`、`makeOperation`、`addAssembly`。
- **是否固定与归属** 由静态位宽上界固定消去冗余掩码。归化简的是等价证明，C++ 的转换和清理由 E-32 发射。
- **状态**　待迁移 → 化简。

### S-64 · 已知位折叠为常量

- **匹配与结果** 以已知零位、已知一位推导结果。可移除的非恒量运算尚无值替换且每位均已知时，用显式位宽的无符号十六进制常量替代。原常量的 X/Z 在分析中压为零。
- **条件**
  - 单一结果及普通运算的每个操作数均为 ≤4,096 位无形状二态逻辑，且有操作数。原常量和已有值替身单独提供位事实。仅当每位均已知且最高置一位的零基位置加一 ≤64 时，生成替代常量。全零值的有效位数为 0。
  - 常量、复制、与／或／异或／同或、静态切片、拼接和选择可提供位事实，按位非另要求结果宽 ≤ 源宽。选择条件未知时，仅保留两臂共有的已知零或一。
  - 三种移位和动态切片要求移位量全部已知，左移以源宽和结果宽的最大值为上界，其余以源宽为上界。带符号算术右移越界时重复符号位，其余越界补零。
  - 布尔与／或／非、与／或及其取反归约可根据已知位推导真值。相等族可凭同一规范值、一对相反已知位或双方完全已知来确定结果。关系比较只在两端完全已知时求值，且仅在双有符号时作有符号比较。异或／同或归约在这里仅产生未知的布尔位事实。
- **开关与默认** `-known-bits=1`、`-effect-nodes=1`。
- **例子** 未知无符号 8 位 `x` 与 `k=8'h00`，`bitAnd(x,k)` → `8'h00`。同一二态值 `eq(x,x)` → `1'h1`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::knownResult`、`bits`、`planMember`、`supportsKnownBits`、`constantBits`。`lib/transform/grhsim-stage3/local-bits.hpp`，`KnownBits::{constant,complete,truth,resize,slice}`、`localConstantBits`、`localBitwise`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`literal`。
- **是否固定与归属** 固定等价改写，用常量消去求值。
- **状态**　待迁移 → 化简。

### S-65 · 用已知位消去恒等运算

- **匹配与结果** 条件有已知置一位或全部已知为零的 `mux(c,t,f)` 使用选中臂。对与／或，另一端完全已知，且该常量可能强制修改的位已分别证明为零／一时，使用原值。对异或，另一端须恒零。
- **条件**
  - 运算可移除，只有一个结果，结果及所有操作数均为 ≤4,096 位无形状二态逻辑。需要已知位事实，且尚未选出值替身。有可物化常量时优先走 S-64。
  - 替身与结果同宽同符号。位运算可各试一次两端，另一端按结果宽度调整，仅两输入皆有符号时使用符号扩展。选择的条件必须能由已知位判真或判假。
  - 替换仍在原成员位置赋值或发布，后续 S-70 可省去无使用的结果。
- **开关与默认** `-known-bits=1`、`-effect-nodes=1`。
- **例子** 本节点先定义常量 `4'h0` 和 `8'h0f`。无符号 4 位输入 `x` 与高零拼成无符号 8 位 `v=concat(4'h0,x)`，`bitAnd(v,8'h0f)` → `v`。本节点先定义 1 位常量 `1'b1`，未知的无符号 8 位 `data,hold` 参与 `mux(1'b1,data,hold)` → `data`。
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
- **条件**
  - 消费者为可移除的静态切片，产生无形状二态单结果且无值替身及自定义表达式。
  - 源为 >64 位无形状二态且未发布，图中的唯一使用来自该切片。源有同域的局部事实，源计划未省略、无值替身及自定义表达式，且未改成布尔式。
  - `0 ≤ low < 源宽` 且 `结果宽 ≤ 源宽 − low`。源运算各实参均为可用的无形状二态值。拼接要求单个输入覆盖全段，其他支持的运算要求每个数据实参覆盖全段，选择条件仅参加类型和可用性检查。
- **开关与默认** `-wide-slices=1`、`-effect-nodes=1`。
- **例子** 无符号 64 位 `hi,lo` 组成未发布的 `wide=concat(hi,lo)`，唯一用户 `sliceStatic(wide,low=72,width=8)` 改为 `sliceStatic(hi,low=8,width=8)`，省略 `wide`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planMember`、`planWideSlice`、`saveExpression`、`published`、`availableIn`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **是否固定与归属** 只改写可省去宽构造或缩小位运算的单用表达式。对双输入和选择限零起点，避免重复引入移位。
- **状态**　待迁移 → 化简。

### S-69 · 常索引选中数组构造的单个输入

- **匹配与结果** 一维 `arrayCreate` 仅有一个常索引 `sliceArray` 使用时，取读取位置对应的构造实参的规范值，省略原构造。
- **条件**
  - `sliceArray` 尚未省略，且无值替身和自定义表达式，产生无形状二态结果。
  - 构造结果未发布，秩与索引数均为 1，只在该读取处使用。构造定义在本节点内、先于读取且与之同域。守卫内还要求副作用时间段相同。
  - 优先取规范索引的局部常量事实。没有该事实时，认直接由原始 `constant` 定义的 ≤64 位无形状二态索引，定义可以在其他节点。索引按无符号位型读取，须小于构造实参数。
- **开关与默认** `-aggregates=1`、`-effect-nodes=1`。
- **例子** 同节点内未发布的 `r=arrayCreate(a,b)`，`a,b` 是 8 位，唯一用户 `sliceArray(r,1'b1)` 直接用 `b`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planAggregateRead`、`constantBits`、`fact`、`sameRegion`、`published`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **是否固定与归属** 以静态索引选择等价操作数并消去构造。
- **状态**　待迁移 → 化简。

### S-70 · 删除无可见使用的局部结果

- **匹配与结果** 逆序走访仍保留的成员，从使用位置标活操作数。至少有一个结果、所有结果均未使用且未发布的纯运算或状态读可省略。不动点、无结果成员及副作用成员保留。
- **条件** 读入实际使用的值替身、局部表达式条件／底数组／部件和已缩短选择的操作数。边界、锥可见值、输出和双向端口是根。
- **开关与默认** `-dead=1`、`-effect-nodes=1`。
- **例子** 8 位 `a,b` 形成未发布的 `t=bitXor(a,b)`，另有 `out=bitAnd(a,b)`。`t` 无使用时省略 `bitXor`，保留输出及 `bitAnd`。
- **代码位置** `lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::dropDead`、`operands`、`published`、`removable`。消费处为 `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape` 内 `lowerWrites`。
- **是否固定与归属** 删除无可观察结果的求值。
- **状态**　待迁移 → 化简。

### P-62 · 从整数组状态快照改为单叶直读

- **动作** 省略 `registerReadPort` 的整个数组快照，将 `sliceArray` 绑定到原状态声明与规范化后的索引。
- **依据与条件**
  - `sliceArray` 保留且无值替身及自定义表达式，结果为无形状二态逻辑。索引至少一个，个数等于快照视图的数组秩。
  - 快照必须由 `registerReadPort` 定义，未发布且仅有该使用。读口在同节点较早定义且与读取同域，守卫内还要求同副作用时间段。
  - 索引取规范值，地址按原状态声明的形状发射。结果为无形状二态逻辑，地址有效时直接取状态叶，越界产出零值。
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
- **依据与条件**
  - 仅 `registerWriteArrayPort` 或 `registerWriteArrayMaskPort`。操作数槽 0、1 分别为事件门与写使能，后接索引、数据和可选掩码。索引数等于状态秩。
  - 数据是等状态叶宽的无形状二态逻辑。有掩码时掩码也须为无形状二态逻辑。计划本身无叶宽上限。
  - 发射在有形状状态的数组分支使用该标记，普通写、守卫写和 P-89 的写批均可消费。独立 NBA 路径没有局部计划。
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

- **动作** Compute 为边界值、DPI 调用结果、采样系统函数结果及输入分配或复用持久槽。Event 和 Output 按外读、跨块使用及已绑定公开成员选择持久存储。其余仍需存储的值按阶段和守卫声明局部槽。
- **依据与条件**
  - 输入可复用 P-82 绑定的公开成员。普通 Compute 仅为边界结果和 held 结果新建持久槽，held 指 `dpicCall` 和 `effect=sample` 的系统函数结果。解码行单独获得连续 `std::uint8_t` 槽，已有同值 Compute 槽时报错。
  - Event、Output 仅为外部读取、被同一锥其他块消费或是 Event 的阶段二边界的结果新建持久槽。两者均可沿用既有同值槽。Event 外读包括门检测结果、NBA 全部操作数，并在活动驱动输出模式纳入公开输出和延迟显示槽 2 起的数据。Output 外读始终包括后两类。
  - Compute 已有同值槽时优先使用自己的槽，否则可引用 Event 槽。普通局部跳过持久槽和已省略的结果，推迟到写守卫的局部值在守卫中声明。分段时仅实际跨段引用的局部槽进入帧，独立写守卫的专属生产者在守卫中声明，见 P-92。
- **约束** F54 P1、P2、P4。跨块值可存活，门控值只在本节点有效，Event 的读仍按轮首采样。
- **开关与默认** `-max-function-ops` 在直接 pass、F54 Python 和 Make 均默认 64 个原图操作。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。
- **例子** Event 第 1 块末尾计算 `u=bitXor(clk,reset)`，第 2 块执行 `v=bitAnd(u,en)` 后以 `v` 做 `edgeDetect`。`clk,reset,en,u,v` 均为 1 位，`u` 因跨块使用有持久槽。若两个位运算同块，且 `u` 无外读且不在阶段二边界集合中，`u` 使用局部槽。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`、`addConeFields`、`localValues`、`segmentValues`、`SegmentLocals::finish`、`Lowering::storage`。
- **是否固定与归属** 以使用者和函数分区决定存储及跨边界传递。无源图复制，无画像输入，边界传递量随活动率变化。
- **状态**　待迁移 → 分图。

### P-82 · 为活动驱动输出选择直写、镜像和收敛后发布

- **动作** 启用活动驱动输出后，以图值建输出发布记录。能直写时首个同型公开成员兼作主存储，其余为镜像。图中有任意 DPI 调用、`finish`、`stop` 或 `fatal` 时，全部输出使用各值的脏位在收敛后更新。未启用时在 Output 锥后统一写端口。
- **依据与条件**
  - 仅在活动驱动输出模式建立发布记录，包括双向端口的 `_out` 和 `_oe`。按无定义、Event 定义或其他定义区分输入、Event 和 Compute 来源。
  - 全图任一 `dpicCall`，或任一名称为 `finish`、`stop`、`fatal` 的 `systemTask`，即启用延迟发布。名称允许一个前导 `$`，判断与运行使能无关。同值的多个延迟端口共用一个脏位。
  - 直写要求未启用延迟发布、同值尚无直写成员、同值非解码结果，且公开类型等于实际的私有存储类型。其余端口登记为镜像。普通结果仅在发布目的槽与该值的 Compute 槽相同且有发布记录时更新镜像或脏位，采样输入和解码行各走专用发布路径。
- **约束** F54 P1、P2、P5。求值过程中能够终止或进入宿主的回调可能读取公开数据，延迟策略保留上一轮已发布值的可观察性。
- **开关与默认** `schedule.cones.activityDrivenOutputs` 由分图交入。直接 cones 默认 0，F54 Python 省略时为 1，`F54_ACTIVITY_DRIVEN_OUTPUTS` 默认空。
- **例子** 无符号 8 位 `r=add(a,b)` 接 `outA,outB`，且无上述副作用。首个可用成员 `model_.outA` 作主槽，结果变化时赋给 `outB`。若增加 `dpi(fire,enable,r)`，`r` 使用私有槽并在收敛后同时赋给两个端口。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`、`externallyObservesOutputs`、`mirrorOutputs`、`publishOutputs`、`lowerDeferredOutputs`、`Lowering::publish`、`inputCode`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`。
- **是否固定与归属** 在存储共享、立即镜像和收敛后发布之间选择，可能增加复制和脏位操作。布局与活动率影响收益。当前取舍由类型、锥、观察者决定。
- **状态**　待迁移 → 分图。

### P-83 · 选择边界值发布的变化检测方式

- **动作** 有活动读者或 Event 重采样标记的 Compute 边界，窄二态标量可无条件写回并以 `0 − 比较结果` 形成零或全一掩码。其他类型、已观察的公开源槽在变化分支内写回。借用数组经 `std::equal` 判变、`std::copy` 拷贝。已观察的 Real 槽按 64 位表示比较。
- **依据与条件**
  - 无条件写回要求在有活动槽的 Compute 节点中发布边界，目标为 ≤64 位无形状 Logic，且该目的槽未被输出发布记录观察。观察的判据是该值有发布记录且目的槽等于其 Compute 持久槽。
  - 无边界、Output、使用独立存储的 Event，或同时无活动通知及 Event 重采样的边界，走普通路径。普通路径对观察槽先比较再写入和发布。动态计数仅在 Compute 节点内且目的槽为该值的 Compute 持久槽时记录变化。
  - 其他有通知的发布先判变再存储并通知。借用数组比较和复制覆盖目的槽的全部叶。固定点体先走 E-78 的变化反馈。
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
- **依据与条件**
  - 限普通 Compute 超节点。至少两个本节点生产的边界结果引用同一值回退表行，或至少两个状态写口指向同一个需表回退的状态。不同值可共用同一回退行，状态按声明索引计数。
  - 每个发布或写口照常独立判变、存储和维护 Event 重采样或计数，仅延后合并后的活动表通知。解码族和 NBA 各走专用路径。
- **约束** F54 P2、P3。通知的并集不能漏读者，不改写入顺序，也不以最终值覆盖中间的变化判断。
- **开关与默认** 无独立开关。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。`-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。
- **例子** 普通 Write 超节点内，两个写口 `registerWritePort(f,e0,d0; q)`、`registerWritePort(f,e1,d1; q)` 都写 8 位状态 `q`，其读写目标占 9 个活动字，已分配状态表行。任一写实际改变状态就将同一个 `f54_state_changed_N` 置真。节点退出时若该标志为真，通知该行一次。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`planPublication`、`coalescesPublication`、`appendPublications`、`buildShape`、`Lowering::publish`、`Lowering::write`。
- **是否固定与归属** 根据同节点的重复表行选择合并，可能添加布尔写和分支。收益依赖分区与变化率。无图运算复制和画像输入。
- **状态**　待迁移 → 分图。

### P-86 · 用同组同使能的相邻写建立共享守卫段

- **动作** 写超节点内，连续至少两个具有相同 `f54.state.write-group` 属性及相同使能 ValueId 的写口共用使能守卫，段内不再逐写读使能。分段形态先采样使能到帧或局部变量，后续片段复用。
- **依据与条件**
  - 仅扫描 `NodeKind::Write` 原成员。相邻成员均须为写口，携带相同的 `int64_t` 属性 `f54.state.write-group`。缺标注、非写口、组号或使能 ValueId 改变均结束候选段。
  - 锁存写的使能取操作数 0，其余写取操作数 1。至少两条写才成段。各写保留自己的掩码与索引有效性检查。
- **约束** F54 P1、P3、P4。组内写序按原节点；守卫段使能只采样一次，即使段内状态变化；写口的掩码和索引条件仍分别保留。
- **开关与默认** 无阶段三独立开关。局部计划缺少守卫记录时由 shape 重算。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。
- **例子** Write 节点中，8 位状态 `q` 的相邻写口 `registerWritePort(fire,en,d0; q)`、`registerWritePort(fire,en,d1; q)` 同带组 7，共用可变使能 `en`。发射一个 `if (en != 0)` 包住依次判变的两次写。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `planGuardedWrites`、`writeGroupId`、`writeEnable`、`buildShape` 内 `lowerWrites`、`Lowering::groupWrite`、`Lowering::write`，`lib/transform/grhsim-stage3/local.cpp` 的 `NodePlanner::planRegions`。
- **是否固定与归属** 选出相邻写段并合并守卫，可能增加跨段临时值，无图运算复制，收益依赖使能活动与分区。
- **状态**　待迁移 → 分图。

### P-87 · 将专属生产者移入共享写守卫段

- **动作** 自节点尾向首，把只供同一共享段的单结果生产者移入该段守卫，按原拓扑次序执行。
- **依据与条件**
  - 先有 P-86 共享段。候选须尚未归入守卫，恰有一个非持久结果，为状态读或纯操作，并排除固定点。
  - 结果至少有一个用途。每个用途均须位于本节点更后的成员，且已归入同一共享段。结果不能是该段采样的使能。逆序扫描让已迁入的生产者也成为同段使用者。
  - 状态读仅在节点无该状态写口，或该状态首写不早于段首时迁入。发射跳过局部计划已省略的生产者。
- **约束** F54 P1、P4。守卫外不可见被推迟结果。守卫内状态读先于可能更新其状态的写。
- **开关与默认** 有 P-86 共享段即尝试。优先使用局部守卫记录，缺少记录时由 shape 重算。`-effect-nodes` 直接 local pass 默认 1，F54 Python 与 Make 无独立转发。分段形态及三层默认见 P-92。
- **例子** Write 节点先计算 8 位 `u=add(a,b)`，随后相邻写口 `registerWritePort(fire,en,u; q)`、`registerWritePort(fire,en,v; q)` 共用组 7。若 `u` 无持久槽且只供第一条写的数据槽，就在共享守卫内的两次写之前计算。若更早的 `a=registerReadPort(; s)` 只供 `u`、无持久槽且段前无对 `s` 的写，也可迁入。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`planGuardedWrites`、`buildShape` 的 `lowerWrites`、`emitProducer`；`lib/transform/grhsim-stage3/local.cpp`，`NodePlanner::planRegions`。
- **是否固定与归属** 变更执行区域，不复制运算。省下的执行数取决于使能真假频率及写分区，无画像输入。
- **状态**　待迁移 → 分图。

### P-88 · 将孤立写的宽数据构造移入写守卫

- **动作** 在共享段外，沿写口数据输入向上追独占生产者，移动宽复制链和至多一条末端构造。状态读留在原位，推迟的旧位置作为覆盖验证占位。
- **依据与条件**
  - 扫描 Write 超节点中尚未归入共享段的写口。从数据槽启动追踪，锁存写和两种显式掩码写取倒数第二槽，其余取末槽。
  - 每一步的值须宽至少 128 位且无持久槽，仅用于当前消费者的指定槽。定义须在本节点且严格早于消费者。
  - 可移动的定义为 `assign`、`concat`、`arrayCreate`、`combArrayUpdate`、`replicate` 或 `mux`。接受 `assign` 后追其操作数 0，接受其余任一形态后停止。至少接受一个生产者才记录。
- **约束** F54 P1、P3、P4。保持写顺序，写口数据依赖仍引用在原位置采样的状态值。可见的结果不迁入。
- **开关与默认** 无独立开关，优先用 local 记录，缺少记录时由 shape 重算。`-effect-nodes` 直接 local pass 默认 1，F54 Python 和 Make 无独立转发。
- **例子** `q` 为 128 位状态，`t=concat(hi,lo)`，`hi,lo` 各 64 位；`u=assign(t)` 唯一供 `write(q,fire,en,u)`。将 `t,u` 移进 `en` 守卫并保持顺序。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `planGuardedWrites`、`dataOperand`、`buildShape` 内 `emitProducer`、`lowerWrites` 及 `Lowering::guardedWrite`。`lib/transform/grhsim-stage3/local.cpp` 的 `NodePlanner::planRegions`。
- **是否固定与归属** 按阈值、节点与独占使用条件选择延迟执行，不复制运算，省下的计算取决于使能活动率及分区。
- **状态**　待迁移 → 分图。

### P-89 · 连续数组写选择表驱动或非内联批

- **动作** 大节点或 NBA 状态写区间内，识别连续且 C++ 写体相同的数组写。相同形态的连续写可发成表循环，其余按函数操作数上限装入依次调用的 `noinline` 引用捕获 lambda。
- **依据与条件**
  - 当前 Compute 节点或单一状态的 NBA 列表总操作数须严格大于 `maxFunctionOps`。候选须为有形状状态的连续写。
  - 普通组遇共享段、需延迟计算数据的写口、下一个外层缓存入口或片段边界结束。只有连续写数大于上限，或已分段且连续写数至少为 2 时才发写批。
  - 共享组在同一守卫段和片段中收集，遇下一个守卫缓存入口结束。此路径即使只收一条也交给写批发射。
  - 忽略由外层处理的事件门和使能槽，并将可识别的持久池索引参数化。连续子段的操作数名列表和生成写体须一致。普通至少 8 行、共享至少 2 行才可成表。表内只放变化的池索引，无变化列时按重复次数循环。其余每批最多 `maxFunctionOps` 条。两种批都用立即调用的 `noinline` lambda。
- **约束** F54 P2、P3、P4。保持原写序、各参数消费时机、写范围和变化通知；Compute 的事件门与共享使能仍在外面。
- **开关与默认** `-max-function-ops` 在直接 pass、F54 Python 和 Make 均默认 64 个原图操作。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。
- **例子** ROB r56 on `grhsim_Rob_tu309.cpp` 的 `compute_node_20378` 包含超过批阈值的连续数组写。批中一个同型子段的 8 行 `static constexpr std::size_t write_rows[][2]` 从 `{84478,63,}` 到 `{84485,70,}`，每行从 `f54_storage_0[row[0]]` 取使能、`f54_storage_2[row[1]]` 取索引。数据槽 `f54_storage_1[1150]` 各行相同，写体直接引用。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `storageCell`、`Lowering::arrayWrite`、`Lowering::arrayWrites`、`Lowering::write`、`buildShape` 内 `lowerWrites`。
- **是否固定与归属** 依据写体、布局、区间长度与守卫选择布局，可能加运行时表读取和调用。无图写口复制，体量与执行收益依赖分区和活动率。
- **状态**　待迁移 → 分图。

### P-92 · 大超节点的函数分段

- **动作** 超节点保持一个活动位及事件门，节点内按原成员计数切片。切片后以发射语句中的实际引用判定局部值。跨片段值放进共同帧，仅在一段出现的值局部声明，未被引用的槽不声明。
- **依据与条件**
  - `maxFunctionOps` 必须为正。开启分段且原成员数严格大于上限才尝试切片，解码族走专用发射。到原成员上限的倍数及节点末尾尝试断开，空或重复端点跳过。
  - 共享守卫的生产者数达到上限时，先在采样使能前尝试断开，随后每满上限个生产者再尝试。保持单条形态语句完整。
  - 未持久化、未省略且不在孤立写准备代码中的结果可分配片段槽。有跨段引用进帧，仅在一段出现声明为局部，无引用跳过。守卫使能、缓存、活动掩码和通知可另取得槽或帧字段。
  - 至少两个有效段尾或有帧字段才登记分段。段尾须严格递增，首个大于 0，末个等于语句数。有帧字段时必须有段尾。
- **约束** F54 P1～P4。所有片段沿原顺序作为同一节点执行。跨片的共享写守卫只采样一次。已选择聚合的活动掩码和表通知在节点尾统一发布。
- **开关与默认** `-max-function-ops` 在直接 pass、F54 Python 和 Make 均默认 64 个原图操作。`-segment-large-supernodes` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_SEGMENT_LARGE_SUPERNODES` 默认空。
- **例子** 上限为 64，开启分段。普通 Compute 节点有 65 个成员。原序下标 63 的 8 位 `u=add(a,b)` 无持久槽，下标 64 的 `v=bitXor(u,c)` 使用它。两条形态语句分属两片且都引用 `u`，因此用帧传递 `u`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `SegmentLocals::finish`、`segmentValues`、`buildShape` 中的 `lowerWrites`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `takeComputeBody`、`addCompute`，`lib/transform/grhsim-stage3/verify.cpp` 的 `verifyShape`。
- **是否固定与归属** 在带帧切片与一个函数体之间选择。无图运算复制，可增加参数、字段和调用，收益取决于分区及编译阈值，动态成本随活动率变化。
- **状态**　待迁移 → 分图。

### P-91 · 从常量密度选择解码查找结构

- **动作** 把已识别的互斥比较族的输入翻译成序号（0 表示无命中）。连续常量用偏移直接产生序号，带孔的密集常量用偏移查 `slots`，稀疏常量用压缩二叉树。
- **依据与条件**
  - 仅用阶段二已分配给超节点的解码族。常量行非空，按无符号常量严格升序，输入转为 `std::uint64_t`。令 `span=最大常量−最小常量`。
  - `span < 2 * 行数` 走密集分支。若 `span+1 == 行数`，命中序号为偏移加一，否则查 `uint32_t` 槽表，空洞为 0。两者均要求无符号偏移 `offset <= span`。
  - `span >= 2 * 行数` 走稀疏树。各区间按首尾常量异或的最高置位分叉，叶上的完整常量相等才返回该行序号。
- **约束** F54 P2。保持每个原相等比较的真假，只有变动的行发布。
- **开关与默认** 阶段三无独立密度参数，解码族由前段给出。
- **例子** `x` 为无符号 16 位，八个一位结果 `q_i=eq(x,c_i)` 使用同宽常量 `10,11,13,14,15,16,17,18`，八条比较已被阶段二编成同一个解码节点。用 `offset=x-10` 和 `slots={1,2,0,3,4,5,6,7,8}`，`x=12` 的序号为 0，八个比较均为假。末行常量从 18 改成 100 时，跨度为 90，选择稀疏树。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`decoderLookup`、`lowerDecoder`。
- **是否固定与归属** 选择不同计算和数据结构，可能引入查表与比较。开销随命中分布、执行频率及布局变化，无实时画像。
- **状态**　待迁移 → 分图。

### P-90 · 选择宽写口的位段比较形态

- **动作** 标量 Logic 写和数组通用途径均在目的叶宽严格大于 64 位时先调用 `stateDiffers`，随后在变化分支内赋值。其余一般写先构造 `next` 再比较。由 P-64 选出的单叶直写始终对 `next != cell` 判变。
- **依据与条件**
  - 无形状目标须是 Logic 且宽度严格大于 64 位。数据和掩码位偏移均为 0。无掩码时变化分支直接赋数据，有掩码时归一化合成值。
  - 有形状目标优先检查 P-64 的直写标志。直写比较 `next != cell`。通用路径仅在目标叶宽严格大于 64 位时比较位段。多叶数据用对应叶的位偏移，单叶或数据宽等于叶宽的广播填充用 0。掩码位偏移在单叶时为 0。
  - 通用宽叶无掩码且数据存储叶宽等于目标叶宽时，变化分支直接赋源叶。锁存写始终带掩码。
- **约束** F54 P2、P3。以同一有效掩码计算变化并更新，维持发布和写序。
- **开关与默认** 64 位为固定界限。`-aggregates` 直接 local pass 默认 1，F54 Python 和 Make 无独立转发。
- **例子** 无掩码的 `registerWritePort(fire,en,d; q)` 中，若 `q,d` 是 352 位无形状 Logic，则在使能守卫内以 `stateDiffers<352,352>(q,d,0)` 判变，再赋 `q=d`。若宽度是 32 位，则先归一化 `d` 得 `next`，再比较 `next != q`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`Lowering::write`；运行时比较映射见 E-52。
- **是否固定与归属** 依据值宽与状态片选择先判差异或先构造候选值，可能增加逐字比较；实际成本随数据变化率和存储形态变化，无图运算复制与画像输入。
- **状态**　待迁移 → 分图。

### P-93 · 同型输入镜像的单叶条件写

- **动作** 对数组输入逐叶采样。若私有目标与一个公开输出复用存储，仅在叶变化时写入。其余数组输入逐叶写并累计变化。采样结束后，任一叶变化才发一次活动通告，并发布适用的值镜像。
- **依据与条件**
  - 输入值有数组形状，且绑定某个活动驱动输出作为其非空 `publication.direct`。由 P-82 在输出未延迟发布、该值尚无直写绑定、该值为非解码结果且公开与私有 C++ 存储类型相同的情况下选出。
  - 源索引按公开数组各轴展开，目的槽按扁平索引写入。普通数组输入每叶累积变化并赋值。无形状输入走标量判变路径。
- **约束** F54 P2。每次求值采样一次，数组任一叶变化都通告一次，避免漏标。
- **开关与默认** 无独立开关。活动驱动输出直接 cones 默认 0，F54 Python 省略时为 1，`F54_ACTIVITY_DRIVEN_OUTPUTS` 默认空。
- **例子** 图输入 `in` 与输出 `out` 同取一个 `UInt<8>[4]` 值，启用活动驱动输出，图没有使输出延迟发布的调用。`out` 是该值唯一公开输出，公开与私有类型均为 `std::array<std::uint8_t, 4>`。每叶发射 `if (model_.out[i] != next) { model_.out[i] = next; input_changed = true; }`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`inputCode`、`buildShape`。
- **是否固定与归属** 依据已有存储分区选择值检查与存储形态，无图运算复制。分支和写入频率受输入变化率影响。
- **状态**　待迁移 → 分图。

### E-70 · 为已选的持久值和状态生成类型池

- **图结构与生成的 C++** 每个已选持久槽按 C++ 类型进入连续编号的池，池以首次出现的类型排序，槽按登记顺序分配。状态池名为 `f54_state_N`，值池名为 `f54_storage_N`。生成 `std::array<T,N>{}`，初始化时先 `.fill({})`，再应用各状态的初始化记录。已选自动值以阶段前缀与值 ID 声明。
- **条件与开关** 输入、边界和其他持久值先按 P-81／82 决定存储。绑定公开成员的值直接复用该成员。其余持久值按实际 C++ 类型入值池。已调度状态使用独立状态池，整个数组类型可作一槽。已省略的值不声明局部槽，推迟的局部声明随守卫发射。无独立开关。
- **例子** r60 `grhsim_LogPerfEndpoint_internal.hpp` 的 33,037 个 `uint64_t` 状态槽声明 `std::array<std::uint64_t, 33037> f54_state_0{};`，一组 `uint8_t` 持久值声明 `std::array<std::uint8_t, 16475> f54_storage_0{};`。同模型 `grhsim_LogPerfEndpoint_tu0.cpp` 发射 `f54_state_0.fill({});` 和首条状态常量初始化 `f54_state_0[0] = static_cast<std::uint64_t>(0x0ULL);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp`，`Storage::add`、`Storage::declare`、`buildShape`、`addState`、`localValues`。
- **是否固定与归属** 固定承载已确定的槽与类型，无画像、分区取舍或运算复制。
- **状态**　已实现。

### E-71 · 输入边界归一化采样和变化通告

- **图结构与生成的 C++** 每个公开输入按私有类型归一化到持久槽。无形状值用 `next != destination` 判变；数组按后续维长的乘积从扁平叶号算各轴下标，逐叶清理，数组全体采完后通知一次。若有活动输出发布记录，同步镜像或置脏位。
- **条件与开关**
  - 每次 `eval` 在轮循环前采样普通输入和双向端口的 `_in`。目的地是私有槽或 P-82 选出的直写公开成员，无独立输入开关。
  - 标量仅比较不同时写入。数组有直写发布记录时逐叶比较后写入，否则逐叶写入并累计变化，见 P-93。
  - 值变化时才发活动通知或更新输出发布记录。没有边界或没有实际活动读者时省略读者通知。有输出记录仍可继续镜像或置脏位。
- **例子** r60 `grhsim_LogPerfEndpoint_tu13.cpp`，1 位公开 `model_.reset` 与私有 `f54_storage_0[1]`。摘录 `const auto next = static_cast<std::uint8_t>(((model_.reset) & 0x1ULL));`、`if (next != f54_storage_0[1]) {`、`f54_storage_0[1] = next;`、`activateValue(0, ~std::uint64_t{0});`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `inputCode`、`clean`、`activation`、`portCell`、`buildShape`、`publishOutputs`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::valueChanged`、`buildSkeleton`、`addPublicApi`。
- **是否固定与归属** 固定应用端口类型、存储槽和活动行，写与通知不复制图运算，无画像或分区取舍。
- **状态**　已实现。

### E-72 · 公开输出转换和脏位扫描

- **图结构与生成的 C++** 镜像端口按公开类型转换，≤64 位有符号 Logic 先按实际位宽解释符号，数组逐叶还原原下标。延迟输出每 64 个源占用一个 `uint64_t` 脏字。收敛后 `std::exchange` 清字，按 `countr_zero` 选择置位，写该源的所有端口，再用 `dirty &= dirty - 1` 消掉最低置位。
- **条件与开关** 此转换用于普通 Output 锥后写端口，以及活动驱动模式下的即时镜像和延迟镜像。符号解释仅用于 ≤64 位有符号 Logic 标量或同类数组叶。延迟布局由 P-82 选择，至少有一个延迟源才建脏位数组。`F54_PROVENANCE` 缺省关闭，精确值 `1` 时标注非空镜像代码的值来源，LogPerf Make 包装默认传 1。
- **例子** ROB r56 on `grhsim_Rob_tu324.cpp`，第 0 个脏字第 0 位关联无符号 1 位 `f54_storage_0[937]`。摘录 `auto dirty = std::exchange(f54_output_dirty_[0], 0);`、`switch (std::countr_zero(dirty)) {`、`case 0:`、`model_.io__DOT__enq__DOT__canAccept = static_cast<bool>(f54_storage_0[937]);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `outputCode`、`signedValue`、`portCell`、`publishOutputs`、`mirrorOutputs`、`lowerDeferredOutputs`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`、`buildSkeleton`。
- **是否固定与归属** 固定转换已定的公开表示和发布计划，无画像、活动率或分区取舍，无图运算复制。
- **状态**　已实现。

### E-73 · 发射已选的值变化检测与活动通知

- **图结构与生成的 C++** 普通局部值赋给目的槽。有通知的 Compute 边界按 P-83 已选的掩码或分支方式实现比较保存，并按 P-84／85 的聚合计划写活动字或调用表通知。固定点体比较结果并 OR 到 `changed`。Event 只用自己的局部存储时按普通赋值。
- **条件与开关**
  - 固定点体走 E-78。其余值需要边界和既定活动通知或 Event 重采样，且处于 Compute 或与 Compute 共用存储的 Event，才走边界通知路径。普通路径仍在已观察的目的槽变化时发布输出，并处理借用数组的复制。
  - 有活动槽的 Compute 按 P-83 选择无条件保存或变更分支，然后按 P-84／85 的计划聚合或直接通知。精确模式下视行记录请求 Event 重采样。
  - 动态计数只标有超节点且目的地为该值的 Compute 持久槽时的变化。`-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。`-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。
- **例子** r60 `grhsim_LogPerfEndpoint_tu51.cpp`，将 65 位中间量 `f54_l_438225` 的低 64 位发布给 `f54_storage_1[8286]`，摘录 `auto next = static_cast<std::uint64_t>((f54_l_438225 >> 0));`、`const auto change_mask = -static_cast<std::uint64_t>(next != f54_storage_1[8286]);`、`f54_storage_1[8286] = next;`、`f54_active_mask_7901_1006 |= change_mask & 1048576ULL;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::publish`、`appendPublications`、`publishOutputs`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::markComputeActive`、`ActivityPlan::valueChanged`、`ActivityPlan::valueTableChanged`、`addActivity`。
- **是否固定与归属** 发射按已选比较方式及目标活动位落实，无图运算复制，形态取舍另见 P-83～85。
- **状态**　已实现。

### E-74 · 守卫下的就地标量写与状态通告

- **图结构与生成的 C++** 在节点事件门已经通过后，写口判各自使能及可选掩码。锁存写无独立 fire 操作数，使能位于第 0 槽。无掩码把数据作候选，有掩码把保留部分与数据覆盖部分 OR 合成。仅变化时写状态、置读者和其他写者的活动、按计划续轮。已合并使能的写口消费共享守卫。
- **条件与开关**
  - 目标状态必须无数组形状。起始守卫取写使能，共享守卫内由外层检查使能。有掩码时要求非零。非锁存 NBA 写另检查槽 0 的 `fire`，见 E-76。
  - 非 Logic 或宽度 ≤64 位的目的槽先归一化候选并比较。Logic 状态宽度 >64 位时，用 P-90 的位段差异判断。
  - 启用性能计数时，变化的标量写同时记 `touchedScalarStateCount` 和 `touchedWriteCount`。`-elide-perf-counters` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ELIDE_PERF_COUNTERS` 默认空。动态计数开启时保留这两项。`-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。
- **例子** r60 `grhsim_LogPerfEndpoint_tu234.cpp`，使能 `f54_storage_0[13701]`，数据及状态各 64 位。摘录 `if ((f54_storage_0[13701] != 0)) {`、`const auto next = static_cast<std::uint64_t>(f54_storage_1[34760]);`、`if (next != f54_state_0[24639]) {`、`f54_state_0[24639] = next;`。该写的旧续轮路径还设置 `changed = true;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `writeEnable`、`dataOperand`、`Lowering::write`、`Lowering::groupWrite`、`Lowering::guardedWrite`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::stateChanged`。
- **是否固定与归属** 固定实现图的使能、数据、掩码和计划的发布，写入与活动通知无图运算复制、画像或分区取舍。
- **状态**　已实现。

### E-75 · 地址化数组写、填充与聚合变化通告

- **图结构与生成的 C++** 数组索引逐轴校验上界，按行主序求扁平偏移。已决定的直接单叶形态以 `auto& cell` 写一个叶。通用路径对残余子数组从基址连续迭代，按数据与掩码存储类型取叶或移位构造，每个实际变化的叶被更新。填充口可复用标量数据。范围多于一叶时，累积 `write_changed` 后发布状态。
- **条件与开关**
  - 目标状态有数组形状。仅索引写口从槽 2 至数据前取索引，数据是末槽，有掩码时数据为倒数第二槽。每个索引小于所在轴维长。共享使能且无索引时省地址守卫。非锁存 NBA 写还检查 `fire`，非共享路径检查本口使能。有掩码时至少一位有效。
  - P-64 已选直写时直接比较单叶。通用路径按剩余叶数计算扁平行首。数据或掩码来自位串时按目的叶宽取位偏移。Fill 的数据宽恰等于状态叶宽时重复使用第 0 叶或低位段。
  - 通用路径叶宽 >64 位时用 `stateDiffers`，其余先归一化候选再比较。剩余一叶直接通知，剩余多叶在循环结束后按 `write_changed` 通知。
  - 性能计数有效时，单次写口有任何叶变化则记一次 `touchedWriteCount`。`-elide-perf-counters` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ELIDE_PERF_COUNTERS` 默认空。动态计数开启时保留该项。`-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。
- **例子** ROB r56 on `grhsim_Rob_tu226.cpp`，352 个 1 位叶的 `f54_state_0[0]`，索引 `f54_storage_2[63]`，新叶值 `f54_storage_0[25810]`，使能 `f54_storage_0[84478]`。摘录 `auto& cell = f54_state_0[0][(0 * 352 + static_cast<std::size_t>(f54_storage_2[63]))];`、`const auto& next = f54_storage_0[25810];`、`if (next != cell) {`、`cell = next;`。同一文件的 352 叶更新出现 `bool write_changed = false;` 和 `auto& cell = f54_state_0[0][base + i];`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `address`、`dataOperand`、`Lowering::write`、`Lowering::arrayWrites`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::stateChanged`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `any`、`stateDiffers`。
- **是否固定与归属** 对已确定的写范围和存储格式遍历并通知，不新增或复制图写口，发射层无画像或分区取舍。
- **状态**　已实现。

### E-76 · 已剥离写口的 NBA 发射

- **图结构与生成的 C++** 已列入 `schedule.states[i].nba` 的写口在所属状态的 NBA 语句批里执行，取持久 Compute／Event 操作数，非锁存写在写守卫前加 `fire != 0`。写成功走无 Compute 写者位置的状态通告，不在 Compute 里消费活动位。
- **条件与开关**
  - 状态的 NBA 列表非空才生成该状态的 NBA 批。按状态内原顺序读取持久操作数。非锁存写检查 `fire`（槽 0）和使能（槽 1），锁存写仅用槽 0 的使能。带掩码和地址的写口还使用 E-74／75 的相应守卫。
  - NBA 实际改变状态时，在传统和精确模式下均请求下一轮，唤醒状态读者和写者。批选择见 P-89。`-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。
- **例子** `a,b` 为 8 位状态，互换时前段剥离 `write(a,fire,en,oldB)`。进入形状前 `oldB` 已由 Compute 发表，生成守卫为 `if ((fire != 0) && (en != 0))`，只在数据变化时更新 `a`。已有 F54 R54 `regression-final/reference/directed/exchange/model/grhsim_top_tu0.cpp` 中事件、使能、数据槽分别为 `f54_storage_0[4]`、`f54_storage_0[3]`、`f54_storage_0[2]`。函数 `nba_state_0` 摘录 `if ((f54_storage_0[4] != 0) && (f54_storage_0[3] != 0)) {`、`if (next != f54_state_0[0]) {`、`f54_state_0[0] = next;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape` 内 `lowerWrites`、`Lowering::write`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::stateChanged`、`addNba`、`addPublicApi`。
- **是否固定与归属** 固定按分图给出的剥离成员加火门并保持写序，无画像或分区取舍，无运算复制。
- **状态**　已实现。

### E-77 · 对解码结果仅清除旧槽、设置新槽

- **图结构与生成的 C++** 已有比较族及选择序号时，结果槽连续保存在同一池。序号 0 代表无命中。序号变化时清旧行并设新行，每个修改的行按预先排列的活动字区间发布，按配置写镜像或脏位，必要时请求 Event 重采样。
- **条件与开关**
  - `node.decodeFamily` 走独立发射。各结果必须能分配新持久槽，且同在一个 `std::uint8_t` 池并连续，否则报错。只有序号改变时才发布，序号为 0 的旧行或新行分别跳过。
  - 有活动字才生成读者表和偏移，非边界结果的读者区间为空。若家族任一字有后向位，整个读者表带 `backward`。任一行需要重采样即生成 `resample[]`，任一结果有输出发布记录即生成输出发布分支。
  - 序号变化在动态计数下置 `f54_count_changed`。`-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。`-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。
- **例子** ROB r56 on `grhsim_Rob_tu89.cpp`，族号 8，结果自 `f54_storage_0[35698]` 开始。若序号从 2 到 7，逻辑清除第 1 行、设置第 6 行。摘录 `auto& previous = f54_decode_selected_[8];`、`f54_storage_0[35698 + row] = value;`、`if (previous != 0) publish(previous - 1, 0);`、`if (selected != 0) publish(selected - 1, 1);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `planDecoder`、`lowerDecoder`、`publishOutputs`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::valueMasks`、`ActivityPlan::markActive`、`addActivity`，`lib/transform/grhsim-stage3/verify.cpp` 的 `verifyShape`。
- **是否固定与归属** 直接消费已规划的存储列、命中序号和活动掩码，无额外图运算、复制、画像或分区选择；查找结构另见 P-91。
- **状态**　已实现。

### E-78 · 不动点体的成员引用和变化反馈

- **图结构与生成的 C++** `fixedPoint` 从 `bodyGraph` 取封装子图，逐一把父图操作数复制到子图输入槽，发固定点函数调用，再把子图输出发布给对应结果。子图有阶段专属槽，逐次迭代检测并累计各结果变化。
- **条件与开关** `fixedPoint` 必须具有可解析的 `bodyGraph`，并能按父图操作数、结果与子图相应端口的次序匹配。缺图报错，子图中全部 Logic 值须为二态。子图成员优先采用支持的汇编发射，其他成员走固定点体的普通发射。每次迭代重新累积 `changed`，迭代上限见 E-15。
- **例子** F54 R53 `fixed-point-review/original/model/grhsim_top_tu0.cpp`，1 位输入 `f54_storage_0[0]` 进入反馈体的 `v_1`，结果取 `v_3`。摘录 `f54_fixed_c_1_v_1 = f54_storage_0[0];`、`f54_fixed_c_1();`、`changed |= next != f54_fixed_c_1_v_3;`、`f54_fixed_c_1_v_3 = next;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `makeOperation`、`fixedName`、`requireTwoState`、`addScopedValues`、`addField`、`addAssembly`、`Lowering::publish`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addFixedPoints`。
- **是否固定与归属** 固定发射现有反馈封装和逐次迭代的变化检查，无额外图运算或复制，无画像、分区取舍。
- **状态**　已实现。

### E-79 · 写入固定初值、范围填充或确定的随机初值

- **图结构与生成的 C++** 常量以状态总类型解析并存入。Fill／Random 的数组初始化遍历 `[start,start+count)`；默认 `start=0`、`count=叶数−start`。随机窄叶清理到叶宽，宽叶按 `shift=0,64,…<叶宽` 拼接随机字后赋给叶。
- **条件与开关**
  - 显式记录必须是非空的有效 `InitSpec`，范围须满足 `0 ≤ start ≤ 叶数`、`0 ≤ count ≤ 叶数 − start`，标量按一叶计算。`Constant` 与非随机 `Fill` 需要值，String 允许空值。
  - `Constant` 写整个状态。`Fill` 只接受数组，`Random` 接受标量或数组。数组 Fill／Random 按范围循环，标量 Random 发射一条写。`init.random` 只允许用于 `Fill`，种子只允许用于 `Random` 或随机 Fill。
  - 显式种子（含 0）使用该记录的局部 `rng`，省略时使用初始化阶段已重置的运行时 RNG。显式初始化省略时合成缺省值，数组首项是文件读或部分覆盖的非常量记录时先执行缺省填充。无独立开关，文件初始化见 E-51。
- **例子** F54 R54 `regression-final/runtime/model/grhsim_top_tu0.cpp` 的 4 叶无符号 8 位状态数组，填充值 0。摘录 `for (std::size_t i = 0; i < 4; ++i) {`、`f54_state_1[0][i] = static_cast<std::uint8_t>(((0x0ULL) & 0xffULL));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `addState`、`literal`、`clean`，`lib/dialect/grh/builders.cpp` 的 `stateInitSpec`、`explicitStateInitSpec`、`validateInitSpec`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `nextRandom`、`Runtime::random`、`Runtime::reset`。
- **是否固定与归属** 固定实现明确的初始化种类和范围，无画像、活动率、分区选择或运算复制。
- **状态**　已实现。

### E-80 · 发射既定的局部别名、装载与谓词缓存

- **图结构与生成的 C++** 按 LocalPlan 的规范值别名寻找已定存储。按首位置声明 `const auto f54_load_…` 和 `const bool f54_condition_…` 给对应操作数或谓词复用，缓存跟随已定守卫。分段时按 P-92 的寿命结果使用帧或单个片段内槽；来源追踪记录缓存消费者。
- **条件与开关**
  - 普通 Compute 路径有 LocalPlan 时使用规范值。查装载或谓词缓存未命中时，分别读取存储或取非零测试。存储查找顺序为局部、当前阶段、Compute，均缺失时报错。
  - 缓存宽度、次数及守卫由 P-65 决定。先发装载再发谓词，独立写的守卫缓存留在守卫中。分段时无守卫或共享守卫的缓存按实际引用决定是否进入帧。
  - 直接 local pass 的 `-loads`、`-selects` 均默认 1，F54 Python 与 Make 无独立转发。`F54_PROVENANCE=1` 时，作为独立语句发射的无守卫缓存带消费者来源。环境变量省略时关闭，LogPerf 包装默认传 1。
- **例子** r60 `grhsim_LogPerfEndpoint_tu98.cpp`，无符号 8 位选择数据槽 `f54_storage_0[12259]` 和 `f54_storage_0[12260]`，选择条件为 `f54_storage_0[3]`。摘录 `const auto f54_load_365929 = f54_storage_0[12259];`、`const bool f54_condition_5 = (f54_storage_0[3] != 0);`、`f54_l_1171274 = static_cast<std::uint8_t>((f54_condition_5 ? f54_load_485978 : f54_load_365929));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::value`、`Lowering::predicate`、`Lowering::storage`、`SegmentLocals::finish` 以及 `buildShape` 内 `emitCache`、`lowerWrites`，`include/transform/grhsim-stage3/local.hpp` 的 `LocalNode::canonical`。
- **是否固定与归属** 固定消费前置的缓存与别名安排，沿已定作用域发射，无图运算复制、画像或独立的分区取舍。
- **状态**　已实现。

### E-81 · 将事件门检测器列表发射为逻辑或

- **图结构与生成的 C++** 已定的超节点门引用各 `edgeDetect` 的 Event 结果，逐一与零比较并用 `||` 相连。门为空时结果为 `true`。后续按既定调度计划把门值用于活动字筛选。
- **条件与开关** 普通和解码 Compute 节点均按 Schedule 的门检测器列表，从 Event 作用域取各检测器的首个结果。按活动字合并同门掩码，无门节点的掩码直接纳入可执行集合。无独立开关，门的调度入口见 P-16。
- **例子** F54 R54 `regression-final/traces/event-staged/event/1/model/grhsim_top_tu0.cpp`，两个 1 位边沿脉冲存于 `f54_storage_0[51]` 和 `f54_storage_0[52]`。活动字筛选表达式的一项是 `(((f54_storage_0[51] != 0) || (f54_storage_0[52] != 0)) ? 0x8000000000000ULL : 0ULL)`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `gate`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addCompute`。
- **是否固定与归属** 固定写出已定事件门，保持 P1–P2，无图运算复制、画像或分区取舍。
- **状态**　已实现。

### P-45 · 串接值采用元素表示

- **动作** 将可分道的宽位串改为等位宽的扁平叶数组表示。沿 `assign` 和 `concat` 的所有用户递归推导共同叶宽，后续相应操作可以直接传递元素。
- **依据、条件与约束**
  - 从根图中 `concat` 或 `assign` 的 >64 位首结果出发。递归遇到已有形状的 Logic 值时直接取其叶宽，即使它是端口、位宽 ≤64 或没有定义或用户。固定点内图不参与。
  - 拟改变表示的值须是 >64 位无形状 Logic，由 `concat` 或 `assign` 定义且有用户，并排除外部端口、输出和 inout。若由 `assign` 定义，其源须为同总宽 Logic。
  - 每个用户须为 `assign` 或 `concat`，其中 `assign` 的结果须与该值等宽。每个用户结果递归得出的叶宽须非零、彼此一致并整除该值总宽。成功后将存储形状设为 `{总宽 / 叶宽}`。保持位序和跨边界语义（F54 P1、P2）。
- **是否固定与归属** 取舍，待迁往分图。无图运算复制，改变复制、打包和解包的数量。实际执行量取决于用户、分区与活动次数，且同时改变存储和边界形态。
- **开关与默认** 无，满足条件即用元素表示。
- **例子** `t : UInt<128> = concat(high:UInt<64>, low:UInt<64>)`，唯一用户 `a : UInt<64>[2] = assign(t)`。原 `t` 是 `unsigned _BitInt(128)`，改为 `std::array<std::uint64_t, 2>`，叶 0 传 `low`、叶 1 传 `high`，后续 `assign` 可直接用元素。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `ElementPlanner::run`、`ElementPlanner::width`、`storageType`、`buildShape`、`localValues`、`segmentValues`、`Lowering::pure`、`Lowering::assembly`。
- **状态**　待迁移 → 分图。

### S-31 · 已知范围的地址折叠与检查省略

- **匹配与结果** 将读索引中的范围内常量折叠为常数偏移；对带已在界内标记的动态索引省略检查。有符号状态数组读的边界语义见 E-40。
- **条件**
  - `sliceArray` 和有索引的状态读适用，也包括局部计划选中的直读和行投影。行投影分别取原行读和消费操作的属性，按索引顺序拼接。
  - 缺项分别取常量哨兵 `-1` 和未证明。常量仅在 `0 <= c < limit` 时计入常数偏移并跳过该轴的动态检查。其他情形保留动态索引，只有 `readInBoundsAttr` 的值恰为 1 才省该轴检查。
  - `limit` 通常为轴长。有符号 `registerReadArrayPort` 索引宽 `w` 在 1–63 位时取 `min(轴长, 2^(w-1))`，比较以私有无符号位模式为准。每轴步长为后续维长之积，步长为 1 省乘法，常量偏移为 0 省加法。所有项省去时发出偏移 `0`。
- **是否固定与归属** 固定规则式取舍，待迁往化简。移除运算，不复制，与画像、活动率、分区无关，选择已知等价的简式。
- **开关与默认** 无，依据图上已有属性。
- **例子** `sliceArray(a:UInt<8>[4][8], i:UInt<2>, j=3)`，`i` 标有界。从检查 `i < 4 && j < 8` 后取 `a[i*8+j]`，到直接取 `a[static_cast<std::size_t>(i)*8+3]`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `appendReadIndexes`、`readAddress`，`Lowering::pure` 内 `indexed` 及 `Lowering::projectedRead`。
- **状态**　待迁移 → 化简。

### S-32 · 从移位量位宽证明不会越界

- **匹配与结果** 动态移位或动态切片的移位量最大值一定小于运算宽度时，从守卫和越界结果改为直接移位。
- **条件**
  - 进入普通 `shl/lShr/aShr/sliceDynamic` 分支后，条件为 `shiftWidth < 32 && (1ULL << shiftWidth) <= width`，两个宽度均以位计。左移取 `width=max(源宽, 结果宽)`，其余取源宽。移位量按无符号位模式计算上界。
  - 条件不满足时保留 `shift < width` 检查。越界分支对有符号源的 `aShr` 按源符号产生全 1 或 0，其余产生 0。省去检查后仍按结果形态转换并发布。
- **是否固定与归属** 固定规则式取舍，待迁往化简。省比较和分支，无复制，无画像、活动率、分区依赖，在等价形态中选择。
- **开关与默认** 无。
- **例子** `r:UInt<32> = lShr(x:UInt<32>, s:UInt<5>)`。生成的移位子表达式为 `(static_cast<std::uint32_t>(x) >> static_cast<unsigned>(s))`。若 `s:UInt<6>` 则另生成 `s < 32 ? … : 0`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **状态**　待迁移 → 化简。

### S-33 · 折掉无重叠静态切片

- **匹配与结果** 静态切片与源范围无交集时，位串发布 `0`，有元素形状时发布目标私有数组类型的 `{}`。
- **条件** 进入普通 `sliceStatic` 分支后，`sliceStart >= 源宽` 或 `sliceStart <= -结果宽` 时折为零。已有局部值替换或投影时先按其形态发射。
- **是否固定与归属** 固定规则式取舍，待迁往化简。只删运算，无复制，无画像、活动率、分区依赖，选择按位等价的简式。
- **开关与默认** 无。
- **例子** 无局部替换或投影时，`sliceStatic(x:UInt<8>, sliceStart=8, width=4)` 和 `sliceStatic(x:UInt<8>, sliceStart=-4, width=4)` 均发布 `0`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **状态**　待迁移 → 化简。

### S-34 · 消去同叶宽的扁平数组转换

- **匹配与结果** 源和目标形状不同但位宽及叶宽相同的数组赋值，直接转发扁平叶数组，无需复制位段。
- **条件** 进入普通 `assign` 分支后，按发射存储形状比较（含 P-45 选出的形状）。两端的形状均非空且彼此不同，总宽、叶宽分别相等时直接转发。相同形状沿普通赋值路径发射。其余形状转换见 P-47。
- **是否固定与归属** 固定规则式取舍，待迁往化简。只删搬运运算，无复制。条件中的存储形状可能由分图选出，此时可在分图后局部调用同一化简规则。适用后收益不依赖负载画像、活动率或分区。
- **开关与默认** 无。
- **例子** `assign(x:UInt<8>[2][2]) -> UInt<8>[4]`，从通用位段转换变为直接转发同一个 `std::array<std::uint8_t, 4>`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`。
- **状态**　待迁移 → 化简。

### P-46 · 数组读整行展开或借用

- **动作** 单叶直接装载；短行展开逐元素构造；长行先借用源数组的连续指针，越界选择静态全零行，消费方需要实际数组时才拷贝。
- **依据、条件与约束**
  - `sliceArray` 及局部计划选中的数组直读或 `sliceArray` 行投影进入 `arrayRead`。状态源带数组形状和索引时，除去结果为无形状 Logic 且宽过状态叶的打包分支（P-47），也进入 `arrayRead`。标量状态及无索引整状态直接转发。
  - 无形状结果取偏移处一个叶。有形状结果的叶数 `type.width / type.leafWidth()` ≤16 时逐叶构造，>16 时借用数组偏移处的指针。地址带守卫时，标量或短行选择同型零值，长行选择 lambda 内静态全零行的指针。
  - 指针只用于当次发布，实际写入目标时用 `std::copy`。固定点、可观察发布、动态变化计数或有效的边界通知路径比较借用源和目的数组（具体覆盖见 P-83）。保持 F54 P1、P2、P4。
- **是否固定与归属** 取舍，待迁往分图。改变叶装载和物化位置。局部槽中的长行在发布时复制，持久发布可先和借用源比较再复制。收益受分区及活动率影响。
- **开关与默认** 无。
- **例子** `row = sliceArray(a:UInt<8>[4][17], i:UInt<3>)`，选 `i < 4 ? a.data() + i*17 : zero.data()`。尾维 16 时发射 `std::array<std::uint8_t,16>{a[i*16], a[i*16+1], …, a[i*16+15]}`，越界为同型零数组。ROB r56 `grhsim_Rob_tu210.cpp` 摘录长行借用 `const auto* next = f54_l_1017058.data() + (0);`，`std::copy(next, next + f54_l_6609158.size(), f54_l_6609158.begin());`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`Lowering::projectedRead`、`Lowering::arrayRead`、`Lowering::publish`、`readOrZero`、`cellAt`。
- **状态**　待迁移 → 分图。

### P-47 · 元素投影展开或调用位段复制

- **动作** 在元素形态的赋值、静态切片、数组状态读的打包中，在逐叶装载、移位、遮罩和拼接，与零初始化临时量加 `f54_runtime::copyBits` 之间选择。拼接单个数组操作数到位串时也有展开分支。
- **依据、条件与约束**
  - 常规投影要求两端均为 Logic，叶宽各 ≤131072 位，目标叶数和源覆盖叶数各 ≤16。源覆盖叶数为 `(from % sourceLeaf + count + sourceLeaf - 1) / sourceLeaf`（整数除法），阈值按整叶计。
  - `assign` 只在存储形状不同、且未命中 S-34 的直接转发时选择投影。展开取两端总宽较小值，回退复制取目标总宽。`sliceStatic` 在有重叠且至少一端有存储形状时选择投影，起点和长度取重叠范围。
  - 数组状态读须有索引，且结果为无形状 Logic、比源叶宽，才选择打包。展开和回退均使用结果总宽，地址有守卫时越界得零。已由局部计划选中的位段投影（P-63）直接发出原生投影。
  - `concat` 的单项展开要求位串目标和数组源。目标总宽及源叶宽各 ≤131072 位，源叶数 ≤16。其余数组源在位串目标上走 `copyBits`。
- **是否固定与归属** 取舍，待迁往分图。选择显式生成运算还是运行时循环，影响生成体量和动态开销，收益受执行频率及分区影响，无源图运算复制。
- **开关与默认** 无。
- **例子** `sliceStatic(a:UInt<8>[4], sliceStart=4) -> UInt<16>` 展开源叶 0 的高 4 位、叶 1 和叶 2 的低 4 位。若 `a:UInt<8>[32]` 且结果为 `UInt<132>`，覆盖 17 叶，发射 `f54_runtime::copyBits(sliced, 132, 0, a, 8, 4, 132);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `inlineProjection`、`projectNative`、`Lowering::pure`、`Lowering::assembly`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`、`getWord`、`putWord`。
- **状态**　待迁移 → 分图。

### P-48 · 位串拼接的平铺、字内汇聚与配对树

- **动作** 从按低位到高位的全宽移位或运算，选择先形成相邻配对树，或先汇聚成 64 位字再移入原生宽结果。
- **依据、条件与约束**
  - 仅 `concat` 的无形状存储结果参与。先检查配对树，要求结果宽 >4096 且 ≤131072 位、所有操作数的存储均无形状。按高低相邻项合并，奇数尾项直接晋级。单项直接赋给结果。
  - 未选配对树时，结果宽 >64 且 ≤131072 位、实参数量 ≥64、每个实参均为 ≤64 位的无形状存储，才按低位向高位累入 64 位字。每个填满的字并入结果，越过字边界的高位结转。尾字仅在有剩余位时并入。
  - 无形状结果的其余情形逐实参处理。位串实参转宽后移位并入，数组实参按 P-47 投影或复制。元素形态的结果见 P-49、P-52。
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
- **依据、条件与约束**
  - 任务名去掉一个前导 `$` 后须在 E-46 的支持列表内，过程类型须允许发射。参数数按 `opOperands().subspan(2)` 长度加可选 `sim::kLiteralFormat` 存在位计算，达到 128 用表。运行时格式操作数已计入该区间。字面量属性仅用于 FIRRTL `printf` 降成的 `write`，属性存在且字符串为空也计一项。
  - 存在格式字面量时用独立静态 `std::string_view` 描述首项。其余按基址表达式去重。`f54_storage_N[k]` 用池基址和槽号，此前缀下缺少方括号时报错。其他值用自身地址和槽 0。按 Logic、String、Real 选择装载函数。
  - `monitor/fmonitor` 和 `strobe/fstrobe` 在回调中从 Output 作用域读取。monitor 家族调用 `showMonitorArguments`，strobe 家族及立即执行任务调用 `taskArguments`。
- **是否固定与归属** 取舍，待迁往分图。运行时可能增加间接装载，无图运算复制，收益依赖任务次数和可共享存储的分区，静态阈值选择参数形态。
- **开关与默认** 无。
- **例子** FIRRTL `printf` 降成 `systemTask(fire, enable, x0, …, x126)`，其中 `name=write`、`firrtl.effectKind=printf`，`sim::kLiteralFormat` 存放字面格式，数据是 127 个 `UInt<8>` 值。发射后得到 `ArgumentSource task_sources[]` 与 `Argument task_values[128]`，再调用 `collectArguments(task_values, task_bases, task_sources, 128)`。只有 126 个同型数据值时，用字面格式和逐个 `arg(x_i, 8, false)` 组成初始值列表。r60 `grhsim_LogPerfEndpoint_tu242.cpp` 摘录 `f54_runtime::collectArguments(task_values, task_bases, task_sources, 2001);`。
- **代码位置** `lib/dialect/grhsim/ops.cpp` 的 `taskVerifier`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemTask`、`Lowering::taskArgumentTable`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `collectArguments`、`loadBitArgument`、`loadStringArgument`、`loadRealArgument`。
- **状态**　待迁移 → 分图。

### P-51 · 数组常量的零初始化、填充与列举

- **动作** 数组常量全零时用值初始化；所有叶相同且非零时用立即调用的 lambda 填充；其余低叶向高叶逐项列举。
- **依据、条件与约束** `parseBits` 按目标符号和位宽解释并调整 Logic 字面量，再把未知位压为零。带发射存储形状的目标才逐叶生成。String 及 Real 先走各自的字面量路径，无形状 Logic 直接发位串。全零优先于均一判断，单叶非零数组也满足均一。其余按低叶向高叶列举。
- **是否固定与归属** 取舍，待迁往分图。选择生成形态并可能引入临时数组和运行时填充。没有图运算复制，实际开销取决于存储在何处及其执行频率。
- **开关与默认** 无。
- **例子** `constant(UInt<8>[4], 32'h03030303)` 产生 `[] { std::array<std::uint8_t, 4> data; data.fill(static_cast<std::uint8_t>(((0x3ULL) & 0xffULL))); return data; }()`，若位模式为 `32'h04030201` 则列出叶 1、2、3、4。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `literal(std::string_view, const LogicalType&)`、`parseBits`。
- **状态**　待迁移 → 分图。

### P-52 · 选择拼接操作数的叶搬运形态

- **动作** 拼接结果已采用元素表示时，逐操作数选择直接赋叶、复制连续叶或复制位段。
- **依据与条件**
  - 元素存储的 `concat` 先尝试 P-49 的整结果重复填充。其余按最低位操作数起累积位偏移，逐项搬运。
  - 偏移为目标叶宽整数倍且源存储叶宽等于目标叶宽时，位串源赋一个叶，元素源用 `std::copy` 从该叶开始写入。任一对齐条件失败时使用 `copyBits`，从源位 0 起复制源总宽（位）。位串结果中的数组操作数见 P-47。
- **约束** 保持拼接的低位到高位顺序和每项的位宽。
- **是否固定与归属** 叶搬运的选择依赖存储形态及对齐关系，影响执行的拷贝操作与函数体量，归分图。
- **开关与默认** 无独立开关，消费 P-45 的表示选择。
- **例子** ROB r56 on 的 `grhsim_Rob_tu131.cpp` 中，`f54_storage_34[0]` 是 352 位低部，其上的一叶数组 `f54_l_6041336` 拷入叶 1。代码为 `f54_c_assembly_6486422[0] = f54_storage_34[0];` 及 `std::copy(f54_l_6041336.begin(), f54_l_6041336.end(), f54_c_assembly_6486422.data() + 1);`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `storageType`、`Lowering::assembly`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`。
- **状态** 待迁移 → 分图。

### E-31 · 存储和端口类型

- **图结构与生成的 C++** 已定 Logic 形态按叶宽映射。内部 1–64 位取能容纳的最小 `std::uint8_t/16_t/32_t/64_t`，运算上下文至少 32 位。内部 65–131072 位用精确位宽的 `unsigned _BitInt(N)`，更宽用关闭表达式模板的 `f54_types::LargeBits`。私有 Logic 数组扁平为 `std::array<叶类型, 总位宽/叶宽>`。公开 Logic 数组按轴嵌套，窄无符号 1 位为 `bool`、窄有符号为对应的 `std::intN_t`，公开原生宽值进位到 64 位的倍数并用无符号承载。Real、String 分别用 `double`、`std::string`。
- **条件与开关**
  - 根图和发射到的固定点体的 Logic 值、调度中的 Logic 状态声明须为二态。固定点体缺图时拒绝发射。
  - `buildShape` 扫描整个设计的图值，Logic 原生叶宽 >64 位时统计向上取整到 64 位倍数的宽度，当前调度的 Logic 状态按精确叶宽统计。叶宽超过 131072 位时标记需要 `LargeBits`。
  - 所需原生宽度 >64 位时，公开头检查 `__BITINT_MAXWIDTH__` 已定义且不小于该宽度。标记需要 `LargeBits` 时写出并包含对应头。无独立开关。
- **是否固定与归属** 固定发射。位宽分界是 C++ 类型对应关系，无图运算增加、复制、画像、活动率或分区选择。元素表示的选择另见 P-45。
- **例子** LogPerfEndpoint 的私有局部 `UInt<65>` 使用精确宽度，公开宽值向上对齐。以下公开片段对应 128 位宿主类型。
  - r60 `grhsim_LogPerfEndpoint_tu51.cpp` 摘录 `unsigned _BitInt(65) f54_l_438222{};`
  - r60 `grhsim_LogPerfEndpoint.hpp` 摘录 `unsigned _BitInt(128) perfCnt_bore_1640{};`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `storageType`、`largeWidth`、`uintType`、`portableScalarType`、`publicType`、`privateType`、`requireTwoState`、`buildShape`、`addState`、`makeOperation`，`include/transform/grhsim-stage3/shape.hpp` 的 `nativeWidthLimit`，`lib/emit/grhsim-stage3/writer.cpp` 的 `renderHeader`、`writeModel`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `largeBitsHeader`。
- **状态** 已实现。

### E-32 · 常量、位宽清理与标量赋值

- **图结构与生成的 C++** ≤64 位常量发出十六进制 `ULL`，原生宽常量以非零 64 位段移位合并，原生宽零常量转换为目标类型。超宽常量用十六进制字符串构造。String 显式保留字节长度，引号和反斜杠转义，其他非可见 ASCII 字节用三位八进制。Real 须由 `from_chars` 消费完整文本。标量有符号 Logic 源向更宽目标赋值时先按源宽解释符号。结果 <64 位通常掩码后转换，原生 ≥64 位靠转换，超宽用 `modulo`，已证窄值见 S-63。
- **条件与开关**
  - `'1` 填满目标宽度。`'0`、单独的 `x/X/z/Z/?`、带一撇的 `'x/'X/'z/'Z` 直接取零。其他 Logic 字面量先设有符号性、调整到目标宽度，再清未知位。
  - 标量 `assign` 的源是有符号 Logic 位串且目标更宽时先解释源符号。原生源用精确宽度的有符号 `_BitInt`，其中 1 位源用 `(-static_cast<int>(x))`。超宽表示用 `signedBits`，源最高位为 1 时减 `1 << 源宽`。
  - 有形状的值由普通清理路径直接转发。无形状的非 Logic 直接转目标类型。证得表达式位宽在 0 到结果宽之间且结果为 ≤64 位无形状 Logic 时，发布只转换类型（S-63）。其他 Logic 标量按位宽清理。无开关。
- **是否固定与归属** 固定发射。把已知语义和位宽写成对应宿主表达式，没有额外图运算、复制、负载画像、活动率、分区或形态决定。数组常量变体见 P-51。
- **例子** 1 位状态的常量初始值零，在 F54 R54 `regression-final/hdlbits/event-staged/106/model/grhsim_top_module_tu0.cpp` 为 `f54_state_0[0] = static_cast<std::uint8_t>(((0x0ULL) & 0x1ULL));`。r60 `grhsim_LogPerfEndpoint_tu51.cpp` 的标量赋值为 `f54_l_56577 = static_cast<std::uint64_t>(f54_state_0[7229]);`，数据操作数为 `f54_state_0[7229]`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `hexWord`、`quoteCpp`、`stringView`、`literal`、`parseBits`、`mask`、`clean`、`signedValue`、`logicValue`、`asLarge`、`narrowLarge`、`Lowering::pure`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `modulo`、`signedBits`、`fromNative`、`toNative`。
- **状态** 已实现。

### E-33 · 加减乘与逐位运算

- **图结构与生成的 C++** Logic 二元 `add/sub/mul/bitAnd/bitOr/bitXor/bitXnor` 对应 `+ - * & | ^ ~(a^b)`，`bitNot` 直接发 `~(a)`。二元逻辑位宽取两个输入和结果的最大值，两输入都有符号时先按源宽解释符号，并在该工作宽使用无符号原生类型做运算。超宽路径用 `LargeBits` 表示和运算，发布时按结果清理。
- **条件与开关**
  - 进入普通二元发射时，左操作数为 Logic 才做公共工作宽转换。双方都有符号才按源宽解释符号，再转换为无符号运算承载类型。工作宽 >131072 位时用 `LargeBits` 并在发布前按需转换为原生结果。
  - 左操作数为非 Logic 时直接以宿主操作数和运算符发射，跳过 Logic 分支的符号、宽度和 XNOR 取反处理。普通 `bitNot` 直接使用 `~`，结果沿正常发布路径发射。无独立开关。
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

- **图结构与生成的 C++** 普通 `shl/lShr/aShr/sliceDynamic(x,s)` 发射移位。保留守卫时，以原位移值和运算宽度做 `<` 界限检查。有符号源的 `aShr` 在界外按源符号给出结果宽的全一或零，其余界外结果为零。移位结果按结果类型清理。
- **条件与开关**
  - 左移上限是源宽与结果宽的最大值，其余为源宽。等于上限视为越界。若移位量位宽满足 S-32 的证明，则省去运行时守卫。
  - 移位量转 `unsigned`，量本身为超宽值时经 `toNative` 取低 32 位，若有界限检查则仍比较原位移值。
  - 仅有符号源的 `aShr` 走符号路径。工作宽超宽时，移后按需转回原生结果。工作宽仍为原生而结果超宽时，移后先按源宽清理，再转 `LargeBits`，有符号 `aShr` 同时按源宽还原符号。无独立开关。
- **是否固定与归属** 固定发射。检查属于已定运算的语义，无新增或复制图运算、负载画像、活动率或分区选择。
- **例子** `shl(f54_l_5307041, f54_load_1176430) -> UInt<9>`。ROB `r56/off/model/grhsim_Rob_tu221.cpp` 摘录 `f54_load_1176430 < 9 ? static_cast<std::uint16_t>((((static_cast<std::uint32_t>(f54_l_5307041) << static_cast<unsigned>(f54_load_1176430))) & 0x1ffULL)) : 0`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`logicValue`、`signedValue`、`narrowLarge`、`asLarge`、`mask`、`clean`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `toNative`、`fromNative`、`signedBits`。
- **状态** 已实现。

### E-38 · 静态切片

- **图结构与生成的 C++** `sliceStatic(x, sliceStart)` 的非负起点发右移，负起点将源视为无符号并扩至源和结果中较大的宽度后左移。源或目的有数组形态时用源起点 `max(0, sliceStart)`、目的起点 `max(0, -sliceStart)` 和 `min(源宽-源起点, 结果宽-目的起点)` 位投影。
- **条件与开关**
  - 局部计划无替换和已选投影时，才读取普通 `sliceStatic` 的起点属性。完全越界先返回零，见 S-33。数组投影形态见 P-47。
  - 余下位串切片中，非负起点的右移若源超宽、目标为原生，移后取目标宽的低位。源为原生、目标超宽则将右移结果按源宽转为 `LargeBits`。负起点的左移若工作宽超宽，则按需转回原生结果。结果沿正常发布路径清理。无独立开关。
- **是否固定与归属** 固定发射。切片偏移和零填充由已有操作数决定，无新增或复制图运算，收益无画像、活动率、分区选择。
- **例子** `sliceStatic(f54_l_1026347:UInt<65>, sliceStart=0, width=64)`。r60 `grhsim_LogPerfEndpoint_tu241.cpp` 摘录 `f54_l_1026348 = static_cast<std::uint64_t>((f54_l_1026347 >> 0));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`projectNative`、`inlineProjection`、`logicValue`、`asLarge`、`narrowLarge`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`。
- **状态** 已实现。

### E-39 · 多路选择和已有局部表达式

- **图结构与生成的 C++** `mux(c,t,f)` 发 `predicate(c) ? t : f`。局部计划能替换两臂并指定 `And/Or/AndNot/OrNot/Condition/NotCondition`，按固定模板取条件、反条件或与真臂按位运算。`LocalMember::replacement` 优先直接发布源；否则依计划使用常量模板、状态单叶读取、数组行投影或定宽位片表达式。
- **条件与开关**
  - 先检查 `LocalMember::replacement`，命中即发布替换值。随后检查局部表达式，依次区分行读投影、常量、状态单叶读、以及定宽位片表达式。定宽位片只接受单段 `concat`、`bitNot/And/Or/Xor/Xnor` 和 `mux`，其他种类报错。
  - 位片从 `part.low` 取起点，非零才右移；超宽源先收窄，再转成 `part.width` 对应的算术类型。行读及状态单叶处理见 P-62、P-63。
  - 普通 mux 的三个操作数为条件、真值、假值。局部计划可分别覆盖真臂和假臂。`None` 发三元式，四种布尔形态只使用条件和真臂，另两种只使用条件。条件先取局部规范值并查缓存，缺缓存才使用与零比较。无独立开关。
- **是否固定与归属** 固定发射。无新增或复制图运算，活动率和分区相关的选择已由局部计划做出。
- **例子** `mux(c=f54_storage_0[3], t=f54_storage_1[34760], f=f54_storage_1[3135])`。r60 `grhsim_LogPerfEndpoint_tu192.cpp` 摘录 `f54_l_386240 = static_cast<std::uint64_t>(((f54_storage_0[3] != 0) ? f54_storage_1[34760] : f54_storage_1[3135]));`
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`Lowering::predicate`、`Lowering::arrayRead`、`Lowering::projectedRead`、`Lowering::publish`、`condition`。
- **状态** 已实现。

### E-40 · 数组读和状态读的扁平索引

- **图结构与生成的 C++** `sliceArray(array,i...)` 与索引状态读把每轴索引乘该轴之后各维长度之积再求和，索引扁平数组。标量状态和无索引整数组直接读状态成员。存在显式界检查时，越界单叶落入零或目标类型值初始化，数组行返回零行。
- **条件与开关**
  - 普通 `sliceArray` 从 operand 0 取源，余项为索引。状态读的显式操作数全为索引；状态无数组形状或无索引时直接读成员。局部行投影组合原行读和消费操作的索引。
  - 仅 `registerReadArrayPort` 的 1–63 位有符号索引轴用 `min(轴长, 1LL<<(宽-1))` 作严格上界，其余用轴长。常量及界内证明见 S-31。
  - 有索引的数组状态读，若目标为无形状 Logic 且宽过状态叶，则从位偏移 `扁平下标*叶宽` 打包。其他读按结果存储形状发单叶或行。守卫与投影见 P-46、P-47、P-62、P-63。无独立开关。
- **是否固定与归属** 固定发射。访问重排和折叠由既有标记决定，该地址语义无图运算增加或复制，无画像、活动率、分区或结构选择。
- **例子** `registerReadArrayPort(i=f54_load_4873008, j=1)` 读取形状 `352×8` 的 `f54_state_15[0]`。ROB `r56/off/model/grhsim_Rob_tu221.cpp` 摘录 `f54_l_5307004 = static_cast<std::uint8_t>(((f54_load_4873008 < 352) ? f54_state_15[0][static_cast<std::size_t>(f54_load_4873008) * 8 + 1] : 0));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`Lowering::arrayRead`、`Lowering::projectedRead`、`appendReadIndexes`、`readAddress`、`readOrZero`、`cellAt`、`projectNative`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`。
- **状态** 已实现。

### E-41 · 位串拼接和位段复制

- **图结构与生成的 C++** 已定平铺 `concat(msb,…,lsb)` 从零累加器开始，反向遍历操作数，先转成目标无符号宽度，再左移此前低位宽度并 OR。元素形态的同叶宽对齐项直接写槽或 `std::copy`，其他位段在选定后用 `copyBits`。其 7 个参数为目标、目标叶宽、目标起点、源、源叶宽、源起点、位数。每次最多 64 位装入单字并 OR 入目标，数组宽度参数为叶宽。
- **条件与开关**
  - 局部替换或投影优先进入各自发射路径。普通 `concat` 的平铺、字内汇聚和配对树见 P-48。平铺位串结果的数组实参在目标总宽及源叶宽均 ≤131072 位且源叶数 ≤16 时可原生投影，再并入累加器。
  - 元素目标先尝试重复叶填充（P-49），随后按叶宽和位偏移决定直接写槽、复制连续叶或调用 `copyBits`（P-52）。
  - `copyBits` 按位计偏移，将源超出范围的位视为零，以 OR 写入已准备的目标，每批最多 64 位。尾段按实际位数掩码，跨叶按叶界拆分，调用方保证目标范围足够。无独立开关。
- **是否固定与归属** 固定发射。落实已选汇编结构和位段定位。元素形态的搬运选择见 P-52。
- **例子** `concat(f54_storage_0[12259]:UInt<1>, f54_l_56577:UInt<64>)`。r60 `grhsim_LogPerfEndpoint_tu51.cpp` 摘录 `f54_c_assembly_160055 |= static_cast<unsigned _BitInt(65)>(f54_l_56577) << 0;` 和 `f54_c_assembly_160055 |= static_cast<unsigned _BitInt(65)>(f54_storage_0[12259]) << 64;`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`、`projectNative`、`addAssembly`、`makeOperation`、`Lowering::publish` 及 `buildShape` 内 `emitProducer`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `copyBits`、`getWord`、`putWord`、`wordMask`。
- **状态** 已实现。

### E-42 · 重复位串构造

- **图结构与生成的 C++** `replicate(x, rep)` 从零累加器起，循环 `i < rep`，把转换到累加器宽度的 `x` 移到第 `i*源宽` 位后 OR，最后发布给结果。
- **条件与开关** GRH 要求整数属性 `rep > 0`，源宽 >0，乘积可由 `int32_t` 表示，且结果宽等于 `rep * 源宽`。普通发射的循环索引从 0 开始，严格小于 `rep`，位移步长为源总宽。结果宽决定累加器，原生算术类型至少 32 位，超过 131072 位时把原生源转为 `LargeBits`。无独立开关。
- **是否固定与归属** 固定发射。循环反映显式重复语义，未复制或新增源图运算，无画像、活动率、分区或结构选择。
- **例子** `replicate(f54_storage_0[19405]:UInt<1>, rep=10)`。ROB `r56/off/model/grhsim_Rob_tu64.cpp` 摘录 `for (unsigned i = 0; i < 10; ++i) bits |= static_cast<std::uint32_t>(f54_storage_0[19405]) << (i * 1);`。
- **代码位置** `lib/dialect/grh/ops.cpp` 的 `ReplicateDefination::verify`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::pure`、`uintType`、`asLarge`、`Lowering::publish`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `fromNative`。
- **状态** 已实现。

### E-43 · 数组构造和带条件的组合更新

- **图结构与生成的 C++** `arrayCreate(v0,…)` 从零数组开始，标量按 operand 号写槽，子数组按从低到高的累计宽度定位后 `std::copy`。`combArrayUpdate(base, (enable,indices...,data),…)` 从 `base` 初始化累加器，再依次对每条更新比较使能和各轴索引，标量写一个槽，子数组复制到目标段。
- **条件与开关**
  - `arrayCreate` 接受一个或多个类型相同的 Logic 元素，结果宽为元素宽乘项数，形状首轴为项数，后接元素形状，域和符号与元素一致。重复叶填充见 P-49。
  - `combArrayUpdate` 需要形状合法的 Logic 基数组及同逻辑类型结果。`indexCounts:int[]` 至少一项，每组必须恰好对应 `enable, indices..., data`。组大小溢出、缺少操作数、有余项或索引数超过秩时拒绝。
  - 使能须为无符号 1 位标量 Logic，各索引须为正宽无符号标量 Logic，且在二态基数组上均须二态。数据的完整逻辑类型须与索引后的后缀匹配。
  - `offset=offset*轴长+索引` 累进，各轴检查 `索引 < 轴长`，与使能合取。子数组目的起点为扁平行偏移乘子数组叶数；零索引允许以全数组作更新。无独立开关。
- **是否固定与归属** 固定发射。保留已定更新顺序与守卫，无新增或复制图运算，无负载画像、活动率、分区或形态选择。
- **例子** `combArrayUpdate(base=f54_l_1016776, enable=f54_storage_0[4114], index=f54_load_4611079, data=f54_storage_0[876])`。ROB `r56/off/model/grhsim_Rob_tu102.cpp` 摘录 `std::array<std::uint8_t, 352> f54_c_assembly_5813114 = f54_l_1016776;`、`if ((f54_storage_0[4114] != 0) && true && (f54_load_4611079 < 352)) {`、`f54_c_assembly_5813114[(0 * 352 + static_cast<std::size_t>(f54_load_4611079))] = f54_storage_0[876];`。
- **代码位置** `lib/dialect/grh/ops.cpp` 的 `ArrayCreateDefination::verify`、`CombArrayUpdateView::CombArrayUpdateView`、`CombArrayUpdateDefination::verifyLayout`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::assembly`、`address`、`addAssembly`、`makeOperation` 及 `buildShape` 内 `emitProducer`。
- **状态** 已实现。

### E-44 · 边沿检测与历史更新

- **图结构与生成的 C++** `edgeDetect(signal)` 从输入是否非零得 `current`，上升沿用 `!history && current`，下降沿用 `history && !current`，双沿用 `history != current`。先发布脉冲，再存当前电平到该操作的历史字段。
- **条件与开关**
  - 输入须为 1 位标量 Logic，结果须为无符号二态 1 位 Logic。验证仅接受 `edge=posedge/negedge/both`，要求非空 `sampleScope` 及 `historyUpdate=unconditional`。
  - `prevInit` 须为 1 位字面量，二态事件拒绝 X/Z 历史。发射时按二态 1 位解析并初始化该检测器的独立 `bool`。无独立开关。
- **是否固定与归属** 固定发射。按已有边沿类型与历史身份原样生成，无图运算增加或复制，无负载画像、活动率、分区或结构选择。
- **例子** `edgeDetect(f54_storage_0[0], edge=posedge)`。r60 `grhsim_LogPerfEndpoint_tu18.cpp` 摘录 `const bool current = (f54_storage_0[0] != 0);`，`f54_storage_0[16474] = static_cast<std::uint8_t>(((!f54_edge_history_1546030 && current) & 0x1ULL));`，`f54_edge_history_1546030 = current;`。
- **代码位置** `lib/dialect/grhsim/ops.cpp` 的 `edgeVerifier`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::make`、`Lowering::publish`、`condition`、`edgeHistory`、`parseBits`、`makeOperation`。
- **状态** 已实现。

### E-45 · 系统函数的值与求值内采样

- **图结构与生成的 C++** `$clog2(x)` 将非零工作值减 1，再右移到零并计次。`$countones/$onehot/$onehot0(x)` 循环 `bits &= bits - 1`，分别发布计数、`count == 1`、`count <= 1`。`$isunknown(x)` 映射为二态常量零，`$bits(x)` 映射为宽度，`$signed/$unsigned(x)` 转发位模式。`$time/$realtime()` 使用求值计数，后者转换为 `double`。`$random/$urandom()` 使用运行时状态的异或移位随机数。`$fopen(path[,mode])` 使用 `Runtime::open`。`effect == "sample"` 时比较该操作的 epoch 和求值计数，计数不同时先更新 epoch 再执行并发布。
- **条件与开关**
  - GRHSIM 函数须有非空名称、一个结果，`effect` 与名称及副作用策略一致，非纯函数还须有非空 `sampleId`、`sampleScope`。发射去掉一个前导 `$`，仅接受上面列出的名称。按操作种类取首参，`$fopen` 有第二项时转发模式。
  - 已支持的采样函数为 `random/urandom/time/realtime`。Compute 中的采样结果持久化，epoch 初始化为 0，`beginEval()` 加求值计数，输入阶段将含采样函数的各 Compute 槽置位一次。
  - 随机生成器依次以左移 13、右移 7、左移 17 与状态异或，重置种子为 `0x9e3779b97f4a7c15`。`$fopen` 的描述符分配见 E-10。无独立开关。
- **是否固定与归属** 固定发射。guard 来自该函数的采样语义，不复制或新增图运算，无画像、活动率、分区选择。
- **例子** `$fopen(path=f54_storage_1[0], mode=f54_storage_1[1])`。F54 R54 `regression-final/runtime/model/grhsim_top_tu0.cpp` 摘录 `auto next = static_cast<std::uint32_t>(((runtime_.open(f54_storage_1[0], f54_storage_1[1])) & 0xffffffffULL));`。
- **代码位置** `lib/dialect/grhsim/ops.cpp` 的 `functionVerifier`，`include/dialect/grh/system_function.hpp` 的 `systemFunctionEffect`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemFunction`、`Lowering::publish`、`sampleEpoch`、`makeOperation`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`、`addActivity`、`ActivityPlan::markActive`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `nextRandom`、`Runtime::random`、`Runtime::evaluationCount`、`Runtime::beginEval`、`Runtime::reset`、`Runtime::open`。
- **状态** 已实现。

### E-46 · 系统任务的使能、一次性与再武装

- **图结构与生成的 C++** 任务 operand 0 为事件、operand 1 为使能、后续为数据。外层调度门通过后，任务正文检查使能，`initial` 额外检查每个实例的执行标记，并在执行前置真。其他带门任务在调用正文之后按 E-19 再武装。短参数列表按固定模板用 `arg` 包装值；显式格式属性有值时放在参数列表首项。
- **条件与开关**
  - GRHSIM 任务无结果。事件值须通过事件来源检查，使能须为 1 位标量 Logic。名称和过程类型须非空。字面量格式属性仅可用于 `name=write` 且 `firrtl.effectKind=printf` 的任务。
  - 发射去掉名称的一个前导 `$`。支持 `display/write/strobe/monitor/fdisplay/fwrite/fstrobe/fmonitor/info/warning/error/fatal/finish/stop/fclose/monitoroff/monitoron`。其他名称及 `procKind=final` 报错。
  - 实参数加格式属性存在位达到 128 时选表形态，见 P-50。延迟任务见 E-47。只有非 `initial` 且带事件门的 Compute 调用才在正文后再武装。无独立开关。
- **是否固定与归属** 固定发射。按事件属性和过程类型实现执行次数，无图运算增加或复制、画像、活动率或分区判断；活动字实现的取舍由骨架条目负责。
- **例子** `systemTask(fire, enable=f54_storage_0[12308], format=f54_storage_9[71], data=f54_storage_1[0]:UInt<64>)` 属于活动节点 70848。r60 `grhsim_LogPerfEndpoint_tu243.cpp` 摘录 `if ((f54_storage_0[12308] != 0)) {`，`runtime_.task("write", {f54_runtime::arg(f54_storage_9[71]), f54_runtime::arg(f54_storage_1[0], 64, false)});`，`setActive(70848);`。
- **代码位置** `lib/dialect/grhsim/ops.cpp` 的 `taskVerifier`、`validConsumerFire`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemTask`、`Lowering::rearm`、`Lowering::argument`、`condition`、`displayArgument`、`initialSite`、`makeOperation`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `arg`、`Runtime::task`、`Runtime::taskArguments`。
- **状态** 已实现。

### E-47 · 延迟显示和监视器的收敛后读取

- **图结构与生成的 C++** `$strobe/$fstrobe` 在有效调用时向本次求值队列追加捕获 `this` 的回调。`$monitor/$fmonitor` 安装或替换持续监视回调。回调按 Output 作用域读取参数。每次 `beginEval` 增计数并清理队列；收敛后 `endEval` 先执行监视器，再按入队顺序执行 strobe。监视器以各参数渲染值的长度和文本构造快照，Real 采用其 64 位位模式；仅启用且待首次刷新或快照变化时显示，随后保存快照。`monitoroff` 清启用位，`monitoron` 同时启用并标为待刷新。
- **条件与开关**
  - 只有四种延迟显示任务选择 Output 作用域和回调。任务的使能及一次性条件在注册回调时检查（E-46），值参数在回调时读取。两种 monitor 形式调 `showMonitor` 或 `showMonitorArguments`，两种 strobe 形式调 `task` 或 `taskArguments`，阈值见 P-50。
  - 仅求值收敛后调用 `endEval`，先调用已安装的监视回调，再执行当次队列。监视快照即使禁用也更新，并清待刷新位。更换监视回调或调用 `monitoron` 时置待刷新位。重置清空回调、快照和队列，并恢复监视启用状态。无独立开关。
- **是否固定与归属** 固定发射。按已有任务语义确定延迟与顺序，无图运算增加或复制。输出是否发生取决于实参值，不以画像、活动率或分区做决定。
- **例子** `$strobe` 的使能为 `f54_storage_0[3]`，格式为 `f54_storage_1[2]`，数据是收敛后的 `f54_storage_0[12]:UInt<8>`。F54 R54 `regression-final/reference/directed/schedule/model/grhsim_top_tu0.cpp` 摘录 `runtime_.strobe([this] {`，`runtime_.task("strobe", {f54_runtime::arg(f54_storage_1[2]), f54_runtime::arg(f54_storage_0[12], 8, false)});`，`});`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemTask`、`Lowering::taskArgumentTable`、`buildShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `Runtime::reset`、`Runtime::beginEval`、`Runtime::endEval`、`Runtime::monitor`、`Runtime::strobe`、`Runtime::showMonitor`、`Runtime::showMonitorArguments`、`Runtime::taskArguments`。
- **状态** 已实现。

### E-48 · 系统任务的格式与宿主输出

- **图结构与生成的 C++** `Runtime::task` 将初始化列表转为 span。首字符串供格式解析，`%%` 和 `%m` 分别输出百分号、作用域。位值按进制、`%c/%s` 或十进制渲染，只有有符号十进制会输出负号，`%u/%t` 用无符号值。Real 默认精度 6。宽度和精度各允许到 1048576，超过报错。`write/fwrite` 不换行，其他实际显示追加换行。
- **条件与开关**
  - 仅首个参数是 String 时用其作格式。`%%`、`%m` 无需参数，缺少对应参数时保留原格式标记。余参按默认格式输出，已有文本时在非 String 余参前加空格。
  - 字段支持左对齐、右对齐补零及小数点后的精度，宽度和精度的上限均为 1048576（含）。Real 的 `e/f` 分别选科学或定点格式。Bits 的 `%b/%o/%h/%x` 选进制，`%c` 取最低字节，`%s` 从高到低发有效字节，其他格式走十进制。
  - 文件任务先提取数值描述符，路由见 E-10。日志加任务名前缀，`info` 用标准输出，`warning/error/fatal` 用标准错误。终止任务的 Bits 首参用作退出码，默认 `fatal` 失败、`finish/stop` 成功。仅有非空终止消息时输出，然后关闭文件、刷新标准流并退出。无独立开关。
- **是否固定与归属** 固定发射。以任务名和参数解释宿主行为，无新增或复制图运算，未借画像、活动率、分区或形态选择。
- **例子** 用格式 `"%04h"`、数据 `UInt<8>(0x2a)` 调用 `$display` 产生 `002a` 和换行。r60 `grhsim_LogPerfEndpoint_runtime.cpp` 的发射片段为 `if (name != "write" && name != "fwrite") text.push_back('\n');` 和 `write(descriptor, text);`。
- **代码位置** `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `format`、`fieldNumber`、`takeField`、`renderArgument`、`detail::renderBits`、`Runtime::taskArguments`、`Runtime::open`、`Runtime::write`、`Runtime::close`、`Runtime::closeFiles`。
- **状态** 已实现。

### E-49 · DPI 标量导入与结果发布

- **图结构与生成的 C++** 生成 `extern "C"` 原型及调用，宿主参数按原型顺序。图 operand 0、1 为事件和使能，其后依次是全部 input、全部 inout。图结果依次为可选返回值、全部 output、全部 inout；调用后先发布返回值，再按原型顺序发布 output/inout。标量 input 传值，output/inout 传局部地址，String 输入转 `.c_str()`、输出空指针转空串。
- **条件与开关**
  - 事件和使能须通过 GRHSIM 调用检查，过程类型非空。`targetImportSymbol` 须解析为 `grh.dpicImport`。方向、宽度、符号、参数名向量须等长，类型向量可以为空，否则长度须相同。只接受 `input/output/inout`。
  - 调用的形状、参数及结果数量和类型须匹配导入签名，所有参数和结果无形状，Logic 另须宽度与符号相同。空类型向量和缺省 `returnType` 按 `logic`，`hasReturn` 默认 false，显式调用返回标记须与声明一致。发射拒绝 >64 位 Logic 返回值。
  - 标量单比特 Logic 用 `std::uint8_t`，`shortreal` 用 `float`。按 C++ 标识符整理后的符号若为 `v_difftest_*`、`difftest_ram_read/write` 或 `sd_setaddr/sd_read`，选无符号 Logic 宿主类型并排除向量封装。
  - 使能守卫调用，`initial` 加一次性标记。DPI 的再武装由事件门控决定（E-19），发射在结果发布后追加该步骤。无独立开关。
- **是否固定与归属** 固定发射。签名由来源原型和现有宿主 ABI 决定，无图运算增加或复制、画像、活动率或分区选择；发布遵守 F54 P1、P2、P5。
- **例子** `dpiCall(target=sd_read, fire, enable=f54_storage_0[3])`，单个 32 位 output，宿主输出参数没有输入操作数。F54 R05 `difftest/model/grhsim_SimTop_tu3.cpp` 摘录 `std::uint32_t arg_0{};`，`::sd_read(&arg_0);`，`auto next = static_cast<std::uint32_t>(((arg_0) & 0xffffffffULL));`。
- **代码位置** `lib/dialect/grhsim/ops.cpp` 的 `dpiVerifier`、`verifyDpiSignature`、`dpiSignature`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::dpi`、`identifier`、`portableScalarType`、`signedValue`、`condition`、`initialSite`、`Lowering::publish`、`Lowering::rearm`、`makeOperation`、`finishBatch`。
- **状态** 已实现。

### E-50 · DPI 压缩向量传递

- **图结构与生成的 C++** 用局部 `std::array<Word,(width+31)/32>` 从低到高承载压缩向量，向宿主传 `.data()`。`bit` 的 Word 为 `std::uint32_t`，`logic` 用 `t_vpi_vecval{aval,bval}`，输入填充时 `bval=0`，输出解包时用 `aval & ~bval` 做二态投影，结果走正常发布。
- **条件与开关** 参数须先通过 E-49 的签名检查。固定 difftest 无符号桥接使用标量路线。其他无形状 Logic 参数在宽度 >1 且声明种类为 `bit`，或者声明种类为 `logic` 且宽度 >64 时使用压缩向量。input 传 const 指针并打包，output 从零缓冲开始并解包，inout 两步都做。向量返回值见 E-49。未定义 `VPI_VECVAL` 时运行时头提供类型和宏。无独立开关。
- **是否固定与归属** 固定发射。参数打包是固定 ABI 实现，无新增或复制图运算，画像、活动率和分区不参与。
- **例子** `dpiCall(target=r05_packed_logic, fire, enable=f54_storage_0[178], input=f54_storage_5[0]:UInt<96>, output:UInt<96>)`。F54 R05 `difftest/model/grhsim_SimTop_tu3.cpp` 摘录 `f54_runtime::dpiPack(arg_0, f54_storage_5[0]);`，`::r05_packed_logic(arg_0.data(), arg_1.data());`，`auto next = static_cast<unsigned _BitInt(96)>(f54_runtime::dpiUnpack<unsigned _BitInt(96)>(arg_1));`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::dpi`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `dpiPack`、`dpiUnpack`。
- **状态** 已实现。

### E-51 · 存储器文件初始化与状态显示

- **图结构与生成的 C++** 非空 readmem 发出目标叶数组指针、叶数、路径、进制、地址原点 0、闭区间首末地址，之后对整个状态数组逐叶清理位宽。运行时按空白切词、跳过行及块注释、用 `@address` 设十六进制地址。数据词忽略下划线，X/Z/? 当零。标量 `dump` 和数组 `dumpArray` 输出 `名称=值` 后换行。标量 Logic 以十六进制输出，Real 和 String 用各自的格式。数组按扁平位序从最高位起输出十六进制，省前导零，全零输出 `0`。
- **条件与开关**
  - 使用显式 `InitSpec` 时各类型属性向量须齐全、等长，使用 `-1` 编码缺省范围。readmem 要求有效数组形状、非空路径和 `hex` 或 `bin` 格式。首条为 readmem 时先插入默认填充。
  - 缺省首地址为 0，缺省数量为 `rows-first`，要求 `0 <= first <= rows`、`0 <= count <= rows-first`。`count==0` 时省去 readmem 调用。`hex` 选 16，`bin` 选 2，运行时只接受两种进制。
  - 地址从 `max(origin,start)` 起，满足 `address>=origin`、`address-origin<count`、`start<=address<=end` 才解析数据。地址达到 `size_t` 最大值后停止推进，下一条显式地址恢复访问。非法、未知、空或溢出的地址，以及界内非法数据、未结束注释、I/O 失败均报错。无独立开关。
- **是否固定与归属** 固定发射。执行已定初始化与公开调试接口，无新增或复制图运算，无画像、活动率、分区或形态选择。
- **例子** 4 个起始 80 位元素，从文件 `runtime.hex` 的位置 0–3 加载。F54 R54 `regression-final/runtime/model/grhsim_top_tu0.cpp` 摘录 `f54_runtime::readmem(f54_state_0[0].data(), f54_state_0[0].size(), "runtime.hex", 16, 0, 0, 3);` 和 `f54_runtime::dumpArray(stream, "hex_memory", f54_state_0[0], 80);`。
- **代码位置** `lib/dialect/grh/builders.cpp` 的 `stateInitSpec`、`explicitStateInitSpec`、`validateInitSpec`，`lib/transform/grhsim-stage3/shape.cpp` 的 `addState`、`clean`、`quoteCpp`、`displayArgument`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `readmem`、`ReadmemTokens::next`、`detail::visitReadmem`、`detail::parseReadmem`、`detail::readmemDigit`、`readAddress`、`dump`、`renderArgument`、`dumpArray`。
- **状态** 已实现。

### E-52 · 写口位段变化检测

- **图结构与生成的 C++** 已选位段比较的写口调用 `stateDiffers<Width,DataWidth,MaskWidth>(current,data,dataOffset,mask,maskOffset)`。以 64 位为步长读旧值和新值并异或，可选掩码相与，末组按目的剩余位数掩码，发现有效差异即返回真。
- **条件与开关**
  - 就地标量状态仅在 Logic 叶宽 >64 位时使用位段比较。数组通用写在叶宽 >64 位时使用位段比较，已选单叶直写的分支先返回，使用 `next != cell`。写口形态见 P-64、P-90。
  - 三项模板宽度分别为目标、源数据和源掩码的叶宽。`MaskWidth=0` 时省掩码。偏移量以位计。单叶写的数据和掩码偏移为 0，多叶使用 `i*目标叶宽`，单叶宽的填充值对每叶复用数据偏移 0。
  - 标量从声明宽外读零，数组按叶编号及叶内偏移跨叶读取。原生小端宽值读取至多 8 字节，非字节对齐且仍有数据时补一个后继字节，再清承载类型填充位。窄值或其他端序移位取字，`LargeBits` 从可用 limbs 拼字。无独立开关。
- **是否固定与归属** 固定发射。写口判据在已有结构上保证变化位正确，无图运算增加或复制，端序和承载类型决定取字方式，无画像或分区判断。
- **例子** `write(current=f54_state_16[0]:UInt<352>, data=f54_l_6616807:UInt<352>, dataOffset=0)`。ROB `r56/off/model/grhsim_Rob_tu294.cpp` 摘录 `if (f54_runtime::stateDiffers<352, 352>(f54_state_16[0], f54_l_6616807, 0)) {`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::write`。 `lib/emit/grhsim-stage3/runtime_text.hpp` 的 `stateDiffers`、`stateWord`、`wordMask`。
- **状态** 已实现。

### P-12 · 边界值活动字内联与表回退

- **动作、依据与约束** 边界值按读者所在活动字收集掩码。少量字保留原位掩码，超限放到同构回退表，按边界原顺序为相同 `(word, mask, backward)` 行分配同一索引。
- **条件**
  - 从分区登记的消费者中保留其 Compute 节点成员实际读取该值的槽。非锁存事件运算排除第 0 个操作数（事件门），锁存写保留第 0 个操作数（使能），延迟显示仅检查去门后的首项（调用使能）。无消费者或过滤后为空时没有活动字。单消费者有单独的掩码构造路径。
  - 每字 64 位，按字号升序。不同目标字数为 1 至 8 时内联，严格大于 8 才回退。仅精确模式下有 Compute 生产者时才计算后向位，发布槽自身包含在后向范围内。
  - 回退索引按边界顺序分配，旋转 7 位再异或各字段散列，碰撞后比较整行。全行后向掩码均为零时每字存 2 项，按变化掩码置位。有任一后向位时每字存 3 项，判变后置完整读者掩码，并检查新增后向位。
  - 普通值发布在 FixedPoint、Output 和写入局部槽的 Event 作用域绕过边界传播。无掩码、无表且无需 Event 重采样时走普通存储。同一普通 Compute 节点的多个边界结果复用同一回退行时，通知合并到节点尾序（P-85）。解码族的结果发布从活动计划取得掩码，统一使用解码族自己的逐结果偏移及掩码表（E-17）。
- **开关与默认** 固定 `inlineActivityWords=8` 个字。`-round-continuation` 直接 pass 默认 `legacy`；F54 Python 缺省不转发；`F54_ROUND_CONTINUATION` 默认空。
- **例子** 输入值 `x:UInt<1>` 的活跃读者为槽 `0,64,128,192,256,320,384,448,512`，发布者无 Compute 槽。九个字各有位掩码 `1` 且 `backward=0`，分配表行 `r`，用 `activateValue(r, ~std::uint64_t{0})`；另一边界值若读者槽全同就复用 `r`。减去最后一个读者后使用 8 条内联置位。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `activityReads`、`buildActivityPlan`、`wordMasks`、`ActivityPlan::valueChanged`、`ActivityPlan::valueTableChanged`、`addActivity`，`lib/transform/grhsim-stage3/shape.cpp` 的 `activation`、`inputCode`、`Lowering::publish`、`buildShape`、`planDecoder`、`lowerDecoder`。
- **是否固定与归属** 取舍。不复制 IR 运算，选择展开的置位还是表扫描。表扫描的执行量随边界变化率以及分区后的读者分布而变，归分图。
- **状态**　待迁移 → 分图。

### P-13 · 状态活动字内联与表回退

- **动作、依据与约束** 状态读者和写者逐字合并。小行直接发射掩码，大行使用连续状态活动表，表每个目标字存 `(word, readers|writers)`。调用时按发布者槽屏蔽写者自身并保留自身读者，精确续轮还可分出后向前缀。
- **条件**
  - 活动字为 64 位。按状态的 Compute 读写者并集占用的字数选形态，严格大于 8 字时使用表。内联时逐字排除仅有写者身份的自身位，掩码为零的字省略。
  - 表索引区间为 `[tableBegin, tableBegin + 2*count)`。写者字存在时以 `~writerBit | readers` 保留同字位，其他字全保留。NBA 使用无槽哨兵，保留全部位。
  - 精确模式下，有 Compute 写者且存在更早的目标字，或写者字仍有后向位，才使用 `activateBackwardState`。表前缀含所有更早的字，只在写者字有后向位时把该字纳入。
  - 写口实际改动状态后发通知，多叶写聚合为一次通知。同节点重复发布的同一状态表通知可放在尾序，精确续轮的强制条件见 P-20。
- **开关与默认** 固定 `inlineActivityWords=8` 个字。`-round-continuation` 直接 pass 默认 `legacy`；F54 Python 缺省不转发；`F54_ROUND_CONTINUATION` 默认空。`-activity-word-registers` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ACTIVITY_WORD_REGISTERS` 默认空；动态计数关闭该形态，其三层默认均关闭。
- **例子** 状态 `q:UInt<1>` 的写者槽 `64` 同时读 `q`，另外读者为 `0,128,192,256,320,384,448,512`。选择 9 字表，状态区间含 18 项，写者字仍保留 bit 0。精确模式下越过调用点的后向前缀包含 `word=0,1`，使用 `activateBackwardState(begin, end, begin+4, 1, 1, keepMask)`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildActivityPlan`、`appendStateWordMasks`、`ActivityPlan::stateMask`、`ActivityPlan::stateChanged`、`addActivity`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::write`。
- **是否固定与归属** 取舍。不复制 IR 运算，改变每次发布要执行的活动传播。收益受状态写入活动率和分区后的读写槽分布影响，选择内联或表，归分图。
- **状态**　待迁移 → 分图。

### P-20 · 按后向目标与事件读者精确续轮

- **动作、依据与约束** 精确续轮对普通 Compute 发布只在有效后向位从未激活变为激活时置 `changed`。计算边界如有 Compute 生产者、被 Event 读取且定义在 Event 锥外，可加重采样标记。状态变化在 NBA、状态有 Event 读者或脉冲可观察时强制续轮。传统写通知直接置 `changed=true`。
- **条件**
  - 值发布的后向范围只在精确模式且边界有 Compute 生产者时构造：较前字取全字，同字取到发布槽（含自身），较后字为空。只有实际读取的槽进入掩码。
  - 精确模式沿 Event 锥扫描检测器及消费已识别脉冲值的操作。非锁存事件操作的第 0 个操作数用作门而忽略，Event 锥内的非检测器消费继续传播。其他操作数用途、输出和 inout 的 `out/oe` 均可使脉冲被观察。
  - 值重采样需要脉冲不可观察、值边界有 Compute 生产者且被 Event 读取，并且定义位于 Event 锥外。即使没有 Compute 读者，也为该边界在实际判变后设置续轮。解码族只处理变化的旧、新槽并按各自的行做重采样。
  - 状态实际变化后，精确模式若为 NBA 写、状态在 Event 锥被读取或脉冲可观察，任一条件成立即强制续轮。否则由新增有效后向位决定。传统状态通知直接置续轮标记。
  - 门控副作用调用的再武装在精确且脉冲不可观察时使用自身后向位。其它情形只置活动位，脉冲可观察路径的确认轮来自实际状态改动。评估入口要求 Compute 和 NBA 均未请求续轮才退出。
- **开关与默认** `-round-continuation` 直接 pass 默认 `legacy`；F54 Python 缺省不转发；`F54_ROUND_CONTINUATION` 默认空。`-activity-word-registers` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ACTIVITY_WORD_REGISTERS` 默认空；动态计数关闭该形态，其三层默认均关闭。
- **例子** Compute 槽 10 的变化发布值 `d`，槽 4 和 20 读 `d`，则 `mask=(1<<4)|(1<<20)`、`backward=(1<<4)`。若原活动字低两目标均为 0，执行 `activateBackward(0, mask, backward)` 置两位并续轮。若槽 4 原已活动，则单凭本次通知不续轮。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `observesEventPulses`、`throughSlot`、`wordMasks`、`buildActivityPlan`、`ActivityPlan::markComputeActive`、`ActivityPlan::stateChanged`、`addActivity`、`addPublicApi`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::publish`、`Lowering::write`、`Lowering::rearm`、`lowerDecoder`。
- **是否固定与归属** 取舍。不复制 IR 运算，改变续轮检测和运行轮数。收益取决于活动率和发布者/读者顺序，约束为活动位不漏、读轮首状态、保留可观察事件脉冲语义，归分图。
- **状态**　待迁移 → 分图。

### P-21 · 活动字的局部寄存器与成员数组选择

- **动作、依据与约束** 发布与当前发布者同一活动字且启用局部活动字时写 `activeWord`，其他字更新 `active_[word]` 或计数入口。后向掩码非零时使用对应 `activateBackward*`。`straight` 在节点内把 `activeWord` 绑定为成员数组引用。
- **条件**
  - 请求启用活动字寄存器且动态计数关闭后生效；骨架入口核对形态与骨架开关一致。局部 `switch` 复制活动字，`straight` 为各节点的成员字建立引用。
  - 同字的内联通知写 `activeWord`；跨字、非 Compute 发布或功能关闭时使用成员活动表。后向掩码非零时用对应的后向 helper，否则仅置位。动态计数启用时成员活动沿计数入口置位。
  - 全局表通知和解码族的按行活动表扫描访问成员表；局部 `switch` 的同步边界见 P-19。
- **开关与默认** `-activity-word-registers` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ACTIVITY_WORD_REGISTERS` 默认空；动态计数关闭该形态，其三层默认均关闭。 `-round-continuation` 直接 pass 默认 `legacy`；F54 Python 缺省不转发；`F54_ROUND_CONTINUATION` 默认空。
- **例子** 槽 5 发布者在字 0。掩码 `1<<7` 无后向位时写 `activeWord |= (1ULL<<7)`；另一读者槽 65 在字 1，写 `active_[1] |= 2ULL`。若开启计数，后一路成为 `countActive(1, 2ULL)`，同字路径也走数组计数。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `ActivityPlan::markActive`、`ActivityPlan::markComputeActive`、`ActivityPlan::stateChanged`、`addActivity`、`addCompute`、`addStraightComputeWord`。
- **是否固定与归属** 取舍。不复制 IR 运算。选择活动字存放及发布形式，收益随发布率和发布者/读者分区而变，归分图。
- **状态**　待迁移 → 分图。

### E-17 · 边界值唤醒实际读者

- **图结构与生成的 C++** 边界发布只给既定消费者中实际读该值的节点置活动位。普通值表将读者掩码与变化掩码相与。精确续轮中含后向目标的表行在判变后按完整读者掩码置位，再检查新增后向位。
- **条件**
  - 以分区登记的消费者为候选。读取按节点合并，排除非锁存事件操作的第 0 个操作数（事件门），保留锁存写的第 0 个操作数。延迟显示或监视的格式实参及数据在 Output 侧读取，Compute 仅保留去门后的首项，即调用使能。
  - 只有实际变化才产生非零活动掩码。输入无对应边界时没有通知。普通计算发布在 FixedPoint、Output、Event 局部目的槽，以及无活动目标且无需重采样时走各自的非唤醒路径。
  - 普通表用变化掩码筛目标，含后向位的表先判变再发送完整掩码。解码族使用自己的逐结果读者表，选中槽改变后只通知被清除或被设置的槽所对应结果的读者。
- **开关与默认** 无独立开关。P-12 控制内联与表，P-20 控制后向掩码。
- **例子** `registerWrite(fire, en, d)` 的 `fire`、`en` 为 1 位，`d` 为 8 位。边界 `fire` 只接事件门时给该节点的掩码为 0，`en` 或 `d` 的变化可给它置位。现有 `grhsim_LogPerfEndpoint_tu12.cpp` 的值表路径为 `for (auto i = value_readers_offset(value); i < end; i += 2)`，之后 `active_[value_readers_entry(i)] |= changedMask & static_cast<std::uint64_t>(value_readers_entry(i + 1));`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `activityReads`、`buildActivityPlan`、`wordMasks`、`ActivityPlan::valueChanged`、`ActivityPlan::valueTableChanged`、`addActivity`，`lib/transform/grhsim-stage3/shape.cpp` 的 `activation`、`inputCode`、`Lowering::publish`、`lowerDecoder`。
- **是否固定与归属** 固定发射。不复制或增加 IR 运算。用既定分区中的结果使用关系兑现活动位不漏和事件只门控，无运行收益判断。
- **状态** 已实现。

### E-18 · 状态写唤醒读者与其他写者

- **图结构与生成的 C++** 状态实际变化时唤醒该状态调度行上的全部 Compute 读者和其他 Compute 写者。当前写者同时是读者时也置自身位。NBA 写者无 Compute 槽，状态调度行中的读者位和写者位都保留。
- **条件**
  - 活动掩码是 `readers | (writers & ~self)`，只在有效 Compute 写者所在字清除仅有写者身份的自身位。表路径在同字用 `keepMask`，其他字用全一掩码。NBA 的写者无槽，全部字保留。内联的零掩码省略。
  - 必须发生实际状态变化。门、有效使能、掩码非零及数组索引合法性依写口种类控制检查。多叶写入聚合变化后通知，同节点重复的状态表通知可合并至尾序（P-85）。精确模式下 NBA 写、Event 锥读状态或可观察脉冲引起的强制续轮见 P-20。
- **开关与默认** 无独立开关。P-13、P-20、P-21 控制生成形态。
- **例子** `q:UInt<8>` 的读者为字 0 槽 3、4，两个写者为槽 4、8，按不同事件门及 `writerOrder` 分开。槽 4 内先以 `r=registerReadPort(){regSymbol=q}` 读状态，再以 `registerWritePort(fireA,enA,add(r,8'h1)){regSymbol=q,writerOrder=0}` 写回。槽 4 实际改动 `q` 时，掩码为 `0x118`，槽 4 因读者身份保留。另一个状态若读写目标跨 9 字，则使用表形态。已有 `r49-precise/model/grhsim_Rob_tu2.cpp` 的状态表入口生成 `active_[word] |= mask & (word == writerWord ? keepMask : ~std::uint64_t{0});`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `appendStateWordMasks`、`ActivityPlan::stateMask`、`ActivityPlan::stateChanged`、`addActivity`，`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::write`，以及 `lib/transform/grhsim-stage2/verify.cpp` 的 `checkNbaAndActivation`。
- **是否固定与归属** 固定发射。掩码按已经确定的状态调度行和写者的 Compute 位置生成，兑现状态变化后的读者及其他写者唤醒义务。
- **状态** 已实现。

### E-19 · 带门控副作用调用再武装

- **图结构与生成的 C++** 调用条件成立并执行带事件门的副作用后，把自身 Compute 槽再次置为活动。事件门恒真路径不加再武装。`setActive(slot)` 按既定活动字布局置位，精确路径可使用后向自身位。
- **条件**
  - Compute 节点的事件门列表非空才生成再武装。运行时只有调用使能通过才执行副作用及后续置位。
  - 支持的系统任务在 `initial` 路径用一次性标记并跳过再武装，`final` 或不支持的任务拒绝。DPI 先拼调用、结果发布及再武装，再用调用使能和可选的 `initial` 一次性条件包裹。
  - 精确且脉冲不可观察时，自身位作为后向位计算续轮，按有效局部字模式使用本地或成员 helper。其余形态只置位：局部字生效时写 `activeWord`，否则用 `setActive(slot)`。
- **开关与默认** `-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。`-activity-word-registers` 直接 pass 默认 0，F54 Python 缺省不转发，`F54_ACTIVITY_WORD_REGISTERS` 默认空。`-dynamic-counts` 在直接 pass、F54 Python 和 `F54_DYNAMIC_COUNTS` 均默认关闭。
- **例子** F54 R54 的 HDLBits 162 使用传统续轮，调用槽 18 带事件门。`regression-final/hdlbits/event-staged/162/model/grhsim_top_module_tu0.cpp` 在 `f54_storage_0[12] != 0` 的使能守卫中以 `f54_storage_1[1]` 作格式、无符号 7 位 `f54_storage_0[13]` 作数据调用 `runtime_.task("display", …)`，调用返回后同一守卫内执行 `setActive(18)`。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` · `Lowering::rearm`、`Lowering::systemTask`、`Lowering::dpi`。`lib/transform/grhsim-stage3/skeleton.cpp` · `addActivity`、`ActivityPlan::markComputeActive`。
- **是否固定与归属** 固定发射。不复制 IR 调用，额外置位量由调用发生次数决定。置位条件来自调度正确性 P5 和已定事件门，无成本选择。
- **状态** 已实现。

### E-25 · 精确续轮发布点的静态计数

- **图结构与生成的 C++** 按活动掩码数出 Compute 发布点涉及的前向和后向目标，状态写使用排除仅写者自身的掩码，具备再武装条件的门控调用在静态计数中按一个后向目标记账。计数从形态传到骨架，写入 `manifest.json` 的 `compute_publications`，生成的 C++ 不因该统计增加运行时计数。
- **条件**
  - 仅精确模式生成统计。一个发布点同时有前、后向目标时两类点数均加一，目标数按掩码置位数累加。值只计有 Compute 生产者的边界，按实际值重采样标记计入 `event_resample_sites`。
  - 状态只计 Compute 写口。掩码先去掉仅有写者身份的自身位，再以有效后向位判定 `backward_state_sites`。状态被 Event 锥读取才贡献该状态发布点的重采样计数。
  - 门列表非空的系统任务和 DPI 各计一个后向点、后向目标及 `rearm_sites`，仅排除 `initial` 系统任务。这里按静态调用形态计数，脉冲可观察时运行时再武装仍可仅置活动位。
- **开关与默认** `-round-continuation` 直接 pass 默认 `legacy`，F54 Python 缺省不转发，`F54_ROUND_CONTINUATION` 默认空。仅为 `precise` 时写 `compute_publications`，与动态计数无关。
- **例子** 精确模式下，状态的 Compute 读者在槽 3、20，唯一 Compute 写者在槽 10，状态另有 Event 读者。该点为 `forward_sites`、`backward_sites`、`forward_targets`、`backward_targets`、`event_resample_sites` 和 `backward_state_sites` 各贡献 1。`r49-precise/model/grhsim_Rob_tu2.cpp` 有 `bool GrhSIM_Rob::Impl::activateBackwardState(` 入口，配套 `manifest.json` 记录 `"backward_state_sites": 14051`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildActivityPlan`、`countPublication`、`ActivityPlan::valueMasks`、`ActivityPlan::stateMask`、`buildSkeleton`，`lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape`，`lib/emit/grhsim-stage3/writer.cpp` 的 `renderManifest`。
- **是否固定与归属** 固定发射。依分图结果的发布关系机械计数，无画像、运行活动率或结构选择，无 IR 运算增减。
- **状态** 已实现。

### P-23 · 按操作数切分 Event 和 Output 锥作用域

- **动作、依据与约束** 在已有的 Event 或 Output 锥内沿排定操作序作连续块，每块最多 `maxFunctionOps` 个原图操作。块内局部值在块入口声明，跨块结果由 P-81 分配持久槽。保持 Event 在轮首采样，Output 在收敛后执行（F54 P1、P4）。
- **条件**
  - `maxFunctionOps` 须为正。空锥为零块，其余块数为原图操作数除以上限后向上取整。
  - 有同锥跨块使用、外部读取或列入该锥边界的结果取得或复用持久槽。各块入口声明其余结果。
  - 块尾登记累计形态语句数。骨架仅在至少两块时生成各块的独立作用域函数，零块或单块保留统一阶段入口。
- **是否固定与归属** 有取舍，归分图。无图运算复制，可能引入跨块存储和调用。阈值与已定锥分区决定边界，无画像输入，开销随执行该阶段的频率变化。
- **开关与默认** `-max-function-ops` 在直接 pass、F54 Python 和 Make 均默认 64 个原图操作。
- **例子** 上限为 2。Event 锥依次含一位值 `u=bitXor(clk,g)`、`v=bitOr(u,reset)`、`e=edgeDetect(v; posedge)`。前两项组成首块，`u` 留在首块，跨块使用的 `v` 取得持久槽。第二块读取 `v` 并更新边沿历史。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `buildShape` 内 `lowerCone`、`mergeCone`、`addConeFields`、`localValues`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addCone`。
- **状态**　待迁移 → 分图。

### E-82 · 模型和端口名称与公开复位输入

- **图结构与生成的 C++** 图符号加 `GrhSIM_` 或 `grhsim_` 形成类与文件名。输入、输出及双向端口公开为成员。双向端口拆成输入值 `_in`、输出值 `_out` 和输出使能 `_oe`。端口成员在声明时及 `initialize_storage()` 中做值初始化。复位信号走一般输入采样，按已有复位相关事件门、使能和写数据发射。
- **条件** 图名和端口名逐字节以 `identifier` 净化，保留字母、数字和下划线，其余字符替换为下划线。空名或数字开头时加 `n_`。输入、输出以及双向端口拆出的三个成员使用同一净化后名称集合，冲突时报错。复位输入按其图上的逻辑类型采样。
- **是否固定与归属** 固定映射，归发射。命名与初始化无图运算复制、画像、活动率或分区选择。复位写消费已确定的图语义。
- **开关与默认** 无独立开关。
- **例子** 图名 `LogPerfEndpoint`、一位二态复位输入 `reset`、一位二态时钟输入 `clock`。LogPerf r60 的 `grhsim_LogPerfEndpoint.hpp` 生成 `class GrhSIM_LogPerfEndpoint {`、`bool clock{};` 和 `bool reset{};`。`grhsim_LogPerfEndpoint_tu13.cpp` 读 `model_.reset` 到复位输入影子，见 E-71。
- **代码位置** `lib/transform/grhsim-stage3/shape.cpp` 的 `identifier`、`buildShape` 内 `addPort`、`inputCode`、`Lowering::write`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addPublicApi`，`lib/emit/grhsim-stage3/writer.cpp` 的 `renderHeader`。
- **状态** 已实现。

## `grhsim-stage3-skeleton` · 调度与函数骨架

### P-11 · 阶段语句分批和调度树

- **动作、依据与约束** 按形态原子语句或已有调用的数量切连续批，先建 `*_batch_0_N` 叶，再按需递归分批调用。用于输入、初始化存储、状态导出、Compute 活动字调用、NBA 写语句及状态调用、固定点迭代体、Compute 分段调用、Event/Output 多作用域调用及输出效果。批内保留语句次序及参数，状态导出叶保留 `const`。
- **条件**
  - 只有待分批项数严格大于当前上限才切。叶预算是正数 `maxFunctionOps` 项，此后各层为 `max(2, maxFunctionOps)` 项。单位是传入 `splitBody` 的语句或调用项，包装入口的初始化、返回和空指针守卫另计。
  - 原子语句保持整体。Event/Output 块数至多 1 时直接保留整个作用域，两块及以上时只对其作用域调用列表分批。Compute 分段先按已定段界生函数，再按本规则分批段调用。
  - NBA 仅纳入非空状态。活动驱动输出模式分别省略空的 Output 入口和输出效果入口。分批叶接收该入口所需的参数，并保留状态导出的 `const`。
- **开关与默认** pass `-max-function-ops=64`，F54 Python `--max-function-ops=64`，F54 Make `F54_MAX_FUNCTION_OPS=64`。
- **例子** 65 条各自采样的输入原子语句在默认预算下形成 64 条、1 条两叶。已有 LogPerfEndpoint 的更深调用树在 `grhsim_LogPerfEndpoint_tu18.cpp` 生成 `p_input_batch_1_0();` 和 `p_input_batch_1_1();`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `splitBody`、`addPhase`、`addCone`、`takeComputeBody`、`addCompute`、`addNba`、`addFixedPoints`、`addPublicApi`、`buildSkeleton`。
- **是否固定与归属** 函数边界由项数作取舍，归分图。增加的调用随已定分区和实际调用频率而变。
- **状态**　待迁移 → 分图。

### P-14 · 活动表分片和索引实现

- **动作、依据与约束** 数值表按 `shardSize` 连续分片。空表查找返回 0，单片直接下标，多片生成静态指针表并按商和余数取项。值读者表把各行首尾累计项数存入偏移表，各行项顺序连接。普通行每字两项，后向行每字三项。
- **条件**
  - `shardSize=max(65536, maxFunctionOps*maxTuFunctions)` 个 `std::size_t` 元素。骨架入口要求两参数为正，分片前检查乘积是否超过 `size_t` 上限。
  - 有值回退行时才生成普通偏移表和项表。任一回退行含后向位时再生成后向表；普通和后向表均保留同一行索引，属于另一种格式的行以相同起止偏移表示空行。
  - 只有存在超限状态行时才生成状态项表，状态区间见 P-13。空项数组的查找函数返回 0，无数据片；非空数组按片数选择单片直接索引或多片指针数组。
- **开关与默认** pass 的 `-max-function-ops`／`-max-tu-functions` 为 64／32，F54 Python `--max-function-ops`／`--max-tu-functions` 同值，F54 Make `F54_MAX_FUNCTION_OPS`／`F54_MAX_TU_FUNCTIONS` 同值。LogPerf 包装的 `LOGPERF_TU_FUNCTIONS=256` 覆盖 TU 函数上限，两参数均须为正数。
- **例子** 默认分片大小 65536。已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu12.cpp` 的 `value_readers_entry(index)` 生成值表两片的指针数组与 `return data[index / 65536][index % 65536];`。索引 65536 读第二片的首项。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addActivity`、`addTable`、`addMaskRows`、`flattenMasks`、`buildSkeleton`。翻译单元装箱见 P-07。
- **是否固定与归属** 分片改变查表运算与生成的数据结构，归分图。阈值以静态项数为依据，运行开销随查表频率而变。
- **状态**　待迁移 → 分图。

### P-15 · 计算活动字的遍历形态

- **动作、依据与约束** Compute 顺序按 64 槽分字，活动字入口以当前活动位和门掩码跳空。普通 `switch` 取 `active_[w] & remaining` 的最低置位，通过 `remaining` 排除到该位为止的槽。局部活动字版用该槽之后的位重建 `pending`。 `straight` 按字节、再按位依次测试。
- **条件**
  - `dispatch=switch` 且局部字生效才复制活动字，精确控制见 P-21。局部扫描中，满字且所有门为真时 `pending` 按活动字初始化，其余与 `eligible` 相交。处理后的 `pending` 只取更晚的位，最后一位之后直接为 0。
  - 常规 `switch` 以 `eligible` 为初始 `remaining`，每步清选中位并从 `remaining` 去掉该位及其之前的位。外层仅在活动字与 `eligible` 交集非零时调用。
  - `straight` 每组至多 8 槽。只有组内任一槽有门时组守卫叠加 `eligible`，位守卫只有该槽带门时叠加。若有多个部分函数，各片入口都与 `eligible` 相交。
  - 各形态执行前清位，门关时保留活动位。已越过的槽要等下轮，当前字中刚激活的靠后槽可在本轮执行。
- **开关与默认** pass `-dispatch=switch`、`-activity-word-registers=0`、`-dynamic-counts=0`，F54 Python 前两项省略并沿用 pass 默认，动态计数默认关闭。F54 Make `F54_DISPATCH`、`F54_ACTIVITY_WORD_REGISTERS` 为空，`F54_DYNAMIC_COUNTS=0`。上层调用按 P-11 分批。
- **例子** 活动字 0 槽 0 为无门组合，槽 1 为未触发的上升沿写组，两槽活动位均置位时执行并清除 bit 0，bit 1 保留。已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu19.cpp` 生成 `while (const auto pending = active_[0] & remaining) {`、`const auto bit = __builtin_ctzll(pending);`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addCompute`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`。`lib/transform/grhsim-stage3/shape.cpp` · `buildShape`。
- **是否固定与归属** 分派结构的取舍归分图。源码用 R24 活动字稀疏度解释 `straight` 的一字节分组，实际开销取决于活动率及槽分区。
- **状态**　待迁移 → 分图。

### P-16 · 活动字事件掩码及无门控专用入口

- **动作、依据与约束** 同字内将门文本相同的槽合并成一个掩码，按文本顺序用 `|` 连接。`true` 项直接写掩码，其余项写成 `((gate) ? mask : 0ULL)`。满字且所有门为 `true` 的局部活动字 `switch` 用仅有 `pending` 的入口。
- **条件**
  - 每个已分配槽贡献 `1ULL << bit`，同门文本累加，按门文本升序组合。无门的节点（包括走专用形态的解码族）门文本为 `true`，有门时按检测器列表顺序将结果条件用 `||` 连接。
  - 省去 `eligible` 参数只适用于 `dispatch=switch`、局部字生效、整字为 64 槽且门文本集合恰为 `{"true"}`。常规 `switch` 和 `straight` 的入口保持资格掩码，即使是满字且全真。尾字的资格掩码只含已分配槽。
- **开关与默认** 门掩码合并适用三种遍历形态，`dispatch`、`activity-word-registers`、`dynamic-counts` 三层默认见 P-15。
- **例子** 同一活动字有三个槽，槽 0 门为 `true`，槽 1、2 的同一门文本为 `(clkRise != 0)`。按门文本排序后生成 `(((clkRise != 0)) ? 0x6ULL : 0ULL) | 0x1ULL`。若使用局部活动字 `switch` 且字 0 有 64 个无门槽，ROB `r49-output-combined/event-staged/model/grhsim_Rob_tu255.cpp` 所示入口为 `if (const auto pending = active_[0])` 后接 `changed |= compute_word_0(pending);`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `wordMask`、`addCompute`、`addSwitchComputeWord`、`addStraightComputeWord`。`lib/transform/grhsim-stage3/shape.cpp` · `gate`、`buildShape`。
- **是否固定与归属** 合并门判断和选择专用入口属于分派结构决定，归分图。门和槽的分区、活动率影响收益。
- **状态**　待迁移 → 分图。

### P-17 · 计算超节点内联或独立函数

- **动作、依据与约束** 选中的节点体内联到 `switch` 的 `case` 或 `straight` 的位守卫。其余写出带 `[[gnu::noinline]]` 的 `compute_node_N`。普通 `switch` 和 `straight` 发出 `void compute_node_N(bool& changed)`。局部活动字版 `switch` 中，用活动表的节点发出 `bool compute_node_N()` 返回续轮标记，其余节点传入 `std::uint64_t activeWord`，返回 `std::pair<std::uint64_t, bool>` 表示新活动字与续轮标记。
- **条件**
  - 三种分派均要求节点无分段端点且 `nodeDispatchStatements <= 8`。普通节点按发射语句数加局部省略项、减缓存语句计数，解码族计 1。
  - 常规预筛要求各形态语句的 `additionalOperations` 为空。局部活动字版 `switch` 开启 `-inline-limits=1` 时改用字节预筛，普通 `switch` 还要求关闭动态计数才生效。该预筛允许附加操作，要求节点正文最多 4096 字节，每活动字已选内联正文累计最多 98304 字节。通过后才累计本节点大小。
  - `straight` 始终用常规预筛，并要求节点正文含追加缩进和换行最多 2048 字节。未通过适用筛选的节点独立发射。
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
- **条件**
  - `dispatch=switch` 且请求的局部活动字生效。按 `shape.nodeUsesActivityTables[N]` 决定同步。普通节点拥有本节点生产的值边界回退行，或写入分配了状态表的状态时标记同步，单次与重复通知均计入。解码族只要任一结果有活动字就标记同步，含原本可内联的行。
  - 同步节点先回写清除选中位后的字，内联正文在独立作用域内将 `activeWord` 绑定到成员字，独立叶在函数内绑定并返回续轮布尔量。调用后重载局部字。无需同步的独立叶按值更新并返回字与标记。独立叶均带 `[[gnu::noinline]]`。
- **开关与默认** `dispatch`、`activity-word-registers`、`dynamic-counts` 三层默认见 P-15，动态计数使局部活动字关闭。
- **例子** ROB `r49-output-combined/event-staged/model/grhsim_Rob_tu14.cpp` 的字 10 槽 0 写出 `active_[10] = activeWord;`、`changed |= compute_node_640();`、`activeWord = active_[10];`。同目录 `grhsim_Rob_tu19.cpp` 的字 20 槽 0 写出 `const auto result = compute_node_1280(activeWord);`、`activeWord = result.first;`、`changed |= result.second;`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addCompute`、`addSwitchComputeWord`、`takeComputeBody`。`lib/transform/grhsim-stage3/shape.cpp` · `buildShape`、`planDecoder`、`planPublication`。
- **是否固定与归属** 同步和调用形式是分派结构取舍，归分图。代价随超节点的发布形态和执行频率变化。
- **状态**　待迁移 → 分图。

### P-22 · 来源追踪的超节点代表语句

- **图结构与生成的 C++** 已定超节点各成员的首个 FIRRTL 来源各得一票，按票数降序、同票按 `(file,line,instance,module,scala)` 升序保存，标为 `synthetic`。发射器使用节点 ID 查取这一来源并写出分派旁表和 `#line`。
- **条件**
  - 来源追踪开启才收集票数。每成员只有首个来源投票，无来源时跳过。每节点保留票数排序的前 8 个不同来源，并记录超过限额的不同来源数。
  - C++ 分派节点的合成来源对象只在节点有成员时建立。writer 优先使用所给的值或操作来源，两者均缺且带节点 ID 时才查这一代表来源。分派旁表则按所有 Compute 槽直接查节点代表来源。
- **开关与默认** pass 与 F54 Python 共同读取进程环境 `F54_PROVENANCE`，未设置时关，精确值 `1` 开。F54 Make 通用目标继承环境，LogPerf 包装用 `LOGPERF_PROVENANCE=1`。
- **例子** 若成员 `xor` 和 `add` 首来源均为 `A.fir:10`，另 9 个成员首来源各异，则 `A.fir:10` 排首，保留投票排序的前 8 项并记截断数 2。已有 LogPerfEndpoint `grhsim_LogPerfEndpoint_tu19.cpp` 的字 0 槽 0 在 `case 0: {` 前写 `#line 274733 "f54_provenance.fir"`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `collectNodeProvenance`、`nodeOrigin`、`buildSkeleton`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`。`lib/emit/grhsim-stage3/writer.cpp` · `ProvenanceWriter::lookup`、`mark`、`writeDispatch`。
- **是否固定与归属** 已定超节点成员的调试来源采用固定排序与截断，归发射，沿用已有编号 P-22。
- **状态**　已实现。

### E-11 · 求值入口与轮相序

- **图结构与生成的 C++** `eval()` 先 `runtime_.beginEval()` 和 `p_input()`，每轮依次调用 `p_event()`、`p_compute()`、`p_nba()`。Compute 与 NBA 返回均为假时按需调用 `p_output()`、`p_output_effects()`，再调用 `runtime_.endEval()` 并返回。动态计数采样见 E-22。
- **条件**
  - 上限为正数 `maxEvalRounds` 轮，轮索引从 0 到 `maxEvalRounds-1`。Compute 与 NBA 在任一轮返回均为假才结束轮循环。最后一轮仍可成功收敛，若额度用尽仍需续轮则抛 `std::runtime_error("F54 event schedule did not converge")`。
  - 活动驱动输出模式按对应语句流是否为空分别省略 Output 和输出效果入口及调用。普通模式保留两入口。
  - `beginEval()` 每次递增运行时求值次数并清 strobe 队列；进入收敛分支后，`endEval()` 先调用已登记的 monitor（若有），再按队列顺序执行 strobe。
- **开关与默认** pass `-max-eval-rounds=256`，F54 Python 独立驱动 `--max-eval-rounds=256`，F54 Make `F54_MAX_EVAL_ROUNDS=256`。香山脚本 `--max-round` 缺省 100000，F54 专用香山、ROB、LogPerf 包装传 256。续轮的 shape pass 默认 `legacy`，F54 Python 省略，Make `F54_ROUND_CONTINUATION` 为空，`precise` 用 `computeAgain` 命名 Compute 返回值。活动驱动输出直接 cones 默认 0，F54 Python 生成默认 1，Make `F54_ACTIVITY_DRIVEN_OUTPUTS` 为空。
- **例子** 使用传统续轮且两类输出语句都为空的活动驱动 LogPerfEndpoint，`grhsim_LogPerfEndpoint_tu5.cpp` 写出 `p_event();`、`const bool computeChanged = p_compute();`、`const bool nbaChanged = p_nba();`，然后在 `if (!computeChanged && !nbaChanged) {` 内调用 `runtime_.endEval();`。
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
- **条件**
  - `nodeSegments[N].ends` 为空时直接发射节点语句，段界非空才生成段函数。既有的前序与尾序在非空时发射。帧定义依据 `fields` 是否为空，分段节点有字段时构造帧并逐段传引用。
  - 段参数总含 `[[maybe_unused]] bool& changed`。局部活动字和动态计数由骨架的有效模式决定，各自开启时传 `activeWord` 或 `f54_count_changed` 引用。帧引用位于末尾。段调用本身按 P-11 分批。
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
- **条件**
  - `perfCounters = !elidePerfCounters || dynamicCounts`。保留时每次进入求值累加 `evalCount`，每轮累加总轮数，零基索引 0、1 分别累加 `round1Count` 和 `round2Count`。初始化在运行时复位后清性能计数。
  - `computeBatchExecCount` 在选中槽清位后、运行正文前加一。写口只有实际改动目标才累加 `touchedWriteCount`；标量状态同时累加 `touchedScalarStateCount`，多叶写一次通知只计一次。
  - 阶段三将兼容字段 `commitBatchExecCount`、`commitEnableWordSkips`、`commitShadowExecCount` 值初始化为零，留作兼容访问。
- **开关与默认** pass `-elide-perf-counters=0`，F54 Python 省略，F54 Make `F54_ELIDE_PERF_COUNTERS` 为空，动态计数的三层默认见 E-22。
- **例子** LogPerfEndpoint `grhsim_LogPerfEndpoint_tu5.cpp` 生成 `perf_.round1Count += round == 0;`、`perf_.round2Count += round == 1;`、`++perf_.totalRoundCount;`。第二轮对应的后两项各加 1。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addPublicApi`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`、`buildSkeleton`。`lib/transform/grhsim-stage3/shape.cpp` · `buildShape`、`Lowering::write`。
- **是否固定与归属** 固定发射。采样点随已定调度动作和计数设置落实。
- **状态** 已实现。

### E-22 · 动态计数插桩与置位统计

- **图结构与生成的 C++** 动态计数为每个节点分配执行和变化计数。Compute 入口增加节点执行数，并以本次执行的 `f54_count_changed` 布尔量累加变化次数。置位经 `countActive(word,mask)` 统计尝试及 0→1 转换，eval 收敛且完成 `runtime_.endEval()` 后调用 `observeDynamicCounts()`。
- **条件**
  - 动态计数启用时为每个节点分配计数，实际执行 Compute 节点时累加执行次数。持久值变化只在 Compute 有槽且写入该值的持久存储时计入，另外计入实际改动的非 NBA 状态写和解码选中槽的变化。
  - 置位前用 `popcount(mask)` 统计尝试，用 `popcount(mask & ~active_[word])` 统计新增位，随后按位或入成员活动字。精确模式返回新增掩码给后向判定，传统模式返回 `void`。动态计数开启时关闭局部活动字。
  - `init()` 在存储初始化后清两数组及两种置位计数。只有 eval 已收敛且正常返回自 `runtime_.endEval()` 时调用观察入口，观察入口另按 E-05 检查路径和周期。
- **开关与默认** pass `-dynamic-counts=0`，F54 Python 默认关闭，F54 Make `F54_DYNAMIC_COUNTS=0`。续轮三层默认见 E-11。生成模型的计数路径、偏移和步长见 E-05。
- **例子** ROB `r50-final-count/model/grhsim_Rob_internal.hpp` 生成 `f54_count_attempts_ += __builtin_popcountll(mask);`、`f54_count_transitions_ += __builtin_popcountll(mask & ~active_[word]);`、`active_[word] |= mask;`。参数掩码 `0b1100` 发布到旧字 `0b0110` 时分别加 2 和 1，活动字变成 `0b1110`。
- **代码位置** `lib/transform/grhsim-stage3/skeleton.cpp` · `addActivity`、`takeComputeBody`、`addPublicApi`、`ActivityPlan::markActive`。`lib/transform/grhsim-stage3/shape.cpp` · `Lowering::publish`、`Lowering::write`、`lowerDecoder`。采样文件见 `lib/emit/grhsim-stage3/writer.cpp` · `renderDynamicCounts`。
- **是否固定与归属** 固定发射。按已有分区和计数设置写入固定仪表操作。
- **状态** 已实现。

### E-23 · 来源标记传递到语句和生成作用域

- **图结构与生成的 C++** Shape 的操作及值来源转换为 `ModelStatement` 的主来源和内部行来源。分批及锥体包装借首个有来源的语句或内部行设置来源。Compute 分派和段调用可使用节点来源，writer 据这些来源发射 `#line`。
- **条件**
  - 来源开启且有 `servedValue` 时，它优先成为合成值来源，直接返回该语句。同时带有的内部 `valueSites` 走不到下面的处理。
  - 其余语句在追踪开启且有主操作或 `provenanceOperations` 时创建操作来源。有主操作时合并附加操作及来源操作，只有来源操作时以首项为主、剩余为辅，标为合成。其他语句使用给定回退来源。
  - 分批和作用域包装优先沿用各语句的主来源，若该语句只有内部标记则取首项。包装的操作来源标为合成。通常保留内部 `valueSites`，`straight` 的嵌套语句按嵌入位置平移行偏移。
  - writer 只在启用来源追踪时为函数签名、两侧花括号及非空正文行发指令。内部行标记从对应行起替换当前来源。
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
- **条件与约束**
  - 仅在函数列表非空时形成函数组。每组最多 `maxTuFunctions` 个函数。第一个函数可以单独超过 512 KiB；已有函数时，加入下一函数会严格超过预算才结束本组。
  - 每函数估算 128 字节加名称及参数串长度，每语句加正文长度和 8 字节。只有 `straight` 再按每个正文换行加 4 字节，来源指令另行生成。
  - writer 入参要求 `maxTuFunctions` 和 `maxTuTableEntries` 均为正，否则在任何文件发射前拒绝；骨架入口及选项解析亦要求正的函数数预算。切分保留函数、调用和调度顺序。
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
- **条件**
  - 发射入口要求函数数与表项数的 TU 上限均为正，且每张表能单独装入 P-07 的表项预算。运行时头、内部头和表头随公开头固定写出，`usesLargeBits` 时再写大位宽头。普通函数正文逐行缩进，保留正文空行。
  - 单文件以二进制先写 `.tmp`，写失败、无法取得长度、计行未读到 EOF 或改名失败时发射失败。计行以 65536 字节块统计换行。C++ 文件数、行数、字节数仅计清单中的头与源。精确续轮与来源追踪分别控制七类发布统计、四个来源字段。
  - F54 驱动在模型目录同级暂存。目标为符号链接、已有非目录、检查点目录或其祖先，或非空且禁覆盖时拒绝。HDLBits 别名仅在请求且目标别名头缺失时补写。发射成功后替换旧模型，发布时新目录改名失败会尝试恢复旧目录。
- **是否固定与归属**　按给定分组和能力标记写产物，归发射。函数、活动表的分组决定见 P-06、P-07。
- **开关与默认**　emit 的 `-output` 必填、`-threads=1`。F54 独立驱动默认 4 线程并发布到 `<output>/model`，Make 对应 `F54_THREADS=4`、`F54_STAGE3_OUTPUT=$(F54_R03_WORK)/design`。香山入口默认 `<阶段产物目录>/model`，允许覆盖，根 Make `XS_GRHSIM_OVERWRITE_CPP=1`。续轮及来源默认见 E-25、E-07。
- **例子**　输入 `fileStem=grhsim_LogPerfEndpoint`、`className=GrhSIM_LogPerfEndpoint`、第 0 组函数。LogPerf r60 的 `grhsim_LogPerfEndpoint_tu0.cpp` 以 `#include "grhsim_LogPerfEndpoint_internal.hpp"` 起始，清单含 `"archive": "libgrhsim_LogPerfEndpoint.a"` 和 `"schema": "f54-stage3-model-v1"`。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `writeModel`、`writeFile`、`indent`、`renderFunctions`、`renderManifest`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `runtimeHeader`、`runtimeSource`、`largeBitsHeader`。仓库根 `scripts/f54/stage3.py` 的 `generate_staged`、`publish_model`、`write_hdlbits_alias`、`generate_from_existing_entry`，以及 `scripts/wolvrix_xs_grhsim.py` 的模型目录与覆盖参数。
- **状态**　已实现。

### E-02 · 公开类和 Impl 的固定接口

- **图结构与生成的 C++**　`publicMembers` 及 `isPublic` 的方法写入公开类。内部头先在全局作用域写出 `declarations`（如 DPI 宿主原型和 Compute 跨段帧声明），再定义嵌套聚合 `Impl`，其中包含模型引用、`privateMembers` 及所有模型函数签名。`Impl` 的签名将以 `::PerfCounters` 结尾的返回类型写为 `PerfCounters`。公开方法沿 `arguments` 顺序转发到 `impl_`，非 `void` 返回转发结果。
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
- **条件** 表头始终生成。至少有一个表组时才有相应的表 TU。每表按给定项数声明和定义，初始化项每行最多 12 个，每项后保留逗号。
- **是否固定与归属**　按已定表内容和 P-07 的组边界发射。
- **开关与默认**　无独立开关。
- **例子**　LogPerf r60 有 894 个值读者偏移量，前四个为 0、1098、1128、2220。`grhsim_LogPerfEndpoint_tables0.cpp` 生成 `constinit const std::size_t grhsim_LogPerfEndpoint_value_readers_offset_data_0[894] = {`，第一行数据以 `0, 1098, 1128, 2220,` 起始。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderTableHeader`、`renderTables`、`writeModel`。
- **状态**　已实现。

### E-05 · 动态计数快照与文件协议

- **图结构与生成的 C++**　计数模型的 API 源生成环境读取、周期观察、快照写入及析构末次快照尝试。文件为本机字节序的 `uint64_t` 序列，先写 7 项头（版本 1、执行数组长度、对齐周期号、eval 总数、轮总数、尝试数、变更数），再完整写执行数组和变更数组。两个数组各自按超节点 ID 排序。
- **条件**
  - 仅计数模型生成快照方法。环境数字须完整解析为无符号十进制数，失败用缺省值。有效步长至少为 1。仅当路径非空、`evalCount >= offset` 且 `(evalCount - offset) % stride == 0` 时尝试保存。
  - 成功收敛后按周期 `(evalCount - offset) / stride` 观察。周期 0、8000、24000 写各自后缀，周期 1 或可被 250 整除时另写 `.latest.bin`。析构尝试 `.latest.bin`，也要通过路径和对齐检查。
  - 以二进制打开 `.tmp`，三段都完整写入且关闭成功才重命名。已打开的临时文件在写、关闭或重命名失败后尝试清除。打开失败、写入失败或准备过程抛异常时诊断。
- **是否固定与归属**　按启用的计数模式发射固定文件协议，归发射。
- **开关与默认**　直接 pass `-dynamic-counts=0`，F54 驱动默认关闭，Make `F54_DYNAMIC_COUNTS=0`。运行时 `WOLVRIX_F54_COUNTS_PATH` 默认空，`WOLVRIX_F54_COUNTS_EVAL_OFFSET=0`，`WOLVRIX_F54_COUNTS_EVALS_PER_CYCLE=1`。
- **例子**　路径 `run/counts`、offset=98、stride=2、evalCount=16098 得周期 8000。ROB r53 counts 的 API 源生成 `if (cycles == 8000) saveDynamicCounts(".8000.bin");` 和 `if (cycles == 1 || cycles % 250 == 0) saveDynamicCounts(".latest.bin");`，两条均执行。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderDynamicCounts`、`renderApi`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `addActivity`、`addPublicApi`。
- **状态**　已实现。

### E-06 · 计数节点元数据

- **图结构与产物**　按从 0 起的超节点 ID 逐行写 `dynamic-count-nodes.tsv`，含类别、成员数、按名称排序的操作类型计数、说明样本、按成员顺序排列的图操作序号。序号按 `graph.operations()` 的顺序从 1 起，与节点 ID 及 Compute 槽区别开。
- **条件**
  - 阶段三计划须已校验且有骨架，emit 和骨架的计数设置必须一致。计数开启时，在模型文件之前写节点表。节点表流写入失败会报错。
  - 第一轮样本取状态声明有效的读写或调用。调用优先用 `name` 属性，缺属性时用操作显示名。第二轮取有符号的结果与操作，第三轮按成员补齐。将制表、换行和回车换为空格后去重，至多 3 项。
- **是否固定与归属**　按既定成员记录计数元数据，归发射。
- **开关与默认**　直接 pass `-dynamic-counts=0`，F54 驱动默认关闭，Make `F54_DYNAMIC_COUNTS=0`。
- **例子**　ROB r53 counts 的节点 2 仅含 `grh.eq`，成员 `tmp_op_1177` 的图操作序号为 545。文件行是 `2    combinational    1    grh.eq=1    grh.eq tmp_op_1177    545`（字段用制表符）。
- **代码位置**　`lib/transform/grhsim-stage3/passes.cpp` 的 `writeDynamicCountMetadata`、`StagePass::run`。
- **状态**　已实现。

### E-07 · 来源位置和分派旁表

- **图结构与生成的 C++**　函数入口 `entryOrigin` 标记签名和两侧花括号，语句来源标记每个非空文本行，直排嵌套语句以 `sites` 的行偏移切换来源，写成 `#line ID "f54_provenance.fir"`。每次标记的 `.sites.bin` 记录虚拟行、下一行的物理行、节点 ID 加 1（缺省为 0），为 3 个小端 32 位整数，共 12 字节。
- **条件**
  - 只给函数 TU 标注来源。函数签名和两侧花括号以入口来源标注，正文非空行标注当前位置来源。遇 `sites` 的对应行偏移即更新该来源，空行只推进物理行号。
  - 虚拟行自 1 起，每函数预留 3 行加各语句的 `1 + 换行数`。各组后按 Compute 槽发射 `compute_word_<slot/64>`、节点 ID 和虚拟行。首个未预留编号加 Compute 槽数须 `<= INT32_MAX`，ID 转换另要求 `<= UINT32_MAX`。
  - 同组按来源集、用途和合成标记去重，Call 和 Dispatch 额外区分节点。`.sites.bin` 保留每次实际标注的位置，`.lines.tsv` 保留每个 ID 的首次物理行，合成分派旁表行以 0 表示无 C++ 物理行。
- **是否固定与归属**　将已有函数和语句来源映射到虚拟行，归发射。
- **开关与默认**　直接 pass 和 F54 驱动读取环境 `F54_PROVENANCE`，精确值 `1` 开，未设置时关。LogPerf Make 包装通过 `LOGPERF_PROVENANCE` 默认传 1。
- **例子**　LogPerf r60 的 `grhsim_LogPerfEndpoint_tu0.cpp` 开头为函数 `initialize_storage_batch_0_0()` 及其语句 `f54_state_0.fill({});` 分别生成 `#line 1 "f54_provenance.fir"` 和 `#line 2 "f54_provenance.fir"`，`0.lines.tsv` 把虚拟行 1 的首次出现记在 C++ 第 4 行。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderFunctions`、`ProvenanceWriter::mark`、`ProvenanceWriter::lineId`、`ProvenanceWriter::writeDispatch`、`provenanceId`、`nodeId`、`writeSite`、`writeProvenanceFile`、`writeModel`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildSkeleton`。
- **状态**　已实现。

### E-08 · 来源集合及用途编码

- **图结构与动作** 来源显式带供值时查供值，否则带原操作时查原操作。两字段均缺时查节点，无节点则用空集。只有供值或原操作分支合入额外操作来源，累加截断数并按文件、行、实例、模块、Scala 位置排序去重。各 TU 按首次出现分配局部字典，再按 TU 顺序合为从 1 起的全局编号。
- **条件**
  - 函数正文行同时含 `case `、`: compute_node_` 并以 `); break;` 结尾时直接标 `dispatch`。其他行经用途分类，纯空格和制表行归 `other`。
  - 分类依次检查活动特例及更新、调用、边界、输入和特定分派、持久装载，再处理写口守卫／写入／数组、其他调用与数组、读取、边界、调度、普通运算和其他。就分类入参而言，非空且非合成的来源提供原操作标记。
  - 找不到来源所属图时报错。输出合成位为传入合成标记与来源集合标记的逻辑或，空来源指针记合成。字典含截断数和有序来源 ID，转义反斜杠、制表、换行与回车，格式标记为 `f54-compact-v1`。
- **是否固定与归属**　按固定的调试映射发射来源字典与用途。
- **开关与默认**　同 E-07 的 `F54_PROVENANCE`。
- **例子**　LogPerf r60 `grhsim_LogPerfEndpoint_tu0.cpp` 的 `f54_state_0[0] = static_cast<std::uint64_t>(0x0ULL);` 对应 `provenance/0.lines.tsv` 中虚拟行 3 的 `operation`、来源集 1。该集的来源 1 为 LogPerfEndpoint FIRRTL 第 13212 行。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `ProvenanceWriter::lookup`、`ProvenanceWriter::intern`、`linePurpose`、`purposeName`、`writeDictionaries`、`Dictionary::intern`、`writeField`、`renderFunctions`、`writeModel`。
- **状态**　已实现。

### E-09 · 生成 Makefile 与可选 PCH

- **图结构与产物**　沿模型文件清单写源、头、从源派生的对象文件列表及构建规则，默认目标 `all` 构建静态库，`clean` 清除归档、对象、PCH 和相应临时文件。归档及 PCH 先写 `.tmp` 再替换。普通对象依赖各声明头，复用 PCH 的对象依赖内部头对应的 PCH。
- **条件**
  - 生成 Makefile 的 `F54_MODEL_PCH` 精确等于 `1` 时，函数 TU 和 API 对象通过对应 PCH 构建。PCH 依赖内部头、清单中的各头和 Makefile。普通模式的对象规则依赖清单头，归档规则依赖对象和 Makefile。
  - 仅当 `CXX` 为 make 内建默认或未定义时赋 `clang++`。`CXXFLAGS`、`AR` 以 `?=` 提供缺省值，`CPPFLAGS` 直接引用。香山包装在 `F54_MODEL_PCH=1` 且 `F54_XS_PCH_OVERLAY` 非空时附加覆盖文件。在 `F54_MODEL_PCH=1` 且覆盖路径为空时，`build_f54_xs_emu` 要求生成的 Makefile 包含 `F54_MODEL_PCH`。
  - 独立驱动仅在 `--generate-only` 关闭时调用编译目标，并传入指定的 `CXX`、`CXXFLAGS` 和编译并行度。
- **是否固定与归属**　按给定文件和使用者的构建选项发射宿主构建规则，归发射。
- **开关与默认**　生成 Makefile 未设置 `F54_MODEL_PCH`（实际关），香山 F54 构建包装默认 1。生成文件 `CXXFLAGS=-std=c++20 -O1 -Wno-psabi`、`AR?=ar`。F54 独立脚本及 Stage 3 Make 包装默认传 `clang++` 和 `-std=c++20 -O2 -Wno-psabi`。独立 `--generate-only` 默认关，Make `F54_STAGE3_COMPILE=1`，传 0 时打开 `--generate-only`。
- **例子**　LogPerf r60 的 `Makefile` 写出 `PCH := $(INTERNAL_HEADER).pch` 和 `PCH_OBJECTS := $(filter $(MODEL_STEM)_tu%.o $(MODEL_STEM)_api.o,$(OBJECTS))`。内部头为 `grhsim_LogPerfEndpoint_internal.hpp`，当 `F54_MODEL_PCH=1` 时只有 API 和函数组对象获 PCH 依赖。
- **代码位置**　`lib/emit/grhsim-stage3/writer.cpp` 的 `renderMakefile`、`writeModel`。仓库根 `scripts/f54/stage3.py` 的 `compile_command`、`compile_model`、`run_case`、`main`，`scripts/f54/stage3.mk` 和 `scripts/f54/xiangshan-build.mk`。
- **状态**　已实现。

### E-10 · 系统文件描述符分配与输出路由

- **图结构与生成的 C++**　`$fopen(path[, mode])` 调用 `Runtime::open`。省略 mode 时尝试按 `"w"` 打开，以最小空闲单比特值 `4, 8, …, 0x40000000` 作描述符。指定 mode 时从 `0x80000003` 找到最小空闲编号。两者在打开失败或编号用尽时返回 0。
- **条件**
  - 省略 mode 时从低位单比特序列选择第一个空闲描述符，只尝试打开一次。指定 mode 时在 `0x80000003` 至 `UINT32_MAX` 中选择第一个空闲编号。打开失败或编号用尽返回 0。
  - 文件输出或 `fclose` 须有首参，且为能解析成 `uint32_t` 的 Bits。高位为 1 时按完整描述符匹配，仍认 `0x80000001` 和 `0x80000002` 为标准流。高位为 0 时，掩码 `0x1` 和 `0x2` 分别选标准输出和标准错误，其他置位选与之相交的低位文件描述符。
  - 显式关闭移除匹配文件项并检查关闭结果，文件输出检查短写。终止、复位和析构遍历关闭全部已打开的文件。运行时另有 `fflush` 分支，阶段三发射的支持名清单未列入它。
- **是否固定与归属**　按系统函数签名和运行时描述符解释规则发射。
- **开关与默认**　无独立开关。
- **例子**　无文件占用且 `path` 打开成功，`$fopen(path)` 返回 4，将 `1 | 4` 交给 `$fwrite` 同时写标准输出和该文件。LogPerf r60 的运行时源生成 `for (std::uint32_t descriptor = 4; descriptor < singleFile; descriptor <<= 1) {`，输出时按 `if (selected && std::fwrite(text.data(), 1, text.size(), file) != text.size())` 检查短写。
- **代码位置**　`lib/transform/grhsim-stage3/shape.cpp` 的 `Lowering::systemFunction`、`Lowering::systemTask`，`lib/emit/grhsim-stage3/runtime_text.hpp` 的 `asDescriptor`、`Runtime::open`、`Runtime::taskArguments`、`Runtime::write`、`Runtime::close`、`Runtime::closeFiles`、`Runtime::reset`、`Runtime::~Runtime`。
- **状态**　已实现。

## `grhsim-stage3-verify` · 校验

### E-90 · 会话输入、计划版本与检查点

- **图结构与动作**　阶段三要求图具有阶段一导入标记与 `grhsim.model=event-staged`。Local 或 Shape 在当前会话优先取得与图匹配且已验证的阶段二会话调度，以它建立新计划并移除该缓存。无这类会话调度时复用已有的有效阶段三计划，否则从图元数据读调度并建计划。Local 或 Shape 重新运行时丢弃旧 Shape、骨架和已验证标记。Verify 汇总阶段二调度、可选 LocalPlan 和当次 Shape 的诊断。
- **条件**
  - 显式 `-top` 必须能查到图。缺省顺序见下方。选定图须有布尔真导入标记及 `grhsim.model=event-staged`。
  - Local 和 Shape 均须在会话中运行。计划绑定 Design 实例、GraphId 和设计 revision。新取得匹配且已验证的阶段二缓存时重建计划，即使当前已有阶段三计划。只有无可用缓存且无有效计划时才从图元数据读调度。Local 或 Shape 重跑时先使旧形态、骨架和验证标记失效。
  - Verify 须有当前 Shape，开始时清已验证标记及旧骨架。有 LocalPlan 才重验局部计划。任一校验失败直接返回。检查点路径非空时，若缺阶段二检查点元数据先写调度，随后写检查点，成功后同步 revision。
  - Model、Skeleton 和 emit 须有已验证计划。Skeleton 取走 Shape 后按正数上限及一致的动态计数、有效活动字寄存器和有效性能计数选项建骨架。emit 须已有该骨架且动态计数一致。
  - F54 驱动可从阶段二检查点重放。Verify 后的来源覆盖检查仅在来源追踪启用时运行。香山检查点复制和往返核对由各自入口选项控制。
- **是否固定与归属**　按固定的输入、失效和验收协议消费现有结构，归发射。
- **开关与默认**　pass 的 `-top` 缺省时依序尝试单图 kernel、唯一设计顶层、唯一工作图，否则报错。`-threads=1`，`-checkpoint` 缺省为空。F54 驱动默认 4 线程并写 `stage3.json`，`--from-stage2`、`--no-checkpoints` 缺省关。Make 默认 `F54_THREADS=4`、`F54_STAGE3_FROM_STAGE2=0`、`F54_STAGE3_CHECKPOINTS=1`。香山入口默认写检查点，staged 往返校验默认关，专用香山与 ROB 生成目标显式关闭检查点。
- **例子**　`-top=Rob`、当前 revision 的 Shape 已构建，Verify 全部通过且提供 `-checkpoint=stage3.json`，导出的 `stage3.json` 含阶段二调度。当前会话没有适用计划时 Verify 报 `Run grhsim-stage3-shape on the current checkpoint in this session first`。香山启用往返时另在新会话重放 Local、Shape、Verify，逐字节比较新旧检查点。F54 驱动在来源追踪开且 Verify 报告有来源缺失时停止发射。
- **代码位置**　`lib/transform/grhsim-stage3/passes.cpp` 的 `StagePass::run`、`StagePass::selectGraph`、`applyOption`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `buildSkeleton`。仓库根 `scripts/f54/stage3.py` 的 `run_stage3`、`generate_staged`、`generate_from_existing_entry`，`scripts/wolvrix_xs_grhsim.py` 的 `run_event_staged`。
- **状态**　已实现。

### E-91 · 校验局部计划与语句覆盖

- **图结构与动作**　按原图、冻结分区和快照选项重新导出可选 LocalPlan，比较各超节点计划、总统计及三类节点统计。按既定成员比对 Compute、Event、Output、各状态 NBA 和固定点体的语句来源。Compute 的省略成员仅在有局部计划且节点属非解码族时从预期集合剔除，合并语句通过 `additionalOperations` 继续消费成员。
- **条件**
  - Compute 语句、门、分段、分派项数和活动表标志等向量，以及可选 LocalPlan 的节点数，均须与调度节点数一致。NBA 行数须与状态数一致。上述尺寸错误直接结束 Shape 校验。边界值另校验数量与顺序，类名和文件名须非空。
  - Compute 门文本非空，且要求仅在节点无事件门时为 `true`。分段首端点大于 0、严格递增、末端等于语句数。没有段端点时帧字段须为空。
  - 语句正文须非空。有主操作且与最近已消费操作不同时，按预期顺序消费。随后逐个消费 `additionalOperations`。无操作标记的骨架语句保留此前已消费位置。消费意外操作或成员缺失都报错。普通 Compute 节点只有局部计划记录省略时才过滤原成员，解码族仍校验完整成员。
  - 固定点名称须非空且唯一，诊断须非空，`bodyGraph` 须能解析。各操作的固定点实例数须与 Compute、Event、Output 中该操作出现次数一致。
- **是否固定与归属**　固定验收既定成员、顺序和语句覆盖，归发射（F54 约束三、七）。
- **开关与默认**　直接 pass `-threads=1`，F54 驱动及 Make 默认 4。局部校验使用快照里的开关值。
- **例子** Compute 节点的预期操作依次是 `a=add(x,y)`、`b=bitXor(a,mask)`，两者均保留。三条非空形态语句的主操作依次为 `a,a,b`，通过这一节的覆盖检查。第一条改成标记 `b` 会报 `Compute node … expected shape for …`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkStatements`、`verifyShape`，`lib/transform/grhsim-stage3/local.cpp` 的 `verifyLocalPlan`、`NodePlanner::run`，`lib/transform/grhsim-stage3/passes.cpp` 的 `StagePass::run`。
- **状态**　已实现。

### E-92 · 校验精确续轮的活动掩码

- **图结构与动作**　按 Compute 顺序从图上重新计算边界值及状态活动掩码。核对每节点唯一的 Compute 槽、边界和状态行数量、值回退索引范围、状态字区间与事件重采样标记。
- **条件**
  - Shape 须启用精确续轮。Compute 每个节点恰一槽，且活动槽映射、边界行数、状态行数须与调度一致。值回退索引和状态字半开区间须在对应数组的有效范围内。
  - 每字 64 位。边界值排除无 Compute owner、同一生产节点、非锁存事件操作的操作数 0，以及延迟显示从操作数 2 起的用途。值行须有 `readsProducer=false`，其内联或回退掩码须与重算结果逐字一致。
  - 值的 Event 重采样要求无可观察事件脉冲、存在生产者、该边界供 Event 且值的定义不在 Event 锥内。状态的重采样取决于 Event 锥是否读取该状态。
  - 状态按字号比较重算的读者掩码和写者掩码，再对每个写者重新比较发布时的目标掩码。读者与其他写者均保留，发布者兼读者时保留自身位。向后掩码包括槽号小于或等于发布槽的目标，无发布槽的值行向后掩码为 0。
- **是否固定与归属**　固定校验既定分区的活动位和续轮语义，归发射（F54 P2）。
- **开关与默认**　Shape 的 `-round-continuation=legacy`，F54 驱动省略时沿用，Make `F54_ROUND_CONTINUATION` 空。直接校验 pass `-threads=1`，F54 驱动及 Make 默认 4。
- **例子**　值 `v=x+y` 的发布槽为 10，槽 1、70 中的普通 Compute 运算均消费 `v`。字 0 的目标、向后掩码为 `0x2, 0x2`，字 1 为 `0x40, 0`。漏字 1 则报 `Incorrect forward/backward activity for v`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkActivity`、`verifyShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::valueMasks`、`ActivityPlan::stateMasks`、`ActivityPlan::stateMask`。
- **状态**　已实现。

### E-93 · 校验解码结果槽和活动表

- **图结构与动作**　逐族核对数量、节点归属、输入和结果池名称、行数，再按结果边界值检查活动字及事件重采样标志。将各族结果范围按池分组，核对同池各范围无重叠。
- **条件**
  - 形态族数须与调度一致，空族列表无后续检查。每族节点必须有效且归属该族。输入和结果池名称非空，布局行数同调度。节点形态语句和分派项均恰好 1。使用活动表标志须与本族活动字数组是否非空一致。
  - 第 `i` 行结果槽须为 `resultBase + i`。行活动字区间从上一行末端起，首行从 0 起。末端可以相同，不能减小或超数组长度，最后须覆盖全部活动字。
  - 每行须与对应结果边界的活动字及重采样标志一致。无结果边界时要求空活动字和关闭重采样。同池结果半开区间可首尾相接。
- **是否固定与归属**　核对已定的解码布局，归发射（F54 P2、约束七）。
- **开关与默认**　无阶段三独立开关。
- **例子** 两个有效解码族分别以 8 位无符号 `x`、`y` 比较常量 0 至 7，均有八行且每族已有一条形态语句和一个分派项。各结果均无边界，活动字区间为空且重采样关闭。给同一结果池的第一族基址 8、第二族基址 16 时，两个区间首尾相接。第二族基址及相应行槽整体移至 15 起时，报 `Decoder result slots overlap in …`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkDecoders`、`verifyShape`，`lib/transform/grhsim-stage3/skeleton.cpp` 的 `ActivityPlan::valueMasks`。
- **状态**　已实现。

### E-94 · 校验输出来源与直写绑定

- **图结构与动作**　传统输出核对 Output 锥语句，并要求活动驱动的绑定及延迟发布标志为空。活动驱动路径的 Output 锥及其作用域边界必须为空，只有开启延迟发布且存在输出绑定时才有收敛后的发布语句。
- **条件**
  - 传统模式要求活动驱动绑定为空、延迟发布关闭。活动驱动模式要求 Output 锥语句与分块端点均为空。仅当延迟发布开启且存在绑定时，才要求 `afterOutput` 非空，其余情况要求为空。
  - 绑定总数等于普通输出数加双向端口数的两倍。普通输出在先，随后每个双向端口依次为其 `_out`、`_oe`。绑定值须与端口匹配，成员名以 `model_.` 开头、后缀非空且全表唯一。
  - Compute 来源要求定义归 Compute，且该值为有生产者的输出边界。Event 来源要求定义归 Event。输入直通仅接受无定义的图输入或双向输入值。只有关闭延迟发布时才允许直写，每值至多一个直写绑定。
- **是否固定与归属**　固定校验既定的输出源和绑定，归发射。
- **开关与默认**　活动驱动输出取自阶段二调度，直接 cones 为 0，F54 驱动省略时用 1，Make `F54_ACTIVITY_DRIVEN_OUTPUTS` 空。
- **例子** 活动驱动模式中，Compute 操作 `x=bitXor(a,b)` 产生有生产者的输出边界 `x`。输出 `out` 和 `out2` 均绑定 `x`，两个成员名不同，且延迟发布关闭。`model_.out` 已选择直写时，若也将 `model_.out2` 标为直写，报 `Invalid activity-driven binding for output port out2`。
- **代码位置**　`lib/transform/grhsim-stage3/verify.cpp` 的 `checkOutputPorts`、`verifyShape`。
- **状态**　已实现。

## `grhsim-stage3-model` · 阶段三旧模型

### E-95 · 现行阶段三静态语句成本记录

- **图结构与产物**　`f54-m3-r37-v1` 用 LocalPlan 的前后静态成本分别除以原 Compute 成员数，成员数为 0 时返回 0。日志报告 `I_op=before -> after`。可选 JSON 保留两个比率、成本和逐节点成员数及成本，局部改写总量和组合／写／调用三类统计，以及 Shape 改写统计。分派、独立 Event／Output／NBA 和固定点内部迭代均不计。
- **条件**
  - 当前会话计划已通过 Verify 才估算。无 LocalPlan 时关闭九项局部选项重建。原 Compute 成员总数为 0 时比率返回 0。
  - 设置 `model-output` 才写 JSON。若当前 Shape 已被 Skeleton 消费，Shape 统计取空值。F54 完整驱动在 Skeleton 前写 `model.json`，来源追踪启用时另附各 pass 的来源覆盖字段。
- **估算常数**
  - 每成员成本从 1 起。首结果为宽小于 64 位的原生标量，且是基线或 `expressionWidth < 0` 时加 1。按每个已发布结果加 3。
  - 有局部投影表达式时，mux 加 2，每个低位偏移非零的片段加 1。无该表达式且无替代值时按原运算计费。普通 mux、带反相的布尔选择、除余、动态移位和动态切片加 2。其他布尔选择加 1，直接取条件加 0。静态切片起点非零加 1，拼接和数组构造每个操作数加 2。
  - 基线按原操作数计持久装载，改写后按实际使用的操作数计，每个加 1。改写后跳过已省略成员，再从合计扣除省掉的装载和条件检查，最低为 0。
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
| `F54_XS_PCH_OVERLAY` | 香山构建包装 | 空 | PCH 开启时，非空路径指向附加的 PCH 构建 Makefile，E-09 |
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
