# memory-init-check

## 功能概述

`memory-init-check` 检查带 `shape` 的 GRH `grh.registerDecl` 声明上的显式初始化步骤。

## 详细说明

Pass 通过 `explicitStateInitSpec` 读取声明上的步骤。它检查属性数组的类型和长度，
以及步骤种类、值、文件格式、seed 和叶元素地址范围的合法性。允许后续步骤覆盖同一数组位置。
声明省略显式初始化时通过此检查。 [GRH 寄存器初始化语义](../grh/grh-ir.md#kregister)

## 使用示例

```bash
# 基本使用
wolvrix --pass=memory-init-check input.sv

# 在综合流程中使用
wolvrix --pass=simplify --pass=memory-init-check input.sv
```

步骤不完整或字段非法时，pass 报告出错的声明和原因，图保持原样。
