// SPDX-License-Identifier: GPL-2.0
/*
 * Bring-up log display for the OnePlus Ace 5 Pro (hummer).
 *
 * The phone has no serial console, and a kernel that stalls before its
 * console exists says nothing on its own. The bootloader leaves its splash
 * scanning out of a buffer the kernel can map, so this file turns the panel
 * into a kernel log display: the tail of the kernel log, with common messages
 * shown in Chinese, repainted every few seconds and on panic. A driver that
 * hangs still leaves the messages printed before it hung on the screen.
 *
 * The log is repainted from a workqueue, not a timer: a CPU stuck in a probe
 * with interrupts off still lets another CPU run the work. It paints the
 * bootloader splash buffer, which is visible until userspace sets its own
 * mode, so the work stops after a few minutes; the panic dumper stays.
 */
#include <linux/font.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kmsg_dump.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define SPLASH_PHYS	0xfc800000UL
#define SPLASH_WIDTH	1264
#define SPLASH_STRIDE	5056
#define SPLASH_HEIGHT	2780
#define ASCII_W		8
#define ASCII_H		16
#define CJK_W		16
#define GLYPH_H		16
#define TEXT_TOP	0
#define TEXT_LINES	100
#define TEXT_COLS	(SPLASH_WIDTH / ASCII_W)
/* Userspace owns the display long before this; stop repainting then. */
#define PAINT_SECONDS	180
#define PAINT_INTERVAL	(5 * HZ)
#define PAINT_FIRST	(2 * HZ)

struct hummer_cjk_glyph {
	u16 cp;
	u8 bmp[32];
};

#include "hummer-progress-font.h"

struct hummer_tr {
	const char *en;
	const char *zh;
};

static const struct hummer_tr hummer_dict[] = {
	{ "Booting Linux on physical CPU", "正在启动 Linux，物理 CPU" },
	{ "Linux version", "Linux 内核版本" },
	{ "Machine model:", "机型：" },
	{ "DT version:", "设备树版本：" },
	{ "Kernel command line:", "内核命令行：" },
	{ "Memory:", "内存：" },
	{ "OF: reserved mem:", "保留内存：" },
	{ "nomap", "不可映射" },
	{ "non-reusable", "不可复用" },
	{ "CPU features:", "CPU 特性：" },
	{ "detected:", "检测到：" },
	{ "smp: Brought up", "多核启动：已唤醒" },
	{ "Total of", "共" },
	{ "processors", "个处理器" },
	{ "clocksource:", "时钟源：" },
	{ "Switching to", "切换到" },
	{ "Console: switching to colour frame buffer device", "控制台：切换到彩色帧缓冲设备" },
	{ "console [tty0] enabled", "控制台 [tty0] 已启用" },
	{ "printk: legacy console [ramoops-1] enabled", "printk：旧式控制台 [ramoops-1] 已启用" },
	{ "Loading compiled-in X.509 certificates", "加载内置 X.509 证书" },
	{ "cfg80211:", "无线配置：" },
	{ "regulatory database", "监管数据库" },
	{ "Disabling lock debugging due to kernel taint", "内核已被污染，禁用锁调试" },
	{ "pid_max:", "最大进程号：" },
	{ "Mount-cache hash table entries:", "挂载缓存哈希表项：" },
	{ "Mountpoint-cache hash table entries:", "挂载点缓存哈希表项：" },
	{ "ASID allocator initialised", "ASID 分配器已初始化" },
	{ "rcu:", "RCU：" },
	{ "Hierarchical", "分层" },
	{ "Preemptible", "可抢占" },
	{ "CPU0:", "CPU0：" },
	{ "SMP:", "对称多处理：" },
	{ "arm-scmi", "arm-scmi" },
	{ "SCMI", "SCMI" },
	{ "qcom_scm:", "高通安全通道：" },
	{ "convention:", "约定：" },
	{ "qseecom:", "安全执行环境：" },
	{ "untested machine, skipping", "未测试机型，跳过" },
	{ "qcomtee:", "高通 TEE：" },
	{ "qcom_pmic_glink", "电源管理链路" },
	{ "pmic_glink", "电源管理链路" },
	{ "Failed to create device link", "创建设备链接失败" },
	{ "battery measured by", "电池由以下电量计测量" },
	{ "stock-firmware:", "原厂固件：" },
	{ "holds stock firmware other than", "检测到原厂固件版本不是" },
	{ "the one tested; continuing.", "（测试版本），继续启动" },
	{ "deferred probe pending", "延迟探测等待中" },
	{ "wait for supplier", "等待依赖提供者" },
	{ "Failed to acquire", "获取失败" },
	{ "Unable to acquire", "获取失败" },
	{ "unable to", "无法" },
	{ "failed", "失败" },
	{ "failure", "失败" },
	{ "error", "错误" },
	{ "timeout", "超时" },
	{ "timed out", "超时" },
	{ "start timed out", "启动超时" },
	{ "can't start", "无法启动" },
	{ "Boot failed", "启动失败" },
	{ "Booting fw image", "加载固件镜像" },
	{ "remote processor modem is now up", "Modem 已成功启动" },
	{ "modem is available", "Modem 可用" },
	{ "powering up modem", "正在启动 Modem" },
	{ "remoteproc0:", "远程处理器0：" },
	{ "remoteproc1:", "远程处理器1：" },
	{ "remoteproc2:", "远程处理器2：" },
	{ "remoteproc3:", "远程处理器3：" },
	{ "remoteproc", "远程处理器" },
	{ "IPA driver initialized", "IPA 驱动已初始化" },
	{ "IPA driver setup completed successfully", "IPA 驱动初始化成功" },
	{ "received modem starting event", "收到 Modem 启动中事件" },
	{ "received modem running event", "收到 Modem 运行事件" },
	{ "received modem offline event", "收到 Modem 离线事件" },
	{ "Remote processor", "远程处理器" },
	{ "is now up", "已启动" },
	{ "registered", "已注册" },
	{ "initialized", "已初始化" },
	{ "enabled", "已启用" },
	{ "disabled", "已禁用" },
	{ "skipped", "已跳过" },
	{ "unavailable", "不可用" },
	{ "not found", "未找到" },
	{ "not supported", "不支持" },
	{ "not ready", "未就绪" },
	{ "probing", "正在探测" },
	{ "driver", "驱动" },
	{ "device", "设备" },
	{ "firmware", "固件" },
	{ "loaded from", "加载自" },
	{ "loaded", "已加载" },
	{ "loading", "正在加载" },
	{ "Waiting for", "正在等待" },
	{ "waiting for", "正在等待" },
	{ "Starting", "正在启动" },
	{ "Started", "已启动" },
	{ "Stopping", "正在停止" },
	{ "Stopped", "已停止" },
	{ "Finished", "已完成" },
	{ "Reached target", "到达目标" },
	{ "systemd[1]:", "系统服务：" },
	{ "dmail:", "dmail：" },
	{ "location:", "定位：" },
	{ "engine on", "定位引擎开启" },
	{ "engine off", "定位引擎关闭" },
	{ "engine locked", "定位引擎已锁定" },
	{ "engine unlocked", "定位引擎已解锁" },
	{ "first fix", "首次定位" },
	{ "searching", "搜索中" },
	{ "gave the engine the time", "已向定位引擎提供时间" },
	{ "the engine asks for predicted orbits", "定位引擎请求预测轨道" },
	{ "predicted orbits", "预测轨道" },
	{ "the modem has no GNSS engine", "Modem 没有 GNSS 引擎" },
	{ "no GNSS engine", "无 GNSS 引擎" },
	{ "NMEA: serving", "NMEA：服务" },
	{ "on the system bus", "已在系统总线" },
	{ "network:", "网络：" },
	{ "no-sim", "无 SIM 卡" },
	{ "packet service detached", "分组服务已分离" },
	{ "modem: online", "Modem：在线" },
	{ "Bluetooth", "蓝牙" },
	{ "hci0", "蓝牙控制器" },
	{ "battery", "电池" },
	{ "charging", "充电中" },
	{ "charger", "充电器" },
	{ "healthd:", "健康服务：" },
	{ "critical temperature reached", "达到临界温度" },
	{ "HARDWARE PROTECTION shutdown", "硬件保护关机" },
	{ "Watchdog", "看门狗" },
	{ "watchdog", "看门狗" },
	{ "panic", "内核恐慌" },
	{ "Oops", "内核异常" },
	{ "Call trace:", "调用栈：" },
	{ "thermal", "温控" },
};

#define DICT_COUNT	ARRAY_SIZE(hummer_dict)

static void __iomem *hummer_splash;

/* Wrapped display lines, kept as a ring so only the tail is drawn. */
static u16 hummer_lines[TEXT_LINES][TEXT_COLS];
static u16 hummer_len[TEXT_LINES];
static unsigned int hummer_head, hummer_used;

static u16 hummer_cur[TEXT_COLS];
static unsigned int hummer_cur_len, hummer_cur_w;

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

static void hummer_clear(unsigned int y0, unsigned int y1)
{
	unsigned int x, y;

	if (!hummer_map())
		return;
	for (y = y0; y < y1 && y < SPLASH_HEIGHT; y++) {
		u32 __iomem *line = hummer_row(y);

		for (x = 0; x < SPLASH_WIDTH; x++)
			writel(0, line + x);
	}
}

static const struct hummer_cjk_glyph *hummer_glyph_find(u16 cp)
{
	unsigned int lo = 0, hi = ARRAY_SIZE(hummer_cjk_glyphs);

	while (lo < hi) {
		unsigned int mid = (lo + hi) / 2;
		u16 at = hummer_cjk_glyphs[mid].cp;

		if (at == cp)
			return &hummer_cjk_glyphs[mid];
		if (at < cp)
			lo = mid + 1;
		else
			hi = mid;
	}
	return NULL;
}

static void hummer_ascii(unsigned int x, unsigned int y, unsigned int ch)
{
	const unsigned char *glyph;
	unsigned int r, c;

	glyph = font_data_glyph_buf(font_vga_8x16.data, ASCII_W, ASCII_H, ch);
	if (!glyph)
		return;
	for (r = 0; r < ASCII_H; r++) {
		u8 bits = glyph[r];
		u32 __iomem *line = hummer_row(y + r) + x;

		for (c = 0; c < ASCII_W; c++)
			writel((bits & (0x80 >> c)) ? 0x00ffffff : 0,
			       line + c);
	}
}

static void hummer_cjk(unsigned int x, unsigned int y, u16 cp)
{
	const struct hummer_cjk_glyph *glyph = hummer_glyph_find(cp);
	unsigned int r, c;

	if (!glyph)
		return;
	for (r = 0; r < GLYPH_H; r++) {
		u16 bits = (glyph->bmp[r * 2] << 8) | glyph->bmp[r * 2 + 1];
		u32 __iomem *line = hummer_row(y + r) + x;

		for (c = 0; c < CJK_W; c++)
			writel((bits & (0x8000 >> c)) ? 0x00ffffff : 0,
			       line + c);
	}
}

static void hummer_flush_line(void)
{
	unsigned int slot;

	if (!hummer_cur_len)
		return;
	if (hummer_used == TEXT_LINES) {
		hummer_head = (hummer_head + 1) % TEXT_LINES;
	} else {
		hummer_used++;
	}
	slot = (hummer_head + hummer_used - 1) % TEXT_LINES;
	memcpy(hummer_lines[slot], hummer_cur,
	       hummer_cur_len * sizeof(hummer_cur[0]));
	hummer_len[slot] = hummer_cur_len;
	hummer_cur_len = 0;
	hummer_cur_w = 0;
}

static void hummer_push_cp(u32 cp)
{
	unsigned int w = ASCII_W;

	if (cp >= 0x80) {
		if (cp <= 0xffff && hummer_glyph_find(cp))
			w = CJK_W;
		else
			cp = '?';
	} else if (cp < 0x20 || cp > 0x7e) {
		cp = ' ';
	}
	if (hummer_cur_w + w > SPLASH_WIDTH)
		hummer_flush_line();
	hummer_cur[hummer_cur_len++] = cp;
	hummer_cur_w += w;
}

static u32 hummer_utf8(const u8 **pp, const u8 *end)
{
	const u8 *p = *pp;
	u8 c = *p;
	u32 v;

	if (c < 0x80) {
		*pp = p + 1;
		return c;
	}
	if ((c & 0xe0) == 0xc0 && p + 1 < end) {
		v = ((u32)(c & 0x1f) << 6) | (p[1] & 0x3f);
		*pp = p + 2;
		return v;
	}
	if ((c & 0xf0) == 0xe0 && p + 2 < end) {
		v = ((u32)(c & 0x0f) << 12) |
		    ((u32)(p[1] & 0x3f) << 6) | (p[2] & 0x3f);
		*pp = p + 3;
		return v;
	}
	if ((c & 0xf8) == 0xf0 && p + 3 < end) {
		v = ((u32)(c & 0x07) << 18) |
		    ((u32)(p[1] & 0x3f) << 12) |
		    ((u32)(p[2] & 0x3f) << 6) | (p[3] & 0x3f);
		*pp = p + 4;
		return v;
	}
	*pp = p + 1;
	return '?';
}

static const struct hummer_tr *hummer_match(const u8 *s, const u8 *end)
{
	const struct hummer_tr *best = NULL;
	size_t best_len = 0, avail = end - s;
	unsigned int i;

	for (i = 0; i < DICT_COUNT; i++) {
		const char *en = hummer_dict[i].en;
		size_t len = strlen(en);

		if (len <= best_len || len > avail || en[0] != s[0])
			continue;
		if (memcmp(s, en, len) == 0) {
			best = &hummer_dict[i];
			best_len = len;
		}
	}
	return best;
}

static void hummer_line(const u8 *s, const u8 *end)
{
	while (s < end) {
		const struct hummer_tr *tr = hummer_match(s, end);

		if (tr) {
			const u8 *z = (const u8 *)tr->zh;
			const u8 *zend = z + strlen(tr->zh);

			while (z < zend)
				hummer_push_cp(hummer_utf8(&z, zend));
			s += strlen(tr->en);
		} else {
			hummer_push_cp(hummer_utf8(&s, end));
		}
	}
	hummer_flush_line();
}

static void hummer_log_text(const char *text, size_t len)
{
	unsigned int row, col, y, x;
	size_t i = 0;

	if (!hummer_map())
		return;
	hummer_head = hummer_used = 0;
	hummer_cur_len = hummer_cur_w = 0;

	while (i < len) {
		const char *start = text + i;
		const char *end = start;

		while (i < len && text[i] != '\n' && text[i] != '\0') {
			i++;
			end++;
		}
		hummer_line((const u8 *)start, (const u8 *)end);
		while (i < len && (text[i] == '\n' || text[i] == '\0'))
			i++;
	}
	hummer_flush_line();

	hummer_clear(TEXT_TOP, TEXT_TOP + TEXT_LINES * GLYPH_H);
	for (row = 0; row < hummer_used; row++) {
		unsigned int slot = (hummer_head + row) % TEXT_LINES;

		y = TEXT_TOP + row * GLYPH_H;
		x = 0;
		for (col = 0; col < hummer_len[slot]; col++) {
			u16 cp = hummer_lines[slot][col];

			if (cp < 0x80) {
				hummer_ascii(x, y, cp);
				x += ASCII_W;
			} else {
				hummer_cjk(x, y, cp);
				x += CJK_W;
			}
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
static unsigned long hummer_until;

static void hummer_work_fn(struct work_struct *work)
{
	hummer_paint_log();
	if (time_before(jiffies, hummer_until))
		schedule_delayed_work(&hummer_work, PAINT_INTERVAL);
}

static int __init hummer_progress_init(void)
{
	hummer_clear(0, SPLASH_HEIGHT);
	kmsg_dump_register(&hummer_dumper);
	INIT_DELAYED_WORK(&hummer_work, hummer_work_fn);
	hummer_until = jiffies + PAINT_SECONDS * HZ;
	schedule_delayed_work(&hummer_work, PAINT_FIRST);
	return 0;
}
core_initcall(hummer_progress_init);
