# redundant-elim (内部 Pass)

## 功能概述

`redundant-elim` 是一个内部 pass，由 `simplify` pass 调用，用于内联简单的赋值操作并消除冗余的临时变量。

## 详细说明

该 pass 执行多种局部优化来消除冗余的运算和值，包括赋值内联、公共子表达式消除（CSE）和逻辑优化。

### 优化类型

#### 1. 赋值内联（Assign Inlining）

将简单的 `grh.assign` 操作内联到其使用者中：

```
%tmp = grh.assign %src
%result = grh.add %tmp, %b
```
优化为：
```
%result = grh.add %src, %b
```

仅当源与目标的宽度、符号性以及 shape 完全一致时才内联。shape 不一致的
`grh.assign` 是聚合 pack/unpack 转换点（而非纯改名）；内联它会通过
`replaceResult` 把聚合 shape 回填到按扁平声明的值（例如输出端口）上，
破坏其声明类型（CASE_009 回归）。

#### 2. 常量传播到输出

将驱动输出端口的常量直接绑定到输出：

```
%const = grh.constant { value = 8'hFF }
%out = grh.assign %const
```
优化为：
```
%out = grh.constant { value = 8'hFF }
```

#### 3. 单操作数连接消除

消除单操作数的 `grh.concat`：

```
%result = grh.concat %a
```
优化为直接使用 `%a`。

#### 4. 逻辑或优化

检测 `A || !A` 模式并替换为常量 1：

```
%not_a = grh.logicNot %a
%result = grh.logicOr %a, %not_a
```
优化为：
```
%result = grh.constant { value = 1'b1 }
```

#### 5. NOT/XOR 折叠

将 `NOT(XOR(...))` 转换为 `XNOR`：

```
%xor = grh.bitXor %a, %b
%result = grh.bitNot %xor
```
优化为：
```
%result = grh.bitXnor %a, %b
```

#### 6. 公共子表达式消除（CSE）

识别并消除重复的计算：

```
%t1 = grh.add %a, %b
%t2 = grh.add %a, %b  // 重复
```
优化为：
```
%t1 = grh.add %a, %b
// %t2 被替换为 %t1
```

CSE 使用工作队列。替换 `%t2` 前将其消费者入队，因此消费者即使存放在
生产者之前，也会以更新后的操作数重算签名；连续的重复表达式链可以在一次
pass 调用内合并。同一操作最多在队列中出现一次，已擦除操作不再处理。
替换输入时更新用户的版本标记，签名表命中时据此核对代表操作是否仍然存活且
签名未过期；类型与 shape 检查继续
限制可合并的值。该队列与签名表只在一次图处理内存在，不跨 simplify 迭代缓存。

带 `firrtl.node.*` attrs 的图从第一次 simplify 起执行 node 作用域约束：
功能签名排除这些来源属性，但 primitive CSE 还必须匹配 members 作用域。
不同源 node 的内部公共计算保持独立；无标注 SV 不与受保护区域合并。
完整执行 leaf 确定后，CSE 可在同一 leaf 内共享，不能跨执行归属。
常量仍可去重，纯别名可以简化；结果根转到输入或另一个 node 时用透明
`grh.assign` 保存映射。数组归一化与局部融合也遵守该边界，细节见
[node 属性合约](../ingest/node-attributes.md)。完整 node 判等与共享门槛属于
后续独立 pass，不由本 pass 的 primitive CSE 实现。

## CSE 候选条件

要成为 CSE 候选，运算必须：

1. 无副作用（不是存储器、实例等）
2. 只有一个结果值
3. 结果不是端口值
4. 结果是临时符号（以 `_val_` 开头）
5. 所有操作数都有效

## 与 Simplify Pass 的关系

该 pass 通常不直接调用，而是通过 `simplify` pass 间接使用：

```bash
# 通过 simplify 间接使用
wolvrix --pass=simplify input.sv
```

## 注意事项

- 这是内部 pass，不对外暴露为独立的 transform 选项
- CSE 使用哈希表进行高效的重复检测
- 属性值在比较时会被排序以确保一致性
- 输出端口的常量驱动会被特殊处理以保留端口名称
