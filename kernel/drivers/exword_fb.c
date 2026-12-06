// SPDX-License-Identifier: GPL-2.0
/*
 * exword_fb.c - Linux framebuffer (fbdev) driver for CASIO EX-word DY890
 * 864x480 RGB565 FlexBus (0xB0000000) MIPI-DBI LCD.
 *
 * Supports fbcon (smooth scrolling + Tux logo), /dev/fb0 read/write/mmap
 * (via fb_deferred_io), and dirty-band incremental FlexBus refresh.
 */
#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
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
#define LCD_FB_SIZE (LCD_STRIDE * LCD_H)        /* 829440 bytes    */
#define LCD_VM_SIZE PAGE_ALIGN(LCD_FB_SIZE)

struct exword_fb_par {
	struct fb_info *info;
	void __iomem *gpio1;
	void __iomem *lcd;
	u8 *vmem;
	u32 pseudo_palette[16];

	spinlock_t dirty_lock;
	unsigned int dirty_y0;
	unsigned int dirty_y1;
	bool dirty;

	struct mutex bus_lock;
	struct delayed_work flush_work;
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

static void lcd_push_band(struct exword_fb_par *par, unsigned int y0, unsigned int y1)
{
	const u32 *src;
	unsigned int words, i;
	u16 x1 = LCD_W - 1;
	u16 ye;

	if (y0 >= LCD_H)
		return;
	if (y1 > LCD_H)
		y1 = LCD_H;
	if (y1 <= y0)
		return;
	ye = y1 - 1;

	lcd_cmd(par, 0x2A);
	lcd_data16(par, 0);
	lcd_data16(par, 0);
	lcd_data16(par, x1 >> 8);
	lcd_data16(par, x1 & 0xFF);

	lcd_cmd(par, 0x2B);
	lcd_data16(par, y0 >> 8);
	lcd_data16(par, y0 & 0xFF);
	lcd_data16(par, ye >> 8);
	lcd_data16(par, ye & 0xFF);

	lcd_cmd(par, 0x2C);

	src = (const u32 *)(par->vmem + y0 * LCD_STRIDE);
	words = ((y1 - y0) * LCD_W) / 2u;
	for (i = 0; i < words; i++)
		writel_relaxed(src[i], par->lcd);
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
		if (y0 < par->dirty_y0) par->dirty_y0 = y0;
		if (y1 > par->dirty_y1) par->dirty_y1 = y1;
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

		if (ly0 < y0) y0 = ly0;
		if (ly1 > y1) y1 = ly1;
	}

	if (y1 > y0) {
		mutex_lock(&par->bus_lock);
		lcd_push_band(par, y0, y1);
		mutex_unlock(&par->bus_lock);
	}
}

static struct fb_deferred_io exword_fb_defio = {
	.delay       = HZ / 30,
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

	fb_deferred_io_init(info);

	/* Take over LCD bus cleanly from early exword_lcdcon before registering fb0 */
	exword_lcdcon_handover();

	/* Push clean black frame before fbcon draws Tux + scrolling console */
	lcd_push_band(par, 0, LCD_H);

	ret = register_framebuffer(info);
	if (ret) {
		fb_deferred_io_cleanup(info);
		vfree(par->vmem);
		goto err_alloc;
	}

	platform_set_drvdata(pdev, info);
	dev_info(&pdev->dev, "EX-word 864x480 RGB565 framebuffer registered as fb%d\n", info->node);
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
	vfree(par->vmem);
	framebuffer_release(info);
}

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
	},
};
module_platform_driver(exword_fb_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CASIO EX-word DY890 FlexBus MIPI-DBI LCD Framebuffer");
