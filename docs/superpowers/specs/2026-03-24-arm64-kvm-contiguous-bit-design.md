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

### 2.1 ARM Contiguous Bit 规范 (ARM DDI 0487 D8.7.1)

根据 ARM ARM DDI 0487 D8.7.1（Stage-2 描述符字段）：

**Contiguous Bit 位置**：
- Stage-2 Block/Table 描述符：bit 52
- Stage-2 Page 描述符：bit 52

**关键架构约束**：

1. **对齐要求 (Alignment)**：
   - 虚拟地址必须对齐到 contiguous 区域边界
   - 物理地址必须对齐到 contiguous 区域边界
   - PTE 指针必须在 contiguous 边界对齐

2. **Contiguous 块大小**：
   | 页大小 | 转换级别 | N (连续条目数) | 映射总大小 |
   |--------|----------|----------------|------------|
   | 4KB    | Level 3 (PTE) | 16 | 64KB |
   | 4KB    | Level 2 (PMD) | 32 | 32MB |
   | 16KB   | Level 3 (PTE) | 16 | 256KB |
   | 16KB   | Level 2 (PMD) | 16 | 32MB |
   | 64KB   | Level 3 (PTE) | 32 | 2MB |
   | 64KB   | Level 2 (PMD) | 16 | 512MB |

3. **Software 使用要求**：
   - 必须确保 N 个 PTE 都映射连续物理页
   - 所有 PTE 的属性字段必须一致（除 AF/Dirty 外）
   - 不允许部分覆盖 contiguous 区域
   - 修改 contiguous 区域必须遵循 BBM 协议

4. **实现定义行为**：
   - 处理器可以忽略 contiguous hint
   - TLB 可以自由选择是否合并条目
   - 软件不能依赖特定的 TLB 行为

### 2.2 Linux 内核 Contiguous 配置

根据 `arch/arm64/Kconfig` 和 `arch/arm64/include/asm/pgtable-hwdef.h`：

**Kconfig 配置**：
```c
config ARM64_CONT_PTE_SHIFT
    int
    default 5 if PAGE_SIZE_64KB    // 2^5 = 32 页
    default 7 if PAGE_SIZE_16KB    // 2^7 = 128 页 (但实际使用 16 页)
    default 4                      // 2^4 = 16 页 (4KB)

config ARM64_CONT_PMD_SHIFT
    int
    default 5 if PAGE_SIZE_64KB    // 2^5 = 32 块
    default 5 if PAGE_SIZE_16KB    // 2^5 = 32 块
    default 4                      // 2^4 = 16 块
```

**实际映射大小计算**：
```c
// arch/arm64/include/asm/pgtable-hwdef.h
#define CONT_PTE_SHIFT    (CONFIG_ARM64_CONT_PTE_SHIFT + PAGE_SHIFT)
#define CONT_PTES         (1 << (CONT_PTE_SHIFT - PAGE_SHIFT))
#define CONT_PTE_SIZE     (CONT_PTES * PAGE_SIZE)
```

**最终支持的映射大小**：
| 页大小 | CONFIG_ARM64_CONT_PTE_SHIFT | CONT_PTES | CONT_PTE_SIZE |
|--------|----------------------------|-----------|---------------|
| 4KB    | 4                          | 16        | 64KB          |
| 16KB   | 7                          | 128       | 2MB (16 页有效)  |
| 64KB   | 5                          | 32        | 2MB           |

**注意**：16KB 页配置下，虽然 CONT_PTES=128，但实际 contiguous 块仅使用 16 页（2MB），
这是因为 ARM spec 规定 16KB 页在 Level 3 的 contiguous 块大小为 16 页。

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

#### 4.4.1 Contiguous Fold 流程（严格对齐检查）

```c
kvm_contpte_try_fold():
1. 虚拟地址对齐检查：
   - addr % CONT_PTE_SIZE == 0
   - 如果不对齐，直接返回 false

2. 物理地址对齐检查：
   - phys % CONT_PTE_SIZE == 0
   - 如果不对齐，直接返回 false

3. PTE 指针对齐检查：
   - ptep % (CONT_PTES * sizeof(kvm_pte_t)) == 0
   - 如果不对齐，直接返回 false

4. 检查 folio 覆盖范围：
   - folio_start <= cont_start
   - folio_end >= cont_end
   - 必须完全覆盖 contiguous 块

5. 验证所有 PTE 一致性：
   for i in 0..CONT_PTES-1:
     - pte[i] 必须是有效叶描述符
     - pte[i] 的 PFN 必须连续：pte_pfn(pte[i]) == base_pfn + i
     - pte[i] 的属性必须一致（忽略 AF/Dirty）
       - ATTRINDX[2:0] 相同
       - AP[1:0] 相同
       - SH[1:0] 相同
       - PXN/UXN 相同

6. 调用 kvm_contpte_convert() 执行转换
7. 返回 true 表示成功
```

**对齐常量定义**：
```c
// 64KB 页配置示例
#define CONT_PTE_SHIFT      5
#define CONT_PTES           (1UL << CONT_PTE_SHIFT)  // 32
#define CONT_PTE_SIZE       (CONT_PTES * PAGE_SIZE)  // 2MB
#define CONT_PTE_MASK       (~(CONT_PTE_SIZE - 1))

// 对齐检查宏
#define IS_CONTPTE_ALIGNED(addr)  (((addr) & (CONT_PTE_SIZE - 1)) == 0)
#define IS_CONTPTE_PTR_ALIGNED(ptep) \
    (((unsigned long)(ptep) & (CONT_PTES * sizeof(kvm_pte_t) - 1)) == 0)
```

#### 4.4.2 Contiguous Convert 流程（BBM 合规）

```c
kvm_contpte_convert():
1. 对齐到 contiguous 块边界：
   start_addr = addr & CONT_PTE_MASK
   start_ptep = (ptep *)ALIGN_DOWN(ptep, CONT_PTES * sizeof(kvm_pte_t))

2. 聚合所有子 PTE 的 AF/Dirty 位：
   base_pte = pte[0] & ~CONT_PTE_BIT
   for i in 0..CONT_PTES-1:
     if pte[i] has AF bit:
       base_pte |= PTE_AF
     if pte[i] has Dirty bit:
       base_pte |= PTE_DIRTY

3. 开始 BBM (Break-Before-Make) 序列：

   a) 清除所有原有 PTE（置为 invalid）：
      for i in 0..CONT_PTES-1:
        old_pte = __ptep_get_and_clear(start_ptep[i])
        stage2_pte_write(start_ptep[i], KVM_INVALID_PTE)

   b) DSB ISHST 确保所有 PTE 写入完成

   c) TLB 无效化（根据 BBML 能力）：
      if !system_supports_bbml2_noabort():
        // BBML0/1: 必须立即无效化 TLB
        kvm_tlb_flush_vmid_range(mmu, start_addr, CONT_PTE_SIZE)
      else:
        // BBML2+noabort: 可延迟到最终 flush
        // TLB 冲突由硬件处理

   d) 批量写入新 PTE（设置 contiguous bit）：
      new_pte = base_pte | PTE_CONT
      for i in 0..CONT_PTES-1:
        stage2_pte_write(start_ptep[i], new_pte)
        new_pte = pte_advance_pfn(new_pte, 1)

   e) DSB ISHST 确保所有 PTE 写入完成

4. 可选：ICache 无效化（如果映射为 executable）
```

**BBM 合规性说明**：
- BBM Level 0: 必须 Break（无效化）→ DSB → Make
- BBM Level 1: 某些属性变更可免 Break
- BBM Level 2+noabort: 权限放宽可免 Break，由硬件处理冲突

**ARM Spec 依据**：
- D8.7.1: "Software must ensure that no translation lookup can access a descriptor while it is being updated"
- B2.2.3: Break-Before-Make 要求

#### 4.4.3 Contiguous Unfold 流程

```c
kvm_contpte_try_unfold():
1. 检查 PTE 是否有 contiguous bit：
   if !(pte & PTE_CONT):
     return  // 无需展开

2. 清除 contiguous bit：
   new_pte = pte & ~PTE_CONT

3. 调用 kvm_contpte_convert() 展开为独立 PTE：
   -  BBM 序列无效化原有 contiguous 条目
   -  写入 N 个独立 PTE（每个 PFN 递增）

4. TLB 无效化（如果 BBML2 不支持）
```

**注意**：Unfold 操作主要在以下场景触发：
- 写保护变更（写权限添加/移除）
- 部分区域取消映射
- 属性变更（如 memory type 更改）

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

| 风险 | 说明 | 缓解措施 | Spec 依据 |
|------|------|----------|-----------|
| Alignment 违反 | 地址/物理页/PTE 未对齐导致未定义行为 | 三层对齐检查：VA、PA、ptep | D8.7.1 |
| BBM 协议违反 | 未正确执行 BBM 导致 TLB 冲突 | 严格遵循 `contpte_convert()` BBM 序列 | B2.2.3 |
| 部分覆盖 | folio 未完全覆盖 contiguous 块 | 检查 folio_start/cont_start 关系 | D8.7.1 |
| 并发竞争 | 多 VCPU 并发修改 PTE | 持有 mmu_lock，使用原子操作 | - |
| 硬件兼容性 | 旧硬件不支持 BBML2 | 运行时检测 `system_supports_bbml2_noabort()` | - |
| 性能回归 | 频繁 fold/unfold 开销 | 设置 hysteresis，避免抖动 | - |
| 属性不一致 | N 个 PTE 属性字段不匹配 | 逐项验证 ATTRINDX/AP/SH/PXN/UXN | D8.7.1 |

### 7.1 强制对齐检查（KVM 实现必须遵守）

```c
// 所有检查必须通过才能使用 contiguous bit
static bool kvm_contpte_is_aligned(phys_addr_t addr, phys_addr_t phys,
                                   kvm_pte_t *ptep)
{
    // 1. 虚拟地址对齐
    if (addr & (CONT_PTE_SIZE - 1))
        return false;

    // 2. 物理地址对齐
    if (phys & (CONT_PTE_SIZE - 1))
        return false;

    // 3. PTE 指针对齐
    if ((unsigned long)ptep & (CONT_PTES * sizeof(kvm_pte_t) - 1))
        return false;

    return true;
}
```

**违反对齐要求的后果**：
- ARM spec: "The results are UNPREDICTABLE"
- 可能症状：TLB 未命中、数据损坏、系统崩溃
- **KVM 策略**：对齐检查失败时静默退回到独立 PTE 映射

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
