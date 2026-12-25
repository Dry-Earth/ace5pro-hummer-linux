/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#ifndef _MSM_COMM_DEF_H_
#define _MSM_COMM_DEF_H_

#include <linux/types.h>
#ifdef CVP_GUNYAH_ENABLED
#include <linux/gunyah/gh_rm_drv.h>
#endif

enum op_mode {
	OP_NORMAL,
	OP_DRAINING,
	OP_FLUSH,
	OP_INVALID,
};

enum queue_state {
	QUEUE_INIT,
	QUEUE_ACTIVE = 1,
	QUEUE_START,
	QUEUE_STOP,
	QUEUE_INVALID,
};

#define TEMP_WORKAROUND

#ifdef CONFIG_EVA_TVM

#else	/* LA target starts here */

#define DEFAULT_HAL_VER 1
#define KNP_HAL_VER 2
#define HAWI_HAL_VER 3
#define GLYMUR_HAL_VER 4
#define NORDAU_HAL_VER 5

#ifdef CONFIG_EVA_KALAMA
#define CVP_SYNX_ENABLED 1
#define CVP_MMRM_ENABLED 1
#define CVP_FASTRPC_ENABLED 1
#endif	/* End of CONFIG_EVA_KALAMA */

/*SYNX MMRM and FASTRPC are removed temporarily*/
/*Need to put them back when dependencies are available*/
#ifdef CONFIG_EVA_PINEAPPLE
#define CVP_SYNX_ENABLED 1
#endif	/* End of CONFIG_EVA_PINEAPPLE */

#ifdef CONFIG_EVA_SUN
/*
 * SynX, MMRM and the downstream in-kernel fastrpc bus are not part of the
 * mainline kernel; the driver carries no-op stubs for all three.
 */
/* #define CVP_SYNX_ENABLED 1 */
/* #define CVP_DSP_ENABLED 1 */
/* #define CVP_FASTRPC_ENABLED 1 */
/* #define CVP_MMRM_ENABLED 1 */
#endif /* End of CONFIG_EVA_SUN*/

#define CVP_GENPD_ENABLED 1
#ifndef CONFIG_EVA_SUN
#define CVP_OPP_ENABLED 1
#endif

#ifdef CONFIG_EVA_ART
#define CVP_SYNX_ENABLED 1
#define CVP_FASTRPC_ENABLED 1
#define CVP_DSP_ENABLED 1
#define CVP_MMRM_ENABLED 1
#define CVP_SW_DBG_BUF_ENABLED 1
#endif /* End of CONFIG_EVA_ART*/

#ifdef CONFIG_EVA_WAIPIO
#define CVP_MINIDUMP_ENABLED 1
#endif

#endif	/* End CONFIG_EVA_TVM */

#endif
