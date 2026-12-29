// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm Secure Processor Subsystem (SPSS) Peripheral Image Loader
 *
 * Minimal mainline port of the vendor qcom_spss driver for SM8750 (sun).
 * It loads the signed SPSS firmware through the TrustZone PAS service,
 * releases the SPSS reset and waits for the SPU to report SW_INIT_DONE.
 * The optional GLink/SSR/sysmon subdevices of the vendor driver are not
 * needed for the SPU service path used by keymaster64/StrongBox.
 */

#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/remoteproc.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/qcom/qcom_aoss.h>
#include <linux/soc/qcom/mdt_loader.h>
#include <linux/firmware/qcom/qcom_pas.h>
#include <linux/firmware/qcom/qcom_scm.h>

#include "remoteproc_internal.h"

#define SPSS_PAS_ID			14
#define SPSS_TIMEOUT_MS			5000
#define SPSS_WDOG_ERR			0x44554d50
#define SPSS_DEFAULT_FW			"qcom/sm8750/hummer/spss1p.mbn"
#define SPSS_ROT_DATA_SIZE		SZ_4K

/*
 * Linux runs at EL1 under Gunyah on hummer, so the PAS metadata buffer may
 * have to go through the TZMem/SHM-bridge allocator (as qcom_q6v5_pas does
 * for the IOMMU-backed remoteprocs). Allow overriding it while bringing up
 * SPSS.
 */
static bool use_tzmem;
module_param(use_tzmem, bool, 0644);
MODULE_PARM_DESC(use_tzmem, "use TZMem for the PAS metadata buffer (default: false)");

/* Indexes into qcom,spss-scsr-bits. */
#define ERR_READY			0
#define PBL_DONE			1

#define SP_SCSR_MB0_SP2CL_GP0_ADDR	0x1886020
#define SP_SCSR_MB1_SP2CL_GP0_ADDR	0x1888020
#define SP_SCSR_MB3_SP2CL_GP0_ADDR	0x188c020

#define PBL_LOG_VALUE			0xef000000
#define PBL_LOG_MASK			0xff000000

struct qcom_spss {
	struct device *dev;
	struct rproc *rproc;

	struct clk *xo;
	struct regulator *sensors;
	struct qmp *qmp;
	bool pd_enabled;

	struct qcom_pas_context *pas_ctx;
	struct completion start_done;

	phys_addr_t mem_phys;
	phys_addr_t mem_reloc;
	void *mem_region;
	size_t mem_size;
	ssize_t image_size;
	const struct firmware *firmware;

	void __iomem *irq_status;
	void __iomem *irq_clr;
	void __iomem *irq_mask;
	void __iomem *err_status;
	void __iomem *err_status_spare;
	void __iomem *rmb_gpm;
	u32 bits[2];
	u32 extra_size;
};

static void spss_read_debug_registers(struct qcom_spss *spss)
{
	static const u32 addrs[] = {
		SP_SCSR_MB0_SP2CL_GP0_ADDR,
		SP_SCSR_MB1_SP2CL_GP0_ADDR,
		SP_SCSR_MB3_SP2CL_GP0_ADDR,
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(addrs); i++) {
		void __iomem *base = ioremap(addrs[i], 2 * sizeof(u32));

		if (!base)
			continue;
		dev_info(spss->dev, "debug[%d]: 0x%08x 0x%08x\n", i,
			 readl_relaxed(base), readl_relaxed(base + 4));
		iounmap(base);
	}
}

static void spss_mask_irqs(struct qcom_spss *spss)
{
	writel(~0U, spss->irq_mask);
}

static void spss_unmask_irqs(struct qcom_spss *spss)
{
	writel(~0U & ~BIT(spss->bits[ERR_READY]) & ~BIT(spss->bits[PBL_DONE]),
	       spss->irq_mask);
}

static irqreturn_t spss_irq_handler(int irq, void *data)
{
	struct qcom_spss *spss = data;
	u32 status, err, err0, err1, err2;

	status = readl(spss->irq_status);
	err = readl(spss->err_status);
	err2 = readl(spss->err_status_spare);
	err1 = readl((char __iomem *)spss->err_status_spare - 4);
	err0 = readl((char __iomem *)spss->err_status_spare - 8);

	if (status & BIT(spss->bits[ERR_READY])) {
		if (!err2) {
			dev_info(spss->dev, "SW_INIT_DONE: SPSS started\n");
			writel(BIT(spss->bits[ERR_READY]), spss->irq_clr);
			complete(&spss->start_done);
		} else if (err2 == SPSS_WDOG_ERR) {
			dev_err(spss->dev, "watchdog error from SPSS\n");
			writel(BIT(spss->bits[ERR_READY]), spss->irq_clr);
		} else {
			dev_err(spss->dev,
				"SPSS SW_INIT_DONE error 0x%08x (spare %08x %08x %08x)\n",
				err2, err0, err1, err2);
			writel(BIT(spss->bits[ERR_READY]), spss->irq_clr);
		}
	}

	if (status & BIT(spss->bits[PBL_DONE])) {
		if (err)
			dev_err(spss->dev,
				"SPSS PBL error 0x%08x (spare %08x %08x %08x)\n",
				err, err0, err1, err2);
		else
			dev_info(spss->dev, "PBL_DONE: first phase loaded\n");
		writel(BIT(spss->bits[PBL_DONE]), spss->irq_clr);
	}

	return IRQ_HANDLED;
}

static int spss_pd_enable(struct qcom_spss *spss)
{
	struct device *dev = spss->dev;
	int ret;

	if (!dev->pm_domain)
		return 0;

	ret = dev_pm_genpd_set_performance_state(dev, INT_MAX);
	if (ret)
		dev_warn(dev, "failed to set CX performance state: %d\n", ret);

	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		dev_pm_genpd_set_performance_state(dev, 0);
		return ret;
	}

	spss->pd_enabled = true;
	return 0;
}

static void spss_pd_disable(struct qcom_spss *spss)
{
	struct device *dev = spss->dev;

	if (!spss->pd_enabled)
		return;

	dev_pm_genpd_set_performance_state(dev, 0);
	pm_runtime_put(dev);
	spss->pd_enabled = false;
}

static int spss_toggle_load_state(struct qcom_spss *spss, bool on)
{
	if (!spss->qmp)
		return 0;

	return qmp_send(spss->qmp,
			"{class: image, res: load_state, name: spss, val: %s}",
			on ? "on" : "off");
}

static int spss_assign_unused_memory(struct qcom_spss *spss)
{
	struct qcom_scm_vmperm newvm[2];
	u64 src_vmid;
	void *rot;
	int ret;

	if (spss->image_size <= 0 ||
	    spss->image_size + spss->extra_size > spss->mem_size)
		return 0;

	rot = kmemdup(spss->mem_region + spss->mem_size - spss->extra_size,
		      spss->extra_size, GFP_KERNEL);
	if (!rot)
		return -ENOMEM;

	src_vmid = BIT(QCOM_SCM_VMID_HLOS);
	newvm[0].vmid = QCOM_SCM_VMID_HLOS;
	newvm[0].perm = QCOM_SCM_PERM_RW;
	newvm[1].vmid = QCOM_SCM_VMID_CP_SPSS_SP;
	newvm[1].perm = QCOM_SCM_PERM_RW;

	ret = qcom_scm_assign_mem(spss->mem_phys + spss->image_size,
				  spss->mem_size - spss->image_size,
				  &src_vmid, newvm, ARRAY_SIZE(newvm));
	memcpy(spss->mem_region + spss->mem_size - spss->extra_size,
	       rot, spss->extra_size);
	kfree(rot);

	if (ret)
		dev_warn(spss->dev, "assign unused SPSS memory failed: %d\n", ret);
	return ret;
}

static int spss_load(struct rproc *rproc, const struct firmware *fw)
{
	struct qcom_spss *spss = rproc->priv;

	/* PAS init and the segment copy need CX/XO/sensors up, so do it in start. */
	spss->firmware = fw;
	return 0;
}

static int spss_start(struct rproc *rproc)
{
	struct qcom_spss *spss = rproc->priv;
	unsigned long timeout;
	int ret;

	ret = spss_pd_enable(spss);
	if (ret) {
		dev_err(spss->dev, "failed to enable CX power domain: %d\n", ret);
		goto out_clear_fw;
	}

	ret = clk_prepare_enable(spss->xo);
	if (ret) {
		dev_err(spss->dev, "failed to enable XO clock: %d\n", ret);
		goto out_pd;
	}

	if (spss->sensors) {
		ret = regulator_enable(spss->sensors);
		if (ret) {
			dev_err(spss->dev, "failed to enable sensors rail: %d\n", ret);
			goto out_clk;
		}
	}

	/*
	 * Stock rproc calls .load (PAS init image, memory setup and segment
	 * load) before .start, and only .start enables the AOP load-state
	 * vote. Keep that order: authenticate the firmware before telling
	 * AOP the SPSS image is loading.
	 */
	ret = qcom_mdt_pas_load(spss->pas_ctx, spss->firmware, rproc->firmware,
				&spss->mem_reloc);
	if (ret) {
		dev_err(spss->dev, "failed to load SPSS firmware: %d\n", ret);
		goto out_sensors;
	}

	spss->image_size = qcom_mdt_get_size(spss->firmware);
	if (spss->image_size < 0) {
		dev_err(spss->dev, "invalid SPSS firmware size: %zd\n",
			 spss->image_size);
		ret = spss->image_size;
		goto out_aop;
	}
	dev_info(spss->dev, "SPSS image size %zd, region %zu\n",
		 spss->image_size, spss->mem_size);

	/* Best effort: SPSS may still boot if the unused tail stays HLOS-owned. */
	spss_assign_unused_memory(spss);

	ret = spss_toggle_load_state(spss, true);
	if (ret) {
		dev_err(spss->dev, "failed to notify AOP: %d\n", ret);
		goto out_aop;
	}

	ret = qcom_pas_prepare_and_auth_reset(spss->pas_ctx);
	if (ret) {
		dev_err(spss->dev, "PAS auth and reset failed: %d\n", ret);
		goto out_aop;
	}

	spss_unmask_irqs(spss);
	timeout = wait_for_completion_timeout(&spss->start_done,
					      msecs_to_jiffies(SPSS_TIMEOUT_MS));
	spss_read_debug_registers(spss);

	if (!timeout) {
		dev_err(spss->dev, "SPSS start timed out after %d ms\n",
			SPSS_TIMEOUT_MS);
		qcom_pas_shutdown(SPSS_PAS_ID);
		ret = -ETIMEDOUT;
		goto out_aop;
	}

	qcom_pas_metadata_release(spss->pas_ctx);
	spss->firmware = NULL;

	/* The SPU is self-sustained once AOP was told it is running. */
	if (spss->sensors)
		regulator_disable(spss->sensors);
	clk_disable_unprepare(spss->xo);
	spss_pd_disable(spss);
	return 0;

out_aop:
	spss_toggle_load_state(spss, false);
out_sensors:
	if (spss->sensors)
		regulator_disable(spss->sensors);
out_clk:
	clk_disable_unprepare(spss->xo);
out_pd:
	spss_pd_disable(spss);
	qcom_pas_metadata_release(spss->pas_ctx);
out_clear_fw:
	spss->firmware = NULL;
	return ret;
}

static int spss_attach(struct rproc *rproc)
{
	struct qcom_spss *spss = rproc->priv;
	unsigned long timeout;
	u32 err, spare;

	err = readl(spss->err_status);
	spare = readl(spss->err_status_spare);
	if ((err & PBL_LOG_MASK) == PBL_LOG_VALUE || spare == SPSS_WDOG_ERR) {
		dev_err(spss->dev, "SPSS already faulted: err 0x%08x spare 0x%08x\n",
			err, spare);
		qcom_pas_shutdown(SPSS_PAS_ID);
		return -EIO;
	}

	if (spss_toggle_load_state(spss, true)) {
		dev_err(spss->dev, "failed to notify AOP about attach\n");
		return -EIO;
	}

	spss_unmask_irqs(spss);
	timeout = wait_for_completion_timeout(&spss->start_done,
					      msecs_to_jiffies(SPSS_TIMEOUT_MS));
	spss_read_debug_registers(spss);
	if (!timeout) {
		dev_err(spss->dev, "SPSS attach timed out after %d ms\n",
			SPSS_TIMEOUT_MS);
		spss_toggle_load_state(spss, false);
		return -ETIMEDOUT;
	}

	dev_info(spss->dev, "attached to already-running SPSS\n");
	return 0;
}

static int spss_stop(struct rproc *rproc)
{
	struct qcom_spss *spss = rproc->priv;
	int ret;

	ret = qcom_pas_shutdown(SPSS_PAS_ID);
	if (ret)
		dev_err(spss->dev, "PAS shutdown failed: %d\n", ret);
	spss_mask_irqs(spss);
	spss_toggle_load_state(spss, false);
	reinit_completion(&spss->start_done);
	return ret;
}

static void *spss_da_to_va(struct rproc *rproc, u64 da, size_t len,
			   bool *is_iomem)
{
	struct qcom_spss *spss = rproc->priv;
	ssize_t offset = da - spss->mem_reloc;

	if (offset < 0 || offset + len > spss->mem_size)
		return NULL;

	if (is_iomem)
		*is_iomem = false;
	return spss->mem_region + offset;
}

static const struct rproc_ops spss_ops = {
	.load		= spss_load,
	.start		= spss_start,
	.attach		= spss_attach,
	.stop		= spss_stop,
	.da_to_va	= spss_da_to_va,
};

static int spss_alloc_memory(struct qcom_spss *spss)
{
	struct device_node *node;
	struct resource res;
	int ret;

	node = of_parse_phandle(spss->dev->of_node, "memory-region", 0);
	if (!node) {
		dev_err(spss->dev, "no memory-region specified\n");
		return -EINVAL;
	}

	ret = of_address_to_resource(node, 0, &res);
	of_node_put(node);
	if (ret)
		return ret;

	spss->mem_phys = spss->mem_reloc = res.start;
	spss->mem_size = resource_size(&res);
	spss->mem_region = devm_ioremap_wc(spss->dev, spss->mem_phys,
					   spss->mem_size);
	if (!spss->mem_region) {
		dev_err(spss->dev, "failed to map SPSS region %pR\n", &res);
		return -EBUSY;
	}

	spss->pas_ctx = devm_qcom_pas_context_alloc(spss->dev, SPSS_PAS_ID,
						    spss->mem_phys,
						    spss->mem_size);
	if (IS_ERR(spss->pas_ctx))
		return PTR_ERR(spss->pas_ctx);

	spss->pas_ctx->use_tzmem = use_tzmem;
	return 0;
}

static int spss_init_mmio(struct platform_device *pdev, struct qcom_spss *spss)
{
	struct resource *res;
	int ret;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
					   "sp2soc_irq_status");
	spss->irq_status = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->irq_status))
		return PTR_ERR(spss->irq_status);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
					   "sp2soc_irq_clr");
	spss->irq_clr = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->irq_clr))
		return PTR_ERR(spss->irq_clr);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
					   "sp2soc_irq_mask");
	spss->irq_mask = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->irq_mask))
		return PTR_ERR(spss->irq_mask);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "rmb_err");
	spss->err_status = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->err_status))
		return PTR_ERR(spss->err_status);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
					   "rmb_err_spare2");
	spss->err_status_spare = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->err_status_spare))
		return PTR_ERR(spss->err_status_spare);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
					   "rmb_general_purpose");
	spss->rmb_gpm = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(spss->rmb_gpm))
		return PTR_ERR(spss->rmb_gpm);

	ret = of_property_read_u32_array(pdev->dev.of_node,
					 "qcom,spss-scsr-bits",
					 spss->bits, ARRAY_SIZE(spss->bits));
	if (ret)
		return ret;

	if (spss->bits[ERR_READY] >= 32 || spss->bits[PBL_DONE] >= 32)
		return -EINVAL;

	return 0;
}

static int qcom_spss_probe(struct platform_device *pdev)
{
	struct qcom_spss *spss;
	const char *fw_name = SPSS_DEFAULT_FW;
	struct rproc *rproc;
	u32 sensors_uv_ua[2] = { 0, 0 };
	int ret;

	if (!qcom_pas_is_available())
		return -EPROBE_DEFER;

	ret = of_property_read_string(pdev->dev.of_node, "firmware-name",
				      &fw_name);
	if (ret && ret != -EINVAL)
		return ret;

	rproc = rproc_alloc(&pdev->dev, "spss", &spss_ops, fw_name,
			    sizeof(*spss));
	if (!rproc) {
		dev_err(&pdev->dev, "failed to allocate remoteproc\n");
		return -ENOMEM;
	}

	spss = rproc->priv;
	spss->dev = &pdev->dev;
	spss->rproc = rproc;
	spss->extra_size = SPSS_ROT_DATA_SIZE;
	platform_set_drvdata(pdev, spss);

	rproc->auto_boot = true;
	rproc->recovery_disabled = true;
	rproc_coredump_set_elf_info(rproc, ELFCLASS32, EM_NONE);
	init_completion(&spss->start_done);

	ret = spss_init_mmio(pdev, spss);
	if (ret)
		goto free_rproc;

	ret = spss_alloc_memory(spss);
	if (ret)
		goto free_rproc;

	if (!of_property_read_u32(spss->dev->of_node, "qcom,extra-size",
				  &spss->extra_size)) {
		if (!spss->extra_size || spss->extra_size > spss->mem_size ||
		    !IS_ALIGNED(spss->extra_size, SZ_4K)) {
			dev_warn(spss->dev,
				 "ignoring invalid qcom,extra-size %#x\n",
				 spss->extra_size);
			spss->extra_size = SPSS_ROT_DATA_SIZE;
		}
	}

	spss->xo = devm_clk_get(spss->dev, "xo");
	if (IS_ERR(spss->xo)) {
		ret = PTR_ERR(spss->xo);
		if (ret != -EPROBE_DEFER)
			dev_err(spss->dev, "failed to get XO clock: %d\n", ret);
		goto free_rproc;
	}

	spss->sensors = devm_regulator_get_optional(spss->dev, "sensors");
	if (IS_ERR(spss->sensors)) {
		ret = PTR_ERR(spss->sensors);
		if (ret == -ENODEV) {
			spss->sensors = NULL;
		} else {
			if (ret != -EPROBE_DEFER)
				dev_err(spss->dev,
					"failed to get sensors rail: %d\n", ret);
			goto free_rproc;
		}
	}

	if (spss->sensors &&
	    !of_property_read_u32_array(spss->dev->of_node, "sensors-uV-uA",
					sensors_uv_ua,
					ARRAY_SIZE(sensors_uv_ua))) {
		if (sensors_uv_ua[0]) {
			ret = regulator_set_voltage(spss->sensors,
						    sensors_uv_ua[0],
						    sensors_uv_ua[0]);
			if (ret)
				dev_warn(spss->dev,
					 "failed to set sensors voltage: %d\n",
					 ret);
		}
		if (sensors_uv_ua[1]) {
			ret = regulator_set_load(spss->sensors, sensors_uv_ua[1]);
			if (ret)
				dev_warn(spss->dev,
					 "failed to set sensors load: %d\n", ret);
		}
	}

	spss->qmp = qmp_get(spss->dev);
	if (IS_ERR(spss->qmp)) {
		ret = PTR_ERR(spss->qmp);
		if (ret == -ENODEV) {
			spss->qmp = NULL;
		} else {
			if (ret != -EPROBE_DEFER)
				dev_err(spss->dev, "failed to get AOP QMP: %d\n", ret);
			spss->qmp = NULL;
			goto free_rproc;
		}
	}

	spss_mask_irqs(spss);
	ret = platform_get_irq(pdev, 0);
	if (ret < 0)
		goto free_qmp;
	ret = devm_request_threaded_irq(spss->dev, ret, NULL,
					spss_irq_handler,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT,
					"spss", spss);
	if (ret) {
		dev_err(spss->dev, "failed to request SPSS IRQ: %d\n", ret);
		goto free_qmp;
	}

	if (spss->dev->pm_domain)
		pm_runtime_enable(spss->dev);

	/*
	 * Follow the vendor driver: rmb_general_purpose bit 0 clear means the
	 * bootloader/TZ already brought SPSS up, so Linux only attaches and
	 * never reloads the firmware. Bit 0 set means Linux must load it.
	 */
	if (!(readl(spss->rmb_gpm) & BIT(0)))
		rproc->state = RPROC_DETACHED;
	else
		rproc->state = RPROC_OFFLINE;

	dev_info(spss->dev,
		 "SPSS: %s, pas_id %d (supported=%d), tzmem=%d, gpm=%08x, state=%d, fw %s\n",
		 spss->rproc->name, SPSS_PAS_ID, qcom_pas_supported(SPSS_PAS_ID),
		 use_tzmem, readl(spss->rmb_gpm), rproc->state, fw_name);

	ret = rproc_add(rproc);
	if (ret)
		goto disable_pm;

	return 0;

disable_pm:
	if (spss->dev->pm_domain)
		pm_runtime_disable(spss->dev);
free_qmp:
	if (spss->qmp)
		qmp_put(spss->qmp);
free_rproc:
	rproc_free(rproc);
	return ret;
}

static void qcom_spss_remove(struct platform_device *pdev)
{
	struct qcom_spss *spss = platform_get_drvdata(pdev);

	rproc_del(spss->rproc);
	if (spss->dev->pm_domain)
		pm_runtime_disable(spss->dev);
	if (spss->qmp)
		qmp_put(spss->qmp);
	rproc_free(spss->rproc);
}

static const struct of_device_id qcom_spss_of_match[] = {
	{ .compatible = "qcom,sun-spss-pas" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_spss_of_match);

static struct platform_driver qcom_spss_driver = {
	.probe = qcom_spss_probe,
	.remove = qcom_spss_remove,
	.driver = {
		.name = "qcom_spss",
		.of_match_table = qcom_spss_of_match,
	},
};
module_platform_driver(qcom_spss_driver);

MODULE_DESCRIPTION("Qualcomm Secure Processor Subsystem (SPSS) PIL");
MODULE_LICENSE("GPL");
