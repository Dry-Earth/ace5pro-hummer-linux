// SPDX-License-Identifier: GPL-2.0
/*
 * Bring-up progress bands for the OnePlus Ace 5 Pro (hummer).
 *
 * The phone has no serial console, and a kernel that stalls before its
 * console exists says nothing on its own. The bootloader leaves its splash
 * scanning out of a buffer the kernel can map, so each initcall level paints
 * one band there: count the bands to know how far the boot got. A boot that
 * reaches the console repaints over them, which is a result too.
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>

#define SPLASH_PHYS	0xfc800000UL
#define SPLASH_WIDTH	1264
#define SPLASH_STRIDE	5056
#define SPLASH_HEIGHT	2780
#define BAND_HEIGHT	80

static void __iomem *hummer_splash;

static const u32 hummer_colors[] = {
	0x00ff0000,	/* red: core_initcall */
	0x0000ff00,	/* green: postcore_initcall */
	0x000000ff,	/* blue: arch_initcall */
	0x00ffff00,	/* yellow: subsys_initcall */
	0x00ff00ff,	/* magenta: fs_initcall */
	0x0000ffff,	/* cyan: device_initcall */
	0x00ffffff,	/* white: late_initcall */
};

static void __init hummer_band(unsigned int level)
{
	u8 __iomem *base;
	int x, y;

	if (level >= ARRAY_SIZE(hummer_colors))
		return;
	if (!hummer_splash)
		hummer_splash = ioremap_wc(SPLASH_PHYS,
					   SPLASH_STRIDE * SPLASH_HEIGHT);
	if (!hummer_splash)
		return;

	base = (u8 __iomem *)hummer_splash;
	for (y = level * BAND_HEIGHT; y < (level + 1) * BAND_HEIGHT; y++) {
		u32 __iomem *line = (u32 __iomem *)(base +
						    (size_t)y * SPLASH_STRIDE);

		for (x = 0; x < SPLASH_WIDTH; x++)
			writel(hummer_colors[level], line + x);
	}
}

static int __init hummer_band_core(void)
{
	hummer_band(0);
	return 0;
}
core_initcall(hummer_band_core);

static int __init hummer_band_postcore(void)
{
	hummer_band(1);
	return 0;
}
postcore_initcall(hummer_band_postcore);

static int __init hummer_band_arch(void)
{
	hummer_band(2);
	return 0;
}
arch_initcall(hummer_band_arch);

static int __init hummer_band_subsys(void)
{
	hummer_band(3);
	return 0;
}
subsys_initcall(hummer_band_subsys);

static int __init hummer_band_fs(void)
{
	hummer_band(4);
	return 0;
}
fs_initcall(hummer_band_fs);

static int __init hummer_band_device(void)
{
	hummer_band(5);
	return 0;
}
device_initcall(hummer_band_device);

static int __init hummer_band_late(void)
{
	hummer_band(6);
	return 0;
}
late_initcall(hummer_band_late);
