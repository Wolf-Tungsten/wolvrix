# GRHSIM 单次生成与 CCD 识别

## 单次生成边界与可选画像引导

默认生成时只使用当前设计、静态代价和目标布局，不加载任何外部指导数据；
`grhsim-guide -source=predefined` 只从当前图构造合成活动记录。

- 生成期只使用内置分图算法，不探测、编译或链接外部划分库。
  分层 State-Cut 外层分岛、多组宏任务与岛内线程分配均使用内置多级 KM1 超图划分（`native-km1`）。
- 默认路径不读取外部轨迹、环境变量或历史分图结果。所有可选画像引导必须通过显式 CLI / pass 参数开启，不读取 `std::getenv` 环境变量：
  - **可选状态轨迹引导（`GrhSrc01` / `GrhSrc02`）**：通过 `grhsim-guide -source=bool-diff -state-trace=PATH[:WEIGHT]`（外层 CLI `--state-trace`）显式提供，按 RTL 规范符号名匹配状态与输入端口，与线程数和拓扑解耦，未命中符号安全回退静态先验。可通过 `-gen-emit-state-trace=1`（外层 CLI `--emit-state-trace`）由内建轻量采集器生成通用 `GrhSrc02` 轨迹。
  - **相关活动场景**：指定 `--state-trace` 时，外层 CLI 的 `--portable-scenarios N` 默认为 96，取值为 0 到 256 的整数。设为 0 可关闭场景提取并保留轨迹引导的布局。直接调用 `grhsim-guide -source=bool-diff` 时，`-portable-scenarios=N` 默认为 0。实际场景数受轨迹中可用转换数限制。启用岛内场景调度时，调度器从中等距抽取最多 48 个场景，可用场景少于两个时使用单个确定性代价估计。
  - **可选分层 Warm-Start 引导**：通过 `-gen-warmstart-islands=PATH`（`#GrhIslandAssign01`）与 `-gen-warmstart-profile=PATH`（`#GrhWarmStartProfile01`）显式加载岛归属锚点与实测岛/状态开销，由有界边界微调器在复制率、导出数与远端带宽护栏内优化热点岛均衡。
- 运行时采样、诊断输出和同一进程内的调度调整不要求二次生成，仍可用。
  显式启用静态分层划分不需要历史数据。

## 从请求到绑核

生成期决定逻辑布局，运行期只验证能否按该布局放置线程。共享 L3 是通信局部性
的近似，不是芯片物理编号；不表示 NUMA 距离、异构缓存容量或核心负载。

1. `grhsim-release/bin/grhsim` 使用显式 `--threads GxC` 时无需探测生成机硬件。
   显式布局、分图参数和检查点均限制为最多 64 组、总计最多 256 线程。
   对多线程 `--threads N`，在生成进程的亲和性集合内枚举 `cache/index*/level` 和 `type`，
   只接受唯一的三级 Unified 缓存。用 `shared_cpu_list` 构组，用
   `thread_siblings_list` 去重 SMT，校验组成员互相一致且同核线程不跨组。
2. 在不超过 64 组的范围内选择能等分 N 的最少组数。元数据不可靠或无解时，
   打印原因并使用 `1xN` 平坦计划，不减少线程数，也不声称机器只有一个 CCD。
   分图的 cones、merge 和 emit 复用同一结果，不固化 CPU ID。
3. MTask、NBA owner 和稀疏提交使用 Schedule 的组数，不再按 8 核猜测。
   无 Guide、无 State-Cut 的双组仍走原双组路径。多组 LegacyFallback 对已选
   线程按组距离计费，不把尚未分组的节点当作已锁定的组。任务的 homeCcd
   取最终线程号除以组宽。显式开启分层 State-Cut 时可把组细分为逻辑岛。
4. Linux 线程池每次启动读取当前亲和性。在允许集合中，按最小 CPU ID 排序的
   L3 组内先选各物理核的最小可用 ID，优先填满完整组，再补其他物理核、SMT。
   线程 0 是调用线程。允许 CPU 数不足或设置 `options.schedule.pin = false` 时不绑核。
   不检测闲忙，不在运行中迁核；并发实例请分别用 `taskset -c` 限定 CPU。
5. 唤醒与汇合使用编译布局，超过 64 组时退为一个唤醒域，避免超出位掩码。
   缺元数据、组宽不匹配、用了 SMT 补位、未绑核或任一绑核失败时，不启用
   物理距离评分和跨组迁移限制。已生成的逻辑分区及其依赖不变。
   局部性使用编译组宽，`options.schedule.locality = false` 可禁用该策略。
   可用 `options.schedule.topologyDebug = true` 打印布局、校验结果、有效宽度和按线程号排列的
   CPU ID；`-1` 表示该线程绑核失败。默认不向仿真输出写入诊断。

## 布局示例

| 允许的物理核 | 请求 | 生成结果 |
| --- | --- | --- |
| 8 + 8，第二组含 SMT | 8、12、16 | 1×8、2×6、2×8 |
| 同上 | 15、24 | 平坦 1×15、1×24 |
| 同上 | 显式 1x16 | 1×16，不推断为双组 |
| 8 组各 8 核 | 64 | 8×8 |
| 8 + 4 | 12 | 平坦 1×12；目前不支持不等宽组 |
| 4 + 4，仅允许第二组的 SMT 兄弟 | 8 | 2×4 |

非 Linux、无法读取 sysfs 或超出运行期固定亲和性掩码范围时，不依赖物理拓扑。
若生成机和运行机不同，建议显式指定目标布局；运行期不会重新分图。
