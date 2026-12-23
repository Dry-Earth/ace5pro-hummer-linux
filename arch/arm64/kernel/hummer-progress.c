// SPDX-License-Identifier: GPL-2.0
/*
 * Bring-up display for the OnePlus Ace 5 Pro (hummer).
 *
 * The phone has no serial console, and a kernel that stalls before its
 * console exists says nothing on its own. The bootloader leaves its splash
 * scanning out of a buffer the kernel can map, so this file turns the panel
 * into a progress display:
 *
 *  - one band per initcall level, painted as the level starts, so a boot
 *    that stalls says how far it got: count the bands;
 *  - the tail of the kernel log, repainted every few seconds and on panic,
 *    so a driver that hangs shows the messages printed before it hung.
 *
 * The log is repainted from a workqueue, not a timer: a CPU stuck in a probe
 * with interrupts off still lets another CPU run the work. It is a bring-up
 * aid, not a console: the framebuffer console prints the same log and paints
 * over it once it exists.
 */
#include <linux/font.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/workqueue.h>

#define SPLASH_PHYS	0xfc800000UL
#define SPLASH_WIDTH	1264
#define SPLASH_STRIDE	5056
#define SPLASH_HEIGHT	2780
#define BAND_HEIGHT	80
#define BAND_LEVELS	7

#define GLYPH_W		8
#define GLYPH_H		16
#define TEXT_COLS	(SPLASH_WIDTH / GLYPH_W)
#define TEXT_LINES	60
#define TEXT_TOP	(BAND_LEVELS * BAND_HEIGHT)

static void __iomem *hummer_splash;

static const u32 hummer_colors[BAND_LEVELS] = {
	0x00ff0000,	/* red: core_initcall */
	0x0000ff00,	/* green: postcore_initcall */
	0x000000ff,	/* blue: arch_initcall */
	0x00ffff00,	/* yellow: subsys_initcall */
	0x00ff00ff,	/* magenta: fs_initcall */
	0x0000ffff,	/* cyan: device_initcall */
	0x00ffffff,	/* white: late_initcall */
};

static bool hummer_map(void)
{
	if (hummer_splash)
		return true;
	hummer_splash = ioremap_wc(SPLASH_PHYS,
				   (size_t)SPLASH_STRIDE * SPLASH_HEIGHT);
	return hummer_splash != NULL;
}

static u32 __iomem *hummer_row(unsigned int y)
{
	return (u32 __iomem *)((u8 __iomem *)hummer_splash +
			       (size_t)y * SPLASH_STRIDE);
}

static void __init hummer_band(unsigned int level)
{
	u32 __iomem *line;
	int x, y;

	if (level >= BAND_LEVELS || !hummer_map())
		return;
	for (y = level * BAND_HEIGHT; y < (level + 1) * BAND_HEIGHT; y++) {
		line = hummer_row(y);
		for (x = 0; x < SPLASH_WIDTH; x++)
			writel(hummer_colors[level], line + x);
	}
}

static void hummer_glyph(unsigned int x, unsigned int y, unsigned int ch)
{
	const unsigned char *glyph;
	unsigned int r, c;

	glyph = font_data_glyph_buf(font_vga_8x16.data, GLYPH_W, GLYPH_H, ch);
	if (!glyph)
		return;
	for (r = 0; r < GLYPH_H; r++) {
		u8 bits = glyph[r];
		u32 __iomem *line = hummer_row(y + r) + x;

		for (c = 0; c < GLYPH_W; c++)
			writel((bits & (0x80 >> c)) ? 0x00ffffff : 0, line + c);
	}
}

static void hummer_log_text(const char *text, size_t len)
{
	const char *line[TEXT_LINES];
	unsigned int cols[TEXT_LINES];
	unsigned int head = 0, used = 0, row, col, y, x;
	size_t i = 0;

	if (!hummer_map())
		return;

	while (i < len) {
		size_t start = i, end;

		while (i < len && text[i] != '\n')
			i++;
		end = i;
		if (i < len)
			i++;
		if (used == TEXT_LINES) {
			head = (head + 1) % TEXT_LINES;
			used--;
		}
		line[(head + used) % TEXT_LINES] = text + start;
		cols[(head + used) % TEXT_LINES] =
			min_t(size_t, end - start, TEXT_COLS);
		used++;
	}

	for (y = TEXT_TOP;
	     y < TEXT_TOP + TEXT_LINES * GLYPH_H && y < SPLASH_HEIGHT; y++) {
		u32 __iomem *row_ptr = hummer_row(y);

		for (x = 0; x < SPLASH_WIDTH; x++)
			writel(0, row_ptr + x);
	}

	for (row = 0; row < used; row++) {
		const char *s = line[(head + row) % TEXT_LINES];
		unsigned int n = cols[(head + row) % TEXT_LINES];

		for (col = 0; col < n; col++) {
			unsigned char ch = s[col];

			if (ch < 0x20 || ch > 0x7e)
				ch = ' ';
			hummer_glyph(col * GLYPH_W, TEXT_TOP + row * GLYPH_H, ch);
		}
	}
}

static void hummer_paint_log(void)
{
	static char buf[16384];
	struct kmsg_dump_iter iter;
	size_t len = 0;

	kmsg_dump_rewind(&iter);
	if (!kmsg_dump_get_buffer(&iter, true, buf, sizeof(buf), &len) || !len)
		return;
	hummer_log_text(buf, len);
}

static void hummer_dump(struct kmsg_dumper *dumper,
			struct kmsg_dump_detail *detail)
{
	hummer_paint_log();
}

static struct kmsg_dumper hummer_dumper = {
	.dump = hummer_dump,
	.max_reason = KMSG_DUMP_PANIC,
};

static struct delayed_work hummer_work;

static void hummer_work_fn(struct work_struct *work)
{
	hummer_paint_log();
	schedule_delayed_work(&hummer_work, 10 * HZ);
}

static int __init hummer_progress_core(void)
{
	hummer_band(0);
	kmsg_dump_register(&hummer_dumper);
	INIT_DELAYED_WORK(&hummer_work, hummer_work_fn);
	schedule_delayed_work(&hummer_work, 15 * HZ);
	return 0;
}
core_initcall(hummer_progress_core);

static int __init hummer_progress_postcore(void)
{
	hummer_band(1);
	return 0;
}
postcore_initcall(hummer_progress_postcore);

static int __init hummer_progress_arch(void)
{
	hummer_band(2);
	return 0;
}
arch_initcall(hummer_progress_arch);

static int __init hummer_progress_subsys(void)
{
	hummer_band(3);
	return 0;
}
subsys_initcall(hummer_progress_subsys);

static int __init hummer_progress_fs(void)
{
	hummer_band(4);
	return 0;
}
fs_initcall(hummer_progress_fs);

static int __init hummer_progress_device(void)
{
	hummer_band(5);
	return 0;
}
device_initcall(hummer_progress_device);

static int __init hummer_progress_late(void)
{
	hummer_band(6);
	/* The console exists by now: stop painting over what it prints. */
	cancel_delayed_work_sync(&hummer_work);
	return 0;
}
late_initcall(hummer_progress_late);
