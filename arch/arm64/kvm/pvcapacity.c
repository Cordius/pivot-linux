// SPDX-License-Identifier: GPL-2.0
// Copyright (C) 2025 Arm Ltd.
//
// KVM host side of the PV cpu capacity shared page.
// KVM writes the current pCPU capacity before each VM entry so the
// guest can read arch_scale_cpu_capacity() with zero VM exits.

#include <linux/arm-smccc.h>
#include <linux/kvm_host.h>

#include <asm/pv_capacity.h>

#include <kvm/arm_hypercalls.h>

long kvm_hypercall_pv_capacity_features(struct kvm_vcpu *vcpu)
{
	u32 feature = smccc_get_arg1(vcpu);
	long val = SMCCC_RET_NOT_SUPPORTED;

	switch (feature) {
	case ARM_SMCCC_HV_PV_SCHED_INFO_FEATURES:
	case ARM_SMCCC_HV_PV_SCHED_INFO:
		val = SMCCC_RET_SUCCESS;
		break;
	}

	return val;
}

gpa_t kvm_init_pv_capacity(struct kvm_vcpu *vcpu)
{
	struct pv_capacity init_values = {};
	struct kvm *kvm = vcpu->kvm;
	u64 base = smccc_get_arg1(vcpu);

	if (vcpu->arch.pvcap.base != INVALID_GPA)
		return vcpu->arch.pvcap.base;

	vcpu->arch.pvcap.base = base;
	kvm_write_guest_lock(kvm, base, &init_values, sizeof(init_values));
	return base;
}