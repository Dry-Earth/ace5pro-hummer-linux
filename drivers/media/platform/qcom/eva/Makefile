# SPDX-License-Identifier: GPL-2.0-only

ccflags-y += -DCONFIG_EVA_SUN=1
ccflags-y += -I$(srctree)/drivers/media/platform/qcom/eva

msm-eva-y := cvp.o \
	cvp_core_hfi.o \
	cvp_dump.o \
	cvp_fw_load.o \
	cvp_hfi.o \
	cvp_power.o \
	cvp_presil.o \
	cvp_smem.o \
	hfi_packetization.o \
	hfi_response_handler.o \
	msm_cvp.o \
	msm_cvp_buf.o \
	msm_cvp_clocks.o \
	msm_cvp_common.o \
	msm_cvp_core.o \
	msm_cvp_debug.o \
	msm_cvp_dma_buf.o \
	msm_cvp_dsp.o \
	msm_cvp_ioctl.o \
	msm_cvp_platform.o \
	msm_cvp_res_parse.o \
	msm_cvp_sw_dbg.o \
	msm_cvp_synx.o \
	target/cvp_kaanapali_hal.o \
	target/cvp_kaanapali_clock_ids.o \
	target/cvp_pakala_hal.o \
	target/cvp_glymur_hal.o \
	target/cvp_glymur_clock_ids.o \
	target/cvp_hawi_hal.o \
	target/cvp_nordau_hal.o \
	target/cvp_nordau_clock_ids.o \
	target/cvp_sun_clock_ids.o

obj-$(CONFIG_VIDEO_QCOM_EVA) += msm-eva.o
