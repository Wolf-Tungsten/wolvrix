# activity-schedule

## 功能概述

`activity-schedule` 为单个 GRH graph 构建静态活动调度，并把结果写入 session，供
GrhSIM 执行计划分析和 C++ 发射使用。输入可以带 SemanticTree。默认执行 plain
调度，可以显式开启 event-region 合并。

这个 pass 不会生成新的 wrapper/module，但会：

- 为缺失 symbol 的可分区 op 补内部 symbol
- 冻结 graph 并建立 def-use 信息
- 按 `ActivityOpClass` 分类 op，包括数据源、提交操作、计算操作和声明
- 将 `ActivityOpClass::Source` 到 compute op 的 use 前置 clone
- 构造 compute node / commit node 中间模型
- 在 compute-node cluster DAG 上执行 plain coarsen 和连续分段
- 展开最终 `computeSupernode` / `commitSupernode` 调度模型
- 将算子分组、依赖和活动传播信息写入 session

## 路径语义

`-path` 的解析规则和其他 path-based pass 一致。

- 单段路径：直接按 graph 名选中目标 graph
- 多段路径：`<root>.<inst>...`

多段路径从 root graph 开始，逐层按实例 `instanceName` 查找，并通过实例的
`moduleName` 进入下一级 graph。

## 选项

`ActivityScheduleOptions` 定义在
[activity_schedule.hpp](../../include/transform/activity_schedule.hpp)。

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `-path` | 无 | 目标 graph / 实例路径，必填 |
| `-max-op-in-compute-supernode` | `128` | compute-node cluster coarsen 和连续分段的 op 数上限 |
| `-max-op-in-compute-node` | `8192` | 单个 compute node 吸收 op 的上限 |
| `-max-op-in-commit-supernode` | `4096` | 单个 commit supernode 的 sink op 数上限。启用 guard/event buckets 时，较大的上限允许合并同事件的分组，同时保留原分组供发射器布局使用 |
| `-local-shared-compute-max-fanout` | `4` | local shared compute clone 的 fanout 上限 |
| `-local-shared-compute-max-width` | `256` | local shared compute clone 的 value 宽度上限 |
| `-split-oversize-compute-node-max-ops` | `0` | 超大 compute node split 的 chunk 上限；为 0 时使用 `max-op-in-compute-supernode` |
| `-enable-coarsen` | `true` | 对 compute-node clusters 执行合并 |
| `-enable-chain-merge` | `true` | 执行 `out1` 和 `in1` 合并。设为 `false` 时，coarsen 仍可合并 siblings |
| `-enable-local-shared-compute` | `false` | 允许克隆局部共享 compute producer |
| `-commit-guard-event-buckets` | `true` | 按 guard 和 event 对 commit 操作分组 |
| `-split-oversize-compute-nodes` | `false` | materialize 阶段拆分超过上限的单个 compute node |
| `-declared-value-compute-node-boundary` | `false` | 把带 declared symbol 的 value 作为 compute-node 截断边界 |
| `-final-topo-policy` | `level-id` | 最终 supernode 拓扑序。也可使用 `level-op` 或 `ready-op` |
| `-event-regions` | `false` | 合并只传到同一寄存器提交组的完整 compute nodes |
| `-event-regions-shared` | `false` | 合并具有相同多个终点集合的计算组。需要开启 `-event-regions` |
| `-event-regions-shared-cost-guard` | `false` | 仅在至少一项结构成本降低且所有结构成本均未增加时采用共享合并。需要开启 `-event-regions-shared` |
| `-event-regions-shared-cycle-refinement` | `false` | 必要时拆开分组以消除合并后形成的环。需要开启 `-event-regions-shared` |
| `-event-regions-shared-connected` | `false` | 按计算连通性或相同激活输入选择共享计算组。需要开启 `-event-regions-shared` |
| `-export-compute-dag` | 无 | 导出 `wolvrix.compute-op-dag.v1` compute op DAG JSON |

## Plain 调度路径

当前主路径如下：

1. `buildActivityOpData(...)` 收集可调度 op，并按 operand def-use 建 op-level DAG。
2. `cloneSourceUsesForCompute(...)` 复制 source-class op 到 compute 用户侧；source-class
   value 到 commit 的 use 保留原始 value。
3. 如果发生 clone，pass 重新 `freeze()` 并重建 `ActivityOpData` / `opClasses`。
4. `buildComputeNodeRewrite(...)` 先按 sink event key / guard key 构造 `commitNodes`，
   再从 commit input、output/inout 根和无 result compute op 出发构造 `computeNodes`。
5. `buildComputeDag(...)` 基于 compute node 的 `boundaryInputs` 建 compute-node DAG；
   如果产生 cycle，会把相关多 op compute node 拆回 singleton 后重建。
6. `materializeComputeNodeSchedule(...)` 从每个 compute node 的 singleton cluster 开始，
   在 cluster DAG 上执行 plain coarsen。
7. 对 coarsen 后的 cluster topo 序列做连续分段，分段上限为
   `max-op-in-compute-supernode`。
8. 展开 compute segment 为 `computeSupernode`，追加 commit node 形成
   `commitSupernode`，然后重建最终 `dag`、`value_fanout`、`topo_order` 和
   `state_read_supernodes`。

plain coarsen 每轮按以下顺序尝试合并：

- `out1`：producer 只有一个 compute successor
- `in1`：consumer 只有一个 compute predecessor
- `siblings`：拥有相同 predecessor 集合的 sibling clusters

所有合并都受 `max-op-in-compute-supernode` 约束，并在批量合并后重新做 topo check。
`out1` 和 `in1` 按合并可以消去的不同边界值数量给候选合并排序。

连续分段只决定 topo 序列中相邻 cluster 如何切成 compute supernode，不做任意 DAG
partition。分段成本是：

```text
incoming_boundary_activation_edges + 1
```

同成本时偏向更长 segment。

## Event regions

Event-region 合并在默认分组完成后执行，并保留提交顺序。共享合并的 cost guard
检查计算组数、边界值数、边界激活边数和状态读激活边数。候选分组未通过检查时，
使用进入共享合并前的调度。

## Session 输出

对 `path=<target>`，pass 写入以下 key：

- `<target>.activity_schedule.supernode_to_ops`
- `<target>.activity_schedule.op_to_supernode`
- `<target>.activity_schedule.commit_locality_group_by_op`
- `<target>.activity_schedule.commit_locality_group_order`
- `<target>.activity_schedule.dag`
- `<target>.activity_schedule.supernode_kind`
- `<target>.activity_schedule.compute_nodes_by_supernode`
- `<target>.activity_schedule.value_fanout`
- `<target>.activity_schedule.topo_order`
- `<target>.activity_schedule.state_read_supernodes`
- `<target>.activity_schedule.summary_stats`

`summary_stats` 是最终调度的结构统计 JSON。提交局部分组的顺序为发射器提供布局信息，
每个状态的写入优先级由 `writerOrder` 确定。`level-id` 会计算局部分组布局顺序。

## Compute DAG 导出

`-export-compute-dag=<path>` 在 `buildComputeNodeRewrite(...)` 之后、最终分组之前
导出 compute 侧 op DAG。

导出语义：

- JSON `format` 固定为 `wolvrix.compute-op-dag.v1`
- `options.node_granularity` 固定为 `op`
- node 对应一个 compute op
- `op_id` 记录原始 GRH operation id
- `topo_pos` 是导出时重新排序后的 op-level topo 位置
- edge 对应从 `src` op result value 到 `dst` op operand 的依赖
- `options.edge_weight` 固定为 `value_bitwidth_words`
- `edges[].values[]` 记录该 op pair 上的 distinct value，每个 value 只带 `id` 和 `width`
- `edges[].weight = ceil(sum(edges[].values[].width) / 64)`，最小为 1
- 不导出 commit node / sink op
