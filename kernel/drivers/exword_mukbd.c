// SPDX-License-Identifier: GPL-2.0
/*
 * exword_mukbd.c - CASIO EX-word DY890 (NXP i.MX 7ULP) direct 9x8 GPIO matrix
 * keyboard driver.
 *
 * Background:
 *   On the DY890, the physical 48-key matrix is wired to M4-domain RGPIO0
 *   (PTA/PTB @ 0x4100F000) and IOMUXC0/PCTLA/PCTLB (0x4103D000/F000/40000).
 *   When stock M4 firmware handles a keypress while Linux runs on A7, M4
 *   triggers an immediate hardware reset.
 *
 *   Instead of relying on M4's single-key MU_B forwarding, this driver:
 *     1. Disables M4's PCTLA/PCTLB column pin interrupts (identical to M4's
 *        own 0x1ffdb5d4 routine) so M4 stays peacefully in idle WFI.
 *     2. Drives the 9 row pins via IOMUXC0/RGPIO0 (identical to M4 0x1ffd8412)
 *        and reads the 8 column pins every 15 ms with 2-sample debounce.
 *     3. Maps all 48 physical keys (exact 9x8 table extracted from M4 @ 0x1ffd0e14)
 *        with full multi-key rollover (Shift + key, Ctrl + C, Fn layer for 0-9
 *        and shell symbols).
 *
 *   Lid (Hall sensor on PTB7, 1 = open / 0 = closed):
 *     Stock M4 arms PCTLB_PCR7 (either edge, 0x1ffd772a) and its ISR 0x1ffd7782
 *     forwards every lid edge to the A7 / M4 power task. With Linux on A7 that
 *     ends in a spurious reset, so at probe this driver
 *       - disables M4 lid monitoring via MU command 0x8002 arg=0
 *         (dispatcher 0x1ffd5510 -> 0x1ffd7844(0): clears 0x1ffea028), and
 *       - clears PCTLB_PCR7 IRQC like M4's own 0x1ffd77fc,
 *     then debounces PTB7 itself and reports SW_LID (closed -> LCD sleep).
 *     The polarity matches M4 0x1ffd7718 / boot check 0x1ffe2612 (PTB7=1 = open).
 */
#include <linux/delay.h>
#include <linux/input.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/workqueue.h>

void exword_drm_set_lid_blank(bool closed);
int exword_mu_rpc(u16 command, const void *tx, u8 tx_len, void *rx, u8 *rx_len);

void __weak exword_drm_set_lid_blank(bool closed) { }
int __weak exword_mu_rpc(u16 command, const void *tx, u8 tx_len,
			 void *rx, u8 *rx_len)
{
	return -ENODEV;
}

#define RGPIO0_PA    0x4100F000UL /* PTA @ +0x00, PTB @ +0x40 */
#define IOMUXC0_PA   0x4103D000UL /* PTA0..31 @ +0x00, PTB0..19 @ +0x80 */
#define PCTLA_PA     0x4103F000UL /* GICLR @ +0x88, GICHR @ +0x8C, ISFR @ +0xA0 */
#define PCTLB_PA     0x41040000UL /* PCR6 @ +0x18, PCR7 @ +0x1C, ISFR @ +0xA0 */

#define PTB7_LID_BIT BIT(7)       /* Hall sensor: 1 = open, 0 = closed */
#define PCR_IRQC_MASK GENMASK(19, 16)
#define MU_CMD_LID_NOTIFY 0x8002u  /* M4 0x1ffd7844: arg 0 = stop lid events */

#define GPIO_PCOR    0x08u
#define GPIO_PDIR    0x10u
#define GPIO_PDDR    0x14u

#define NUM_ROWS     9u
#define NUM_COLS     8u
#define POLL_MS      15u

struct kbd_pin {
	u8 port; /* 0 = PTA, 1 = PTB */
	u8 pin;
};

/* Extracted directly from M4 firmware @ 0x1ffd0d48 (entries 0..7) */
static const struct kbd_pin col_pins[NUM_COLS] = {
	{ 1,  6 }, /* col 0: PTB6 (Power row 0 only) */
	{ 0,  3 }, /* col 1: PTA3  */
	{ 0, 13 }, /* col 2: PTA13 */
	{ 0, 14 }, /* col 3: PTA14 */
	{ 0, 18 }, /* col 4: PTA18 */
	{ 0, 19 }, /* col 5: PTA19 */
	{ 0, 23 }, /* col 6: PTA23 */
	{ 0, 31 }, /* col 7: PTA31 */
};

/* Extracted directly from M4 firmware @ 0x1ffd0d48 (entries 8..16) */
static const struct kbd_pin row_pins[NUM_ROWS] = {
	{ 1,  2 }, /* row 0: PTB2  (Power key) */
	{ 0,  9 }, /* row 1: PTA9  (Top dict keys 0xC0..0xC5) */
	{ 0,  2 }, /* row 2: PTA2  (Home key 0xC6) */
	{ 0, 11 }, /* row 3: PTA11 */
	{ 0, 15 }, /* row 4: PTA15 */
	{ 0, 16 }, /* row 5: PTA16 */
	{ 0, 17 }, /* row 6: PTA17 */
	{ 0, 20 }, /* row 7: PTA20 */
	{ 0, 21 }, /* row 8: PTA21 */
};

/* Exact 9x8 Casio keycode table extracted from M4 firmware @ 0x1ffd0e14 */
static const u16 casio_matrix[NUM_ROWS][NUM_COLS] = {
	/* row 0 */ { 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
	/* row 1 */ { 0x00, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0x00, 0xc5 },
	/* row 2 */ { 0x00, 0xc6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
	/* row 3 */ { 0x00, 0x71, 0x77, 0x61, 0xa0, 0x7a, 0xd2, 0x9b },
	/* row 4 */ { 0x00, 0x65, 0x73, 0x64, 0x78, 0x9c, 0x00, 0xdc },
	/* row 5 */ { 0x00, 0x72, 0x74, 0x66, 0x63, 0x76, 0x95, 0x62 },
	/* row 6 */ { 0x00, 0x75, 0x69, 0x6a, 0x6e, 0x68, 0x94, 0x91 },
	/* row 7 */ { 0x00, 0x6f, 0x6b, 0x6d, 0x79, 0x67, 0x90, 0x92 },
	/* row 8 */ { 0x00, 0x70, 0x6c, 0xa3, 0x96, 0xdd, 0xd7, 0x93 },
};

/* Sentinel internal code for the Fn layer modifier (not sent to input core) */
#define KEY_EXWORD_FN  0xFFFFu

/* Base Linux keymap for each (row, col) */
static const u16 base_keymap[NUM_ROWS][NUM_COLS] = {
	/* row 0: Power (logged only, no accidental shutdown) */
	{ 0, 0, 0, 0, 0, 0, 0, 0 },
	/* row 1: Top 6 dictionary keys -> F1..F6 */
	{ 0, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, 0, KEY_F6 },
	/* row 2: Home key -> Alt (Fn+Home = Super; Tab remains on (4,5)) */
	{ 0, KEY_LEFTALT, 0, 0, 0, 0, 0, 0 },
	/* row 3: q, w, a, Shift(0xa0), z, 0xd2(Ctrl), 0x9b(Fn) */
	{ 0, KEY_Q, KEY_W, KEY_A, KEY_LEFTSHIFT, KEY_Z, KEY_LEFTCTRL, KEY_EXWORD_FN },
	/* row 4: e, s, d, x, 0x9c(Tab), --, 0xdc(-) */
	{ 0, KEY_E, KEY_S, KEY_D, KEY_X, KEY_TAB, 0, KEY_MINUS },
	/* row 5: r, t, f, c, v, 0x95(Esc/戻る), b */
	{ 0, KEY_R, KEY_T, KEY_F, KEY_C, KEY_V, KEY_ESC, KEY_B },
	/* row 6: u, i, j, n, h, 0x94(Enter/決定), 0x91(Down) */
	{ 0, KEY_U, KEY_I, KEY_J, KEY_N, KEY_H, KEY_ENTER, KEY_DOWN },
	/* row 7: o, k, m, y, g, 0x90(Up), 0x92(Left) */
	{ 0, KEY_O, KEY_K, KEY_M, KEY_Y, KEY_G, KEY_UP, KEY_LEFT },
	/* row 8: p, l, 0xa3(Space), 0x96(Backspace/削除), 0xdd(/), 0xd7(.), 0x93(Right) */
	{ 0, KEY_P, KEY_L, KEY_SPACE, KEY_BACKSPACE, KEY_SLASH, KEY_DOT, KEY_RIGHT },
};

/* Fn-layer mapping: hold Fn (0x9b) + QWERTY row = 1..0, ASDF row = symbols, ZXCV = / ` . */
static u16 fn_translate(u16 base)
{
	switch (base) {
	case KEY_Q: return KEY_1;
	case KEY_W: return KEY_2;
	case KEY_E: return KEY_3;
	case KEY_R: return KEY_4;
	case KEY_T: return KEY_5;
	case KEY_Y: return KEY_6;
	case KEY_U: return KEY_7;
	case KEY_I: return KEY_8;
	case KEY_O: return KEY_9;
	case KEY_P: return KEY_0;

	case KEY_A: return KEY_MINUS;      /* - / _ */
	case KEY_S: return KEY_EQUAL;      /* = / + */
	case KEY_D: return KEY_LEFTBRACE;  /* [ / { */
	case KEY_F: return KEY_RIGHTBRACE; /* ] / } */
	case KEY_G: return KEY_BACKSLASH;  /* \ / | */
	case KEY_H: return KEY_SEMICOLON;  /* ; / : */
	case KEY_J: return KEY_APOSTROPHE; /* ' / " */
	case KEY_K: return KEY_COMMA;      /* , / < */
	case KEY_L: return KEY_DOT;        /* . / > */

	case KEY_Z: return KEY_GRAVE;      /* ` / ~ */
	case KEY_X: return KEY_SLASH;      /* / / ? */
	case KEY_BACKSPACE: return KEY_DELETE;

	/* Fn + dictionary keys / Home / Space / Esc: keys with no physical key */
	case KEY_F1: return KEY_F7;
	case KEY_F2: return KEY_F8;
	case KEY_F3: return KEY_F9;
	case KEY_F4: return KEY_F10;
	case KEY_F5: return KEY_F11;
	case KEY_F6: return KEY_F12;
	case KEY_LEFTALT: return KEY_LEFTMETA; /* Fn+Home = Super */
	case KEY_SPACE: return KEY_INSERT;
	case KEY_ESC:   return KEY_SYSRQ;
	case KEY_UP:    return KEY_PAGEUP;
	case KEY_DOWN:  return KEY_PAGEDOWN;
	case KEY_LEFT:  return KEY_HOME;
	case KEY_RIGHT: return KEY_END;
	default: return base;
	}
}

struct exword_kbd {
	struct device *dev;
	struct input_dev *input;
	void __iomem *rgpio0;
	void __iomem *iomuxc0;
	void __iomem *pctla;
	void __iomem *pctlb;
	struct delayed_work poll_work;

	u8 raw_prev[NUM_ROWS];
	u8 stable[NUM_ROWS];
	u16 emitted[NUM_ROWS][NUM_COLS];
	bool fn_held;
	bool lid_raw_prev;
	bool lid_closed;
};

static void kbd_silence_m4_irqs(struct exword_kbd *kbd)
{
	/* Match M4's own disable routines @ 0x1ffdb5d4 (kbd) & 0x1ffd77fc (lid PTB7) */
	writel_relaxed(0x0000808Cu, kbd->pctla + 0x8Cu); /* PCTLA_GICHR: PTA18,19,23,31 IRQC=0 */
	writel_relaxed(0x00006008u, kbd->pctla + 0x88u); /* PCTLA_GICLR: PTA3,13,14 IRQC=0 */
	writel_relaxed(0x00000000u, kbd->pctlb + 0x18u); /* PCTLB_PCR6:  PTB6 Power IRQC=0 */
	writel_relaxed(0x00000000u, kbd->pctlb + 0x1Cu); /* PCTLB_PCR7:  PTB7 Lid Hall IRQC=0 */
	/* W1C only the keyboard pins; do not clear other PTA pins' ISFR flags */
	writel_relaxed(0x808C6008u, kbd->pctla + 0xA0u);
	writel_relaxed(0x000000C0u, kbd->pctlb + 0xA0u); /* clear PTB6 & PTB7 ISFR */
	dsb();
}

static void kbd_set_row(struct exword_kbd *kbd, unsigned int row, bool active)
{
	const struct kbd_pin *p = &row_pins[row];
	void __iomem *gpio = kbd->rgpio0 + (p->port ? 0x40u : 0x00u);
	u32 mux_off = ((p->port ? 0x20u : 0x00u) + p->pin) * 4u;
	u32 bit = 1u << p->pin;

	if (active) {
		writel_relaxed(bit, gpio + GPIO_PCOR);
		writel_relaxed(0x00020100u, kbd->iomuxc0 + mux_off);
		writel_relaxed(readl_relaxed(gpio + GPIO_PDDR) | bit, gpio + GPIO_PDDR);
	} else {
		writel_relaxed(0x00000000u, kbd->iomuxc0 + mux_off);
	}
	dsb();
}

static u8 kbd_read_row_cols(struct exword_kbd *kbd, unsigned int row)
{
	u32 pdir;
	u8 mask = 0;
	unsigned int c;

	kbd_set_row(kbd, row, true);
	udelay(10);

	if (row == 0) {
		pdir = readl_relaxed(kbd->rgpio0 + 0x40u + GPIO_PDIR);
		if (!(pdir & (1u << col_pins[0].pin)))
			mask |= 1u << 0;
	} else {
		pdir = readl_relaxed(kbd->rgpio0 + GPIO_PDIR);
		for (c = 1; c < NUM_COLS; c++) {
			if (casio_matrix[row][c] && !(pdir & (1u << col_pins[c].pin)))
				mask |= 1u << c;
		}
	}

	kbd_set_row(kbd, row, false);
	udelay(4);
	return mask;
}

static void kbd_handle_edge(struct exword_kbd *kbd, unsigned int r, unsigned int c, bool pressed)
{
	u16 casio = casio_matrix[r][c];
	u16 base = base_keymap[r][c];

	if (base == KEY_EXWORD_FN) {
		kbd->fn_held = pressed;
		pr_info("exword-kbd: r=%u c=%u casio=0x%02x FN %s\n",
			r, c, casio, pressed ? "down" : "up");
		return;
	}

	if (pressed) {
		u16 code = kbd->fn_held ? fn_translate(base) : base;

		kbd->emitted[r][c] = code;
		pr_info("exword-kbd: r=%u c=%u casio=0x%02x -> key=%u\n",
			r, c, casio, code);
		if (code) {
			input_report_key(kbd->input, code, 1);
			input_sync(kbd->input);
		}
	} else {
		u16 code = kbd->emitted[r][c];

		kbd->emitted[r][c] = 0;
		if (code) {
			input_report_key(kbd->input, code, 0);
			input_sync(kbd->input);
		}
	}
}

static void exword_kbd_poll(struct work_struct *work)
{
	struct exword_kbd *kbd = container_of(work, struct exword_kbd, poll_work.work);
	unsigned int r, c;

	/*
	 * M4 re-arms PTB6/PTB7 from some of its own paths (e.g. 0x1ffd7e00 ->
	 * 0x1ffd7750). Silence them again before an edge can reach M4.
	 */
	if ((readl_relaxed(kbd->pctlb + 0x18u) | readl_relaxed(kbd->pctlb + 0x1Cu)) &
	    PCR_IRQC_MASK) {
		kbd_silence_m4_irqs(kbd);
		dev_warn_ratelimited(kbd->dev, "M4 re-armed PTB6/PTB7 IRQ, silenced again\n");
	}

	for (r = 0; r < NUM_ROWS; r++) {
		u8 cur = kbd_read_row_cols(kbd, r);
		u8 confirmed = (cur & kbd->raw_prev[r]) |
			       (kbd->stable[r] & (cur | kbd->raw_prev[r]));
		u8 diff = confirmed ^ kbd->stable[r];

		kbd->raw_prev[r] = cur;
		if (diff) {
			kbd->stable[r] = confirmed;
			for (c = 0; c < NUM_COLS; c++) {
				if (diff & (1u << c))
					kbd_handle_edge(kbd, r, c, !!(confirmed & (1u << c)));
			}
		}
	}

	/* Poll Hall lid sensor on PTB7 (1 = open, 0 = closed) with 2-sample debounce */
	{
		bool lid_cur = !(readl_relaxed(kbd->rgpio0 + 0x40u + GPIO_PDIR) & PTB7_LID_BIT);

		if (lid_cur == kbd->lid_raw_prev && lid_cur != kbd->lid_closed) {
			kbd->lid_closed = lid_cur;
			pr_info("exword-kbd: lid %s\n", lid_cur ? "closed" : "opened");
			input_report_switch(kbd->input, SW_LID, lid_cur ? 1 : 0);
			input_sync(kbd->input);
			exword_drm_set_lid_blank(lid_cur);
		}
		kbd->lid_raw_prev = lid_cur;
	}

	schedule_delayed_work(&kbd->poll_work, msecs_to_jiffies(POLL_MS));
}

static struct exword_kbd *exword_kbd_instance;

void exword_kbd_prepare_poweroff(void);
void exword_kbd_prepare_poweroff(void)
{
	struct exword_kbd *kbd = exword_kbd_instance;
	unsigned int r;

	if (!kbd)
		return;

	cancel_delayed_work_sync(&kbd->poll_work);

	/* Release rows 1..8 and drive row 0 (PTB2) LOW so Power key pulls PTB6 LOW */
	for (r = 1; r < NUM_ROWS; r++)
		kbd_set_row(kbd, r, false);
	kbd_set_row(kbd, 0, true);

	/* Re-enable M4 Power button wakeup IRQ on PTB6 (matches M4 0x1ffdb608) */
	writel_relaxed(0x00000040u, kbd->pctlb + 0xA0u); /* clear PCTLB_ISFR bit 6 */
	writel_relaxed(0x00080000u, kbd->pctlb + 0x18u); /* PCTLB_PCR6 IRQC=8 (logic 0) */
	dsb();
}
EXPORT_SYMBOL_GPL(exword_kbd_prepare_poweroff);

static int exword_kbd_probe(struct platform_device *pdev)
{
	struct exword_kbd *kbd;
	unsigned int r, c;
	int ret;

	kbd = devm_kzalloc(&pdev->dev, sizeof(*kbd), GFP_KERNEL);
	if (!kbd)
		return -ENOMEM;
	kbd->dev = &pdev->dev;

	kbd->rgpio0  = devm_ioremap(&pdev->dev, RGPIO0_PA, SZ_4K);
	kbd->iomuxc0 = devm_ioremap(&pdev->dev, IOMUXC0_PA, SZ_4K);
	kbd->pctla   = devm_ioremap(&pdev->dev, PCTLA_PA, SZ_4K);
	kbd->pctlb   = devm_ioremap(&pdev->dev, PCTLB_PA, SZ_4K);
	if (!kbd->rgpio0 || !kbd->iomuxc0 || !kbd->pctla || !kbd->pctlb)
		return -ENOMEM;

	/* First silence M4 keyboard interrupts and release all 9 matrix rows to Hi-Z */
	kbd_silence_m4_irqs(kbd);
	for (r = 0; r < NUM_ROWS; r++)
		kbd_set_row(kbd, r, false);

	/* Tell M4 to stop acting on lid edges (0x1ffd7844(0)) */
	{
		u32 off = 0;

		ret = exword_mu_rpc(MU_CMD_LID_NOTIFY, &off, sizeof(off), NULL, NULL);
		if (ret)
			dev_warn(&pdev->dev, "M4 lid notify disable (MU 0x8002) failed: %d\n", ret);
	}

	kbd->input = devm_input_allocate_device(&pdev->dev);
	if (!kbd->input)
		return -ENOMEM;

	kbd->input->name = "CASIO EX-word DY890 Matrix Keyboard";
	kbd->input->phys = "rgpio0/input0";
	kbd->input->id.bustype = BUS_HOST;
	__set_bit(EV_KEY, kbd->input->evbit);
	__set_bit(EV_REP, kbd->input->evbit);
	__set_bit(EV_SW, kbd->input->evbit);
	__set_bit(SW_LID, kbd->input->swbit);

	for (r = 0; r < NUM_ROWS; r++) {
		for (c = 0; c < NUM_COLS; c++) {
			u16 base = base_keymap[r][c];
			u16 fn;

			if (base && base != KEY_EXWORD_FN) {
				__set_bit(base, kbd->input->keybit);
				fn = fn_translate(base);
				if (fn)
					__set_bit(fn, kbd->input->keybit);
			}
		}
	}

	ret = input_register_device(kbd->input);
	if (ret)
		return ret;

	kbd->lid_closed = !(readl_relaxed(kbd->rgpio0 + 0x40u + GPIO_PDIR) & PTB7_LID_BIT);
	kbd->lid_raw_prev = kbd->lid_closed;
	input_report_switch(kbd->input, SW_LID, kbd->lid_closed ? 1 : 0);
	input_sync(kbd->input);

	dev_info(&pdev->dev,
		 "Direct 9x8 GPIO matrix keyboard active (M4 kbd+lid IRQs silenced; lid=%s PTA=0x%08x PTB=0x%08x)\n",
		 kbd->lid_closed ? "closed" : "open",
		 readl_relaxed(kbd->rgpio0 + GPIO_PDIR),
		 readl_relaxed(kbd->rgpio0 + 0x40u + GPIO_PDIR));

	INIT_DELAYED_WORK(&kbd->poll_work, exword_kbd_poll);
	platform_set_drvdata(pdev, kbd);
	exword_kbd_instance = kbd;
	schedule_delayed_work(&kbd->poll_work, msecs_to_jiffies(30));
	return 0;
}

static void exword_kbd_remove(struct platform_device *pdev)
{
	struct exword_kbd *kbd = platform_get_drvdata(pdev);

	exword_kbd_instance = NULL;
	cancel_delayed_work_sync(&kbd->poll_work);
}

static int exword_kbd_suspend(struct device *dev)
{
	struct exword_kbd *kbd = dev_get_drvdata(dev);
	unsigned int r;

	if (!kbd)
		return 0;

	cancel_delayed_work_sync(&kbd->poll_work);

	/*
	 * Keep M4 IRQs silenced, release rows 1..8 and drive row 0 (PTB2) LOW so
	 * the Power key pulls PTB6 LOW; exword_power samples it while suspended.
	 */
	kbd_silence_m4_irqs(kbd);
	for (r = 1; r < NUM_ROWS; r++)
		kbd_set_row(kbd, r, false);
	kbd_set_row(kbd, 0, true);
	return 0;
}

static int exword_kbd_resume(struct device *dev)
{
	struct exword_kbd *kbd = dev_get_drvdata(dev);
	unsigned int r;

	if (!kbd)
		return 0;

	kbd_silence_m4_irqs(kbd);
	for (r = 0; r < NUM_ROWS; r++)
		kbd_set_row(kbd, r, false);

	/* Re-sync lid state after wake (e.g. lid opened to wake from suspend) */
	{
		bool lid_cur = !(readl_relaxed(kbd->rgpio0 + 0x40u + GPIO_PDIR) & PTB7_LID_BIT);

		kbd->lid_raw_prev = lid_cur;
		if (lid_cur != kbd->lid_closed) {
			kbd->lid_closed = lid_cur;
			input_report_switch(kbd->input, SW_LID, lid_cur ? 1 : 0);
			input_sync(kbd->input);
			exword_drm_set_lid_blank(lid_cur);
		}
	}

	schedule_delayed_work(&kbd->poll_work, msecs_to_jiffies(30));
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(exword_kbd_pm_ops,
				exword_kbd_suspend, exword_kbd_resume);

static const struct of_device_id exword_kbd_of_match[] = {
	{ .compatible = "casio,exword-mu-kbd" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, exword_kbd_of_match);

static struct platform_driver exword_kbd_driver = {
	.probe  = exword_kbd_probe,
	.remove = exword_kbd_remove,
	.driver = {
		.name           = "exword-mukbd",
		.of_match_table = exword_kbd_of_match,
		.pm             = pm_sleep_ptr(&exword_kbd_pm_ops),
	},
};
module_platform_driver(exword_kbd_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CASIO EX-word DY890 Direct 9x8 GPIO Matrix Keyboard Driver");
