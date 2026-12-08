// SPDX-License-Identifier: GPL-2.0
#include <linux/clk.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

enum exword_clock {
	ARM, RUN_CORE, RUN_MUX, HSRUN_CORE, HSRUN_MUX, FIRC, SPLL, NIC0,
	NUM_CLOCKS,
};

static const char * const clock_names[] = {
	[ARM] = "arm",
	[RUN_CORE] = "core",
	[RUN_MUX] = "scs_sel",
	[HSRUN_CORE] = "hsrun_core",
	[HSRUN_MUX] = "hsrun_scs_sel",
	[FIRC] = "firc",
	[SPLL] = "spll_sel",
	[NIC0] = "nic0",
};

#define EXWORD_RUN_MAX_RATE	475200000UL
#define EXWORD_HSRUN_STOCK_RATE	678857142UL
#define EXWORD_HSRUN_720_RATE	720000000UL
#define EXWORD_SPLL_STOCK_VCO	528000000UL
#define EXWORD_SPLL_720_VCO	480000000UL

#define SCG1_BASE		0x403e0000
#define SCG1_SPLLCSR		0x600
#define SCG1_SPLLDIV		0x604
#define SCG1_SPLLPFD		0x60c
#define SCG1_SPLL_ENABLE	BIT(0)
#define SCG1_SPLL_ASYNC_DIVS	(GENMASK(10, 8) | GENMASK(2, 0))
#define SCG1_SPLL_OTHER_PFDS	(BIT(31) | BIT(23) | BIT(15))

#define SMC1_BASE		0x40410000
#define SMC1_PMPROT		0x08
#define SMC1_PMSTAT		0x18
#define SMC1_ALLOW_HSRUN	BIT(7)
#define SMC1_STAT_RUN		0x01
#define SMC1_STAT_HSRUN		0x80
#define PMC0_CTRL		0x410a1028
#define PMC0_LDOOKDIS		BIT(30)
#define PMC1_BASE		0x40400000
#define PMC1_STATUS		0x20
#define PMC1_CTRL		0x24
#define PMC1_LDOVLF		BIT(8)
#define PMC1_LDOEN		BIT(31)

#define STOCK_PMIC_SET_A7	0xa804
#define STOCK_PMIC_READ		0x9803
#define STOCK_PMIC_A7_VSEL	0x14
#define STOCK_PMIC_A7_VSEL2	0x17
#define STOCK_PMIC_RUN_SEL	6
#define STOCK_PMIC_HSRUN_SEL	8

extern int exword_mu_rpc(u16 command, const void *tx, u8 tx_len,
			 void *rx, u8 *rx_len);

#define EXWORD_RUN_MIN_UV	1000000
#define EXWORD_HSRUN_MIN_UV	1090000
#define EXWORD_HSRUN_TARGET_UV	1125000
#define EXWORD_CORE_MAX_UV	1150000

/* Stock A7 rates from both normal operation and diagnostics. */
static const unsigned long stock_rates[] = {
	327724137, 380160000, 396000000, 413217391,
	EXWORD_RUN_MAX_RATE, 528000000, 633600000, EXWORD_HSRUN_STOCK_RATE,
};

struct exword_cpufreq {
	struct device *dev;
	struct clk_bulk_data clocks[NUM_CLOCKS];
	struct clk *core;
	struct clk *core_mux;
	struct clk *inactive_mux;
	struct regulator *vdd;
	void __iomem *smc1;
	void __iomem *pmc1;
	void __iomem *scg1;
	bool stock_mu;
	bool stock_raise_requested;
	bool boot_freq_applied;
	bool parked_on_firc;
	int suspend_index;
	u32 boot_freq_khz;
	int run_uv;
	struct cpufreq_frequency_table table[ARRAY_SIZE(stock_rates) + 3];
};

static int exword_cpufreq_set_index(struct exword_cpufreq *data,
				    struct cpufreq_policy *policy,
				    unsigned int index, bool is_boot);

static int exword_cpufreq_init(struct cpufreq_policy *policy)
{
	struct exword_cpufreq *data = cpufreq_get_driver_data();

	policy->clk = data->clocks[ARM].clk;
	cpufreq_generic_init(policy, data->table, 1000000);

	if (data->boot_freq_khz && !data->boot_freq_applied) {
		unsigned int i, best = 0;
		unsigned int best_freq = 0;

		data->boot_freq_applied = true;
		for (i = 0; data->table[i].frequency != CPUFREQ_TABLE_END; i++) {
			unsigned int f = data->table[i].frequency;

			if (f <= data->boot_freq_khz && f >= best_freq) {
				best_freq = f;
				best = i;
			}
		}
		if (best_freq) {
			int ret = exword_cpufreq_set_index(data, policy, best, true);

			if (ret)
				dev_warn(data->dev,
					 "failed to apply boot frequency %u kHz: %d\n",
					 best_freq, ret);
			else {
				policy->cur = clk_get_rate(policy->clk) / 1000;
				dev_info(data->dev,
					 "boot CPU frequency set to %u kHz\n",
					 best_freq);
			}
		}
	}
	return 0;
}

static struct clk *exword_spll_pfd(struct clk *spll_sel)
{
	struct clk *pfd_sel = clk_get_parent(spll_sel);

	if (!pfd_sel)
		return NULL;
	/* The stock rate table assumes SPLL -> PFD -> PFD mux -> SPLL mux. */
	return clk_get_parent(pfd_sel);
}

static unsigned long exword_spll_vco_rate(unsigned long cpu_rate)
{
	return cpu_rate == EXWORD_HSRUN_720_RATE ? EXWORD_SPLL_720_VCO :
						 EXWORD_SPLL_STOCK_VCO;
}

static bool exword_spll_outputs_idle(void __iomem *scg1)
{
	return !(readl(scg1 + SCG1_SPLLDIV) & SCG1_SPLL_ASYNC_DIVS) &&
	       (readl(scg1 + SCG1_SPLLPFD) & SCG1_SPLL_OTHER_PFDS) ==
	       SCG1_SPLL_OTHER_PFDS;
}

static int exword_pfd_set_rate(struct exword_cpufreq *data, struct clk *pfd,
			       unsigned long rate)
{
	struct clk *vco = clk_get_parent(pfd);
	unsigned long vco_rate = exword_spll_vco_rate(rate);
	long rounded;
	int ret;

	if (clk_get_rate(vco) != vco_rate) {
		/* CCF can retune the parent of PFD0 once the SPLL is gated. */
		if (!data->scg1 || !exword_spll_outputs_idle(data->scg1) ||
		    (readl(data->scg1 + SCG1_SPLLCSR) & SCG1_SPLL_ENABLE)) {
			dev_err(data->dev, "SPLL is in use, cannot change its VCO rate\n");
			return -EBUSY;
		}
	}
	rounded = clk_round_rate(pfd, rate);
	if (rounded != (long)rate) {
		dev_err(data->dev, "SPLL PFD requested %lu Hz, available %ld Hz\n",
			rate, rounded);
		return -EBUSY;
	}
	ret = clk_set_rate(pfd, rate);
	if (ret)
		return ret;
	if (clk_get_rate(pfd) != rate || clk_get_rate(vco) != vco_rate)
		return -EIO;
	return 0;
}

static int exword_select_spll(struct exword_cpufreq *data, struct clk *mux)
{
	struct clk *spll = data->clocks[SPLL].clk;
	int ret;

	/* Require a locked PLL and valid PFD before switching the CPU mux. */
	ret = clk_prepare_enable(spll);
	if (ret) {
		dev_err(data->dev, "failed to lock SPLL/PFD0: %d\n", ret);
		return ret;
	}
	ret = clk_set_parent(mux, spll);
	clk_disable_unprepare(spll);
	return ret;
}

static int exword_cpufreq_set_rate(struct exword_cpufreq *data, struct clk *pfd,
				   unsigned long rate)
{
	int ret;

	/* CLK_SET_RATE_GATE protects the PFD while the CPU is using it. */
	ret = clk_set_parent(data->core_mux, data->clocks[FIRC].clk);
	if (ret)
		return ret;
	ret = exword_pfd_set_rate(data, pfd, rate);
	if (ret)
		return ret;
	return exword_select_spll(data, data->core_mux);
}

static int exword_set_mode(struct exword_cpufreq *data, struct clk *arm,
			   struct clk *core, bool hsrun)
{
	u32 mode;
	int ret;

	ret = clk_set_parent(arm, core);
	if (ret)
		return ret;
	ret = readl_poll_timeout_atomic(data->smc1 + SMC1_PMSTAT, mode,
					(mode & 0xff) == (hsrun ? SMC1_STAT_HSRUN : SMC1_STAT_RUN),
					1, 1000);
	if (ret)
		return ret;
	return readl_poll_timeout_atomic(data->pmc1 + PMC1_STATUS, mode,
					 !(mode & PMC1_LDOVLF), 1, 1000);
}

/*
 * Uses the shared mutex-serialized M4 MU channel 2 RPC in exword_power.c so
 * dynamic CPUFreq (ondemand/conservative) never races with RTC accesses.
 */
static int exword_stock_command(struct exword_cpufreq *data, u16 command,
				u32 argument, u8 *response)
{
	u32 value = 0;
	u8 rx_len = sizeof(value);
	int ret;

	if (command == STOCK_PMIC_SET_A7 && argument)
		data->stock_raise_requested = true;

	ret = exword_mu_rpc(command, &argument, sizeof(argument),
			    response ? &value : NULL,
			    response ? &rx_len : NULL);
	if (ret)
		return ret;

	if (response) {
		if (rx_len != sizeof(u32) || value > U8_MAX)
			return -EBADMSG;
		*response = value;
	}
	return 0;
}

static int exword_stock_set_voltage(struct exword_cpufreq *data, bool hsrun)
{
	u8 vsel, vsel2;
	u8 sel = hsrun ? STOCK_PMIC_HSRUN_SEL : STOCK_PMIC_RUN_SEL;
	int ret;

	if (hsrun) {
		/* Confirm that the M4 PMIC service responds before requesting a change. */
		ret = exword_stock_command(data, STOCK_PMIC_READ, STOCK_PMIC_A7_VSEL, &vsel);
		if (ret)
			return ret;
	}
	ret = exword_stock_command(data, STOCK_PMIC_SET_A7, hsrun, NULL);
	if (ret)
		return ret;
	ret = exword_stock_command(data, STOCK_PMIC_READ, STOCK_PMIC_A7_VSEL, &vsel);
	if (ret)
		return ret;
	ret = exword_stock_command(data, STOCK_PMIC_READ, STOCK_PMIC_A7_VSEL2, &vsel2);
	if (ret)
		return ret;
	if (vsel != ((sel << 4) | sel) || (vsel2 & 0xf) != sel) {
		dev_err(data->dev, "A7 PMIC readback mismatch for %s: 0x%02x/0x%02x\n",
			hsrun ? "HSRUN" : "RUN", vsel, vsel2);
		return -EIO;
	}
	if (!hsrun) {
		data->stock_raise_requested = false;
		return 0;
	}
	/*
	 * The M4 RPC only programs the PMIC VSEL registers; the readback above
	 * confirms the register value, not that the rail has reached it. Unlike
	 * the regulator framework path (which applies ramp/settling delay),
	 * nothing waits here, so the clock could be raised before the voltage.
	 * The PMIC datasheet slew rate is not verified; ~125 mV step needs
	 * tens of us at typical DVS slew rates, so wait a conservative 0.5-1 ms.
	 * Callers run in process context (cpufreq ->target, clk/mutex users).
	 */
	usleep_range(500, 1000);
	return 0;
}

static int exword_raise_voltage(struct exword_cpufreq *data)
{
	int ret, uv;

	if (data->stock_mu)
		return exword_stock_set_voltage(data, true);
	ret = regulator_set_voltage_triplet(data->vdd, EXWORD_HSRUN_MIN_UV,
					    EXWORD_HSRUN_TARGET_UV, EXWORD_CORE_MAX_UV);
	if (ret)
		return ret;
	uv = regulator_get_voltage(data->vdd);
	if (uv < EXWORD_HSRUN_MIN_UV || uv > EXWORD_CORE_MAX_UV)
		return uv < 0 ? uv : -ERANGE;
	return 0;
}

static void exword_restore_run_voltage(struct exword_cpufreq *data)
{
	int ret;

	if (data->stock_mu) {
		if (!data->stock_raise_requested)
			return;
		ret = exword_stock_set_voltage(data, false);
	} else if (data->vdd) {
		ret = regulator_set_voltage(data->vdd, data->run_uv, data->run_uv);
	} else {
		/* No HSRUN voltage control (default build): nothing to restore. */
		return;
	}
	if (ret)
		dev_err(data->dev, "failed to restore A7 RUN voltage: %d\n", ret);
}

static int exword_cpufreq_switch_mode(struct exword_cpufreq *data,
				      struct clk *arm, struct clk *pfd,
				      unsigned long rate, bool hsrun)
{
	struct clk *firc = data->clocks[FIRC].clk;
	struct clk *new_core = data->clocks[hsrun ? HSRUN_CORE : RUN_CORE].clk;
	struct clk *old_mux = data->core_mux;
	struct clk *new_mux = data->inactive_mux;
	struct clk *new_mux_parent = clk_get_parent(new_mux);
	unsigned long old_rate = clk_get_rate(arm);
	int ret;

	if (!new_mux_parent || (readl(data->smc1 + SMC1_PMSTAT) & 0xff) !=
	    (hsrun ? SMC1_STAT_RUN : SMC1_STAT_HSRUN))
		return -EBUSY;
	if (data->scg1 && (rate == EXWORD_HSRUN_720_RATE || old_rate == EXWORD_HSRUN_720_RATE) &&
	    !exword_spll_outputs_idle(data->scg1)) {
		dev_err(data->dev, "SPLL peripheral outputs are active\n");
		return -EBUSY;
	}

	if (hsrun) {
		ret = exword_raise_voltage(data);
		if (ret) {
			dev_err(data->dev, "failed to prepare A7 HSRUN voltage: %d\n", ret);
			goto restore_voltage;
		}
	}

	/* Keep both modes on FIRC while changing the PFD and the SMC mode. */
	ret = clk_set_parent(new_mux, firc);
	if (ret)
		goto restore_voltage;
	if (clk_get_rate(new_core) != clk_get_rate(firc)) {
		ret = -EINVAL;
		goto restore_idle_mux;
	}
	ret = clk_set_parent(old_mux, firc);
	if (ret)
		goto restore_idle_mux;
	ret = exword_pfd_set_rate(data, pfd, rate);
	if (ret)
		goto restore_rate;
	ret = exword_set_mode(data, arm, new_core, hsrun);
	if (ret)
		goto restore_rate;
	ret = exword_select_spll(data, new_mux);
	if (ret)
		goto restore_rate;
	if (clk_get_rate(arm) != rate) {
		ret = -EIO;
		goto restore_rate;
	}

	data->core = new_core;
	data->core_mux = new_mux;
	data->inactive_mux = old_mux;
	if (!hsrun)
		exword_restore_run_voltage(data);
	if (data->stock_mu)
		dev_dbg(data->dev, "A7 entered %s at %lu kHz\n",
			hsrun ? "HSRUN" : "RUN", rate / 1000);
	return 0;

restore_rate:
	if (clk_set_parent(new_mux, firc) ||
	    exword_set_mode(data, arm, data->core, !hsrun) ||
	    exword_pfd_set_rate(data, pfd, old_rate) ||
	    exword_select_spll(data, old_mux) || clk_get_rate(arm) != old_rate) {
		dev_crit(data->dev, "failed to restore A7 clock after mode switch: %d\n", ret);
		return ret;
	}
restore_idle_mux:
	if (clk_set_parent(new_mux, new_mux_parent))
		dev_err(data->dev, "failed to restore the inactive A7 clock source\n");
restore_voltage:
	if (hsrun)
		exword_restore_run_voltage(data);
	return ret;
}

static int exword_cpufreq_set_index(struct exword_cpufreq *data,
				    struct cpufreq_policy *policy,
				    unsigned int index, bool is_boot)
{
	struct clk *arm = policy->clk;
	struct clk *spll = data->clocks[SPLL].clk;
	struct clk *pfd = exword_spll_pfd(spll);
	struct clk *old_parent;
	unsigned long old_rate = clk_get_rate(arm);
	unsigned long rate = data->table[index].driver_data;
	unsigned long nic_rate = clk_get_rate(data->clocks[NIC0].clk);
	bool hsrun = rate > EXWORD_RUN_MAX_RATE;
	int ret, restore_ret;

	if (!pfd || clk_get_rate(pfd) != old_rate ||
	    clk_get_rate(clk_get_parent(pfd)) != exword_spll_vco_rate(old_rate) ||
	    !nic_rate || rate <= nic_rate ||
	    !clk_is_match(clk_get_parent(arm), data->core) ||
	    !clk_is_match(clk_get_parent(data->core_mux), spll))
		return -EBUSY;
	if (old_rate == rate)
		return 0;
	if ((data->vdd || data->stock_mu) && hsrun !=
	    clk_is_match(data->core, data->clocks[HSRUN_CORE].clk))
		return exword_cpufreq_switch_mode(data, arm, pfd, rate, hsrun);

	/* The inactive mode's mux can also hold the SPLL enabled. */
	old_parent = clk_get_parent(data->inactive_mux);
	if (IS_ERR_OR_NULL(old_parent))
		return -ENODEV;
	ret = clk_set_parent(data->inactive_mux, data->clocks[FIRC].clk);
	if (ret)
		return ret;

	ret = exword_cpufreq_set_rate(data, pfd, rate);
	if (!ret && clk_get_rate(arm) != rate)
		ret = -EIO;
	if (ret) {
		if (clk_get_rate(pfd) == old_rate)
			restore_ret = exword_select_spll(data, data->core_mux);
		else
			restore_ret = exword_cpufreq_set_rate(data, pfd, old_rate);
		if (restore_ret || clk_get_rate(arm) != old_rate)
			dev_err(data->dev, "failed to restore the previous A7 clock rate\n");
	}

	restore_ret = clk_set_parent(data->inactive_mux, old_parent);
	if (restore_ret)
		dev_err(data->dev, "failed to restore the inactive A7 clock source: %d\n",
			restore_ret);
	return ret;
}

static int exword_cpufreq_target(struct cpufreq_policy *policy,
				 unsigned int index)
{
	struct exword_cpufreq *data = cpufreq_get_driver_data();

	return exword_cpufreq_set_index(data, policy, index, false);
}

/*
 * System suspend: step down to the slowest RUN-mode entry (this also leaves
 * HSRUN and drops the PMIC back to the 1.00 V RUN setting), then park the A7
 * core mux on the 48 MHz FIRC so exword_power can enter SMC1 STOP from RUN.
 * policy->cur is left untouched; resume restores the saved table entry.
 */
static int exword_cpufreq_suspend(struct cpufreq_policy *policy)
{
	struct exword_cpufreq *data = cpufreq_get_driver_data();
	struct cpufreq_frequency_table *pos;
	unsigned int low_freq = UINT_MAX;
	int low = -1;
	int ret;

	data->suspend_index = cpufreq_frequency_table_get_index(policy, policy->cur);

	cpufreq_for_each_valid_entry(pos, data->table) {
		if (pos->driver_data <= EXWORD_RUN_MAX_RATE && pos->frequency < low_freq) {
			low_freq = pos->frequency;
			low = pos - data->table;
		}
	}
	if (low < 0)
		return 0;

	ret = exword_cpufreq_set_index(data, policy, low, false);
	if (ret) {
		dev_warn(data->dev, "suspend: cannot drop to %u kHz: %d\n", low_freq, ret);
		return 0;
	}
	exword_restore_run_voltage(data);

	ret = clk_set_parent(data->core_mux, data->clocks[FIRC].clk);
	if (ret) {
		dev_warn(data->dev, "suspend: cannot park A7 on FIRC: %d\n", ret);
		return 0;
	}
	data->parked_on_firc = true;
	dev_info(data->dev, "suspend: A7 parked on FIRC %lu kHz (RUN, %u kHz on resume)\n",
		 clk_get_rate(policy->clk) / 1000,
		 data->suspend_index >= 0 ? data->table[data->suspend_index].frequency : 0);
	return 0;
}

static int exword_cpufreq_resume(struct cpufreq_policy *policy)
{
	struct exword_cpufreq *data = cpufreq_get_driver_data();
	int ret;

	if (data->parked_on_firc) {
		data->parked_on_firc = false;
		ret = exword_select_spll(data, data->core_mux);
		if (ret)
			dev_err(data->dev, "resume: cannot return A7 to SPLL: %d\n", ret);
	}

	if (data->suspend_index >= 0) {
		ret = exword_cpufreq_set_index(data, policy, data->suspend_index, false);
		if (ret)
			dev_err(data->dev, "resume: cannot restore %u kHz: %d\n",
				data->table[data->suspend_index].frequency, ret);
	}
	data->suspend_index = -1;
	policy->cur = clk_get_rate(policy->clk) / 1000;
	return 0;
}

static struct cpufreq_driver exword_cpufreq_driver = {
	.name = "exword-dy890",
	.init = exword_cpufreq_init,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = exword_cpufreq_target,
	.get = cpufreq_generic_get,
	.suspend = exword_cpufreq_suspend,
	.resume = exword_cpufreq_resume,
	.attr = cpufreq_generic_attr,
};

static void exword_cpufreq_unregister(void *driver)
{
	cpufreq_unregister_driver(driver);
	exword_cpufreq_driver.driver_data = NULL;
}

static int exword_cpufreq_enable_hsrun(struct exword_cpufreq *data)
{
	struct device *dev = data->dev;
	struct regulator *vdd;
	int uv, ret;

	vdd = devm_regulator_get_optional(dev, "cpu");
	if (IS_ERR(vdd))
		return PTR_ERR(vdd);
	ret = regulator_is_supported_voltage(vdd, EXWORD_HSRUN_MIN_UV,
					     EXWORD_CORE_MAX_UV);
	if (ret <= 0)
		return ret < 0 ? ret : -EINVAL;
	uv = regulator_get_voltage(vdd);
	if (uv < EXWORD_RUN_MIN_UV || uv > EXWORD_CORE_MAX_UV)
		return uv < 0 ? uv : -ERANGE;

	data->run_uv = uv;
	data->vdd = vdd;
	return 0;
}

static int exword_cpufreq_hsrun_available(struct exword_cpufreq *data)
{
	struct device *dev = data->dev;

	data->pmc1 = devm_ioremap(dev, PMC1_BASE, PMC1_CTRL + sizeof(u32));
	data->smc1 = devm_ioremap(dev, SMC1_BASE, SMC1_PMSTAT + sizeof(u32));
	if (!data->pmc1 || !data->smc1)
		return -ENOMEM;
	if ((readl(data->pmc1 + PMC1_CTRL) & PMC1_LDOEN) ||
	    !(readl(data->smc1 + SMC1_PMPROT) & SMC1_ALLOW_HSRUN) ||
	    (readl(data->smc1 + SMC1_PMSTAT) & 0xff) != SMC1_STAT_RUN)
		return -EOPNOTSUPP;
	return 0;
}

static int exword_cpufreq_enable_stock_hsrun(struct exword_cpufreq *data)
{
	struct device *dev = data->dev;
	void __iomem *pmc0_ctrl;

	/* The factory transition sets LDOOKDIS before changing the A7 mode. */
	pmc0_ctrl = devm_ioremap(dev, PMC0_CTRL, sizeof(u32));
	if (!pmc0_ctrl)
		return -ENOMEM;
	if (!(readl(pmc0_ctrl) & PMC0_LDOOKDIS))
		return -EOPNOTSUPP;
	data->stock_mu = true;
	return 0;
}

static void exword_cpufreq_enable_720(struct exword_cpufreq *data, struct clk *pfd)
{
	void __iomem *scg1;
	struct clk *vco = clk_get_parent(pfd);

	if (clk_get_rate(clk_get_parent(vco)) != 24000000) {
		dev_warn(data->dev, "720 MHz requires a 24 MHz SPLL reference\n");
		return;
	}
	scg1 = devm_ioremap(data->dev, SCG1_BASE, SCG1_SPLLPFD + sizeof(u32));
	if (!scg1) {
		dev_warn(data->dev, "cannot map SCG1 for 720 MHz\n");
		return;
	}
	if (!exword_spll_outputs_idle(scg1)) {
		dev_warn(data->dev, "720 MHz unavailable: SPLLDIV=0x%08x SPLLPFD=0x%08x\n",
			 readl(scg1 + SCG1_SPLLDIV), readl(scg1 + SCG1_SPLLPFD));
		return;
	}
	data->scg1 = scg1;
}

static int exword_cpufreq_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exword_cpufreq *data;
	struct clk *arm, *parent, *pfd;
	unsigned long boot_rate, nic_rate, max_rate, rate_limit;
	unsigned int i, count = 0;
	bool hsrun, boot_listed = false;
	bool regulator, experimental;
	int ret;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->dev = dev;
	for (i = 0; i < NUM_CLOCKS; i++)
		data->clocks[i].id = clock_names[i];
	ret = devm_clk_bulk_get(dev, NUM_CLOCKS, data->clocks);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get the A7 clocks\n");

	arm = data->clocks[ARM].clk;
	parent = clk_get_parent(arm);
	hsrun = clk_is_match(parent, data->clocks[HSRUN_CORE].clk);
	if (!hsrun && !clk_is_match(parent, data->clocks[RUN_CORE].clk))
		return dev_err_probe(dev, -ENODEV, "unsupported boot clock mode\n");
	data->core = hsrun ? data->clocks[HSRUN_CORE].clk : data->clocks[RUN_CORE].clk;
	data->core_mux = data->clocks[hsrun ? HSRUN_MUX : RUN_MUX].clk;
	data->inactive_mux = data->clocks[hsrun ? RUN_MUX : HSRUN_MUX].clk;
	if (!clk_is_match(clk_get_parent(data->core_mux), data->clocks[SPLL].clk))
		return dev_err_probe(dev, -ENODEV, "boot clock does not use the SPLL\n");

	/* Keep the boot voltage and mode. NXP requires A7 to run above NIC0. */
	boot_rate = clk_get_rate(arm);
	nic_rate = clk_get_rate(data->clocks[NIC0].clk);
	max_rate = hsrun ? 528000000 : EXWORD_RUN_MAX_RATE;
	pfd = exword_spll_pfd(data->clocks[SPLL].clk);
	if (!nic_rate || boot_rate <= nic_rate || boot_rate > max_rate ||
	    !pfd || clk_get_rate(pfd) != boot_rate ||
	    clk_get_rate(clk_get_parent(pfd)) != EXWORD_SPLL_STOCK_VCO)
		return dev_err_probe(dev, -ENODEV,
				     "unsupported boot clock rates: A7 %lu Hz, NIC0 %lu Hz\n",
				     boot_rate, nic_rate);

	/* The factory RUN rates share the same voltage and SPLL frequency. */
	rate_limit = boot_rate;
	if (!hsrun) {
		for (i = 0; i < ARRAY_SIZE(stock_rates); i++) {
			if (stock_rates[i] == boot_rate) {
				rate_limit = max_rate;
				break;
			}
		}
	}
	regulator = of_property_present(dev->of_node, "cpu-supply");
	experimental = of_property_present(dev->of_node, "casio,experimental-stock-hsrun");
	if (!hsrun && rate_limit == max_rate && (regulator || experimental)) {
		ret = exword_cpufreq_hsrun_available(data);
		if (!ret)
			ret = regulator ? exword_cpufreq_enable_hsrun(data) :
					  exword_cpufreq_enable_stock_hsrun(data);
		if (ret == -EPROBE_DEFER)
			return ret;
		if (ret)
			dev_warn(dev, "HSRUN unavailable: %d\n", ret);
		else
			rate_limit = EXWORD_HSRUN_STOCK_RATE;
	}
	if (data->stock_mu &&
	    of_property_present(dev->of_node, "casio,experimental-hsrun-720mhz"))
		exword_cpufreq_enable_720(data, pfd);

	of_property_read_u32(dev->of_node, "casio,boot-freq-khz", &data->boot_freq_khz);

	for (i = 0; i < ARRAY_SIZE(stock_rates); i++) {
		unsigned long rate = stock_rates[i];

		if (rate <= nic_rate || rate > rate_limit)
			continue;
		if (data->stock_mu && rate > EXWORD_RUN_MAX_RATE &&
		    (data->scg1 || rate != EXWORD_HSRUN_STOCK_RATE))
			continue;
		if (rate / 1000 == boot_rate / 1000) {
			rate = boot_rate;
			boot_listed = true;
		}
		data->table[count].frequency = rate / 1000;
		data->table[count++].driver_data = rate;
	}
	if (!boot_listed) {
		data->table[count].frequency = boot_rate / 1000;
		data->table[count++].driver_data = boot_rate;
	}
	if (data->scg1) {
		data->table[count].frequency = EXWORD_HSRUN_720_RATE / 1000;
		data->table[count++].driver_data = EXWORD_HSRUN_720_RATE;
	}
	if (count == 1)
		return dev_err_probe(dev, -ENODEV,
				     "no alternate stock rate in %s: A7 %lu Hz, NIC0 %lu Hz\n",
				     hsrun ? "HSRUN" : "RUN", boot_rate, nic_rate);
	data->table[count].frequency = CPUFREQ_TABLE_END;

	if (exword_cpufreq_driver.driver_data)
		return -EBUSY;
	exword_cpufreq_driver.driver_data = data;
	ret = cpufreq_register_driver(&exword_cpufreq_driver);
	if (ret) {
		exword_cpufreq_driver.driver_data = NULL;
		return dev_err_probe(dev, ret, "failed to register CPUFreq\n");
	}
	ret = devm_add_action_or_reset(dev, exword_cpufreq_unregister,
				       &exword_cpufreq_driver);
	if (ret)
		return ret;
	dev_info(dev, "CPUFreq registered in %s: A7 %lu Hz, NIC0 %lu Hz, %u rates\n",
		 hsrun ? "HSRUN" : "RUN", boot_rate, nic_rate, count);
	if (data->stock_mu)
		dev_info(dev, "dynamic HSRUN enabled up to %lu kHz (327.7 MHz RUN @ 1.00V <-> HSRUN @ 1.125V)\n",
			 (data->scg1 ? EXWORD_HSRUN_720_RATE : EXWORD_HSRUN_STOCK_RATE) / 1000);
	return 0;
}

static const struct of_device_id exword_cpufreq_of_match[] = {
	{ .compatible = "casio,exword-dy890-cpufreq" },
	{ }
};

static struct platform_driver exword_cpufreq_platform_driver = {
	.probe = exword_cpufreq_probe,
	.driver = {
		.name = "exword-dy890-cpufreq",
		.of_match_table = exword_cpufreq_of_match,
	},
};
builtin_platform_driver(exword_cpufreq_platform_driver);

MODULE_LICENSE("GPL");
