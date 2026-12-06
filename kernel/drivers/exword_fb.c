// SPDX-License-Identifier: GPL-2.0
/*
 * exword_fb.c - Linux framebuffer (fbdev) driver for CASIO EX-word DY890
 * 864x480 RGB565 FlexBus (0xB0000000) MIPI-DBI LCD.
 *
 * Supports fbcon (smooth scrolling + Tux logo), /dev/fb0 read/write/mmap
 * (via fb_deferred_io), shadow-buffer X/Y dirty-rect diffing, and burst
 * writesl() FlexBus transfer.
 */
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

extern void exword_lcdcon_handover(void);

#define EXWORD_RGPIO1_PA 0x400F0000UL
#define EXWORD_LCD_PA    0xB0000000UL
#define RGPIO1_PSOR_OFF  0x04u
#define RGPIO1_PCOR_OFF  0x08u
#define DC_BIT           0x00010000u

#define LCD_W       864u
#define LCD_H       480u
#define LCD_BPP     16u
#define LCD_STRIDE  (LCD_W * 2u)                /* 1728 bytes/line */
#define LCD_WORDS   (LCD_W / 2u)                /* 432 u32/line    */
#define LCD_FB_SIZE (LCD_STRIDE * LCD_H)        /* 829440 bytes    */
#define LCD_VM_SIZE PAGE_ALIGN(LCD_FB_SIZE)

/* Gap of unchanged lines before splitting into separate FlexBus rects */
#define LCD_BAND_SPLIT_GAP 16u

struct exword_fb_par {
	struct fb_info *info;
	void __iomem *gpio1;
	void __iomem *lcd;
	u8 *vmem;
	u8 *shadow;
	u32 pseudo_palette[16];

	spinlock_t dirty_lock;
	unsigned int dirty_y0;
	unsigned int dirty_y1;
	bool dirty;

	struct mutex bus_lock;
	struct delayed_work flush_work;

	atomic_t flush_count;
	u32 last_flush_us;
	u32 last_lines;
};

static inline void lcd_cmd(struct exword_fb_par *par, u8 c)
{
	writel_relaxed(DC_BIT, par->gpio1 + RGPIO1_PCOR_OFF);
	dmb();
	writew_relaxed(c, par->lcd);
	dmb();
	writel_relaxed(DC_BIT, par->gpio1 + RGPIO1_PSOR_OFF);
	dmb();
}

static inline void lcd_data16(struct exword_fb_par *par, u16 d)
{
	writew_relaxed(d, par->lcd);
	dmb();
}

/*
 * Push a rectangle [wx0*2 .. wx1*2 - 1] x [y0 .. y1 - 1] over FlexBus.
 * wx0/wx1 are in 32-bit word (2-pixel) units so every row is aligned for writesl().
 */
static void lcd_push_rect_words(struct exword_fb_par *par,
				unsigned int wx0, unsigned int wx1,
				unsigned int y0, unsigned int y1,
				bool update_shadow)
{
	unsigned int wwords, y;
	u16 xs, xe, ye;

	if (wx0 >= LCD_WORDS || y0 >= LCD_H)
		return;
	if (wx1 > LCD_WORDS)
		wx1 = LCD_WORDS;
	if (y1 > LCD_H)
		y1 = LCD_H;
	if (wx1 <= wx0 || y1 <= y0)
		return;

	xs = (u16)(wx0 * 2u);
	xe = (u16)(wx1 * 2u - 1u);
	ye = (u16)(y1 - 1u);
	wwords = wx1 - wx0;

	lcd_cmd(par, 0x2A);
	lcd_data16(par, xs >> 8);
	lcd_data16(par, xs & 0xFF);
	lcd_data16(par, xe >> 8);
	lcd_data16(par, xe & 0xFF);

	lcd_cmd(par, 0x2B);
	lcd_data16(par, y0 >> 8);
	lcd_data16(par, y0 & 0xFF);
	lcd_data16(par, ye >> 8);
	lcd_data16(par, ye & 0xFF);

	lcd_cmd(par, 0x2C);

	if (wx0 == 0 && wx1 == LCD_WORDS) {
		const u32 *src = (const u32 *)(par->vmem + y0 * LCD_STRIDE);
		unsigned int total = (y1 - y0) * LCD_WORDS;

		writesl(par->lcd, src, total);
		if (update_shadow && par->shadow)
			memcpy(par->shadow + y0 * LCD_STRIDE, src,
			       total * sizeof(u32));
	} else {
		for (y = y0; y < y1; y++) {
			const u32 *src = (const u32 *)(par->vmem + y * LCD_STRIDE) + wx0;

			writesl(par->lcd, src, wwords);
			if (update_shadow && par->shadow) {
				u32 *dst = (u32 *)(par->shadow + y * LCD_STRIDE) + wx0;

				memcpy(dst, src, wwords * sizeof(u32));
			}
		}
	}
}

/*
 * Diff vmem against shadow across [y0, y1) and push only changed X/Y rectangles.
 * Splits vertically when more than LCD_BAND_SPLIT_GAP unchanged lines separate
 * two active regions (e.g. cursor/terminal at top + i3bar at bottom).
 */
static void lcd_push_band(struct exword_fb_par *par, unsigned int y0, unsigned int y1)
{
	ktime_t t0;
	unsigned int y, lines_pushed = 0;
	bool in_band = false;
	unsigned int band_y0 = 0, band_y1 = 0;
	unsigned int band_wx0 = LCD_WORDS, band_wx1 = 0;
	unsigned int gap = 0;

	if (y0 >= LCD_H)
		return;
	if (y1 > LCD_H)
		y1 = LCD_H;
	if (y1 <= y0)
		return;

	t0 = ktime_get();

	if (!par->shadow || oops_in_progress) {
		lcd_push_rect_words(par, 0, LCD_WORDS, y0, y1, false);
		lines_pushed = y1 - y0;
		goto done;
	}

	for (y = y0; y < y1; y++) {
		const u32 *src = (const u32 *)(par->vmem + y * LCD_STRIDE);
		const u32 *shd = (const u32 *)(par->shadow + y * LCD_STRIDE);
		unsigned int x, lx0, lx1;

		/* Fast-skip identical lines */
		if (memcmp(src, shd, LCD_STRIDE) == 0) {
			if (in_band) {
				gap++;
				if (gap > LCD_BAND_SPLIT_GAP) {
					lcd_push_rect_words(par, band_wx0, band_wx1,
							    band_y0, band_y1, true);
					lines_pushed += band_y1 - band_y0;
					in_band = false;
					gap = 0;
				}
			}
			continue;
		}

		/* Find first and last differing u32 word in this scanline */
		lx0 = 0;
		while (lx0 < LCD_WORDS && src[lx0] == shd[lx0])
			lx0++;
		lx1 = LCD_WORDS;
		while (lx1 > lx0 && src[lx1 - 1] == shd[lx1 - 1])
			lx1--;
		if (lx1 <= lx0)
			continue;

		/* Expand slightly to reduce tiny jagged copies, still clamped */
		x = lx0;
		if (!in_band) {
			in_band = true;
			band_y0 = y;
			band_y1 = y + 1;
			band_wx0 = x;
			band_wx1 = lx1;
			gap = 0;
		} else {
			band_y1 = y + 1;
			if (x < band_wx0)
				band_wx0 = x;
			if (lx1 > band_wx1)
				band_wx1 = lx1;
			gap = 0;
		}
	}

	if (in_band) {
		lcd_push_rect_words(par, band_wx0, band_wx1, band_y0, band_y1, true);
		lines_pushed += band_y1 - band_y0;
	}

done:
	if (lines_pushed) {
		par->last_flush_us = (u32)ktime_to_us(ktime_sub(ktime_get(), t0));
		par->last_lines = lines_pushed;
		atomic_inc(&par->flush_count);
	}
}

static void exword_fb_flush_work(struct work_struct *work)
{
	struct exword_fb_par *par = container_of(work, struct exword_fb_par, flush_work.work);
	unsigned long flags;
	unsigned int y0, y1;
	bool do_flush;

	spin_lock_irqsave(&par->dirty_lock, flags);
	do_flush = par->dirty;
	y0 = par->dirty_y0;
	y1 = par->dirty_y1;
	par->dirty = false;
	par->dirty_y0 = LCD_H;
	par->dirty_y1 = 0;
	spin_unlock_irqrestore(&par->dirty_lock, flags);

	if (!do_flush)
		return;

	mutex_lock(&par->bus_lock);
	lcd_push_band(par, y0, y1);
	mutex_unlock(&par->bus_lock);
}

static void exword_fb_mark_dirty(struct exword_fb_par *par, unsigned int y0, unsigned int y1)
{
	unsigned long flags;

	if (y0 >= LCD_H)
		return;
	if (y1 > LCD_H)
		y1 = LCD_H;
	if (y1 <= y0)
		return;

	if (oops_in_progress) {
		lcd_push_band(par, y0, y1);
		return;
	}

	spin_lock_irqsave(&par->dirty_lock, flags);
	if (!par->dirty) {
		par->dirty = true;
		par->dirty_y0 = y0;
		par->dirty_y1 = y1;
	} else {
		if (y0 < par->dirty_y0)
			par->dirty_y0 = y0;
		if (y1 > par->dirty_y1)
			par->dirty_y1 = y1;
	}
	spin_unlock_irqrestore(&par->dirty_lock, flags);

	schedule_delayed_work(&par->flush_work, msecs_to_jiffies(16));
}

static void exword_fb_deferred_io(struct fb_info *info, struct list_head *pagereflist)
{
	struct exword_fb_par *par = info->par;
	struct fb_deferred_io_pageref *pageref;
	unsigned int y0 = LCD_H, y1 = 0;

	list_for_each_entry(pageref, pagereflist, list) {
		unsigned int off_start = pageref->offset;
		unsigned int off_end   = off_start + PAGE_SIZE;
		unsigned int ly0 = off_start / LCD_STRIDE;
		unsigned int ly1 = (off_end + LCD_STRIDE - 1) / LCD_STRIDE;

		if (ly0 < y0)
			y0 = ly0;
		if (ly1 > y1)
			y1 = ly1;
	}

	if (y1 > y0) {
		mutex_lock(&par->bus_lock);
		lcd_push_band(par, y0, y1);
		mutex_unlock(&par->bus_lock);
	}
}

static struct fb_deferred_io exword_fb_defio = {
	.delay       = HZ / 60,
	.deferred_io = exword_fb_deferred_io,
};

static int exword_fb_setcolreg(unsigned int regno, unsigned int red,
			       unsigned int green, unsigned int blue,
			       unsigned int transp, struct fb_info *info)
{
	u32 *pal = info->pseudo_palette;

	if (regno >= 16)
		return 1;

	/* RGB565 */
	pal[regno] = ((red   & 0xF800u)) |
		     ((green & 0xFC00u) >> 5) |
		     ((blue  & 0xF800u) >> 11);
	return 0;
}

static ssize_t exword_fb_write(struct fb_info *info, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	struct exword_fb_par *par = info->par;
	loff_t start = *ppos;
	ssize_t ret = fb_sys_write(info, buf, count, ppos);

	if (ret > 0) {
		unsigned int y0 = (unsigned int)start / LCD_STRIDE;
		unsigned int y1 = ((unsigned int)(start + ret) + LCD_STRIDE - 1) / LCD_STRIDE;

		exword_fb_mark_dirty(par, y0, y1);
	}
	return ret;
}

static void exword_fb_fillrect(struct fb_info *info, const struct fb_fillrect *rect)
{
	sys_fillrect(info, rect);
	exword_fb_mark_dirty(info->par, rect->dy, rect->dy + rect->height);
}

static void exword_fb_copyarea(struct fb_info *info, const struct fb_copyarea *area)
{
	sys_copyarea(info, area);
	exword_fb_mark_dirty(info->par, area->dy, area->dy + area->height);
}

static void exword_fb_imageblit(struct fb_info *info, const struct fb_image *image)
{
	sys_imageblit(info, image);
	exword_fb_mark_dirty(info->par, image->dy, image->dy + image->height);
}

static const struct fb_ops exword_fb_ops = {
	.owner        = THIS_MODULE,
	.fb_read      = fb_sys_read,
	.fb_write     = exword_fb_write,
	.fb_setcolreg = exword_fb_setcolreg,
	.fb_fillrect  = exword_fb_fillrect,
	.fb_copyarea  = exword_fb_copyarea,
	.fb_imageblit = exword_fb_imageblit,
	.fb_mmap      = fb_deferred_io_mmap,
};

static int exword_fb_probe(struct platform_device *pdev)
{
	struct fb_info *info;
	struct exword_fb_par *par;
	int ret;

	info = framebuffer_alloc(sizeof(*par), &pdev->dev);
	if (!info)
		return -ENOMEM;

	par = info->par;
	par->info = info;
	spin_lock_init(&par->dirty_lock);
	mutex_init(&par->bus_lock);
	INIT_DELAYED_WORK(&par->flush_work, exword_fb_flush_work);
	par->dirty = false;
	par->dirty_y0 = LCD_H;
	par->dirty_y1 = 0;

	par->gpio1 = devm_ioremap(&pdev->dev, EXWORD_RGPIO1_PA, SZ_4K);
	par->lcd   = devm_ioremap(&pdev->dev, EXWORD_LCD_PA, SZ_4K);
	if (!par->gpio1 || !par->lcd) {
		ret = -ENOMEM;
		goto err_alloc;
	}

	par->vmem = vzalloc(LCD_VM_SIZE);
	if (!par->vmem) {
		ret = -ENOMEM;
		goto err_alloc;
	}

	/* Shadow buffer for X/Y dirty-rect diffing (optional fallback if OOM) */
	par->shadow = vzalloc(LCD_FB_SIZE);

	info->screen_buffer = par->vmem;
	info->screen_size   = LCD_FB_SIZE;
	info->fbops         = &exword_fb_ops;
	info->pseudo_palette = par->pseudo_palette;
	info->fbdefio       = &exword_fb_defio;

	strscpy(info->fix.id, "exword-fb", sizeof(info->fix.id));
	info->fix.type        = FB_TYPE_PACKED_PIXELS;
	info->fix.visual      = FB_VISUAL_TRUECOLOR;
	info->fix.line_length = LCD_STRIDE;
	info->fix.smem_len    = LCD_VM_SIZE;
	info->fix.accel       = FB_ACCEL_NONE;

	info->var.xres           = LCD_W;
	info->var.yres           = LCD_H;
	info->var.xres_virtual   = LCD_W;
	info->var.yres_virtual   = LCD_H;
	info->var.bits_per_pixel = LCD_BPP;
	info->var.red.offset     = 11;
	info->var.red.length     = 5;
	info->var.green.offset   = 5;
	info->var.green.length   = 6;
	info->var.blue.offset    = 0;
	info->var.blue.length    = 5;
	info->var.activate       = FB_ACTIVATE_NOW;

	if (!exword_fb_defio.delay)
		exword_fb_defio.delay = 1;

	fb_deferred_io_init(info);

	/* Take over LCD bus cleanly from early exword_lcdcon before registering fb0 */
	exword_lcdcon_handover();

	/* Push clean black frame before fbcon draws Tux + scrolling console */
	lcd_push_rect_words(par, 0, LCD_WORDS, 0, LCD_H, true);

	ret = register_framebuffer(info);
	if (ret) {
		fb_deferred_io_cleanup(info);
		vfree(par->shadow);
		vfree(par->vmem);
		goto err_alloc;
	}

	platform_set_drvdata(pdev, info);
	dev_info(&pdev->dev,
		 "EX-word 864x480 RGB565 framebuffer registered as fb%d (dirty-rect + writesl, HZ=%d)\n",
		 info->node, HZ);
	return 0;

err_alloc:
	framebuffer_release(info);
	return ret;
}

static void exword_fb_remove(struct platform_device *pdev)
{
	struct fb_info *info = platform_get_drvdata(pdev);
	struct exword_fb_par *par = info->par;

	cancel_delayed_work_sync(&par->flush_work);
	unregister_framebuffer(info);
	fb_deferred_io_cleanup(info);
	vfree(par->shadow);
	vfree(par->vmem);
	framebuffer_release(info);
}

static ssize_t fb_stats_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct fb_info *info = dev_get_drvdata(dev);
	struct exword_fb_par *par;

	if (!info)
		return -ENODEV;
	par = info->par;
	return sysfs_emit(buf, "%u %u %u\n",
			  (u32)atomic_read(&par->flush_count),
			  par->last_flush_us, par->last_lines);
}
static DEVICE_ATTR_RO(fb_stats);

static ssize_t max_fps_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	unsigned long delay = max(1UL, exword_fb_defio.delay);

	return sysfs_emit(buf, "%lu\n", DIV_ROUND_CLOSEST(HZ, delay));
}

static ssize_t max_fps_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	unsigned int fps;

	if (kstrtouint(buf, 10, &fps))
		return -EINVAL;
	if (fps < 1 || fps > 100)
		return -EINVAL;

	exword_fb_defio.delay = max(1UL, (unsigned long)DIV_ROUND_CLOSEST(HZ, fps));
	return count;
}
static DEVICE_ATTR_RW(max_fps);

static struct attribute *exword_fb_attrs[] = {
	&dev_attr_fb_stats.attr,
	&dev_attr_max_fps.attr,
	NULL,
};
ATTRIBUTE_GROUPS(exword_fb);

static const struct of_device_id exword_fb_of_match[] = {
	{ .compatible = "casio,exword-flexbus-lcd" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, exword_fb_of_match);

static struct platform_driver exword_fb_driver = {
	.probe  = exword_fb_probe,
	.remove = exword_fb_remove,
	.driver = {
		.name           = "exword-fb",
		.of_match_table = exword_fb_of_match,
		.dev_groups     = exword_fb_groups,
	},
};
module_platform_driver(exword_fb_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CASIO EX-word DY890 FlexBus MIPI-DBI LCD Framebuffer");
