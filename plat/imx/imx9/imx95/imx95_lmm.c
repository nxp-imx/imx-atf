/*
 * Copyright 2024 NXP
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <drivers/arm/css/scmi.h>
#include <imx_sip_svc.h>
#include <imx_scmi_client.h>
#include <scmi_imx9.h>
#include <common/runtime_svc.h>

int imx_lmm_handler(uint32_t smc_fid, u_register_t x1, u_register_t x2,
		    u_register_t x3, void *handle)
{
	/*
	 * FIX-8 (VIMX-8): the number of logical machines is defined by the
	 * System Manager configuration and is not a fixed compile-time value
	 * (it differs per board, e.g. 2 vs 3). Query it once from SCMI and
	 * cache it, then reject any NS-supplied lm_id that is out of range
	 * before forwarding to SCMI. The SM remains the primary enforcement
	 * boundary; this is defence-in-depth in BL31.
	 */
	static uint32_t num_lm;
	int ret;

	if (num_lm == 0U) {
		ret = scmi_lmm_protocol_attributes(imx9_scmi_handle, &num_lm);
		if (ret)
			return ret;
	}

	if ((uint32_t)x2 >= num_lm)
		return SMC_UNK;

	switch (x1) {
	case IMX_SIP_LMM_BOOT:
		ret = scmi_lmm_boot(imx9_scmi_handle, x2);
		if (ret)
			return ret;
		break;
	case IMX_SIP_LMM_SHUTDOWN:
		ret = scmi_lmm_shutdown(imx9_scmi_handle, x2,
					IMX9_SCMI_LMM_SHUTDOWN_FLAG_FORCE);
		if (ret)
			return ret;
		break;
	default:
		return SMC_UNK;
	}

	return 0;
}
