// SPDX-License-Identifier: GPL-2.0-only

#if __has_include(<dt-bindings/clock/qcom,nord-evacc.h>) && \
    __has_include(<dt-bindings/clock/qcom,nord-gcc.h>) && \
    __has_include(<dt-bindings/clock/qcom,nord-nwgcc.h>)
#include <dt-bindings/clock/qcom,nord-evacc.h>
#include <dt-bindings/clock/qcom,nord-gcc.h>
#include <dt-bindings/clock/qcom,nord-nwgcc.h>
#define CVP_HAVE_NORDAU_CLOCKS 1
#endif

#include "cvp_clock_ids.h"

#ifdef CVP_HAVE_NORDAU_CLOCKS
/* Clock order must match the Nordau CVP device-tree node. */
const u32 cvp_nordau_clock_ids[CVP_NORDAU_CLOCK_IDS_COUNT] = {
	NW_GCC_EVA_AXI0C_CLK,
	NW_GCC_EVA_AXI0_CLK,
	EVA_CC_SLEEP_CLK,
	EVA_CC_MVS0C_FREERUN_CLK,
	EVA_CC_MVS0_FREERUN_CLK,
	EVA_CC_MVS0C_CLK,
	EVA_CC_MVS0_CLK,
};
#else
/* Nordau clock bindings not in this tree; unused on SM8750. */
const u32 cvp_nordau_clock_ids[CVP_NORDAU_CLOCK_IDS_COUNT];
#endif
