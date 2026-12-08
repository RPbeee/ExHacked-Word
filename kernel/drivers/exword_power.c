// SPDX-License-Identifier: GPL-2.0
/*
 * exword_power.c - Battery voltage/capacity & USB VBUS power_supply driver
 * for CASIO EX-word DY890 (NXP i.MX 7ULP).
 *
 * Verified hardware map from stock DY890 A7 + M4 firmware:
 *   - Battery ADC: LPADC1 @ 0x410AD000, channel 13 (PTB12, IOMUXC0 +0xB0 = 0)
 *                  PCC1_ADC1 @ 0x410B20B4 = 0x41000000 (CGC | PCS=1 SOSC 24MHz)
 *                  CFG=0x80000010, TCTRL0=0x01000000, CMDL1=0x0000200D,
 *                  CMDH1=0x00020200 (3 samples), drop min + avg top 2 + >>2
 *                  -> exact Casio 10-bit ADC value (0..1023, VREF=3.3V).
 *   - USB VBUS:    RGPIO0 PTB19 @ 0x4100F050 bit 19 (1 = USB powered, 0 = battery).
 *   - Battery:     2x AA cells (Alkaline or Ni-MH/Eneloop; NOT rechargeable via USB).
 *                  Remove-battery threshold: raw_adc10 < 286 (0x11e, ~0.92V).
 *                  Casio cutoff/low/good thresholds (0x60163504):
 *                    Alkaline: 598 / 640 / 726
 *                    Ni-MH:    598 / 655 / 703
 *
 * Suspend to RAM (echo mem > /sys/power/state):
 *   The Power key (PTB6, row PTB2 driven LOW) and the lid Hall sensor (PTB7)
 *   are M4-domain pins; A7's GIC never sees them. Instead of handing them back
 *   to M4 (which resets the system on key/lid events), .enter() parks the A7
 *   in SMC1 STOP (STOPM=STOP, PSTOPO=PSTOP1: system + bus clocks gated, same
 *   mode as mainline cpuidle-imx7ulp) and arms the suspended TPM5 clockevent
 *   channel for a 50 ms wakeup. Each wakeup samples PTB6/PTB7 in a few us and
 *   re-enters STOP unless the Power key was pressed or the lid was opened.
 *   cpufreq has already parked the A7 on 48 MHz FIRC in RUN (1.00 V).
 *
 * Exposes standard Linux power_supply sysfs nodes:
 *   /sys/class/power_supply/exword-usb/      (type=USB, online=0|1)
 *   /sys/class/power_supply/exword-battery/  (type=Battery, present, status,
 *                                             voltage_now, capacity, capacity_level,
 *                                             technology, raw_adc, battery_type)
 */
#include <linux/bcd.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/rtc.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include <asm/proc-fns.h>

void __weak exword_drm_panel_poweroff(void) { }
void __weak exword_kbd_prepare_poweroff(void) { }

/* Hardware physical addresses */
#define RGPIO0_PA        0x4100F000UL /* PTB @ +0x40, PDIR @ +0x50, PTB19 = bit 19 */
#define SEMA42_0_PA      0x4101B000UL /* GATE0 @ +0x00 (8-bit access; 2 = A7 lock) */
#define WDOG0_PA         0x41025000UL /* M4/System Watchdog (full-chip warm reset) */
#define PCC0_PA          0x41026000UL /* PCC0_WDOG0 @ +0xA8 */
#define IOMUXC0_PA       0x4103D000UL /* PTB12 @ +0xB0 */
#define SIM_M4_PA        0x410A3000UL /* SIM_M4 / PMC0 reset control @ +0x00 */
#define LPADC1_PA        0x410AD000UL
#define PCC1_PA          0x410B2000UL /* PCC1_ADC1 @ +0xB4 */
#define MUB_PA           0x40220000UL /* MU_B TR2=+0x28, TR3=+0x2C, SR=+0x60, CR=+0x64 */
#define WDOG1_PA         0x403D0000UL /* A7 Watchdog (fallback reset) */
#define SCG1_PA          0x403E0000UL /* A7 SCG1 (CSR=+0x10, RCCR=+0x14, HCCR=+0x1C) */
#define PCC2_PA          0x403F0000UL /* PCC2_WDOG1 @ +0xF4 */
#define PMC1_PA          0x40400000UL /* A7 PMC1 (+0x14 VLPS ctrl) */
#define SMC1_PA          0x40410000UL /* A7 SMC1 (PMPROT=+0x08, PMCTRL=+0x10, PMSTAT=+0x18) */
#define BOOT_SRAM_PA     0x20007000UL /* Casio shared boot magic @ +0x810 (0x20007810) */

/* M4 MU channel 2 RPC shared slot pool (0x2f028000, 32 x 72-byte slots) */
#define MU_SLOTS_PA      0x2F028000UL
#define MU_SLOT_COUNT    32u
#define MU_SLOT_SIZE     72u
#define MU_SLOT_STATUS   4u
#define MU_SLOT_OWNER    8u
#define MU_SLOT_LENGTH   9u
#define MU_SLOT_CHANNEL  10u
#define MU_SLOT_FLAGS    11u
#define MU_SLOT_PAYLOAD  12u
#define MU_SLOT_FREE     0xFFu
#define MU_CMD_POWEROFF  0x8003u
#define MU_CMD_PMIC_SET  0xA804u
#define MU_CMD_RTC_SET   0xB003u
#define MU_CMD_RTC_GET   0xB004u

#define BOOT_MAGIC_OFF   0x810u
#define BOOT_MAGIC_NORM  0x0000CA00u  /* Normal Casio EX-word boot */
#define BOOT_MAGIC_TEST  0x0000CA07u  /* Direct boot into TEST MENU (no key combo!) */
#define PCC0_WDOG0_OFF   0xA8u
#define PCC2_WDOG1_OFF   0xF4u
#define MUB_TR2_OFF      0x28u
#define MUB_TR3_OFF      0x2Cu
#define MUB_SR_OFF       0x60u
#define MUB_CR_OFF       0x64u
#define MUB_SR_TE3       BIT(20)
#define MUB_SR_TE2       BIT(21)
#define MUB_POWEROFF_MAGIC 0x40CA55AAu

#define PTB_PDOR_OFF     0x40u
#define PTB_PSOR_OFF     0x44u
#define PTB_PCOR_OFF     0x48u
#define PTB_PDIR_OFF     0x50u
#define PTB6_PWR_BIT     BIT(6)   /* Power key column, LOW = pressed (row PTB2 LOW) */
#define PTB7_LID_BIT     BIT(7)   /* Hall sensor, HIGH = lid open */
#define PTB11_BL_BIT     BIT(11)
#define PTB12_MUX_OFF    0xB0u
#define PCC1_ADC1_OFF    0xB4u

/* LPADC1 registers (offset from 0x410AD000) */
#define LPADC_CTRL       0x010u
#define LPADC_STAT       0x014u
#define LPADC_IE         0x018u
#define LPADC_DE         0x01Cu
#define LPADC_CFG        0x024u
#define LPADC_FCTRL      0x030u
#define LPADC_SWTRIG     0x034u
#define LPADC_TCTRL0     0x0C0u
#define LPADC_CMDL1      0x100u
#define LPADC_CMDH1      0x104u
#define LPADC_RESFIFO    0x300u

/* SMC1 PMCTRL fields (RUNM @ 9:8 is the CCF "arm" mux, left untouched) */
#define SMC1_PMCTRL_OFF      0x10u
#define SMC1_PMSTAT_OFF      0x18u
#define SMC1_STOPM_MASK      GENMASK(2, 0)
#define SMC1_PSTOPO_MASK     GENMASK(17, 16)
#define SMC1_PSTOPO_PSTOP1   (1u << 16)  /* STOP: system + bus clocks gated */

/* TPM (timer-imx-tpm.c layout) used as the suspend wakeup tick */
#define TPM_SC               0x10u
#define TPM_CNT              0x14u
#define TPM_MOD              0x18u
#define TPM_STATUS           0x1Cu
#define TPM_STATUS_CH0F      BIT(0)
#define TPM_C0SC             0x20u
#define TPM_C0SC_CHIE        BIT(6)
#define TPM_C0SC_MODE_MASK   0x3Cu
#define TPM_C0SC_SW_COMPARE  (0x4u << 2)
#define TPM_C0V              0x24u

#define SUSPEND_POLL_MS      50u
#define PWR_KEY_SAMPLES      1u   /* one 50 ms sample already spans contact bounce */
#define LID_SAMPLES          2u   /* Hall output near threshold: require 100 ms */

enum exword_wake_reason {
	WAKE_NONE = 0,
	WAKE_POWER_KEY,
	WAKE_LID_OPEN,
	WAKE_NO_TIMER,
	WAKE_IRQ,
};

/* Calibration & thresholds (verified against stock 0x60163504 & 0x6005d788) */
#define LPADC_VREF_UV        3300000u  /* 3.300 V reference */
#define BATT_PRESENT_ADC10   286u      /* 0x11e (~0.92V): below = no batteries */
#define POLL_INTERVAL_MS     2000u
#define CACHE_MAX_AGE_MS     500u

/*
 * Low-battery protection. Same value as the Casio cutoff / CAPACITY_LEVEL_CRITICAL
 * (adc10 598, ~1.93V = 0.96V/cell). NOTE: not verified on hardware under load;
 * the value may need tuning. Requires LOWBATT_SHUTDOWN_SAMPLES consecutive
 * polls (x POLL_INTERVAL_MS) below the threshold while on battery, so a single
 * noisy/load-sagged sample cannot trigger shutdown. USB power resets the count.
 */
#define BATT_CRITICAL_ADC10        598u
#define LOWBATT_SHUTDOWN_SAMPLES   5u
#define LOWBATT_FORCE_DELAY_MS     20000

enum exword_batt_chem {
	CHEM_ALKALINE = 0,
	CHEM_NIMH     = 1,
};

struct adc_pct_point {
	u16 adc10;
	u8 pct;
};

/* Piecewise-linear discharge curves anchored to stock Casio 0x60163504 thresholds */
static const struct adc_pct_point curve_alkaline[] = {
	{ 598,   0 }, /* ~1.93V (0.96V/cell) Casio cutoff */
	{ 640,  15 }, /* ~2.06V (1.03V/cell) Casio Level 1 */
	{ 726,  45 }, /* ~2.34V (1.17V/cell) Casio Level 2 */
	{ 820,  75 }, /* ~2.64V (1.32V/cell) */
	{ 930, 100 }, /* ~3.00V (1.50V/cell) fresh 2x AA alkaline */
};

static const struct adc_pct_point curve_nimh[] = {
	{ 598,   0 }, /* ~1.93V (0.96V/cell) Casio cutoff */
	{ 655,  15 }, /* ~2.11V (1.06V/cell) Casio Eneloop Level 1 */
	{ 703,  35 }, /* ~2.27V (1.13V/cell) Casio Eneloop Level 2 */
	{ 755,  70 }, /* ~2.43V (1.22V/cell) Ni-MH plateau */
	{ 820, 100 }, /* ~2.64V (1.32V/cell) freshly charged 2x AA Ni-MH */
};

struct exword_power {
	struct device *dev;
	void __iomem *rgpio0;
	void __iomem *iomuxc0;
	void __iomem *lpadc1;
	void __iomem *pcc1;
	void __iomem *sema42;
	void __iomem *wdog0;
	void __iomem *pcc0;
	void __iomem *sim_m4;
	void __iomem *mub;
	void __iomem *wdog1;
	void __iomem *scg1;
	void __iomem *pcc2;
	void __iomem *pmc1;
	void __iomem *smc1;
	void __iomem *boot_sram;
	void __iomem *tpm;          /* TPM5 clockevent, borrowed during .enter() */
	u32 tpm_ticks_per_ms;

	struct power_supply *psy_batt;
	struct power_supply *psy_usb;
	struct rtc_device *rtc;
	struct notifier_block restart_nb;
	struct delayed_work poll_work;
	struct mutex lock;

	enum exword_batt_chem chem;
	u32 reboot_magic;
	unsigned long last_sample;
	bool valid;
	bool usb_online;
	bool batt_present;
	u16 raw_adc12;
	u16 raw_adc10;
	int voltage_uv;
	int capacity;

	unsigned int lowbatt_count;
	bool lowbatt_shutdown;

	enum exword_wake_reason wake_reason;
	unsigned int suspend_polls;
};

static int interpolate_capacity(u16 adc10, const struct adc_pct_point *pts, size_t n)
{
	size_t i;

	if (adc10 <= pts[0].adc10)
		return pts[0].pct;
	if (adc10 >= pts[n - 1].adc10)
		return pts[n - 1].pct;

	for (i = 1; i < n; i++) {
		if (adc10 <= pts[i].adc10) {
			u32 dx = pts[i].adc10 - pts[i - 1].adc10;
			u32 dy = pts[i].pct - pts[i - 1].pct;
			u32 off = adc10 - pts[i - 1].adc10;
			return pts[i - 1].pct + (int)((off * dy + dx / 2u) / dx);
		}
	}
	return 100;
}

static bool exword_read_usb_online(struct exword_power *ep)
{
	return !!(readl_relaxed(ep->rgpio0 + PTB_PDIR_OFF) & BIT(19));
}

/*
 * Direct LPADC1 channel 13 (PTB12) 3-sample burst read matching M4 0x1ffd8e70..0x1ffd9330.
 * Returns 0 on success and populates *adc12_out (0..4095) and *adc10_out (0..1023).
 */
static int exword_read_lpadc1(struct exword_power *ep, u16 *adc12_out, u16 *adc10_out)
{
	void __iomem *adc = ep->lpadc1;
	u16 s[3] = { 0, 0, 0 };
	int tries, got = 0;
	u16 a, b, avg12;

	/* Ensure PCC1_ADC1 is clocked (0x41000000 = CGC | PCS=1 SOSC 24MHz) */
	if (!(readl_relaxed(ep->pcc1 + PCC1_ADC1_OFF) & BIT(30))) {
		writel_relaxed(0x41000000u, ep->pcc1 + PCC1_ADC1_OFF);
		for (tries = 1000; tries > 0; tries--) {
			if (readl_relaxed(ep->pcc1 + PCC1_ADC1_OFF) & BIT(30))
				break;
			udelay(2);
		}
		if (!tries)
			return -ETIMEDOUT;
	}

	/* Ensure PTB12 is muxed to ALT0 (analog ADC1_CH13, no pull) */
	if (readl_relaxed(ep->iomuxc0 + PTB12_MUX_OFF) != 0u)
		writel_relaxed(0x00000000u, ep->iomuxc0 + PTB12_MUX_OFF);

	/* Wait for any prior conversion to go idle */
	for (tries = 1000; tries > 0; tries--) {
		u32 st = readl_relaxed(adc + LPADC_STAT);
		if (!(st & 0x0F000000u) && !(st & BIT(8)))
			break;
		udelay(10);
	}

	/* Reset FIFO cleanly before enabling */
	writel_relaxed(0x00000100u, adc + LPADC_CTRL); /* RSTFIFO */
	writel_relaxed(0x00000001u, adc + LPADC_CTRL); /* ADCEN */
	writel_relaxed(0x00000000u, adc + LPADC_DE);
	writel_relaxed(0x00000000u, adc + LPADC_IE);   /* polling, never interrupt M4 */
	writel_relaxed(0x80000010u, adc + LPADC_CFG);  /* exact M4 PWREN | PWRSEL */
	writel_relaxed(0x00020000u, adc + LPADC_FCTRL);/* FWMARK=2 -> RDY at 3 samples */
	writel_relaxed(0x01000000u, adc + LPADC_TCTRL0);/* TCMD=1 */
	writel_relaxed(0x0000200Du, adc + LPADC_CMDL1);/* ADCH=13, CSCALE=1 (full scale) */
	writel_relaxed(0x00020200u, adc + LPADC_CMDH1);/* LOOP=2 (3 samples), STS=2 */
	dsb();

	/* Trigger software conversion */
	writel_relaxed(0x00000001u, adc + LPADC_SWTRIG);
	dsb();

	/* Wait for FIFO ready (STAT bit 0 = RDY) */
	for (tries = 5000; tries > 0; tries--) {
		if (readl_relaxed(adc + LPADC_STAT) & BIT(0))
			break;
		udelay(10);
	}
	if (!tries) {
		writel_relaxed(0x00000002u, adc + LPADC_CTRL);
		writel_relaxed(0x00000000u, adc + LPADC_CTRL);
		return -ETIMEDOUT;
	}

	for (tries = 0; tries < 3; tries++) {
		u32 r = readl_relaxed(adc + LPADC_RESFIFO);
		if (r & BIT(31))
			s[got++] = (u16)((r >> 3) & 0xFFFu);
	}

	/* Power down LPADC1 between reads (matches M4 0x1ffd90b0, keeps PCC1 clocked) */
	writel_relaxed(0x00000002u, adc + LPADC_CTRL);
	writel_relaxed(0x00000000u, adc + LPADC_CTRL);
	udelay(50);
	writel_relaxed(0x00000100u, adc + LPADC_CTRL);

	if (got < 3)
		return -EIO;

	/* Drop minimum of the 3 samples and average the top 2 (exact M4 0x1ffd92a0..0x1ffd9330) */
	if (s[0] <= s[1] && s[0] <= s[2]) {
		a = s[1];
		b = s[2];
	} else if (s[1] <= s[0] && s[1] <= s[2]) {
		a = s[0];
		b = s[2];
	} else {
		a = s[0];
		b = s[1];
	}

	avg12 = (a + b) >> 1;
	*adc12_out = avg12;
	*adc10_out = avg12 >> 2;
	return 0;
}

static int exword_power_sample_locked(struct exword_power *ep, bool force)
{
	u16 adc12 = 0, adc10 = 0;
	bool usb;
	int ret;

	if (!force && ep->valid &&
	    time_before(jiffies, ep->last_sample + msecs_to_jiffies(CACHE_MAX_AGE_MS)))
		return 0;

	usb = exword_read_usb_online(ep);
	ret = exword_read_lpadc1(ep, &adc12, &adc10);
	if (ret)
		return ret;

	ep->usb_online = usb;
	ep->raw_adc12 = adc12;
	ep->raw_adc10 = adc10;
	ep->voltage_uv = (int)(((u64)adc12 * LPADC_VREF_UV) >> 12);
	ep->batt_present = (adc10 >= BATT_PRESENT_ADC10);

	if (!ep->batt_present) {
		ep->capacity = 0;
	} else if (ep->chem == CHEM_NIMH) {
		ep->capacity = interpolate_capacity(adc10, curve_nimh, ARRAY_SIZE(curve_nimh));
	} else {
		ep->capacity = interpolate_capacity(adc10, curve_alkaline, ARRAY_SIZE(curve_alkaline));
	}

	ep->last_sample = jiffies;
	ep->valid = true;
	return 0;
}

static void exword_power_poll_work(struct work_struct *work)
{
	struct exword_power *ep = container_of(work, struct exword_power, poll_work.work);
	bool prev_usb, prev_present;
	int prev_cap;
	bool changed_usb = false, changed_batt = false;
	bool do_shutdown = false;

	mutex_lock(&ep->lock);
	prev_usb = ep->usb_online;
	prev_present = ep->batt_present;
	prev_cap = ep->capacity;

	if (!exword_power_sample_locked(ep, true)) {
		if (ep->usb_online != prev_usb) {
			changed_usb = true;
			changed_batt = true;
			dev_info(ep->dev, "Power source changed: %s (batt=%dmV, %d%%, present=%d)\n",
				 ep->usb_online ? "USB" : "Battery",
				 ep->voltage_uv / 1000, ep->capacity, ep->batt_present);
		} else if (ep->batt_present != prev_present ||
			   abs(ep->capacity - prev_cap) >= 2) {
			changed_batt = true;
		}

		if (ep->batt_present && !ep->usb_online &&
		    ep->raw_adc10 < BATT_CRITICAL_ADC10) {
			if (++ep->lowbatt_count >= LOWBATT_SHUTDOWN_SAMPLES &&
			    !ep->lowbatt_shutdown) {
				ep->lowbatt_shutdown = true;
				do_shutdown = true;
			}
		} else {
			ep->lowbatt_count = 0;
		}
	}
	mutex_unlock(&ep->lock);

	if (do_shutdown) {
		dev_emerg(ep->dev, "battery critically low (%dmV): shutting down\n",
			  ep->voltage_uv / 1000);
		/* Orderly poweroff via userspace; forced after the delay. */
		hw_protection_shutdown("low battery", LOWBATT_FORCE_DELAY_MS);
	}

	if (changed_usb && ep->psy_usb)
		power_supply_changed(ep->psy_usb);
	if (changed_batt && ep->psy_batt)
		power_supply_changed(ep->psy_batt);

	schedule_delayed_work(&ep->poll_work, msecs_to_jiffies(POLL_INTERVAL_MS));
}

/* ---------------- USB power_supply ---------------- */
static enum power_supply_property exword_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static int exword_usb_get_prop(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct exword_power *ep = power_supply_get_drvdata(psy);

	if (psp != POWER_SUPPLY_PROP_ONLINE)
		return -EINVAL;

	val->intval = exword_read_usb_online(ep) ? 1 : 0;
	return 0;
}

static const struct power_supply_desc exword_usb_desc = {
	.name           = "exword-usb",
	.type           = POWER_SUPPLY_TYPE_USB,
	.properties     = exword_usb_props,
	.num_properties = ARRAY_SIZE(exword_usb_props),
	.get_property   = exword_usb_get_prop,
};

/* ---------------- Battery power_supply ---------------- */
static enum power_supply_property exword_batt_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CAPACITY_LEVEL,
	POWER_SUPPLY_PROP_HEALTH,
};

static int exword_batt_get_prop(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	struct exword_power *ep = power_supply_get_drvdata(psy);
	u16 low_th, good_th;
	int ret;

	mutex_lock(&ep->lock);
	ret = exword_power_sample_locked(ep, false);
	if (ret) {
		mutex_unlock(&ep->lock);
		return ret;
	}

	low_th  = (ep->chem == CHEM_NIMH) ? 655u : 640u;
	good_th = (ep->chem == CHEM_NIMH) ? 703u : 726u;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		if (!ep->batt_present)
			val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
		else if (ep->usb_online)
			/* 2x AA cells are not charged by USB; USB carries system load */
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		break;

	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = ep->batt_present ? 1 : 0;
		break;

	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = (ep->chem == CHEM_NIMH) ?
			POWER_SUPPLY_TECHNOLOGY_NiMH : POWER_SUPPLY_TECHNOLOGY_UNKNOWN;
		break;

	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = ep->voltage_uv;
		break;

	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = 1930000; /* 1.93V cutoff (2x AA) */
		break;

	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = (ep->chem == CHEM_NIMH) ? 2640000 : 3000000;
		break;

	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = ep->capacity;
		break;

	case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
		if (!ep->batt_present)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_UNKNOWN;
		else if (ep->raw_adc10 < 598u)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
		else if (ep->raw_adc10 < low_th)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_LOW;
		else if (ep->raw_adc10 < good_th)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
		else if (ep->capacity >= 95)
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_FULL;
		else
			val->intval = POWER_SUPPLY_CAPACITY_LEVEL_HIGH;
		break;

	case POWER_SUPPLY_PROP_HEALTH:
		if (!ep->batt_present)
			val->intval = POWER_SUPPLY_HEALTH_UNKNOWN;
		else if (ep->raw_adc10 < 598u)
			val->intval = POWER_SUPPLY_HEALTH_DEAD;
		else
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;

	default:
		mutex_unlock(&ep->lock);
		return -EINVAL;
	}

	mutex_unlock(&ep->lock);
	return 0;
}

/* Custom sysfs attributes on /sys/class/power_supply/exword-battery/ */
static ssize_t raw_adc_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct exword_power *ep = power_supply_get_drvdata(psy);
	u16 a10, a12;
	int uv;
	bool usb;

	mutex_lock(&ep->lock);
	exword_power_sample_locked(ep, true);
	a10 = ep->raw_adc10;
	a12 = ep->raw_adc12;
	uv  = ep->voltage_uv;
	usb = ep->usb_online;
	mutex_unlock(&ep->lock);

	return sysfs_emit(buf, "adc10=%u adc12=%u mv=%d usb=%d\n",
			  a10, a12, uv / 1000, usb ? 1 : 0);
}
static DEVICE_ATTR_RO(raw_adc);

static ssize_t battery_type_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct exword_power *ep = power_supply_get_drvdata(psy);

	return sysfs_emit(buf, "%s\n", (ep->chem == CHEM_NIMH) ? "nimh" : "alkaline");
}

static ssize_t battery_type_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct exword_power *ep = power_supply_get_drvdata(psy);

	mutex_lock(&ep->lock);
	if (sysfs_streq(buf, "nimh") || sysfs_streq(buf, "eneloop"))
		ep->chem = CHEM_NIMH;
	else if (sysfs_streq(buf, "alkaline") || sysfs_streq(buf, "alk"))
		ep->chem = CHEM_ALKALINE;
	else {
		mutex_unlock(&ep->lock);
		return -EINVAL;
	}
	exword_power_sample_locked(ep, true);
	mutex_unlock(&ep->lock);

	power_supply_changed(ep->psy_batt);
	return count;
}
static DEVICE_ATTR_RW(battery_type);

static ssize_t reboot_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct exword_power *ep = power_supply_get_drvdata(psy);

	return sysfs_emit(buf, "%s (0x%04x)\n",
			  (ep->reboot_magic == BOOT_MAGIC_TEST) ? "test" : "normal",
			  ep->reboot_magic);
}

static ssize_t reboot_mode_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct power_supply *psy = dev_get_drvdata(dev);
	struct exword_power *ep = power_supply_get_drvdata(psy);

	if (sysfs_streq(buf, "test") || sysfs_streq(buf, "diag") || sysfs_streq(buf, "menu"))
		ep->reboot_magic = BOOT_MAGIC_TEST;
	else if (sysfs_streq(buf, "normal") || sysfs_streq(buf, "stock"))
		ep->reboot_magic = BOOT_MAGIC_NORM;
	else
		return -EINVAL;

	return count;
}
static DEVICE_ATTR_RW(reboot_mode);

static struct attribute *exword_batt_attrs[] = {
	&dev_attr_raw_adc.attr,
	&dev_attr_battery_type.attr,
	&dev_attr_reboot_mode.attr,
	NULL,
};
ATTRIBUTE_GROUPS(exword_batt);

static DEFINE_MUTEX(exword_mu_lock);
static void __iomem *exword_mu_regs;
static void __iomem *exword_mu_slots;
static void __iomem *exword_mu_pending;
static struct exword_power *exword_power_instance;

/*
 * Serialized M4 MU channel 2 slot RPC shared by RTC (0xB003/0xB004),
 * CPUFreq PMIC voltage control (0x9803/0xA804), and poweroff.
 */
int exword_mu_rpc(u16 command, const void *tx, u8 tx_len,
		  void *rx, u8 *rx_len);
int exword_mu_rpc(u16 command, const void *tx, u8 tx_len,
		  void *rx, u8 *rx_len)
{
	void __iomem *slot = NULL;
	unsigned int index;
	u32 status;
	u8 owner, out_len, i;
	int ret;

	if (tx_len > MU_SLOT_SIZE - MU_SLOT_PAYLOAD - 4)
		return -EINVAL;

	mutex_lock(&exword_mu_lock);

	if (!exword_mu_regs) {
		exword_mu_regs = ioremap(MUB_PA, SZ_4K);
		exword_mu_slots = ioremap(MU_SLOTS_PA, MU_SLOT_COUNT * MU_SLOT_SIZE);
		if (!exword_mu_regs || !exword_mu_slots) {
			mutex_unlock(&exword_mu_lock);
			return -ENOMEM;
		}
	}

	if (exword_mu_pending) {
		if (readb(exword_mu_pending + MU_SLOT_OWNER) != MU_SLOT_FREE) {
			mutex_unlock(&exword_mu_lock);
			return -EBUSY;
		}
		exword_mu_pending = NULL;
	}

	ret = readl_poll_timeout(exword_mu_regs + MUB_SR_OFF, status,
				 status & MUB_SR_TE2, 100, 500000);
	if (ret) {
		mutex_unlock(&exword_mu_lock);
		return ret;
	}

	for (index = 0; index < MU_SLOT_COUNT; index++) {
		void __iomem *cand = exword_mu_slots + index * MU_SLOT_SIZE;

		if (readb(cand + MU_SLOT_OWNER) == MU_SLOT_FREE) {
			slot = cand;
			break;
		}
	}
	if (!slot) {
		mutex_unlock(&exword_mu_lock);
		return -ENOSPC;
	}

	writeb(0, slot + MU_SLOT_OWNER);
	writel(0, slot + MU_SLOT_STATUS);
	writeb(2, slot + MU_SLOT_CHANNEL);
	writeb(5, slot + MU_SLOT_FLAGS);
	writel(BIT(16) | command, slot + MU_SLOT_PAYLOAD);
	if (tx && tx_len) {
		const u8 *src = tx;

		for (i = 0; i < tx_len; i++)
			writeb(src[i], slot + MU_SLOT_PAYLOAD + 4 + i);
		out_len = 4 + max_t(u8, tx_len, 4);
	} else {
		writel(0, slot + MU_SLOT_PAYLOAD + 4);
		out_len = 8;
	}
	writeb(out_len, slot + MU_SLOT_LENGTH);
	wmb();

	exword_mu_pending = slot;
	writel(index, exword_mu_regs + MUB_TR2_OFF);

	ret = readb_poll_timeout(slot + MU_SLOT_OWNER, owner,
				 owner == MU_SLOT_FREE, 100, 500000);
	if (ret) {
		pr_err("exword-mu: M4 timeout for cmd 0x%04x (slot %u)\n", command, index);
		mutex_unlock(&exword_mu_lock);
		return ret;
	}
	exword_mu_pending = NULL;
	rmb();

	if (rx && rx_len) {
		u8 rlen = readb(slot + MU_SLOT_LENGTH);
		u8 copy = min(rlen, *rx_len);
		u8 *dst = rx;

		for (i = 0; i < copy; i++)
			dst[i] = readb(slot + MU_SLOT_PAYLOAD + i);
		*rx_len = rlen;
	}

	mutex_unlock(&exword_mu_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(exword_mu_rpc);

/* ---------------- Battery-backed PMIC RTC via M4 MU (0xB004 / 0xB003) ---------------- */

static int exword_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	u8 buf[8] = { 0 };
	u8 len = sizeof(buf);
	int year, ret;

	ret = exword_mu_rpc(MU_CMD_RTC_GET, NULL, 0, buf, &len);
	if (ret)
		return ret;
	if (len < 7)
		return -EIO;

	tm->tm_sec  = bcd2bin(buf[0] & 0x7f);
	tm->tm_min  = bcd2bin(buf[1] & 0x7f);
	tm->tm_hour = bcd2bin(buf[2] & 0x3f);
	tm->tm_mday = bcd2bin(buf[3] & 0x3f);
	tm->tm_mon  = bcd2bin(buf[4] & 0x1f) - 1;
	year = bcd2bin(buf[6]) * 100 + bcd2bin(buf[5]);
	tm->tm_year = year - 1900;

	return rtc_valid_tm(tm);
}

static int exword_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	u8 tx[6];
	int year = tm->tm_year + 1900;

	if (year < 2000 || year > 2099)
		return -EINVAL;

	tx[0] = bin2bcd(tm->tm_sec);
	tx[1] = bin2bcd(tm->tm_min);
	tx[2] = bin2bcd(tm->tm_hour);
	tx[3] = bin2bcd(tm->tm_mday);
	tx[4] = bin2bcd(tm->tm_mon + 1);
	tx[5] = bin2bcd(year - 2000);

	return exword_mu_rpc(MU_CMD_RTC_SET, tx, sizeof(tx), NULL, NULL);
}

static const struct rtc_class_ops exword_rtc_ops = {
	.read_time = exword_rtc_read_time,
	.set_time  = exword_rtc_set_time,
};

/* ---------------- Hardware Poweroff (Casio VLPS + MU_B_TR3 0x40CA55AA) ---------------- */

static void exword_power_off(void)
{
	struct exword_power *ep = exword_power_instance;
	u32 pmctrl, val, zero = 0, one = 1;
	int i;

	pr_emerg("exword-power: shutting down system via M4 VLLS poweroff...\n");

	/* 1. Turn off backlight and put LCD panel into sleep */
	exword_drm_panel_poweroff();
	if (ep && ep->rgpio0)
		writel_relaxed(PTB11_BL_BIT, ep->rgpio0 + PTB_PCOR_OFF);

	/* 2. Stop Linux kbd polling and restore M4 Power-button wakeup IRQ (PTB2/PTB6) */
	exword_kbd_prepare_poweroff();

	if (!ep || !ep->smc1 || !ep->pmc1 || !ep->mub)
		goto halt;

	/*
	 * 3. i.MX 7ULP SMC1 forbids entering VLLS directly from HSRUN.
	 *    Drop A7 onto 48 MHz FIRC, enter RUN, and lower PMIC A7 voltage.
	 */
	if ((readl(ep->smc1 + 0x18) & 0xffu) == 0x80u && ep->scg1) {
		val = (readl(ep->scg1 + 0x1C) & ~GENMASK(27, 24)) | (3u << 24);
		writel(val, ep->scg1 + 0x1C); /* HCCR -> FIRC */
		for (i = 0; i < 10000; i++) {
			if (((readl(ep->scg1 + 0x10) >> 24) & 0xfu) == 3u)
				break;
			udelay(1);
		}
		val = (readl(ep->scg1 + 0x14) & ~GENMASK(27, 24)) | (3u << 24);
		writel(val, ep->scg1 + 0x14); /* RCCR -> FIRC */

		pmctrl = readl(ep->smc1 + 0x10) & ~GENMASK(9, 8);
		writel(pmctrl, ep->smc1 + 0x10); /* RUNM[9:8] = 0 (RUN) */
		for (i = 0; i < 10000; i++) {
			if ((readl(ep->smc1 + 0x18) & 0xffu) == 0x01u)
				break;
			udelay(1);
		}
		if (i < 10000) {
			/* Wait for PMC1_STATUS[LDOVLF] (bit 8) to clear before lowering voltage */
			for (i = 0; i < 10000; i++) {
				if (!(readl(ep->pmc1 + 0x20) & BIT(8)))
					break;
				udelay(1);
			}
		}
		/* Only drop the PMIC voltage once RUN mode is confirmed and LDO settled */
		if (i < 10000)
			exword_mu_rpc(MU_CMD_PMIC_SET, &zero, sizeof(zero), NULL, NULL);
	}

	/*
	 * 4. Request full Casio M4 power-off (MU cmd 0x8003, arg=1 = Power key wake):
	 *    M4 main loop (0x1ffe24ac -> 0x1ffe2040) waits until A7 reaches VLLS
	 *    (MU_A_SR[6:5] == 3), then cuts A7 PMIC power rails, arms LLWU0 for
	 *    PTB6 Power button, and enters M4 deep sleep.
	 */
	exword_mu_rpc(MU_CMD_POWEROFF, &one, sizeof(one), NULL, NULL);

	/*
	 * 5. Put A7 into VLLS (exact Casio 0x114118c..0x11411b4: PMC1+0x14|=BIT(28),
	 *    SMC1_STOPCTRL=0, SMC1_PMCTRL=4 STOPM=VLLS -> MU_A_SR[6:5] == 3).
	 */
	local_irq_disable();

	val = readl(ep->pmc1 + 0x14) | BIT(28);
	writel(val, ep->pmc1 + 0x14);
	(void)readl(ep->pmc1 + 0x14);

	writel(0u, ep->smc1 + 0x14); /* STOPCTRL: VLLS0 */
	writel(4u, ep->smc1 + 0x10); /* PMCTRL: STOPM = 4 (VLLS) */
	(void)readl(ep->smc1 + 0x10);
	dsb();
	isb();

halt:
	local_irq_disable();
	for (;;) {
		dsb();
		wfi();
		isb();
	}
}

/* ---------------- Suspend to RAM (SMC1 STOP + Power key / lid polling) ---------------- */
#ifdef CONFIG_SUSPEND

/*
 * C0SC/C0V writes cross into the TPM counter clock domain and take a few
 * counter clocks to latch. Called with IRQs off during suspend, so poll the
 * readback with a bounded udelay loop (never unbounded).
 */
#define TPM_SYNC_TRIES       1000u

static bool exword_tpm_wait_c0sc(struct exword_power *ep, u32 mask, u32 want)
{
	unsigned int i;

	for (i = 0; i < TPM_SYNC_TRIES; i++) {
		if ((readl_relaxed(ep->tpm + TPM_C0SC) & mask) == want)
			return true;
		udelay(1);
	}
	return false;
}

static void exword_tpm_clear_ch0f(struct exword_power *ep)
{
	unsigned int i;

	for (i = 0; i < TPM_SYNC_TRIES; i++) {
		writel_relaxed(TPM_STATUS_CH0F, ep->tpm + TPM_STATUS);
		if (!(readl_relaxed(ep->tpm + TPM_STATUS) & TPM_STATUS_CH0F))
			break;
		udelay(1);
	}
	dsb();
}

static void exword_tpm_arm(struct exword_power *ep, u32 ticks)
{
	u32 mod = readl_relaxed(ep->tpm + TPM_MOD);	/* 2^width - 1, free-running */
	u32 val, c0v, i;

	if (mod != U32_MAX)
		ticks = min(ticks, mod >> 1);
	ticks = max(ticks, 1u);

	/* Make sure the channel is really stopped before touching C0V */
	val = readl_relaxed(ep->tpm + TPM_C0SC) & ~(TPM_C0SC_MODE_MASK | TPM_C0SC_CHIE);
	writel_relaxed(val, ep->tpm + TPM_C0SC);
	exword_tpm_wait_c0sc(ep, TPM_C0SC_MODE_MASK | TPM_C0SC_CHIE, 0);
	exword_tpm_clear_ch0f(ep);

	c0v = (readl_relaxed(ep->tpm + TPM_CNT) + ticks) & mod;
	writel_relaxed(c0v, ep->tpm + TPM_C0V);
	for (i = 0; i < TPM_SYNC_TRIES; i++) {		/* wait for C0V to latch */
		if (readl_relaxed(ep->tpm + TPM_C0V) == c0v)
			break;
		udelay(1);
	}

	writel_relaxed(val | TPM_C0SC_SW_COMPARE | TPM_C0SC_CHIE, ep->tpm + TPM_C0SC);
	exword_tpm_wait_c0sc(ep, TPM_C0SC_MODE_MASK | TPM_C0SC_CHIE,
			     TPM_C0SC_SW_COMPARE | TPM_C0SC_CHIE);
	dsb();
}

static void exword_tpm_disarm(struct exword_power *ep)
{
	u32 val = readl_relaxed(ep->tpm + TPM_C0SC);

	/* Same as tpm_set_state_shutdown(); tick_resume() re-programs it */
	writel_relaxed(val & ~(TPM_C0SC_MODE_MASK | TPM_C0SC_CHIE), ep->tpm + TPM_C0SC);
	exword_tpm_wait_c0sc(ep, TPM_C0SC_MODE_MASK | TPM_C0SC_CHIE, 0);
	exword_tpm_clear_ch0f(ep);
}

static void exword_stop_wfi(struct exword_power *ep)
{
	u32 pmctrl = readl_relaxed(ep->smc1 + SMC1_PMCTRL_OFF);

	writel_relaxed((pmctrl & ~(SMC1_STOPM_MASK | SMC1_PSTOPO_MASK)) | SMC1_PSTOPO_PSTOP1,
		       ep->smc1 + SMC1_PMCTRL_OFF);
	(void)readl_relaxed(ep->smc1 + SMC1_PMCTRL_OFF);
	cpu_do_idle();		/* dsb + wfi: woken by the pending TPM5 GIC SPI */
	writel_relaxed(pmctrl, ep->smc1 + SMC1_PMCTRL_OFF);
	(void)readl_relaxed(ep->smc1 + SMC1_PMCTRL_OFF);
}

static int exword_suspend_enter(suspend_state_t state)
{
	struct exword_power *ep = exword_power_instance;
	unsigned int pwr_cnt = 0, lid_cnt = 0;
	bool pwr_released, lid_was_closed, bl_was_on, tpm_fired;
	u32 pdir;

	if (!ep)
		return -ENODEV;

	/* Fallback for the CUI fbdev build: DRM already blanked the panel otherwise */
	bl_was_on = !!(readl_relaxed(ep->rgpio0 + PTB_PDOR_OFF) & PTB11_BL_BIT);
	if (bl_was_on)
		writel_relaxed(PTB11_BL_BIT, ep->rgpio0 + PTB_PCOR_OFF);

	pdir = readl_relaxed(ep->rgpio0 + PTB_PDIR_OFF);
	pwr_released = !!(pdir & PTB6_PWR_BIT);
	lid_was_closed = !(pdir & PTB7_LID_BIT);
	ep->wake_reason = WAKE_NONE;
	ep->suspend_polls = 0;

	if (!ep->tpm) {
		/* No wakeup timer: plain WFI, any non-suspended IRQ wakes us */
		cpu_do_idle();
		ep->wake_reason = WAKE_NO_TIMER;
		goto out;
	}

	while (ep->wake_reason == WAKE_NONE) {
		exword_tpm_arm(ep, SUSPEND_POLL_MS * ep->tpm_ticks_per_ms);
		exword_stop_wfi(ep);
		/*
		 * CH0F still clear: WFI returned because of some other pending
		 * GIC line (a non-wake IRQ that was lazily disabled, or a wake
		 * source). It stays pending with IRQs off, so looping would
		 * spin WFI at 100% CPU. Leave suspend; the core re-enables IRQs
		 * and the line is handled/masked normally.
		 */
		tpm_fired = !!(readl_relaxed(ep->tpm + TPM_STATUS) & TPM_STATUS_CH0F);
		exword_tpm_disarm(ep);
		ep->suspend_polls++;
		if (!tpm_fired) {
			ep->wake_reason = WAKE_IRQ;
			break;
		}

		pdir = readl_relaxed(ep->rgpio0 + PTB_PDIR_OFF);

		/* Power key: must be seen released once, then pressed */
		if (pdir & PTB6_PWR_BIT) {
			pwr_released = true;
			pwr_cnt = 0;
		} else if (pwr_released && ++pwr_cnt >= PWR_KEY_SAMPLES) {
			ep->wake_reason = WAKE_POWER_KEY;
		}

		/* Lid: wake on a debounced closed -> open transition */
		if (!(pdir & PTB7_LID_BIT)) {
			lid_was_closed = true;
			lid_cnt = 0;
		} else if (lid_was_closed && ++lid_cnt >= LID_SAMPLES) {
			ep->wake_reason = WAKE_LID_OPEN;
		}
	}

out:
	if (bl_was_on)
		writel_relaxed(PTB11_BL_BIT, ep->rgpio0 + PTB_PSOR_OFF);
	return 0;
}

static void exword_suspend_wake(void)
{
	struct exword_power *ep = exword_power_instance;
	static const char * const names[] = {
		[WAKE_NONE] = "none",
		[WAKE_POWER_KEY] = "power key",
		[WAKE_LID_OPEN] = "lid opened",
		[WAKE_NO_TIMER] = "interrupt (no TPM wakeup timer)",
		[WAKE_IRQ] = "pending non-TPM interrupt",
	};

	if (ep)
		dev_info(ep->dev, "resumed from STOP: wake=%s after %u polls (~%llu ms)\n",
			 names[ep->wake_reason], ep->suspend_polls,
			 (u64)ep->suspend_polls * SUSPEND_POLL_MS);
}

static const struct platform_suspend_ops exword_suspend_ops = {
	.valid = suspend_valid_only_mem,
	.enter = exword_suspend_enter,
	.wake  = exword_suspend_wake,
};

/*
 * Borrow the TPM5 clockevent (fsl,imx7ulp-tpm) as the STOP wakeup tick: it is
 * shut down by tick_suspend() before .enter() and its IRQ is IRQF_TIMER, so the
 * GIC line stays enabled. Counter rate = "per" clock / SC prescaler.
 */
static void exword_power_setup_wake_timer(struct exword_power *ep)
{
	struct device_node *np;
	struct clk *per;
	unsigned long rate;
	u32 prescale;

	for_each_compatible_node(np, NULL, "fsl,imx7ulp-tpm") {
		if (of_device_is_available(np))
			break;		/* keeps the np reference */
	}
	if (!np)
		return;

	per = of_clk_get_by_name(np, "per");
	ep->tpm = of_iomap(np, 0);
	of_node_put(np);
	if (IS_ERR(per))
		goto fail;
	rate = clk_get_rate(per);
	clk_put(per);
	if (!ep->tpm)
		goto fail;

	prescale = readl_relaxed(ep->tpm + TPM_SC) & 0x7u;
	ep->tpm_ticks_per_ms = (u32)((rate >> prescale) / 1000u);
	if (!ep->tpm_ticks_per_ms)
		goto fail;
	/* a free-running TPM with MOD == 0 never advances: compare cannot fire */
	if (!readl_relaxed(ep->tpm + TPM_MOD))
		goto fail;
	/* SUSPEND_POLL_MS * ticks_per_ms must not overflow u32 */
	ep->tpm_ticks_per_ms = min(ep->tpm_ticks_per_ms, U32_MAX / SUSPEND_POLL_MS);

	dev_info(ep->dev, "suspend wakeup tick: TPM5 %lu Hz / %u -> %u ticks/ms, poll %u ms\n",
		 rate, 1u << prescale, ep->tpm_ticks_per_ms, SUSPEND_POLL_MS);
	return;

fail:
	if (ep->tpm)
		iounmap(ep->tpm);
	ep->tpm = NULL;
	dev_warn(ep->dev, "TPM5 wakeup timer unavailable: suspend wakes on IRQs only\n");
}

static void exword_power_setup_suspend(struct exword_power *ep)
{
	if (!ep->smc1 || !ep->rgpio0)
		return;
	exword_power_setup_wake_timer(ep);
	suspend_set_ops(&exword_suspend_ops);
}
#else
static void exword_power_setup_suspend(struct exword_power *ep) { }
#endif /* CONFIG_SUSPEND */

/* ---------------- Hardware Reset (WDOG0 + Casio 0x20007810 boot magic) ---------------- */

static void exword_fire_wdog(void __iomem *wdog)
{
	u32 cs = readl(wdog + 0x00);
	int i;

	if (cs & BIT(13)) { /* CMD32EN */
		writel(0xD928C520u, wdog + 0x04);
	} else {
		writel(0xC520u, wdog + 0x04);
		writel(0xD928u, wdog + 0x04);
	}
	dsb();
	isb();

	for (i = 0; i < 1000 && !(readl(wdog + 0x00) & BIT(11)); i++)
		udelay(1);

	writel(0u,      wdog + 0x0C); /* WIN = 0 */
	writel(0u,      wdog + 0x04); /* CNT = 0 */
	writel(0x0010u, wdog + 0x08); /* TOVAL = 16 ticks (~16 ms on 1 kHz LPO) */
	writel(0x01A0u, wdog + 0x00); /* CS: CLK=LPO(1), EN=1, UPDATE=1 */
	dsb();
	isb();
}

static int exword_restart_handler(struct notifier_block *nb,
				  unsigned long action, void *data)
{
	struct exword_power *ep = container_of(nb, struct exword_power, restart_nb);
	const char *cmd = data;
	u32 magic = ep->reboot_magic;
	int i, tries;

	if (cmd && (!strcmp(cmd, "test") || !strcmp(cmd, "diag") || !strcmp(cmd, "menu")))
		magic = BOOT_MAGIC_TEST;

	/* Hold SEMA42_0 GATE0 so M4 domain stays awake while accessing SRAM/WDOG0 */
	if (ep->sema42) {
		for (i = 0; i < 5000; i++) {
			writeb(2, ep->sema42);
			if (readb(ep->sema42) == 2)
				break;
			udelay(1);
		}
	}

	/* Program Casio shared boot magic (0xca00=normal, 0xca07=TEST MENU) */
	if (ep->boot_sram) {
		writel(magic, ep->boot_sram + BOOT_MAGIC_OFF);
		dsb();
	}

	pr_emerg("exword-power: triggering Casio WDOG0 reset (magic=0x%04x)...\n", magic);

	/*
	 * Exact stock Casio A7 reset sequence (20005918..200059bc):
	 *   1. Ungate PCC0_WDOG0 (0x410260A8 |= BIT(30)) — gated OFF at runtime!
	 *   2. Unlock & arm WDOG0 (0x41025000): TOVAL=0x100, CS=0x1A0
	 *   3. Assert MU_B_CR BIT(3) (0x40220064) and SIM_M4 BIT(0) (0x410A3000)
	 */
	if (ep->pcc0 && ep->wdog0) {
		u32 pcc = readl(ep->pcc0 + PCC0_WDOG0_OFF);

		writel(pcc | BIT(30), ep->pcc0 + PCC0_WDOG0_OFF);
		for (i = 0; i < 10000 && !(readl(ep->pcc0 + PCC0_WDOG0_OFF) & BIT(30)); i++)
			udelay(1);
		dsb();
		isb();

		for (tries = 0; tries < 5; tries++) {
			writel(0xC520u, ep->wdog0 + 0x04);
			writel(0xD928u, ep->wdog0 + 0x04);
			dsb();
			isb();
			writel(0u,      ep->wdog0 + 0x0C); /* WIN = 0 */
			writel(0u,      ep->wdog0 + 0x04); /* CNT = 0 */
			writel(0x0100u, ep->wdog0 + 0x08); /* TOVAL = 0x100 */
			writel(0x01A0u, ep->wdog0 + 0x00); /* CS = 0x01A0 */
			dsb();
			isb();

			if (ep->mub) {
				writel(readl(ep->mub + MUB_CR_OFF) | BIT(3),
				       ep->mub + MUB_CR_OFF);
				(void)readl(ep->mub + MUB_CR_OFF);
			}
			if (ep->sim_m4) {
				writel(readl(ep->sim_m4) | BIT(0), ep->sim_m4);
				(void)readl(ep->sim_m4);
			}
			mdelay(200);
		}
	}

	/* Fallback: A7 WDOG1 if WDOG0 did not reset */
	if (ep->pcc2 && ep->wdog1) {
		writel(0x41000000u, ep->pcc2 + PCC2_WDOG1_OFF);
		dsb();
		exword_fire_wdog(ep->wdog1);
		mdelay(500);
	}

	return NOTIFY_DONE;
}

static char *exword_usb_supplied_to[] = {
	"exword-battery",
};

static const struct power_supply_desc exword_batt_desc = {
	.name           = "exword-battery",
	.type           = POWER_SUPPLY_TYPE_BATTERY,
	.properties     = exword_batt_props,
	.num_properties = ARRAY_SIZE(exword_batt_props),
	.get_property   = exword_batt_get_prop,
};

static int exword_power_probe(struct platform_device *pdev)
{
	struct power_supply_config usb_cfg = {};
	struct power_supply_config batt_cfg = {};
	struct exword_power *ep;
	int ret;

	ep = devm_kzalloc(&pdev->dev, sizeof(*ep), GFP_KERNEL);
	if (!ep)
		return -ENOMEM;

	ep->dev = &pdev->dev;
	ep->chem = CHEM_ALKALINE;
	ep->reboot_magic = BOOT_MAGIC_NORM;
	mutex_init(&ep->lock);
	INIT_DELAYED_WORK(&ep->poll_work, exword_power_poll_work);

	ep->rgpio0    = devm_ioremap(&pdev->dev, RGPIO0_PA, SZ_4K);
	ep->iomuxc0   = devm_ioremap(&pdev->dev, IOMUXC0_PA, SZ_4K);
	ep->lpadc1    = devm_ioremap(&pdev->dev, LPADC1_PA, SZ_4K);
	ep->pcc1      = devm_ioremap(&pdev->dev, PCC1_PA, SZ_4K);
	ep->sema42    = devm_ioremap(&pdev->dev, SEMA42_0_PA, SZ_4K);
	ep->wdog0     = devm_ioremap(&pdev->dev, WDOG0_PA, SZ_4K);
	ep->pcc0      = devm_ioremap(&pdev->dev, PCC0_PA, SZ_4K);
	ep->sim_m4    = devm_ioremap(&pdev->dev, SIM_M4_PA, SZ_4K);
	ep->mub       = devm_ioremap(&pdev->dev, MUB_PA, SZ_4K);
	ep->wdog1     = devm_ioremap(&pdev->dev, WDOG1_PA, SZ_4K);
	ep->scg1      = devm_ioremap(&pdev->dev, SCG1_PA, SZ_4K);
	ep->pcc2      = devm_ioremap(&pdev->dev, PCC2_PA, SZ_4K);
	ep->pmc1      = devm_ioremap(&pdev->dev, PMC1_PA, SZ_4K);
	ep->smc1      = devm_ioremap(&pdev->dev, SMC1_PA, SZ_4K);
	ep->boot_sram = devm_ioremap(&pdev->dev, BOOT_SRAM_PA, SZ_4K);
	if (!ep->rgpio0 || !ep->iomuxc0 || !ep->lpadc1 || !ep->pcc1)
		return -ENOMEM;

	mutex_lock(&ep->lock);
	ret = exword_power_sample_locked(ep, true);
	mutex_unlock(&ep->lock);
	if (ret) {
		dev_err(&pdev->dev, "LPADC1 initial sample failed: %d\n", ret);
		return ret;
	}

	usb_cfg.drv_data = ep;
	usb_cfg.supplied_to = exword_usb_supplied_to;
	usb_cfg.num_supplicants = ARRAY_SIZE(exword_usb_supplied_to);
	ep->psy_usb = devm_power_supply_register(&pdev->dev, &exword_usb_desc, &usb_cfg);
	if (IS_ERR(ep->psy_usb))
		return PTR_ERR(ep->psy_usb);

	batt_cfg.drv_data = ep;
	batt_cfg.attr_grp = exword_batt_groups;
	ep->psy_batt = devm_power_supply_register(&pdev->dev, &exword_batt_desc, &batt_cfg);
	if (IS_ERR(ep->psy_batt))
		return PTR_ERR(ep->psy_batt);

	platform_set_drvdata(pdev, ep);
	exword_power_instance = ep;
	pm_power_off = exword_power_off;

	ep->rtc = devm_rtc_allocate_device(&pdev->dev);
	if (!IS_ERR(ep->rtc)) {
		ep->rtc->ops = &exword_rtc_ops;
		ep->rtc->range_min = RTC_TIMESTAMP_BEGIN_2000;
		ep->rtc->range_max = RTC_TIMESTAMP_END_2099;
		ret = devm_rtc_register_device(ep->rtc);
		if (ret) {
			dev_warn(&pdev->dev, "RTC registration failed: %d\n", ret);
			ep->rtc = NULL;
		}
	} else {
		dev_warn(&pdev->dev, "RTC allocation failed: %ld\n", PTR_ERR(ep->rtc));
		ep->rtc = NULL;
	}

	exword_power_setup_suspend(ep);

	ep->restart_nb.notifier_call = exword_restart_handler;
	ep->restart_nb.priority = 200;
	ret = register_restart_handler(&ep->restart_nb);
	if (ret)
		dev_warn(&pdev->dev, "failed to register restart handler: %d\n", ret);

	schedule_delayed_work(&ep->poll_work, msecs_to_jiffies(POLL_INTERVAL_MS));

	dev_info(&pdev->dev,
		 "EX-word power ready: usb=%d batt_present=%d adc10=%u (%dmV, %d%%) smc1_pmprot=0x%08x\n",
		 ep->usb_online ? 1 : 0, ep->batt_present ? 1 : 0,
		 ep->raw_adc10, ep->voltage_uv / 1000, ep->capacity,
		 ep->smc1 ? readl(ep->smc1 + 0x08) : 0u);
	return 0;
}

static void exword_power_remove(struct platform_device *pdev)
{
	struct exword_power *ep = platform_get_drvdata(pdev);

	if (pm_power_off == exword_power_off)
		pm_power_off = NULL;
	exword_power_instance = NULL;
	unregister_restart_handler(&ep->restart_nb);
	cancel_delayed_work_sync(&ep->poll_work);
	if (ep->tpm)
		iounmap(ep->tpm);
}

/* Battery polling is a plain system_wq work: keep it off the M4 ADC while asleep */
static int exword_power_pm_suspend(struct device *dev)
{
	struct exword_power *ep = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&ep->poll_work);
	return 0;
}

static int exword_power_pm_resume(struct device *dev)
{
	struct exword_power *ep = dev_get_drvdata(dev);

	schedule_delayed_work(&ep->poll_work, msecs_to_jiffies(500));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(exword_power_pm_ops,
				exword_power_pm_suspend, exword_power_pm_resume);

static const struct of_device_id exword_power_of_match[] = {
	{ .compatible = "casio,exword-power" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, exword_power_of_match);

static struct platform_driver exword_power_driver = {
	.probe  = exword_power_probe,
	.remove = exword_power_remove,
	.driver = {
		.name           = "exword-power",
		.of_match_table = exword_power_of_match,
		.pm             = pm_sleep_ptr(&exword_power_pm_ops),
	},
};
module_platform_driver(exword_power_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CASIO EX-word DY890 Battery (LPADC1) & USB VBUS Power Supply Driver");
