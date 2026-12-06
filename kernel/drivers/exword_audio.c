// SPDX-License-Identifier: GPL-2.0
/*
 * exword_audio.c - ALSA Sound Card driver (SAI0 + eDMA0 + LPI2C3 Codec)
 * for CASIO EX-word DY890 (NXP i.MX 7ULP).
 *
 * Verified hardware map from stock DY890 M4 firmware:
 *   - Codec I2C:    LPI2C3 @ 0x41035000 (PCC0+0xD4), 7-bit addr 0x1A (8-bit 0x34)
 *   - Codec Power:  PTD0 (RGPIO1 0x400F0044/48 bit 0) = Codec EN/Reset (+100ms)
 *                   PTA8 (RGPIO0 0x4100F004/08 bit 8) = Audio Amp / Rail EN
 *   - HP Detect:    PTB13 (RGPIO0 0x4100F050 bit 13), 1 = Headphone, 0 = Speaker
 *   - I2S / SAI0:   SAI0 @ 0x41037000, PCC0_SAI0 @ 0x410260DC = 0x44000001
 *                   (12.288 MHz from M4-locked SCG0_APLL_PFD0 / 2)
 *                   IOMUXC0 ALT7: PTA1=MCLK, PTA5=TX_BCLK, PTA6=TX_FS, PTA7=TXD0
 *                   Format: Left-Justified 16-bit, 32-bit slot, Master BCLK/FS
 *                   Rates: 16000 / 24000 / 32000 / 48000 Hz, 1 or 2 channels
 *   - Hardware DMA: eDMA0 @ 0x41008000 (TCD0 @ 0x41009000) + DMAMUX0 @ 0x41020000
 *                   DMAMUX0 CH0 = 0x8000002C (source 44 = SAI0 TX)
 *                   Cyclic TCD0 (SLAST = -buffer_bytes) -> SAI0 TDR0 (0x41037020)
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <sound/control.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>

/* Physical addresses */
#define EDMA0_PA         0x41008000UL /* CR/ES/SERQ/CERQ @ +0x00, TCD0 @ +0x1000 */
#define RGPIO0_PA        0x4100F000UL /* PTA @ +0x00 (PTA8), PTB @ +0x40 (PTB13) */
#define SEMA42_0_PA      0x4101B000UL /* GATE0 @ +0x00: A7 lock (val=2) blocks M4 VLPS/STOP! */
#define DMAMUX0_PA       0x41020000UL /* CHCFG0 @ +0x00 */
#define PCC0_PA          0x41026000UL /* DMA0 +0x20, DMAMUX0 +0x80, LPI2C3 +0xD4, SAI0 +0xDC */
#define SCG0_PA          0x41027000UL /* APLLCSR +0x500, APLLPFD +0x50C */
#define LPI2C3_PA        0x41035000UL
#define SAI0_PA          0x41037000UL
#define IOMUXC0_PA       0x4103D000UL
#define RGPIO1_PA        0x400F0000UL /* PTD @ +0x40 (PTD0) */

#define PCC0_DMA0_OFF    0x020u
#define PCC0_DMAMUX0_OFF 0x080u
#define PCC0_LPI2C3_OFF  0x0D4u
#define PCC0_SAI0_OFF    0x0DCu

#define GPIO_PSOR        0x04u
#define GPIO_PCOR        0x08u
#define GPIO_PDIR        0x10u
#define GPIO_PDDR        0x14u
#define PTB_OFF          0x40u
#define PTD_OFF          0x40u

/* SAI0 TX registers (offset from 0x41037000) */
#define SAI_TCSR         0x08u
#define SAI_TCR1         0x0Cu
#define SAI_TCR2         0x10u
#define SAI_TCR3         0x14u
#define SAI_TCR4         0x18u
#define SAI_TCR5         0x1Cu
#define SAI_TDR0         0x20u
#define SAI_TMR          0x60u

#define SAI0_TDR0_PA     (SAI0_PA + SAI_TDR0)
#define SAI0_MCLK_HZ     12288000u

/* eDMA0 registers */
#define EDMA_CR          0x000u
#define EDMA_ES          0x004u
#define EDMA_ERQ         0x00Cu
#define EDMA_CERR        0x019u
#define EDMA_SERQ        0x01Bu
#define EDMA_CERQ        0x01Cu
#define EDMA_CDNE        0x01Eu
#define EDMA_CINT        0x01Fu

#define EDMA_TCD0        0x1000u
#define TCD_SADDR        0x00u
#define TCD_SOFF         0x04u
#define TCD_ATTR         0x06u
#define TCD_NBYTES       0x08u
#define TCD_SLAST        0x0Cu
#define TCD_DADDR        0x10u
#define TCD_DOFF         0x14u
#define TCD_CITER        0x16u
#define TCD_DLAST_SGA    0x18u
#define TCD_CSR          0x1Cu
#define TCD_BITER        0x1Eu

#define CODEC_I2C_ADDR7  0x1Au /* 8-bit write 0x34 */
#define DMA_MINOR_BYTES  8u    /* 4 x 16-bit samples per SAI0 FIFO request (watermark=8 of 16) */
#define MAX_VOL_STEP     15

enum exword_route {
	ROUTE_AUTO = 0,
	ROUTE_SPEAKER = 1,
	ROUTE_HEADPHONE = 2,
};

/* Exact Casio DY890 codec register tables extracted from M4 firmware (0x1ffe384c..0x1ffe3aef) */
static const u16 codec_init1[16] = {
	0x0103, 0x5910, 0x1d01, 0x0510, 0x0f01, 0x1304, 0x1d00, 0x2101,
	0x0d02, 0x0f10, 0x618a, 0x638a, 0x1d01, 0x8311, 0x8506, 0x1d00,
};

static const u16 codec_init2[31] = {
	0x5d85, 0x7557, 0x7757, 0x7957, 0x7b57, 0x7ded, 0x8186, 0x8334,
	0x8591, 0x878b, 0x8986, 0x8b34, 0x8d91, 0x8f8b, 0x9186, 0x9334,
	0x9591, 0x978b, 0x9986, 0x9b34, 0x9d91, 0x9f8b, 0xa186, 0xa334,
	0xa559, 0xa794, 0x6700, 0x71ff, 0x4721, 0x4dac, 0x4f24,
};

static const u16 codec_init3[35] = {
	0x1d02, 0x5d85, 0x7557, 0x7757, 0x7957, 0x7b57, 0x7df9, 0x7f86,
	0x8134, 0x8391, 0x858b, 0x8786, 0x8934, 0x8b91, 0x8d8b, 0x8f86,
	0x9134, 0x9391, 0x958b, 0x9786, 0x9934, 0x9b91, 0x9d8b, 0x9f86,
	0xa134, 0xa359, 0xa594, 0x6700, 0x71e5, 0x4723, 0x4dc0, 0x4f28,
	0x1d00, 0x0000, 0x0000,
};

static const u16 codec_hp_out[26] = {
	0x2f00, 0x6b00, 0x1d01, 0xa100, 0xa320, 0xa500, 0x2100, 0x2340,
	0x2500, 0x2902, 0x1d00, 0x1d02, 0x2104, 0x2b67, 0x2d07, 0x2f22,
	0x1d00, 0xc100, 0xc30b, 0xc51d, 0xc702, 0xc938, 0xcf18, 0xcb00,
	0x6909, 0x3b0a,
};

static const u16 codec_spk_out[27] = {
	0x2f00, 0x6b00, 0x1d01, 0xa100, 0xa300, 0xa520, 0x2101, 0x2314,
	0x25ff, 0x27ff, 0x2907, 0x1d00, 0x1d02, 0x2104, 0x2b67, 0x2d07,
	0x2f22, 0x1d00, 0xc100, 0xc306, 0xc517, 0xc700, 0xc950, 0xcf19,
	0xcb00, 0x6909, 0x3b0d,
};

static const u16 codec_hp_tail[4]  = { 0x2502, 0x3ff1, 0x21ca, 0x1302 };
static const u16 codec_spk_pre[1]  = { 0x2502 };
static const u16 codec_spk_tail[7] = { 0xdd00, 0x1d02, 0x73e7, 0x1d00, 0x278d, 0x278f, 0x1302 };

static const u16 codec_off_hp[5]   = { 0x1d00, 0x1300, 0x2500, 0x210a, 0x2102 };
static const u16 codec_off_spk[5]  = { 0x1d00, 0x1300, 0x278d, 0x2704, 0x2500 };

/* Casio 16-step volume lookup tables (0x1ffe3a20 speaker, 0x1ffe3a50 headphone) */
static const u8 spk_vol_tbl[16] = {
	0x6f, 0xaf, 0xb7, 0xbd, 0xc3, 0xc9, 0xcf, 0xd5,
	0xdb, 0xe1, 0xe7, 0xe9, 0xec, 0xef, 0xf3, 0xf5,
};
static const u8 hp_vol_tbl[16] = {
	0x6f, 0xb9, 0xc3, 0xcd, 0xd9, 0xdd, 0xe1, 0xe5,
	0xe9, 0xed, 0xf1, 0xf5, 0xf9, 0xfc, 0xfd, 0xfe,
};

struct exword_audio {
	struct device *dev;
	struct snd_card *card;
	struct snd_pcm *pcm;

	void __iomem *edma0;
	void __iomem *rgpio0;
	void __iomem *sema42_0;
	void __iomem *dmamux0;
	void __iomem *pcc0;
	void __iomem *scg0;
	void __iomem *lpi2c3;
	void __iomem *sai0;
	void __iomem *iomuxc0;
	void __iomem *rgpio1;

	struct mutex hw_lock;
	spinlock_t lock;

	struct snd_pcm_substream *substream;
	struct hrtimer period_timer;
	ktime_t period_kt;
	u32 dma_buf_bytes;
	u32 period_bytes;
	dma_addr_t dma_addr;
	u32 last_period;
	bool running;

	bool codec_on;
	bool m4_wakelocked;
	bool active_hp;
	unsigned int active_rate;
	unsigned int active_ch;

	int volume;    /* 0..15 */
	bool unmuted;
	enum exword_route route;

	struct delayed_work jack_work;
};

/* ---------------- M4 Deep-Sleep Prevention (SEMA42_0 GATE0) ---------------- */
/*
 * M4 IdleTask (0x1ffda066 -> 0x1ffd54a4) checks SEMA42_0 GATE0 (0x4101B000).
 * When GATE0 == 0, M4 enters VLPS/STOP mode (SLEEPDEEP=1, SMC0_PMCTRL=STOP),
 * gating M4 domain clocks (APLL / SAI0 / eDMA0) ~90% of the time!
 * Locking GATE0 with A7 domain value 2 (verified from stock A7 0x6017aed4)
 * keeps M4 in normal WAIT mode so SAI0 + eDMA0 run continuously at 100% speed.
 */
static void exword_m4_wakelock(struct exword_audio *a, bool hold)
{
	int tries;

	if (hold == a->m4_wakelocked)
		return;

	if (hold) {
		for (tries = 10000; tries > 0; tries--) {
			writeb_relaxed(2u, a->sema42_0);
			if (readb_relaxed(a->sema42_0) == 2u)
				break;
			udelay(1);
		}
		a->m4_wakelocked = (readb_relaxed(a->sema42_0) == 2u);
	} else {
		for (tries = 10000; tries > 0; tries--) {
			writeb_relaxed(0u, a->sema42_0);
			if (readb_relaxed(a->sema42_0) != 2u)
				break;
			udelay(1);
		}
		a->m4_wakelocked = false;
	}
	dsb();
}

/* ---------------- LPI2C3 helper (shared safely with M4) ---------------- */
static int audio_i2c_write(struct exword_audio *a, u8 reg, u8 val)
{
	void __iomem *i2c = a->lpi2c3;
	int tries;

	if (!(readl_relaxed(a->pcc0 + PCC0_LPI2C3_OFF) & BIT(30))) {
		writel_relaxed(0x41000000u, a->pcc0 + PCC0_LPI2C3_OFF);
		for (tries = 10000; tries > 0; tries--) {
			if (readl_relaxed(a->pcc0 + PCC0_LPI2C3_OFF) & BIT(30))
				break;
			udelay(1);
		}
	}

	/* Wait until LPI2C3 bus is idle (MSR bits 25:24 = MBF/BBF) */
	for (tries = 20000; tries > 0; tries--) {
		if (!(readl_relaxed(i2c + 0x14u) & 0x03000000u))
			break;
		udelay(2);
	}

	if (!(readl_relaxed(i2c + 0x10u) & 1u)) {
		writel_relaxed(readl_relaxed(i2c + 0x10u) | 2u, i2c + 0x10u);
		udelay(1000);
		writel_relaxed(readl_relaxed(i2c + 0x10u) & ~2u, i2c + 0x10u);
		for (tries = 10000; tries > 0; tries--) {
			if (!(readl_relaxed(i2c + 0x10u) & 2u))
				break;
			udelay(1);
		}
		writel_relaxed(0x00000000u, i2c + 0x20u);
		writel_relaxed(0x00000001u, i2c + 0x24u);
		writel_relaxed(0x00000000u, i2c + 0x28u);
		writel_relaxed(0x000B0000u, i2c + 0x2Cu);
		writel_relaxed(0x01040409u, i2c + 0x48u);
		writel_relaxed(readl_relaxed(i2c + 0x10u) | 1u, i2c + 0x10u);
		writel_relaxed(0x00000000u, i2c + 0x58u);
		dsb();
	}

	writel_relaxed(0x00003E00u, i2c + 0x14u);
	writel_relaxed(readl_relaxed(i2c + 0x10u) | 0x300u, i2c + 0x10u);
	dsb();

	writel_relaxed(0x400u | ((u32)CODEC_I2C_ADDR7 << 1), i2c + 0x60u);
	writel_relaxed(0x000u | reg, i2c + 0x60u);
	writel_relaxed(0x000u | val, i2c + 0x60u);
	writel_relaxed(0x200u, i2c + 0x60u);
	dsb();

	for (tries = 50000; tries > 0; tries--) {
		u32 msr = readl_relaxed(i2c + 0x14u);
		if (msr & 0x00000200u) {
			writel_relaxed(msr & 0x00003E00u, i2c + 0x14u);
			return (msr & 0x00000400u) ? -EIO : 0;
		}
		udelay(2);
	}
	return -ETIMEDOUT;
}

static int codec_send_table(struct exword_audio *a, const u16 *tbl, size_t n,
			    unsigned int rate, unsigned int ch, bool patch)
{
	u8 page = 0;
	size_t i;

	for (i = 0; i < n; i++) {
		u16 entry = tbl[i];
		u8 reg = entry >> 8;
		u8 val = entry & 0xFFu;
		int ret;

		if (entry == 0x0000u)
			continue;

		if (reg == 0x1Du) {
			if (val <= 2u)
				page = val;
		} else if (patch) {
			/* Exact Casio rate & channel patching (0x1ffe2a1a..0x1ffe2c3c) */
			if (reg == 0x01u && page == 0) {
				switch (rate) {
				case 16000: val = 0x03u; break;
				case 24000: val = 0x05u; break;
				case 32000: val = 0x06u; break;
				case 48000: val = 0x08u; break;
				default:    val = 0x03u; break;
				}
			} else if (reg == 0x59u && page == 0) {
				val = (rate >= 32000) ? 0x20u : 0x10u;
			} else if (reg == 0x05u && page == 1) {
				val = (rate == 48000) ? 0x08u : 0x10u;
			} else if (reg == 0x13u && page == 1) {
				val = (rate == 48000) ? 0x02u : 0x04u;
			} else if (reg == 0x83u && page == 1) {
				val = (ch == 2) ? 0x21u : 0x11u;
			} else if (reg == 0x85u && page == 1) {
				val = (ch == 2) ? 0x0Eu : 0x06u;
			} else if (reg == 0x25u && page == 0) {
				val = (ch == 2) ? 0x06u : 0x02u;
			} else if (reg == 0x27u && page == 0 && val == 0x8Fu) {
				val = (ch == 2) ? 0x9Fu : 0x8Fu;
			}
		}

		ret = audio_i2c_write(a, reg, val);
		if (ret) {
			dev_err_ratelimited(a->dev, "Codec I2C write 0x%02x=0x%02x failed: %d\n",
					    reg, val, ret);
			return ret;
		}
	}
	return 0;
}

static bool exword_hp_inserted(struct exword_audio *a)
{
	return !!(readl_relaxed(a->rgpio0 + PTB_OFF + GPIO_PDIR) & BIT(13));
}

static bool exword_want_hp(struct exword_audio *a)
{
	if (a->route == ROUTE_HEADPHONE)
		return true;
	if (a->route == ROUTE_SPEAKER)
		return false;
	return exword_hp_inserted(a);
}

static void exword_apply_volume_locked(struct exword_audio *a)
{
	int idx;
	u8 reg_val;

	if (!a->codec_on)
		return;

	idx = a->unmuted ? clamp(a->volume, 0, MAX_VOL_STEP) : 0;
	if (a->active_hp) {
		reg_val = hp_vol_tbl[idx];
		audio_i2c_write(a, 0x1Du, 0x00u);
		audio_i2c_write(a, 0x3Fu, reg_val);
		audio_i2c_write(a, 0x1Du, 0x00u);
	} else {
		reg_val = spk_vol_tbl[idx];
		audio_i2c_write(a, 0x1Du, 0x02u);
		audio_i2c_write(a, 0x73u, reg_val);
		audio_i2c_write(a, 0x1Du, 0x00u);
	}
}

static int exword_codec_power_on_locked(struct exword_audio *a, unsigned int rate,
					unsigned int ch, bool use_hp)
{
	int ret;

	/* 1. Release codec reset/power (PTD0 HIGH) + wait 100ms, enable amp rail (PTA8 HIGH) */
	writel_relaxed(readl_relaxed(a->rgpio1 + PTD_OFF + GPIO_PDDR) | BIT(0),
		       a->rgpio1 + PTD_OFF + GPIO_PDDR);
	writel_relaxed(BIT(0), a->rgpio1 + PTD_OFF + GPIO_PSOR);
	dsb();
	msleep(100);

	writel_relaxed(readl_relaxed(a->rgpio0 + GPIO_PDDR) | BIT(8),
		       a->rgpio0 + GPIO_PDDR);
	writel_relaxed(BIT(8), a->rgpio0 + GPIO_PSOR);
	dsb();

	/* 2. Core codec init sequence (exact Casio 0x1ffe287e..0x1ffe2984) */
	ret = codec_send_table(a, codec_init1, ARRAY_SIZE(codec_init1), rate, ch, true);
	if (ret)
		return ret;
	ret = codec_send_table(a, codec_init2, ARRAY_SIZE(codec_init2), rate, ch, false);
	if (ret)
		return ret;
	ret = codec_send_table(a, codec_init3, ARRAY_SIZE(codec_init3), rate, ch, true);
	if (ret)
		return ret;

	if (use_hp) {
		ret = codec_send_table(a, codec_hp_out, ARRAY_SIZE(codec_hp_out), rate, ch, false);
		if (ret)
			return ret;
	} else {
		ret = codec_send_table(a, codec_spk_out, ARRAY_SIZE(codec_spk_out), rate, ch, true);
		if (ret)
			return ret;
	}

	msleep(50);
	audio_i2c_write(a, 0x21u, 0x0Eu);
	msleep(50);
	audio_i2c_write(a, 0x0Du, 0x06u);

	if (use_hp) {
		ret = codec_send_table(a, codec_hp_tail, ARRAY_SIZE(codec_hp_tail), rate, ch, true);
		if (ret)
			return ret;
	} else {
		ret = codec_send_table(a, codec_spk_pre, ARRAY_SIZE(codec_spk_pre), rate, ch, true);
		if (ret)
			return ret;
		msleep(10);
		ret = codec_send_table(a, codec_spk_tail, ARRAY_SIZE(codec_spk_tail), rate, ch, true);
		if (ret)
			return ret;
	}

	a->codec_on = true;
	a->active_hp = use_hp;
	a->active_rate = rate;
	a->active_ch = ch;
	exword_apply_volume_locked(a);
	return 0;
}

static void exword_codec_power_off_locked(struct exword_audio *a)
{
	if (!a->codec_on)
		return;

	if (a->active_hp)
		codec_send_table(a, codec_off_hp, ARRAY_SIZE(codec_off_hp), 48000, 2, false);
	else
		codec_send_table(a, codec_off_spk, ARRAY_SIZE(codec_off_spk), 48000, 2, false);
	audio_i2c_write(a, 0x13u, 0x00u);

	writel_relaxed(BIT(0), a->rgpio1 + PTD_OFF + GPIO_PCOR);
	writel_relaxed(BIT(8), a->rgpio0 + GPIO_PCOR);
	dsb();

	a->codec_on = false;
}

/* ---------------- SAI0 + eDMA0 cyclic playback engine ---------------- */
static void exword_sai0_pinmux(struct exword_audio *a)
{
	/*
	 * Exact M4 0x1ffe49be..0x1ffe4a48:
	 * M4 boot/audio_off leaves PTA1=0x00010102 (IBE+PD) and PTA5/6/7=0x00020100 (OBE).
	 * M4 audio_init clears ALL pad control bits and writes exact 0x00000700 (ALT7)!
	 */
	writel_relaxed(0x00000700u, a->iomuxc0 + 0x004u); /* PTA1: I2S0_MCLK */
	writel_relaxed(1u,          a->iomuxc0 + 0x1BCu);
	writel_relaxed(0x00000700u, a->iomuxc0 + 0x014u); /* PTA5: I2S0_TX_BCLK */
	writel_relaxed(1u,          a->iomuxc0 + 0x1C0u);
	writel_relaxed(0x00000700u, a->iomuxc0 + 0x018u); /* PTA6: I2S0_TX_FS */
	writel_relaxed(1u,          a->iomuxc0 + 0x1C4u);
	writel_relaxed(0x00000700u, a->iomuxc0 + 0x01Cu); /* PTA7: I2S0_TXD0 */
	writel_relaxed(0x00000700u, a->iomuxc0 + 0x028u); /* PTA10: I2S0_RX_BCLK/D0 */
	writel_relaxed(1u,          a->iomuxc0 + 0x1B8u);
	writel_relaxed(0x00000700u, a->iomuxc0 + 0x030u); /* PTA12: I2S0_RX_FS */
	writel_relaxed(2u,          a->iomuxc0 + 0x1DCu);
	dsb();
	isb();
}

static void exword_sai0_edma_configure(struct exword_audio *a, unsigned int rate,
				       unsigned int ch, dma_addr_t buf_pa, u32 buf_bytes)
{
	void __iomem *sai = a->sai0;
	void __iomem *dma = a->edma0;
	void __iomem *tcd = dma + EDMA_TCD0;
	u32 bclk_hz = rate * 64u;
	u32 div = (SAI0_MCLK_HZ / bclk_hz) / 2u - 1u;
	u16 major_cnt = (u16)(buf_bytes / DMA_MINOR_BYTES);

	exword_sai0_pinmux(a);

	/* 1. Clock DMA0, DMAMUX0, and SAI0 (0x44000001 = 12.288 MHz from SCG0_APLL_PFD0/2) */
	if (!(readl_relaxed(a->pcc0 + PCC0_DMA0_OFF) & BIT(30))) {
		writel_relaxed(BIT(30), a->pcc0 + PCC0_DMA0_OFF);
		while (!(readl_relaxed(a->pcc0 + PCC0_DMA0_OFF) & BIT(30)))
			cpu_relax();
	}
	if (!(readl_relaxed(a->pcc0 + PCC0_DMAMUX0_OFF) & BIT(30))) {
		writel_relaxed(BIT(30), a->pcc0 + PCC0_DMAMUX0_OFF);
		while (!(readl_relaxed(a->pcc0 + PCC0_DMAMUX0_OFF) & BIT(30)))
			cpu_relax();
	}

	writel_relaxed(0x00000000u, a->pcc0 + PCC0_SAI0_OFF);
	writel_relaxed(0x04000001u, a->pcc0 + PCC0_SAI0_OFF);
	writel_relaxed(0x44000001u, a->pcc0 + PCC0_SAI0_OFF);
	while (!(readl_relaxed(a->pcc0 + PCC0_SAI0_OFF) & BIT(30)))
		cpu_relax();
	dsb();

	/* 2. Stop DMA CH0 & reset SAI0 TX + RX (matches M4 0x1ffd28de / 0x1ffd28fa) */
	writeb_relaxed(0u, dma + EDMA_CERQ);
	writeb_relaxed(0u, dma + EDMA_CDNE);
	writeb_relaxed(0u, dma + EDMA_CERR);
	writeb_relaxed(0u, dma + EDMA_CINT);

	writel_relaxed(0x03000000u, sai + SAI_TCSR); /* TX SR | FR */
	writel_relaxed(0x02000000u, sai + SAI_TCSR); /* clear TX SR */
	writel_relaxed(0x00000000u, sai + SAI_TCSR);
	writel_relaxed(0x03000000u, sai + 0x88u);    /* RX SR | FR */
	writel_relaxed(0x02000000u, sai + 0x88u);    /* clear RX SR */
	writel_relaxed(0x00000000u, sai + 0x88u);

	/* 3. Configure SAI0 TX (exact M4 0x1ffd262c..0x1ffd29dc) */
	writel_relaxed(8u, sai + SAI_TCR1);                        /* watermark = 8 of 16 */
	writel_relaxed(0x07000000u | (div & 0xFFu), sai + SAI_TCR2); /* MSEL=1, BCP=1, BCD=1 */
	writel_relaxed(0x00010000u, sai + SAI_TCR3);               /* TCE0 = 1 */
	writel_relaxed(0x10011F11u, sai + SAI_TCR4);               /* Left-Justified, 2x32b, Master */
	writel_relaxed(0x1F1F0F00u, sai + SAI_TCR5);               /* WNW=31, W0W=31, FBT=15 (16-bit) */
	writel_relaxed((ch == 1) ? 0x00000001u : 0x00000000u, sai + SAI_TMR);

	/* Ensure eDMA0 is not halted */
	writel_relaxed(readl_relaxed(dma + EDMA_CR) & ~BIT(5), dma + EDMA_CR);

	/* 4. Route DMAMUX0 CH0 -> source 44 (0x2C = SAI0 TX) */
	writel_relaxed(0x0000002Cu, a->dmamux0);
	writel_relaxed(0x8000002Cu, a->dmamux0);

	/* 5. Program eDMA0 TCD0 for autonomous cyclic transfer (SLAST = -buf_bytes, DREQ=0) */
	writew_relaxed(0x0000u, tcd + TCD_CSR);
	writel_relaxed((u32)buf_pa, tcd + TCD_SADDR);
	writew_relaxed(2u, tcd + TCD_SOFF);               /* +2 bytes (S16_LE) */
	writew_relaxed(0x0101u, tcd + TCD_ATTR);          /* 16-bit src, 16-bit dst */
	writel_relaxed(DMA_MINOR_BYTES, tcd + TCD_NBYTES);/* 8 bytes = 4 samples / req */
	writel_relaxed((u32)(-(s32)buf_bytes), tcd + TCD_SLAST);
	writel_relaxed((u32)SAI0_TDR0_PA, tcd + TCD_DADDR);
	writew_relaxed(0u, tcd + TCD_DOFF);
	writew_relaxed(major_cnt, tcd + TCD_CITER);
	writel_relaxed(0u, tcd + TCD_DLAST_SGA);
	writew_relaxed(major_cnt, tcd + TCD_BITER);
	writew_relaxed(0x0000u, tcd + TCD_CSR);           /* DREQ=0: loop forever, no M4 IRQ */
	dsb();
}

static void exword_sai0_edma_start(struct exword_audio *a)
{
	/* Enable DMA0 CH0 hardware request, then enable SAI0 FRDE + TE */
	writeb_relaxed(0u, a->edma0 + EDMA_SERQ);
	dsb();
	writel_relaxed(0x80000001u, a->sai0 + SAI_TCSR); /* TE=1, FRDE=1 */
	dsb();
}

static void exword_sai0_edma_stop(struct exword_audio *a)
{
	if (readl_relaxed(a->pcc0 + PCC0_SAI0_OFF) & BIT(30))
		writel_relaxed(0x00000000u, a->sai0 + SAI_TCSR);
	if (readl_relaxed(a->pcc0 + PCC0_DMA0_OFF) & BIT(30)) {
		writeb_relaxed(0u, a->edma0 + EDMA_CERQ);
		writeb_relaxed(0u, a->edma0 + EDMA_CDNE);
	}
	dsb();
}

static u32 exword_edma_pos_bytes(struct exword_audio *a)
{
	u32 saddr = readl_relaxed(a->edma0 + EDMA_TCD0 + TCD_SADDR);
	u32 base = (u32)a->dma_addr;

	if (saddr < base || saddr >= base + a->dma_buf_bytes)
		return 0;
	return saddr - base;
}

static enum hrtimer_restart exword_period_timer_cb(struct hrtimer *t)
{
	struct exword_audio *a = container_of(t, struct exword_audio, period_timer);
	struct snd_pcm_substream *sub = NULL;
	unsigned long flags;
	bool elapsed = false;

	spin_lock_irqsave(&a->lock, flags);
	if (a->running && a->substream && a->period_bytes) {
		u32 pos = exword_edma_pos_bytes(a);
		u32 cur_period = pos / a->period_bytes;
		u32 es = readl_relaxed(a->edma0 + EDMA_ES);

		if (es & BIT(31)) {
			dev_err_ratelimited(a->dev, "eDMA0 error! ES=0x%08x\n", es);
			writeb_relaxed(0u, a->edma0 + EDMA_CERR);
		}
		if (cur_period != a->last_period) {
			a->last_period = cur_period;
			sub = a->substream;
			elapsed = true;
		}
		hrtimer_forward_now(t, a->period_kt);
	}
	spin_unlock_irqrestore(&a->lock, flags);

	if (elapsed && sub)
		snd_pcm_period_elapsed(sub);

	return a->running ? HRTIMER_RESTART : HRTIMER_NORESTART;
}

/* ---------------- Headphone jack hotplug monitor ---------------- */
static void exword_jack_work(struct work_struct *work)
{
	struct exword_audio *a = container_of(work, struct exword_audio, jack_work.work);

	mutex_lock(&a->hw_lock);
	if (a->codec_on && a->route == ROUTE_AUTO) {
		bool hp = exword_want_hp(a);
		if (hp != a->active_hp) {
			dev_info(a->dev, "Audio output switched to %s\n",
				 hp ? "Headphone" : "Speaker");
			exword_codec_power_off_locked(a);
			exword_codec_power_on_locked(a, a->active_rate, a->active_ch, hp);
		}
	}
	mutex_unlock(&a->hw_lock);

	schedule_delayed_work(&a->jack_work, msecs_to_jiffies(500));
}

/* ---------------- ALSA PCM ops ---------------- */
static const unsigned int exword_rates[] = { 16000, 24000, 32000, 48000 };

static const struct snd_pcm_hw_constraint_list exword_rate_constraints = {
	.count = ARRAY_SIZE(exword_rates),
	.list  = exword_rates,
};

static const struct snd_pcm_hardware exword_pcm_hw = {
	.info = SNDRV_PCM_INFO_MMAP |
		SNDRV_PCM_INFO_MMAP_VALID |
		SNDRV_PCM_INFO_INTERLEAVED |
		SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats          = SNDRV_PCM_FMTBIT_S16_LE,
	.rates            = SNDRV_PCM_RATE_16000 | SNDRV_PCM_RATE_32000 |
			    SNDRV_PCM_RATE_48000 | SNDRV_PCM_RATE_KNOT,
	.rate_min         = 16000,
	.rate_max         = 48000,
	.channels_min     = 1,
	.channels_max     = 2,
	.buffer_bytes_max = 65536,
	.period_bytes_min = 512,
	.period_bytes_max = 16384,
	.periods_min      = 2,
	.periods_max      = 16,
};

static int exword_pcm_open(struct snd_pcm_substream *substream)
{
	struct exword_audio *a = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;

	runtime->hw = exword_pcm_hw;
	snd_pcm_hw_constraint_list(runtime, 0, SNDRV_PCM_HW_PARAM_RATE,
				   &exword_rate_constraints);
	snd_pcm_hw_constraint_step(runtime, 0, SNDRV_PCM_HW_PARAM_BUFFER_BYTES,
				   DMA_MINOR_BYTES);
	snd_pcm_hw_constraint_step(runtime, 0, SNDRV_PCM_HW_PARAM_PERIOD_BYTES,
				   DMA_MINOR_BYTES);

	a->substream = substream;
	return 0;
}

static int exword_pcm_close(struct snd_pcm_substream *substream)
{
	struct exword_audio *a = snd_pcm_substream_chip(substream);

	hrtimer_cancel(&a->period_timer);
	mutex_lock(&a->hw_lock);
	exword_sai0_edma_stop(a);
	exword_codec_power_off_locked(a);
	exword_m4_wakelock(a, false);
	a->substream = NULL;
	mutex_unlock(&a->hw_lock);
	return 0;
}

static int exword_pcm_prepare(struct snd_pcm_substream *substream)
{
	struct exword_audio *a = snd_pcm_substream_chip(substream);
	struct snd_pcm_runtime *runtime = substream->runtime;
	bool want_hp;
	u64 period_ns;
	int ret = 0;

	mutex_lock(&a->hw_lock);
	exword_m4_wakelock(a, true);
	exword_sai0_edma_stop(a);

	a->dma_addr = runtime->dma_addr;
	a->dma_buf_bytes = snd_pcm_lib_buffer_bytes(substream);
	a->period_bytes = snd_pcm_lib_period_bytes(substream);
	a->last_period = 0;

	/* Poll at half-period (min 2ms, max 10ms) for smooth low-latency ALSA pointer updates */
	period_ns = div_u64((u64)runtime->period_size * 1000000000ULL, runtime->rate);
	period_ns = clamp_t(u64, period_ns / 2, 2000000ULL, 10000000ULL);
	a->period_kt = ns_to_ktime(period_ns);

	/*
	 * Match exact M4 startup order (0x1ffe41dc -> 0x1ffe41e2):
	 * Configure SAI0 + 12.288 MHz MCLK FIRST, then power on and init codec
	 * while MCLK is already running!
	 */
	exword_sai0_edma_configure(a, runtime->rate, runtime->channels,
				   a->dma_addr, a->dma_buf_bytes);
	usleep_range(5000, 10000);

	want_hp = exword_want_hp(a);
	if (!a->codec_on || a->active_rate != runtime->rate ||
	    a->active_ch != runtime->channels || a->active_hp != want_hp) {
		exword_codec_power_off_locked(a);
		ret = exword_codec_power_on_locked(a, runtime->rate,
						   runtime->channels, want_hp);
	}
	mutex_unlock(&a->hw_lock);
	return ret;
}

static int exword_pcm_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct exword_audio *a = snd_pcm_substream_chip(substream);
	unsigned long flags;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		spin_lock_irqsave(&a->lock, flags);
		a->running = true;
		a->last_period = 0;
		exword_sai0_edma_start(a);
		hrtimer_start(&a->period_timer, a->period_kt, HRTIMER_MODE_REL);
		spin_unlock_irqrestore(&a->lock, flags);
		return 0;

	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		spin_lock_irqsave(&a->lock, flags);
		a->running = false;
		exword_sai0_edma_stop(a);
		spin_unlock_irqrestore(&a->lock, flags);
		hrtimer_try_to_cancel(&a->period_timer);
		return 0;

	default:
		return -EINVAL;
	}
}

static snd_pcm_uframes_t exword_pcm_pointer(struct snd_pcm_substream *substream)
{
	struct exword_audio *a = snd_pcm_substream_chip(substream);
	u32 pos = exword_edma_pos_bytes(a);

	return bytes_to_frames(substream->runtime, pos);
}

static const struct snd_pcm_ops exword_pcm_ops = {
	.open    = exword_pcm_open,
	.close   = exword_pcm_close,
	.prepare = exword_pcm_prepare,
	.trigger = exword_pcm_trigger,
	.pointer = exword_pcm_pointer,
};

/* ---------------- ALSA Mixer Controls ---------------- */
static int exword_vol_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = MAX_VOL_STEP;
	return 0;
}

static int exword_vol_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	struct exword_audio *a = snd_kcontrol_chip(kctl);

	uval->value.integer.value[0] = a->volume;
	return 0;
}

static int exword_vol_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	struct exword_audio *a = snd_kcontrol_chip(kctl);
	int v = clamp_t(long, uval->value.integer.value[0], 0, MAX_VOL_STEP);
	int changed = 0;

	mutex_lock(&a->hw_lock);
	if (a->volume != v) {
		a->volume = v;
		exword_apply_volume_locked(a);
		changed = 1;
	}
	mutex_unlock(&a->hw_lock);
	return changed;
}

static int exword_mute_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 1;
	return 0;
}

static int exword_mute_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	struct exword_audio *a = snd_kcontrol_chip(kctl);

	uval->value.integer.value[0] = a->unmuted ? 1 : 0;
	return 0;
}

static int exword_mute_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	struct exword_audio *a = snd_kcontrol_chip(kctl);
	bool on = !!uval->value.integer.value[0];
	int changed = 0;

	mutex_lock(&a->hw_lock);
	if (a->unmuted != on) {
		a->unmuted = on;
		exword_apply_volume_locked(a);
		changed = 1;
	}
	mutex_unlock(&a->hw_lock);
	return changed;
}

static const char * const exword_route_names[] = { "Auto", "Speaker", "Headphone" };

static int exword_route_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, ARRAY_SIZE(exword_route_names), exword_route_names);
}

static int exword_route_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	struct exword_audio *a = snd_kcontrol_chip(kctl);

	uval->value.enumerated.item[0] = a->route;
	return 0;
}

static int exword_route_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	struct exword_audio *a = snd_kcontrol_chip(kctl);
	unsigned int item = uval->value.enumerated.item[0];
	int changed = 0;

	if (item >= ARRAY_SIZE(exword_route_names))
		return -EINVAL;

	mutex_lock(&a->hw_lock);
	if (a->route != (enum exword_route)item) {
		a->route = (enum exword_route)item;
		if (a->codec_on) {
			bool hp = exword_want_hp(a);
			if (hp != a->active_hp) {
				exword_codec_power_off_locked(a);
				exword_codec_power_on_locked(a, a->active_rate, a->active_ch, hp);
			}
		}
		changed = 1;
	}
	mutex_unlock(&a->hw_lock);
	return changed;
}

static const struct snd_kcontrol_new exword_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Master Playback Volume",
		.info  = exword_vol_info,
		.get   = exword_vol_get,
		.put   = exword_vol_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Master Playback Switch",
		.info  = exword_mute_info,
		.get   = exword_mute_get,
		.put   = exword_mute_put,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name  = "Output Route",
		.info  = exword_route_info,
		.get   = exword_route_get,
		.put   = exword_route_put,
	},
};

/* ---------------- Platform Driver ---------------- */
static int exword_audio_probe(struct platform_device *pdev)
{
	struct snd_card *card;
	struct exword_audio *a;
	int i, ret;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ret = snd_card_new(&pdev->dev, SNDRV_DEFAULT_IDX1, "exword",
			   THIS_MODULE, sizeof(*a), &card);
	if (ret)
		return ret;

	a = card->private_data;
	a->dev = &pdev->dev;
	a->card = card;
	a->volume = 10;
	a->unmuted = true;
	a->route = ROUTE_AUTO;
	mutex_init(&a->hw_lock);
	spin_lock_init(&a->lock);
	hrtimer_init(&a->period_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	a->period_timer.function = exword_period_timer_cb;
	INIT_DELAYED_WORK(&a->jack_work, exword_jack_work);

	a->edma0    = devm_ioremap(&pdev->dev, EDMA0_PA, SZ_8K);
	a->rgpio0   = devm_ioremap(&pdev->dev, RGPIO0_PA, SZ_4K);
	a->sema42_0 = devm_ioremap(&pdev->dev, SEMA42_0_PA, SZ_4K);
	a->dmamux0  = devm_ioremap(&pdev->dev, DMAMUX0_PA, SZ_4K);
	a->pcc0     = devm_ioremap(&pdev->dev, PCC0_PA, SZ_4K);
	a->scg0     = devm_ioremap(&pdev->dev, SCG0_PA, SZ_4K);
	a->lpi2c3   = devm_ioremap(&pdev->dev, LPI2C3_PA, SZ_4K);
	a->sai0     = devm_ioremap(&pdev->dev, SAI0_PA, SZ_4K);
	a->iomuxc0  = devm_ioremap(&pdev->dev, IOMUXC0_PA, SZ_4K);
	a->rgpio1   = devm_ioremap(&pdev->dev, RGPIO1_PA, SZ_4K);
	if (!a->edma0 || !a->rgpio0 || !a->sema42_0 || !a->dmamux0 || !a->pcc0 ||
	    !a->scg0 || !a->lpi2c3 || !a->sai0 || !a->iomuxc0 || !a->rgpio1) {
		ret = -ENOMEM;
		goto err_free;
	}

	strscpy(card->driver, "exword-audio", sizeof(card->driver));
	strscpy(card->shortname, "EX-word Audio", sizeof(card->shortname));
	strscpy(card->longname, "CASIO EX-word DY890 SAI0 + LPI2C3 Audio", sizeof(card->longname));

	ret = snd_pcm_new(card, "SAI0 PCM", 0, 1, 0, &a->pcm);
	if (ret)
		goto err_free;

	a->pcm->private_data = a;
	strscpy(a->pcm->name, "EX-word SAI0", sizeof(a->pcm->name));
	snd_pcm_set_ops(a->pcm, SNDRV_PCM_STREAM_PLAYBACK, &exword_pcm_ops);
	snd_pcm_set_managed_buffer_all(a->pcm, SNDRV_DMA_TYPE_DEV, &pdev->dev,
				       32768, 65536);

	for (i = 0; i < ARRAY_SIZE(exword_controls); i++) {
		ret = snd_ctl_add(card, snd_ctl_new1(&exword_controls[i], a));
		if (ret)
			goto err_free;
	}

	ret = snd_card_register(card);
	if (ret)
		goto err_free;

	platform_set_drvdata(pdev, card);
	schedule_delayed_work(&a->jack_work, msecs_to_jiffies(500));

	dev_info(&pdev->dev,
		 "EX-word ALSA audio ready (SAI0 + eDMA0 + Codec 0x1A, hp=%d, vol=%d/15)\n",
		 exword_hp_inserted(a) ? 1 : 0, a->volume);
	return 0;

err_free:
	snd_card_free(card);
	return ret;
}

static void exword_audio_remove(struct platform_device *pdev)
{
	struct snd_card *card = platform_get_drvdata(pdev);
	struct exword_audio *a = card->private_data;

	cancel_delayed_work_sync(&a->jack_work);
	hrtimer_cancel(&a->period_timer);
	mutex_lock(&a->hw_lock);
	exword_sai0_edma_stop(a);
	exword_codec_power_off_locked(a);
	exword_m4_wakelock(a, false);
	mutex_unlock(&a->hw_lock);
	snd_card_free(card);
}

static const struct of_device_id exword_audio_of_match[] = {
	{ .compatible = "casio,exword-audio" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, exword_audio_of_match);

static struct platform_driver exword_audio_driver = {
	.probe  = exword_audio_probe,
	.remove = exword_audio_remove,
	.driver = {
		.name           = "exword-audio",
		.of_match_table = exword_audio_of_match,
	},
};
module_platform_driver(exword_audio_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CASIO EX-word DY890 ALSA Audio Driver (SAI0 + eDMA0 + LPI2C3 Codec)");
