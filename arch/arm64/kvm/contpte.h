/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ARM64 KVM Contiguous PTE Support
 * Copyright (C) 2026
 */

#ifndef __ARM64_KVM_CONTPTE_H__
#define __ARM64_KVM_CONTPTE_H__

#include <asm/kvm_pgtable.h>
#include <linux/types.h>

/*
 * Contiguous PTE alignment macros
 *
 * These macros enforce the ARM DDI 0487 D8.7.1 specification requirements
 * for contiguous bit usage in Stage-2 page tables.
 */

/**
 * IS_CONTPTE_ALIGNED - Check if address is contiguous-aligned
 * @addr: Address to check (GPA or IPA)
 * @size: Contiguous region size (CONT_PTE_SIZE)
 *
 * Returns: true if address is aligned to contiguous boundary
 */
#define IS_CONTPTE_ALIGNED(addr, size) (((addr) & ((size) - 1)) == 0)

/**
 * IS_CONTPTE_PTR_ALIGNED - Check if PTE pointer is contiguous-aligned
 * @ptep: PTE pointer
 * @nr: Number of PTEs in contiguous block
 *
 * Returns: true if pointer is aligned for contiguous mapping
 */
#define IS_CONTPTE_PTR_ALIGNED(ptep, nr) \
	(((unsigned long)(ptep) & ((nr) * sizeof(kvm_pte_t) - 1)) == 0)

/**
 * kvm_contpte_is_aligned - Three-layer contiguous alignment check
 * @addr: Virtual address (GPA/IPA)
 * @phys: Physical address
 * @ptep: PTE pointer
 * @cont_size: Contiguous region size (CONT_PTE_SIZE)
 *
 * ARM DDI 0487 D8.7.1 requires three alignment conditions for contiguous bit:
 * 1. Virtual address aligned to CONT_PTE_SIZE
 * 2. Physical address aligned to CONT_PTE_SIZE
 * 3. PTE pointer aligned to (CONT_PTES * sizeof(kvm_pte_t))
 *
 * Returns: true if all alignment requirements are satisfied
 */
static inline bool kvm_contpte_is_aligned(phys_addr_t addr, phys_addr_t phys,
					  kvm_pte_t *ptep, u64 cont_size)
{
	if (addr & (cont_size - 1))
		return false;
	if (phys & (cont_size - 1))
		return false;
	if ((unsigned long)ptep & (cont_size - 1))
		return false;
	return true;
}

/**
 * kvm_contpte_try_fold - Attempt to fold contiguous PTEs into a block
 * @mmu: Stage-2 MMU structure
 * @addr: Virtual address (GPA/IPA)
 * @ptep: PTE pointer
 * @pte: New PTE value
 * @nr: Number of PTEs to fold
 *
 * Attempts to set the contiguous bit on a range of PTEs if all
 * alignment and consistency conditions are met.
 *
 * Returns: true if successfully folded into contiguous block
 */
bool kvm_contpte_try_fold(struct kvm_s2_mmu *mmu, phys_addr_t addr,
			  kvm_pte_t *ptep, kvm_pte_t pte, unsigned int nr);

/**
 * kvm_contpte_try_unfold - Unfold contiguous block into individual PTEs
 * @mmu: Stage-2 MMU structure
 * @addr: Virtual address (GPA/IPA)
 * @ptep: PTE pointer
 * @pte: Current PTE value
 *
 * Clears the contiguous bit on a range of PTEs, typically before
 * modifying individual entries in a contiguous block.
 */
void kvm_contpte_try_unfold(struct kvm_s2_mmu *mmu, phys_addr_t addr,
			    kvm_pte_t *ptep, kvm_pte_t pte);

/**
 * kvm_contpte_ptep_get - Read PTE with aggregated AF/Dirty bits
 * @ptep: PTE pointer
 * @orig_pte: Original PTE value
 *
 * For contiguous PTE blocks, the Access Flag (AF) and Dirty bits
 * may be set on any sub-page. This function aggregates these bits
 * across all entries in the contiguous range and returns a PTE
 * with AF/Dirty set if any sub-page has them set.
 *
 * Returns: Aggregated PTE value
 */
kvm_pte_t kvm_contpte_ptep_get(kvm_pte_t *ptep, kvm_pte_t orig_pte);

/**
 * kvm_contpte_ptep_get_lockless - Lockless PTE read with consistency check
 * @orig_ptep: PTE pointer
 *
 * Reads a contiguous PTE block without locks, verifying that all
 * entries in the block are consistent. If inconsistency is detected,
 * returns 0 to indicate the caller should retry or take alternative action.
 *
 * Returns: Consistent PTE value, or 0 if inconsistent
 */
kvm_pte_t kvm_contpte_ptep_get_lockless(kvm_pte_t *orig_ptep);

#endif /* __ARM64_KVM_CONTPTE_H__ */
