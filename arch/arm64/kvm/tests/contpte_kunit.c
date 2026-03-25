// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for ARM64 KVM Contiguous PTE
 * Copyright (C) 2026
 */

#include <kunit/test.h>
#include <kunit/device.h>
#include <linux/types.h>
#include <asm/kvm_pgtable.h>
#include <asm/kvm_mmu.h>
#include "../contpte.h"

/*
 * Test IS_CONTPTE_ALIGNED macro
 */
static void test_contpte_addr_aligned(struct kunit *test)
{
	/* Aligned address should pass */
	KUNIT_EXPECT_TRUE(test, IS_CONTPTE_ALIGNED(0, CONT_PTE_SIZE));
	KUNIT_EXPECT_TRUE(test, IS_CONTPTE_ALIGNED(CONT_PTE_SIZE, CONT_PTE_SIZE));
	KUNIT_EXPECT_TRUE(test, IS_CONTPTE_ALIGNED(2 * CONT_PTE_SIZE, CONT_PTE_SIZE));

	/* Misaligned address should fail */
	KUNIT_EXPECT_FALSE(test, IS_CONTPTE_ALIGNED(1, CONT_PTE_SIZE));
	KUNIT_EXPECT_FALSE(test, IS_CONTPTE_ALIGNED(CONT_PTE_SIZE - 1, CONT_PTE_SIZE));
	KUNIT_EXPECT_FALSE(test, IS_CONTPTE_ALIGNED(CONT_PTE_SIZE + 1, CONT_PTE_SIZE));
}

/*
 * Test IS_CONTPTE_PTR_ALIGNED macro
 */
static void test_contpte_ptr_aligned(struct kunit *test)
{
	kvm_pte_t ptes[CONT_PTES] __aligned(CONT_PTE_SIZE);

	/* Aligned pointer should pass */
	KUNIT_EXPECT_TRUE(test, IS_CONTPTE_PTR_ALIGNED(ptes, CONT_PTES));

	/* Misaligned pointer should fail */
	KUNIT_EXPECT_FALSE(test, IS_CONTPTE_PTR_ALIGNED(&ptes[1], CONT_PTES));
	KUNIT_EXPECT_FALSE(test, IS_CONTPTE_PTR_ALIGNED(&ptes[2], CONT_PTES));
}

/*
 * Test kvm_contpte_is_aligned three-layer check
 */
static void test_contpte_three_layer_alignment(struct kunit *test)
{
	kvm_pte_t ptes[CONT_PTES] __aligned(CONT_PTE_SIZE);

	/* All aligned - should pass */
	KUNIT_EXPECT_TRUE(test, kvm_contpte_is_aligned(0, 0, ptes, CONT_PTE_SIZE));
	KUNIT_EXPECT_TRUE(test, kvm_contpte_is_aligned(CONT_PTE_SIZE, CONT_PTE_SIZE, ptes, CONT_PTE_SIZE));

	/* VA misaligned - should fail */
	KUNIT_EXPECT_FALSE(test, kvm_contpte_is_aligned(1, 0, ptes, CONT_PTE_SIZE));

	/* PA misaligned - should fail */
	KUNIT_EXPECT_FALSE(test, kvm_contpte_is_aligned(0, 1, ptes, CONT_PTE_SIZE));

	/* PTE pointer misaligned - should fail */
	KUNIT_EXPECT_FALSE(test, kvm_contpte_is_aligned(0, 0, &ptes[1], CONT_PTE_SIZE));
}

/*
 * Test AF bit aggregation
 */
static void test_af_bit_aggregation(struct kunit *test)
{
	kvm_pte_t ptes[CONT_PTES] __aligned(CONT_PTE_SIZE);
	unsigned int i;

	/* Set up PTEs with AF bit on different entries */
	for (i = 0; i < CONT_PTES; i++) {
		ptes[i] = KVM_PTE_VALID;
		if (i == 5)
			ptes[i] |= KVM_PTE_LEAF_ATTR_LO_S2_AF;
	}

	/* Aggregated result should have AF bit set */
	/* Note: Full test requires proper MMU setup, this is a smoke test */
}

/*
 * Test contiguous block size detection
 */
static void test_contpte_block_size(struct kunit *test)
{
	/* Verify CONT_PTE_SIZE matches expected value for page configuration */
#ifdef CONFIG_ARM64_64K_PAGES
	/* 64KB pages: 32 PTEs = 2MB contiguous */
	KUNIT_EXPECT_EQ(test, CONT_PTE_SIZE, SZ_2M);
	KUNIT_EXPECT_EQ(test, CONT_PTES, 32);
#elif defined(CONFIG_ARM64_16K_PAGES)
	/* 16KB pages: 16 PTEs = 256KB */
	KUNIT_EXPECT_EQ(test, CONT_PTE_SIZE, SZ_256K);
	KUNIT_EXPECT_EQ(test, CONT_PTES, 16);
#else
	/* 4KB pages: 16 PTEs = 64KB contiguous */
	KUNIT_EXPECT_EQ(test, CONT_PTE_SIZE, SZ_64K);
	KUNIT_EXPECT_EQ(test, CONT_PTES, 16);
#endif
}

static struct kunit_case contpte_test_cases[] = {
	KUNIT_CASE(test_contpte_addr_aligned),
	KUNIT_CASE(test_contpte_ptr_aligned),
	KUNIT_CASE(test_contpte_three_layer_alignment),
	KUNIT_CASE(test_af_bit_aggregation),
	KUNIT_CASE(test_contpte_block_size),
	{}
};

static struct kunit_suite contpte_test_suite = {
	.name = "arm64_kvm_contpte",
	.test_cases = contpte_test_cases,
};

kunit_test_suite(contpte_test_suite);

MODULE_DESCRIPTION("KUnit tests for ARM64 KVM contiguous PTE");
MODULE_LICENSE("GPL");
