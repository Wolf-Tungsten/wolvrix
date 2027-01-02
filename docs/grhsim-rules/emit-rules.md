# GRHSIM-event 发射规则

字级运算使用精确位宽的无符号整数。计数内建只在非零输入求前导或尾随零。互斥选择对常量行发射只读表，对连续存储单元按置位下标访问，其他情况逐项掩码。表查找前先检查零选择。翻译单元按骨架的 `-max-tu-bytes` 和函数数上限分组。
发射把分图定下的计划映射为 C++ 模型和辅助文件。编号按生成文件结构排列。调度约束见[调度模型](scheduling-model.md)，形态和分组见[分图表](partition-rules.md)，线程路线见[规则适用范围](README.md#规则适用范围)，旧编号见[规则编号对照](rule-id-map.md)。本表 25 条，校验另列。

| 编号 | 名称 | 一句话 |
| --- | --- | --- |
| E-01 | 模型名称与公开接口 | 将净化后的名称、端口、公开方法和兼容入口写为宿主 C++ 接口。 |
| E-02 | 宿主类型与模型存储 | 按类型和已定存储布局声明值与状态，分配并构造 Impl。 |
| E-03 | 活动表声明与定义 | 在表头和各组源文件中按既定顺序声明、定义活动表。 |
| E-04 | 系统文件描述符分配与路由 | 按系统文件函数和任务的描述符语义打开、路由和关闭文件。 |
| E-05 | 求值入口与轮相序 | 在轮前采样输入，按 Event、Compute、NBA 迭代。事件模式按需采样 Event，收敛后发布输出并运行效果。 |
| E-06 | 阶段分批、作用域与超节点分段 | 按给定作用域、函数预算和段界生成批函数及段函数，共享跨段帧。 |
| E-07 | 固定点体与迭代入口 | 发射固定点子图的输入、迭代及收敛后的结果发布。 |
| E-08 | Compute 活动字分派 | 按槽和活动字筛选可执行节点。事件模式按本轮 `has_event` 计算边沿槽资格。 |
| E-09 | 运行时计数与快照 | 在固定求值点、状态变更和位发布点计数，写出运行时快照及节点表。 |
| E-10 | 标量字面量与运算 | 按类型、符号和工作宽度映射标量字面量、算术、关系、逻辑及归约。 |
| E-11 | 位段提取和组装 | 把移位、切片、拼接和重复转为位段移动或投影。 |
| E-12 | 局部选择、替换和缓存 | 按 LocalPlan 发射值替换、选择变体和作用域缓存。 |
| E-13 | 扁平数组读取、构造和组合更新 | 把形状和下标映射为扁平叶访问、构造或副本更新。 |
| E-14 | 边沿脉冲与事件门 | 采样边沿脉冲，根据检测器的脉冲值生成超节点事件表达式。 |
| E-15 | 系统函数的值和求值内采样 | 发射系统函数结果，并按求值轮复用有副作用的采样。 |
| E-16 | 系统任务的调用时机与输出 | 在使能及过程条件下调用系统任务，即时或在收敛后读取参数。 |
| E-17 | DPI 导入、传参与结果发布 | 按宿主 ABI 传递 DPI 标量与压缩向量并发布结果。 |
| E-18 | 守卫写入与状态判变 | 按使能、掩码、地址及布局写标量或数组，聚合实际变更。 |
| E-19 | 变化发布、活动通知与续轮 | 对改值的值或状态发通知。事件模式分别归约 `again` 和 `need_event`，带边沿调用实际执行后留自身活动位。 |
| E-20 | 剥离写的 NBA 阶段 | 按既定顺序运行各状态的剥离写。事件模式只在本轮有边沿命中时检查带边沿写，锁存写每轮检查。 |
| E-21 | 初始化与状态导出 | 复位模型并应用有序初值，处理文件初始化及状态导出。 |
| E-22 | 端口采样与公开输出发布 | 归一化公开输入，并按既定绑定直接写、镜像或延迟发布输出。 |
| E-23 | 模型文件、清单与发射统计 | 写出模型文件及生成期统计，发布完整模型目录。 |
| E-24 | FIRRTL 来源、虚拟行与旁表 | 给生成语句写来源标记及作为调试索引的旁表。 |
| E-25 | 模型 Makefile 与预编译头 | 为模型对象和归档发 Makefile，并支持内部头的可选 PCH。 |

## Pass 清单

| Pass 或固定发射调用 | 所在文件及职责 | 规则 |
| --- | --- | --- |
| `grhsim-partition-local` | `lib/transform/grhsim-partition/local.cpp` 构造发射消费的局部计划 | E-12、E-13、E-18、校验清单 |
| `grhsim-partition-shape` 调用固定映射 | `lib/transform/grhsim-emit/shape.cpp`、`shape-internal.hpp` 按已定类型、存储、守卫和操作形态构造语句 | E-01、E-02、E-04、E-07、E-09～E-22、E-23 的发布计数 |
| `grhsim-partition-verify-plan` | `lib/transform/grhsim-partition/verify-plan.cpp`、`passes.cpp` 校验调度、局部计划和形态，按需写检查点 | 校验清单 |
| `grhsim-stats`（`-part=emit`） | `lib/transform/grhsim-emit/passes.cpp` 统计 Compute 成员和发射改写 | E-23 |
| `grhsim-partition-skeleton` 调用固定骨架 | `lib/transform/grhsim-emit/skeleton.cpp` 构造公开 API、求值阶段、活动表和固定点入口 | E-01、E-03、E-05～E-09、E-14、E-19～E-22、E-24 |
| `grhsim-emit` | `lib/emit/grhsim-emit/writer.cpp`、`runtime_text.hpp` 和 `lib/transform/grhsim-emit/passes.cpp` 按骨架写模型、Makefile、清单和辅助数据 | E-01～E-04、E-09、E-23～E-25 |

## 模型头文件和声明

### E-01 模型名称与公开接口

- **做什么** 将已定的模型名、端口、公开成员和函数签名发射为宿主 C++ 接口。公开函数按 `arguments` 顺序转发到 `impl_`，有返回值时返回转发结果。
- **何时适用** 生成模型类时。图名和端口名逐字节保留 `std::isalnum` 认定的字符及下划线，其余换成下划线，空名或以数字开头时加 `n_`。图名净化后分别加 `GrhSIM_` 和 `grhsim_` 作为类名和文件词干。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 普通端口与双向端口 | 输入、输出端口成为公开成员。双向端口先拆成 `_in`、`_out`、`_oe`，清理后与其他端口共用同一名称集合，净化后冲突会报错。每个成员在声明时及 `initialize_storage()` 中值初始化 |
  | 公开复位输入 | 按该输入在图上的逻辑类型进行常规输入采样，复位生效由图上的事件门、写使能和写数据决定 |
  | 公开头与内部头 | 公开类写入 `publicMembers` 和标为 `isPublic` 的方法，并持有 `std::unique_ptr<Impl>`。内部头先在全局作用域写 `declarations`（例如 DPI 宿主原型、Compute 跨段帧声明），再定义含模型引用、`privateMembers` 及全部函数签名的嵌套聚合 `Impl`。在 `Impl` 的声明中，返回类型名以 `::PerfCounters` 结尾时缩为 `PerfCounters` |
  | 构造、析构及兼容方法 | 声明构造和析构，删除复制构造与赋值。关闭动态计数时析构默认生成，开启时见 E-09。`set_runtime_profile_enabled(true)` 抛 `std::logic_error`，传假直接返回。`dump_runtime_profile() const` 为空。 |
  | 波形接口 | `configure_waveform(enabled)` 转发 `enabled, nullptr`。默认构建对启用请求抛 `std::logic_error`，`waveform_enabled() const` 返回假。生成时启用 FST 后，`configure_waveform(true, path)` 打开文件并绑定信号，空指针路径取 `wave.fst`。`waveform_enabled()` 表示当前是否打开。`configure_waveform(false)`、重新打开和析构均关闭旧文件。 |
  | FST 采样 | 宿主在需要的求值边界调用 `dump_waveform(std::uint64_t time)`，时间单位为 1 ns，同一文件内时间戳单调不减。打开后的第一次采样写全量值，此后只写有变化的值。文件关闭时调用直接返回。值变化块使用 FastLZ 压缩；香山 LightSSS 长回放中，LZ4 写出的文件能读取控制信号，但全信号解码失败。 |
  | 内部波形描述表 | 生成器按路径顺序写变长无符号整数（每字节低 7 位为数据，高位为继续标志，低位组在前）。记录 0 退出作用域，1 后接各自以零结尾的实例名和模块类型，≥2 则减 2 得池号，后接槽号、叶位宽、绑定号与零结尾的叶名。绑定号低两位为 FST 方向（0 内部、1 输入、2 输出），右移两位后为别名号，0 新建句柄，否则引用此前从 1 编号的声明。例：`2,3,8,1,"data\\0"` 在池 0 槽 3 声明 8 位输入 data。每次打开波形时顺序解码；调度边按生产块、池、槽、消费块编码，在首次准备调度时解码。采样热路径不解码。 |
  | 重建并行性 | 先串行确定共享槽、块内临时变量和依赖顺序。至少 16384 个表达式槽位时按 `-threads` 并行生成各自的代码，合并后顺序构造调度；不改变运行期块顺序。 |
  | 内部波形重建 | 独立观察器按依赖顺序执行重建块。每次打开文件后的首帧全量重建。后续采样仅在块的全部外部操作数和读取的持久状态逐字节相同时复用结果。动态索引需比较整个源数组及外部索引依赖。端口刷新、拆分状态拷贝、依赖无法完整比较或比较成本过高的块继续执行。缓存仅属于观察器，不改变模型调度与覆盖率采样。 |
  | 模型快照 | 生成时启用后提供 `save_snapshot(write) const` 和 `load_snapshot(read)`，两个参数类型均为 `const std::function<void(void*, std::size_t)>&`。宿主负责按回调顺序完整写出或读入指定字节数，写出时只读缓冲区，短读写须抛异常。状态范围和校验见 E-21。 |
  | `-backdoor=1` | 生成 `BackdoorStatus` 和按 `uint32_t state_id` 访问的六个方法。读写 `logic` 用 `uint64_t` 字数组的 span，读写 `real` 用 `double`，`string` 读入调用方字符串，写入时复制 `string_view`。仅在 `eval()` 正常返回后开放，进入下一次 `init()` 或 `eval()` 时关闭。 |
  | `-gen-collect-evolution-db=DIR` | 由 GRHSIM 采集模式传入生成期元数据目录，依赖状态轨迹采集器。元数据嵌入模型。运行时默认从首次 eval 连续记录，在可执行文件旁发布单个 SQLite 画像切片。可用 plusargs 调整区间、窗口、步长与输出位置。支持任务计时的层级模型同步采集。 |
  | 活动驱动输出 | 内部头增加 `<bit>` |
  | 动态计数 | 内部头增加 `<string>`，API 源增加 `<charconv>`、`<cstdlib>` |
- **参数** 在生成模型时分别传入 pass 参数 `-gen-waveform=1`、`-gen-snapshot=1`。两项默认关闭，可单独启用或同时启用。`eval()` 内不插入波形和快照调用。启用波形时，模型编译需包含 `external/libfst/src`，宿主链接 `wolvrix-libfst` 和 zlib。模型快照与状态采样模式互斥。头文件的类型能力、动态计数和活动输出开关分别见 E-02、E-09、E-22。
- **例子** `LogPerfEndpoint` 的一位无符号复位输入 `reset` 和公开方法 `eval()` → `class GrhSIM_LogPerfEndpoint` 中声明 `bool reset{};`，API 源以 `impl_->eval();` 实现公开方法。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `nameModel`、`identifier`、`addPublicPort`、`inputCode`、`Lowering::write`；`lib/transform/grhsim-emit/skeleton.cpp` · `makeSkeleton`、`addPublicApi`；`lib/emit/grhsim-emit/writer.cpp` · `writeSignature`、`renderHeader`、`renderInternal`、`renderApi`、`renderFunctions`。
- **相关代码** `lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`；`lib/emit/grhsim-emit/waveform_runtime_text.hpp` · `Waveform`；`lib/emit/grhsim-emit/writer.cpp` · `renderSnapshot`、`snapshotIdentity`。

同时启用两项时，宿主可以在时钟高电平求值后记录一个采样点，将模型写到二进制流中，再从起点读回复现。恢复后继续推进时钟，保留已恢复的边沿历史。

```cpp
GrhSIM_SnapshotTop model;
model.init();
model.configure_waveform(true, "edge.fst");
model.eval();
model.clock = true;
model.eval();
model.dump_waveform(10);
model.configure_waveform(false);

std::stringstream image(std::ios::in | std::ios::out | std::ios::binary);
image.exceptions(std::ios::badbit | std::ios::failbit);
model.save_snapshot([&](void* data, std::size_t n) {
    image.write(static_cast<const char*>(data), n);
});
image.seekg(0);
GrhSIM_SnapshotTop resumed;
resumed.init();
resumed.load_snapshot([&](void* data, std::size_t n) {
    image.read(static_cast<char*>(data), n);
});
resumed.clock = false;
resumed.eval();
```

### E-02 宿主类型与模型存储

- **做什么** 按逻辑类型、叶宽和既定槽形态声明 C++ 成员与局部值，并发射模型存储的分配和初始化骨架。
- **何时适用** P-16 已定元素表示，P-15 已定输入、边界及其他值的存储去向。根图和实际发射的固定点体中的 Logic 值，以及调度中的 Logic 状态均须为二态，固定点体须存在。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 内部 Logic 叶宽 1～64 位 | 取能容纳的最小 `std::uint8_t/16_t/32_t/64_t`，运算上下文至少 32 位 |
  | 公开 Logic 叶宽 1～64 位 | 无符号 1 位为 `bool`，其余无符号值取最小可容纳的 `std::uintN_t`，有符号值取相应的 `std::intN_t` |
  | Logic 叶宽 `N > 64` 位 | 内部使用精确宽度的 `unsigned _BitInt(N)`，公开端口使用 `unsigned _BitInt(M)`，其中 `M = 64 × ceil(N/64)`。生成的模型不依赖 Boost |
  | 数组、Real、String | 私有 Logic 数组扁平化为 `std::array<叶类型, 总位宽/叶宽>`，公开数组按轴嵌套。Real、String 的叶类型分别为 `double`、`std::string` |
  | 持久值和已调度状态 | 已绑定公开成员的值直接复用该成员。其余值入 `grh_storage_N`，状态入独立的 `grh_state_N`，整个数组类型可占一槽。各池按 C++ 类型首次出现的顺序连续编号，同池槽按登记顺序分配。声明 `std::array<T,N>{}`，初始化时发射 `.fill({})`，状态池清零先于逐状态初始化记录。双层事件模式中，可证明的内部二态标量常量可在清零后一次赋值，保留取址槽。事件、公开输出、NBA 边界以及采样和动态计数路径保留原发布 |
  | 已选自动值 | 按阶段前缀与值 ID 命名。已省略的值无局部槽，推迟声明的值在相应守卫内声明 |
  | 构造 `Impl` | 先分配存储，再由 `noinline` lambda 用 placement new 构造 `Impl{.model_ = model}`，使模型引用可位于活动数组之后，并交给 `unique_ptr`。聚合初始化规避 Clang 的 16 位构造初始化项计数限制，单独分配用于约束优化时间。动态计数的析构快照见 E-09 |
  | `alignof(Impl) > __STDCPP_DEFAULT_NEW_ALIGNMENT__` | 使用带对齐参数的分配重载，小于或等于时用普通重载。构造抛异常时用对应重载释放存储并重抛 |
- **参数** `planStorageAndScopes` 只扫描所选顶层图、其 `fixedPoint` 的 `bodyGraph` 和当前调度的 Logic 状态。其余图不影响该模型的位宽检查。计算 `maxNativeWidth` 时，超过 64 位的 Logic 图值按叶宽向上对齐到 64 位的倍数，状态按精确叶宽统计。有符号 `div/mod` 还要计入多出的 1 位工作宽（E-10）。`maxNativeWidth > 64` 时，公开头要求由编译器给定的 `__BITINT_MAXWIDTH__` 已定义且不小于该宽度。模型编译器由生成 Makefile 的 `CXX`、独立入口的 `--cxx` 或 `GRHSIM_TEST_CXX` 选定。
- **例子** 同为 `UInt<65>` 的内部持久值和公开端口 → 前者的池元素类型为 `unsigned _BitInt(65)`，后者声明为 `unsigned _BitInt(128)`。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `uintType`、`publicLogicWidth`、`portableScalarType`、`publicType`、`privateType`、`requireTwoState`、`declareStoragePool`、`declareLocal`、`addState`、`makeOperation`；`lib/emit/grhsim-emit/writer.cpp` · `renderHeader`、`renderApi`、`writeModel`
- **相关代码** `lib/transform/grhsim-partition/shape.cpp` · `storageType`、`Storage::add`、`Storage::declare`、`planStorageAndScopes`、`planShape`

### E-03 活动表声明与定义

- **做什么** 将每个 `ModelTable(name, entries)` 按既定表项顺序和 P-24 的表组边界发射为外部链接的常量数组。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 生成模型，即使活动表为空 | 生成 `_tables.hpp`，按各表项数声明 `extern const std::size_t` 数组 |
  | 有表组 | 每组的源文件包含表头，以原项数定义 `constinit const std::size_t` 数组，每行最多 12 项，每项带逗号，超过有符号 `long long` 上限的十进制常量带 `ULL` 后缀 |

- **例子** `ModelTable(offsets, [0, 2, 4])` → 表头声明 `extern const std::size_t offsets[3];`，对应表组源定义 `constinit const std::size_t offsets[3] = {0, 2, 4,};`（合并排版）。
- **代码位置** `lib/emit/grhsim-emit/writer.cpp` · `renderTableHeader`、`renderTables`、`writeModel`

### E-04 系统文件描述符分配与路由

- **做什么** 将文件函数和任务映射到宿主运行时的文件登记、路由和关闭操作。`$fopen` 发射为 `Runtime::open`，文件输出任务从首参取描述符再传递余参用于格式化。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `$fopen(path)` | 从 `4, 8, …, 0x40000000` 中选第一个空闲单比特描述符，以 `"w"` 打开一次。打开失败或没有空闲编号时返回 0 |
  | `$fopen(path, mode)` | 从 `0x80000003` 到 `UINT32_MAX` 选第一个空闲编号，按指定模式打开。打开失败或用尽编号时返回 0 |
  | 文件输出或 `$fclose` | 首参必须存在，且为可解析为 `uint32_t` 的 Bits。按无符号十进制解析描述符，向已登记的文件写入时检查短写 |
  | 文件输出的描述符高位为 1 | 完整匹配一个已打开的描述符，`0x80000001`、`0x80000002` 分别路由到标准输出、标准错误 |
  | 文件输出的描述符高位为 0 | `0x1`、`0x2` 两位分别选择标准输出、标准错误，另外选择掩码相交的低位文件描述符 |
  | 显式关闭 | 高位编号完整匹配。低位掩码可关闭置位相交的低位文件。逐个移除匹配的已登记文件并检查关闭结果 |
  | 终止、复位、析构 | 遍历关闭并清除全部已登记文件 |
  | 保留的 `fflush` 运行时分支 | 高位描述符完整匹配，低位描述符按位相交选登记项（包括低位相交的高位编号），然后调用 `std::fflush`。多线程模型按任务序号回放。单线程发射保留原有白名单，`$fflush` 会报 `Unsupported stage-three system task $fflush` |
- **例子** 无文件占用且 `path` 打开成功 → `$fopen(path)` 返回 4，把 `1 + 4` 作为 `$fwrite` 的描述符会同时写标准输出和该文件。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::systemFunction`、`Lowering::systemTask`；`lib/emit/grhsim-emit/runtime_text.hpp` · `asDescriptor`、`Runtime::open`、`Runtime::taskArguments`、`Runtime::write`、`Runtime::close`、`Runtime::closeFiles`、`Runtime::reset`、`Runtime::~Runtime`

## 求值入口和阶段函数

### E-05 求值入口与轮相序

- **状态边界调度**　P-34 的片内活动、状态、跨箱值、写日志和轮标志按片独占，片内使用 `Sync<false>`。函数在多簇时按初始片号乘簇数除以片数向下取整归组。每个并行模式首次及此后每 64 次派发采集一次分片计算耗时，按 `(3 × 旧值 + 样本) / 4` 更新。主线程在汇合后按耗时降序分簇，负载相近时优先片间通信量，对超出均值 2% 的簇间差额尝试移动或交换。每簇最重的若干片各占一个核心，仍在本簇的主片尽量留在原核。其余片按耗时降序从簇内游标领取，本簇耗尽可取其他簇尾部。调度成本和队列不进入快照。
- **同轮通知**　`StateCutPlan` 先执行片内计算，所有旧值读取完成后，每线程按实际执行的片号提交。遇到延迟的终止任务跳过提交，普通打印仍按序回放。第二次同步前，各线程把变化发送片的位图写入自己的进度行，再发布步号。每个接收片由一个线程负责，仅读取有变化且有订阅的发送片。汇合时归并轮标志。仅含顶层活动或稀疏事件的投影至多保留 128 批时，调用线程按相同的计算、提交、接收顺序内联执行。例如下降沿上两片交换寄存器，均先采样旧值，再互换并唤醒读者。

- **簇拓扑**　`-cache-groups`、`-group-cores` 必须与分图一致。模型宏 GRHSIM_SIM_GROUPS、GRHSIM_SIM_GROUP_CORES 的乘积为 GRHSIM_SIM_THREADS。Linux 先按三级缓存分组并按物理核去重，优先选足额的簇，最后才补同核线程。不同簇的热批函数和其独占计算函数分翻译单元。纯边沿拍末写足够多且无采样和计数时按状态分线程，活动位原子发布，各线程的继续求值标志取或。
- **缓存局部性**　运行时不改变生成期布局。按允许的共享三级缓存和 SMT 兄弟列表验证分组；只有各组物理核足额且所有线程绑核成功，才启用多组距离评分和默认的组内迁移限制。`schedule.locality` 默认为真，设为假可关闭该策略。失配时不重新分图，逻辑同步组和依赖不变。设置 `schedule.topologyDebug = true` 可在标准错误查看分组和实际绑核结果。
- **线程重排**　启用局部性且允许跨组迁移时，初始映射按生产者与消费者的边数交换整条线程序列以减少跨组边。采样校准时，若最重簇和最轻簇的负载差 d 大于平均负载的四分之一，则尝试转移代价不超过 3d/4 的非固定任务。按 (1 + max(0, 新增跨簇边净数)) / min(c, d − c) 从小到大选择代价为 c 的候选，同分按任务号。逐次重算负载与边割，直至达到阈值或无候选。随后在目标组内选线程。


- **字节访问**　`gsim-byte` 共用 `ByteDispatcher` 和编译期 `Sync`。1T 直接执行原序批次。多线程下，任务独占物理字节时，消费和任务内直接发布可用普通读写。若这个字节至多有一个外部发布任务，该任务也可直接置位。多个外部发布任务在完整图和共同保留它们的投影中均形成有序链时，也可放宽已证明有序的直接发布。无法证明有序的跨任务发布使用原子访问。整字跳空不能越过任务边界。相同的初始线程号不保证重排后的互斥。
- **双簇组判空**　无状态分片的双簇并行字节派发在允许共享函数时，对同一任务、同一字节中连续的单槽测试从前向后每四个加一层判空，余下三个也成组。遇到共享掩码或稀疏多行调用即断开。只在执行到组首时读取当前 `pendingByte`，例如第 2～4 位先检查 `pendingByte & 28U`；非零仍依序逐位读取，保留前一槽唤醒后一槽的行为。全零时没有能发起组内通知的槽，才跳过该组。单线程不加组判空。
- **双簇入口**　无状态分片的双簇模型对独占的 1～8 字节通知段用定长拷贝读入零扩展的 64 位字，按位或合并一或两路通知，仅在有通知时更新目的段、清空非零源段，不读写相邻字节。例如目的 `01 00 10`、两源 `02 00 00` 和 `00 00 04` 合并为 `03 00 14`。关闭动态计数及状态采样时，将快任务入口定义排在同簇首个可用批次之前；不改变调用顺序或强制跨越编译单元大小限制。
- **双簇发布判空**　无状态分片且允许共享函数的双簇并行字节派发，在共享选择之后，对同一语句内连续至少两条、至多四个局部活动累加器驱动的前向字节 OR 检查累加器并集。全零则跳过这组 OR，否则按原顺序发布。只识别静态字节下标和常量移位、掩码；不跨越本地待执行位更新、回边或其他语句。
- **双簇通知预取**　仅无状态分片双簇快图按保留任务顺序列出首个入站字节的偏移，无来源用 `size_t` 最大值。初排、重排或入站区重新绑定时按实际核序关联下一步的地址。非采样步等待前可给出一次只读预取提示，不读取逻辑值，不改变就绪判定、清空或发布；末步及无地址时不预取。
- **轮次派发**　无边沿时 Top 仅执行含 Top 的批次。出现至少 32 次的最常用批次脉冲为主脉冲，有效时使用 Fast。有边沿且主脉冲为假时，若其他覆盖超过 64 个箱的脉冲都为假，Sparse 仅保留含 Top 或低扇出脉冲的批次。Sparse 只在多线程、关闭动态计数、额外脉冲判定不超过 4096 字节时生成。若无额外高扇出脉冲，还须存在低扇出脉冲或启用 Top 活动跟踪。其他有边沿轮用 Slow。各批次仍按事件资格和活动位执行。
- **小轮串行派发**　多线程脏事件分派统计工作线程范围内的脏位数。零位跳过，1～16 位由主线程依次调用，超过 16 位才派给线程池。Top 或 Sparse 投影后任务数不超过 128 时按拓扑序直接调用各任务，保留任务与前驱表供检查，不进入在线校准。
- **并行等待**　跨调用保留有界自旋，命令以释放和获取配对。等待超出快速检查窗口时在休眠锁内补查并通知。片内派发的第一次屏障仅调用线程在有休眠者时补查，第二次屏障只读进度。Clang 线程检测构建缩短空闲自旋并在 x86 上延长探测间隔。旁路候选的近端本地前驱预编码为位掩码，远端仍检查连续完成前缀。
- **空轮判定**　多线程双层字节派发关闭动态计数、性能计数和状态采样时，快照包含 `may_have_top_active_`。初始化、输入发布活动时置真，求值收敛时清零。普通任务计划在有边沿计算时保守置真，状态边界计划在完成本轮全部发布后按续轮请求更新。为假时跳过 Top。Sparse 的 `sparseGateMasks` 按门和字节合并活动掩码，标志为假时无门则跳过，1～32 个门时须存在有效脉冲且对应掩码命中才执行，更多门时保守执行。
- **在线校准**　多线程按 P-34 的投影图为每个模式生成独立的任务入口、初始线程号与前驱表。每个模型实例的 `ComputePlan` 在求值计数达到 512 后采集该模式的 256 轮耗时，以后每隔 16,384 次求值采 128 轮。每轮只计任务调用。窗口结束并汇合后，主线程以任务编号维护成本估计。首窗成本取任务平均耗时，后续按 `floor((3 × 旧成本 + 本窗平均耗时) / 4)` 更新，均至少为 1。每窗每任务去掉一次最大耗时，用剩余计时总和整除剩余样本数。重排时估计仍随原任务走。按更新后的成本重算到汇点的最长路径 bottom（含自身）。取后继最大值前，对按负载调整后的归属判为跨缓存簇的边，加上与最早开始时间估算一致的 750 刻度（5 × 150）。同簇或未知拓扑不额外加权。从根到任务开始的最长路径 top 只计前驱任务成本（不含自身），按 `4 × bottom − top` 降序逐个分配任务，兼顾最早开始时间、初始归属和新增跨线程等待数，再按新步序重建等待和发布。计时与日程均不属于快照逻辑状态。
- **多簇到达时间**　多簇模型在有效分簇时保留同一校准窗口最后八帧的逐任务耗时。每帧以 `max(1, floor((C + min(t, 3C)) / 2))` 预测任务用时，C 为更新后的成本，t 为该帧测量值。对每个候选线程分别递推每帧的线程可用时间和前驱到达时间，先在帧内取最大值，再用八帧均值评分。只生成一份调度。未分簇时按标量成本估计。
- **多簇整图择优**　仅多簇模型生成此路径，校准后且运行时分簇有效时启用。在相同的调整后归属上，依次按 `4 × bottom − top`、`bottom − top`、`−top`、`bottom` 降序构造四份候选，同分按任务编号升序。沿边 top 严格增大、bottom 严格减小，四种顺序都满足拓扑约束。每份从空队列独立重建分配、等待、旁路输入和发布点。每帧取各线程预计完成时间的最大值，取八帧之和最小的整份计划，同分保留在先者。例如两线程各自用时 (10, 90)、(90, 10) 的两帧总跨度为 180，两线程均为 (60, 60) 则为 120，选后者。实际执行不比较计划；无样本或未分簇时只构造原计划。快照身份与运行时代码均经 `writer.cpp` 的 `runtimeFor` 选择，单簇及串行的运行时文本不变。
- **队尾反传**　再以四份计划中胜出的一份构造第五份候选。除原始依赖外，将每个任务连到这份计划中同一线程的下一任务。这些临时边与胜出时的分配顺序一致。反序逐帧取后继的最大剩余时间，再加自身预测耗时，仅原依赖跨簇时加 750 刻度。例如 A、B 在同一核先后执行，A 还供应同簇的 C，三者分别耗时 3、8、5，且 B 和 C 无后继，则 A 的剩余时间为 3 + max(8, 5) = 11。按八帧剩余时间之和降序稳定排序，同分沿用胜出顺序。每项耗时至少为 1，因此前驱排在后继之前。按新序从原调整后归属重新择核，临时边不参与等待和发布。仅当新计划的八帧总跨度严格更小时才替换原计划。
- **进度与效果**　各线程维护本地已知的异线程步号缓存，依次等待尚未被进度快照覆盖的前驱、调用任务并按需发布。仅被等待的步骤以 release 发布代次与步号，无活动时仍发布。等待方在缓存不足时以 acquire 读取进度并更新当前代次的已知步号。使用共享末级缓存分组时，每条线程每一步使用一个单独对齐的 64 字节进度行，汇合和异常走线程自己的完成行。低 32 位代次回绕前在汇合处清空各进度行。非阻塞探测可保守地漏过未单独发布的步骤，阻塞等待同时检查完成行及异常。非采样轮遇阻可向后检查本线程十二步。仅当约简图中全部本地前驱均在已完成的连续前缀或已提前执行的步骤内，且异线程前驱均已发布足够进度时，才可提前执行。提前执行的步骤保留原序等待和发布，调用只做一次。主线程参与计算，在所有线程汇合后归约续轮位，并在 NBA 前按 `orderedEffects` 的静态序号稳定回放已格式化的即时系统任务。多线程清单写入 `sim_threads`，默认编译选项增加 `-pthread`。

- **做什么** 常规求值先运行 `runtime_.beginEval()` 和 `p_input()`，再按模式处理 Event、Compute 和 NBA。收敛后依次运行适用的 `p_output()`、`p_output_effects()` 和 `runtime_.endEval()` 并返回。
- **直接时钟**　P-15 证明时钟只供直接检测器使用后，若没有待采样事件且仅时钟翻转，就直接更新时钟槽、检测历史和首轮脉冲。其余检测器的持久脉冲槽显式清零，复合触发槽按或树的上升沿和下降沿投影更新。初次求值、其他端口变化、同电平重复求值及后续重采样均保留原路径。
- **下降沿延后**　P-15 另行证明低半步对外不可见时，记录低电平并返回，不检查波形开关。下次求值先用持久输入槽在调用线程按拓扑序执行该半步，完成所有续轮和提交后才采入新输入。正常的上升沿只需为上升沿计算派发线程。状态转储、波形操作、快照及后门访问先结清延后的半步。观察器也必须在重建、覆盖率或历史采样前结清，而不是等到写出 FST 时才同步。例如低电平采入 3、宿主随后写入 7 时，低半步仍读 3。
- **何时适用** 轮下标从 0 起，至多执行正数 `maxEvalRounds` 轮。最后一轮也可收敛，额度耗尽且仍需续轮时报 `GRH event schedule did not converge`。`beginEval()` 递增运行时求值数并清空 strobe 队列，`endEval()` 先调用已登记的 monitor，再按入队顺序执行 strobe。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 常规输出 | 保留两个输出阶段的入口与调用。 |
  | P-15 增量 Output | 收敛时仅在 `need_output_` 为真时清除该标志并依次调用两个输出阶段。无变化时连字扫描也跳过，计数观察与 `runtime_.endEval()` 照常执行。 |
  | 活动驱动输出 | 各自的语句流为空时分别省略 `p_output()`、`p_output_effects()` 的入口与调用。 |
  | 旧模式的 `legacy` 或 `precise` 续轮 | 每轮调用无参 `p_event()`、`p_compute()`、`p_nba()`。Compute 返回值分别命名为 `computeChanged`、`computeAgain`，均与 `nbaChanged` 一起判定是否续轮。 |
  | `event-two-layer` | `need_event_` 为真时先清零，再令 `has_event = p_event()`。检测器写回各自脉冲和历史并归约本轮脉冲，空 Event 返回假。跳过 Event 时 `has_event` 为假。执行 `bool again = p_compute(has_event)`，再执行 `again |= p_nba(has_event)`。仅当 `again \|\| need_event_` 时续轮。若脉冲不可观察、未开启动态计数、性能计数或状态采样且全部 NBA 语句受 `has_event` 保护，首轮令 `prev_again=true`，续轮前保存 `prev_again=again`。仅为重采样续轮且本轮无事件时跳过 Compute 和 NBA，仍执行收敛检查和输出。 |
  | 动态计数 | 事件模式在输出阶段之后、`runtime_.endEval()` 之前观察快照。旧模式在 `runtime_.endEval()` 正常返回后观察快照。见 E-09。 |

- **参数** `-max-eval-rounds`、`--max-eval-rounds`、`GRHSIM_EVENT_MAX_EVAL_ROUNDS` 默认 256。香山脚本 `--max-round` 默认 100000，香山、ROB、LogPerf 包装默认传 256。续轮及活动驱动输出配置见 E-19、E-22。
- **例子** 常规输出，Compute 返回假且 NBA 返回假 → `p_output(); p_output_effects(); runtime_.endEval(); return;`。
- **代码位置** `lib/transform/grhsim-emit/skeleton.cpp` · `addPublicApi`、`addOutput`；`lib/emit/grhsim-emit/runtime_text.hpp` · `Runtime::beginEval`、`Runtime::endEval`。

### E-06 阶段分批、作用域与超节点分段

- **共享帧**　同段临时量保持值初始化。可能因联合守卫未执行的跨段 `sharedValues` 使用独立的 `{}` 字段，普通帧池不清零。

- **做什么** 将连续语句、作用域或预定节点段写为函数与有序调用。批函数保留入口的参数和限定符，跨段值经同一帧传递。
- **何时适用** 按 P-23 的计划生成代码。超节点段界由独立的正数 `segmentOps` 决定。其余函数批次的叶预算为正数 `maxFunctionOps`，后续各层为 `max(2, maxFunctionOps)` 项，严格超限才切，项为整条语句或一个既定调用。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 输入或输出效果流 | 无参 `p_input()`、`p_output_effects()` 按语句顺序接入正文或批调用。输出效果入口的省略见 E-05。 |
  | 分段 Compute 内的连续字节掩码或链 | Shape 验证后，无动态计数和来源跟踪时，把至少 16 个连续的字节选择与连续的左结合或合并。选择条件来自同一连续存储池，数据来自同一连续帧字段，删除的选择结果和中间结果各仅有声明、定义和一次使用。例如 `acc \| (en[4] ? data[2] : 0) \| …` 保留输入 `acc`，`maskedOrBytes<Count>(&en[4], &data[2])` 对所有非零使能项按位或，不假设独热。低位选择 `(en[i] != 0) & data[i]` 只保留归约的最低位；逐位与 `en[i] & data[i]` 改用 `maskedOrBytes<Count, true>`，不能把非零掩码当成全一，例如 `0x02 & 0x05` 为零。选择形式混用、断链、额外使用或非完整赋值仍按原语句执行。 |
  | 仅低位的归约项 | `(en[i] != 0) & data[i]` 单独成段，先归约再对归约结果取 `& 1U`，再与输入累加值做或；与选择整个字节的项之间切断，不能混合。 |
  | 仅含私有数据锥和同使能即时任务的分段箱 | 使能必须来自箱外持久槽，数据锥只含可局部删除的纯操作、常量和状态读，所有结果均不写持久槽。把共同的使能判断放到帧声明和段调用前。使能为真时保留原脉冲、任务顺序及自身再激活，未命中时跳过私有读取和计算。延迟任务、混合使能、写、采样、计数和来源跟踪不使用此路径。 |
  | Event/Output 非增量且块数至多 1 | 正文直接进入阶段入口，保留完整作用域。 |
  | Event/Output 非增量且至少两块 | 按形态给出的块结束下标生成 `p_event_scope_N` 或 `p_output_scope_N`，作用域调用按序分批。`event-two-layer` 的 Event 作用域和批函数共享 `bool& has_event`，旧模式的 Event 和两种模式的 Output 使用无参调用。 |
  | P-15 增量 Event、Output 或端口批 | 非空流即使只有一块也生成作用域函数。各流分别以 `event_dirty_`、`output_dirty_`、`output_port_dirty_` 每 64 块一字。按字号升序，对实时非零字用 `__builtin_ctzll` 取最低位，先清位，再用 `switch` 调用该块。每次重读本字，同字和后续字的新通知均在本次扫描消费。Event 作用域单独回传 `fired`，见 E-14。 |
  | P-15 的并行 Event | 先扫描公共前缀，仅当后续线程对应的 `event_dirty_` 字存在非零位时才调用同一线程池执行各线程的私有块序列。每序列只消费自己的脏字，逐字重挂本轮触发的块。线程池归约各序列的返回值并与前缀结果取或，汇合后才读取主脉冲并选择 Compute 序列。单线程保留内联顺序扫描。 |
  | Event 和 Output 叶函数 | 形态校验后将生成行首的脏字更新和输出请求改写到零初始化的局部变量，叶尾每个目标按位或回写一次。并行 Event 对可能共享的输出脏字与请求使用 `Sync`，独占的 Event 脏字用普通或。Event 作用域和批函数通过独立的 `bool& __restrict__ has_event` 累计脉冲。 |
  | `shape.nodeSegments[N].ends` 为空 | 节点语句直接接入正文，保留非空前序和尾序。试切不足两段时 Shape 已重建普通节点，不生成 `GRHFrame_N` 或段调用。 |
  | `shape.nodeSegments[N].ends` 至少两个段尾 | 按界限生成 `[[gnu::noinline]] void compute_node_N_segment_K`。箱尾统一发布合并活动通知。各段共享事件模式的 `bool& again` 或旧模式的 `bool& changed`，按设置传入 `activeWord`、`grh_count_changed` 及帧引用。事件重采样继续使用模型成员 `need_event_`。 |
  | 事件模式的叶段 K 有 `callGuards[K]` | 在该调用点判断已在前段取值的写使能，例如 `if (frame.grh_write_enabled_3053) compute_node_245581_segment_3(again, frame);`。关闭时整个叶段跳过。调用进入批函数时条件随调用一起分批。 |
  | `shape.nodeSegments[N].fields` 非空 | 声明 `GRHFrame_N` 类型，分段正文构造一个帧供各段共用。段函数的帧和其他独立引用形参使用 `__restrict__`。每个有更新的活动字用段内 `std::uint64_t grh_seg_active_mask_…` 累加，段尾向帧按位或一次。普通模式从零开始，动态计数从帧中先前的值开始，以保留重复激活尝试的计数。 |

- **参数** `-max-function-ops`、`--max-function-ops`、`--event-staged-max-function-ops`、`GRHSIM_EMIT_MAX_FUNCTION_OPS` 默认 64，香山显式值范围 1～2147483647，并控制批处理。Shape 的 `-segment-large-supernodes` 按模式取缺省值，`event-two-layer` 开启，旧模式关闭。两种模式均接受显式 `0` 或 `1` 覆盖。成员阈值由 Shape 的 `-segment-max-ops` 控制，省略时 `event-two-layer` 为 4,096，旧模式沿用 `maxFunctionOps`。事件模式另按 512 KiB 源码预算尝试切段。独立 `--segment-max-ops`、整机 `--event-staged-segment-max-ops` 和 Make 的 `GRHSIM_PARTITION_SEGMENT_MAX_OPS` 可传正整数覆盖，省略时不转发。生成器只使用显式 pass 参数和内置默认值。驱动转发见 P-23，有效活动字和计数设置见 E-08、E-09。
- **例子** 节点 1071 有两段且共用帧字段，未启用活动字和动态计数 → `GRHFrame_1071 frame;`，逐次调用 `compute_node_1071_segment_0(changed, frame)` 和 `compute_node_1071_segment_1(changed, frame)`，尾序可读取帧上的通知掩码。
- **代码位置** `lib/transform/grhsim-emit/skeleton.cpp` · `splitBody`、`addInput`、`addEvent`、`addOutput`、`addPhase`、`addCone`、`dirtyDispatch`、`computeFrame`、`takeComputeBody`、`localizeActivity`、`addCompute`、`addLegacyComputeWord`、`addStraightComputeWord`、`addSwitchComputeWord`。
- **相关代码** `lib/transform/grhsim-partition/skeleton.cpp` · `planBodyBatches`。

### E-07 固定点体与迭代入口

- **做什么** 将 `fixedPoint` 算子的封装子图发为阶段专属成员、无参入口和带 `bool& changed` 的迭代体。调用先按端口次序把父图操作数复制到子图输入槽，收敛后按输出端口次序发布到父图结果。
- **何时适用** `bodyGraph` 需可解析，输入、输出分别与父图操作数、结果按位置匹配。子图所有 Logic 值须为二态，缺子图报 `Missing fixed-point body <name>`，四态值报 `Four-state Logic is unsupported by event-staged at <value>`。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 发射子图成员 | 能用位段汇编的成员走 `addAssembly`，其余走固定点体的普通发射。每次发布结果都会比较旧值、累积 `changed` 并更新槽。 |
  | 调用固定点入口 | `grh_runtime::fixedPoint` 每次将 `changed` 置假并调用一次迭代体，迭代体按 E-06 的预算分批。各固定点独立计轮，返回假即成功，达到上限仍变化时抛出 `std::runtime_error`，诊断为 `GRHSIM fixed-point unit did not converge: <unit>`。诊断中的固定点子图名前缀为 `grh.fixedpoint.`。 |

- **参数** `grhsim-partition-skeleton` 的 `-max-fixed-point-rounds` 为正数，默认 256。GRHSIM Python 驱动和 Make 沿用此默认。
- **例子** 父图传入 `x:UInt<1>`，已定子图以 `v_1` 为输入、`v_3` 为输出 → 先赋 `grh_fixed_c_1_v_1 = x;`，再调 `grh_fixed_c_1()`，将收敛后的 `grh_fixed_c_1_v_3` 发布为父图结果。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `makeOperation`、`fixedName`、`requireTwoState`、`addScopedValues`、`addField`、`addAssembly`、`Lowering::publish`；`lib/transform/grhsim-emit/skeleton.cpp` · `addFixedPoints`、`addPhase`；`lib/emit/grhsim-emit/runtime_text.hpp` · `fixedPoint`。

### E-08 Compute 活动字分派

- **分开接收跨任务通知**　每个保留的任务先逐组合并 E-19 的通知到主活动字节，仅对非零字或非零字节执行写回与清除，再判断任务、批次及箱的资格。合并范围按本任务的物理活动区连续排列，可含首尾的独占部分字节，不跨填充。各任务接收区按 64 字节对齐。每组连续存放首末目标之间的字节，第二组紧随第一组。例如主字节为 `0x01`、两组为 `0x04` 和 `0x08`，合并后主字节为 `0x0d`，若只有低两位有资格，本次取走 `0x01`，留下 `0x0c`。被投影省去的任务保留各组原值。Sparse 在进入任务前探测低扇出门时须同时查询各组。初始化清零各组，快照保存并恢复各组的物理存储。

- **多线程活动字节布局**　P-25 的槽号和逻辑字节仍按 Compute 序编号。多线程 `gsim-byte` 在任务边界拆字节。例如逻辑字节的前 3 位和后 5 位属于不同任务时，物理掩码分别为 `0x07` 与 `0xf8`。按初始线程依次分配任务，每项任务的首字节独立对齐到 64 字节，内部连续。静态发布、重装与扫描直接定位所属部分。动态表从逻辑字节沿 `ActivityBytes::parts` 分发，仅向相交部分置位，并按新置位汇总续轮。消费者只清除合格位，门一致时可清空整个物理字节。整字跳空和批量读清不得跨任务。快照保存字节数组，物理偏移与掩码由模型固化。1T 保持紧凑布局。
- **前向表的物理目标**　多缓存组使用任务字节且关闭动态计数时，发射期可将单片前向值表与状态表的每个（逻辑字号，掩码）展开成物理目标区间，保留原表的区间边界。目标低 8 位是相交掩码，随后 24 位是物理字节偏移；状态表再以高 32 位保留逻辑字节号，发布时排除当前发布字，并只在写者字上应用保留掩码。例如逻辑字节 1 的掩码 0x8a 按 0x07、0xf8 拆至偏移 1、64，结果为 0x102、0x4088，状态目标各另加 1 左移 32 位。超出编码或分片预算、后向续轮和无任务字节的情况仍走原路径。
- **多缓存组的通知访存**　前向物理目标区间至少 16 项且编译器支持时，先提示写预取，再按原顺序执行掩码过滤和原子或写。提示不读取模拟值，不代替发布。一个消费者独占两段等长通知时，AVX-512BW 路径按 64 字节将两段按位或后一次并入目标，按各自非零位置分别清空来源。末段只访问有效字节。其他架构顺次合并。
- **重叠行的读者合并**　多缓存组全任务快路径可将前向值行的远端置位改为读者拉取。要求每行有 32～128 个逻辑字，至少两个边界值共用，发布者均属同一计算任务，不含发布者所在字，至少八分之七的（字号，掩码）项也在其他候选行中。发布任务入口清标志，整行触发时置标志并立即合并本任务目标。其他任务在前驱完成后、检查活动位前合并；相同字节和掩码只需对标志求或。例如两行分别置位（字节 24，1）和（字节 24，1），任一行变化就置位一次。部分区间、其他模式、动态计数、状态采样、状态切片及后向表不使用此路径。标志不跨轮复用，异常退出也关闭拉取。

- **保持激活的共享槽**　只有当共享段所有 P-14 保持箱都带有可验证的私有区间、共用相同的唤醒集合且该集合在段内不变时，才允许写尾范围预筛。整字节块在集合非零时直接保留原活动位，部分字节段在筛选前按快照恢复本段命中位。集合为零时消费已取出位且不运行正文。例：下标暂时落在箱外、使能仍为真，后续同一使能下下标进入区间时该箱仍可运行。未满足证明的段走逐槽重置路径。快照派发在调用前清除已取出的活动位，辅助函数顺序执行。各槽对同一活动字节的不同位按位或，次序不影响结果，也不回写本轮快照。十进制下标与带 `U` 后缀的位常量按同构正文的下标和字面量列处理。例槽 8 与 9 分别发射 `active_[1] |= 1U;` 与 `active_[1] |= 2U;`，可共用掩码辅助函数。

- **写尾范围预筛**　同一字节内不依赖 `pendingByte` 更新的连续共享行，或下述可一次读清的整字节块，若全为前缀无持久值发布的私有写尾且其他外部使能相同，可将同一下标的相邻等步长区间折为一段。段数至多为槽数的四分之一。若超出预算，只筛选长度至少为 4 的段，其他行按原位保留。仍先按原规则取出活动位，按首行相对位置生成掩码。其他使能任一有效就保留全部原活动位，否则按无符号差值范围求每段可能命中的位，与原活动位相交后调用。四个箱的范围为 `[5,8),[8,11),[11,14),[14,17)`，下标 10、复位无效时仅保留第 1 位。若原来未激活该位，不会执行。箱内各写条件、端口顺序、通知和续轮都保持。

- **掩码循环中的不变控制位**　仅在无实时快照和续轮依赖的 64 位共享掩码循环中，若每行均为私有写尾且保持激活策略相同，前缀无边界发布，且使能含与常量比较的范围或相等条件，`writeControls` 收集所有行一致的只读二态单比特控制。合取式要求的极性和独立使能为零只作为预测。`verifyWriteControls` 重算写尾、控制位及刷新位置。`bindWriteControls` 在辅助函数入口逐字节核对，完全相符才向循环传常量，其他情况传实值。例如 `clear | reset | (!hold & en & bucket)` 在 `hold, en, clear, reset` 为 `0, 1, 0, 0` 时仍逐行求 `bucket`。活动位、批派发、各写谓词、端口顺序和通知保持原样。

- **跨字节掩码**　两层事件的同门连续共享段无 `pendingByte` 依赖时，按段首起每八字节分块，末块可以不足八字节。以边界（含回退表）、解码器和每个状态的全部读写者求每个源字节能唤醒的最近后续字节。仅当各块均无块内前向唤醒时，`takeByteActivity<N>` 才在到达该块时读清恰好 N 字节，按最低置位优先处理非零掩码，超过 32 位用 `uint64_t`。例如跨度为字节 [1,11) 时，槽 64 → 72 在两块之间，第二块会读到通知；槽 72 → 80 在第二块内，必须回退到逐字节读取。自激和向前序字节发布留到后续轮次，续轮标志不变。下述逐字节路径仍是其他情况的默认路径。

- **组变化位**　`grh_chg_<槽号>_<组号>` 两个编号均为十进制数字。该字节从零开始，仅按位或入 1 或布尔判变，故与 `change_bit` 共用候选副本的掩码归一化，未共享正文保留直接移位。 对 Compute 单独发布到 `grh_storage_` 的二态、无符号一位标量，字节通知可用 `next ^ old`：两个值均已归一化为 0 或 1。其他位宽、符号、数组、状态提交、分组比较及溯源路径不据此替换。

- **多项脉冲门**　在 x86-64 Clang 上，全体批门含至少四种脉冲时，每次缓存脉冲后用编译器内存屏障隔开相邻读取，防止向量化跨距较大的字节读取。单个批门含至少四项时，另将每个析取项约束在通用寄存器中，保持短路求值，门内不加内存屏障。

- **事件批门**　`gsim-byte` 关闭动态计数、性能计数与采样时，仅缓存本段使用且在 Compute 内只读的检测器脉冲。统计各析取项所在批数，最高频项 P 至少出现于 32 批时按 P 分派。真路径消去含 P 的整门，假路径删去 P 项并跳过余项为空的批。例如 `P || Q` 在两路分别变为无门和 `Q`。任一路超过 256 批时，在连续活动字组之间分段，每段至多 256 批，按序调用并按位或归约续轮标记。Clang 禁用活动字和长字节跨度扫描的循环向量化。x86-64 的 Clang 还将各次归约约束在通用寄存器内，阻止展开后的 SLP 重新引入宽向量。事件派发树排在首批之前，冷区先排多次调用的外提节点树。

- **同构槽共享**　关闭溯源、动态计数、性能计数与状态采样后，按槽号扫描，内联与外提分开成组。保留类型池名、裸位宽、移位、发布平面与同步操作。按首次出现顺序改写局部名。条件、归并写使能以及值和状态的变化标志，首次出现须有本地布尔声明或帧字段声明。排除外部条件、任务、模型端口及字符串。解码器的静态常量表按原文参与匹配，选择槽和连续结果起点可以参数化。抽取数组常数下标、活动字入口的首参数、值和状态通知入口（含回边）的十进制表偏移与数量，以及无符号字面量。`0x0ULL` 与 `0x1ULL` 保留在结构键中，不作为变化列；例如 `x & 0x1ULL` 不会与 `x & 0x7ULL` 共用该掩码参数。至少有一个变化列。内联规范化正文按长度分级。1200 字节起保留全组，至少 6 槽，上限 96 列，2400 字节起上限 192 列。360～1199 字节仅保留同字节至少 2 个同组槽的字节，保留至少 6 槽，上限 48 列，保留至少 12 槽时上限 64 列。220～359 字节不得依赖快照，仅保留同字节至少 4 个同组槽的字节，保留至少 16 槽且上限 24 列。按保留槽的顺序选首槽和参数行。未切段的外提正文至少 120 字节，2～5 槽允许 1 到 96 列，至少 6 槽允许 1 到 384 列。允许 `grh_runtime::` 与 `std::mem` 调用，模板实参及 `sizeof` 前的倍数留在结构键中，例如 `updateBytes<3>` 与 `updateBytes<6>` 分组不同。仅在未切段且不含解码器的共享候选中，将单比特通知 `change_bit` 和 `static_cast<std::uint8_t>(change_bit << D)`（D 为 1～7）统一成 `static_cast<std::uint8_t>(-change_bit) & M`，M 分别为 `1U` 和 `2^D` 的无符号字面量，与多位通知共用掩码列。未命中仍生成原父函数。引用 `pendingByte` 或 `eligibleByte` 时传入可更新的字节引用和只读资格字节。仅当正文含独立标识符 `again` 时增加 `bool& again` 形参，逐位和连续派发均传入同一续轮标志。
- **分段共享**　发布平面与同步方式确定后，外提节点的字段类型、顺序与维度、段签名、各段正文和父调用序列完整匹配时才合并。全组至少两个槽，至多 1024 个变化列。每组按需声明一个 `GRHSharedFrame_G`，逐行新建局部帧，依次将同一只读参数行和帧传入各段。未命中或需要额外分层调用的节点沿用独立段。分段和解码器槽不参与跨槽稀疏重排。
- **跨池步长**　若不能直接复用常差列，且新下标上界和已有下标列的编码上界均不超过 32 位，逐行验证两列相对各自最小值的增量。新列增量始终为前列增量的 2、4 或 8 倍时，用减去编码最小值的已有列乘该倍数再加新列最小值。例 `[7, 8, 9]` 和 `[40, 42, 44]` 可以共用索引，第三项改为 45 则必须分列。保留线程写者和物理槽号。
- **计算函数顺序**　单线程与多线程均按批次的首次调用次序安排共享函数和未标冷的外提节点，段函数跟随其调用者。共享表只随同组最后一个派发变体写出一次。段号不参与参数表归属判定。
- **共享参数表**　常量留在函数内，相同列共用字段。数组下标之间还可复用行基址：逐行验证方向相同、无回绕且绝对差固定并不超过 `INT32_MAX`，才用基址列加减常量表示。例如 `[4,7]` 与 `[6,9]` 只存第一列，第二列为第一列加 2；`[6,8]` 仍需单独存储。该偏移规则不用于普通字面量或活动字参数。各列按最大值选最窄无符号类型。下标列减去最小值能缩小字段宽度时，存无符号差值。等值或固定偏移复用该列时，先加回各自的最小值，再恢复原类型。例如下标列 `[100000,100255]` 和 `[0,255]` 共存一个 8 位字段，值为 255 时两列分别还原为 100255 和 255。按宽度降序稳定排列。每行自然对齐，静态断言行大小等于字段总字节数向上取整到首字段宽度的倍数。例如 8、2、1 字节三列共 11 字节，行步长为 16 字节。下标还原为 `size_t`，任一 `ULL` 或超过 32 位的列还原为 `uint64_t`，其余为 `uint32_t`。
- **连续派发**　同字节内至少两个相邻同组槽且参数行号连续时，生成一次 `compute_shared_mask_J` 调用。无快照依赖时，将 `pendingByte` 右移到段首并截取段宽，非零才调用，循环按最低置位索引首行起的行表并清位。依赖快照时传入段首位、原位段掩码、首行指针、快照和资格，每次从实时快照取段内未执行的最低位，先标记再执行，允许向前唤醒。例如位 2、3 对应行 8、9，位 2 唤醒位 3 后，位 3 用行 `8+(3−2)`。稀疏规划后不足 1200 字节的内联孤立槽保留原正文，其余孤立槽调用 `compute_shared_J`。各组只生成实际调用的函数，完全未调用的组省略参数声明和表，表定义附在最后一个变体。
- **多目标通知**　无实时快照和续轮依赖的 `compute_shared_mask_J` 中，连续两条以上 `active_[i] |= -b & M` 共用同一变化位 `b`，且下标或掩码依赖参数行时，仅在 `b` 非零时合入掩码。单值提交还要求紧邻的 `dst = next` 与判变目标相同，才把存储也放进守卫。组变化位只控制通知，各单元写入仍保持顺序。例中 `b = (next != dst)` 后，`b=0` 时跳过同值写入和两个活动字节的读改写。
- **共享标签比较**　上述循环用 64 位掩码时，将 4 至 8 个 `(tag[i] == query) & valid[i]` 的私有按位或链打包。标签和有效位是同一只读字节池中的固定下标，`query` 是行内字节。每个被移除的临时量只有一个消费者。循环前构造两个八字节向量，不足八项时补零。每行广播查询字节并行判等，只取各有效字节的最低位。例如标签 `[3,7,3,5]`、有效字节 `[0,1,2,1]` 对查询 3 得零，对查询 7 得一。池内有写、地址逸出或标签按行变化时保留逐项比较。
- **只读选择条件**　共享标签比较允许辅助条件从同一池读取单个字节，按行变化的下标只在原选择位置求值。只接受直接的非零测试。写入或地址逸出仍阻止提取。
- **共享结果缓存**　对未分段的共享掩码行，单个字节池中至少 512 个不同的只读位置、至多 16 个区间、合计不超过 1024 字节且至多 8 个标量结果时，可缓存直线计算。下标由参数列加固定偏移或常数给出。同一列同一偏移只计一次。池号、临时变量编号、参数列号及共享组号仅用于引用和检查相等关系。同列相邻读取相距不超过 8 字节时计入一个区间。所有区间须与该池的输出区间互斥，行参数只能用作计算的读取下标。状态读取、写端口、外调、控制流、续轮或无法证明的语句保留原循环。模型实例内按组分配 128 项直接映射表，总预算 1 MiB。完整的 64 字节块参与折叠，不足 64 字节的独立区间以至多前 8 字节参与混合。必须至少有一个完整块。散列只选表项，命中需逐字节核对所有区间，含尾部。例如两个键只有最后一个字节不同，即使散列相同也须重算。命中时仍按原顺序比较目的值、写入和更新活动位，包括当前字节内的前向唤醒。缓存不参与快照。
- **成组字节写**　同一共享行中 16 个相邻的单字节数组写使用同一变化标志、同一数据掩码，且使能、来源和目的按同序连续递增时，可同时更新。使能与来源是只读字节池，目的为独立状态池。利用实际参数列的上下界验证两段输入和目的数组的行、列范围，缺少界限则回退。逐字节计算 `D = ((value & mask) ^ old) & -(enable != 0)`，存入 `old ^ D`，将任一差异非零并入原变化标志。以 `old=[4,5]`、`value=[7,8]`、`mask=3`、`enable=[0,2]` 为例，得到 `[4,0]` 且变化位置位。短尾及不连续写保留逐项处理，后续整行写保持原优先级。
- **整字节连续派发**　同批同门的至少两个完整字节均为同组连续参数行且无快照依赖时，调用前以 `hasByteActivity<N>(first)` 检查从第 `first` 字节起的 `N` 字节，超过 32 字节用 `hasByteActivitySpan(first, N)`。用 `memcpy` 读无对齐要求的整数并按位或，尾部可重叠，不越界。全零时跳过，否则 `compute_shared_bytes_J` 逐字节读取并清零，再从低位到高位执行。抵达对齐的完整 8 字节时可跳过全零字，前字节对后字节的唤醒保持可见。若对齐字的两端均未切断共享区间且字内有多个派发入口，保留整字检查。字、区间和字节检查提示非零为低概率，活动字节内逐位判断不作概率提示。
- **稀疏派发**　同一字节内同组行连续、位号不连续时，只有被跨越的运算与前移槽不涉及快照、外部效果或读写冲突才可合并。逐一跟踪规范化键中下标和字面量的列号，按池名和第一维常数下标判别存储冲突。任一槽写状态时也检查状态池。无法解析为单个常数下标时与整池冲突。例如前移访问 `grh_storage_8[42]` 可跨越 `[0]`，不能跨越 `[42]` 或 `[i]`。`compute_shared_sparse_J` 按置位从低到高执行，每位用 3 位选择相对行号。例如位 0、2 的掩码为 5，行号映射为 64，分别取首行与下一行。

- **做什么** 按字号升序调用有待执行槽的字入口，从假开始合并各字的续轮请求，空 Compute 直接返回假。旧模式的 `p_compute()` 归约 `changed`。`event-two-layer` 的 `p_compute(bool has_event)` 归约 `again`，用本轮 `has_event` 计算各字的 `eligible`，仅在批内需要时透传给批入口。
- **何时适用** `schedule.compute` 从零分配槽，除 `gsim-byte` 外，槽 `i` 对应 `active_[i / 64]` 的 `i % 64` 位。`active_` 按 `schedule.nodes.size()` 向上取整为 64 位字数组，空槽为零长。`setActive(i)` 置该位，动态计数时经 `countActive`。资格掩码和扫描形态依 P-25。选中槽先清位再执行，资格关闭时保留活动位，在本轮被唤醒且有资格的靠后槽可立即执行，已越过的槽若被重激活则留待下轮。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 普通 `switch` | 当前活动字与 `eligible` 相交非空才调用。取最低置位，按位分派并收窄后续扫描范围，通过 `bool& changed` 返回续轮请求。 |
  | 局部活动字 `switch` | 初始 `pending = active_[w] & eligible`，无条件放行的满字直接用 `active_[w]`，入口省去 `eligible`。每次从本地字重算更晚的待处理位，出字时写回。事件模式中普通成员与解码族对当前字的通知均更新 `activeWord`，普通 `switch` 更新 `active_[w]`。Compute 入口归约各字的 `again`，旧模式归约 `changed`。 |
  | `switch` 的直接分派值为 1 | 保留字入口、字存储及节点内联形态，按槽号升序逐位测试当前活动字，有门时叠加入口计算的 `eligible`。直接条件分支进入节点正文或叶函数，槽执行数及顺序与位图分派相同。 |
  | `switch` 的直接分派值为 2 | 每次从当前活动字、资格掩码和剩余槽范围的交集中取最低置位。按槽号经平衡二分条件分支进入节点正文或叶函数。执行前清位，执行后重新读取活动字，扫描范围只包含更晚的槽。空交集结束扫描。 |
  | `straight` | 按 8 槽一组，跳过空组并升序逐位测试当前活动字。带门槽叠加 `eligible`，分片及组守卫走 P-25。`event-two-layer` 的非空字索引也按至多 8 字一组展开为升序判断，组与字入口都读取当前索引。执行后仅清除已经为空的字对应的索引位。按原事件域和叶批次切分，续轮通过 `again` 或 `changed` 合并。 |
  | `gsim-byte` | 仅 `event-two-layer`。`Impl` 首成员为 64 字节对齐的活动存储，逻辑字节数补齐到整字。单线程槽 `i` 位于 `active_[i / 8]` 的位 `i % 8`。多线程使用任务专属的物理字节 `byteIndex(i)`，位号仍为 `i % 8`。同域组共享事件门，混域组先过滤资格。仅在合格位非空时建立快照、清除入选位，随后按位序执行。其余位留在活动数组。分批和返回值见 P-25，发布见 E-19。 |
  | `gsim-byte` 内联与分批 | 默认将正文不超过 32 KiB 的未分段箱嵌入分派批。按 64 KiB 源码预算在活动字边界分批，单个字可超预算。显式内联限制及动态计数的小箱判定见 P-25。可用 `GRHSIM_EMIT_GSIM_BYTE_NODE_BUDGET`、`GRHSIM_EMIT_GSIM_BYTE_BATCH_BUDGET` 设置字节数；整机入口仅在该派发模式下将两者传入 `--event-staged-gsim-byte-node-budget`、`--event-staged-gsim-byte-batch-budget`。 |
  | 多线程 `gsim-byte` | 每个任务只扫描自己的连续槽区间，共享边界字节和未证明有序的跨任务发布使用 relaxed 原子操作。原子置位跳过零掩码，其余用一次 `fetch_or`，回边用返回的旧值判断是否新增续轮位。例：任务在槽 5 结束（不含 5）时，首字节最多清除低 5 位，唤醒槽 5 写回共享字节。任一外部置位者必先于或后于消费者，故完整归属同一任务的字节可在该任务内普通读写，完整字跳空检查不得包含共享边界或跨越等待。共享行和批不跨任务。只在首批前等待，若有其他线程依赖该步则在末批后发布。标志和脏位先读后置，汇合后由主线程消费。 |
  | `gsim-byte` 跳空 | 同一外层门内连续且对齐的完整 8 字节在到达该字时用 `memcpy` 读 64 位，全零即跳过。非零时仍逐字节重读，使后续字节能收到前序通知。非计数的整字单批把检查放在调用前，相邻同门批复用门。其他首字节对齐的非计数批在调用点用 `hasActivity<Words>(word)` 对连续 `Words` 个 64 位字按位或查零，首字下标为 `word`，末字按零填充。批内仍按门和实时活动字判断，部分字或跨门字按字节扫描。动态计数不做调用侧跳空。 |
  | P-25 同门连续对齐批组 | `hasActivity<W>(start)` 读取首字号 `start` 起的 `W` 个字。全零时首批不会执行，也就不能唤醒后批。非零时逐批实时重读。例如覆盖字 0 至 7 的八批先测 `hasActivity<8>(0)`，批 0 刚置位的字 2 仍由批 2 消费。 |
  | `gsim-byte` 关闭动态计数、性能计数和状态采样 | `p_compute(has_event)` 在 `p_compute_event()` 和 `p_compute_top()` 间选择。前者按原顺序调用全部合格批，后者只为含 `⊤` 的批建立调用和连续字粗筛，无此批直接返回假。需要事件实参的批分别传真、假。任一诊断选项打开时仍由原入口判断 `has_event`。 |
  | `gsim-byte` 批首对齐 8 字节且没有 `⊤`，未开启动态计数 | 先判断事件再查活动字。同门批判 `fired(G)`，混门批在分离的事件路径按槽序去重并合并 1 至 8 个脉冲子句，超出预算则直接查活动。相邻同门共用外层条件。例两门分别为 A 或 B、B 或 C 时外层判 A 或 B 或 C，批内仍按各门过滤。诊断路径同门批先判 `has_event && fired(G)`，混门批先判 `has_event`。 |
  | 非 `gsim-byte` 字调用超批预算 | 调用分批，批入口透传 `bool& changed`，见 E-06。 |

- **参数** `grhsim-partition-shape` 和 `grhsim-partition-skeleton` 接收 `-dispatch=switch/straight/gsim-byte`，默认 `switch`。`--dispatch`、`--event-staged-dispatch`、`GRHSIM_PARTITION_DISPATCH` 向两阶段传递选项。`gsim-byte` 的运行时活动单元为 8 位，通知计划继续用 64 位掩码。其余两种模式的活动单元为 64 位。`-activity-word-registers`、`--activity-word-registers`、`--event-staged-activity-word-registers`、`GRHSIM_PARTITION_ACTIVITY_WORD_REGISTERS` 直接 pass 默认 0。`-inline-limits`、`--inline-limits`、`--event-staged-inline-limits`、`GRHSIM_PARTITION_INLINE_LIMITS` 直接 pass 默认 0，动态计数关闭时可为 `switch` 开启字节预算内联，或为 `gsim-byte` 追加旧的语句数和字内预算约束。这三组选项的 GRHSIM Python 驱动缺省不转发，Make 空。`-activity-word-direct-dispatch` 及其 Make 变量 `GRHSIM_ACTIVITY_WORD_DIRECT_DISPATCH` 取值为 0（默认，位图 `switch`）、1（逐槽条件分派）、2（置位槽二分分派），适用于 `switch`。内联和局部字跨调用方式见 P-25，续轮和动态计数参数见 E-19、E-09。
- **例子** 唤醒槽 65 → 置 `active_[1]` 的 bit 1。若字 1 选局部活动字 `switch` 且是无门满字，在该字非空时执行 `changed |= compute_word_1(pending);`，其余字的请求仍可经此标记累计。值为 2 时，若槽 65 执行中唤醒槽 64 和 68，槽 68 可在本轮分派，槽 64 的置位留到下轮。
- **代码位置** `lib/transform/grhsim-emit/skeleton.cpp` · `addActivity`、`addByteActivity`、`addCompute`、`addLegacyComputeWord`、`addSwitchComputeWord`、`appendSetBitDispatch`、`addStraightComputeWord`、`addGsimByteCompute`、`emitSharedHelpers`、`guardSharedPublications`、`packSharedTags`、`addByteGuards`、`addByteNode`、`indexStraightRun`、`splitBody`、`addPublicApi`、`ActivityPlan::markActive`；`include/transform/grhsim-emit/shape.hpp` · `activityWordBits`。
- **相关代码** `lib/transform/grhsim-partition/skeleton.cpp` · `buildActivityPlan`、`planComputeWord`。

### E-09 运行时计数与快照

- **做什么** 在求值、活动位和实际写入的固定位置插入计数，并为动态计数模型写出可按节点 ID 解读的快照与节点表。
- **何时适用** 总是生成 `PerfCounters` 和 `perf_counters() const`；`!elidePerfCounters || dynamicCounts` 时保留 `perf_`，否则访问器返回 `{}`。动态计数的 shape、skeleton、emit 选项须一致，启用时关闭局部活动字和 `switch` 的字节预算内联。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 保留性能计数 | 每次求值进入时自增 `evalCount`，每轮自增 `totalRoundCount`，零基轮 0、1 分别计入 `round1Count`、`round2Count`。选中槽清位后、运行正文前累加 `computeBatchExecCount`。写口实际改变目标才累加 `touchedWriteCount`，标量同时累加 `touchedScalarStateCount`，多叶写只计一次。初始化在运行时复位后清 `perf_`；兼容字段 `commitBatchExecCount`、`commitEnableWordSkips`、`commitShadowExecCount` 值初始化为零。 |
  | 动态节点计数 | 为每个节点分配执行和变化两项计数。实际执行 Compute 节点时，按节点 ID 增加执行数，用局部 `grh_count_changed` 累加本次是否发生变化。变化包括有 Compute 节点且实际写入对应持久存储的值发生变化、实际改动的非 NBA 状态写以及解码选中槽的变化。初始化在存储初始化后清两数组和两项置位计数。 |
  | 动态活动计数 | `countActive(word, mask)` 按 `popcount(mask)` 统计尝试，按 `popcount(mask & ~active_[word])` 统计 0→1 变更，再把 `mask` 或入活动字。`precise` 返回新增位掩码供后向判定，`legacy` 返回 `void`。 |
  | `gsim-byte` 动态扫描 | 计数单位仍为活动字节。在门内跳过全零字时 `grh_count_scanned_words_` 加 8，非空和合格计数不变。非零字逐字节统计扫描、原始非空与资格相交非空。同字节后继进入快照的位单独计尝试和新增，剩余掩码交给 `countActive`。 |
  | 动态观察与保存 | 模型构造时读取路径及对齐环境。求值收敛且 `endEval()` 正常返回后观察。路径非空、`evalCount >= offset` 且 `(evalCount - offset) % stride == 0` 才保存；周期为 `(evalCount - offset) / stride`。周期 0、8000、24000 分别写 `.0.bin`、`.8000.bin`、`.24000.bin`，周期 1 或能被 250 整除则另写 `.latest.bin`。析构同样通过路径和对齐检查后尝试写 `.latest.bin`。 |
  | 快照文件 | 本机字节序的 `uint64_t` 序列，七项文件头按版本 1、数组长度、周期号、eval 总数、轮总数、置位尝试、0→1 变更排列，再按节点 ID 依次存整个执行数组、整个变化数组。先以二进制写 `.tmp`，三段完整写入且关闭成功才改名，写、关闭或改名失败后尝试移除已打开的临时文件。失败诊断见末尾校验清单。 |
  | 动态计数节点表 | 已验证且具一致计数骨架时，在模型文件前写 `dynamic-count-nodes.tsv`。旧模式保持表头 `node\tkind\toperations\top_kinds\texamples\toperation_ordinals`，`kind` 为组合／写／调用。`event-two-layer` 使用 `node\tevent\toperations\top_kinds\texamples\toperation_ordinals`，`event` 为 `top` 或 `gate`，由节点的 `sn_event` 判定，不读取旧 `Node::kind` 投影。两种格式均按箱 ID 从 0 开始排列，保留成员数、按名称排序的操作种类计数、样本及按成员顺序的操作序号。操作序号按 `graph.operations()` 从 1 起。样本依次取有有效状态声明的读写或调用（调用优先用 `name`，无属性用操作显示名）、具有命名符号的结果或操作，最后按成员显示名补齐。制表、换行、回车换成空格后去重，至多 3 项。`logperf_counts.py` 同时读取旧 `kind` 和新 `event` 表头，快照数组继续以箱 ID 索引。写流诊断见末尾校验清单。 |

- **参数** `-dynamic-counts`、`--dynamic-counts`、`--event-staged-dynamic-counts`、`GRHSIM_EVENT_DYNAMIC_COUNTS` 默认 0。`-elide-perf-counters`、`--elide-perf-counters`、`--event-staged-elide-perf-counters`、`GRHSIM_EVENT_ELIDE_PERF_COUNTERS` 默认省略计数（1）。动态计数强制保留。其余情况按显式参数，0 保留、1 省略。未指定时驱动的 `-DWOLVRIX_GRHSIM_PERF=1` 令 shape 和 skeleton 都保留计数。运行时 `counts.path` 默认空，`counts.offset` 默认 0，`counts.evalsPerCycle` 默认 1。无参构造可用 `-gen-counts-prefix` 和 `-gen-counts-stride` 预设；显式构造使用传入值。
- **例子** 在路径前缀 `run/counts`、offset 为 98、stride 为 2 时成功收敛到 `evalCount=16098` → 周期 8000，同次写 `run/counts.8000.bin` 和 `run/counts.latest.bin`。
- **窗口采样** `GRHSIM_EVENT_SAMPLE=1` 给形态规划和发射 pass 传 `-sample-state=1`，两处默认 0，取值须一致。开启时从求值入口选择普通调用路径或采样调用路径，后者记录化简图对象的窗口期初值、取值变化、守卫通过的写入及外部调用。稳定对象键、位宽及未覆盖原因写入 `sample-objects.tsv`。关闭时沿用原模型文件。
- **窗口参数** `sample.path` 指定二进制记录路径，空路径关闭运行时记录。`sample.start` 的零基起始周期默认 0，`sample.length` 的窗口长度默认 0，`sample.count` 的窗口数默认 1，`sample.interval` 的起点间隔默认等于长度，非空窗口要求间隔至少等于长度。`sample.evalsPerCycle` 默认 1，独立 ROB 回放传 2，先低相位再高相位。
- **窗口内终止** 进入 `$finish`、`$stop` 或 `$fatal` 时先写调用记录，再以 `T` 刷出当前未收敛的求值。正常收敛以 `X` 结束并包含期末状态。
- **代码位置** `lib/transform/grhsim-emit/skeleton.cpp` · `addActivity`、`takeComputeBody`、`addPublicApi`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`、`ActivityPlan::markActive`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::publish`、`Lowering::write`、`lowerDecoder`；`lib/transform/grhsim-emit/passes.cpp` · `writeDynamicCountMetadata`、`EmitPass::run`；`lib/emit/grhsim-emit/writer.cpp` · `renderDynamicCounts`、`renderApi`。
- **相关代码** `lib/transform/grhsim-partition/shape.cpp` · `planShape`。
- **采样代码** `lib/transform/grhsim-emit/shape.cpp` · `planSamples`；`lib/transform/grhsim-emit/skeleton.cpp` · `addSampling`；`lib/emit/grhsim-emit/window_runtime_text.hpp` · `Runtime`；`lib/emit/grhsim-emit/writer.cpp` · `writeModel`。

## 超节点函数体里的操作映射

### E-10 标量字面量与运算

- **做什么** 将标量字面量、赋值和运算映射到宿主表达式，按已定工作宽度解释操作数，再按结果类型发布。
- **何时适用** 普通运算路径消费操作数存储值，局部替换和投影优先。二元算术、逐位和比较的 Logic 路径由左操作数类型触发，两侧都有符号才按源宽解释符号。非 Logic 左操作数直接使用宿主二元运算符。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | Logic 字面量 | `'1` 填满目标宽度，`'0`、`x/X/z/Z/?`、`'x/'X/'z/'Z` 直接为零，其余先设符号、调至目标宽再清未知位。≤64 位发十六进制 `ULL`，更宽的值先把非零的 64 位字转为目标类型，再左移相应的位数并按位或合并（全零时转换为目标类型）。带形状常量依分图选零初始化、同叶填充或逐叶列举 |
  | String、Real 字面量 | String 保留字节长度，转义引号和反斜杠，不可见 ASCII 字节用三位八进制。Real 要求 `from_chars` 消费完整文本 |
  | `event-two-layer` 的 String 常量和纯 `assign` 别名 | 消费点引用带字节长度的只读 `std::string_view` 字面量。箱内、跨段、跨箱及跨相位都无需为该值声明存储或发布变化。Shape 保留定义运算的顺序标记。动态 String 仍有所有权，动态 `mux` 以视图统一分支类型后将所选内容写入结果 |
  | 标量 `assign(x)` | 有符号 Logic 源扩宽前按源宽解释符号，2 位以上用精确宽的有符号 `_BitInt`，1 位源用 `-static_cast<int>(x)` 得 0 或 −1。改变数组布局的赋值用 E-11 的位段投影 |
  | `add/sub/mul`、逐位 `bitAnd/Or/Xor/Xnor` | 采用宿主算符，Logic 工作宽取两个输入和结果宽的最大值，使用无符号承载（至少 32 位），XNOR 在 XOR 后取反。非 Logic 二元直接发算符，含 XNOR 分支对应的 `^`。`bitNot(x)` 直接发 `~(x)` |
  | Logic `div/mod` | 和算术同取最大宽，双方有符号时再加 1 位并保留有符号，容纳最小值除以 −1。以转换后的除数护零，零给结果零。无符号运算宽度至多 64 位时，两个操作数按值各求值一次。被除数小于非零除数时商为零、余数为被除数，其他情形直接求商或余数。最大宽恰为 131072 位时，有符号路径使用 `signed _BitInt(131073)` |
  | Logic 关系比较 | 工作宽为 `max(左宽, 右宽, 1)`，无符号承载至少 32 位，有符号工作宽至少 2 位，按源宽解释符号。`eq/caseEq/wildcardEq` 共用 `==`，`ne/caseNe/wildcardNe` 共用 `!=`，`lt/le/gt/ge` 发对应关系运算符 |
  | 从旧检查点生成的无符号比较 | 沿用 S-12 的二态无符号零边界规则，`x < 0` 与 `0 > x` 直接发布零，`x >= 0` 与 `0 <= x` 直接发布一。发布目标和变化通知保持不变。 |
  | `logicNot/And/Or` 与归约 | `logicNot` 用 `!`，`logicAnd/Or` 对已存两值分别判非零再用短路算符。AND/NAND 与全一掩码比较，OR/NOR 测非零／取反（有形状用 `any`）。XOR/XNOR 的无形状标量在 2 至 256 位时，将源转为宽度向上取整到二次幂的无符号 `_BitInt`，取 `__builtin_popcountg` 的低位。该范围与从 1 起倍增位移、严格小于源宽时执行 `bits ^= bits >> shift` 后取最低位一致。其余宽度沿用移位归约，XNOR 最后反相 |
  | 结果发布 | 有形状直接转发，无形状非 Logic 转目标类型。Logic <64 位掩码后转换，≥64 位直接转换为目标类型。对无形状且 ≤64 位的 Logic，已证表达式位宽在 0 到结果宽之间（含端点）时只转换 |

- **参数** Logic `mul/div/mod` 的两个输入和结果的最大宽度超过 131072 位时，生成器报错。该检查先于有符号除法和取余的额外加位。普通状态和逐位运算可以超过此宽度，编译器宽度要求见 E-02。位段投影和拼接的展开预算见 P-16。
- **例子** `UInt<8> div(a,b)` → `static_cast<std::uint8_t>(grh_runtime::udivFast(a, b) & 0xffULL)`（`a,b` 在运算前转为 `std::uint32_t`）。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`Lowering::publish`、`hexWord`、`quoteCpp`、`stringView`、`literal`、`parseBits`、`uintType`、`mask`、`clean`、`signedValue`、`logicValue`、`condition`、`largeWidth`；`include/transform/grhsim-emit/shape.hpp` · `nativeWidthLimit`；`lib/emit/grhsim-emit/runtime_text.hpp` · `udivFast`、`umodFast`、`any`。
- **相关代码** `lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`accountArithmeticWidth`。

### E-11 位段提取和组装

- **窄叶打包**　x86-64 且编译时支持 BMI2 时，`uint8_t` 叶的有效宽度为 1、2、4、8 之一且起点落在叶首的完整 64 位块，每八个叶用一次并行位提取或存放。例如宽度 2 的掩码为 `0x0303030303030303`。写入与旧值相或，保留相邻位；部分块、非对齐和其他目标仍逐叶处理。与完整字读取相同，小端原生宽整数在对齐写入 64 位时以 `memcpy` 读旧字、或入新位并写回，不改动其余字。

- **做什么** 按源位段和目的偏移发移位、投影或位段复制，生成切片、拼接及重复位串。
- **何时适用** 消费给定的类型及布局。局部替换、局部投影优先，数组与元素布局及拼接形态见分图表。位串结果按 E-10 清理。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `shl/lShr/aShr/sliceDynamic(x,s)` | 左移上限取源与结果宽的最大值，右移及动态切片取源宽。`s < 上限` 时移位，等于或超过上限时结果零，只有有符号源的 `aShr` 按源符号给全一或零。若位移宽 <32 且 `2^位移宽 ≤ 上限`，省守卫 |
  | 动态移位的宽值转换 | 守卫用原位移量作比较，移位表达式将位移量转为 `unsigned`。有符号算术右移先按源宽解释符号 |
  | 超宽局部左移 | 二态算箱中源和结果同宽、至少 8192 位的原生整数，位移量不超过 32 位且源是可寻址值时，可用不内联的 `wideShiftLeft` 直接写局部结果。保留越界归零；有跨箱发布或输出通知时仍走普通表达式。分段帧槽也可作为可寻址值供按字读取的静态切片使用。 |
  | `sliceStatic(x, sliceStart)` | `sliceStart ≥ 源宽` 或 `sliceStart ≤ −结果宽` 直接给零。重叠时，位串非负起点右移。若源为 65 至 131072 位的二态宽整数简单左值，起点非负，且结果为二态 1 至 64 位标量，`loadBitIntLimb` 读取所在 64 位字，跨界时合并下一字，仅保留与源重叠的位。例如从位 60 取 8 位，拼接字 0 高四位和字 1 低四位。负起点把源视为无符号，扩至两宽的最大值后左移，必要时收窄 |
  | `loadBitIntLimb(src, byteOffset)` | `src` 按常量引用传入，偏移以字节计。小端路径从对象内复制固定的至多八字节，即使偏移来自参数表也保持固定长度。若尾部不足八字节，读对象末字再右移，起点越过对象直接返回零。例如 16 字节对象偏移 13 时从偏移 8 读取并右移 40 位。切片仍按源有效位屏蔽填充。 |
  | 无形状 ≤64 位 Logic `concat`，全部叶为 `Shift`，折叠后至多 8 项 | 合并相邻相同一位值，已知二态零仅推进偏移，全零则发 `0`。普通项在无符号工作类型中移位后一起按位或。例 `concat(a,b,b,c)` 中一位 `b` 重复两次，对应 `((0 - Wide(b != 0)) & 3) << width(c)`。其余拼接沿用下列分组或平铺路径。 |
  | 静态切片有数组源或目标；`assign(x)` 改变存储形状 | 切片取源起点 `max(0,sliceStart)`、目的起点 `max(0,−sliceStart)`，位数取双方剩余宽的最小值。赋值若两端均为相同总宽和叶宽的数组则直接转发，否则起点均为零，按公共长度原生投影（≤64 位标量与 ≤8 位叶数组之间最多 64 叶，一般为 16 叶），或清零目的后调用 `copyBits` |
  | 位串 `concat(msb,…,lsb)` | 平铺从零开始由低位实参向高位实参累加，实参转目标无符号宽并左移已累积的宽度后按位 OR。平铺的数组实参在目标总宽和源叶宽均 ≤131072 位且源叶数 ≤16 时发原生投影。满足 P-16 位条件时按最多 16 位分组，组内用 32 位无符号暂存再并入结果；`WordGroups` 用 64 位暂存。字节派发且有至少 256 个实参时，复用标量掩码屏障隔离已拼完的字，避免编译器将字间归约重新向量化；`PairTree` 以相邻两项的总宽合并并传递孤项 |
  | 元素形态的 `concat` | 先落实已选的重复叶填充。平铺 `concat` 和 `arrayCreate` 在零初始化后跳过已知全零的二态常量，仍按原宽前进。其余同叶宽且偏移对齐时，重复 8 次及以上的同一标量由 `std::fill_n` 写一段，其余标量写槽、数组用 `std::copy`，P-16 选中 `NativeInsert` 时每步取源剩余宽、当前源叶和目的叶剩余宽三者最小值，右移取位并掩码，转目的无符号运算类型（宽叶为 `unsigned _BitInt(W)`）后左移并 OR 到零初始化的叶。例如 14 位实参从 16 位叶的位 11 开始，低 5 位和高 9 位分别落在相邻两叶。平铺到 65 至 131072 位数组叶的至少 1,024 个单比特拼接实参按高位到低位插入，位域互不重叠，缩短编译器向量化搜索。其余调用 `copyBits` |
  | `copyBits(dst,dstLeaf,dstStart,src,srcLeaf,srcStart,count)` | 两个宽度参数是叶宽，两起点和位数均以位计。源界外视为零，每批最多 64 位，跨叶拆开、尾段掩码后按位 OR 写进已准备且范围足够的目标。数组转为动态长度 `std::span`，同一叶类型的不同数组长度共用复制循环。`getWord`、`putWord`、`stateWord` 在进入循环前一次取得起始叶和叶内位，后续每步若未结束必已耗尽本叶，直接转下一叶的位 0 |
  | `replicate(x,rep)` | 结果为 ≤64 位标量时，重复一位值用无符号谓词掩码截到结果宽，其余窄值先清理源位宽再乘以重复因子。例如 `replicate(4'ha,3)` 用 `0xa * 0x111` 得 `0xaaa`。更宽结果从零累加，先将源转成与结果等宽的 `unsigned _BitInt`。循环 `0 ≤ i < rep`，把 `x` 左移 `i*源总宽` 后按位 OR。整数 `rep` 与源宽均为正，乘积须可由 `int32_t` 表示且等于结果宽 |

- **例子** `concat(hi:UInt<1>, lo:UInt<64>)` → 65 位累加器把转成 `unsigned _BitInt(65)` 的 `lo` 并到位 0，把同类型的 `hi` 并到位 64。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`Lowering::assembly`、`scalarConcat`、`repeatBit`、`Lowering::publish`、`projectNative`、`addAssembly`、`declareAssembly`、`makeOperation`、`logicValue`、`signedValue`；`lib/emit/grhsim-emit/runtime_text.hpp` · `loadBitIntLimb`、`copyBits`、`detail::unwrapSpan`、`detail::copyBitsSpan`、`getWord`、`putWord`、`wordMask`。
- **相关代码** `lib/transform/grhsim-simplify/shape-rules.hpp` · `shiftAlwaysInRange`、`sliceHasNoOverlap`、`sameFlatArrayLayout`；`lib/transform/grhsim-partition/shape.cpp` · `inlineProjection`、`planConcat`、`planConcatLeaf`、`useRepeatFill`、`emitProducer`；`lib/dialect/grh/ops.cpp` · `ReplicateDefination::verify`。

### E-12 局部选择、替换和缓存

- **分片选择掩码**　采用字节派发时，宽度 9 至 16 位的与掩码选择用 `scalarActivityMask` 隔开各通道掩码。Clang 22 的 SLP 优化可能在复制的独热选择中混合不同通道。例如输入为 0、1、2 且独热选择值为 1、2、4 时，应依次输出 0、1、2。

- **做什么** 将局部计划给定的值别名、表达式及缓存在已定作用域内展开。普通多路选择和已简化的选择共用谓词读取。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 局部计划指定替换源 | 首先检查 `LocalMember::replacement`，命中时直接发布对应值 |
  | 局部计划指定替换表达式 | 依次识别行读投影、常量、状态单叶读和定宽位片。行读及单叶读见 E-13。位片仅接收单段 `concat`、`bitNot/And/Or/Xor/Xnor`、`mux`。非零 `part.low` 先右移，再转成对应 `part.width` 的算术承载 |
  | S-24 等常量优先链 | 对全部一位条件按位或后判非零，选择共同常量或最后的回退值。例如 `mux(a,3,mux(b,3,mux(c,3,mux(d,3,x))))` 变为 `(a \| b \| c \| d) != 0 ? 3 : x`。 |
  | 已规划的标量常量臂 `mux(c,t,f)` | `b` 为 `c` 非零的无符号谓词，工作类型在结果宽 ≤32 位时为 `uint32_t`，33–64 位时为 `uint64_t`。`f=0` 取 `(0-b) & t`，`t=0` 取 `(b-1) & f`。全一臂用对应掩码按位或并在发布时归一化。双常量取 `f XOR ((0-b) AND (t XOR f))`，仅一位不同可移位翻转，零和单一置位的组合直接移位谓词或反谓词。 |
  | `event-two-layer` 的 Event 或 Output 无局部计划 | 结果与两臂均为 1–64 位无形状二态 Logic 时用 `logicConstant` 解析两臂并截到结果宽。双常量或单零、单全一臂复用上述无符号公式，相同常量直接折叠。例如 33 位 `mux(c,x,0)` 取 `(0-b) & x`，一位 `mux(c,0,1)` 取反谓词。 |
  | `mux(c,t,f)` | 先查规范条件，可分别替换两臂。普通选择用 `?:`，条件、两臂和结果均为 ≤64 位无形状二态 Logic 且使用变量或直接槽读时，对条件加 `__builtin_unpredictable` 提示。投影表达式及其他类型用普通三目。条件仅求值一次。已有 `And/Or`、`AndNot/OrNot`、`Condition/NotCondition` 化简继续优先使用。 |
  | `mux(c,t,f)` 的 Logic 数据臂与结果布局不同 | 按 `assign` 的规则转换到结果布局。可内联时在三目表达式内按逻辑叶宽投影，例如将 11 个 4 位叶打包为 44 位，叶 0 占最低 4 位。需要 `copyBits` 时按条件分支，只转换选中的数据臂，再发布一次结果。 |
  | 普通 Compute 路径有局部计划 | 读值先解析规范别名，装载命中用缓存，否则按局部、当前阶段、Compute 顺序找存储。三处均缺时报 `Stage-three operand has no storage: …`。谓词优先读谓词缓存，其次对读值判非零 |
  | 已规划装载或谓词缓存 | 按首位置先发装载、后发谓词，通常是 `const auto grh_load_…` 和 `const bool grh_condition_…`。独立写的守卫缓存留在守卫内，分段时外层或共享守卫的缓存按寿命放入帧或片段内槽。启用来源时，独立发射的无守卫缓存记录消费者 |

- **参数** 直接 local pass 的 `-loads`、`-selects` 默认 1，GRHSIM Python 驱动与 Make 无独立转发。局部规划的其他开关见分图表。宽度、复用次数和守卫由分图规划。来源开关见 E-24。
- **例子** `mux(c,t,f)` 使用已缓存的布尔条件 `c` 和两个 8 位变量 `t`、`f` 时发射 `__builtin_unpredictable(c) ? t : f`。`c` 为真选 `t`，否则选 `f`。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`selectConstants`、`scalarLiteral`、`Lowering::arrayRead`、`Lowering::projectedRead`、`Lowering::publish`、`condition`、`cacheAssignment`、`renderSegmentStorage`；`lib/transform/grhsim-emit/shape-internal.hpp` · `Lowering::value`、`Lowering::predicate`、`Lowering::storage`。
- **相关代码** `lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`emitCache`、`lowerWrites`；`include/transform/grhsim-partition/local.hpp` · `LocalNode::canonical`。

### E-13 扁平数组读取、构造和组合更新

- **小数组单叶更新**　两层事件的组合更新按序读取使能、各轴下标和数据。在非空且按叶承载类型计不超过 4096 字节的数组上，二态标量 Logic 数据与叶宽均不超过 64 位时，用布尔按位与合并使能和未证明的界限，按 `__builtin_unpredictable` 选择新旧值。例如对 47 个字节的数组，`(en, i, d)` 的条件为 `ok = en & (i < 47)`，有界限检查时访问 `ok ? i : 0`，失效时写回原值。无条件更新仍直接赋值。分段后，长更新序列同段的无符号标量输入按首次使用顺序直接存入同类型局部数组。同一语句内若连续至少 16 个更新仅帧池或局部数组常量下标不同且各列形成非递减等差序列，则逐项验证后按原序循环执行。例如第 i 行的使能、下标、数据分别读取槽 100+i、2i、2i+1，循环内仍逐行执行相同的界限检查和选择写。

- **按字读取** `getWord(bits, width, offset)` 从叶值 `bits` 的第 `offset` 位取至多 64 位，末尾按 `width` 清零。小端原生标量在对象宽度超过 64 位时用 `memcpy` 读取覆盖范围的一或两字，避免对齐和别名问题。非小端继续按值移位，数组逐叶读取。

- **组合更新地址**　两层事件中，`combArrayUpdate` 按 E-18 逐轴折叠常量并用无符号位宽证明界内。按已索引维度算行号，行号整体乘以剩余叶数。无动态界限时只检查使能，常真使能且确定界内时直接复制。

- **做什么** 按数组形状把索引换成扁平叶偏移，读写所需的一个元素或连续叶。组合更新在结果副本上依次应用各条更新。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `sliceArray(array,i…)`、索引状态读、局部行读投影 | `sliceArray` 首项是源，后续为各轴索引；状态读的显式操作数全是索引。每轴按其后续各维长度的积换成叶偏移再求和，行投影把原行读的索引与消费操作的索引拼在一起。标量状态或无索引整数组直接读成员 |
  | 显式检查读下标 | 每轴用严格上界，`registerReadArrayPort` 的 1–63 位有符号索引使用 `min(轴长, 1LL<<(宽−1))`，其他用轴长。已知界内常量折入偏移，已证安全的索引省守卫。越界单叶给零或类型值初始化，数组行给零行 |
  | 读结果形状 | 有索引的数组状态读若目标为无形状 Logic 且宽过状态叶，从位偏移 `扁平下标*叶宽` 开始打包；其他根据计划取单叶、内联行或借用行 |
  | `arrayCreate(v0,…)` | 至少一个同类型正宽 Logic 元素，结果形状为项数接元素形状，位宽为元素宽乘项数，域与符号和元素一致。零数组中标量按操作数顺序写槽，子数组从低到高按累计宽度定位后 `std::copy`，已选重复叶时用填充 |
  | `combArrayUpdate(base,(enable,indices…,data),…)` | 从合法的 Logic 基数组复制，结果类型同基数组。`indexCounts:int[]` 非空，每项声明该组索引数。索引数可为零，上限为数组秩，组大小须可表示且各组恰好消费所有实参。使能是无符号 1 位 Logic 标量，索引是正宽无符号 Logic 标量，二态基数组要求两者均二态。数据类型匹配访问后的形状后缀，零索引时可更新整个数组 |
  | 组合更新的各组均有效 | 各组依次将 `offset` 从零按 `offset*轴长+索引` 递推，索引须都小于轴长且使能非零。标量写目标槽，子数组复制到 `offset*子数组叶数` 起的连续段 |

- **例子** 从 `UInt<8>[352][8]` 读取 `registerReadArrayPort(i,j=1)`，其中 `i` 为未证界内的无符号索引 → `i < 352 ? state[static_cast<std::size_t>(i)*8 + 1] : 0`。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::pure`、`Lowering::arrayRead`、`Lowering::projectedRead`、`Lowering::assembly`、`Lowering::publish`、`address`、`readAddress`、`readOrZero`、`cellAt`、`projectNative`、`addAssembly`、`makeOperation`；`lib/emit/grhsim-emit/runtime_text.hpp` · `loadBitIntLimb`、`copyBits`、`detail::unwrapSpan`、`detail::copyBitsSpan`。
- **相关代码** `lib/dialect/grh/ops.cpp` · `ArrayCreateDefination::verify`、`CombArrayUpdateView::CombArrayUpdateView`、`CombArrayUpdateDefination::verifyLayout`；`lib/transform/grhsim-simplify/shape-rules.cpp` · `appendReadIndexes`；`lib/transform/grhsim-simplify/shape-rules.hpp` · `foldReadAddress`；`lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`planRowRead`、`emitProducer`。

### E-14 边沿脉冲与事件门

- **做什么** 采样输入电平并发布边沿脉冲。超节点的事件表达式由 Event 相位的脉冲组成，用于 Compute 活动字筛选。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `edgeDetect(signal)` | 输入为 1 位 Logic 标量，结果为无符号二态 1 位 Logic。`sampleScope` 非空，`historyUpdate=unconditional`，每个检测器持有以 `prevInit` 初始化的独立 `bool`，初值为 1 位字面量，二态输入的历史拒绝 X/Z |
  | `edge=posedge/negedge/both` | 以 `current=(signal!=0)` 发布 `!history && current`、`history && !current` 或 `history != current`，随后无条件更新 `history=current` |
  | 旧模式的检测器列表 | 逐一取首个结果与零比较后求逻辑或，空列表为 `true`。骨架按活动字合并同门掩码，无门掩码直接并入可执行集合 |
  | `event-two-layer` 的 `sn_event` | `⊤` 的 `Shape::nodeGates` 文本为 `true`。`G` 按规范检测器列表顺序合成 `fired(G)`，逐一读取 P-15 的持久脉冲槽并求逻辑或。仅执行到的检测器更新槽和历史。E-08 用 `has_event` 限定本轮的边沿资格，跳过 Event 的轮次即使槽内仍有上轮脉冲也只放行 `⊤`。 |
  | 增量 Event 扫描 | 每块独立归约 `fired`，并入 `has_event`。本字投递过脉冲的块先记入局部 `pulseMask`，整字扫完才恢复这些位，保证下次扫描清脉冲且本次不重复执行。动态计数的 `event_total` 每次累加可扫描块数，`event_blocks` 只计实际执行的块。 |

- **例子** `edgeDetect(signal, edge=posedge, prevInit=1'b0)` → 发布 `!history && (signal != 0)` 再更新历史；以它和另一个脉冲 `p2` 作门 → `(p1 != 0) || (p2 != 0)`。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::make`、`Lowering::publish`、`condition`、`edgeHistory`、`parseBits`、`makeOperation`、`gate`；`lib/transform/grhsim-emit/skeleton.cpp` · `addCompute`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `edgeVerifier`。

### E-15 系统函数的值和求值内采样

- **做什么** 按名称发出系统函数的结果表达式。采样函数利用各操作的 epoch 在每次求值内最多发布一次。
- **何时适用** 系统函数须有非空名称和一个结果，`effect` 须符合名称及副作用策略，非纯函数要求非空的 `sampleId` 和 `sampleScope`。发射查名时去掉一个前导 `$`，以下为支持的名称。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `clog2(x)` | 非零工作值先减 1，再右移至零并计次 |
  | `sformatf(fmt, ...)`、`psprintf(fmt, ...)` | 纯函数。`Runtime::sformat` 复用系统任务的 `format`，将结果写入字符串并发布。`%m`/`%M` 使用 `RuntimeOptions.instancePath` 指定的 DUT 根路径（缺省使用模型顶层名）；存在非空 `hierScope` 时追加 `.hierScope` |
  | `countones/onehot/onehot0(x)` | 循环 `bits &= bits - 1` 到零，分别给计数、`count == 1`、`count <= 1` |
  | `isunknown/bits/signed/unsigned(x)` | 分别给二态零、输入宽度、原输入位模式（后两种） |
  | `time/realtime()`、`random/urandom()` | 前两种读取求值计数，`realtime` 转为 `double`；后两种使用运行时随机数 |
  | `fopen(path[,mode])` | 转发路径及可选模式给 `Runtime::open`，描述符见 E-04 |
  | `effect=sample`（`random/urandom/time/realtime`） | epoch 初值为 0，`beginEval()` 加求值计数。Compute 中的采样结果持久化，每次输入阶段将含采样函数的节点槽置位。仅当 epoch 与当前计数不同才先更新 epoch，再计算和发布 |

- **参数** 随机状态依次异或自身左移 13、右移 7、左移 17 的结果，重置种子为 `0x9e3779b97f4a7c15`。
- **例子** 同一 `$time()` 操作在第 7 次求值被访问两轮 → 首次在 `epoch != 7` 时将 epoch 和该操作结果设为 7，下一轮继续读该结果。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::systemFunction`、`Lowering::publish`、`sampleEpoch`、`makeOperation`、`activateSampleNode`；`lib/transform/grhsim-emit/skeleton.cpp` · `addPublicApi`、`addInput`、`addActivity`、`ActivityPlan::markActive`；`lib/emit/grhsim-emit/runtime_text.hpp` · `nextRandom`、`Runtime::random`、`Runtime::evaluationCount`、`Runtime::beginEval`、`Runtime::reset`、`Runtime::open`。
- **关联规则** 采样结果作为任务实参时，格式化见 E-16 的 `arg`、`detail::renderBits`、`detail::renderLittleEndianBits`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `functionVerifier`；`include/dialect/grh/system_function.hpp` · `systemFunctionEffect`；`lib/transform/grhsim-partition/shape.cpp` · `planShape`、`planStorageAndScopes`。

### E-16 系统任务的调用时机与输出

- **按需数据**　私有划分计划中的即时任务在使能成立后按原副作用次序求值。小表达式直接生成，大型参数表按拓扑顺序在调用方缓冲区计算。分组计数行直接读提交前状态，其他寄存器读保留原计算阶段的先读后写约束。例如旧值 7、步长 3 时，同沿打印旧值与加法结果依次得到 7 和 10，即使本沿最终清零。

- **低频任务**　Compute 关闭采样和溯源时，相同事件、脉冲和重激活方式的至多 64 个非初始即时任务可跨纯计算合并，受分段预算限制，不跨大型参数表、守卫、缓存或解码边界。先按序求纯值，再以脉冲和使能析取的按位与判断一次，冷闭包内逐项按原使能和原顺序执行，返回后只自唤醒一次。单任务沿用同一判定。其他路径关闭采样时，在事件判断之后对使能及 `initial` 的首次条件用 `__builtin_expect` 提示低概率。即时调用连同首次标记写入放在 `noinline,cold` 闭包内，自唤醒在返回后执行。`monitor`、`strobe` 仍按延迟任务处理。

- **做什么** 按门和使能调度系统任务，将任务参数交给运行时立即处理或在求值收敛后处理。
- **何时适用** 图操作数依次为事件、使能、数据，任务无结果。事件须满足来源检查，使能为 1 位 Logic 标量，名称和过程类型非空，过程类型排除 `final`。发射前去掉一个前导 `$`，支持 `display/write/strobe/monitor/fdisplay/fwrite/fstrobe/fmonitor/info/warning/error/fatal/finish/stop/fclose/monitoroff/monitoron`。字面格式属性限 `name=write` 且 `firrtl.effectKind=printf`。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 门通过且使能非零 | 执行任务正文。`initial` 另检查实例的执行位（初始化为假），在正文前置真。事件模式按调用自身事件在正文后重新激活（E-19）。 |
  | 参数个数较少／达到参数表阈值 | 短列表使用逐个 `arg` 的初始化列表，显式格式放首项。`Runtime::task` 把初始化列表转为 span。达到阈值用静态来源表、基址和描述符数组，在调用时装载。监视器对应 `showMonitor` 或 `showMonitorArguments`，其他对应 `task` 或 `taskArguments` |
  | `event-two-layer` 的 String 常量参数 | 短列表把只读视图直接交给 `arg`。参数表用守卫内的 `static constexpr` 视图和 `loadStringArgument<std::string_view>`。同一参数重复出现时复用视图基址 |
  | `strobe/fstrobe`、`monitor/fmonitor` | 通过调用守卫时注册捕获 `this` 的回调。前两种追加到本次求值队列，后两种安装或替换持续监视回调。回调才从 Output 作用域读值；`beginEval` 清队列并增计数，收敛后 `endEval` 先监视再按入队顺序执行 strobe |
  | 已安装监视器 | 以各实参的十六进制渲染或字符串、Real 的 64 位位模式的十进制文本，构造逐项带长度的快照。已启用且待首次刷新或快照变化时显示。无论启用状态均保存快照并清待刷新位。更换回调或 `monitoron` 标为待刷新，`monitoroff` 禁用，`monitoron` 启用。重置恢复启用状态并清回调、快照、队列和待刷新位 |
  | 格式与普通输出 | 首参数为 String 才用作格式（文件输出先取描述符，见 E-04）。`%%` 输出百分号，`%m`/`%M` 输出作用域（根路径，存在非空 `hierScope` 时追加 `.hierScope`），缺参数时保留格式标记。余参用默认格式，已有文本时在非 String 余参前加空格。`write/fwrite` 保持原文，其他显示追加换行 |
  | `name=write` 且 `firrtl.effectKind=printf` | FIRRTL `printf` 写入标准错误，不自动换行。普通 SV `$write` 和 FIRRTL `cover` 的命中消息仍写入标准输出。 |
  | 格式字段 | `-` 左对齐、`0` 右对齐补零，精度由小数点后数字指定。`%b/%o/%h/%x` 为 Bits 选进制，`%c` 取低字节，`%s` 由高到低输出有效字节，其余走十进制。只有有符号十进制允许负号，`%u/%t` 用无符号值。Real 的 `e/f` 用科学／定点格式 |
  | 日志和终止 | 日志加任务名前缀。`info` 发标准输出，`warning/error/fatal` 发标准错误。`fatal/finish/stop` 以 Bits 首参为退出码，缺省 `fatal` 失败、其余成功。有非空终止消息才输出，然后关闭文件、刷新标准流并退出 |

- **参数** 实参数加字面格式属性存在位达到 128 时用描述符表，空字面格式也计一项。格式字段宽度和精度的上限均为 1048576（含），Real 默认精度 6。
- **例子** `$strobe("%04h",data)` 的使能有效时注册回调，`data:UInt<8>` 在收敛后为 `0x2a` → 输出 `002a\n`。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::systemTask`、`Lowering::taskArgumentTable`、`Lowering::argument`、`condition`、`displayArgument`、`initialSite`、`makeOperation`；`lib/transform/grhsim-emit/shape-internal.hpp` · `Lowering::reactivate`；`lib/transform/grhsim-emit/skeleton.cpp` · `addPublicApi`；`lib/emit/grhsim-emit/runtime_text.hpp` · `arg`、`collectArguments`、`Runtime::task`、`Runtime::taskArguments`、`Runtime::reset`、`Runtime::beginEval`、`Runtime::endEval`、`Runtime::monitor`、`Runtime::strobe`、`Runtime::showMonitor`、`Runtime::showMonitorArguments`、`format`、`fieldNumber`、`takeField`、`renderArgument`、`detail::nativeWideLittleEndian`、`detail::renderBits`、`detail::renderLittleEndianBits`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `taskVerifier`、`validConsumerFire`；`lib/transform/grhsim-partition/shape.cpp` · `useTaskArgumentTable`。

### E-17 DPI 导入、传参与结果发布

- **做什么** 将经检查的 DPI 导入签名发为 `extern "C"` 原型和宿主调用，按 ABI 在图值与标量或压缩向量之间转换。
- **何时适用** `targetImportSymbol` 解析为 `grh.dpicImport`，方向（`input/output/inout`）、宽度、符号、参数名向量等长，类型向量为空或与其等长。参数和结果无形状，数量与种类匹配签名，Logic 还须匹配宽度和符号。过程类型非空，事件来源合法，使能为 1 位 Logic 标量。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 处理实参与结果的次序 | 图 operand 0、1 为事件、使能，此后是全部 input 再全部 inout。图结果是可选返回值、全部 output、全部 inout。宿主按原型顺序传参，调用后先发布返回值，再按原型顺序发布 output/inout |
  | 标量 ABI | input 传值，output/inout 传局部地址。单比特 Logic 用 `std::uint8_t`，其余按宿主标量类型，`shortreal` 用 `float`。String 输入用 `.c_str()`，`event-two-layer` 的 String 常量用字面量的 `.data()`，保留结尾零字节。String output/inout 的空指针发布为空串 |
  | 固定无符号桥接 | 整理成 C++ 标识符后的导入名匹配 `v_difftest_*`、`difftest_ram_read/write`、`sd_setaddr/sd_read` 时，Logic 走无符号宿主类型和标量 ABI |
  | 其他 Logic 参数，宽度 >1，且种类为 `bit` 或宽度 >64 的 `logic` | 从低字向高字用局部 `std::array<Word,(width+31)/32>`，传 `.data()`。input 打包并传 const 指针，output 零初始化后解包，inout 两步都做。 `bit` 的 Word 为 `std::uint32_t`，`logic` 用 `t_vpi_vecval{aval,bval}`，输入 `bval=0`，输出以 `aval & ~bval` 投影为二态 |
  | 使能有效时调用 | 事件模式下，带边沿调用仅在事件门及使能都成立时调用。返回值和 output/inout 结果发布到独立保持槽，其他轮次保留上次调用结果。依赖返回值的纯组合边界由 E-19 发布，私有派生值留在混箱局部。调用及结果发布之后按 E-19 追加重新激活。`initial` 将上述整个正文包入一次性守卫，并在正文前置标记。 |

- **参数** 空类型向量与缺省 `returnType` 按 `logic`，`hasReturn` 默认 false，显式调用返回标记须与导入一致。Logic 返回值不得超过 64 位。`VPI_VECVAL` 缺省未定义，此时运行时头提供 `t_vpi_vecval` 及该宏，已有宿主声明时复用。
- **宽 bit 向量** 小端宿主按有效字节数直接复制超过 64 位的二态 `bit` 参数，输入末字未用位清零。输出写入调用方指定的定宽缓冲，忽略填充位。例如 65 位参数使用三个 32 位字，末字仅 bit 0 有效。其他字节序及四态 `logic` 仍逐字转换。
- **例子** `dpiCall(target=r05_packed_logic, fire, enable, x:UInt<96>)`，签名有 96 位 `logic` 输入和输出 → 用两个三字 `t_vpi_vecval` 数组，打包 `x` 后传两数组的 `.data()`，返回后解包输出并发布。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::dpi`、`identifier`、`portableScalarType`、`signedValue`、`condition`、`initialSite`、`Lowering::publish`、`makeOperation`、`finishBatch`；`lib/transform/grhsim-emit/shape-internal.hpp` · `Lowering::reactivate`；`lib/emit/grhsim-emit/runtime_text.hpp` · `dpiPack`、`dpiUnpack`。
- **关联规则** 数组位段在 DPI 调用前后的布局转换见 E-11 的 `getWord`、`putWord`、`detail::copyBitsSpan`。
- **相关代码** `lib/dialect/grhsim/ops.cpp` · `dpiVerifier`、`verifyDpiSignature`、`dpiSignature`。

### E-18 守卫写入与状态判变

- **无订阅者的标量写**　保留原边沿、使能、掩码和写序。仅在实际通知代码及共享变化标志均为空时，允许直接赋值，合并写也可直接提交末次候选值。例 `q ← en ? q + delta : q` 在有效边沿更新，打印读者由独立的任务使能唤醒。跨箱读、输出、事件重采样、动态统计和续轮请求需要的通知均保留。无使能的调用不能按任务名消除订阅。


- **写尾通知**　仅用于未分段的两层事件 Compute 箱，排除 NBA、译码族、采样、动态计数、性能计数和来源跟踪。首写前的每个操作须可局部删除、非输入采样且无持久结果，因此前缀不能有写入、其他效果或独立发布。满足下列任一条件时，`flushBeforeClose` 把箱尾通知放在最后一次提交之后、守卫右括号之前。全失能时跳过活动字读改写。
  - 有局部计划且符合下述全失能写尾条件时，复用所有归并写使能的析取。
  - 无上述写尾时，若整个箱只有一个实际发出 `if` 的同使能写段，覆盖首写至箱尾的全部操作且无联合准备块，则复用该分支。允许单口状态与归并状态混合，归并提交也在该分支内。此路径只记录右括号位置，区间索引保持为空。例：`if (en) { 写入并累积 mask }` 后的 `active_[i] |= mask` 移到该分支内。单口选择写、短段选择写和多个独立写段均不为此新增分支。前缀若另有发布，箱尾仍须无条件刷新。

- **全失能写尾**　非分段 Compute 箱中，所有写端口均为可合并标量写，至少一个多端口有序状态，且从首写至箱尾再无其它操作时，若没有恒真使能且不同使能不超过八个，按位或其布尔谓词作为外层守卫。全假时跳过候选加载、计算、提交；任一真时仍执行原有逐端口优先级、掩码与最终判变。计数、采样或未合并时不启用。

- **区间写守卫**　全失能写尾之前至少有 6 个操作，且前缀只有可局部删除、非输入采样、无持久输出的操作时，`writeRangeGuard` 尝试提取写使能的必要条件。只穿过最多七层二态单比特与、赋值、单比特归约或以及有零臂的 `mux`。每个非外部使能都须证明同一外部无符号索引 `i` 满足 `i >= a` 和 `i < b`，常数、索引均至多 64 位。至少两个有效区间才在整箱外判断包围区间，并或入所有独立外部使能。例：`[3,8)`、`[8,12)` 加 `clear` → `(uint64_t(i)-3 < 9) | clear`。原使能、写序和掩码均保留。译码、分段、采样、动态计数、性能计数与来源跟踪路径不改。

- **联合准备**　已初始化的共享值允许参与常量单元链。分段时对依赖动态地址状态读的私有生产者保留守卫。

- **单叶选择写**　P-17 允许无分支判变的两层事件就地写，排除采样、P-19 短段以外的共享使能、表行和无外部读者、重采样或输出依赖的 32 位及以上标量。掩码须为标量。数组下标须全部为界内常量，或全数组按承载类型计不超过 4096 字节。私有生产者至多四个，仅允许输入输出均为至多 64 位二态标量 Logic 的纯计算或已证明安全的状态读，排除调用、除模、数组构造及更新。以布尔按位与合并使能、掩码非零和逐轴上界，按 E-13 钳位并选择新旧值。
- **同单元写链**　同一段中连续 2 至 8 个上述数组写，状态、常量叶偏移和发布标记（无标记时为完整通知）相同，且后续私有锥不读取目标、无外部缓存或共享准备边界时，按原序在局部变量上更新一次后提交。每段至多保留 512 次选择写，含链内各步、标量提交前的候选更新和短段内的写，避免编译器对密集存储进行高开销分析。例如原值 0，依次使能写 1 和 0，最终仍为 0，仅比较终值，不发布中间变化。每步独立作用域，保留各写口身份和溯源。

- **同组写**　P-18 同目标状态写在原守卫内将新旧值之差（0 或 1）或入 `uint8_t` 组标记并写回。P-17 允许的 `commitWrite` 在写回前执行 `flag |= static_cast<std::uint8_t>(candidate != member)`。其他提交仅在终态不同的分支内写回并置标记。

- **就地单叶提交**　`Lowering::write` 在原事件、使能、索引和掩码守卫内按 P-17 选择路径。符合条件的空通知写直接存储归一化值。命中 P-18 变化组时，在取到单元引用后按序执行 `const auto next = replacement`、`flag |= static_cast<std::uint8_t>(next != cell)`、`cell = next`，保留原掩码与越界守卫。其余通知使用直接活动字、寄存器汇聚或脏位时，按值取 `const auto next`，先求 `change_mask = -static_cast<std::uint64_t>(next != cell)`，再写 `cell = next`。标量以状态成员替换 `cell`。常使能自唤醒例外见 P-17。NBA、多叶、共享状态表回退与计数路径沿用原判变。

- **联合写数据准备**　P-19 对多个受守卫数据槽共享的纯计算或安全旧值读，在最早目标前按规范使能的析取准备一次。例如两个写口 `(fire,a,x)`、`(fire,b,x)` 依次取事件、使能、数据，共用 `if (pred(a) || pred(b)) { x = f(d); }`。使能求值和结果声明在块外，分段时由 `SegmentLocals` 跟踪实际引用并按需跨段保存。原位置保留操作占位，写口仍逐口检查使能、索引和掩码。

- **两层事件 Compute 读取**　`Lowering::value` 在标量存储上用 S-23 归一化常量生成立即数。生产者持久槽、左值、解码输入、取地址的任务参数表、延迟显示的 Output 参数、端口发布和采样仍引用原存储。常量在 P-20 中无变化列。
- **就地写简化**　`registerWriteMaskPort(fire,en,data,mask)` 的槽依次为事件、使能、数据和掩码。索引写在使能之后插入各轴下标，锁存写省事件槽。使能为常量真时省使能判断。标量掩码低位覆盖全部目标位且全一时省掩码测试、读改写及位段判变的掩码参数。写多个叶须覆盖整段。例中 8 位寄存器的 `(fire,1,d,8'hff)` 直接用归一化的 `d`。NBA 保持原路径。
- **P-18 归并**　首口或其共享段进入前用原状态初始化 `grh_next_S`，单口或 P-19 短段满足生产者限制且掩码无形状时，以 `__builtin_unpredictable(grh_en) ? grh_val : grh_next_S` 更新局部候选。其余写口在原守卫内完成数据准备后更新它。部分写计算 `(candidate & ~mask) | (data & mask)` 并归一化。例如原值 `8'ha5`，先用掩码 `0f` 写 `03`，再用掩码 `f0` 写 `40`，终值 `43`。`Lowering::commitWrite` 按 P-17 在末口或其共享段结束后提交，复用单个分支刷新写尾通知时在该分支关闭前提交。无分支且未成组时，空通知直接存储，其他情况以终值为 `next` 生成变化掩码，先存储再通知。每口保留原操作身份，提交单列并关联末口。候选跨段时登记帧槽，初始化与提交均在条件调用区间之外。
- **做什么** 将已定写口的使能、地址、数据和可选掩码映射为原地写入。先判有效写，再检查标量、单叶或连续叶范围是否变化，按写口聚合通知。
- **何时适用** Compute 写在节点事件门通过后执行，已合并的同使能写口由共享守卫检查使能。锁存写槽 0 为使能并自带掩码，其他写槽 1 为使能，剥离到 NBA 后另检查槽 0 的 `fire`（E-20）。无掩码时数据在末槽，带掩码时数据在倒数第二槽、掩码在末槽且须非零（数组掩码用 `any`）。索引数组写从槽 2 取下标至数据槽前，逐轴验上界并按行主序计算偏移。共享使能且无索引时省地址守卫。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 标量，无掩码或有掩码 | 候选分别为数据、`(old & ~mask) \| (data & mask)`。非 Logic 或不超过 64 位时归一化后用 `next != old`。Logic 超过 64 位时比较位段，数据、掩码的位偏移均为 0。 |
  | 数组，P-13 已选直接单叶 | 直接用 `auto& cell` 定位，按 P-17 选择直存、掩码通知或判变分支。 |
  | 两层事件分图，逐口生成的索引数组写 | 从每轴的 IR 操作数追溯字面常量及等宽 assign。已知非负且小于该轴长度时，把坐标乘以后续所有轴长度的乘积，计入常量叶偏移。内部无形状二态无符号 Logic、位宽 w 在 1 到 62 且 `2^w ≤ 轴长` 时省去该轴检查。动态项按各自后缀步长相加。例如形状 `[3,8,2]` 写行 `(i,j)` 的叶偏移为 `16*i + 2*j`，内部 3 位无符号 j 可免检。公开输入、双向口及其他未证界内的轴保留严格上界，表驱动写按每行实际操作数取址。 |
  | 数组，连续多叶且无掩码；数据与目标范围的总宽和 ≤64 位逻辑叶宽均相同 | 源和目的均为相同无符号承载类型的扁平叶序列。除下述短行外，总长 1～16 字节用 `grh_runtime::updateBytes<Bytes>(destination, source)`，先以 `memcpy` 读完首尾一至两个无符号字，再在不等时写回并通知一次。两字可重叠，如 6 字节用偏移 0 和 2 的两个 4 字节字。更长范围用 `std::memcmp` 比较，有变化才 `std::memmove` 整段并通知一次。整数组写从叶 0 开始，子数组写从已检查的扁平偏移开始。 |
  | 短行，`gsim-byte` 两层事件就地写，已启用精确续轮，关闭采样和计数，满足上一行的二态同宽条件且总长不超过 64 字节 | 若所有非空通知都已并入本箱活动累加字且无事件或输出标记，或统一通过本箱状态表标记发布，则在完整写条件和地址检查内先比较后用 `memmove` 覆盖。差异产生全一掩码或置位状态表标记，连同已有通知一起在箱尾发布。无通知时只复制。例：6 个 8 位叶先比较 6 字节，再复制 6 字节；相等时不增加任何活动位。 |
  | 数组，通用单叶或连续子数组、填充 | 扁平行首为已索引的行序乘剩余叶数。按数组下标取数据／掩码叶，或从标量位串按目的叶宽移位取段。剩余一叶偏移为 0，剩余多叶为 `i*目的叶宽`。Fill 的数据总宽等于目的叶宽时复用第 0 叶或低位段。叶宽不超过 64 位走归一化比较，超过 64 位走位段比较。无掩码且源叶宽等于目标宽的宽叶路径直接赋源叶。单叶立即通知，多叶累积 `write_changed` 后通知。 |
  | 位段判变，P-17 | `stateDiffers<Width,DataWidth,MaskWidth>` 的宽度分别是目的、数据、掩码的叶宽，`MaskWidth=0` 省掩码。偏移以位计。每 64 位取字、异或、按可选掩码过滤，末字屏蔽目的宽度以外的位，有差异即返回。标量界外为零，数组可按叶号跨叶取字。小端原生宽值先读至多 8 字节，非字节对齐且仍有数据时补一个后继字节，并清填充位。窄值或其他端序移位取字。 |
  | P-20 已定写批 | 两层事件模式在当前作用域直接发射，旧模式用立即调用的按引用捕获 `noinline` lambda 承载批。表形态无变化列时按固定次数循环，有变化列时从 constexpr 行表取池下标；非表形态逐句发射。两者均保持原写口顺序及来源覆盖。 |

- **参数** 写入检测无独立开关。启用性能计数时，变化的标量写同时增 `touchedScalarStateCount` 和 `touchedWriteCount`，数组写口有任一叶变化时只增一次 `touchedWriteCount`。启用动态计数且有 Compute 写者时置 `grh_count_changed`。批的行阈值（普通 8、共享守卫 2）由 P-20 选择。P-13 的 `-aggregates` 直接 local pass 默认 1。计数默认及 `-elide-perf-counters`、`-dynamic-counts` 见 E-09。
- **例子** `registerWriteArrayPort(fire,en,i,d)` 写 352 个 1 位叶的状态：在使能成立且 `i<352` 时取 `auto& cell=q[i]`，仅 `d!=cell` 时赋值并通告。若是宽度 352 的标量全写，使用 `grh_runtime::stateDiffers<352,352>(q,d,0)` 判变。
- **部分维度写入** 对形状 `[3,5,2]`，`registerWriteArrayMaskPort(fire,en,2,j,d,m)` 用两叶数据 `d` 和掩码 `m` 更新一行。事件与使能通过、掩码非零且 `j<5` 时，起始叶为 `20 + j*2`。若 `j` 也恒为 2，则行起始叶为 24。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::write`、`Lowering::groupWrite`、`Lowering::guardedWrite`、`openGuard`、`assignment`、`address`、`arrayWriteLoop`、`arrayWriteBatch`；`lib/emit/grhsim-emit/runtime_text.hpp` · `any`、`stateDiffers`、`detail::unwrapSpan`、`detail::stateDiffersSpan`、`stateWord`、`wordMask`。
- **相关代码** `lib/transform/grhsim-partition/shape.cpp` · `writeEnable`、`dataOperand`、`useBitRangeWrite`。

## 活动通知和续轮

### E-19 变化发布、活动通知与续轮

- **16 位常量组判变**　两层事件字节派发允许共享、Compute 箱未切段时，`reduceConstantChanges` 检查非状态发布组。若至少 16 项且全部是向 `std::uint16_t` 槽写入常量的标准语句，按原顺序先执行 `diff |= next ^ old`，再写回该槽。组尾只发布一次 `changed = diff != 0`。例如两个槽各自翻转位 15 时，按位或累积得到 `0x8000`，通知位为 1。组内混有动态值时保留整组逐项比较。这样可避开 LLVM 22 对长比较链做 SLP 向量化时产生的循环引用。

- **按发布者之间的依赖分组**　多线程字节派发在关闭动态计数、性能计数、状态采样和来源标注时，可将目标为其他任务独占物理字节、下标为常数的普通或写分组。按每个发布任务的调用位置数降序，放入首个与该任务两两有序的组，不能放入则新建组。依据 P-25 在各投影中证明顺序。按组内调用位置数优先给至多两组分配独立字节，使用普通或写，由目标任务依 E-08 合并。在提取共享函数前确定接收位置。共享函数的结构键保留目标数组，行参数可以传入预先确定的物理偏移。单簇的部分字节、发射时目标未知的动态索引、后向续轮判定和未分组发布保留原路径。线程归属和初始线程序不能证明发布者互斥。
- **多簇分段字节**　按 `byteIndex(slot)` 分别证明每个物理部分的发布顺序，按消费任务的槽序而非部分编号打包。若任务 A 占槽 0～4，任务 B 占槽 5～15，则 B 的第一个字节只有高三位，第二个字节有八位。两字节在物理存储中连续，可以一次合并，不能读清 A 的低五位。稀疏入口按同一部分编号检查尚未合并的通知。

- **使能保持激活**　P-14 写箱和即时任务箱在 `E` 的任一持久槽非零时对本箱执行 `active_[slot / 8] |= bitU;`。即时任务由外层统一置位，内部仍逐项检查脉冲和启用条件。字节下标与 `bitU` 分别展开为十进制常量和 `1U << (slot % 8)` 的值。此操作不设置 `again`、`need_event_` 或 `pendingByte`。私有单写组或写尾的守卫等于全部使能的析取时，将置位放在该守卫内的尾序。其他情形用 `E` 的析取保护整个箱，置位在帧声明和第一个分段调用之前，尾部发布与所有分段都在守卫内。例 `E={sel}` 且写条件为 `sel & bank_wen` 时，`sel=1, bank_wen=0` 也须置位，下一拍即能观察到 `bank_wen` 变高。全零时该箱休眠，直到集合内边界改值。若同次求值中另一个时钟要求 Event 重采样，脉冲块重访按已更新的历史清除未再变化的原检测器，另一时钟的脉冲不能打开本门。
- **相关代码**　`lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`lowerWrites`。 `lib/transform/grhsim-emit/skeleton.cpp` · `takeComputeBody`、`parseSharedBody`、`writeRangeMask`、`dirtyDispatch`。

- **连续字节发布**　仅对可同构共享的未切段两层事件 Compute 箱，`compactBytePublications` 匹配单组、非状态、4–64 个连续二态标量字节。禁止译码、外部效果、跨语句条件作用域、非标准写序或访问目标区间的其他读取。先按原序生成栈上字节，再一次比较并复制，变化位仍或入原组。例：同组顺写 `pool[8..11]` 可以批量发布；若第三项使用 `pool[8]` 则必须逐项存储。稀疏派发的别名检查对取地址的区间保守看作整池，不以首单元互异为独立证明。

- **同组发布**　P-18 组内按序存储并累积变化位。分段用 64 位局部或归约，段尾将是否非零或入帧的字节标记。箱尾先按组通知，再刷新共享活动字。仅包含有分支提交的组始终以变化位为条件执行。无分支提交和单叶写共用掩码刷新门槛。其余组最多有两个跨字调用且最多更新两行脏字时，用变化位或负扩展掩码无分支刷新，包括后向检测、脏位及重采样和输出请求。超出时保留分支。

- **状态变化掩码**　`ActivityPlan::stateChanged` 可接收 E-18 的 `change_mask`。单站点字直接传 `change_mask & mask` 给 `markComputeActive`。`gsim-byte` 关闭动态计数时，同字通知按字节更新。多线程对目标上界已知的跨字常量、变化位和累积字也逐个展开非零字节。单线程跨字常量和变化位仅在恰有一个非零字节时按字节直发。单比特用左移，多比特用负变化位与字节常量相与。单字节并集采用右移后的 `uint8_t` 累加器（含分段局部和帧）。同字节较晚且可执行的位并入 `pendingByte`，其余位写回 `active_`，仅新增后向位请求 `again`。动态表仍逐字合并。寄存器活动字、`event_dirty_`、`output_dirty_` 均按原通知位与掩码的交集累积。重采样及输出请求分别向 `need_event_` 和 `need_output_` 或入 `change_mask != 0`。例如原读者位为 4，重复写同值时累积 0，既不唤醒读者也不清除先前请求。

- **归并写通知**　P-18 每个归并状态只在 E-18 的终态提交判变后发布，复用末口对应的读者、写者、共享表和续轮掩码。例如同箱按序写 `X → 0 → X`，若初值等于终值，两个候选更新均不触发活动、`again` 或 `need_event_`。
- **做什么** 将值变化、状态变化和已执行的门控调用映射为既定 Compute 位的置位及续轮请求。共用活动行、当前字寄存器和续轮掩码由分图定好。
- **何时适用** 边界值实际变化且有活动读者、须 Event 重采样或有增量输出读者时发通知。状态实际被写改时通知。边界在既定消费者内合并同节点读取，排除非锁存事件操作的第 0 槽，只保留延迟显示或监视器在 Compute 侧的使能槽 1，格式和数据在 Output 侧读取。事件模式的边界通知排除生产箱。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 无活动目标、无重采样且无增量读者 | 普通归一化赋值。借用数组用 `std::copy`；须发布公开输出时先判变（借用数组用 `std::equal`，被观察的 Real 按 64 位表示比较）。固定点用 E-07 的迭代反馈。 |
  | P-15 增量读者 | 输入、Compute 和 Event 的共享槽按实际改值通知读者。Compute、Event 和 Output 对未观察的窄标量执行 `dirty[w] \|= (change_mask & targets)`，其中 `w` 为读块字号，`targets` 为本值的读者位。未改值时全零掩码保留原脏位。同一字的目标合为一个掩码。Event 与 Output 的跨块槽只通知该值的读块，两阶段均不写 `again` 或 `need_event_`。Output 内的前向通知不再置 `need_output_`。Compute 和 NBA 改写状态时，`stateChanged` 同时标记读取该状态的 Event 和 Output 块。 |
  | 增量解码行 | 旧行清零和新行置一时分别按行标记对应的 Output 块与端口批。未切换时不通知。对需要 Event 重采样的行，置全部有效 Event 位，包括末字掩码。 |
  | 普通边界值，Compute 或 Event 共用持久槽 | 除上文的同组发布及字节直发外，Compute 和不调用回退表的 Event、Output 对无形状、未被公开输出观察且不超过 64 位的 Logic 用负的判变结果形成全零／全一 `change_mask` 并无条件保存。其余用变化分支保存。普通内联字用变化掩码筛活动目标。回退表在判变后调用，前向表使用全一变化掩码，含后向位的表检测新增后向位。无边界的输入省读者通知，仍可发布公开输出（E-22）。动态计数只标带节点且写该值 Compute 持久槽的变化。 |
  | 关闭动态计数的字节派发，前向值回退表 | 按调用点确定发布者所在字在有序行中的位置。该字由 `publishBytes` 处理，表循环只遍历其余的非空区间，直接合入读者掩码。区间 `[first, last)` 按行内的 `(word, mask)` 对计数。例如九对中第 4 对（从 0 计）为本字时，调用 `[0, 4)` 与 `[5, 9)`。无本字时调用整行 `[0, 9)`。各调用点共享原表。后向表、动态计数和按字派发沿用原有路径。 |
  | P-18 已定聚合 | 事件模式用 `grh_active_mask_NODE_WORD` 按字累积改值的值发布和状态写通知。关闭动态计数的字节派发路径中，跨多个字节的累积字对每个动态贡献调用 `scalarActivityMask`。在 Clang x86-64 上用空汇编寄存器约束保持标量归约，避免独立变化谓词合并时漏置位，其他平台保持恒等。单字节累积与常量掩码沿用原路径。共享表行由 `grh_value_changed_` 或 `grh_state_changed_` 标记，箱尾对置位的标记发布一次。分段箱使用共享帧。同字局部寄存器路径在共享表发布前后同步。启用动态计数时，各发布点保留 `grh_count_changed`，累计额外的置位尝试使合并前后的计数一致。 |
  | Compute 箱的解码族 | 各族结果分配在 `std::uint8_t` 池的连续持久槽。按 P-22 的偏移、序号表或压缩位判定树查序号，0 表示未命中。散列槽表取候选序号后再核对完整常量，不等时返回 0。例如 64 槽且乘数为 `0x9e3779b97f4a7c15` 时，输入 5171 与 3 同槽，若该槽只收录 3 则 5171 未命中。直接槽表在无符号差值 `input - first <= span` 时查表。表项容纳从 0 到行数的所有序号，行数小于 256、65536 或更大时分别用 `uint8_t`、`uint16_t`、`uint32_t`。每族在 `grh_decode_selected_[familyId]` 保存旧序号。序号变化只清旧非零序号的行、设新非零序号的行（第 `序号-1` 行）。有活动字才生成读者表。各行读者数相同且非零时按固定步长定位，步长为 1 时直接按行查表。其余保留行偏移，无边界的行为空。表按需携带 `backward`、`resample[]`，有输出记录的结果按 E-22 生成即时镜像或置脏位。动态计数置 `grh_count_changed`。 |
  | `gsim-byte` 解码族的公共通知 | 若所有行具有完全相同的非空有序读者表，且无反向通知、重采样、动态计数或输出更新，序号变化时先按原顺序执行两次条件写，再对公共表通知一次。假设每行均通知 `(字 0, 掩码 0x41)`，序号 1 → 3 时清第 0 行、设第 2 行，再按原规则处理同字节实时补位。序号 0 → 3 只设第 2 行并通知一次。序号未变时不写也不通知。 |
  | `event-two-layer` 解码族的当前活动字通知 | `LocalSwitch` 对 `word.index == publisherWord` 调用 `activateBackwardInWord(activeWord, word.mask, word.backward)` 或直接将 `word.mask` 并入 `activeWord`，跨字通知更新对应 `active_` 项。`LegacySwitch` 全部更新 `active_`。各族通知与同箱普通成员共享活动字及 `again`、`need_event_`，后向掩码和重采样沿用下列规则。 |
  | `gsim-byte` 非计数通知 | 直发和 `change_mask & C` 用目标常量作掩码上界，箱尾及解码族用各行目标的并集。共享表跳过发布字，在调用处单独发布该字。对同字上界非零的字节分别更新。仅当上界包含同字节后继时，才把实际命中的合格后继并入快照，其余写回活动字节。按更新前的字节检测新增后向位。多线程把上界已知的跨字通知按非零字节展开，沿用各字节的同步证明。单线程只直发跨字单字节累加器、单非零字节的变化位通知及单非零字节常量通知。其他情况用 64 位合并。 |
  | 多缓存组的非原子字节置位 | 已证明独占或有序的 `Sync<false>::orByte` 在掩码为零时返回旧字节，不回写。例：原值 `0x24`，掩码 `0` 时返回并保留 `0x24`，掩码 `0x03` 时返回 `0x24`、写入 `0x27`。原子通知及反向通知的同步条件不变。 |
  | 就地写或 NBA 改变状态 | 按 `readers OR (writers & ~self)` 唤醒，写者兼读者时保留自身。仅写者所在字应用 `keepMask`，其余用全一掩码，内联零掩码省略。NBA 无 Compute 槽，保留全部读写者。多叶先聚合判变（E-18）。 |
  | 带自身边沿事件的 DPI 或系统任务实际执行 | `event-two-layer` 在该调用的执行守卫内置自身活动位。DPI 先执行和发布结果，再置位。`initial` 只用一次性标记。重新激活只为下一拍留位，两个续轮信号均不受自身置位影响。旧模式按箱门和原续轮规则处理。 |
  | `effect=sample` 的系统函数所在 Compute 箱 | `p_input()` 在每次 `eval()` 置位，混箱沿用节点内的采样 epoch 守卫。 |
  | `event-two-layer` 的 `again` | 跨字内联、箱尾累加、同字 `activeWord`、共享值表和共享状态表均使用 `again \|= (mask & againMask & ~previous) != 0`。Compute 的 `againMask` 只含截至发布槽的 `⊤`，NBA 包含所有目标中的 `⊤`。 |
  | `event-two-layer` 的 `need_event` | `p_input()` 判变后记录直达 Event 的输入更新。Compute 边界和 Compute／NBA 状态按各自行的 `eventResample` 在判变后设置 `need_event_`。可观察边沿脉冲在 NBA 阶段末尾按 `has_event` 单独请求清零确认。 |
  | 旧模式的传统／精确续轮 | 传统状态变化置 `changed=true`。精确模式后向目标的槽号 ≤ 发布槽号，每个后向位仅在从 0 变 1 时请求额外轮，执行 `changed \|= (mask & backward & ~previous) != 0`。状态变化时，NBA 写、Event 读该状态或存在可观察事件脉冲均强制续轮。边界值变化请求 Event 重采样须同时满足脉冲不可观察、值有 Compute 生产者且供 Event 读取、定义在 Event 锥外。 |

- **固定叶表行**　一个箱内写 `a[0]` 和 `a[1]` 时分别调用各自的 `activateState` 或 `activateBackwardState` 区间。过滤行不合并为按声明延后的变化标志。表中仅保存目标并集，保留自身位和续轮区间按写口计算。
- **位域通知**　`publishFiltered` 使用覆盖旧值前计算的 `grh_diff = next ^ old`。例如读者仅取 `v[7:4]`，从 `0x21` 变到 `0x22` 时差值为 3，该读者不置位。同一活动字中单源位到单读者位的相同位移合用一个移位与掩码。宽值在原生无符号宽整数上按需检查相交的 64 位分段。宽边界值的差值用 `auto` 而非 `const auto`，避免 Clang 19.1.7 在初始化 130 位差值时崩溃。脏块和事件重采样仍看完整判变，分段累加、当前字节旁路、独立发布面与后向检查使用筛选后的目标。
- **参数** 值或状态的通知目标超过 8 个活动字时采用共享表（P-14），表的分片和索引见 P-24。`-round-continuation`／`--round-continuation`／`--event-staged-round-continuation`／`GRHSIM_EVENT_ROUND_CONTINUATION` 选 `legacy`（直接 Shape pass 默认）或 `precise`，GRHSIM Python 驱动缺省不传、Make 空。局部活动字开关见 E-08，动态计数开启时关闭局部字（E-09）。活动输出发布见 E-22。
- **例子** 槽 4 写 `q:UInt<8>`，读者为槽 3、4，写者为槽 4、8：改值时置 `0x118`，自身位因读者身份保留。解码序号从 2 到 7 时，清第 1 行、置第 6 行，仅这两行发布。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::publish`、`Lowering::write`、`Lowering::reactivate`、`Lowering::systemTask`、`Lowering::dpi`、`activation`、`decoderLookup`、`lowerDecoder`、`publishOutputs`；`lib/transform/grhsim-emit/shape-internal.hpp` · `appendPublications`；`lib/transform/grhsim-emit/skeleton.cpp` · `ActivityPlan::accumulate`、`ActivityPlan::markActive`、`ActivityPlan::markComputeActive`、`ActivityPlan::markDecoderActive`、`publishBytes`、`ActivityPlan::valueChanged`、`ActivityPlan::valueTableChanged`、`ActivityPlan::stateChanged`、`ActivityPlan::valueMasks`、`addActivity`。
- **相关代码** `lib/transform/grhsim-partition/shape.cpp` · `planDecoder`、`useScalarPublication`；`lib/transform/grhsim-partition/skeleton.cpp` · `activityReads`、`buildActivityPlan`；`lib/transform/grhsim-partition/verify.cpp` · `checkNbaAndActivation`。

## NBA

### E-20 剥离写的 NBA 阶段

- **跨片状态提交**　`state-transfer.cpp` 按片将导出标量排成同类型连续段，段参数为首个脏位编号、元素数、当前池和待提交池。`commitScalarRun` 只清除本段覆盖的脏位，值不同时写回，合并变更字、页摘要和顶层续轮信号。仅命中额外掩码时标记事件重采样或输出块。数组日志按原写序回放，每个脏字至多 64 个数组，未脏的字跳过。已证明无符号下标取值全在范围内时省去边界比较。例如段从 62 开始，长度为 3，覆盖首字高两位及次字最低位，次字其余各位留给后续段和数组。上次变更按摘要清除，接收在同次派发内完成。

- **计数行提交**　显式启用连续计数时按检测器判断触发，在普通状态池上逐行加同序的 64 位增量，结果按模 2⁶⁴ 截断，再按清除条件覆盖对应区间。多线程以八行为单位切分，尾段取实际行数，清除范围只取与本线程切片的交集。状态与增量池按缓存行对齐。

- **并行提交**　符合并行条件的事件计算在所有线程完成旧值读取后，可在同一次派发中分线程提交。计算及提交产生的续轮请求取并集。延迟任务仍先按序执行，异常解除等待并交由调用者处理。独立派发提交前，若寄存器写口共有 1 至 32 种触发谓词且全部为假，跳过派发。该检查保留多边沿写口的完整触发谓词，先处理可观察脉冲的清零请求。

- **做什么** 按调度已划出的 NBA 列表和原写序生成写体，归约本轮 NBA 的续轮请求。写体复用 E-18 的守卫及判变。
- **何时适用** 对 `schedule.states[N].nba` 非空的状态生成状态叶，按原顺序读取持久 Compute／Event 操作数。非锁存写检查第 0 槽 `fire` 和第 1 槽使能。事件模式在边沿写上先检查本轮 `has_event`，跳过 Event 时旧脉冲即使仍为一也无法触发写入。锁存写每轮检查第 0 槽使能，掩码与地址仍按写口形态检查。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 旧模式有剥离写 | 状态语句和状态叶调用各按 P-23 分批。`p_nba()` 按状态索引升序调用 `nba_state_N(bool& changed)`，实际改值置 `changed` 并唤醒全部状态读者和写者。 |
  | 事件模式 | `p_nba(bool has_event)` 按状态索引升序调用 `nba_state_N(bool has_event, bool& again)`。实际改值唤醒全部状态读者和写者，按 E-19 归约 `again` 和 `need_event_`。可观察脉冲的清零确认位于所有状态叶调用之后。 |
  | 某状态或全模型没有剥离写 | 省空状态的叶，保留阶段入口。全模型没有剥离写时返回 `false`。 |

- **参数** 无独立开关。三层函数预算见 P-23 和 E-06，续轮配置见 E-19，写批选择见 P-20。
- **例子** 交换的 8 位状态 `a,b` 中，`write(a,fire,en,oldB)` 移到 NBA 后，`p_nba()` 调 `nba_state_0(changed)`，由其在 `fire != 0 && en != 0` 且 `oldB!=a` 时写 `a` 并置标记。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `Lowering::write`；`lib/transform/grhsim-emit/skeleton.cpp` · `ActivityPlan::stateChanged`、`addNba`、`addPhase`、`addPublicApi`。
- **相关代码** `lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`、`lowerWrites`。

## 初值和端口

### E-21 初始化与状态导出

- **状态读写** 形态规划与发射同时开启 `-backdoor=1` 时，把优化后每个状态的池号、槽号、叶宽写为三个 32 位整数，每片最多 16,384 个状态。读写按池分派，先校验时机、ID、类型及 Logic 缓冲区长度。Logic 逐叶按低位在前的顺序传输，末字屏蔽越界位，数组最后一维变化最快。例如 `[2,3]` 的 130 位元素各用三个字，整个状态用 18 个字。写成功后按初始化时的有效位掩码重新激活所有计算、事件和输出，包含延迟发布的输出。保留边沿历史，下一次 `eval()` 采样。读取或检查失败不改变调度。快照保存访问阶段标志。

- **初始活动位**　`gsim-byte` 的 `Shape::initializeBytes` 在 1T 先把全体活动字节置为 `0xff`，再按槽数屏蔽最后的部分字节并清零补齐区。例 19 个槽对应 `ff ff 07 00 00 00 00 00`。多线程直接按 E-08 的所有权掩码初始化每一部分。即使初始使能已高且从未变化，P-14 的箱也能在首次边沿取样。

- **做什么** `init()` 复位运行时和调度状态并执行有序初值记录；`dumpState(stream)` 按生成顺序解码静态常量描述符流，将当前状态写入宿主文件流。
- **何时适用** `init()` 依序运行 `runtime_.reset()`、按需清性能计数、将活动字全置一、在 `event-two-layer` 下置 `need_event_ = true`、调用 `initialize_storage()`，按需清动态计数和采样状态。运行时标识取模型文件名去掉 `grhsim_` 前缀；复位会关文件、求值次数归零、将 RNG 恢复为 `0x9e3779b97f4a7c15`、启用监视并清待刷新标记、回调、旧快照及 strobe 队列。状态池先 `.fill({})`，再按记录初始化。显式记录须满足末尾的 InitSpec 校验。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | `Constant` 或非随机 `Fill` | Constant 按总类型解析并赋整个状态。Fill 只接受数组，按叶类型转换后遍历 `[start,start+count)`。两者需要值，String 可为空。 |
  | `PlusargMatch`、`PlusargMiss`、`PlusargValue` | `init()` 使用每实例的 `RuntimeOptions.plusargs` 副本，按命令行顺序取第一个前缀匹配项。前两者按命中或未命中写常量，后者命中时把参数后缀转换为目标类型；不满足条件不写。回退模型继承同一参数列表。 |
  | `Random` 或带 `init.random` 的 Fill | Random 支持标量和数组。显式种子（可为 0）用该记录局部 RNG，否则用已复位的 `runtime_.random()`。窄叶清到叶宽，宽叶按 `shift=0,64,…<叶宽` 拼字后赋值；标量写一次，数组走指定范围。 |
  | 省略初值，或数组首条是文件读取／只覆盖部分叶的非常量项 | 先按类型合成缺省常量或整数组填充，两态逻辑／Real 为 0，String 为空；GRH 的四态缺省为 `x`，本发射路线要求二态逻辑。文件初始化及状态导出按下列变体。 |
  | 文件初始化（Readmem） | 显式 `InitSpec` 的类型属性向量须齐全、等长，`-1` 表示缺省范围。要求有效数组、非空路径及 `hex/bin` 格式（16/2），首项为 readmem 时先补缺省填充。缺省 `first=0,count=rows-first`，范围合法且 `count>0` 才调用 `readmem(ptr,rows,path,radix,0,first,first+count-1)` 并逐叶清理整个状态数组的位宽 |
  | 文件 token 读取 | 按空白切词、跳过行/块注释，`@address` 设十六进制地址。起始地址 `max(origin,start)`，仅在 `address≥origin`、`address-origin<count`、`start≤address≤end` 时解析数据并写入。数据词忽略下划线，X/Z/? 当零。地址达到 `size_t` 最大值后停止推进，下一显式地址恢复访问 |
  | 状态导出 | `stream` 为 `nullptr` 时返回，否则按已定顺序输出。标量 `dump`、数组 `dumpArray` 输出 `名称=值` 后换行。标量 Logic 用十六进制，Real、String 用各自格式；数组从扁平最高位按十六进制输出，省前导零，全零为 `0`。初始化按 P-23 分批。各行依次编码与前一显示名相同的前缀字节数、后缀字节数、后缀原文、池号、池内槽和两倍叶宽加符号位。整数采用无符号 LEB128，首行以前一名称为空串起步。每次访问独立重建当前名称，下一行覆盖该缓冲，波形绑定当场使用名称。Real 和 String 的叶宽字段填 0。每次导出只绑定当前实例的池首址与类型读取函数，通过常量引用访问标量及扁平数组，包括 `_BitInt` 宽值。无状态时省去表和循环。 |
  | 波形信号 | FST 根作用域直接包含公开端口。`hier-flatten` 在启用波形时保存实例前缀、显示路径、模块类型；`visitStates` 复用状态导出表，在 `state` 下按实例绑定持久状态，私有数组按扁平叶下标展开。深度波形在 `nets` 下按实例绑定可重建信号，子模块端口优先于父层同路径的别名。例：`Top.state.u.bank[3]` 对应实例 u 的状态；`Top.nets.u.io.data` 对应 u 下的叶名 `io.data`，字段分隔符 `__DOT__` 不生成模块。首个时间戳前结束层次声明，采样时按逻辑叶宽屏蔽高位填充。 |
  | 模型快照范围 | 在两次 `eval()` 之间保存或恢复端口、状态池、边界值、边沿历史、活动位、事件和输出脏位、已启用的计数器、求值次数、随机数状态和监视标记。模型引用、波形句柄等宿主资源留在当前实例。宿主另存 RAM、外设和 Difftest 等模型外状态。 |
  | 模型快照格式 | 同一模型及宿主 ABI 下使用。文件头包含标识、版本、模型指纹与 `sizeof(Impl)`。指纹覆盖声明、字段、函数语句、运行时代码和表项。`_BitInt` 等可平凡复制的字段保存原始字节，String 保存长度及内容。读取先暂存各字段，核对头部和末尾 64 位校验和后才写入本实例。全程保持宿主波形的时间戳和缓存，回退仿真时间时应另开文件。 |
  | 两态 Logic 状态的 `Constant` 或非随机 `Fill` 字面量解析为全零，且此前没有该状态的非零、随机或 Readmem 初始化 | 范围和字面量照常完整校验，省去逐状态清零写入，因为状态池已先执行 `.fill({})`。遇到非零、随机或 Readmem 记录后，该状态后续的局部零填充继续发射。来源追踪启用时，把省去的声明来源附到对应池的 `.fill({})` 语句。 |

- **参数** 范围默认 `start=0` 和 `count=叶数-start`，标量算一叶。随机标志只用于 Fill，种子只用于 Random 或随机 Fill。初始化和文本状态导出无独立开关。波形和模型快照见 E-01，计数控制见 E-09。
- **例子** `q:4×UInt<8>` 的首条记录为 `Fill(value=3,start=1,count=2)` 时，先将四叶填 0，再写 `q[1]`、`q[2]` 为 3。若 `q` 在池 0 的槽 2 中，导出表项为 `{"q",0,2,8,false}`，输出 `q=30300` 和换行。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `addState`、`finishStateDump`、`literal`、`clean`、`quoteCpp`；`lib/transform/grhsim-emit/skeleton.cpp` · `addPublicApi`、`addPhase`；`lib/emit/grhsim-emit/runtime_text.hpp` · `nextRandom`、`Runtime::random`、`Runtime::reset`、`Runtime::closeFiles`、`readmem`、`ReadmemTokens::next`、`detail::visitReadmem`、`detail::parseReadmem`、`detail::readmemDigit`、`readAddress`、`dump`、`renderArgument`、`dumpArray`、`detail::dumpPacked`、`detail::dumpLittleEndianArray`、`detail::renderBits`、`detail::renderLittleEndianBits`、`dumpPool`、`dumpFields`。
- **相关代码** `lib/dialect/grh/builders.cpp` · `stateInitSpec`、`explicitStateInitSpec`、`validateInitSpec`。

### E-22 端口采样与公开输出发布

- **做什么** 在轮前将公开输入归一化到私有表示，并在既定发布点将内部结果转换到公开类型。依计划直接写、镜像或累积脏位。
- **何时适用** 每次 `eval` 采样普通输入和双向端口的 `_in`，目的地为私有持久槽或 P-15 已绑定公开成员。普通输出以及双向 `_out`、`_oe` 使用已定绑定。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 标量输入变化 | 先归一化，再比较 `next != destination`，只在不同后写入，按边界活动行通知实际读者，并更新适用的公开输出。 |
  | 增量输出的标量发布 | 有输出读者的外部阶段按 E-19 以变化掩码更新读块和端口批，执行 `need_output_ \|= (change_mask != 0)`。Output 内部只向后续读块和端口批传播，未改值不请求输出。 |
  | 数组输入 | 按后续轴维长乘积从扁平叶号还原端口下标，逐叶清位宽后赋值。有直写记录时只写变动叶，其他路径逐叶写并累积变化（P-15）。整个输入采完后只发一次有效通知。没有边界或读者时省相应通知，适用的镜像或脏位仍更新。 |
  | 传统收敛后输出或活动驱动即时镜像 | 公开类型转换中不超过 64 位的有符号 Logic 标量及同类数组叶按实际宽解释符号。数组逐叶还原下标。由 Output 锥计算后写，或随内部值发布镜像。 |
  | P-15 指定延迟输出且有至少一个待发布源 | 以每 64 个源一字声明 `uint64_t` 脏位。收敛后用 `std::exchange` 清字、`countr_zero` 找置位、写该源全部端口，再以 `dirty &= dirty - 1` 继续。启用来源时给非空镜像代码加值来源标注。 |
  | `event-two-layer` 且活动驱动输出关闭 | Output 锥在 Compute 与 NBA 收敛后独立求值，普通输出和 inout 的 `_out`、`_oe` 随后按图端口顺序发布需要更新的批。Output 局部或持久值总是先于 `computeNames` 查找；Compute 槽只用于不可重算的真实跨相位发布，同一 `ValueId` 同时属于 Compute 边界和 Output 重算时两者不共享存储。延迟显示在该序列中读取 Output 重算参数或 Compute 保持参数。 |
  | P-15 增量端口发布 | `init()` 设置 `need_output_`，并填满各增量阶段的有效位，末字未用位置零。外部源改值时置 `need_output_` 和对应的读块或端口批。Output 的结果改值时标记后续块与端口批，收敛后在同次扫描发布。例每批 2 项，第 0、4 项共用输入时该输入改值使端口字置位掩码 `0x5`。 |
  | 事件模式的标量 Logic 常量 | Event 和 Output 内部读取可直接展开字面量，保留首轮写槽。非字符串的 `afterOutput` 绑定仍引用持久槽，常量端口由初始化后的首次求值发布。 |

- **参数** 输入无独立开关。分图 `-activity-driven-outputs`／`--activity-driven-outputs`／`--event-staged-activity-driven-outputs`／`GRHSIM_PARTITION_ACTIVITY_DRIVEN_OUTPUTS`，直接 cones 默认 0，GRHSIM 驱动省略用 1，Make 空；发射消费调度记录。来源开关见 E-24。
- **例子** 1 位输入 `reset` → `next=uint8_t(model_.reset & 1)`，仅变化时写槽。若该值的延迟输出编号为 0，发布时先置脏字 0 的 bit 0，收敛后将归一化结果镜像到全部绑定端口。
- **代码位置** `lib/transform/grhsim-emit/shape.cpp` · `inputCode`、`clean`、`activation`、`portCell`、`outputCode`、`signedValue`、`publishOutputs`、`mirrorOutputs`、`lowerDeferredOutputs`；`lib/transform/grhsim-emit/skeleton.cpp` · `ActivityPlan::valueChanged`、`addInput`、`addOutput`、`addPublicApi`。

## 清单、旁表和 Makefile

### E-23 模型文件、清单与发射统计

- **状态索引** 启用 E-21 的状态读写时，由同一份有序映射生成 `backdoor-index.tsv` 和独立的数值表翻译单元。ID 从零开始按层次路径、声明操作标识排序，数组状态保留形状。清单的 `backdoor_index`、`backdoor_schema`、`backdoor_states` 和 `backdoor_index_fnv1a64` 记录文件名、格式版本、数据行数和全文件校验值。关闭时省略这些字段、文件和读写接口。

- **做什么** 按已定 C++ 翻译单元写出模型和清单，并将模型体量、结构和导出配置写入生成期元数据。驱动在完整候选成功后发布模型目录。
- **何时适用** 消费已校验会话中的骨架和 P-24 所定分组。函数按签名及语句顺序写出，正文每个非空行增加四空格、保留空行。固定写出公开头、内部头、运行时头和表头，启用状态采样时另写采样头。函数与活动表各按既定组写源文件，另有运行时和 API 源、Makefile（E-25）和 `manifest.json`。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 模型清单 | `schema=grhsim-emit-model-v1`，生成文件署名为 `Generated by grhsim-emit.`。仅 `event-two-layer` 清单含 `partition_mode=event-two-layer`，旧模式字段和清单字节保持不变。`sources` 依次列函数组、表组、运行时和 API，`archive=lib<stem>.a`。C++ 文件、行和字节只计 writer 登记的头与源，包括启用时的采样头。驱动补写的 HDLBits 别名头、旁表和 Makefile 在该统计范围之外。来源开启时附 `provenance_file`、`provenance_map`、`provenance_sites`、`provenance_dispatch`（E-24）。 |
  | 精确续轮，随清单写静态发布计数 | 仅计有 Compute 生产者的值边界和 Compute 写口。逐活动字分别数前、后向位，状态掩码排除仅是写者的自身位。兼有前后向目标的发布点两类点数均增。状态被 Event 读取以及实际值重采样标记分别贡献重采样点。有门系统任务或 DPI 各加一后向点、目标和重新激活点，仅排除 `initial` 系统任务，即使可观察脉冲使运行时重新激活只置位。七字段为 `forward_sites`、`backward_sites`、`forward_targets`、`backward_targets`、`event_resample_sites`、`backward_state_sites`、`reactivate_sites`，写入 `compute_publications`，与运行时动态计数独立。 |
  | 发射段统计 | `grhsim-stats -part=emit` 在计划校验通过后记录 Compute 成员总数。旧模式 JSON 保持 `grhsim-emit-stats-v1`，包含 `operations`、`node_operations`、`local_rewrites`、按 `combinational`／`write`／`call` 分类的 `local_rewrites_by_kind` 和 `rewrites`。`event-two-layer` 写 `grhsim-emit-stats-v2`，保留 `operations`、`local_rewrites`、`rewrites`、`node_operations`，移除旧三类投影，并以 `local_rewrites_by_event.top` 和 `.gate` 分组。`event_two_layer` 中 `supernodes`、`supernodes_by_event` 统计总箱数及事件分类；`activity_words` 统计总字、全 `top`／全 `gate`、混合和尾字，`activity_slots_by_event` 与 `event_detector_slots` 统计资格槽及规范检测器槽。`notifications` 分列 `again_state_candidates`／`again_state_points`、`again_boundary_candidates`／`again_boundary_points`、`need_event_inputs`／`need_event_states`／`need_event_boundaries`、`reactivate_sites`、`observable_event_pulses`、`inline_accumulator_nodes` 以及共享值／状态发布行。`segmentation` 记录 `boxes`、`leaf_segments`、`frame_fields`、占用槽 `frame_slots` 和 `largest_segment_statement_bytes`。最后一项按 Shape 中每个计划段的语句正文长度计，不含骨架封装与函数序言。统计区分前向通知、后向续轮、事件重采样和调用自重激活。完整驱动在骨架 pass 前写 `model.json`，来源开时附各 pass 的 `firrtl_provenance`，计时和来源沿用注册名，统计标签为 `grhsim-stats/emit`。 |
  | 单文件落盘、外层目录发布 | 单文件二进制写 `.tmp`、记录字节，启用计行时按 65536 字节块数换行，成功后改名，出错见校验清单。GRHSIM 驱动在目标同级暂存并替换已有模型，候选改名失败会尝试恢复旧目录。HDLBits 别名仅在请求且别名头缺失时补写。 |

- **参数**

  | 参数与入口 | 默认及作用 |
  | --- | --- |
  | emit `-output`；独立 `--output`／`GRHSIM_EMIT_OUTPUT` | pass 必填模型目录；独立入口必填阶段输出根，Make 默认 `$(GRHSIM_EMIT_WORK)/design`，模型在其 `model/` 下。 |
  | 香山 `--emit-cpp-dir`、`--checkpoint-dir`／`GRHSIM_XIANGSHAN_BENCH_GENERATION_DIR` | 模型缺省在阶段产物目录的 `model/`，根 Make 的 `xs_firrtl_grhsim` 默认传 `$(XS_FIRRTL_BUILD)/model`。阶段产物目录默认最终 GRH 同级 `event-staged/`，香山包装传 `$(GRHSIM_XIANGSHAN_BENCH_WORK)/generation`。 |
  | `--[no-]overwrite-emit-cpp`／`XS_GRHSIM_OVERWRITE_CPP`；`run --kind` | 默认可替换旧目录。类型可为 `hdlbits`、`trace`、`fixture`，缺省省略；`hdlbits` 在别名头缺失时补 `grhsim_top_module.hpp` 和 `GrhSIM_top_module`。 |
  | `-model-output`；`GRHSIM_EMIT_WORK`、`GRHSIM_XIANGSHAN_BENCH_WORK` | 统计路径缺省空即仅记日志，驱动固定传 `<output>/model.json`。两个工作根缺省为 `$(REPO_ROOT)/ptmp/firrtl-ingest/F54/rounds/` 的 `R03`、`R06`，决定输出及暂存路径。 |
  | `-max-tu-functions`／`--max-tu-functions`／`--event-staged-max-tu-functions`／`GRHSIM_EMIT_MAX_TU_FUNCTIONS` | 默认 32，香山显式值为 1～2147483647；LogPerf 经 `LOGPERF_TU_FUNCTIONS` 默认传 256。分图骨架用它做分片及翻译单元分组，发射按既定边界写文件。 |
  | 并行度、续轮、来源控制 | 同下方校验清单的 `-threads`，续轮和来源默认见 E-19、E-24。 |

- **例子** `fileStem=grhsim_top`、函数组 0 → `grhsim_top_tu0.cpp` 从内部头 include 开始，清单列 `libgrhsim_top.a`。若一处状态发布来自槽 10、读者为槽 3 和 20 且 Event 也读该状态，则该点给前后向点数、前后向目标数、重采样点数、后向状态点数各加 1。
- **代码位置** `lib/emit/grhsim-emit/writer.cpp` · `writeModel`、`writeFile`、`indent`、`renderFunctions`、`renderManifest`；`lib/emit/grhsim-emit/runtime_text.hpp` · `runtimeHeader`、`runtimeSource`；`lib/transform/grhsim-emit/skeleton.cpp` · `countPublications`、`makeSkeleton`；`lib/transform/grhsim-emit/passes.cpp` · `EmitPass::run`、`writeStatsRecord`、`writeLocalStats`。
- **相关代码** `lib/transform/grhsim-partition/skeleton.cpp` · `buildActivityPlan`；`lib/transform/grhsim-partition/local.cpp` · `NodePlanner::run`、`buildLocalPlan`；`scripts/grhsim/emit.py` · `run_emit`、`generate_staged`、`publish_model`、`write_hdlbits_alias`、`generate_from_existing_entry`；`scripts/wolvrix_xs_grhsim.py` · `run_event_staged`。

### E-24 FIRRTL 来源、虚拟行与旁表

- **做什么** 把成员或节点的 FIRRTL 来源传到生成语句，发射虚拟行指令及其来源和物理行旁表，供调试工具定位生成代码。
- **何时适用** 生成时开启来源追踪，只在函数 TU 插入 `#line`。沿已有语句及函数顺序登记，节点代表来源和分派记录使用既定 Compute 成员与槽。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 超节点代表来源 | 每成员首条 FIRRTL 来源各得一票，无来源跳过。按票数降序、同票按 `(file,line,instance,module,scala)` 升序，保留前 8 个不同来源，记录超出限额的不同来源数，标为 `synthetic`。有成员才建立分派节点的合成来源对象；分派旁表则按全部 Compute 槽查代表来源。 |
  | 语句主来源 | `servedValue` 优先，返回合成值来源并跳过该语句内部的 `valueSites`。其余语句有主操作时合并附加操作及来源操作；仅有 `provenanceOperations` 时取首项为主、其余为辅并标为合成。无上述来源时使用回退来源。分派及段调用可用节点来源。 |
  | 包装和嵌套 | 批和锥体包装取首条有主来源或内部标记的语句，优先取其主来源，否则取其首个内部标记的来源。包装的操作来源标为合成。一般保留内部 `valueSites`，`straight` 嵌入正文时按嵌入位置平移行偏移。 |
  | writer 查来源集 | 依次查供值、原操作、代表节点，均缺则取空集。仅供值或原操作分支会合入附加操作来源，有附加操作时累计截断数，并按文件、行、实例、模块、Scala 位置排序、去重。找不到来源所属图报 `Missing C++ provenance source graph`。输出合成标志为传入标志与来源集标志的逻辑或，空来源指针记合成。 |
  | writer 标虚拟行与用途 | `entryOrigin` 标注函数签名和两侧花括号，语句来源标注正文每个非空行，内部 `sites` 从其行偏移起切换来源。空行只增加物理行号。正文同时含 `case `、`: compute_node_` 且以 `); break;` 结尾，直接标 `dispatch`。其余按活动特例及更新、调用、边界、输入与特定分派、持久装载、写口守卫／写入／数组、其他调用与数组、读取、边界、调度、普通运算及其他的顺序分类。纯空格或制表行归 `other`，非空且非合成的来源提供原操作标记。 |
  | 编号与旁表 | 虚拟行从 1 起，每函数预留 3 个加上各语句的 `1 + 换行数`。分派旁表从所有函数预留范围之后的首号开始，该起号加 Compute 槽数须至多 `INT32_MAX`，ID 转换须至多 `UINT32_MAX`。每处标注分配一个虚拟 ID 并写 `#line ID "grhsim_provenance.fir"`。`.sites.bin` 同时记录虚拟行、指令下一行的物理行、节点 ID 加 1（无节点用 0），共 3 个小端 32 位整数、12 字节。`.functions.tsv` 记录函数名、签名的物理行和虚拟行，`.lines.tsv` 记每个 ID 对应的物理行。`provenance-dispatch.tsv` 逐槽记录 `compute_word_<slot/64>`、节点 ID、虚拟行，对应的 `.lines.tsv` 行以物理行 0 表示合成分派。 |
  | 运算旁表 | 每个函数 TU 的 `.operations.tsv` 用虚拟行 ID 对应主运算、贡献运算或供值的生产者。每条运算记录图编号及代数、运算编号及代数、运算类型、`size(o)` 采用的位宽和该运算自己的 FIRRTL 来源集编号。 |
  | 来源字典 | 各 TU 按首次出现记录局部字典，再按 TU 顺序合并为从 1 起的全局编号。来源集记录截断数和有序来源 ID，字段转义反斜杠、制表、换行及回车。`provenance.tsv` 的格式标记为 `grhsim-emit-compact-v1`；`provenance/` 内含 `sources.tsv`、`sets.tsv`、`units.tsv` 和分组位置记录。 |

- **参数** 各阶段显式传入 `-gen-track-provenance`，未设置时关，精确值 `1` 开。LogPerf 包装的 `LOGPERF_PROVENANCE` 默认 1。分派选项见 E-08。
- **例子** 某输入批首个有来源的语句取 FIRRTL 行 `A.fir:10`，虚拟行分配到 274733 → 批调用前写 `#line 274733 "grhsim_provenance.fir"`，位置旁表将 274733 与下一行的 C++ 物理行相连。
- **代码位置** `lib/transform/grhsim-emit/skeleton.cpp` · `collectNodeProvenance`、`makeSkeleton`、`makeOrigin`、`takeStatement`、`takeCode`、`firstOrigin`、`scaffold`、`nodeOrigin`、`splitBody`、`addPhase`、`addCone`、`addNba`、`takeComputeBody`、`addLegacyComputeWord`、`addSwitchComputeWord`、`addStraightComputeWord`；`lib/emit/grhsim-emit/writer.cpp` · `renderFunctions`、`ProvenanceWriter::lookup`、`ProvenanceWriter::mark`、`ProvenanceWriter::lineId`、`ProvenanceWriter::writeDispatch`、`ProvenanceWriter::intern`、`linePurpose`、`purposeName`、`provenanceId`、`nodeId`、`writeSite`、`writeProvenanceFile`、`Dictionary::intern`、`writeField`、`writeDictionaries`、`writeModel`。

### E-25 模型 Makefile 与预编译头

- **做什么** 按模型清单输出源、头和派生的对象列表。`all` 为默认目标，从对象构建静态库；`clean` 清归档、对象、PCH 和相应临时文件。归档和 PCH 均先写 `.tmp` 再替换。
- **变体**

  | 适用条件 | 结果 |
  | --- | --- |
  | 普通对象规则 | 依赖源及清单头，归档依赖对象和 Makefile。按 P-24 额外编译权重从高到低优先请求重对象，权重相同保持原序；归档始终使用原始对象顺序。 |
  | 默认目标收到无限并发的 `-j` | 仅在没有上级 jobserver 时，递归调用 Make 以 `nproc` 为模型编译并发上限（不可用时取 4）。不改串行、显式 `-jN` 或 jobserver 模式，也不改变仿真线程数。 |
  | `GRHSIM_MODEL_PCH` 精确为 `1` | 函数组 TU 对象和 API 对象依赖内部头的 PCH，以 `-include-pch` 编译。发布入口生成的分片调试对象使用独立的调试头 PCH，与调试对象同用 `-O1 -g0`。两套 PCH 各自依赖对应头、清单头和 Makefile。 |
  | 香山包装启用 PCH | `GRHSIM_XIANGSHAN_BENCH_PCH_OVERLAY` 非空时附加对应 Makefile，空时 `build_grhsim_xiangshan_bench_emu` 检查生成 Makefile 是否包含 `GRHSIM_MODEL_PCH`。 |
  | 独立 `run` 入口 | `--generate-only` 关闭时才调用编译目标，传入编译器、编译标志和并行度。 |

- **参数** 生成 Makefile 只在 `CXX` 未定义或为 Make 内建默认时设 `clang++`，以 `?=` 设 `CXXFLAGS=-std=c++20 -O1 -Wno-psabi`、`AR=ar`，直接引用默认空的 `CPPFLAGS`。`--cxx`、`GRHSIM_TEST_CXX` 默认传 `clang++`，`--cxxflags`、`GRHSIM_TEST_CXXFLAGS` 默认传 `-std=c++20 -O2 -Wno-psabi`。函数翻译单元达到 32 个且 `CXX` 含 `clang++` 时，生成 Makefile 默认 `GRHSIM_MODEL_PCH=1`，可显式传 `0` 关闭，香山构建包装默认 1；`GRHSIM_XIANGSHAN_BENCH_PCH_OVERLAY` 默认空。`--generate-only` 默认关，`GRHSIM_EMIT_COMPILE` 默认 1，设 0 则传 `--generate-only`。`GRHSIM_EMIT_SKIP_BUILD` 默认 0，设 1 跳过生成器构建依赖；`--compile-jobs`、`GRHSIM_TEST_COMPILE_JOBS` 默认 1；`--case-jobs` 默认 1，HDLBits Make 目标传 `GRHSIM_TEST_CASE_JOBS`，默认 8。
- **例子** 内部头 `grhsim_LogPerfEndpoint_internal.hpp`、`GRHSIM_MODEL_PCH=1` → `PCH := $(INTERNAL_HEADER).pch`，供 `grhsim_LogPerfEndpoint_tu*.o` 与 `grhsim_LogPerfEndpoint_api.o` 使用。若另有分片观察器，`grhsim_LogPerfEndpoint_debug*.o` 使用 `grhsim_LogPerfEndpoint_debug.hpp.pch`。
- **代码位置** `lib/emit/grhsim-emit/writer.cpp` · `renderMakefile`、`writeModel`。
- **相关代码** `scripts/grhsim/emit.py` · `compile_command`、`compile_model`、`run_case`、`main`；`scripts/grhsim/emit.mk`；`scripts/grhsim/xiangshan-build.mk`。

## 校验清单

### 开关清单

Local 或 Shape 以 Design 实例、GraphId 和 revision 识别计划。优先取走当前会话中匹配且已验的分图调度缓存，以此重建分图计划。否则复用有效计划，无可用计划时从图元数据读调度。两者重跑均清 Shape、骨架和已验证标记。完整驱动按 Pass 清单执行。香山入口可按配置复制检查点，从本次 `partition-plan.json` 在新会话重放 `grhsim-partition-local`、`grhsim-partition-shape`、`grhsim-partition-verify-plan`，逐字节比较稳定 GRH JSON。发射计时写 `emit-timing.json`，schema 为 `wolvrix.grhsim.emit-timing.v1`，读取分图检查点的计时标签为 `read-partition-checkpoint`。

旧检查点读入时，JSON 装载器在方言校验前跳过运算属性 `f54.activity` 和图元数据 `f54.activity-default`、`f54.value-activities`。按精确键名匹配，适用于主图、辅助图和固定点子图。旧 `event` 的 `grhsim.activity` 仍按普通属性装载。遇到已改名的旧图元数据、操作属性、固定点体符号或引用、导入来源标签时，报 `Incompatible GRHSIM checkpoint: legacy … Regenerate the checkpoint from source.`。实现见 `lib/core/load.cpp`。

下表列跨 pass 的输入和会话选项，其余开关见相应规则的参数。

| 参数 | 默认及作用 |
| --- | --- |
| **生成期：波形与热点分类** | 以下参数在生成代码时显式传入，不是运行时调度开关。 |
| `-gen-trace-limits` | 库默认不额外限制。发布入口 `grhsim-release/bin/grhsim` 仅在波形级别为 `default` 且未指定匹配条件时设置：纯 SV 用 `sv`，含 FIRRTL 用 `mixed`。前者按名称、总位宽与形状筛选；后者对非存储器只检查叶位宽 ≤4096。 |
| `-gen-hot-classify`、`-gen-hier-hot-plan`、`-gen-direct-fast`、`-gen-guarded-groups` | 默认均开。分别允许热点分类、分层热点计划、直接快速执行及带守卫的分组。子选项不能绕过热点计划本身的生效条件。 |
| `-gen-hot-min-direct-prob`、`-gen-hot-tage-damp`、`-gen-hot-plain-remote-toggle` | 直接执行概率门槛默认取模型配置和拓扑下限的较大者（单组 0、2～3 组 0.25、至少 4 组 0.48、分层岛 0.55）；分支惩罚衰减 0.85，普通远程存储翻转门槛 0.20。三者范围均为 0～1。 |
| `-gen-pull-edges`、`-gen-force-pull-lines` | 普通多组热点计划默认允许拉取边。强制生成拉取行默认关，开启后可不要求已有热点计划，但仍要求热点分类和拉取边开关开启。 |
| `-gen-w13-local-or-direct` | 分层且岛数不少于组数时默认允许直接执行本地 OR，0 关闭。 |
| `-gen-early-tickets`、`-gen-profile-branch-hints` | 提前票据发射与有活动模型时的静态分支倾向提示选项；不改变求值语义。 |
| **生成期：代码模式改写** | 下列布尔开关用 0 关闭、1 开启。开启仅允许匹配，不能绕过形状、依赖或代价检查。统计选项不启用改写。 |
| `-gen-progsynth-log-stats`、`-gen-progsynth-array-loop-stats`、`-gen-progsynth-p8-stats` | 默认关。第一项设为 1 输出优化统计；后两项任一开启即输出数组循环统计。 |
| `-gen-progsynth-decode-dict`、`-gen-progsynth-decode-dict-min-instances` | 解码字典默认开，最小实例数 3，接受 1～1024。 |
| `-gen-progsynth-idiom-cost`、`-gen-progsynth-fold-onehot-lut`、`-gen-progsynth-ohtouint` | 默认开，分别控制模式代价筛选、独热常量查表折叠与独热转整数。 |
| `-gen-progsynth-array-copy`、`-gen-progsynth-array-loop`、`-gen-progsynth-memcpy-loop`、`-gen-progsynth-revcopy` | 默认开，控制数组复制、数组循环、批量复制循环与逆序复制。 |
| `-gen-progsynth-bitpack`、`-gen-progsynth-pack56`、`-gen-progsynth-unpack64`、`-gen-progsynth-wide-bytenz` | 默认开，控制位打包、56 位打包、64 位解包与宽值逐字节非零检测。 |
| `-gen-progsynth-matrix`、`-gen-progsynth-pop-matrix`、`-gen-progsynth-discrete-pop`、`-gen-progsynth-seg-tile` | 默认开，控制矩阵、矩阵置位计数、离散置位计数与分段分块。 |
| `-gen-progsynth-balanced-pe`、`-gen-progsynth-prio3-gate`、`-gen-progsynth-small-ctz`、`-gen-progsynth-sat2-update` | 默认开，控制平衡优先编码、三级优先门控、小位宽尾零计数与两位饱和更新。 |
| `-gen-progsynth-shared-hist`、`-gen-progsynth-shared-perm`、`-gen-progsynth-route-coalesce` | 默认开，控制共享直方图、共享置换与路由合并改写。路由改写与发射端合并开关分别检查。 |
| `-gen-progsynth-p8-crossbar`、`-gen-progsynth-p8-predicate`、`-gen-progsynth-p8-shared-mask`、`-gen-progsynth-p8-vector-nz` | 默认开，控制交叉开关、谓词、共享掩码及向量非零检测。 |
| `-gen-progsynth-p8-rearm-coalesce`、`-gen-progsynth-p8-sparse-write`、`-gen-progsynth-p8-tile-lowbit` | 默认开，控制重新激活合并、稀疏写与分块低位处理。 |
| `-gen-progsynth-p82-dotor`、`-gen-progsynth-p82-prio` | 默认开，控制点积式按位或与优先选择。 |
| `-gen-progsynth-p9-counter`、`-gen-progsynth-p9-guard-skip`、`-gen-progsynth-p9-vec-pub`、`-gen-progsynth-p9-zerofill` | 默认开，控制计数器、守卫跳过、向量发布与清零。字节向量发布要求目标及引用的输入池（含广播源和条件）均为字节元素，否则保留原始表达式，不截断宽比较。 |
| `-gen-progsynth-p10-arr-bypass`、`-gen-progsynth-p10-bitint-extract`、`-gen-progsynth-p10-dotor-table` | 默认开，控制数组旁路、任意位宽整数提取与按位或查表。 |
| `-gen-progsynth-p10-sat2-bank`、`-gen-progsynth-p10-shared-unswitch` | 默认开，控制两位饱和计数器组与共享条件外提。 |
| `-gen-progsynth-p11-multi-chg`、`-gen-progsynth-p11-wide-vec-pub` | 默认开，控制多值变化检测与宽向量发布。 |
| `-gen-progsynth-p12-bitint-byte-pub`、`-gen-progsynth-p12-bulk-fuse` | 默认开，控制任意位宽整数按字节发布和批量融合。P9/P12 的字节相等比较、判零和选择条件必须能证明输入可无损表示为字节（字节池、显式字节转换或 0–255 的常量）；结果为字节不代表输入也是字节。例如 `0x79de == 0x29de` 必须保留高位，结果为 0。 |
| `-gen-progsynth-p13-cam`、`-gen-progsynth-p13-frame-dotor`、`-gen-progsynth-p13-pack72`、`-gen-progsynth-p13-unpack` | 默认开，控制内容寻址匹配、帧内按位或、72 位打包和解包。帧内门控归约先按原宽度判断选择值是否非零，再转为字节；仅连续单字节元素可直接整段复制。 |
| `-gen-progsynth-p15-pla`、`-gen-progsynth-p15-slp`、`-gen-progsynth-p15-stats` | 前两项默认开，末项默认关；分别控制 SWAR 真值表 PLA 合成、字节通道 SLP 合成与统计日志。布尔非零谓词先按完整输入位宽比较再收缩为单字节掩码。 |
| `-gen-progsynth-w16-guarded-cone` | 默认开，控制零复制多输出门控锥外提、高扇出 `change_bit` 发布守卫及相邻同谓词 `if` 块融合。 |
| **生成期：发布与提交** | 生成模型时读取。修改后需要重新生成，不是仿真进程参数。 |
| `-gen-guard-shared-stores` | 多组且未用分层 State-Cut 时默认 1，其余 0。0 关闭，1 为符合条件的共享写入增加值变化检查，≥ 2 扩展到更多存储块。 |
| `-gen-route-coalesce` | 默认开，设为 0 关闭。将可合并的连续非原子字节 OR 写入改为宽写入。 |
| `-gen-w13-publication-planes` | 默认 2，可选 3、4 或 `auto`。控制多个发布者的写入平面划分，自动模式按发布链选择。 |
| `-gen-commit-placement`、`-gen-parallel-nba-min-states` | 布局见[分图开关](partition-rules.md#开关清单)。非 State-Cut、超过 8 线程且满足并行条件时，`auto` 额外启用并行提交的阈值默认 256 个有效非分库状态；显式集中或分布布局用 16，串行布局禁用。此阈值不是分图的所有者集中阈值。 |
| `-gen-legacy-nba-mode` | 稀疏提交之外的常规 NBA 语句默认 `auto`：无分库且语句数 ≤ 24 时选根线程。可指定 `root` 或 `compact`。 |
| **生成期：分层状态传输** | 以下选项决定导出状态的接收者、扫描顺序和生成的拉取代码。 |
| `-gen-pull-cl-balance`、`-gen-pull-cl-cap-pct` | 默认 `ccd`，在组内均衡缓存行；`off` 或 0 关闭。`cap` 允许超过局部上限后跨组分配，上限默认 120%，取值 100～1000；`global` 全局均衡。后两种模式禁用仅组内 B1 屏障。 |
| `-gen-pull-ring` | 默认 `lane`，按线程轮转扫描起点；`pair`、`quad`、`ccd` 分别按双线程、四线程或物理组对齐；`none` 或 0 不轮转。 |
| `-gen-hier-b2-summary-filter` | 默认关，设为 1 时启用 B2 摘要回调。单页摘要可过滤拉取；开启后不使用仅组内 B1 和 P2→P3 流式路径。 |
| `-gen-pull-fast-list`、`-gen-pull-pref-dist`、`-gen-pull-defer-hi` | 单页且未走摘要过滤时默认使用快速列表，预取距离默认 8（2～16），默认延后处理高位部分。首末两项设为 0 关闭。 |
| `-gen-shadow-delta-bank` | 默认关，设为 1 时为满足单页要求的影子状态生成增量存储。 |
| **运行期：线程与调度** | 向模型构造函数传入 `RuntimeOptions`，下列字段均按实例生效，不改变生成期的线程数和缓存组布局。 |
| `hugePages` | 默认开启。Linux 上模型实现对象 ≥ 2 MiB 时尝试对齐映射并建议使用透明大页，失败则正常分配。 |
| `schedule.dispatch` | 默认 `Local` 按组派发；`Split` 使用分离派发，`Global` 仅在线程池只有一个组时生效。 |
| `schedule.joinOoo`、`schedule.workerBareSpins` | 默认 1、64。允许线程池在符合规模条件时乱序收集完成信号；后者控制工作线程初始忙等次数。 |
| `schedule.freeze` | 未指定时继承生成计划，1 禁用基于采样的重调度，0 允许。普通与分层计划均适用；不关闭独立诊断输出。 |
| `schedule.oooWindow` | 未指定时普通计划默认 12、分层计划遵循 `autoOoo`；显式指定时上限 12 且优先覆盖自适应窗口，控制执行时检查后续就绪任务的窗口。 |
| `schedule.topThreads`、`schedule.sparseThreads` | 默认 `auto`，在串行与第 0 组并行间自适应。1 固定串行，大于 1 且不超过组宽时限单组，否则允许全池；不是精确线程数。 |
| `schedule.allowCrossCcd`、`schedule.crossCcdPriorityBonus` | 普通计划默认 0、300。局部性有效且无空组时默认禁止跨组迁移；前者非零放宽约束。后者为跨组生产者的优先级加成系数，0 关闭。 |
| `schedule.fuseNba`、`schedule.sparseInlineMaxLanes` | 默认 1、16。符合条件时合并计算与提交派发。稀疏动态掩码路径最多允许 64 个线程，活动线程数不超过阈值时可内联清空提交队列，阈值 0 关闭；不提前在计算阶段写回状态。 |
| **运行期：分层 State-Cut** | B1 为计算结束后的同步，B2 为导出提交后的归约。下列策略仅在对应路径生效。 |
| `schedule.fastDispatch`、`schedule.prefetchIncoming` | 默认 1、0。Fast 模式且线程池满员时允许快速派发；第二项开启入边预取。 |
| `schedule.barrierBareSpins`、`schedule.localBareSpins` | 默认 64、2，分别控制屏障与本地等待的初始忙等次数。生成时冻结的快速计划本地默认 16。 |
| `schedule.progressStripes` | 0 自动，生成时冻结的快速计划用 4 条缓存行，其余用 1 条。显式值向下取 1、2、4、8 中的档位。每个线程按完成步骤轮换发布，取消时更新全部缓存行。 生成时冻结的快速计划在每组至多 8 核的流式提交路径上按物理组分散通知读取。1 组使用原缓存行，2–3 组用两份，4 组以上用四份。每份独立发布相同的接收掩码、错误和轮次信息，接收组号对副本数取余选择读取位置。回绕时清空全部轮次。 |
| `schedule.autoOoo`、`schedule.autoOooMinWork`、`schedule.earlyTickets`、`schedule.persistentAsyncP3`、`schedule.ccdWorkDonate`、`schedule.donateMinTicks`、`schedule.donateMaxSlots`、`schedule.warmupSamples` | 分层岛内迟滞自适应乱序窗口（0/4/8）默认开（最小岛工作量阈值默认 15000，显式设置 `oooWindow` 时关闭）；提前完成票据默认跟随工作捐献；跨周期持久异步 P3 影子拉取默认 2（0 关闭）。生成时冻结的快速计划默认 3，允许主线程取得全局提交结果后先返回；跨组工作捐献默认关（最小任务代价默认 800，每岛槽位上限默认 6）；热身采样默认 32（最小 4）。 |
| `schedule.refillPenalty` | 岛内重调度的迁移代价，默认按固定任务占比从 70 增至 120，可指定整数覆盖。 |
| `schedule.b1LocalOnly`、`schedule.b1PrereqMask` | 默认均开。仅在跨组读均有影子、导出均有锚点、无跨组拉取溢出并满足流式等安全条件时使用局部屏障；`b1LocalOnly=0` 强制走常规 B1，`b1PrereqMask` 按静态前驱掩码收窄本地 P1 等待。 |
| `schedule.b1OooGather` | 默认允许乱序收集；false 强制顺序收集。 |
| `schedule.b1AllToAll`、`schedule.b1TreeBcast` | 默认全互联。树形广播默认禁用全互联；显式指定全互联时优先。 |
| `schedule.b2LeaderOnly`、`schedule.b2DstFilter`、`schedule.b2LightLeader`、`schedule.streamingShadowDrain` | 默认前三项开、第四项关。生成时冻结的快速计划默认流式排空，跳过领航者和工作捐献热身。分别控制仅由组领航者收集/发布 B2、按目标线程组过滤发送者掩码、热身选择最轻 P2 线程作 B2 领航者，以及按批流式排空影子缓冲。 |
| `schedule.b2Reduce`、`schedule.streaming` | 默认允许 P2→P3 流式拉取，不能流式时用乱序归约。显式指定 `Central`、`Butterfly` 或 `OutOfOrder` 后默认关闭流式，显式流式设置优先。 |
| **运行期：诊断** | 仅输出诊断，不提供将文件读回分图的入口。 |
| `schedule.taskPath`、`schedule.taskWarmup`、`schedule.taskStride`、`schedule.taskWindow` | 路径默认空，预热 0，步长 1（最小 1），窗口上限默认 0（不拆窗）。有样本时输出任务耗时 JSON；Fast 用指定路径，其他模式追加 `.modeN`。 |
| `schedule.hierProfile` | 默认 0。开启分层计划的分阶段计时统计。 |
| `schedule.frontierPath`、`schedule.frontierWarmup`、`schedule.frontierStride`、`schedule.frontierMax`、`schedule.frontierDetail`、`schedule.dumpSchedSummary` | 路径默认空，预热 0，步长 127，最多 4096 条采样（步长和上限最小 1），采样粒度 `frontierDetail` 默认 0（可选 0/1/2），调度摘要默认 0。分层计划输出各线程阶段时间戳与等待数据，制表符分隔；Fast 用指定路径，其他模式追加 `.modeN`。 |
| `-top`、独立 `--top`、`GRHSIM_PIPELINE_TOP`、香山位置参数 `top` | pass 空时按单图 kernel、唯一设计顶层、唯一工作图的顺序选图，否则报错。 |
| `-threads`、独立 `--threads`、香山 `--flatten-threads`、`XS_FIRRTL_FLATTEN_THREADS`、`GRHSIM_PIPELINE_THREADS` | pass 1，独立与 GRHSIM 包装 4，香山缺省或传 0 用 4，LogPerf 包装用 `LOGPERF_THREADS` 默认 16。作用包括局部计划、形态、校验、骨架和文件发射。 |
| `-checkpoint`、`--no-checkpoints`、`--[no-]store-grh-checkpoints`、`GRHSIM_PIPELINE_STORE_CHECKPOINTS`、`XS_GRHSIM_STORE_GRH_CHECKPOINTS` | `grhsim-partition-verify-plan` 的路径缺省空。独立入口和香山入口默认写，两个 Make 变量均为 1。香山、ROB 和 LogPerf 生成包装显式关闭。独立驱动默认在阶段输出目录写 `partition-plan.json`。 |
| `--from-simplify`／`GRHSIM_EMIT_FROM_SIMPLIFY` | 默认关。独立 `event-staged` 入口读取已校验的 `simplify.json`，从分图开始，在同一会话中校验并发射。与 `--from-partition` 互斥。 |
| `--from-partition`／`GRHSIM_EMIT_FROM_PARTITION`、香山 `--resume-from-flat-grh`／`XS_GRHSIM_RESUME_FROM_FLAT_GRH_JSON` | 默认关。独立入口从已校验的 `partition.json` 进入，香山从扁平图开始。 |
| `--[no-]roundtrip-verify`、`XS_GRHSIM_ROUNDTRIP_VERIFY` | event-staged 默认关。根 Make 变量为 1 时沿用脚本默认，其他值传 `--no-roundtrip-verify`。 |
| 独立 `--model`、香山 `--simulation-model`；`--input`、`GRHSIM_PIPELINE_INPUT`、香山源位置参数、`--sources-manifest`、`XS_FIRRTL_MANIFEST`、`GRHSIM_XIANGSHAN_BENCH_SOURCES_MANIFEST` | 独立入口默认 `event-staged`，香山显式选它才走本链，香山根 Make 的 `XS_FIRRTL_SIMULATION_MODEL` 默认 `event`。独立 run 由调用方传输入，`GRHSIM_PIPELINE_INPUT` 默认空；香山接收源路径或清单，根 Make 默认 `$(XS_FIRRTL_BUILD)/sources.json`，香山包装默认 `ptmp/firrtl-ingest/F49/inputs/event-sources.json`。 |
| `GRHSIM_FLAT_PROBE`；`GRHSIM_MEDIUM_INPUT`、`GRHSIM_MEDIUM_CASE`、`GRHSIM_MEDIUM_ROUTE` | 规模探针默认读 `$(REPO_ROOT)/ptmp/firrtl-ingest/F50/complete/xiangshan_flat_grh.json`；SRAM 组件默认读 `testcase/xs-components/build/no0193_runtime_profile_real100_4m_20260613/$(GRHSIM_MEDIUM_CASE)/chisel-sv/$(GRHSIM_MEDIUM_CASE).sv`，case 为 `XsReal044SramSramtemplateLarge`，路线 `event-staged`。 |
| `GRHSIM_MEDIUM_BUILD` | 中型模型驱动使用的 Wolvrix 构建目录，默认 `$(WOLVRIX_BUILD_DIR)`。 |
| `--source`、`--route` | `medium.py` 的输入文件和生成路线，均为必填。Make 分别转发 `GRHSIM_MEDIUM_INPUT` 和 `GRHSIM_MEDIUM_ROUTE`。中型分图检查点重放路线为 `partition-replay`。 |
| `PYTHON`、`XS_FIRRTL_GENERATION_TIMEOUT`、`XS_GRHSIM_MODEL_OUTPUT` | Make 用 `python3` 启动驱动。整机生成超时默认 14 分钟，`xs_firrtl_grhsim` 将 `$(XS_FIRRTL_BUILD)/model` 转发给 `--emit-cpp-dir`。 |
| `--case` | 独立 `run` 的用例名。报告默认取输入文件名去掉扩展名，运行 HDLBits 或 trace 驱动时用显式名称寻找配套测试。 |
| `--cases`、`--capacities`、`GRHSIM_TRACE_CASES`、`GRHSIM_TRACE_CAPACITIES`；`GRHSIM_XS_GENERATION_TIMEOUT`、`GRHSIM_XS_GENERATION_TIMEOUT_FLAGS` | trace CLI 两项必填，Make 为 `event pending` 和 `1 35`；香山专用生成包装的超时及宽限默认 `15m`、`--kill-after=5s`。 |
| `--duts` | 独立发射驱动的 `hdlbits` 子命令须指定至少一个 DUT。 |
| `--work`、`--oracle`、`GRHSIM_REFERENCE_WORK` | 参考驱动须指定工作目录，`compare` 用参考程序生成或比较用例。Make 的参考对照工作目录默认 `$(GRHSIM_EMIT_WORK)/reference`。 |
| `--word-dispatch-counts-only`、`--decoder-families-only`、`--activity-outputs-only` | 参考对照的用例筛选，缺省全关。 |
| `GRHSIM_MEMORY_WORK`、`GRHSIM_TERMINATION_WORK` | 存储器和终止用例的工作目录，默认在 `GRHSIM_EMIT_WORK` 的绝对路径下分别取 `memory` 和 `termination`。两项用例读取 `wolvrix/tests/emit/data/grhsim-event/` 下的 `memory.fir`、`termination.fir`。 |
| `GRHSIM_VERY_WIDE_REFERENCE`、`GRHSIM_VERY_WIDE_WORK`、`GRHSIM_VERY_WIDE_WIDTH` | 旧 event 超宽用例读取 `wolvrix/tests/emit/data/grhsim-event/very_wide.sv`，对照输入默认取 `$(GRHSIM_REFERENCE_WORK)/directed`，输出默认取 `$(GRHSIM_EMIT_WORK)/very-wide-event`。位宽默认 79263，另有 131073 位对拍。选择 8388609 位时只生成 event-staged 模型并预处理公开头，模拟 `__BITINT_MAXWIDTH__=8388608`，检查 E-02 对所需 8388672 位的诊断。 |
| `--frozen-event-baseline`、`GRHSIM_FROZEN_EVENT_BASELINE`、`GRHSIM_RULES_CHECK` | 冻结的旧 event HDLBits 与 trace 对照目录默认空。规则一致性检查默认启用，值为 `0` 时聚合回归跳过该检查。 |
| `cross-node-values=1` | 缺省关，驱动仅值 `1` 时附加分图跨节点值统计，LogPerf 包装显式传 1。详见[分图表](partition-rules.md)。 |

### 检查、诊断及代码位置

- **两层事件写口校验**　`verifyLocalPlan` 重放跨箱事实、缓存和 P-19 守卫。`checkEventActivityPublications` 复算 P-18 资格和发布点，逐点核对原写口与唯一提交的关联、判变写回、条件段排除、通知、`again` 及 `need_event_`，并复核箱尾活动字和共享表。缺失或重复提交触发 `Incorrect activity publications`。

| 检查什么 | 失败诊断或行为 | 代码位置 |
| --- | --- | --- |
| 顶层图可解析，选中图的导入标记为布尔真、`grhsim.model=event-staged` | `Unknown stage-three top …`、`Stage three requires a single top graph or -top=NAME`、`Stage three requires an imported event-staged graph` | `lib/transform/grhsim-emit/passes.cpp` · `EmitPass::selectGraph`、`EmitPass::run` |
| 发射 pass 使用 `-key=value`，值非空且键不重复。正数参数完整解析且大于零，布尔 pass 参数仅接受 0 或 1，写出须有 `-output` | `Invalid <pass> option: …`、`grhsim-emit requires -output=DIR` | `lib/transform/grhsim-emit/passes.cpp` · `applyOption`、`makeEmitPass`；`lib/transform/grhsim-partition/passes.cpp` · `applyShapeOption`、`applySkeletonOption` |
| Local 到 Emit 需要会话。校验清旧骨架及通过标记，再按模式复核分图调度。事件模式要求当前 LocalPlan；旧模式要求当前 Shape，并复核可用的 LocalPlan。通过且路径非空时，如缺分图调度元数据先补写，再落检查点并同步 revision | `Stage three requires a pass session from local through emit`、`Run grhsim-partition-local on the current checkpoint in this session first`、`Run grhsim-partition-shape on the current checkpoint in this session first`、`Run grhsim-partition-shape again to verify a consumed shape`，或报告各检查项，失败即返回 | `lib/transform/grhsim-partition/passes.cpp` · `PartitionPass::preparePlan`、`PartitionPass::requirePlan`、`PartitionPass::runVerifyPlan` |
| 发射段统计、Skeleton、Emit 须有已验证计划。Skeleton 取走 Shape，要求正数上限，动态计数、有效活动字寄存器及性能计数须相符。Emit 须有骨架且动态计数一致 | `Run grhsim-partition-verify-plan in this session first`、`Run grhsim-partition-shape again to rebuild the skeleton`、`F54 skeleton options must be positive`、`F54 shape and skeleton dynamic counting options must agree`、`F54 shape and skeleton activity word and performance counter options must agree`、`Run grhsim-partition-skeleton in this session first`、`F54 skeleton and emit dynamic counting options must agree` | `lib/transform/grhsim-partition/passes.cpp` · `PartitionPass::runSkeleton`；`lib/transform/grhsim-partition/skeleton.cpp` · `planSkeleton`；`lib/transform/grhsim-emit/passes.cpp` · `EmitPass::run` |
| 来源开启时计划校验报告须无缺失。香山开启往返校验时从检查点在新会话重放，规范 JSON 字节相同。关闭自动检查点时须给模型目录并关闭往返 | `FIRRTL provenance missing for … operations`、`Partition plan checkpoint round trip changed stable GRH JSON bytes`、`--no-store-grh-checkpoints requires --emit-cpp-dir`、`--no-store-grh-checkpoints requires --no-roundtrip-verify` | `scripts/grhsim/emit.py` · `run_emit`、`generate_from_existing_entry`；`scripts/wolvrix_xs_grhsim.py` · `parse_args`、`run_event_staged` |
| 有 LocalPlan 时按原图、冻结分区和快照选项重算成员改写、表达式、替换和值别名、装载、谓词缓存及守卫。旧模式比对节点、总量及组合／写／调用三类统计；`event-two-layer` 按实际混箱成员重放，并逐项复核 `byEvent.top/gate` 汇总，不读取三类 `NodeKind` 投影。 | `Stage-three local plan has the wrong node count`、`Invalid stage-three local rewrite in node …`、`Stage-three local rewrite count does not match its node plans` | `lib/transform/grhsim-partition/verify-plan.cpp` · `verifyLocalPlan`；`lib/transform/grhsim-partition/local.cpp` · `replayLocalNodes`、`NodePlanner::run` |
| Compute 语句、事件门、分段、分派项数、活动表标记、可选局部计划的长度等于节点数，NBA 行数等于状态数；类名和文件名非空，边界值数目与顺序不变 | 尺寸错提前结束 Shape 校验，报 `Shape partition, gates or NBA table differ from the stage-two checkpoint`；另有 `Shape lacks model class or file name`、`Shape boundary count differs from the stage-two checkpoint`、`Shape changed boundary for …` | `lib/transform/grhsim-partition/verify-plan.cpp` · `verifyShape` |
| 事件模式中由初始化代替 Compute 发布的内部标量常量必须在所属池清零后按字面量写入一次。每个池只清零一次 | `Incorrect constant boundary initialization`、`Repeated Compute storage initialization` | `lib/transform/grhsim-partition/verify-plan.cpp` · `checkEventActivityPublications` |
| 旧模式的 Compute 门文本非空且仅空事件门列表对应 `true`。各模式的段端点首项大于 0、递增并以语句数结束，无端点时帧字段为空。分段语句与箱尾使用的帧字段须各有一个声明，每个帧字段须被引用，复用帧槽的下标须在声明范围内。事件模式有叶段调用守卫时，守卫表按段对齐，每个非空守卫对应一个已在前段赋值的帧布尔写使能 | `Compute node … has an inconsistent event gate`、`Compute node … has inconsistent segment boundaries`、`Compute node … has inconsistent segment frame storage` | `lib/transform/grhsim-partition/verify-plan.cpp` · `verifyShape` |
| `event-two-layer` 的存活箱须有 `⊤` 或非空规范 `G`。核对 `G` 中每个检测器都有独立声明的 Event 持久脉冲槽及对应 Event 语句的写入，并据此复算 `Shape::nodeGates`，`⊤` 为 `true`，`G` 为各脉冲的逻辑或 | `has a missing or invalid sn_event`、`Event detector has no persistent Event slot`、`Event detector persistent slot is not written by p_event`、`has an inconsistent sn_event gate` | `lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`；`lib/transform/grhsim-partition/verify-plan.cpp` · `verifyShape` |
| `event-two-layer` 的混箱边界与调度顺序一一对应，常量 String 在边界表中留空槽。校验重算 String 常量和纯别名。关闭活动驱动输出时 `outputPorts` 为空，`deferredOutputs` 为假。Output／afterOutput 读取相位局部、Output 持久槽、Compute 发布槽、输入槽或 String 字面量，覆盖普通输出、inout `_out`／`_oe` 及收敛后的延迟显示 | `Event Shape boundary storage differs from the schedule`、`Event-two-layer string literals differ from graph constants and aliases`、`Event Output phase storage is missing or aliases Compute storage`、`Event output ports do not cover the graph` | `lib/transform/grhsim-partition/verify-plan.cpp` · `verifyShape`、`checkStatements`、`checkOutputPorts` |
| Compute、Event、Output、每个 NBA 状态及固定点体的每条语句正文非空，来源操作按预期覆盖成员。主操作与最近消费的操作相同时跳过重复推进，无标记语句保留上次位置，有 `additionalOperations` 时逐个推进。只有非解码族且 LocalPlan 标记省略时剔除预期成员 | `… contains an empty statement`、`… expected shape for …, found operation #…`、`… missing shape for …`、`Compute node … has an inconsistent local member plan` | `lib/transform/grhsim-partition/verify-plan.cpp` · `checkStatements`、`verifyShape` |
| 固定点名非空且唯一，诊断非空，`bodyGraph` 可解析。实例数按原操作匹配 Compute、Event、Output 的出现次数 | `Incomplete fixed-point shape for …`、`Unexpected fixed-point instance …`、`Missing fixed-point shape for …` | `lib/transform/grhsim-partition/verify-plan.cpp` · `verifyShape` |
| P-14 的使能保持箱按成员正序传播已知零，独立证明所有写条件或调用条件均为零，或写入值恰好为同声明的旧值。复核单门、写者、无外部结果、分段外守卫且无范围预筛，按实际操作数检查收益门槛，核对初始字节、边界与状态活动行、叶读者省略、写者保留及重新置位的守卫与槽号。 | `Invalid sticky enable, sink, or leaf-reader activity`、`Incorrect initial byte activity for Compute slots`、`Incorrect activity publications for …` | `lib/transform/grhsim-partition/verify-plan.cpp` · `validByteInitialization`、`validStickyEnables`、`stickyTailGuard`、`checkActivity`、`checkEventActivityPublications` |
| 事件模式及旧精确续轮模式复算活动行。Compute 槽唯一且无缺，边界和状态行与调度对应。按 64 位字重算值的实际 Compute 读者，排除生产节点、非锁存事件的槽 0 和延迟显示槽 2 起的用途。逐字比较状态读写掩码及各写者对应的发布掩码。事件模式按 `sn_event` 复算 `topWordMask` 和已扫描 `⊤`；NBA 无自身扣除且视为扫描过全部槽。核对 Event 直达输入、Event 读状态、Event 读 Compute 边界和独立脉冲确认，复核箱尾累加、共享表覆盖与去重、调用自身事件守卫与采样置位。旧精确模式继续复算后向位和 Event 重采样 | `Activity has no unique Compute position for every node`、`Activity rows differ from the final Compute schedule`、`Incorrect forward/backward activity for …`、`Incorrect again Top activity mask`、`Incorrect again/activity mask for …`、`Incorrect need_event …`、`Incorrect activity publications for …` | `lib/transform/grhsim-partition/verify-plan.cpp` · `checkActivity`、`checkEventActivityPublications`、`verifyShape`；`lib/transform/grhsim-emit/skeleton.cpp` · `ActivityPlan::valueMasks`、`ActivityPlan::stateMasks`；`lib/transform/grhsim-partition/skeleton.cpp` · `ActivityPlan::stateMask` |
| 同调度核对解码族数、各族箱归属、输入、结果池及行数。第 `i` 行槽为 `resultBase+i`，活动字区间从 0 连续覆盖，逐行核对边界的活动字及重采样。同池结果范围互斥。事件模式另核对持久 `std::uint8_t` 池范围、各边界槽绑定、`grh_decode_selected_` 数组及族号、查找结构、每族恰一原子语句且位于箱内输入和消费者之间、更新旧行和新行及同字活动通知。公共通知另核对逐行内容、观察点、生成表与先写后通知的顺序。箱活动表标记同时计入解码族和普通发布。旧模式每箱的形态语句及分派项各为 1 | `Decoder result has no persistent storage slot`、`Incomplete decoder shape for family …`、`Invalid decoder selection storage`、`Invalid lookup shape for decoder family …`、`Invalid selection, storage or activity code …`、`Decoder result or activity mismatch in family …`、`Decoder result slots overlap in …` | `lib/transform/grhsim-partition/shape.cpp` · `planDecoder`、`planStorageAndScopes`；`lib/transform/grhsim-partition/verify-plan.cpp` · `checkDecoders`、`checkDecoderStatements`、`verifyShape` |
| 事件模式混箱的局部计划须保留每个解码比较成员，禁止替换或省略其结果，族输入及行结果禁止别名替换及下沉为写口守卫私有值。同箱普通成员继续按局部规划重放校验 | `Invalid decoder local member coverage`、`Local rewrite changes a decoder input`、`Local rewrite changes a held decoder row` | `lib/transform/grhsim-partition/verify-plan.cpp` · `verifyLocalPlan` |
| 传统输出校验 Output 锥语句且无活动绑定／延迟标志。活动驱动无 Output 锥语句和分块端点，只有延迟且有绑定时 `afterOutput` 非空。绑定数等于普通输出数加双向端口数的两倍，顺序为普通输出、每个双向端口的 `_out` 后 `_oe`，对应值及 `model_.` 后缀唯一成员有效。Compute 来自 Compute 定义且为有生产者的输出边界；Event 来自 Event 定义；输入直通来自无定义的普通输入或双向输入。直接绑定要求延迟关闭且每值至多一个 | `Legacy output shape has activity-driven port bindings`、`Activity-driven output shape contains an Output cone`、`Activity-driven output shape has inconsistent deferred publication`、`Activity-driven port binding count differs from the graph`、`Invalid activity-driven binding for output port …` | `lib/transform/grhsim-partition/verify-plan.cpp` · `checkOutputPorts`、`verifyShape` |
| 显式 InitSpec 非空，类型属性向量齐全等长且范围编码最小为 -1（-1 表示缺省）。`0 ≤ start ≤ 叶数`、`0 ≤ count ≤ 叶数-start`，种类、值、随机标志和种子符合 E-21 | `State initialization must not be empty`、`Incomplete typed InitSpec attributes`、`Invalid InitSpec range encoding`、`Initializer start is outside the state`、`Initializer count is outside the state`、`fill initializer requires an array`、`Initializer is missing its value`、`random flag belongs to fill initializers`、`Seed belongs to random initializers` | `lib/dialect/grh/builders.cpp` · `explicitStateInitSpec`、`validateInitSpec`；`lib/transform/grhsim-emit/shape.cpp` · `addState` |
| 模型目录与检查点目录不重合且不是其祖先；发布入口拒绝其收到的符号链接、已有非目录和禁覆盖的非空目录。香山脚本先解析显式路径，再交给发布入口。模型文件须完整写入、能取长度和改名，计行须读到 EOF | `Model output overlaps the checkpoint directory: …`、`Model output must be a directory: …`、`Model output directory is not empty: …`、`Cannot write F54 model artifact …`、`Cannot count lines in F54 model artifact …` 或文件系统改名错误 | `scripts/grhsim/emit.py` · `generate_staged`、`publish_model`；`scripts/wolvrix_xs_grhsim.py` · `run_event_staged`；`lib/emit/grhsim-emit/writer.cpp` · `writeFile` |
| 运算发射：Real 字面量完整解析，普通成员恰有一个结果，局部位片种类、存储引用及局部选择有效 | `Unsupported real literal …`、`Expected one result for …`、`Invalid stage-three projected expression`、`Stage-three operand has no storage: …`、`Invalid stage-three local selection`、`Unsupported stage-three operation …` | `lib/transform/grhsim-emit/shape.cpp` · `literal`、`Lowering::pure`、`Lowering::make`；`lib/transform/grhsim-emit/shape-internal.hpp` · `Lowering::storage` |
| 重复构造的 `rep`、宽度及乘积；数组构造的元素及结果类型；组合更新的布局、分组、类型与范围 | `grh.replicate result width does not match replication count and operand width`；`grh.arrayCreate requires identical Logic element types; result must have width N*W, shape [N]+S and matching signedness/domain`；组合更新报 `grh.combArrayUpdate index count is negative or overflows`、`grh.combArrayUpdate operand groups exceed the operand list`、`grh.combArrayUpdate has operands outside its declared groups` 或基数组、结果、各组 `update N: …` 类型错误 | `lib/dialect/grh/ops.cpp` · `ReplicateDefination::verify`、`ArrayCreateDefination::verify`、`CombArrayUpdateView::CombArrayUpdateView`、`CombArrayUpdateDefination::verifyLayout` |
| 边沿检测的输入、输出、边沿类型、初值、采样域和更新策略 | `edgeDetect requires one scalar Logic bit and returns an unsigned TwoState bit`、`Unknown edge mode`、`TwoState event history cannot contain X/Z`、`Event history must be a one-bit literal`、`edgeDetect requires a sampling scope and unconditional per-round history update` | `lib/dialect/grhsim/ops.cpp` · `edgeVerifier` |
| 系统函数及任务名、函数效果和采样身份、任务 fire 及使能、过程类型与字面格式 | `System function name is empty`、`System function effect does not match its name`、`Non-pure function requires sample identity and scope`、`Invalid task fire/callCond`、`Task name is empty`、`Task process kind is empty`、`Literal task format requires a FIRRTL printf write`。发射名不支持或任务为 final 时分别报 `Unsupported stage-three system function $…`／`Unsupported stage-three system task $…` | `lib/dialect/grhsim/ops.cpp` · `taskVerifier`、`functionVerifier`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::systemFunction`、`Lowering::systemTask` |
| 系统任务格式的宽度及精度 | `GRHSIM display field exceeds its limit` | `lib/emit/grhsim-emit/runtime_text.hpp` · `fieldNumber` |
| DPI fire 及使能、过程类型、导入和调用签名 | `Invalid DPI fire/callCond`、`DPI process kind is empty`、`DPI import does not resolve`、`DPI metadata lengths differ`、`DPI call/import hasReturn differs`、`Unknown DPI argument direction`、返回类型或入出参数数量/类型不匹配诊断。发射拒绝 >64 位 Logic 返回值并报 `DPI packed vectors require output arguments` | `lib/dialect/grhsim/ops.cpp` · `dpiVerifier`、`dpiSignature`；`lib/transform/grhsim-emit/shape.cpp` · `Lowering::dpi` |
| readmem 的数组形状、路径、格式、范围及运行时进制/文件内容 | `readmem requires an array, a file and hex/bin format`、`Initializer start is outside the state`、`Initializer count is outside the state`、`GRHSIM readmem radix`；地址非法、X/Z/?、空或溢出，界内数据词非法或空，块注释未结束及 I/O 失败分别报 `GRHSIM invalid readmem digit`、`GRHSIM readmem address contains unknown bits`、`GRHSIM readmem address is empty`、`GRHSIM readmem address overflow`、`GRHSIM readmem has an empty data token`、`GRHSIM unterminated readmem comment`、`GRHSIM cannot open readmem file: …`、`GRHSIM cannot read memory file: …` | `lib/dialect/grh/builders.cpp` · `validateInitSpec`；`lib/emit/grhsim-emit/runtime_text.hpp` · `readmem`、`ReadmemTokens::next`、`readAddress`、`detail::readmemDigit`、`detail::parseReadmem`、`detail::visitReadmem` |
| 图值叶宽对齐后超过 `int32_t` 上限，或 Logic 乘法、除法和取余的输入或结果超过 E-10 的宽度限制 | `GRHSIM public port width exceeds int32_t after alignment`、`GRHSIM _BitInt mul/div/mod width … exceeds the arithmetic limit of 131072 bits` | `lib/transform/grhsim-emit/shape.cpp` · `publicLogicWidth`；`lib/transform/grhsim-partition/shape.cpp` · `accountArithmeticWidth` |
| 端口净化名冲突、图或固定点体出现四态 Logic、固定点体引用失效、生成头的原生位宽能力不足 | `Event-staged port names collide after C++ sanitization: …`、`Four-state Logic is unsupported by event-staged at …`、`Missing fixed-point body …`、`#error "event-staged model requires _BitInt support up to …"` | `lib/transform/grhsim-emit/shape.cpp` · `addPublicPort`、`requireTwoState`、`makeOperation`；`lib/transform/grhsim-partition/shape.cpp` · `planStorageAndScopes`；`lib/emit/grhsim-emit/writer.cpp` · `renderHeader` |
| 宿主兼容入口和文件任务参数及 I/O | 启用运行时性能剖析或对未生成波形支持的模型请求波形时抛 `std::logic_error`，文本为 `GRH runtime profiling is unsupported` 或 `GRH waveform capture is unsupported`。文件任务报 `GRHSIM file task has no descriptor`、`GRHSIM system task requires a numeric file descriptor`、`GRHSIM invalid file descriptor`、`GRHSIM cannot write task file`、`GRHSIM cannot close task file`，保留的 fflush 路径可报 `GRHSIM cannot flush task file` | `lib/transform/grhsim-emit/skeleton.cpp` · `addPublicApi`；`lib/emit/grhsim-emit/runtime_text.hpp` · `asDescriptor`、`Runtime::taskArguments`、`Runtime::write`、`Runtime::close` |
| FST 打开、变量声明、字符串长度、时间顺序及写入 | `Cannot open GRHSIM FST waveform`、`Cannot declare GRHSIM FST signal`、`GRHSIM FST string too long`、`GRHSIM FST time moved backwards`、`GRHSIM FST write failed` | `lib/emit/grhsim-emit/waveform_runtime_text.hpp` · `Waveform`、`add`、`sample`、`dump` |
| 快照与状态采样互斥，运行时无打开的任务文件、已注册的 monitor 或待执行 strobe，头部及校验和匹配 | `GRHSIM snapshot cannot be combined with state sampling`、`GRHSIM snapshot requires closed files and no pending task callbacks`、`GRHSIM incompatible snapshot header or model`、`GRHSIM snapshot string exceeds 1 GiB`、`GRHSIM snapshot checksum mismatch` | `lib/transform/grhsim-emit/skeleton.cpp` · `makeSkeleton`；`lib/emit/grhsim-emit/snapshot_runtime_text.hpp` · `snapshotRuntimeMethod`、`GrhSnapshotArchive` |
| 求值轮及各固定点独立的运行期迭代上限 | 额度用尽且仍变化时报 `GRH event schedule did not converge` 或 `GRHSIM fixed-point unit did not converge: …` | `lib/transform/grhsim-emit/skeleton.cpp` · `addPublicApi`、`addFixedPoints`；`lib/emit/grhsim-emit/runtime_text.hpp` · `fixedPoint` |
| 运行时快照的打开、写入、关闭、改名及路径准备；节点表和生成期统计的写入 | 快照输出 `Cannot write GRHSIM dynamic counts …` 或 `Cannot prepare GRHSIM dynamic count output` 到标准错误；节点表和生成期统计分别报 `Cannot write stage-three dynamic count metadata …`、`Cannot write stage-three statistics …` | `lib/emit/grhsim-emit/writer.cpp` · `renderDynamicCounts`；`lib/transform/grhsim-emit/passes.cpp` · `writeDynamicCountMetadata`、`writeStatsRecord` |
| 来源所属图有效，虚拟行与来源 ID 在 E-24 的范围内 | `Missing C++ provenance source graph`、`F54 virtual source exceeds the C++ line number limit`、`F54 provenance ID exceeds 32 bits` | `lib/emit/grhsim-emit/writer.cpp` · `ProvenanceWriter::owningGraph`、`writeModel`、`provenanceId` |
