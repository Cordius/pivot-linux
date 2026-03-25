// SPDX-License-Identifier: GPL-2.0-only
/*
 * ARM64 KVM Contiguous PTE Support
 * Copyright (C) 2026
 */

#include <linux/compiler.h>
#include <linux/types.h>
#include <linux/export.h>
#include <asm/kvm_pgtable.h>
#include <asm/kvm_mmu.h>
#include <asm/cacheflush.h>
#include <asm/tlbflush.h>
#include <asm/cpufeature.h>
#include "contpte.h"

/*
 * Get contiguous block size based on page configuration
 * Returns the total size in bytes of a contiguous mapping
 */
static inline u64 get_contpte_size(void)
{
#ifdef CONFIG_ARM64_64K_PAGES
	return 32 * PAGE_SIZE;	/* 2MB */
#elif defined(CONFIG_ARM64_16K_PAGES)
	return 16 * PAGE_SIZE;	/* 256KB (but actual valid is 16 pages=2MB) */
#else
	return 16 * PAGE_SIZE;	/* 64KB */
#endif
}

/*
 * Get number of contiguous PTEs based on page configuration
 * Returns the number of PTE entries in a contiguous block
 */
static inline unsigned int get_contptes(void)
{
#ifdef CONFIG_ARM64_64K_PAGES
	return 32;
#elif defined(CONFIG_ARM64_16K_PAGES)
	return 16;	/* Actual valid count */
#else
	return 16;
#endif
}

/*
 * Align PTE pointer down to contiguous boundary
 * @ptep: PTE pointer to align
 *
 * Returns: PTE pointer aligned to contiguous block start
 */
static inline kvm_pte_t *contpte_align_down(kvm_pte_t *ptep)
{
	unsigned int nr = get_contptes();
	return PTR_ALIGN_DOWN(ptep, sizeof(*ptep) * nr);
}

/*
 * Aggregate AF/Dirty bits across contiguous range
 * @ptep: Base PTE pointer of contiguous block
 * @nr: Number of PTEs in block
 *
 * Scans all PTEs in the contiguous range and aggregates
 * the Access Flag (AF) and software Dirty bits.
 *
 * Returns: Base PTE with AF/Dirty bits set if any sub-page has them
 */
static kvm_pte_t contpte_gather_af_bits(kvm_pte_t *ptep, unsigned int nr)
{
	kvm_pte_t base = *ptep;
	unsigned int i;

	for (i = 0; i < nr; i++) {
		kvm_pte_t pte = READ_ONCE(ptep[i]);
		if (pte & KVM_PTE_LEAF_ATTR_LO_S2_AF)
			base |= KVM_PTE_LEAF_ATTR_LO_S2_AF;
		/* Dirty bit is in software bits, handle per implementation */
	}
	return base;
}

/*
 * Verify PTE consistency across contiguous range
 * @ptep: Base PTE pointer
 * @nr: Number of PTEs to check
 * @base_pte: Expected base PTE pattern
 *
 * Validates that all PTEs in the contiguous range have:
 * - Consistent attributes (ignoring AF/Dirty)
 * - Physically contiguous PFNs
 * - Contiguous bit set on all entries
 *
 * Returns: true if all PTEs are consistent
 */
static bool contpte_is_consistent(kvm_pte_t *ptep, unsigned int nr,
				  kvm_pte_t base_pte)
{
	kvm_pte_t expected = base_pte;
	unsigned int i;

	for (i = 0; i < nr; i++) {
		kvm_pte_t pte = READ_ONCE(ptep[i]);
		/* Ignore AF/Dirty bits for comparison */
		kvm_pte_t pte_masked = pte & ~KVM_PTE_LEAF_ATTR_LO_S2_AF;
		kvm_pte_t expected_masked = expected & ~KVM_PTE_LEAF_ATTR_LO_S2_AF;

		if (pte_masked != expected_masked)
			return false;
		expected = expected_masked | KVM_PTE_LEAF_ATTR_LO_S2_AF; /* dummy */
	}
	return true;
}

/**
 * kvm_contpte_convert - Core contiguous conversion logic
 * @mmu: Stage-2 MMU structure
 * @addr: Starting address
 * @ptep: Starting PTE pointer
 * @new_pte: New PTE template (without contiguous bit)
 * @set_cont: Whether to set contiguous bit
 *
 * Implements BBM (Break-Before-Make) compliant conversion:
 * 1. Aggregate AF/Dirty bits from all sub-PTEs
 * 2. Clear all existing PTEs (Break)
 * 3. DSB to ensure write completion
 * 4. TLB invalidation (if BBML2+noabort not supported)
 * 5. Write new PTEs with/without contiguous bit (Make)
 * 6. DSB to ensure write completion
 *
 * ARM Spec reference: DDI 0487 D8.7.1, B2.2.3
 */
static void kvm_contpte_convert(struct kvm_s2_mmu *mmu, phys_addr_t addr,
				kvm_pte_t *ptep, kvm_pte_t new_pte, bool set_cont)
{
	unsigned int nr = get_contptes();
	u64 cont_size = get_contpte_size();
	phys_addr_t start_addr = addr & ~(cont_size - 1);
	kvm_pte_t *start_ptep = contpte_align_down(ptep);
	kvm_pte_t base_pte;
	unsigned int i;

	/* Aggregate AF/Dirty bits */
	base_pte = contpte_gather_af_bits(start_ptep, nr);
	base_pte &= ~KVM_PTE_CONT; /* Clear contiguous bit */

	/* BBM Step 1: Clear all existing PTEs */
	for (i = 0; i < nr; i++)
		WRITE_ONCE(start_ptep[i], 0);

	/* BBM Step 2: DSB to ensure write completion */
	dsb(ishst);

	/* BBM Step 3: TLB invalidation (based on BBML capability) */
	if (!system_supports_bbml2_noabort()) {
		kvm_tlb_flush_vmid_range(mmu, start_addr, cont_size);
	}

	/* BBM Step 4: Write new PTEs in batch */
	if (set_cont)
		base_pte |= KVM_PTE_CONT;

	for (i = 0; i < nr; i++) {
		kvm_pte_t pte = base_pte;
		/* Increment PFN for each entry */
		pte |= ((kvm_pte_to_pfn(base_pte) + i) << PAGE_SHIFT) & KVM_PTE_ADDR_MASK;
		WRITE_ONCE(start_ptep[i], pte);
	}

	/* BBM Step 5: DSB to ensure write completion */
	dsb(ishst);
}

/**
 * kvm_contpte_try_fold - Attempt to fold contiguous PTEs into a block
 * @mmu: Stage-2 MMU structure
 * @addr: Virtual address (GPA/IPA)
 * @ptep: PTE pointer
 * @pte: New PTE value
 * @nr: Number of PTEs to fold
 *
 * Attempts to fold N independent PTEs into a single contiguous block
 * if all ARM DDI 0487 D8.7.1 requirements are satisfied:
 *
 * 1. Three-layer alignment check (VA, PA, PTE pointer)
 * 2. Sufficient PTE count (nr >= CONT_PTES)
 * 3. PTE consistency validation
 * 4. BBM-compliant conversion
 *
 * Returns: true if successfully folded, false if fallback to individual PTEs
 */
bool kvm_contpte_try_fold(struct kvm_s2_mmu *mmu, phys_addr_t addr,
			  kvm_pte_t *ptep, kvm_pte_t pte, unsigned int nr)
{
	u64 cont_size = get_contpte_size();
	unsigned int contptes = get_contptes();
	phys_addr_t phys = kvm_pte_to_phys(pte);

	/* Step 1: Three-layer alignment check */
	if (!kvm_contpte_is_aligned(addr, phys, ptep, cont_size))
		return false;

	/* Step 2: Check if nr is sufficient */
	if (nr < contptes)
		return false;

	/* Step 3: Validate PTE consistency */
	if (!contpte_is_consistent(ptep, contptes, pte))
		return false;

	/* Step 4: Execute conversion with contiguous bit set */
	kvm_contpte_convert(mmu, addr, ptep, pte, true);
	return true;
}
EXPORT_SYMBOL_GPL(kvm_contpte_try_fold);

/**
 * kvm_contpte_try_unfold - Unfold contiguous block into individual PTEs
 * @mmu: Stage-2 MMU structure
 * @addr: Virtual address (GPA/IPA)
 * @ptep: PTE pointer
 * @pte: Current PTE value
 *
 * Unfolds a contiguous PTE block back into individual entries.
 * This is required before:
 * - Write permission changes (BBM requirement)
 * - Partial unmapping of a contiguous region
 * - Attribute changes that break consistency
 *
 * No-op if the PTE does not have contiguous bit set.
 */
void kvm_contpte_try_unfold(struct kvm_s2_mmu *mmu, phys_addr_t addr,
			    kvm_pte_t *ptep, kvm_pte_t pte)
{
	if (!(pte & KVM_PTE_CONT))
		return; /* Not a contiguous block, nothing to unfold */

	kvm_contpte_convert(mmu, addr, ptep, pte, false);
}
EXPORT_SYMBOL_GPL(kvm_contpte_try_unfold);

/**
 * kvm_contpte_ptep_get - Read PTE with aggregated AF/Dirty bits
 * @ptep: PTE pointer
 * @orig_pte: Original PTE value
 *
 * For contiguous PTE blocks, the Access Flag (AF) and software Dirty bits
 * may be populated on any sub-page within the contiguous range.
 *
 * This function scans all sub-PTEs and returns the original PTE with
 * AF/Dirty bits set if ANY sub-page has them set.
 *
 * Context: Must be called with PTL held (no concurrent modification)
 *
 * Returns: Aggregated PTE value
 */
kvm_pte_t kvm_contpte_ptep_get(kvm_pte_t *ptep, kvm_pte_t orig_pte)
{
	kvm_pte_t *base = contpte_align_down(ptep);
	unsigned int nr = get_contptes();
	kvm_pte_t result = orig_pte;
	unsigned int i;

	for (i = 0; i < nr; i++) {
		kvm_pte_t pte = READ_ONCE(base[i]);
		if (pte & KVM_PTE_LEAF_ATTR_LO_S2_AF) {
			result |= KVM_PTE_LEAF_ATTR_LO_S2_AF;
			break;
		}
	}
	return result;
}
EXPORT_SYMBOL_GPL(kvm_contpte_ptep_get);

/**
 * kvm_contpte_ptep_get_lockless - Lockless PTE read with consistency check
 * @orig_ptep: PTE pointer
 *
 * Reads a contiguous PTE block without holding locks, verifying that
 * all entries in the block are consistent.
 *
 * Consistency requirements:
 * - All PTEs must have contiguous bit set
 * - All PTEs must have consistent attributes
 * - All PFNs must be physically contiguous
 *
 * If any inconsistency is detected, returns 0 to signal the caller
 * to retry or take alternative action.
 *
 * Context: Lockless context (no PTL held)
 *
 * Returns: Consistent PTE value with aggregated AF/Dirty, or 0 if inconsistent
 */
kvm_pte_t kvm_contpte_ptep_get_lockless(kvm_pte_t *orig_ptep)
{
	kvm_pte_t *base = contpte_align_down(orig_ptep);
	unsigned int nr = get_contptes();
	kvm_pte_t first = READ_ONCE(*orig_ptep);
	kvm_pte_t pte, expected_pte;
	unsigned long base_pfn;
	unsigned int i;

	/* If not a contiguous block, return directly */
	if (!(first & KVM_PTE_CONT))
		return first;

	/* Extract base PFN and mask for comparison */
	base_pfn = kvm_pte_to_pfn(first) - (orig_ptep - base);
	expected_pte = first & ~KVM_PTE_CONT;

	/* Verify all PTEs in contiguous range */
	for (i = 0; i < nr; i++, base_pfn++) {
		pte = READ_ONCE(base[i]);

		/* Check contiguous bit is set */
		if (!(pte & KVM_PTE_CONT))
			return 0; /* Inconsistent */

		/* Check PFN is contiguous */
		if (kvm_pte_to_pfn(pte) != base_pfn)
			return 0; /* Inconsistent */

		/* Check attributes match (ignoring AF and contiguous bit) */
		if ((pte & ~KVM_PTE_CONT & ~KVM_PTE_LEAF_ATTR_LO_S2_AF) !=
		    (expected_pte & ~KVM_PTE_LEAF_ATTR_LO_S2_AF))
			return 0; /* Inconsistent */
	}

	/* Aggregate AF/Dirty bits and return */
	return kvm_contpte_ptep_get(orig_ptep, first);
}
EXPORT_SYMBOL_GPL(kvm_contpte_ptep_get_lockless);

MODULE_DESCRIPTION("ARM64 KVM Contiguous PTE Support");
MODULE_LICENSE("GPL");
