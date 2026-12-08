// SPDX-License-Identifier: GPL-2.0
/*
 * exword_drm.c - DRM/KMS display driver for CASIO EX-word DY890
 * 864x480 RGB565 FlexBus (0xB0000000) MIPI-DBI LCD.
 *
 * Exposes a full atomic KMS pipeline with:
 *   - Primary plane: RGB565 (fbcon/Tux) and XRGB8888 (Xorg modesetting +
 *     Glamor + DRI3 + Vivante etnaviv GPU via Mesa kmsro)
 *   - Cursor plane:  64x64 ARGB8888 hardware-style cursor composited directly
 *     in the kernel so Xorg never draws/erases a software cursor through
 *     Glamor (eliminates cursor trails while keeping 40-60 FPS)
 *   - Burst WC scanline reads (memcpy into L1-cached rowbuf) + X/Y shadow
 *     dirty-rect diffing + writesl() FlexBus push.
 */

#include <linux/atomic.h>
#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fb.h>
#include <linux/io.h>
#include <linux/iosys-map.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modes.h>
#include <drm/drm_plane.h>
#include <drm/drm_plane_helper.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_rect.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>

extern void exword_lcdcon_handover(void);

#define EXWORD_RGPIO1_PA	0x400F0000UL
#define EXWORD_RGPIO0_PA	0x4100F000UL
#define EXWORD_FLEXBUS_PA	0x40100000UL
#define EXWORD_LCD_PA		0xB0000000UL
#define RGPIO1_PSOR_OFF		0x04u
#define RGPIO1_PCOR_OFF		0x08u
#define DC_BIT			0x00010000u

/* Backlight LED current-range GPIOs (stock A7 0x6001559c..0x600155d8) */
#define RGPIO4_PTF_PSOR_OFF	0xC4u	/* 0x400F00C4 (offset inside RGPIO1_PA) */
#define RGPIO4_PTF_PCOR_OFF	0xC8u	/* 0x400F00C8 */
#define BL_PTF4_BIT		BIT(4)
#define RGPIO0_PTB_PSOR_OFF	0x44u	/* 0x4100F044 */
#define RGPIO0_PTB_PCOR_OFF	0x48u	/* 0x4100F048 */
#define BL_PTB11_BIT		BIT(11)

#define EXWORD_BL_MAX		255
#define EXWORD_BL_DEFAULT	230	/* Range 2, WRDISBV=198 (0xC6 stock boot) */

#define FB_CSCR0_OFF		0x08u
#define FB_CSCR_WS_MASK		0x0000FC00u
#define FB_CSCR_BSTW		0x00000008u

#define LCD_W			864u
#define LCD_H			480u
#define LCD_STRIDE		(LCD_W * 2u)		/* 1728 bytes/line */
#define LCD_WORDS		(LCD_W / 2u)		/* 432 u32/line    */
#define LCD_FB_SIZE		(LCD_STRIDE * LCD_H)	/* 829440 bytes    */

#define CURSOR_MAX_W		64u
#define CURSOR_MAX_H		64u

#define LCD_BAND_SPLIT_GAP	16u

struct exword_drm_dev {
	struct drm_device drm;
	struct drm_plane primary_plane;
	struct drm_plane cursor_plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct drm_display_mode mode;

	void __iomem *gpio1;
	void __iomem *gpio0;
	void __iomem *flexbus;
	void __iomem *lcd;
	u32 orig_cscr0;
	u32 fast_cscr0;

	/* Backlight & LCD sleep state (protected by bus_lock) */
	struct backlight_device *backlight;
	int bl_brightness;
	u8 bl_range;
	bool crtc_blanked;
	bool bl_blanked;
	bool lid_blanked;
	bool pm_blanked;
	bool panel_sleeping;

	/* Cached RGB565 buffers */
	u8 *primary_buf;	/* Clean primary plane RGB565 (without cursor) */
	u8 *stage;		/* Composited RGB565 (primary + cursor) */
	u8 *shadow;		/* Mirror of physical LCD GRAM */
	u32 rowbuf[LCD_W];	/* L1-cached scanline buffer for burst WC reads */

	/* Cursor state (protected by bus_lock) */
	bool cursor_visible;
	struct drm_rect cursor_dst;	/* Screen rect [x1..x2) x [y1..y2) */
	u32 cursor_src_x;
	u32 cursor_src_y;
	u32 cursor_w;
	u32 cursor_h;
	u32 cursor_argb[CURSOR_MAX_W * CURSOR_MAX_H];

	/* Accumulated damage for current atomic commit (protected by bus_lock) */
	bool has_dirty;
	struct drm_rect dirty_rect;

	struct mutex bus_lock;
	atomic_t flush_count;
	u32 last_flush_us;
	u32 last_lines;
};

static inline struct exword_drm_dev *drm_to_exword(struct drm_device *drm)
{
	return container_of(drm, struct exword_drm_dev, drm);
}

static inline void lcd_cmd(struct exword_drm_dev *exdev, u8 c)
{
	writel_relaxed(DC_BIT, exdev->gpio1 + RGPIO1_PCOR_OFF);
	dmb();
	writew_relaxed(c, exdev->lcd);
	dmb();
	writel_relaxed(DC_BIT, exdev->gpio1 + RGPIO1_PSOR_OFF);
	dmb();
}

static inline void lcd_data16(struct exword_drm_dev *exdev, u16 d)
{
	writew_relaxed(d, exdev->lcd);
	dmb();
}

static struct exword_drm_dev *exword_drm_instance;

static void exword_bl_set_range_gpio(struct exword_drm_dev *exdev, u8 range)
{
	if (range == 1) {
		writel_relaxed(BL_PTF4_BIT, exdev->gpio1 + RGPIO4_PTF_PSOR_OFF);
		if (exdev->gpio0)
			writel_relaxed(BL_PTB11_BIT, exdev->gpio0 + RGPIO0_PTB_PCOR_OFF);
	} else if (range >= 2) {
		writel_relaxed(BL_PTF4_BIT, exdev->gpio1 + RGPIO4_PTF_PCOR_OFF);
		if (exdev->gpio0)
			writel_relaxed(BL_PTB11_BIT, exdev->gpio0 + RGPIO0_PTB_PSOR_OFF);
	} else {
		writel_relaxed(BL_PTF4_BIT, exdev->gpio1 + RGPIO4_PTF_PCOR_OFF);
		if (exdev->gpio0)
			writel_relaxed(BL_PTB11_BIT, exdev->gpio0 + RGPIO0_PTB_PCOR_OFF);
	}
	dmb();
	exdev->bl_range = range;
}

static void exword_bl_decode(int brightness, u8 *wrdisbv, u8 *range)
{
	if (brightness <= 0) {
		*wrdisbv = 0;
		*range = 0;
	} else if (brightness <= 63) {
		*range = 0;
		*wrdisbv = (u8)(20 + ((brightness - 1) * 235) / 62);
	} else if (brightness <= 143) {
		*range = 1;
		*wrdisbv = (u8)(96 + ((brightness - 64) * 159) / 79);
	} else {
		if (brightness > EXWORD_BL_MAX)
			brightness = EXWORD_BL_MAX;
		*range = 2;
		/* Cap WRDISBV at 215 (stock max 198) to protect USB-only power rail */
		*wrdisbv = (u8)(128 + ((brightness - 144) * 87) / 111);
	}
}

static void exword_bl_apply_locked(struct exword_drm_dev *exdev, int brightness)
{
	u8 wrdisbv, new_range;
	u8 old_range = exdev->bl_range;

	exword_bl_decode(brightness, &wrdisbv, &new_range);

	/* Stock Casio anti-flicker ordering (0xfdce80..0xfdcf38) */
	if (new_range < old_range) {
		exword_bl_set_range_gpio(exdev, new_range);
		lcd_cmd(exdev, 0x51);
		lcd_data16(exdev, wrdisbv);
	} else if (new_range > old_range) {
		lcd_cmd(exdev, 0x51);
		lcd_data16(exdev, wrdisbv);
		udelay(400);
		exword_bl_set_range_gpio(exdev, new_range);
	} else {
		exword_bl_set_range_gpio(exdev, new_range);
		lcd_cmd(exdev, 0x51);
		lcd_data16(exdev, wrdisbv);
	}
}

static void lcd_push_rect_words(struct exword_drm_dev *exdev,
				const u8 *src_buf,
				unsigned int wx0, unsigned int wx1,
				unsigned int y0, unsigned int y1);
static void exword_flush_dirty_locked(struct exword_drm_dev *exdev);

static void exword_panel_update_power_locked(struct exword_drm_dev *exdev)
{
	bool want_sleep = exdev->crtc_blanked || exdev->bl_blanked ||
			  exdev->lid_blanked || exdev->pm_blanked;

	if (want_sleep && !exdev->panel_sleeping) {
		exword_bl_apply_locked(exdev, 0);
		lcd_cmd(exdev, 0x28);	/* DISPOFF */
		msleep(20);
		lcd_cmd(exdev, 0x10);	/* SLPIN */
		msleep(5);
		exdev->panel_sleeping = true;
	} else if (!want_sleep && exdev->panel_sleeping) {
		lcd_cmd(exdev, 0x11);	/* SLPOUT */
		msleep(120);
		lcd_cmd(exdev, 0x29);	/* DISPON */
		msleep(20);
		exdev->panel_sleeping = false;
		lcd_push_rect_words(exdev, exdev->shadow, 0, LCD_WORDS, 0, LCD_H);
		if (exdev->has_dirty)
			exword_flush_dirty_locked(exdev);
		exword_bl_apply_locked(exdev, exdev->bl_brightness);
	}
}

void exword_drm_panel_poweroff(void);
void exword_drm_panel_poweroff(void)
{
	struct exword_drm_dev *exdev = READ_ONCE(exword_drm_instance);

	if (!exdev)
		return;
	if (mutex_trylock(&exdev->bus_lock)) {
		exword_bl_apply_locked(exdev, 0);
		if (!exdev->panel_sleeping) {
			lcd_cmd(exdev, 0x28);
			mdelay(20);
			lcd_cmd(exdev, 0x10);
			mdelay(5);
			exdev->panel_sleeping = true;
		}
		mutex_unlock(&exdev->bus_lock);
	} else {
		/* Best-effort GPIO LED off if bus_lock is busy during emergency halt */
		exword_bl_set_range_gpio(exdev, 0);
	}
}
EXPORT_SYMBOL_GPL(exword_drm_panel_poweroff);

void exword_drm_set_lid_blank(bool closed);
void exword_drm_set_lid_blank(bool closed)
{
	struct exword_drm_dev *exdev = READ_ONCE(exword_drm_instance);

	if (!exdev)
		return;
	mutex_lock(&exdev->bus_lock);
	exdev->lid_blanked = closed;
	exword_panel_update_power_locked(exdev);
	mutex_unlock(&exdev->bus_lock);
}
EXPORT_SYMBOL_GPL(exword_drm_set_lid_blank);

static int exword_bl_update_status(struct backlight_device *bd)
{
	struct exword_drm_dev *exdev = bl_get_data(bd);
	int brightness = bd->props.brightness;
	bool blank = backlight_is_blank(bd);

	mutex_lock(&exdev->bus_lock);
	exdev->bl_brightness = clamp(brightness, 0, EXWORD_BL_MAX);
	exdev->bl_blanked = blank;
	exword_panel_update_power_locked(exdev);
	if (!exdev->panel_sleeping)
		exword_bl_apply_locked(exdev, exdev->bl_brightness);
	mutex_unlock(&exdev->bus_lock);
	return 0;
}

static int exword_bl_get_brightness(struct backlight_device *bd)
{
	struct exword_drm_dev *exdev = bl_get_data(bd);
	int val;

	mutex_lock(&exdev->bus_lock);
	val = exdev->panel_sleeping ? 0 : exdev->bl_brightness;
	mutex_unlock(&exdev->bus_lock);
	return val;
}

static const struct backlight_ops exword_bl_ops = {
	.update_status  = exword_bl_update_status,
	.get_brightness = exword_bl_get_brightness,
};

static void lcd_push_rect_words(struct exword_drm_dev *exdev,
				const u8 *src_buf,
				unsigned int wx0, unsigned int wx1,
				unsigned int y0, unsigned int y1)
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

	lcd_cmd(exdev, 0x2A);
	lcd_data16(exdev, xs >> 8);
	lcd_data16(exdev, xs & 0xFF);
	lcd_data16(exdev, xe >> 8);
	lcd_data16(exdev, xe & 0xFF);

	lcd_cmd(exdev, 0x2B);
	lcd_data16(exdev, y0 >> 8);
	lcd_data16(exdev, y0 & 0xFF);
	lcd_data16(exdev, ye >> 8);
	lcd_data16(exdev, ye & 0xFF);

	lcd_cmd(exdev, 0x2C);

	if (exdev->flexbus && exdev->fast_cscr0 != exdev->orig_cscr0) {
		dsb();
		writel(exdev->fast_cscr0, exdev->flexbus + FB_CSCR0_OFF);
		dsb();
	}

	if (wx0 == 0 && wx1 == LCD_WORDS) {
		const u32 *src = (const u32 *)(src_buf + y0 * LCD_STRIDE);
		unsigned int total = (y1 - y0) * LCD_WORDS;

		writesl(exdev->lcd, src, total);
		if (exdev->flexbus && exdev->fast_cscr0 != exdev->orig_cscr0) {
			dsb();
			writel(exdev->orig_cscr0, exdev->flexbus + FB_CSCR0_OFF);
			dsb();
		}
		memcpy(exdev->shadow + y0 * LCD_STRIDE, src, total * sizeof(u32));
	} else {
		for (y = y0; y < y1; y++) {
			const u32 *src = (const u32 *)(src_buf + y * LCD_STRIDE) + wx0;

			writesl(exdev->lcd, src, wwords);
		}
		if (exdev->flexbus && exdev->fast_cscr0 != exdev->orig_cscr0) {
			dsb();
			writel(exdev->orig_cscr0, exdev->flexbus + FB_CSCR0_OFF);
			dsb();
		}
		for (y = y0; y < y1; y++) {
			const u32 *src = (const u32 *)(src_buf + y * LCD_STRIDE) + wx0;
			u32 *dst = (u32 *)(exdev->shadow + y * LCD_STRIDE) + wx0;

			memcpy(dst, src, wwords * sizeof(u32));
		}
	}
}

static inline u16 xrgb8888_to_rgb565(u32 px)
{
	return (u16)(((px >> 8) & 0xF800u) |
		     ((px >> 5) & 0x07E0u) |
		     ((px >> 3) & 0x001Fu));
}

/* Pre-multiplied or straight ARGB8888 cursor over RGB565 pixel */
static inline u16 blend_argb_over_rgb565(u32 argb, u16 dst)
{
	u32 a = argb >> 24;

	if (a == 0)
		return dst;
	if (a == 255)
		return xrgb8888_to_rgb565(argb);

	{
		u32 inv = 255u - a;
		u32 dr = ((dst >> 11) & 0x1Fu) << 3;
		u32 dg = ((dst >> 5) & 0x3Fu) << 2;
		u32 db = (dst & 0x1Fu) << 3;
		/* Xorg ARGB cursors are premultiplied */
		u32 sr = (argb >> 16) & 0xFFu;
		u32 sg = (argb >> 8) & 0xFFu;
		u32 sb = argb & 0xFFu;
		u32 r = min(255u, sr + ((dr * inv) >> 8));
		u32 g = min(255u, sg + ((dg * inv) >> 8));
		u32 b = min(255u, sb + ((db * inv) >> 8));

		return (u16)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
	}
}

static void exword_mark_dirty_locked(struct exword_drm_dev *exdev,
				     const struct drm_rect *r)
{
	if (!r || r->x2 <= r->x1 || r->y2 <= r->y1)
		return;

	if (!exdev->has_dirty) {
		exdev->dirty_rect = *r;
		exdev->has_dirty = true;
	} else {
		if (r->x1 < exdev->dirty_rect.x1)
			exdev->dirty_rect.x1 = r->x1;
		if (r->y1 < exdev->dirty_rect.y1)
			exdev->dirty_rect.y1 = r->y1;
		if (r->x2 > exdev->dirty_rect.x2)
			exdev->dirty_rect.x2 = r->x2;
		if (r->y2 > exdev->dirty_rect.y2)
			exdev->dirty_rect.y2 = r->y2;
	}
}

/*
 * Composite primary_buf + cursor_argb into stage inside dirty_rect, diff
 * against shadow, and push only changed tight X/Y sub-rectangles over FlexBus.
 */
static void exword_flush_dirty_locked(struct exword_drm_dev *exdev)
{
	unsigned int x0, x1, y0, y1, wx0_c, wx1_c, y;
	unsigned int lines_pushed = 0;
	bool in_band = false;
	unsigned int band_y0 = 0, band_y1 = 0;
	unsigned int band_wx0 = LCD_WORDS, band_wx1 = 0;
	unsigned int gap = 0;
	ktime_t t0;

	const u8 *src_buf;
	bool cursor_hit = false;
	unsigned int cx0 = 0, cx1 = 0, cy0 = 0, cy1 = 0;

	if (!exdev->has_dirty || exdev->panel_sleeping)
		return;

	x0 = (unsigned int)max(0, exdev->dirty_rect.x1) & ~1u;
	x1 = min(LCD_W, ((unsigned int)exdev->dirty_rect.x2 + 1u) & ~1u);
	y0 = (unsigned int)max(0, exdev->dirty_rect.y1);
	y1 = min(LCD_H, (unsigned int)exdev->dirty_rect.y2);
	exdev->has_dirty = false;

	if (x1 <= x0 || y1 <= y0)
		return;

	t0 = ktime_get();
	wx0_c = x0 / 2u;
	wx1_c = x1 / 2u;

	if (exdev->cursor_visible) {
		cx0 = max(x0, (unsigned int)max(0, exdev->cursor_dst.x1));
		cx1 = min(x1, (unsigned int)min((int)LCD_W, exdev->cursor_dst.x2));
		cy0 = max(y0, (unsigned int)max(0, exdev->cursor_dst.y1));
		cy1 = min(y1, (unsigned int)min((int)LCD_H, exdev->cursor_dst.y2));
		cursor_hit = (cx1 > cx0 && cy1 > cy0);
	}

	if (cursor_hit) {
		/* Copy primary into stage and blend cursor inside dirty_rect */
		size_t row_bytes = (x1 - x0) * 2u;
		unsigned int cx, cy;

		if (x0 == 0 && x1 == LCD_W) {
			memcpy(exdev->stage + y0 * LCD_STRIDE,
			       exdev->primary_buf + y0 * LCD_STRIDE,
			       (y1 - y0) * LCD_STRIDE);
		} else {
			for (y = y0; y < y1; y++) {
				memcpy(exdev->stage + y * LCD_STRIDE + x0 * 2u,
				       exdev->primary_buf + y * LCD_STRIDE + x0 * 2u,
				       row_bytes);
			}
		}

		for (cy = cy0; cy < cy1; cy++) {
			u32 sy = exdev->cursor_src_y + (cy - exdev->cursor_dst.y1);
			u16 *dst_row = (u16 *)(exdev->stage + cy * LCD_STRIDE);

			if (sy >= exdev->cursor_h)
				continue;
			for (cx = cx0; cx < cx1; cx++) {
				u32 sx = exdev->cursor_src_x + (cx - exdev->cursor_dst.x1);
				u32 argb;

				if (sx >= exdev->cursor_w)
					continue;
				argb = exdev->cursor_argb[sy * CURSOR_MAX_W + sx];
				if (argb >> 24)
					dst_row[cx] = blend_argb_over_rgb565(argb, dst_row[cx]);
			}
		}
		src_buf = exdev->stage;
	} else {
		/* Zero-copy fast path: push directly from primary_buf */
		src_buf = exdev->primary_buf;
	}

	/* 3. Diff src_buf against shadow and push tight changed rects over FlexBus */
	for (y = y0; y < y1; y++) {
		const u32 *src = (const u32 *)(src_buf + y * LCD_STRIDE);
		const u32 *shd = (const u32 *)(exdev->shadow + y * LCD_STRIDE);
		unsigned int lx0, lx1;

		if (memcmp(src + wx0_c, shd + wx0_c,
			   (wx1_c - wx0_c) * sizeof(u32)) == 0) {
			if (in_band) {
				gap++;
				if (gap > LCD_BAND_SPLIT_GAP) {
					lcd_push_rect_words(exdev, src_buf, band_wx0, band_wx1,
							    band_y0, band_y1);
					lines_pushed += band_y1 - band_y0;
					in_band = false;
					gap = 0;
				}
			}
			continue;
		}

		lx0 = wx0_c;
		while (lx0 < wx1_c && src[lx0] == shd[lx0])
			lx0++;
		lx1 = wx1_c;
		while (lx1 > lx0 && src[lx1 - 1] == shd[lx1 - 1])
			lx1--;
		if (lx1 <= lx0)
			continue;

		if (!in_band) {
			in_band = true;
			band_y0 = y;
			band_y1 = y + 1;
			band_wx0 = lx0;
			band_wx1 = lx1;
			gap = 0;
		} else {
			band_y1 = y + 1;
			if (lx0 < band_wx0)
				band_wx0 = lx0;
			if (lx1 > band_wx1)
				band_wx1 = lx1;
			gap = 0;
		}
	}

	if (in_band) {
		lcd_push_rect_words(exdev, src_buf, band_wx0, band_wx1, band_y0, band_y1);
		lines_pushed += band_y1 - band_y0;
	}

	if (lines_pushed) {
		exdev->last_flush_us = (u32)ktime_to_us(ktime_sub(ktime_get(), t0));
		exdev->last_lines = lines_pushed;
		atomic_inc(&exdev->flush_count);
	}
}

/* ==================== Primary Plane ==================== */

static int exword_primary_atomic_check(struct drm_plane *plane,
				       struct drm_atomic_state *state)
{
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;

	if (!new_state->crtc)
		return 0;

	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);
	return drm_atomic_helper_check_plane_state(new_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING,
						   false, true);
}

static void exword_primary_atomic_update(struct drm_plane *plane,
					 struct drm_atomic_state *state)
{
	struct exword_drm_dev *exdev = drm_to_exword(plane->dev);
	struct drm_plane_state *old_state = drm_atomic_get_old_plane_state(state, plane);
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow_state = to_drm_shadow_plane_state(new_state);
	struct drm_framebuffer *fb = new_state->fb;
	const struct iosys_map *map = &shadow_state->data[0];
	struct drm_rect clip;
	unsigned int x0, x1, y0, y1, y;
	const u8 *src_base;
	int idx;

	if (!fb || !new_state->visible)
		return;
	if (!drm_dev_enter(&exdev->drm, &idx))
		return;
	if (!drm_atomic_helper_damage_merged(old_state, new_state, &clip))
		goto out_exit;
	if (iosys_map_is_null(map) || map->is_iomem)
		goto out_exit;

	x0 = (unsigned int)max(0, clip.x1) & ~1u;
	x1 = min(LCD_W, ((unsigned int)clip.x2 + 1u) & ~1u);
	y0 = (unsigned int)max(0, clip.y1);
	y1 = min(LCD_H, (unsigned int)clip.y2);
	if (x1 <= x0 || y1 <= y0)
		goto out_exit;

	if (drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE))
		goto out_exit;

	src_base = (const u8 *)map->vaddr + fb->offsets[0];

	mutex_lock(&exdev->bus_lock);

	if (fb->format->format == DRM_FORMAT_RGB565) {
		size_t row_bytes = (x1 - x0) * 2u;

		for (y = y0; y < y1; y++) {
			memcpy(exdev->primary_buf + y * LCD_STRIDE + x0 * 2u,
			       src_base + y * fb->pitches[0] + x0 * 2u,
			       row_bytes);
		}
	} else if (fb->format->format == DRM_FORMAT_XRGB8888) {
		size_t row_bytes = (x1 - x0) * 4u;
		unsigned int count = x1 - x0;
		unsigned int i;

		for (y = y0; y < y1; y++) {
			const u32 *s = exdev->rowbuf;
			u32 *d = (u32 *)(exdev->primary_buf + y * LCD_STRIDE + x0 * 2u);
			unsigned int n4 = count & ~3u;

			memcpy(exdev->rowbuf,
			       src_base + y * fb->pitches[0] + x0 * 4u,
			       row_bytes);

			for (i = 0; i < n4; i += 4) {
				u32 a = s[0], b = s[1], c = s[2], e = s[3];
				u32 p0 = ((a >> 8) & 0xF800u) | ((a >> 5) & 0x07E0u) | ((a >> 3) & 0x001Fu);
				u32 p1 = ((b >> 8) & 0xF800u) | ((b >> 5) & 0x07E0u) | ((b >> 3) & 0x001Fu);
				u32 p2 = ((c >> 8) & 0xF800u) | ((c >> 5) & 0x07E0u) | ((c >> 3) & 0x001Fu);
				u32 p3 = ((e >> 8) & 0xF800u) | ((e >> 5) & 0x07E0u) | ((e >> 3) & 0x001Fu);

				d[0] = p0 | (p1 << 16);
				d[1] = p2 | (p3 << 16);
				d += 2;
				s += 4;
			}
			for (; i < count; i += 2) {
				u32 p0 = xrgb8888_to_rgb565(s[0]);
				u32 p1 = xrgb8888_to_rgb565(s[1]);

				*d++ = p0 | (p1 << 16);
				s += 2;
			}
		}
	}

	clip.x1 = x0;
	clip.x2 = x1;
	clip.y1 = y0;
	clip.y2 = y1;
	exword_mark_dirty_locked(exdev, &clip);

	mutex_unlock(&exdev->bus_lock);
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);

out_exit:
	drm_dev_exit(idx);
}

static const struct drm_plane_helper_funcs exword_primary_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check  = exword_primary_atomic_check,
	.atomic_update = exword_primary_atomic_update,
};

/* ==================== Cursor Plane (64x64 ARGB8888) ==================== */

static int exword_cursor_atomic_check(struct drm_plane *plane,
				      struct drm_atomic_state *state)
{
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;

	if (!new_state->crtc)
		return 0;

	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);
	return drm_atomic_helper_check_plane_state(new_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING,
						   true, true);
}

static void exword_cursor_atomic_update(struct drm_plane *plane,
					struct drm_atomic_state *state)
{
	struct exword_drm_dev *exdev = drm_to_exword(plane->dev);
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow_state = to_drm_shadow_plane_state(new_state);
	struct drm_framebuffer *fb = new_state->fb;
	const struct iosys_map *map = &shadow_state->data[0];
	unsigned int w, h, y;
	const u8 *src_base;
	int idx;

	if (!drm_dev_enter(&exdev->drm, &idx))
		return;

	mutex_lock(&exdev->bus_lock);

	/* Erase previous cursor position */
	if (exdev->cursor_visible)
		exword_mark_dirty_locked(exdev, &exdev->cursor_dst);

	if (!fb || !new_state->visible || iosys_map_is_null(map) || map->is_iomem) {
		exdev->cursor_visible = false;
		mutex_unlock(&exdev->bus_lock);
		drm_dev_exit(idx);
		return;
	}

	w = min((unsigned int)fb->width, CURSOR_MAX_W);
	h = min((unsigned int)fb->height, CURSOR_MAX_H);

	if (drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE) == 0) {
		src_base = (const u8 *)map->vaddr + fb->offsets[0];
		for (y = 0; y < h; y++) {
			memcpy(&exdev->cursor_argb[y * CURSOR_MAX_W],
			       src_base + y * fb->pitches[0],
			       w * sizeof(u32));
		}
		drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
	}

	exdev->cursor_visible = true;
	exdev->cursor_dst = new_state->dst;
	exdev->cursor_src_x = new_state->src.x1 >> 16;
	exdev->cursor_src_y = new_state->src.y1 >> 16;
	exdev->cursor_w = w;
	exdev->cursor_h = h;

	/* Mark new cursor position dirty */
	exword_mark_dirty_locked(exdev, &exdev->cursor_dst);

	mutex_unlock(&exdev->bus_lock);
	drm_dev_exit(idx);
}

static void exword_cursor_atomic_disable(struct drm_plane *plane,
					 struct drm_atomic_state *state)
{
	struct exword_drm_dev *exdev = drm_to_exword(plane->dev);
	int idx;

	if (!drm_dev_enter(&exdev->drm, &idx))
		return;

	mutex_lock(&exdev->bus_lock);
	if (exdev->cursor_visible) {
		exword_mark_dirty_locked(exdev, &exdev->cursor_dst);
		exdev->cursor_visible = false;
	}
	mutex_unlock(&exdev->bus_lock);

	drm_dev_exit(idx);
}

static const struct drm_plane_helper_funcs exword_cursor_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check   = exword_cursor_atomic_check,
	.atomic_update  = exword_cursor_atomic_update,
	.atomic_disable = exword_cursor_atomic_disable,
};

static const struct drm_plane_funcs exword_plane_funcs = {
	.update_plane        = drm_atomic_helper_update_plane,
	.disable_plane       = drm_atomic_helper_disable_plane,
	.destroy             = drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
};

/* ==================== CRTC / Encoder / Connector ==================== */

static enum drm_mode_status
exword_crtc_mode_valid(struct drm_crtc *crtc,
		       const struct drm_display_mode *mode)
{
	struct exword_drm_dev *exdev = drm_to_exword(crtc->dev);

	return drm_crtc_helper_mode_valid_fixed(crtc, mode, &exdev->mode);
}

static void exword_crtc_atomic_flush(struct drm_crtc *crtc,
				     struct drm_atomic_state *state)
{
	struct exword_drm_dev *exdev = drm_to_exword(crtc->dev);
	struct drm_pending_vblank_event *event;
	int idx;

	if (crtc->state->active && drm_dev_enter(&exdev->drm, &idx)) {
		mutex_lock(&exdev->bus_lock);
		exword_flush_dirty_locked(exdev);
		mutex_unlock(&exdev->bus_lock);

		drm_dev_exit(idx);
	}

	/*
	 * No hardware vblank here (vblank is not initialised): complete any
	 * pending page-flip / commit event ourselves, otherwise userspace
	 * waits for the flip-complete event until it times out.  Must run on
	 * every path (inactive CRTC, unplugged device) so events never leak.
	 */
	event = crtc->state->event;
	if (event) {
		crtc->state->event = NULL;
		spin_lock_irq(&crtc->dev->event_lock);
		drm_crtc_send_vblank_event(crtc, event);
		spin_unlock_irq(&crtc->dev->event_lock);
	}
}

static void exword_crtc_atomic_enable(struct drm_crtc *crtc,
				      struct drm_atomic_state *state)
{
	struct exword_drm_dev *exdev = drm_to_exword(crtc->dev);
	struct drm_rect full = { 0, 0, LCD_W, LCD_H };
	int idx;

	if (!drm_dev_enter(&exdev->drm, &idx))
		return;

	mutex_lock(&exdev->bus_lock);
	exdev->crtc_blanked = false;
	exword_panel_update_power_locked(exdev);
	exword_mark_dirty_locked(exdev, &full);
	exword_flush_dirty_locked(exdev);
	mutex_unlock(&exdev->bus_lock);

	drm_dev_exit(idx);
}

static void exword_crtc_atomic_disable(struct drm_crtc *crtc,
				       struct drm_atomic_state *state)
{
	struct exword_drm_dev *exdev = drm_to_exword(crtc->dev);
	int idx;

	if (!drm_dev_enter(&exdev->drm, &idx))
		return;

	mutex_lock(&exdev->bus_lock);
	exdev->crtc_blanked = true;
	exword_panel_update_power_locked(exdev);
	mutex_unlock(&exdev->bus_lock);

	drm_dev_exit(idx);
}

static const struct drm_crtc_helper_funcs exword_crtc_helper_funcs = {
	.mode_valid     = exword_crtc_mode_valid,
	.atomic_flush   = exword_crtc_atomic_flush,
	.atomic_enable  = exword_crtc_atomic_enable,
	.atomic_disable = exword_crtc_atomic_disable,
};

static const struct drm_crtc_funcs exword_crtc_funcs = {
	.reset                  = drm_atomic_helper_crtc_reset,
	.destroy                = drm_crtc_cleanup,
	.set_config             = drm_atomic_helper_set_config,
	.page_flip              = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state   = drm_atomic_helper_crtc_destroy_state,
};

static int exword_connector_get_modes(struct drm_connector *connector)
{
	struct exword_drm_dev *exdev = drm_to_exword(connector->dev);

	return drm_connector_helper_get_modes_fixed(connector, &exdev->mode);
}

static const struct drm_connector_helper_funcs exword_connector_hfuncs = {
	.get_modes = exword_connector_get_modes,
};

static const struct drm_connector_funcs exword_connector_funcs = {
	.reset                  = drm_atomic_helper_connector_reset,
	.fill_modes             = drm_helper_probe_single_connector_modes,
	.destroy                = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state   = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs exword_mode_config_funcs = {
	.fb_create     = drm_gem_fb_create_with_dirty,
	.atomic_check  = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const uint32_t exword_primary_formats[] = {
	DRM_FORMAT_RGB565,
	DRM_FORMAT_XRGB8888,
};

static const uint32_t exword_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

static const uint64_t exword_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID,
};

static const struct drm_display_mode exword_fixed_mode = {
	DRM_SIMPLE_MODE(864, 480, 114, 63),
};

DEFINE_DRM_GEM_DMA_FOPS(exword_drm_fops);

static const struct drm_driver exword_drm_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops            = &exword_drm_fops,
	DRM_GEM_DMA_DRIVER_OPS_VMAP,
	.name            = "panel-mipi-dbi",
	.desc            = "CASIO EX-word DY890 FlexBus MIPI-DBI DRM",
	.date            = "20261206",
	.major           = 1,
	.minor           = 0,
};

static ssize_t fb_stats_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct exword_drm_dev *exdev = dev_get_drvdata(dev);

	if (!exdev)
		return -ENODEV;
	return sysfs_emit(buf, "%u %u %u\n",
			  (u32)atomic_read(&exdev->flush_count),
			  exdev->last_flush_us, exdev->last_lines);
}
static DEVICE_ATTR_RO(fb_stats);

static ssize_t fb_cscr_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct exword_drm_dev *exdev = dev_get_drvdata(dev);

	if (!exdev || !exdev->flexbus)
		return -ENODEV;
	return sysfs_emit(buf, "0x%08x (cmd=0x%08x)\n",
			  exdev->fast_cscr0, exdev->orig_cscr0);
}

static ssize_t fb_cscr_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct exword_drm_dev *exdev = dev_get_drvdata(dev);
	u32 val;
	int ret;

	if (!exdev || !exdev->flexbus)
		return -ENODEV;
	ret = kstrtou32(buf, 0, &val);
	if (ret)
		return ret;
	mutex_lock(&exdev->bus_lock);
	exdev->fast_cscr0 = val;
	mutex_unlock(&exdev->bus_lock);
	return count;
}
static DEVICE_ATTR_RW(fb_cscr);

static struct attribute *exword_drm_attrs[] = {
	&dev_attr_fb_stats.attr,
	&dev_attr_fb_cscr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(exword_drm);

static void exword_drm_free_bufs(struct drm_device *drm, void *res)
{
	struct exword_drm_dev *exdev = res;

	vfree(exdev->shadow);
	vfree(exdev->stage);
	vfree(exdev->primary_buf);
}

static int exword_drm_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exword_drm_dev *exdev;
	struct drm_device *drm;
	int ret;

	ret = dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	exdev = devm_drm_dev_alloc(dev, &exword_drm_driver,
				   struct exword_drm_dev, drm);
	if (IS_ERR(exdev))
		return PTR_ERR(exdev);

	drm = &exdev->drm;
	mutex_init(&exdev->bus_lock);

	exdev->gpio1   = devm_ioremap(dev, EXWORD_RGPIO1_PA, SZ_4K);
	exdev->gpio0   = devm_ioremap(dev, EXWORD_RGPIO0_PA, SZ_4K);
	exdev->flexbus = devm_ioremap(dev, EXWORD_FLEXBUS_PA, SZ_4K);
	exdev->lcd     = devm_ioremap(dev, EXWORD_LCD_PA, SZ_4K);
	if (!exdev->gpio1 || !exdev->lcd)
		return -ENOMEM;

	exdev->bl_brightness = EXWORD_BL_DEFAULT;
	exdev->bl_range = 2;

	/*
	 * Casio stock FB_CSCR0 (0x004c07c0: WS=1, BSTW=0, 23.2 MB/s) is already
	 * at the physical timing limit of the HX8398 MIPI-DBI panel (BSTW=1 drops
	 * every 2nd WR strobe; WS=0 causes RGB565 bit errors). Keep stock timing
	 * by default while allowing experimental overrides via fb_cscr sysfs.
	 */
	if (exdev->flexbus) {
		exdev->orig_cscr0 = readl(exdev->flexbus + FB_CSCR0_OFF);
		exdev->fast_cscr0 = exdev->orig_cscr0;
	}

	/* Freed when the last drm_device reference is dropped (vfree(NULL) is safe) */
	ret = drmm_add_action_or_reset(drm, exword_drm_free_bufs, exdev);
	if (ret)
		return ret;

	exdev->primary_buf = vzalloc(LCD_FB_SIZE);
	exdev->stage       = vzalloc(LCD_FB_SIZE);
	exdev->shadow      = vzalloc(LCD_FB_SIZE);
	if (!exdev->primary_buf || !exdev->stage || !exdev->shadow)
		return -ENOMEM;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;

	drm->mode_config.funcs = &exword_mode_config_funcs;
	drm->mode_config.min_width       = LCD_W;
	drm->mode_config.max_width       = LCD_W;
	drm->mode_config.min_height      = LCD_H;
	drm->mode_config.max_height      = LCD_H;
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.cursor_width    = CURSOR_MAX_W;
	drm->mode_config.cursor_height   = CURSOR_MAX_H;

	drm_mode_copy(&exdev->mode, &exword_fixed_mode);
	exdev->mode.clock = exdev->mode.htotal * exdev->mode.vtotal * 60 / 1000;

	/* Primary plane */
	ret = drm_universal_plane_init(drm, &exdev->primary_plane, 0,
				       &exword_plane_funcs,
				       exword_primary_formats,
				       ARRAY_SIZE(exword_primary_formats),
				       exword_modifiers,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&exdev->primary_plane, &exword_primary_helper_funcs);
	drm_plane_enable_fb_damage_clips(&exdev->primary_plane);

	/* Hardware-style cursor plane (64x64 ARGB8888) */
	ret = drm_universal_plane_init(drm, &exdev->cursor_plane, 0,
				       &exword_plane_funcs,
				       exword_cursor_formats,
				       ARRAY_SIZE(exword_cursor_formats),
				       exword_modifiers,
				       DRM_PLANE_TYPE_CURSOR, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&exdev->cursor_plane, &exword_cursor_helper_funcs);

	/* CRTC */
	ret = drm_crtc_init_with_planes(drm, &exdev->crtc,
					&exdev->primary_plane,
					&exdev->cursor_plane,
					&exword_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&exdev->crtc, &exword_crtc_helper_funcs);

	/* Encoder */
	exdev->encoder.possible_crtcs = drm_crtc_mask(&exdev->crtc);
	ret = drm_simple_encoder_init(drm, &exdev->encoder, DRM_MODE_ENCODER_NONE);
	if (ret)
		return ret;

	/* Connector */
	ret = drm_connector_init(drm, &exdev->connector,
				 &exword_connector_funcs,
				 DRM_MODE_CONNECTOR_DPI);
	if (ret)
		return ret;
	drm_connector_helper_add(&exdev->connector, &exword_connector_hfuncs);
	ret = drm_connector_attach_encoder(&exdev->connector, &exdev->encoder);
	if (ret)
		return ret;

	drm_mode_config_reset(drm);

	/* Take over FlexBus LCD cleanly from early exword_lcdcon */
	exword_lcdcon_handover();
	mutex_lock(&exdev->bus_lock);
	lcd_push_rect_words(exdev, exdev->primary_buf, 0, LCD_WORDS, 0, LCD_H);
	mutex_unlock(&exdev->bus_lock);

	platform_set_drvdata(pdev, exdev);
	WRITE_ONCE(exword_drm_instance, exdev);

	{
		struct backlight_properties bl_props = {
			.type = BACKLIGHT_RAW,
			.max_brightness = EXWORD_BL_MAX,
			.brightness = EXWORD_BL_DEFAULT,
			.power = FB_BLANK_UNBLANK,
		};

		exdev->backlight = backlight_device_register(
			"exword-backlight", dev, exdev, &exword_bl_ops, &bl_props);
		if (IS_ERR(exdev->backlight)) {
			dev_warn(dev, "backlight registration failed: %ld\n",
				 PTR_ERR(exdev->backlight));
			exdev->backlight = NULL;
		}
	}

	ret = drm_dev_register(drm, 0);
	if (ret)
		goto err_unreg_bl;

	drm_fbdev_dma_setup(drm, 16);

	dev_info(dev, "EX-word 864x480 FlexBus DRM/KMS ready (cmd=0x%08x burst=0x%08x, primary + 64x64 cursor)\n",
		 exdev->orig_cscr0, exdev->fast_cscr0);
	return 0;

err_unreg_bl:
	/* exdev is freed after probe fails; drop the global and the backlight */
	WRITE_ONCE(exword_drm_instance, NULL);
	if (exdev->backlight)
		backlight_device_unregister(exdev->backlight);
	return ret;
}

static void exword_drm_remove(struct platform_device *pdev)
{
	struct exword_drm_dev *exdev = platform_get_drvdata(pdev);

	WRITE_ONCE(exword_drm_instance, NULL);

	/* Stop sysfs/backlight users first; the callbacks need a live exdev */
	if (exdev->backlight)
		backlight_device_unregister(exdev->backlight);

	/*
	 * Shut the pipeline down before unplugging: after drm_dev_unplug()
	 * drm_dev_enter() fails and the CRTC disable (panel sleep) is skipped.
	 */
	drm_atomic_helper_shutdown(&exdev->drm);
	drm_dev_unplug(&exdev->drm);
	/* Buffers are released by the drmm action on the final drm_dev_put() */
}

static void exword_drm_shutdown(struct platform_device *pdev)
{
	struct exword_drm_dev *exdev = platform_get_drvdata(pdev);

	if (exdev)
		drm_atomic_helper_shutdown(&exdev->drm);
}

static int exword_drm_suspend(struct device *dev)
{
	struct exword_drm_dev *exdev = dev_get_drvdata(dev);

	if (!exdev)
		return 0;
	mutex_lock(&exdev->bus_lock);
	exdev->pm_blanked = true;
	exword_panel_update_power_locked(exdev);
	mutex_unlock(&exdev->bus_lock);
	return 0;
}

static int exword_drm_resume(struct device *dev)
{
	struct exword_drm_dev *exdev = dev_get_drvdata(dev);

	if (!exdev)
		return 0;
	mutex_lock(&exdev->bus_lock);
	exdev->pm_blanked = false;
	exword_panel_update_power_locked(exdev);
	mutex_unlock(&exdev->bus_lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(exword_drm_pm_ops,
				exword_drm_suspend, exword_drm_resume);

static const struct of_device_id exword_drm_of_match[] = {
	{ .compatible = "casio,exword-flexbus-lcd" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, exword_drm_of_match);

static struct platform_driver exword_drm_driver_plt = {
	.probe  = exword_drm_probe,
	.remove = exword_drm_remove,
	.shutdown = exword_drm_shutdown,
	.driver = {
		.name           = "exword-drm",
		.of_match_table = exword_drm_of_match,
		.dev_groups     = exword_drm_groups,
		.pm             = pm_sleep_ptr(&exword_drm_pm_ops),
	},
};
module_platform_driver(exword_drm_driver_plt);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CASIO EX-word DY890 FlexBus MIPI-DBI DRM/KMS Driver");
