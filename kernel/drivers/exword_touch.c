// SPDX-License-Identifier: GPL-2.0
/*
 * CASIO EX-word DY890 Resistive Touchscreen Driver (ROHM BU21029MUV on LPI2C1)
 *
 * Reverse-engineered from stock M4 TouchTask (0x1ffdbfd6) and A7 calibration
 * routines (0x6001e9cc):
 *   - Bus:        i.MX7ULP LPI2C1 @ 0x41035000 (PTA24=SCL, PTA25=SDA, ALT5)
 *                 PCC0_LPI2C1 @ 0x410260d4 (0x41000000: CGC=1, PCS=1)
 *   - Controller: ROHM BU21029MUV at 7-bit I2C address 0x40 (0x80 W / 0x81 R)
 *   - PENIRQ:     RGPIO0 PTB3 (0x4100f050 bit 3), active-low
 *   - M4 IRQ:     PCTLB_PCR3 (0x4104000c) cleared to 0 so M4 TouchTask does
 *                 not contend for LPI2C1
 *   - Factory calibration:
 *                 Stock M4 TCML @ 0x1ffea3f4 holds {x_min, y_min, x_scale,
 *                 y_scale} where px = ((raw - min) * 256) / scale for the
 *                 864x480 LCD (raw_y = word[0] >> 4, raw_x = word[1] >> 4).
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#define EXWORD_TOUCH_LCD_W		864
#define EXWORD_TOUCH_LCD_H		480
#define EXWORD_TOUCH_MAX_X		(EXWORD_TOUCH_LCD_W - 1)
#define EXWORD_TOUCH_MAX_Y		(EXWORD_TOUCH_LCD_H - 1)

/* i.MX7ULP M4-domain peripheral physical addresses */
#define EXWORD_PCC0_BASE		0x41026000U
#define EXWORD_PCC0_LPI2C1_OFF		0x0d4U
#define EXWORD_PCC0_LPI2C1_EN		0x41000000U
#define EXWORD_PCC0_CGC			BIT(30)

#define EXWORD_RGPIO0_BASE		0x4100f000U
#define EXWORD_RGPIO0_PTB_PDIR		0x050U
#define EXWORD_PENIRQ_BIT		BIT(3)

#define EXWORD_PCTLB_BASE		0x41040000U
#define EXWORD_PCTLB_PCR3		0x00cU
#define EXWORD_PCTLB_ISFR		0x0a0U

/* M4 TCML factory calibration struct (read-only snapshot during probe) */
#define EXWORD_M4_CAL_PAGE		0x1ffea000U
#define EXWORD_M4_CAL_OFF		0x3f4U

/* Fallback defaults observed on DY890 stock calibration */
#define EXWORD_CAL_DEF_XMIN		153
#define EXWORD_CAL_DEF_YMIN		222
#define EXWORD_CAL_DEF_XSCALE		1005
#define EXWORD_CAL_DEF_YSCALE		1930

/* LPI2C1 registers */
#define LPI2C_MCR			0x10U
#define LPI2C_MSR			0x14U
#define LPI2C_MIER			0x18U
#define LPI2C_MCFGR0			0x20U
#define LPI2C_MCFGR1			0x24U
#define LPI2C_MCFGR2			0x28U
#define LPI2C_MCFGR3			0x2cU
#define LPI2C_MCCR0			0x48U
#define LPI2C_MFCR			0x58U
#define LPI2C_MFSR			0x5cU
#define LPI2C_MTDR			0x60U
#define LPI2C_MRDR			0x70U

#define LPI2C_MCR_MEN			BIT(0)
#define LPI2C_MCR_RST			BIT(1)
#define LPI2C_MCR_RTF			BIT(8)
#define LPI2C_MCR_RRF			BIT(9)

#define LPI2C_MSR_SDF			BIT(9)
#define LPI2C_MSR_ERR_MASK		0x3c00U	/* NDF | ALF | FEF | PLTF */

#define LPI2C_MTDR_TX			0x000U
#define LPI2C_MTDR_RX			0x100U
#define LPI2C_MTDR_STOP			0x200U
#define LPI2C_MTDR_START		0x400U

/* ROHM BU21029MUV I2C 8-bit addresses and commands */
#define ROHM_I2C_ADDR_W			0x80U
#define ROHM_I2C_ADDR_R			0x81U
#define ROHM_CMD_WAIT_PENIRQ		0x80U
#define ROHM_CMD_MEASURE_XY		0x84U
#define ROHM_CMD_ENABLE_SENSING		0x8dU
#define ROHM_CMD_DUAL_SENSE		0xa8U

/* Polling intervals */
#define EXWORD_POLL_IDLE_MS		12
#define EXWORD_POLL_ACTIVE_MS		10
#define EXWORD_RELEASE_DEBOUNCE		2

struct exword_touch {
	struct device *dev;
	struct input_dev *input;
	struct delayed_work poll_work;
	struct mutex lock;

	void __iomem *i2c_base;
	void __iomem *pcc0_base;
	void __iomem *rgpio0_base;
	void __iomem *pctlb_base;

	/* Calibration: px = ((raw - min) * 256) / scale */
	s32 cal_xmin;
	s32 cal_ymin;
	s32 cal_xscale;
	s32 cal_yscale;
	s32 raw_xmax_limit;

	/* Runtime touch state */
	bool touching;
	int release_cnt;
	int i2c_err_cnt;
	int last_px;
	int last_py;
	u16 last_words[7];
	u16 last_raw_x;
	u16 last_raw_y;
};

static void exword_touch_update_limits(struct exword_touch *ts)
{
	s32 xmax_lcd = ts->cal_xmin + ((EXWORD_TOUCH_LCD_W * ts->cal_xscale) >> 8);
	/* Allow slight over-travel past right LCD bezel, reject far icon strip */
	ts->raw_xmax_limit = xmax_lcd + 140;
}

static bool exword_pen_is_down(struct exword_touch *ts)
{
	int i;

	/* Match stock M4 0x1ffdbcde: 5 consecutive active-low PTB3 samples */
	for (i = 0; i < 5; i++) {
		if (readl(ts->rgpio0_base + EXWORD_RGPIO0_PTB_PDIR) & EXWORD_PENIRQ_BIT)
			return false;
	}
	return true;
}

static void exword_lpi2c1_init(struct exword_touch *ts)
{
	void __iomem *i2c = ts->i2c_base;
	u32 val;
	int i;

	/* Ensure PCC0_LPI2C1 is clocked (matches M4 0x1ffd6ed4) */
	val = readl(ts->pcc0_base + EXWORD_PCC0_LPI2C1_OFF);
	if (!(val & EXWORD_PCC0_CGC)) {
		writel(EXWORD_PCC0_LPI2C1_EN, ts->pcc0_base + EXWORD_PCC0_LPI2C1_OFF);
		for (i = 0; i < 1000; i++) {
			if (readl(ts->pcc0_base + EXWORD_PCC0_LPI2C1_OFF) & EXWORD_PCC0_CGC)
				break;
			udelay(10);
		}
	}

	/* Software reset LPI2C1 */
	writel(readl(i2c + LPI2C_MCR) | LPI2C_MCR_RST, i2c + LPI2C_MCR);
	udelay(1000);
	writel(readl(i2c + LPI2C_MCR) & ~LPI2C_MCR_RST, i2c + LPI2C_MCR);
	for (i = 0; i < 1000; i++) {
		if (!(readl(i2c + LPI2C_MCR) & LPI2C_MCR_RST))
			break;
		udelay(10);
	}

	/* Stock M4 LPI2C1 timing & configuration */
	writel(0x00000000U, i2c + LPI2C_MCFGR0);
	writel(0x00000001U, i2c + LPI2C_MCFGR1);
	writel(0x00000000U, i2c + LPI2C_MCFGR2);
	writel(0x000b0000U, i2c + LPI2C_MCFGR3);
	writel(0x01040409U, i2c + LPI2C_MCCR0);
	writel(0x00000000U, i2c + LPI2C_MIER);
	writel(readl(i2c + LPI2C_MCR) | LPI2C_MCR_MEN, i2c + LPI2C_MCR);
	writel(0x00000000U, i2c + LPI2C_MFCR);
}

/*
 * All callers run in process context (probe / delayed work / PM), so sleep
 * between polls instead of busy-waiting. Spin briefly first for the common
 * fast case, then back off with usleep_range() so a stuck bus does not stall
 * the CPU for tens of ms.
 */
static inline void exword_lpi2c1_poll_delay(int i)
{
	if (i < 4)
		udelay(10);
	else
		usleep_range(50, 100);
}

static int exword_lpi2c1_check_err(struct exword_touch *ts)
{
	void __iomem *i2c = ts->i2c_base;
	u32 msr = readl(i2c + LPI2C_MSR);

	if (msr & LPI2C_MSR_ERR_MASK) {
		writel(msr & LPI2C_MSR_ERR_MASK, i2c + LPI2C_MSR);
		writel(readl(i2c + LPI2C_MCR) | LPI2C_MCR_RTF | LPI2C_MCR_RRF,
		       i2c + LPI2C_MCR);
		return -EIO;
	}
	return 0;
}

static int exword_lpi2c1_wait_tx_room(struct exword_touch *ts)
{
	void __iomem *i2c = ts->i2c_base;
	int i;

	for (i = 0; i < 300; i++) {
		if (exword_lpi2c1_check_err(ts) < 0)
			return -EIO;
		if ((readl(i2c + LPI2C_MFSR) & 0x7U) < 4U)
			return 0;
		exword_lpi2c1_poll_delay(i);
	}
	return -ETIMEDOUT;
}

static int exword_lpi2c1_wait_stop(struct exword_touch *ts)
{
	void __iomem *i2c = ts->i2c_base;
	int i;

	for (i = 0; i < 300; i++) {
		u32 msr;

		if (exword_lpi2c1_check_err(ts) < 0)
			return -EIO;
		msr = readl(i2c + LPI2C_MSR);
		if (msr & LPI2C_MSR_SDF) {
			writel(LPI2C_MSR_SDF, i2c + LPI2C_MSR);
			return 0;
		}
		exword_lpi2c1_poll_delay(i);
	}
	return -ETIMEDOUT;
}

static int __exword_lpi2c1_tx(struct exword_touch *ts, const u8 *buf, size_t len)
{
	void __iomem *i2c = ts->i2c_base;
	size_t i;
	int ret;

	writel(LPI2C_MSR_ERR_MASK | LPI2C_MSR_SDF, i2c + LPI2C_MSR);
	writel(readl(i2c + LPI2C_MCR) | LPI2C_MCR_RTF | LPI2C_MCR_RRF,
	       i2c + LPI2C_MCR);

	ret = exword_lpi2c1_wait_tx_room(ts);
	if (ret)
		return ret;
	writel(LPI2C_MTDR_START | ROHM_I2C_ADDR_W, i2c + LPI2C_MTDR);

	for (i = 0; i < len; i++) {
		ret = exword_lpi2c1_wait_tx_room(ts);
		if (ret)
			return ret;
		writel(LPI2C_MTDR_TX | buf[i], i2c + LPI2C_MTDR);
	}

	ret = exword_lpi2c1_wait_tx_room(ts);
	if (ret)
		return ret;
	writel(LPI2C_MTDR_STOP, i2c + LPI2C_MTDR);

	return exword_lpi2c1_wait_stop(ts);
}

static int __exword_lpi2c1_rx(struct exword_touch *ts, u8 *buf, size_t len)
{
	void __iomem *i2c = ts->i2c_base;
	size_t got = 0;
	int timeout = 600;
	int poll = 0;
	int ret;

	if (!len || len > 256)
		return -EINVAL;

	writel(LPI2C_MSR_ERR_MASK | LPI2C_MSR_SDF, i2c + LPI2C_MSR);
	writel(readl(i2c + LPI2C_MCR) | LPI2C_MCR_RTF | LPI2C_MCR_RRF,
	       i2c + LPI2C_MCR);

	ret = exword_lpi2c1_wait_tx_room(ts);
	if (ret)
		return ret;
	writel(LPI2C_MTDR_START | ROHM_I2C_ADDR_R, i2c + LPI2C_MTDR);

	ret = exword_lpi2c1_wait_tx_room(ts);
	if (ret)
		return ret;
	writel(LPI2C_MTDR_RX | (len - 1), i2c + LPI2C_MTDR);

	while (got < len && timeout-- > 0) {
		if (exword_lpi2c1_check_err(ts) < 0)
			return -EIO;
		if ((readl(i2c + LPI2C_MFSR) >> 16) & 0x7U) {
			buf[got++] = readl(i2c + LPI2C_MRDR) & 0xffU;
			continue;
		}
		exword_lpi2c1_poll_delay(poll++);
	}
	if (got < len)
		return -ETIMEDOUT;

	ret = exword_lpi2c1_wait_tx_room(ts);
	if (ret)
		return ret;
	writel(LPI2C_MTDR_STOP, i2c + LPI2C_MTDR);

	return exword_lpi2c1_wait_stop(ts);
}

/*
 * On error/timeout the master may still own the bus (e.g. after a NAK or a
 * stalled transfer). Drop any queued commands and issue a STOP so SDA/SCL
 * are released, then wait briefly for the stop to complete.
 */
static void exword_lpi2c1_abort(struct exword_touch *ts)
{
	void __iomem *i2c = ts->i2c_base;
	int i;

	writel(readl(i2c + LPI2C_MCR) | LPI2C_MCR_RTF | LPI2C_MCR_RRF,
	       i2c + LPI2C_MCR);
	writel(LPI2C_MSR_ERR_MASK | LPI2C_MSR_SDF, i2c + LPI2C_MSR);
	writel(LPI2C_MTDR_STOP, i2c + LPI2C_MTDR);

	for (i = 0; i < 40; i++) {
		if (readl(i2c + LPI2C_MSR) & LPI2C_MSR_SDF) {
			writel(LPI2C_MSR_SDF, i2c + LPI2C_MSR);
			break;
		}
		exword_lpi2c1_poll_delay(i);
	}
	writel(LPI2C_MSR_ERR_MASK, i2c + LPI2C_MSR);
}

static int exword_lpi2c1_tx(struct exword_touch *ts, const u8 *buf, size_t len)
{
	int ret = __exword_lpi2c1_tx(ts, buf, len);

	if (ret)
		exword_lpi2c1_abort(ts);
	return ret;
}

static int exword_lpi2c1_rx(struct exword_touch *ts, u8 *buf, size_t len)
{
	int ret = __exword_lpi2c1_rx(ts, buf, len);

	if (ret && ret != -EINVAL)
		exword_lpi2c1_abort(ts);
	return ret;
}

static int rohm_write_reg(struct exword_touch *ts, u8 page, u8 reg, u8 val,
			  bool sw_reset)
{
	u8 buf[2];

	buf[0] = ((reg & 0x0fU) << 3) | ((page & 0x01U) << 2) |
		 (sw_reset ? 0x02U : 0x00U);
	if (sw_reset)
		return exword_lpi2c1_tx(ts, buf, 1);

	buf[1] = val;
	return exword_lpi2c1_tx(ts, buf, 2);
}

static int rohm_read_reg(struct exword_touch *ts, u8 page, u8 reg, u8 *val)
{
	u8 ctrl = ((reg & 0x0fU) << 3) | ((page & 0x01U) << 2);
	int ret;

	ret = exword_lpi2c1_tx(ts, &ctrl, 1);
	if (ret)
		return ret;
	return exword_lpi2c1_rx(ts, val, 1);
}

static int rohm_send_cmd(struct exword_touch *ts, u8 cmd)
{
	return exword_lpi2c1_tx(ts, &cmd, 1);
}

static int rohm_hw_init(struct exword_touch *ts)
{
	u8 reg0b = 0;
	int ret;

	/* Exact register init sequence from stock M4 0x1ffdbd42 */
	ret = rohm_write_reg(ts, 0, 0x00, 0x00, true);
	if (ret)
		return ret;
	msleep(2);

	ret = rohm_write_reg(ts, 0, 0x00, 0x20, false);
	if (ret)
		return ret;
	ret = rohm_write_reg(ts, 0, 0x0c, 0x77, false);
	if (ret)
		return ret;
	ret = rohm_write_reg(ts, 0, 0x01, 0xa6, false);
	if (ret)
		return ret;
	ret = rohm_write_reg(ts, 0, 0x02, 0x4a, false);
	if (ret)
		return ret;
	ret = rohm_write_reg(ts, 1, 0x06, 0x01, false);
	if (ret)
		return ret;
	ret = rohm_read_reg(ts, 0, 0x0b, &reg0b);
	if (ret)
		return ret;
	ret = rohm_write_reg(ts, 0, 0x0b, (reg0b & 0x0fU) | 0x50U, false);
	if (ret)
		return ret;
	ret = rohm_send_cmd(ts, ROHM_CMD_ENABLE_SENSING);
	if (ret)
		return ret;
	return rohm_send_cmd(ts, ROHM_CMD_WAIT_PENIRQ);
}

static int rohm_read_xy(struct exword_touch *ts, u16 words[7])
{
	u8 raw[14];
	int i, ret;

	ret = rohm_send_cmd(ts, ROHM_CMD_MEASURE_XY);
	if (ret)
		return ret;

	ret = exword_lpi2c1_rx(ts, raw, sizeof(raw));
	if (ret)
		return ret;

	for (i = 0; i < 7; i++)
		words[i] = ((u16)raw[i * 2] << 8) | raw[i * 2 + 1];

	return 0;
}

static void exword_touch_poll(struct work_struct *work)
{
	struct exword_touch *ts = container_of(work, struct exword_touch,
					       poll_work.work);
	unsigned int next_ms = EXWORD_POLL_IDLE_MS;

	mutex_lock(&ts->lock);

	if (exword_pen_is_down(ts)) {
		u16 words[7];
		int ret;

		ts->release_cnt = 0;
		next_ms = EXWORD_POLL_ACTIVE_MS;

		ret = rohm_read_xy(ts, words);
		if (ret) {
			ts->i2c_err_cnt++;
			if (ts->i2c_err_cnt >= 3) {
				dev_warn_ratelimited(ts->dev,
					"LPI2C1 error %d, resetting controller\n", ret);
				exword_lpi2c1_init(ts);
				ts->i2c_err_cnt = 0;
			}
		} else if (exword_pen_is_down(ts)) {
			/*
			 * Re-checked PENIRQ after I2C read to reject lift-off
			 * glitches where resistive contact spikes right before
			 * release.
			 */
			u16 raw_y = words[0] >> 4;
			u16 raw_x = words[1] >> 4;

			ts->i2c_err_cnt = 0;
			memcpy(ts->last_words, words, sizeof(words));
			ts->last_raw_x = raw_x;
			ts->last_raw_y = raw_y;

			if (raw_x > 0 && raw_x < 0xfff &&
			    raw_y > 0 && raw_y < 0xfff &&
			    raw_x <= ts->raw_xmax_limit) {
				s32 px = ((s32)(raw_x - ts->cal_xmin) * 256) /
					 ts->cal_xscale;
				s32 py = ((s32)(raw_y - ts->cal_ymin) * 256) /
					 ts->cal_yscale;

				px = clamp(px, 0, EXWORD_TOUCH_MAX_X);
				py = clamp(py, 0, EXWORD_TOUCH_MAX_Y);

				/* Light jitter filter while dragging */
				if (ts->touching) {
					int dx = abs(px - ts->last_px);
					int dy = abs(py - ts->last_py);

					if (dx <= 1 && dy <= 1) {
						px = ts->last_px;
						py = ts->last_py;
					} else if (dx < 8 && dy < 8) {
						px = (px + ts->last_px) / 2;
						py = (py + ts->last_py) / 2;
					}
				}

				ts->last_px = px;
				ts->last_py = py;
				ts->touching = true;

				input_report_abs(ts->input, ABS_X, px);
				input_report_abs(ts->input, ABS_Y, py);
				input_report_key(ts->input, BTN_TOUCH, 1);
				input_sync(ts->input);
			}
		}
	} else if (ts->touching) {
		ts->release_cnt++;
		if (ts->release_cnt >= EXWORD_RELEASE_DEBOUNCE) {
			ts->touching = false;
			ts->release_cnt = 0;
			rohm_send_cmd(ts, ROHM_CMD_WAIT_PENIRQ);
			input_report_key(ts->input, BTN_TOUCH, 0);
			input_sync(ts->input);
		} else {
			next_ms = EXWORD_POLL_ACTIVE_MS;
		}
	}

	mutex_unlock(&ts->lock);

	schedule_delayed_work(&ts->poll_work, msecs_to_jiffies(next_ms));
}

static ssize_t calibration_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct exword_touch *ts = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&ts->lock);
	n = sysfs_emit(buf, "%d %d %d %d\n",
		       ts->cal_xmin, ts->cal_ymin,
		       ts->cal_xscale, ts->cal_yscale);
	mutex_unlock(&ts->lock);
	return n;
}

static ssize_t calibration_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct exword_touch *ts = dev_get_drvdata(dev);
	s32 xmin, ymin, xscale, yscale;

	if (sscanf(buf, "%d %d %d %d", &xmin, &ymin, &xscale, &yscale) != 4)
		return -EINVAL;
	if (xscale < 256 || xscale > 4096 || yscale < 256 || yscale > 8192)
		return -EINVAL;
	/* Same offset bounds as factory cal; keeps (raw - min) * 256 in s32 */
	if (xmin < -500 || xmin > 1000 || ymin < -500 || ymin > 1000)
		return -EINVAL;

	mutex_lock(&ts->lock);
	ts->cal_xmin = xmin;
	ts->cal_ymin = ymin;
	ts->cal_xscale = xscale;
	ts->cal_yscale = yscale;
	exword_touch_update_limits(ts);
	mutex_unlock(&ts->lock);

	return count;
}
static DEVICE_ATTR_RW(calibration);

static ssize_t raw_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct exword_touch *ts = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&ts->lock);
	n = sysfs_emit(buf,
		       "pen=%d raw=(%u,%u) px=(%d,%d) w=%04x,%04x,%04x,%04x,%04x,%04x,%04x\n",
		       exword_pen_is_down(ts) ? 1 : 0,
		       ts->last_raw_x, ts->last_raw_y,
		       ts->last_px, ts->last_py,
		       ts->last_words[0], ts->last_words[1],
		       ts->last_words[2], ts->last_words[3],
		       ts->last_words[4], ts->last_words[5],
		       ts->last_words[6]);
	mutex_unlock(&ts->lock);
	return n;
}
static DEVICE_ATTR_RO(raw);

static struct attribute *exword_touch_attrs[] = {
	&dev_attr_calibration.attr,
	&dev_attr_raw.attr,
	NULL,
};
ATTRIBUTE_GROUPS(exword_touch);

static void exword_touch_load_factory_cal(struct exword_touch *ts)
{
	void __iomem *cal_mem;
	s32 xmin, ymin, xscale, yscale;

	ts->cal_xmin = EXWORD_CAL_DEF_XMIN;
	ts->cal_ymin = EXWORD_CAL_DEF_YMIN;
	ts->cal_xscale = EXWORD_CAL_DEF_XSCALE;
	ts->cal_yscale = EXWORD_CAL_DEF_YSCALE;

	cal_mem = ioremap(EXWORD_M4_CAL_PAGE, PAGE_SIZE);
	if (cal_mem) {
		xmin = (s32)readl(cal_mem + EXWORD_M4_CAL_OFF + 0x00);
		ymin = (s32)readl(cal_mem + EXWORD_M4_CAL_OFF + 0x04);
		xscale = (s32)readl(cal_mem + EXWORD_M4_CAL_OFF + 0x08);
		yscale = (s32)readl(cal_mem + EXWORD_M4_CAL_OFF + 0x0c);
		iounmap(cal_mem);

		if (xmin >= -500 && xmin <= 1000 &&
		    ymin >= -500 && ymin <= 1000 &&
		    xscale >= 500 && xscale <= 2000 &&
		    yscale >= 1000 && yscale <= 4000) {
			ts->cal_xmin = xmin;
			ts->cal_ymin = ymin;
			ts->cal_xscale = xscale;
			ts->cal_yscale = yscale;
			dev_info(ts->dev,
				 "loaded stock M4 factory calibration: xmin=%d ymin=%d xscale=%d yscale=%d\n",
				 xmin, ymin, xscale, yscale);
		} else {
			dev_info(ts->dev,
				 "using default calibration (M4 TCML values out of range: %d,%d,%d,%d)\n",
				 xmin, ymin, xscale, yscale);
		}
	} else {
		dev_warn(ts->dev, "cannot map M4 TCML, using default calibration\n");
	}

	exword_touch_update_limits(ts);
}

static int exword_touch_probe(struct platform_device *pdev)
{
	struct exword_touch *ts;
	struct input_dev *input;
	u8 reg00 = 0, reg0b = 0;
	int ret;

	ts = devm_kzalloc(&pdev->dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->dev = &pdev->dev;
	mutex_init(&ts->lock);
	INIT_DELAYED_WORK(&ts->poll_work, exword_touch_poll);
	platform_set_drvdata(pdev, ts);

	ts->i2c_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(ts->i2c_base))
		return PTR_ERR(ts->i2c_base);

	ts->pcc0_base = devm_ioremap(&pdev->dev, EXWORD_PCC0_BASE, PAGE_SIZE);
	ts->rgpio0_base = devm_ioremap(&pdev->dev, EXWORD_RGPIO0_BASE, PAGE_SIZE);
	ts->pctlb_base = devm_ioremap(&pdev->dev, EXWORD_PCTLB_BASE, PAGE_SIZE);
	if (!ts->pcc0_base || !ts->rgpio0_base || !ts->pctlb_base)
		return -ENOMEM;

	/* Suppress M4 PTB3 PENIRQ interrupt so M4 TouchTask yields LPI2C1 */
	writel(0x00000000U, ts->pctlb_base + EXWORD_PCTLB_PCR3);
	writel(EXWORD_PENIRQ_BIT, ts->pctlb_base + EXWORD_PCTLB_ISFR);
	udelay(1000);

	/* Ensure LPI2C1 is clocked and enabled */
	if (!(readl(ts->pcc0_base + EXWORD_PCC0_LPI2C1_OFF) & EXWORD_PCC0_CGC) ||
	    !(readl(ts->i2c_base + LPI2C_MCR) & LPI2C_MCR_MEN)) {
		exword_lpi2c1_init(ts);
	}

	/* Probe ROHM BU21029MUV on LPI2C1 addr 0x40 */
	ret = rohm_read_reg(ts, 0, 0x00, &reg00);
	if (ret) {
		exword_lpi2c1_init(ts);
		ret = rohm_read_reg(ts, 0, 0x00, &reg00);
	}
	if (ret) {
		dev_err(&pdev->dev, "ROHM BU21029MUV not responding on LPI2C1: %d\n", ret);
		return ret;
	}

	if (reg00 != 0x20) {
		ret = rohm_hw_init(ts);
		if (ret) {
			dev_err(&pdev->dev, "ROHM BU21029MUV init failed: %d\n", ret);
			return ret;
		}
	} else {
		rohm_send_cmd(ts, ROHM_CMD_WAIT_PENIRQ);
	}
	rohm_read_reg(ts, 0, 0x0b, &reg0b);

	exword_touch_load_factory_cal(ts);

	input = devm_input_allocate_device(&pdev->dev);
	if (!input)
		return -ENOMEM;

	input->name = "CASIO EX-word ROHM Touchscreen";
	input->phys = "exword/touch0";
	input->id.bustype = BUS_I2C;
	input->dev.parent = &pdev->dev;

	input_set_capability(input, EV_KEY, BTN_TOUCH);
	input_set_abs_params(input, ABS_X, 0, EXWORD_TOUCH_MAX_X, 0, 0);
	input_set_abs_params(input, ABS_Y, 0, EXWORD_TOUCH_MAX_Y, 0, 0);
	__set_bit(INPUT_PROP_DIRECT, input->propbit);

	ret = input_register_device(input);
	if (ret)
		return ret;

	ts->input = input;

	schedule_delayed_work(&ts->poll_work, msecs_to_jiffies(EXWORD_POLL_IDLE_MS));

	dev_info(&pdev->dev,
		 "ROHM BU21029MUV touchscreen ready (reg00=0x%02x reg0b=0x%02x, %dx%d)\n",
		 reg00, reg0b, EXWORD_TOUCH_LCD_W, EXWORD_TOUCH_LCD_H);

	return 0;
}

static void exword_touch_remove(struct platform_device *pdev)
{
	struct exword_touch *ts = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&ts->poll_work);
}

/* The poll work runs on system_wq: keep it off LPI2C while the system sleeps */
static int exword_touch_suspend(struct device *dev)
{
	struct exword_touch *ts = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&ts->poll_work);
	mutex_lock(&ts->lock);
	if (ts->touching) {
		ts->touching = false;
		input_report_key(ts->input, BTN_TOUCH, 0);
		input_sync(ts->input);
	}
	ts->release_cnt = 0;
	mutex_unlock(&ts->lock);
	return 0;
}

static int exword_touch_resume(struct device *dev)
{
	struct exword_touch *ts = dev_get_drvdata(dev);

	schedule_delayed_work(&ts->poll_work, msecs_to_jiffies(EXWORD_POLL_IDLE_MS));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(exword_touch_pm_ops,
				exword_touch_suspend, exword_touch_resume);

static const struct of_device_id exword_touch_of_match[] = {
	{ .compatible = "casio,exword-touch" },
	{ }
};
MODULE_DEVICE_TABLE(of, exword_touch_of_match);

static struct platform_driver exword_touch_driver = {
	.probe = exword_touch_probe,
	.remove = exword_touch_remove,
	.driver = {
		.name = "exword-touch",
		.of_match_table = exword_touch_of_match,
		.dev_groups = exword_touch_groups,
		.pm = pm_sleep_ptr(&exword_touch_pm_ops),
	},
};
module_platform_driver(exword_touch_driver);

MODULE_DESCRIPTION("CASIO EX-word DY890 ROHM BU21029MUV Touchscreen Driver");
MODULE_LICENSE("GPL");
