// SPDX-License-Identifier: GPL-2.0-only

#include <dt-bindings/clock/qcom,kaanapali-gcc.h>
#if __has_include(<dt-bindings/clock/qcom,kaanapali-evacc.h>)
#include <dt-bindings/clock/qcom,kaanapali-evacc.h>
#define CVP_HAVE_KAANAPALI_EVACC 1
#endif

#include "cvp_clock_ids.h"

#ifdef CVP_HAVE_KAANAPALI_EVACC
/* Clock order must match the Kaanapali/Canoe CVP device-tree node. */
const u32 cvp_kaanapali_clock_ids[CVP_KAANAPALI_CLOCK_IDS_COUNT] = {
	GCC_EVA_AXI0C_CLK,
	EVA_CC_SLEEP_CLK,
	EVA_CC_MVS0C_FREERUN_CLK,
	EVA_CC_MVS0C_CLK,
	GCC_EVA_AXI0_CLK,
	EVA_CC_MVS0_FREERUN_CLK,
	EVA_CC_MVS0_CLK,
};
#else
/* kaanapali-evacc binding not in this tree; unused on SM8750. */
const u32 cvp_kaanapali_clock_ids[CVP_KAANAPALI_CLOCK_IDS_COUNT];
#endif
