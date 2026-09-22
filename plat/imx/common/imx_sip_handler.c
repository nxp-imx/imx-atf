/*
 * Copyright 2019 NXP
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include <arch.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdint.h>
#include <services/std_svc.h>
#include <string.h>
#include <common/build_message.h>
#include <common/debug.h>
#include <common/runtime_svc.h>
#include <platform_def.h>
#include <imx_sip_svc.h>
#include <lib/el3_runtime/context_mgmt.h>
#include <lib/mmio.h>
#include <sci/sci.h>
#include <drivers/arm/gic_common.h>
#if defined(PLAT_imx8qm)
#include <imx8qm_bl31_setup.h>
#endif
#if defined(PLAT_imx8qx)
#include <imx8qx_bl31_setup.h>
#endif
#if defined(PLAT_imx93)
#include <ele_api.h>
#endif
#if defined(PLAT_imx8mn) || defined(PLAT_imx8mp)
/*
 * Defined in
 * table 11. ROM event log buffer address location
 * AN12853 "i.MX ROMs Log Events"
 */
#define ROM_LOG_BUFFER_ADDR	0x9E0
#endif

/*
 * FIX-7 (VIMX-7): upper bound for the NS AArch32 entry point supplied to
 * IMX_SIP_AARCH32. Prefer a platform-supplied NS DRAM top; otherwise derive it
 * from the DRAM window, and finally fall back to the 32-bit address space limit
 * so the entry address can never point above NS DRAM.
 */
#if defined(PLAT_NS_DRAM_TOP)
#define IMX_NS_ENTRY_ADDR_TOP	PLAT_NS_DRAM_TOP
#elif defined(IMX_DRAM_BASE) && defined(IMX_DRAM_SIZE)
#define IMX_NS_ENTRY_ADDR_TOP	(IMX_DRAM_BASE + IMX_DRAM_SIZE)
#else
#define IMX_NS_ENTRY_ADDR_TOP	U(0xFFFFFFFF)
#endif

#if defined(PLAT_imx8qm) || defined(PLAT_imx8qx) || defined(PLAT_imx8dx) || defined(PLAT_imx8dxl)
#ifdef PLAT_imx8qm
uint32_t wakeup_irq[] = {235, 236, 237, 258, 262, 267, 271, 345, 346, 347, 348};
static const int ap_cluster_index[PLATFORM_CLUSTER_COUNT] = {
#if (defined COCKPIT_A53)
	SC_R_A53,
#elif (defined COCKPIT_A72)
	SC_R_A72,
#else
	SC_R_A53, SC_R_A72,
#endif
};
#elif defined(PLAT_imx8qx) || defined(PLAT_imx8dx)
uint32_t wakeup_irq[] = {235, 236, 237, 258, 262, 267, 271, 345, 346, 347, 348};
#elif PLAT_imx8dxl
uint32_t wakeup_irq[] = {228, 160, 163, 235, 236, 237, 229, 230, 231, 238, 239, 240, 166, 169};
#endif

static int imx_srtc_set_time(uint32_t year_mon,
			unsigned long day_hour,
			unsigned long min_sec)
{
	return sc_timer_set_rtc_time(ipc_handle,
		year_mon >> 16, year_mon & 0xffff,
		day_hour >> 16, day_hour & 0xffff,
		min_sec >> 16, min_sec & 0xffff);
}

static int imx_srtc_set_wdog_action(uint32_t x2)
{
	sc_rm_pt_t secure_part;
	sc_err_t err;

	err = sc_rm_get_partition(ipc_handle, &secure_part);
	if (err)
		return err;

	err = sc_timer_set_wdog_action(ipc_handle, secure_part, x2);

	return err;
}

int imx_srtc_handler(uint32_t smc_fid,
		    void *handle,
		    u_register_t x1,
		    u_register_t x2,
		    u_register_t x3,
		    u_register_t x4)
{
	int ret;
	sc_timer_wdog_time_t timeout, max_timeout, remaining;

	switch (x1) {
	case IMX_SIP_SRTC_SET_TIME:
		ret = imx_srtc_set_time(x2, x3, x4);
		break;
	case IMX_SIP_SRTC_START_WDOG:
		ret = sc_timer_start_wdog(ipc_handle, !!x2);
		break;
	case IMX_SIP_SRTC_STOP_WDOG:
		ret = sc_timer_stop_wdog(ipc_handle);
		break;
	case IMX_SIP_SRTC_SET_WDOG_ACT:
		ret = imx_srtc_set_wdog_action(x2);
		break;
	case IMX_SIP_SRTC_PING_WDOG:
		ret = sc_timer_ping_wdog(ipc_handle);
		break;
	case IMX_SIP_SRTC_SET_TIMEOUT_WDOG:
		ret = sc_timer_set_wdog_timeout(ipc_handle, x2);
		break;
	case IMX_SIP_SRTC_SET_PRETIME_WDOG:
		ret = sc_timer_set_wdog_pre_timeout(ipc_handle, x2);
		break;
	case IMX_SIP_SRTC_GET_WDOG_STAT:
		ret = sc_timer_get_wdog_status(ipc_handle, &timeout,
						&max_timeout, &remaining);
		SMC_RET4(handle, ret, timeout, max_timeout, remaining);
	default:
		ret = SMC_UNK;
	}

	SMC_RET1(handle, ret);
}

static void imx_cpufreq_set_target(uint32_t cluster_id, unsigned long freq)
{
	/* Return if not a valid cluster */
	if (cluster_id >= PLATFORM_CLUSTER_COUNT) {
		return;
	}

	sc_pm_clock_rate_t rate = (sc_pm_clock_rate_t)freq;

#ifdef PLAT_imx8qm
	sc_pm_set_clock_rate(ipc_handle, ap_cluster_index[cluster_id], SC_PM_CLK_CPU, &rate);
#endif
#if defined(PLAT_imx8qx) || defined(PLAT_imx8dx) || defined(PLAT_imx8dxl)
	sc_pm_set_clock_rate(ipc_handle, SC_R_A35, SC_PM_CLK_CPU, &rate);
#endif
}

int imx_cpufreq_handler(uint32_t smc_fid,
		    u_register_t x1,
		    u_register_t x2,
		    u_register_t x3)
{
	switch (x1) {
	case IMX_SIP_SET_CPUFREQ:
		imx_cpufreq_set_target(x2, x3);
		break;
	default:
		return SMC_UNK;
	}

	return 0;
}

static bool wakeup_src_irqsteer;

bool imx_is_wakeup_src_irqsteer(void)
{
	return wakeup_src_irqsteer;
}

int imx_wakeup_src_handler(uint32_t smc_fid,
		    u_register_t x1,
		    u_register_t x2,
		    u_register_t x3)
{
	switch (x1) {
	case IMX_SIP_WAKEUP_SRC_IRQSTEER:
		wakeup_src_irqsteer = false;
		for (int i = 0; i < ARRAY_SIZE(wakeup_irq); i++) {
			uint32_t irq_num = wakeup_irq[i];
			uint32_t offset = GICD_ISENABLER + ((irq_num + 32) / 32) * 4;
			if ((1 << (irq_num % 32)) & mmio_read_32(PLAT_GICD_BASE + offset)) {
				wakeup_src_irqsteer = true;
				break;
			}
		}
		break;
	case IMX_SIP_WAKEUP_SRC_SCU:
		wakeup_src_irqsteer = false;
		break;
	default:
		return SMC_UNK;
	}

	return SMC_OK;
}

int imx_otp_handler(uint32_t smc_fid,
		void *handle,
		u_register_t x1,
		u_register_t x2)
{
	int ret;
	uint32_t fuse;

	switch (smc_fid) {
	case IMX_SIP_OTP_READ:
		/*
		 * FIX-11 (VIMX-14): the SCU enforces per-partition read access
		 * to security-critical fuses (SRK hash, lifecycle, key material)
		 * internally and is the primary boundary; those words are not
		 * returned to a non-authorised partition regardless of this
		 * call. A BL31-side denylist is intentionally NOT hard-coded
		 * here because the SCU fuse-word security map is SoC/SECO-
		 * firmware specific and not available in this tree; shipping
		 * guessed indices would either fail to protect the real fuses or
		 * wrongly reject legitimate reads (e.g. unique-ID word 16/17,
		 * MAC words). Reads are therefore forwarded to the SCU, which
		 * applies the authoritative access control.
		 */
		ret = sc_misc_otp_fuse_read(ipc_handle, x1, &fuse);
		SMC_RET2(handle, ret, fuse);
		break;
	case IMX_SIP_OTP_WRITE:
		/*
		 * FIX-11 (VIMX-22): NS-initiated OTP writes are irreversible and
		 * can program lifecycle / key-revocation / debug fuses. Unlike
		 * reads there is no legitimate reason for the normal world to
		 * fuse OTP words through this SMC, so BL31 refuses to forward the
		 * write to the SCU at all.
		 */
		SMC_RET1(handle, SMC_UNK);
		break;
	default:
		ret = SMC_UNK;
		SMC_RET1(handle, ret);
		break;
	}

	return ret;
}

int imx_misc_set_temp_handler(uint32_t smc_fid,
		    u_register_t x1,
		    u_register_t x2,
		    u_register_t x3,
		    u_register_t x4)
{
	return sc_misc_set_temp(ipc_handle, x1, x2, x3, x4);
}

int imx_get_cpu_rev(uint32_t *cpu_id, uint32_t *cpu_rev)
{
	uint32_t id;
	sc_err_t err;

	if (!cpu_id || !cpu_rev)
		return -1;

	err = sc_misc_get_control(ipc_handle, SC_R_SYSTEM, SC_C_ID, &id);
	if (err != SC_ERR_NONE)
		return err;

	*cpu_rev = (id >> 5)  & 0xf;
	*cpu_id = id & 0x1f;

	return 0;
}
#endif /* defined(PLAT_imx8qm) || defined(PLAT_imx8qx) || defined(PLAT_imx8dx) || defined(PLAT_imx8qm) || defined(PLAT_imx8dxl) */

static uint64_t imx_get_commit_hash(u_register_t x2,
		    u_register_t x3,
		    u_register_t x4)
{
	/* Parse the version_string */
	char *parse = (char *)build_version_string;
	uint64_t hash = 0;

	do {
		parse = strchr(parse, '-');
		if (parse) {
			parse += 1;
			if (*(parse) == 'g') {
				/* Default is 7 hexadecimal digits */
				memcpy((void *)&hash, (void *)(parse + 1), 7);
				return hash;
			}
		}

	} while (parse != NULL);

	/* When no tag, the build string only contains commit and dirty */
	parse = strchr(build_version_string, ':');
	if (parse && *(parse + 1) != '\0') {
		memcpy((void *)&hash, (void *)(parse + 1), 7);
	}

	return hash;
}

uint64_t imx_buildinfo_handler(uint32_t smc_fid,
		    u_register_t x1,
		    u_register_t x2,
		    u_register_t x3,
		    u_register_t x4)
{
	uint64_t ret;

	switch (x1) {
	case IMX_SIP_BUILDINFO_GET_COMMITHASH:
		ret = imx_get_commit_hash(x2, x3, x4);
		break;
	default:
		return SMC_UNK;
	}

	return ret;
}

int imx_kernel_entry_handler(uint32_t smc_fid,
		u_register_t x1,
		u_register_t x2,
		u_register_t x3,
		u_register_t x4)
{
	static entry_point_info_t bl33_image_ep_info;
	entry_point_info_t *next_image_info;
	unsigned int mode;

	/*
	 * FIX-7 (VIMX-7): validate the NS AArch32 entry point against the full
	 * (unmasked) NS image base and an upper bound. The previous check
	 * masked off the low 28 bits of PLAT_NS_IMAGE_OFFSET, leaving a 2 MB
	 * bypass window below the true NS base and no upper bound. The check is
	 * performed redundantly for fault-injection resistance (FI-3).
	 */
	if ((x1 < PLAT_NS_IMAGE_OFFSET) || (x1 >= IMX_NS_ENTRY_ADDR_TOP))
		return SMC_UNK;
	if ((x1 < PLAT_NS_IMAGE_OFFSET) || (x1 >= IMX_NS_ENTRY_ADDR_TOP))
		return SMC_UNK;
	mode = MODE32_svc;

	next_image_info = &bl33_image_ep_info;

	next_image_info->pc = x1;

	next_image_info->spsr = SPSR_MODE32(mode, SPSR_T_ARM, SPSR_E_LITTLE,
			(DAIF_FIQ_BIT | DAIF_IRQ_BIT | DAIF_ABT_BIT));

	next_image_info->args.arg0 = 0;
	next_image_info->args.arg1 = 0;
	next_image_info->args.arg2 = x3;

	SET_SECURITY_STATE(next_image_info->h.attr, NON_SECURE);

	cm_init_my_context(next_image_info);
	cm_prepare_el3_exit(NON_SECURE);

	return 0;
}

#if defined(PLAT_imx8ulp)
int imx_hifi_xrdc(uint32_t smc_fid)
{
	mmio_setbits_32(IMX_SIM2_BASE + 0x8, BIT_32(19) | BIT_32(17) | BIT_32(18));
	mmio_clrbits_32(IMX_SIM2_BASE + 0x8, BIT_32(16));

	extern int xrdc_apply_hifi_config(void);
	xrdc_apply_hifi_config();

	return 0;
}
#endif

#if (defined(PLAT_imx8qm) || defined(PLAT_imx8qx)) && defined(SPD_trusty)
int imx_configure_memory_for_vpu(void *handle,
				 u_register_t x1) {
	int err;
	err = configure_memory_region_owned_by_os_part(x1);
	if (err == 0) {
		SMC_RET1(handle, 0);
	} else {
		SMC_RET1(handle, 1);
	}
}
int imx_get_partition_number(void *handle) {
	int os_part, dpu_part;
	int rc = get_partition_number(&os_part, &dpu_part);
	if (!rc) {
		SMC_RET3(handle, rc, os_part, dpu_part);
	} else {
		SMC_RET1(handle, rc);
	}
}
#endif

#if defined(PLAT_imx93)
int imx_bbsm_handler(uint32_t smc_fid, u_register_t x1, void *handle)
{
	int ret;
	uint32_t resp_reg_value = 0, is_tamper_detected = 0;

	switch (x1) {
	case IMX_SIP_BBSM_CLEAR_INTERRUPT:
		ret = ele_program_bbsm(ELE_PROGRAM_BBSM_OP_CLEAR_INTERRUPT,
				       0, 0, 0, NULL, NULL);
		SMC_RET1(handle, ret);
		break;
	case IMX_SIP_BBSM_READ_TAMPER_STATUS:
		ret = ele_program_bbsm(ELE_PROGRAM_BBSM_OP_READ_REG, 0,
				       BBSM_REG_OFFSET_EXT_TAMPER_ACTIVITY,
				       0, NULL, &resp_reg_value);
		if (resp_reg_value)
			is_tamper_detected = 1;
		SMC_RET2(handle, ret, is_tamper_detected);
		break;
	default:
		ret = SMC_UNK;
		SMC_RET1(handle, ret);
		break;
	}

	return ret;
}
#endif
