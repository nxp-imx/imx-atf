/*
 * Copyright 2022-2023 NXP
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <stdbool.h>
#include <inttypes.h>
#include <platform_def.h>
#include <stddef.h>
#include <lib/xlat_tables/xlat_tables_defs.h>
#include <trusty/arm_ffa.h>
#include <trusty/ffa_helpers.h>

/*
 * FIX-3 (VIMX-5): return true if [base, base + size) overlaps any EL3-secure
 * region. plat_mem_set_shared() must reject FFA descriptors that name such a
 * range, otherwise a compromised Trusty S-EL1 could have EL3 re-attribute
 * BL31/BL32 memory as NS-shareable.
 */
static bool ffa_range_overlaps_secure(uintptr_t base, size_t size)
{
	uintptr_t end = base + size;

	/* Reject zero-size and address wrap-around. */
	if ((size == 0U) || (end < base)) {
		return true;
	}

	/* BL31 */
	if ((base < BL31_BASE + BL31_SIZE) && (end > BL31_BASE)) {
		return true;
	}
#if defined(BL32_BASE) && defined(BL32_SIZE)
	/* BL32 (OP-TEE / Trusty) */
	if ((base < BL32_BASE + BL32_SIZE) && (end > BL32_BASE)) {
		return true;
	}
#endif
	return false;
}

int plat_mem_set_shared(struct ffa_mtd *mtd, bool shared) {
	struct ffa_comp_mrd *comp = trusty_ffa_mtd_get_comp_mrd(mtd);

	/*
	 * Validate every constituent memory region before touching the
	 * security attribute: reject the request if any range overlaps
	 * EL3-secure memory.
	 */
	if (comp != NULL) {
		for (uint32_t i = 0U; i < comp->address_range_count; i++) {
			uintptr_t base =
				(uintptr_t)comp->address_range_array[i].address;
			size_t sz = (size_t)comp->address_range_array[i].page_count
				    * PAGE_SIZE_4KB;

			if (ffa_range_overlaps_secure(base, sz)) {
				return -1;
			}
		}
	}

	if (trusty_ffa_should_be_secure(mtd)) {
		mtd->memory_region_attributes &= ~FFA_MEM_ATTR_NONSECURE;
	}
	return 0;
}
