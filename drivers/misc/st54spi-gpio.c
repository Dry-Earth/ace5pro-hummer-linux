// SPDX-License-Identifier: GPL-2.0-only
/*
 * ST54SPI eSE power/reset GPIO control for the OnePlus Ace 5 Pro (hummer).
 *
 * Stock kernel module: stm_st54se_gpio.ko. The ST54SPI secure element
 * userspace stack opens /dev/st54spi_gpio and drives the nRESET/power GPIO
 * through ST54SPI_GET_GPIO / ST54SPI_SET_GPIO. Node: st,st54spi_gpio with
 * gpio-power_nreset = <&tlmm 46 ...> in the stock device tree.
 */

#include <asm-generic/ioctl.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>

#define ST54SPI_GPIO_MAGIC	0xEB
#define ST54SPI_GET_GPIO	_IOW(ST54SPI_GPIO_MAGIC, 0x01, unsigned int)
#define ST54SPI_SET_GPIO	_IOW(ST54SPI_GPIO_MAGIC, 0x02, unsigned int)

struct st54spi_gpio {
	struct device *dev;
	struct gpio_desc *power_nreset;
	struct miscdevice misc;
	struct mutex lock;
};

static int st54spi_gpio_open(struct inode *inode, struct file *file)
{
	struct st54spi_gpio *d = container_of(file->private_data,
					      struct st54spi_gpio, misc);

	/* Stock driver requests the GPIO and drives it low on open. */
	mutex_lock(&d->lock);
	gpiod_set_value_cansleep(d->power_nreset, 0);
	mutex_unlock(&d->lock);
	return 0;
}

static int st54spi_gpio_release(struct inode *inode, struct file *file)
{
	return 0;
}

static long st54spi_gpio_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	struct st54spi_gpio *d = container_of(file->private_data,
					      struct st54spi_gpio, misc);
	int ret;

	switch (cmd) {
	case ST54SPI_GET_GPIO:
		mutex_lock(&d->lock);
		ret = gpiod_get_value_cansleep(d->power_nreset);
		mutex_unlock(&d->lock);
		return ret;
	case ST54SPI_SET_GPIO:
		if (arg != 0 && arg != 1) {
			dev_err(d->dev, "bad GPIO value %lu\n", arg);
			return -ENOIOCTLCMD;
		}
		mutex_lock(&d->lock);
		gpiod_set_value_cansleep(d->power_nreset, arg);
		mutex_unlock(&d->lock);
		return 0;
	default:
		dev_err(d->dev, "unsupported ioctl 0x%x arg %lu\n", cmd, arg);
		return -ENOIOCTLCMD;
	}
}

static const struct file_operations st54spi_gpio_fops = {
	.owner = THIS_MODULE,
	.open = st54spi_gpio_open,
	.release = st54spi_gpio_release,
	.unlocked_ioctl = st54spi_gpio_ioctl,
	.llseek = noop_llseek,
};

static int st54spi_gpio_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct st54spi_gpio *d;
	int ret;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;

	d->dev = dev;
	d->power_nreset = devm_gpiod_get(dev, "power_nreset", GPIOD_OUT_LOW);
	if (IS_ERR(d->power_nreset))
		return dev_err_probe(dev, PTR_ERR(d->power_nreset),
				     "failed to get power_nreset GPIO\n");

	mutex_init(&d->lock);
	platform_set_drvdata(pdev, d);

	d->misc.minor = MISC_DYNAMIC_MINOR;
	d->misc.name = "st54spi_gpio";
	d->misc.fops = &st54spi_gpio_fops;
	d->misc.parent = dev;
	d->misc.mode = 0600;

	ret = misc_register(&d->misc);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register st54spi_gpio\n");

	return 0;
}

static void st54spi_gpio_remove(struct platform_device *pdev)
{
	struct st54spi_gpio *d = platform_get_drvdata(pdev);

	misc_deregister(&d->misc);
}

static const struct of_device_id st54spi_gpio_of_match[] = {
	{ .compatible = "st,st54spi_gpio" },
	{ }
};
MODULE_DEVICE_TABLE(of, st54spi_gpio_of_match);

static struct platform_driver st54spi_gpio_driver = {
	.probe = st54spi_gpio_probe,
	.remove = st54spi_gpio_remove,
	.driver = {
		.name = "st54spi_gpio",
		.of_match_table = st54spi_gpio_of_match,
	},
};
module_platform_driver(st54spi_gpio_driver);

MODULE_DESCRIPTION("ST54SPI secure element power/reset GPIO control");
MODULE_LICENSE("GPL");
