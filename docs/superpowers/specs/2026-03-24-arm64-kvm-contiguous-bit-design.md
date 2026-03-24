# ARM64 KVM Stage-2 Contiguous PTE 支持设计文档

## 1. 概述

### 1.1 问题描述

当前 ARM64 KVM Stage-2 页表实现未利用 ARM 架构提供的 contiguous bit 优化机制，导致：
- 所有映射均使用独立 PTE，即使物理连续的页也各自占用 TLB 条目
- 64KB 页大小配置下，连续 2MB 区域需要 32 个 TLB 条目
- TLB miss 率偏高，内存密集型负载性能受影响

### 1.2 设计目标

- **主要目标**：在 KVM Stage-2 页表中支持 contiguous bit，减少 TLB 压力
- **性能目标**：TLB miss 率降低 50%（64KB 页配置下理论值 16:1）
- **兼容性目标**：支持 4KB/16KB/64KB 三种页大小配置
- **稳定性目标**：最小化对现有代码的影响，保持 Stage-2 映射语义不变

### 1.3 术语定义

| 术语 | 定义 |
|------|------|
| Contiguous Bit | PTE 第 52 位，提示 MMU 可将连续条目缓存到单个 TLB 条目 |
| CONT_PTE | 可合并为单个 TLB 条目的连续 PTE 数量 |
| CONT_PTE_SIZE | contiguous 块覆盖的总字节数 |
| BBML | Break-Before-Make Level，ARM 架构页表更新协议 |
| Stage-2 MMU | KVM 第二级地址转换（GPA→HPA） |

---

## 2. 技术背景

### 2.1 ARM Contiguous Bit 规范

根据 ARM ARM DDI 0487 D4.5.3：
- Contiguous bit 是 PTE 的 bit 52
- 当设置时，提示 MMU 该 PTE 属于一组连续条目
- 这组连续条目可以被缓存到单个 TLB 条目中
- 这是性能提示，不影响功能正确性

### 2.2 支持的映射大小

根据 `Documentation/arch/arm64/hugetlbpage.rst`：

| 页大小 | CONT PTE | CONT PMD | 备注 |
|--------|----------|----------|------|
| 4KB    | 64KB (16 页) | 32MB | |
| 16KB   | 2MB (16 页) | 1GB | |
| 64KB   | 2MB (32 页) | 16GB | 目标场景 |

### 2.3 通用 MMU 参考实现

`arch/arm64/mm/contpte.c` 提供了用户空间页表的 contiguous 优化：

**核心函数：**
- `__contpte_try_fold()` - 将 16/32 个独立 PTE 折叠为单个 contiguous 块
- `__contpte_try_unfold()` - 展开 contiguous 块为独立 PTE
- `contpte_convert()` - 核心转换逻辑，处理 BBML 要求
- `contpte_ptep_get()` - 读取 PTE 时聚合 AF/Dirty 位
- `contpte_ptep_get_lockless()` - 无锁一致读取
- `contpte_set_ptes()` - 批量 PTE 设置，自动优化

**关键设计：**
1. **Break-Before-Make (BBML)**：写权限变更必须先无效化再映射
2. **聚合 AF/Dirty 位**：OR 操作跨所有子 PTE
3. **一致性检查**：lockless 读取需验证整个 contiguous 范围
4. **BBML 优化**：FEAT_BBML2+noabort 可减少不必要的 TLB flush

---

## 3. 方案选择

### 3.1 方案 A：最小改动 - Batch PTE 设置

**描述**：修改 `stage2_map_walker_try_leaf()` 在批量映射时设置 contiguous bit

**优点**：
- 改动最小，仅需修改 pgtable.c 单一文件
- 风险低，不影响现有单页映射路径

**缺点**：
- 仅在首次映射时生效
- 权限变更/aging 时可能丢失 contiguous 状态
- 需要 caller 显式传递批量大小参数

### 3.2 方案 B：独立 KVM Contiguous 模块（推荐）

**描述**：新增 `arch/arm64/kvm/contpte.c`，提供 KVM Stage-2 专用的 contiguous 操作 API

**优点**：
- 逻辑清晰，与通用 MMU 代码隔离
- 便于维护和调试
- 可选择性在关键路径集成
- 不影响现有映射逻辑

**缺点**：
- 代码重复，约 300-400 行
- 需要手动维护与通用 MMU 的一致性

### 3.3 方案 C：页表 Walker 原生支持

**描述**：修改 `kvm_pgtable_stage2_map()` walker 主动检测 contiguous 范围

**优点**：
- 性能最优，所有映射路径自动受益
- 代码最简洁

**缺点**：
- 改动最大，需要深入修改 pgtable walker 逻辑
- 风险最高，影响所有 Stage-2 映射
- 需要 extensive 测试验证

### 3.4 最终选择：方案 B + 渐进优化

**决策理由**：
1. **稳定性优先**：独立模块不影响现有映射逻辑
2. **快速收益**：先在 `kvm_set_user_memory_region()` 批量调用点使用
3. **可扩展**：后续可将 contiguous 逻辑整合进 walker（方案 C）

---

## 4. 详细设计

### 4.1 目录结构

```
arch/arm64/kvm/
├── contpte.c              # 新增：KVM Stage-2 Contiguous PTE 实现
├── contpte.h              # 新增：API 头文件
└── hyp/pgtable.c          # 修改：集成 contiguous 映射调用点
```

### 4.2 核心数据结构

```c
// 无需新增数据结构，复用现有 kvm_pte_t 类型
// Contiguous bit 通过 PTE 标志位操作
```

### 4.3 API 接口设计

```c
// arch/arm64/kvm/contpte.h

#ifndef __ARM64_KVM_CONTPTE_H__
#define __ARM64_KVM_CONTPTE_H__

#include <asm/kvm_pgtable.h>

/**
 * kvm_contpte_try_fold - 尝试将连续 PTE 折叠为 contiguous 块
 * @mmu: Stage-2 MMU 结构
 * @addr: 虚拟地址（GPA）
 * @ptep: PTE 指针
 * @pte: 新 PTE 值
 * @nr: PTE 数量
 *
 * 返回：是否成功折叠
 */
bool kvm_contpte_try_fold(struct kvm_s2_mmu *mmu, phys_addr_t addr,
                          kvm_pte_t *ptep, kvm_pte_t pte, unsigned int nr);

/**
 * kvm_contpte_try_unfold - 展开 contiguous 块为独立 PTE
 * @mmu: Stage-2 MMU 结构
 * @addr: 虚拟地址（GPA）
 * @ptep: PTE 指针
 * @pte: 当前 PTE 值
 */
void kvm_contpte_try_unfold(struct kvm_s2_mmu *mmu, phys_addr_t addr,
                            kvm_pte_t *ptep, kvm_pte_t pte);

/**
 * kvm_contpte_set_ptes - 批量设置 PTE，自动应用 contiguous 优化
 * @mmu: Stage-2 MMU 结构
 * @addr: 起始虚拟地址（GPA）
 * @ptep: 起始 PTE 指针
 * @pte: PTE 模板
 * @nr: PTE 数量
 *
 * 返回：0 成功，-errno 失败
 */
int kvm_contpte_set_ptes(struct kvm_s2_mmu *mmu, phys_addr_t addr,
                         kvm_pte_t *ptep, kvm_pte_t pte, unsigned int nr);

/**
 * kvm_contpte_ptep_get - 读取 PTE（聚合 AF/Dirty 位）
 * @ptep: PTE 指针
 * @orig_pte: 原始 PTE 值
 *
 * 返回：聚合后的 PTE 值
 */
kvm_pte_t kvm_contpte_ptep_get(kvm_pte_t *ptep, kvm_pte_t orig_pte);

/**
 * kvm_contpte_ptep_get_lockless - 无锁读取 PTE
 * @orig_ptep: PTE 指针
 *
 * 返回：一致的 PTE 值
 */
kvm_pte_t kvm_contpte_ptep_get_lockless(kvm_pte_t *orig_ptep);

#endif /* __ARM64_KVM_CONTPTE_H__ */
```

### 4.4 关键算法流程

#### 4.4.1 Contiguous Fold 流程

```
kvm_contpte_try_fold():
1. 检查页大小对齐（64KB 页需 32 页对齐）
2. 检查物理地址对齐（2MB 对齐）
3. 检查 folio 覆盖范围（必须完全覆盖 contiguous 块）
4. 验证所有 PTE 一致性：
   - 所有 PTE 有效
   - PFN 连续
   - 保护属性一致（忽略 AF/Dirty）
5. 调用 kvm_contpte_convert() 执行转换
6. 返回成功
```

#### 4.4.2 Contiguous Convert 流程

```
kvm_contpte_convert():
1. 对齐到 contiguous 块边界
2. 开始 BBM 序列：
   a. 聚合所有子 PTE 的 AF/Dirty 位
   b. 清除原有 PTE（无效化）
   c. 如果 FEAT_BBML2+noabort 不支持，执行 TLB flush
3. 批量写入新 PTE（设置 contiguous bit）
4. DSB 确保写入完成
```

#### 4.4.3 Contiguous Unfold 流程

```
kvm_contpte_try_unfold():
1. 检查 PTE 是否有 contiguous bit
2. 清除 contiguous bit
3. 调用 kvm_contpte_convert() 展开为独立 PTE
```

### 4.5 与 Stage-2 Map 集成

修改 `arch/arm64/kvm/hyp/pgtable.c` 中的 `stage2_map_walker_try_leaf()`：

```c
static int stage2_map_walker_try_leaf(const struct kvm_pgtable_visit_ctx *ctx,
                                      struct stage2_map_data *data)
{
    kvm_pte_t new;
    u64 phys = stage2_map_walker_phys_addr(ctx, data);
    u64 granule = kvm_granule_size(ctx->level);
    struct kvm_pgtable *pgt = data->mmu->pgt;

    // ... 现有检查逻辑 ...

    if (!data->annotation)
        new = kvm_init_valid_leaf_pte(phys, data->attr, ctx->level);
    else
        new = kvm_init_invalid_leaf_owner(data->owner_id);

    // 新增：尝试 contiguous fold
    if (data->force_contiguous && ctx->level == KVM_PGTABLE_LAST_LEVEL) {
        if (kvm_contpte_try_fold(data->mmu, ctx->addr, ctx->ptep, new,
                                 data->nr_contiguous)) {
            return 0;
        }
    }

    // ... 现有 PTE 设置逻辑 ...
}
```

### 4.6 锁和同步

**锁要求**：
- 所有 contiguous 操作必须在 `kvm->mmu_lock` 持有下执行
- PTE 更新遵循 BBM 协议
- TLB flush 使用 `kvm_tlb_flush_vmid_range()`

**并发安全**：
- `kvm_contpte_ptep_get_lockless()` 提供无锁读取
- 一致性检查通过重试机制保证

---

## 5. 实现计划

### 5.1 阶段一：基础实现

1. 创建 `arch/arm64/kvm/contpte.c`
2. 实现核心函数：
   - `kvm_contpte_try_fold()`
   - `kvm_contpte_try_unfold()`
   - `kvm_contpte_convert()`
3. 创建 `arch/arm64/kvm/contpte.h`
4. 添加 Kconfig 配置选项 `CONFIG_KVM_CONTIGUOUS_BIT`

### 5.2 阶段二：集成测试

1. 修改 `kvm_pgtable_stage2_map()` 批量调用点
2. 添加 KUnit 单元测试
3. 性能基准测试（TLB miss 率、内存带宽）

### 5.3 阶段三：优化完善

1. 集成 `kvm_contpte_set_ptes()` 批量 API
2. 优化 AF/Dirty 位聚合逻辑
3. BBML2+noabort 优化

---

## 6. 测试策略

### 6.1 单元测试

- PTE fold/unfold 正确性验证
- AF/Dirty 位聚合验证
- 边界条件测试（非对齐地址、部分覆盖）

### 6.2 集成测试

- VM 创建/销毁压力测试
- 内存映射/取消映射循环测试
- Live migration 兼容性测试

### 6.3 性能测试

**基准测试**：
- TLB miss 率（perf -e dtlb_load_misses.miss_causes_pa_st）
- 内存带宽（stream triad）
- 延迟敏感负载（latency benchmark）

**预期收益**：
| 页大小 | TLB 条目减少 | 预期 TLB miss 降低 |
|--------|--------------|-------------------|
| 4KB    | 16:1         | 40-50% |
| 16KB   | 16:1         | 40-50% |
| 64KB   | 32:1         | 50-60% |

---

## 7. 风险点和缓解措施

| 风险 | 说明 | 缓解措施 |
|------|------|----------|
| BBM 协议违反 | 未正确执行 BBM 导致 TLB 冲突 | 严格遵循 `contpte_convert()` 流程 |
| 并发竞争 | 多 VCPU 并发修改 PTE | 持有 mmu_lock，使用原子操作 |
| 硬件兼容性 | 旧硬件不支持 BBML2 | 运行时检测 `system_supports_bbml2_noabort()` |
| 性能回归 | 频繁 fold/unfold 开销 | 设置 hysteresis，避免抖动 |

---

## 8. 参考资料

- ARM Architecture Reference Manual (ARM DDI 0487L.a) - D4.5.3 Contiguous Bit
- `arch/arm64/mm/contpte.c` - 通用 MMU 参考实现
- `Documentation/arch/arm64/hugetlbpage.rst` - HugeTLB 页文档
- `Documentation/virt/kvm/` - KVM 文档

---

**文档版本**：1.0
**创建日期**：2026-03-24
**审核状态**：待审核
