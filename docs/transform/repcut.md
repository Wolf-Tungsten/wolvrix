# repcut

## 功能概述

`repcut` pass 对指定路径对应的单个 graph 执行 RepCut 超图分区，并将该 graph 重建为一个 wrapper graph，内部实例化若干个分区子图。

该 pass 只作用于一个 graph，不会递归分区其内部实例指向的子图。

## 路径语义

`repcut` 使用 `-path` 指定目标。

支持两种形式：

- 单段路径：直接按 graph 名选中目标 graph
- 多段路径：`<root>.<inst>...`

多段路径解析规则：

1. 第 1 段是 root graph 名
2. 从第 2 段开始，每一段都按当前 graph 中实例的 `instanceName` 匹配
3. 找到该实例后，读取它的 `moduleName` 跳转到下一级 graph
4. 最终得到被分区的目标 graph

例如：

- `SimTop.logic_part` 表示从 `SimTop` 中，沿实例 `logic_part` 进入其 `moduleName`

## 拆分后的命名规则

假设 `repcut` 最终作用到 graph `SimTop_logic_part`，并分成 3 个分区，则会创建：

- `SimTop_logic_part_repcut_part0`
- `SimTop_logic_part_repcut_part1`
- `SimTop_logic_part_repcut_part2`

如果名称已被占用，会自动追加后缀，如 `_1`。

同时，原 graph 名 `SimTop_logic_part` 会被重建为 wrapper graph。该 wrapper 内部的实例名是：

- `part_0`
- `part_1`
- `part_2`

对应的 `moduleName` 分别是各个 `*_repcut_part*` graph。

## 行为概述

`repcut` 会：

1. 对目标 graph 建立 RepCut 分区输入
2. 根据写端口、DPI 调用和系统任务的逻辑锥，以及读端口使用关系、状态归属等信息进行切分
3. 为每个分区生成一个新的 graph
4. 删除原 graph
5. 用同名 wrapper graph 重建该 graph
6. 在 wrapper 中实例化各分区 graph，并补齐跨分区连接

这意味着“外部看到的模块名不变，内部结构变成 wrapper + part graphs”。

## 主要选项

| 选项 | 默认值 | 说明 |
|------|--------|------|
| `-path` | 无 | 目标路径，必填 |
| `-partition-count` | `2` | 分区数，必须 `>= 2` |
| `-imbalance-factor` | `0.015` | 分区不平衡因子 |
| `-work-dir` | `.` | 中间文件输出目录 |
| `-partitioner` | `mt-kahypar` | 调用内嵌 Mt-KaHyPar 求解器，或用 `assignment-replay` 重放原生 session 提供的标签 |
| `-mtkahypar-preset` | `deterministic-quality` | mt-kahypar 预设；`repcut` 会强制使用确定性 preset |
| `-mtkahypar-threads` | `0` | 线程数，`0` 表示后端默认 |
| `-weight-mode` | `baseline` | `closure-aware` 将共享计算的份额计入超图平衡权重，并用实际闭包负载细化求解结果 |
| `-cost-model` | `legacy` | 可选 `verilator-v1`、`verilator-lowered-v1`、`grhsim-v1` |
| `-communication-weight-scale` | `1` | 超边通信权重倍率 |
| `-communication-receiver-weight-scale` | `0` | 闭包细化中的接收侧通信权重 |
| `-communication-value-edge-weight-scale` | `0` | 多 ASC 消费的宽值增加独立的通信超边 |
| `-max-boundary-bundle-bits` | `2048` | 物理包的位宽上限，`0` 表示不限。接收端按原始位序重组超宽值 |
| `-initial-assignment` | `solver` | `grhsim-terminal-v1` 和 `grhsim-terminal-state-v1` 需要 `grhsim-v1`、`closure-aware` 和求解器后端，并依据资源预算放置终端 ASC |
| `-initial-core-imbalance-factor` | `0.05` | 终端 ASC 分配中用于求解核心超图的不平衡因子 |
| `-keep-intermediate-files` | false | 是否保留中间文件 |

原生流程设置 `RepcutOptions::replicateClockGateLatches` 或
`WOLVRIX_REPCUT_REPLICATE_CLOCK_GATE=1` 后，会把满足条件的一位锁存器及其输入组合锥复制到消费分区。
组合锥可依赖主输入、常量、仅由上升沿更新的寄存器和可复制的上游锁存器。其余锁存器读和非上升沿状态读使用独立的边界包。

## 示例

### 使用 Python Session 求解

使用带 Mt-KaHyPar 的 Wolvrix Python 包。以 graph 名 `top_logic_part` 为目标，
也可以用实例路径 `SimTop.logic_part` 定位层级中的目标 graph。

```python
import wolvrix

with wolvrix.Session() as session:
    session.read_json_file("input.json")
    session.run_pass("repcut", design="design.main", path="top_logic_part",
                     partition_count=8, work_dir="ptmp/repcut")
```

### 使用原生 P22D 工具重放

原生工具从单顶层的 GRHB 检查点读取图，从文本文件读取按 ASC 顺序排列的分区标签。
求解和重放使用同一份输入图，每个 ASC 有一个从 `0` 到 `partition_count - 1`
的标签。工具把读出的标签作为 `RepcutReplayAssignment` 写入 session 的
`<path>.repcut.replay_assignment` 槽，并设置 `partitioner=assignment-replay`。
P22D 使用独立求解器生成这些标签。

```bash
checkpoint=ptmp/repcut/memory.grhb
assignment=ptmp/repcut/assignment.txt
output=ptmp/repcut/replay
make grhsim32_partition \
  GRHSIM32_PARTITION_ARGS="replay $checkpoint $output 32 $assignment --emit-package $output/package"
```

重放产生分区后的 GRH。`--emit-package` 同时请求生成 GrhSIM C++ 包。

## 前置条件

- 先解析跨模块引用，并把目标 graph 内的实例和黑盒展开为实际逻辑。目标 graph 中的 `grh.instance` 和 `grh.blackbox` 会触发输入错误。
- 输入可以带 SemanticTree。`grh.systemTask` 和 `grh.dpicCall` 作为有副作用的提交操作参与分区，跨区使用的调用结果通过边界端口传播。

## 注意事项

- 多段路径按实例名解析，不按模块名解析
- `-mtkahypar-preset=quality` / `highest-quality` 会映射到 `deterministic-quality`，`default` 会映射到 `deterministic`；`large-k` 不再适用于 `repcut`
- 该 pass 只分区目标 graph 一层，不会继续递归分区其内部实例
- 若目标 graph 原来是 top graph，重建后会重新标记为 top；否则不会改变 top 集合
- 分区数上限当前为 `4096`
- 重建后的 wrapper graph 会保留原 graph 名，因此从父层进入该 graph 的既有实例路径不需要改写
