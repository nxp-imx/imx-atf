/*
 * Copyright 2017-2020 NXP
 * Copyright 2022 Leica Geosystems AG
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <stdbool.h>

#include <common/runtime_svc.h>
#include <imx_sip_svc.h>
#include <lib/xlat_tables/xlat_tables_v2.h>
#include <common/debug.h>

#define HAB_CID_ATF	U(2)	/* TF-A Caller ID */

/*
 * Minimum size (bytes) the NS-supplied event buffer pointer must span for
 * IMX_SIP_HAB_REPORT_EVENT. A single HAB event record can be up to 8 KiB;
 * this matches MAX_RECORD_BYTES used by the U-Boot HAB driver
 * (arch/arm/mach-imx/hab.c), so hab_ptr_safe() rejects any NS buffer that is
 * not fully inside NS DRAM for the largest record the ROM may write back.
 */
#define HAB_MAX_EVENT_SIZE	U(8192)

/* HAB Status definitions */
enum hab_status {
	HAB_STS_ANY = 0x00,	/* Match any status in report_event() */
	HAB_FAILURE = 0x33,	/* Operation failed */
	HAB_WARNING = 0x69,	/* Operation completed with warning */
	HAB_SUCCESS = 0xf0	/* Operation completed successfully */
};

/* HAB Configuration definitions */
enum hab_config {
	HAB_CFG_RETURN = 0x33,	/* Field Return IC */
	HAB_CFG_OPEN   = 0xf0,	/* Non-secure IC */
	HAB_CFG_CLOSED = 0xcc	/* Secure IC */
};

/* HAB State definitions */
enum hab_state {
	HAB_STATE_INITIAL   = 0x33,	/* Initializing state (transitory) */
	HAB_STATE_CHECK     = 0x55,	/* Check state (non-secure) */
	HAB_STATE_NONSECURE = 0x66,	/* Non-secure state */
	HAB_STATE_TRUSTED   = 0x99,	/* Trusted state */
	HAB_STATE_SECURE    = 0xaa,	/* Secure state */
	HAB_STATE_FAIL_SOFT = 0xcc,	/* Soft fail state */
	HAB_STATE_FAIL_HARD = 0xff,	/* Hard fail state (terminal) */
	HAB_STATE_NONE      = 0xf0	/* No security state machine */
};

/* HAB Verification Target definitions */
enum hab_target {
	HAB_TGT_MEMORY     = 0x0f,	/* Check memory allowed list */
	HAB_TGT_PERIPHERAL = 0xf0,	/* Check peripheral allowed list */
	HAB_TGT_ANY        = 0x55	/* Check memory & peripheral allowed list */
};

/* Authenticate Image Loader Callback prototype */
typedef enum hab_status hab_loader_callback_f_t(void **, size_t *, const void *);

/*
 * HAB Rom VectorTable (RVT) structure.
 * This table provides function pointers into the HAB library in ROM for
 * use by post-ROM boot sequence components.
 * Functions are ordered in the structure below based on the offsets in ROM
 * image, and shall not be changed!
 * Details on API allocation offsets and function description could be
 * found in following documents from NXP:
 * - High Assurance Boot Version 4 Application Programming Interface
 *   Reference Manual (available in CST package)
 * - HABv4 RVT Guidelines and Recommendations (AN12263)
 */
struct hab_rvt_api {
	uint64_t	hdr;
	enum hab_status (*entry)(void);
	enum hab_status (*exit)(void);
	enum hab_status (*check_target)(enum hab_target type, const void *start, size_t bytes);
	void* (*authenticate_image)(uint8_t cid, long ivt_offset, void **start,
		size_t *bytes, hab_loader_callback_f_t loader);
	enum hab_status (*run_dcd)(const uint8_t *dcd);
	enum hab_status (*run_csf)(const uint8_t *csf, uint8_t cid, uint32_t srkmask);
	enum hab_status (*assert)(long type, const void *data, uint32_t count);
	enum hab_status (*report_event)(enum hab_status status, uint32_t index,
		uint8_t *event, size_t *bytes);
	enum hab_status (*report_status)(enum hab_config *config, enum hab_state *state);
	void (*failsafe)(void);
	void* (*authenticate_image_no_dcd)(uint8_t cid, long ivt_offset, void **start,
		size_t *bytes, hab_loader_callback_f_t loader);
	uint32_t (*get_version)(void);
	enum hab_status (*authenticate_container)(uint8_t cid, long ivt_offset, void **start,
		size_t *bytes, hab_loader_callback_f_t loader, uint32_t srkmask, int skip_dcd);
};

struct hab_rvt_api *g_hab_rvt_api = (struct hab_rvt_api *)HAB_RVT_BASE;

#define IMX_DRAM_0_START (IMX_DRAM_BASE)
#define IMX_DRAM_0_SIZE  (BL32_BASE - IMX_DRAM_BASE)
#define IMX_DRAM_1_START (BL32_BASE + BL32_SIZE)
#define IMX_DRAM_1_SIZE  (IMX_DRAM_BASE + IMX_DRAM_SIZE - IMX_DRAM_1_START)

/*
 * Cached HAB lifecycle configuration, populated on first use. The default is a
 * value that is neither OPEN nor CLOSED so that, should the ROM report_status()
 * call be glitched/skipped, image authentication sub-functions are rejected
 * (the fail-safe outcome). See FIX-2 (VIMX-4).
 */
static enum hab_config g_hab_lifecycle = HAB_CFG_RETURN;

/*
 * Validate that a NS-supplied pointer argument [ptr, ptr + sz) lies entirely
 * within one of the NS DRAM banks and does not overlap BL31 or BL32 memory.
 * ROM HAB dereferences and writes through these pointers in EL3 context, so an
 * unvalidated NS value is an arbitrary EL3 read/write primitive. See FIX-1
 * (VIMX-1, VIMX-2, VIMX-6, VIMX-15, VIMX-16, VIMX-19).
 */
static bool hab_ptr_safe(u_register_t ptr, size_t sz)
{
	uintptr_t p = (uintptr_t)ptr;
	uintptr_t end;

	/* Reject zero-size and address wrap-around. */
	if (sz == 0U) {
		return false;
	}
	end = p + sz;
	if (end < p) {
		return false;
	}

	/* Must lie fully within one of the two mapped NS DRAM banks. */
	if (!((p >= IMX_DRAM_0_START) &&
	      (end <= IMX_DRAM_0_START + IMX_DRAM_0_SIZE)) &&
	    !((IMX_DRAM_1_SIZE != 0U) &&
	      (p >= IMX_DRAM_1_START) &&
	      (end <= IMX_DRAM_1_START + IMX_DRAM_1_SIZE))) {
		return false;
	}

	/* Must not overlap BL31. */
	if ((p < BL31_BASE + BL31_SIZE) && (end > BL31_BASE)) {
		return false;
	}

	/* Must not overlap BL32 (statically mapped secure payload). */
#if defined(BL32_BASE) && defined(BL32_SIZE)
	if ((p < BL32_BASE + BL32_SIZE) && (end > BL32_BASE)) {
		return false;
	}
#endif

	return true;
}

/*
 * Read the HAB lifecycle configuration from the ROM using a redundant
 * double-read so that a single fault-injection glitch cannot spoof a CLOSED
 * verdict. The result is cached for subsequent calls. See FIX-2 (VIMX-4).
 */
static enum hab_config hab_get_lifecycle(void)
{
	enum hab_config cfg1 = HAB_CFG_RETURN, cfg2 = HAB_CFG_RETURN;
	enum hab_state st1, st2;

	if (g_hab_lifecycle == HAB_CFG_CLOSED) {
		return g_hab_lifecycle;
	}

	if (g_hab_rvt_api == NULL) {
		return HAB_CFG_RETURN;
	}

	g_hab_rvt_api->report_status(&cfg1, &st1);
	g_hab_rvt_api->report_status(&cfg2, &st2);

	if ((cfg1 == HAB_CFG_CLOSED) && (cfg2 == HAB_CFG_CLOSED)) {
		g_hab_lifecycle = HAB_CFG_CLOSED;
	} else {
		g_hab_lifecycle = cfg1;
	}

	return g_hab_lifecycle;
}

/*******************************************************************************
 * Handler for servicing HAB SMC calls
 ******************************************************************************/
int imx_hab_handler(uint32_t smc_fid,
			u_register_t x1,
			u_register_t x2,
			u_register_t x3,
			u_register_t x4)
{
	int ret = SMC_OK;

#ifdef PLAT_XLAT_TABLES_DYNAMIC
	if (mmap_add_dynamic_region(IMX_DRAM_0_START, IMX_DRAM_0_START,
					IMX_DRAM_0_SIZE, MT_MEMORY | MT_RW | MT_NS)) {
		ERROR("%s: Failed in mmap_add_dynamic_region!\n", __func__);
		return SMC_UNK;
	}

	/* skip the BL32 space as it's already mapped statically */
	if (IMX_DRAM_1_SIZE) {
		if (mmap_add_dynamic_region(IMX_DRAM_1_START, IMX_DRAM_1_START,
						IMX_DRAM_1_SIZE, MT_MEMORY | MT_RW | MT_NS)) {
			ERROR("%s: Failed in mmap_add_dynamic_region!\n", __func__);
			return SMC_UNK;
		}
	}
#endif

	/*
	 * Trust-boundary gates enforced once, before dispatch:
	 *  - FIX-2 (VIMX-4): reject image authentication on non-CLOSED
	 *    lifecycle devices, where ROM HAB accepts any image.
	 *  - FIX-18 (VIMX-29, VIMX-6): restrict HAB oracle/diagnostic
	 *    sub-functions to CLOSED-lifecycle devices.
	 */
	switch (x1) {
	case IMX_SIP_HAB_AUTH_IMG:
	case IMX_SIP_HAB_AUTH_IMG_NO_DCD:
		if (hab_get_lifecycle() != HAB_CFG_CLOSED) {
			ret = SMC_UNK;
			goto out;
		}
		break;
	case IMX_SIP_HAB_CHECK_TARGET:
	case IMX_SIP_HAB_REPORT_STATUS:
	case IMX_SIP_HAB_GET_VERSION:
		if (hab_get_lifecycle() != HAB_CFG_CLOSED) {
			ret = SMC_UNK;
			goto out;
		}
		break;
	default:
		break;
	}

	switch (x1) {
	case IMX_SIP_HAB_ENTRY:
		ret = g_hab_rvt_api->entry();
		break;
	case IMX_SIP_HAB_EXIT:
		ret = g_hab_rvt_api->exit();
		break;
	case IMX_SIP_HAB_CHECK_TARGET:
		/* x3 is a NS DRAM base, x4 the length to check. */
		if (!hab_ptr_safe(x3, (size_t)x4)) {
			ret = SMC_UNK;
			break;
		}
		ret = g_hab_rvt_api->check_target((enum hab_target)x2,
			(const void *)x3, (size_t)x4);
		break;
	case IMX_SIP_HAB_AUTH_IMG:
		if (!hab_ptr_safe(x3, sizeof(void *)) ||
		    !hab_ptr_safe(x4, sizeof(size_t))) {
			ret = SMC_UNK;
			break;
		}
		{
			/*
			 * FIX-13 (VIMX-15): volatile capture + redundant
			 * check so a single glitch on the NULL->non-zero
			 * cast cannot spoof authentication success.
			 */
			volatile void *hab_result =
				g_hab_rvt_api->authenticate_image(HAB_CID_ATF,
					x2, (void **)x3, (size_t *)x4, NULL);
			volatile unsigned long hab_ret =
				(unsigned long)hab_result;

			if ((hab_result == NULL) || (hab_ret == 0UL)) {
				ret = 0;
			} else {
				ret = (unsigned long)hab_ret;
			}
		}
		break;
	case IMX_SIP_HAB_REPORT_EVENT:
		if (!hab_ptr_safe(x3, HAB_MAX_EVENT_SIZE) ||
		    !hab_ptr_safe(x4, sizeof(size_t))) {
			ret = SMC_UNK;
			break;
		}
		ret = g_hab_rvt_api->report_event(HAB_FAILURE,
			(uint32_t)x2, (uint8_t *)x3, (size_t *)x4);
		break;
	case IMX_SIP_HAB_REPORT_STATUS:
		if (!hab_ptr_safe(x2, sizeof(enum hab_config)) ||
		    !hab_ptr_safe(x3, sizeof(enum hab_state))) {
			ret = SMC_UNK;
			break;
		}
		ret = g_hab_rvt_api->report_status((enum hab_config *)x2,
			(enum hab_state *)x3);
		break;
	case IMX_SIP_HAB_FAILSAFE:
		g_hab_rvt_api->failsafe();
		break;
	case IMX_SIP_HAB_AUTH_IMG_NO_DCD:
		if (!hab_ptr_safe(x3, sizeof(void *)) ||
		    !hab_ptr_safe(x4, sizeof(size_t))) {
			ret = SMC_UNK;
			break;
		}
		{
			/* FIX-13 (VIMX-16): same redundant check on no-DCD path. */
			volatile void *hab_result =
				g_hab_rvt_api->authenticate_image_no_dcd(
					HAB_CID_ATF, x2, (void **)x3,
					(size_t *)x4, NULL);
			volatile unsigned long hab_ret =
				(unsigned long)hab_result;

			if ((hab_result == NULL) || (hab_ret == 0UL)) {
				ret = 0;
			} else {
				ret = (unsigned long)hab_ret;
			}
		}
		break;
	case IMX_SIP_HAB_GET_VERSION:
		ret = g_hab_rvt_api->get_version();
		break;
	default:
		ret = SMC_UNK;
	};

out:

#ifdef PLAT_XLAT_TABLES_DYNAMIC
	if (mmap_remove_dynamic_region(IMX_DRAM_0_START, IMX_DRAM_0_SIZE)) {
		ERROR("%s: Failed in mmap_remove_dynamic_region!\n", __func__);
		return SMC_UNK;
	}

	/* skip the BL32 space as it's already mapped statically */
	if (IMX_DRAM_1_SIZE) {
		if (mmap_remove_dynamic_region(IMX_DRAM_1_START, IMX_DRAM_1_SIZE)) {
			ERROR("%s: Failed in mmap_remove_dynamic_region!\n", __func__);
			return SMC_UNK;
		}
	}
#endif

	return ret;
}
