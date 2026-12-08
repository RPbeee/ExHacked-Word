// SPDX-License-Identifier: GPL-2.0
/*
 * exword_winc1500.c - Microchip/Atmel ATWINC1500 SPI Wi-Fi driver (Ethernet
 * Bypass Mode) for CASIO EX-word DY890 (NXP i.MX 7ULP).
 *
 * Verified hardware map from stock DY890 firmware:
 *   - Chip:       ATWINC1500 (onboard SPI flash firmware 19.6.7, ETH_MODE capable)
 *   - PMIC rail:  LPI2C3 (0x41035000, PCC0+0xD4=0x410260D4), slave 0x4B, reg 0x1B = 0xEA
 *   - SPI bus:    LPSPI2 (0x40290000, PCC2+0xA4=0x403F00A4)
 *                 PTF8=SIN(ALT3), PTF9=SOUT(ALT3), PTF10=SCK(ALT3), PTF5=CS(GPIO)
 *   - PTF6:       Power/Reset control 1 (RGPIO1 0x400F00C4/C8 bit 6)
 *   - PTA0:       Power/Reset control 2 (RGPIO0 0x4100F004/08 bit 0)
 *   - PTF0:       IRQN active-low (RGPIO1 0x400F00D0 bit 0)
 *
 * Uses the stock 19.6.7 M2M firmware in Ethernet Bypass Mode (M2M_WIFI_MODE_ETHERNET)
 * without touching the WINC1500's internal SPI flash, so stock Casio Wi-Fi stays intact.
 *
 * Suspend: the WINC1500 is fully powered down with the exact stock sequence
 * (0x601c94c4: PTA0 LOW -> 50 ms -> PTF6 LOW -> 50 ms -> PMIC 0x4B reg 0x1B = 0xEE).
 * On resume the worker thread powers it up again, reboots the M2M firmware in
 * Ethernet Bypass Mode and re-joins the last requested network.
 *
 * Control via sysfs on wlan0 (or /bin/wifi helper):
 *   echo 1 > /sys/class/net/wlan0/winc_scan
 *   cat      /sys/class/net/wlan0/winc_scan
 *   echo "SSID PASS" > /sys/class/net/wlan0/winc_connect
 *   cat      /sys/class/net/wlan0/winc_status
 */
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/freezer.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>

/* Hardware physical addresses */
#define PCC0_PA         0x41026000UL
#define PCC0_LPI2C3_OFF 0x00D4u
#define LPI2C3_PA       0x41035000UL
#define RGPIO0_PA       0x4100F000UL /* PTA0 = bit 0 */

#define PCC2_PA         0x403F0000UL
#define PCC2_LPSPI2_OFF 0x00A4u
#define SCG1_PA         0x403E0000UL
#define SCG1_FIRCDIV_OFF 0x0304u
#define LPSPI2_PA       0x40290000UL
#define IOMUXC1_PA      0x40AC0000UL
#define RGPIO1_PA       0x400F0000UL /* PTF @ +0xC0 */

#define PTF_OFF         0xC0u
#define GPIO_PDOR       0x00u
#define GPIO_PSOR       0x04u
#define GPIO_PCOR       0x08u
#define GPIO_PDIR       0x10u
#define GPIO_PDDR       0x14u

/* LPSPI registers */
#define LPSPI_CR        0x10u
#define LPSPI_SR        0x14u
#define LPSPI_IER       0x18u
#define LPSPI_DER       0x1Cu
#define LPSPI_CFGR0     0x20u
#define LPSPI_CFGR1     0x24u
#define LPSPI_CCR       0x40u
#define LPSPI_FCR       0x58u
#define LPSPI_FSR       0x5Cu
#define LPSPI_TCR       0x60u
#define LPSPI_TDR       0x64u
#define LPSPI_RSR       0x70u
#define LPSPI_RDR       0x74u

/* ATWINC1500 SPI commands */
#define CMD_DMA_WRITE           0xC1u
#define CMD_DMA_READ            0xC2u
#define CMD_INTERNAL_WRITE      0xC3u
#define CMD_INTERNAL_READ       0xC4u
#define CMD_TERMINATE           0xC5u
#define CMD_REPEAT              0xC6u
#define CMD_DMA_EXT_WRITE       0xC7u
#define CMD_DMA_EXT_READ        0xC8u
#define CMD_SINGLE_WRITE        0xC9u
#define CMD_SINGLE_READ         0xCAu
#define CMD_RESET               0xCFu

/* ATWINC1500 registers */
#define NMI_CHIPID              0x00001000u
#define NMI_STATE_REG           0x00001014u
#define NMI_REV_REG             0x000013F4u
#define NMI_PIN_MUX_0           0x00001408u
#define NMI_INTR_ENABLE         0x00001A00u
#define NMI_GP_REG_2            0x000014A0u
#define NMI_SPI_PROTOCOL_CFG    0x0000E824u

#define WIFI_HOST_RCV_CTRL_0    0x00001070u
#define WIFI_HOST_RCV_CTRL_1    0x00001084u
#define WIFI_HOST_RCV_CTRL_2    0x00001078u
#define WIFI_HOST_RCV_CTRL_3    0x0000106Cu
#define WIFI_HOST_RCV_CTRL_4    0x0000150400u
#define NMI_WAIT_FOR_HOST_REG   0x000207BCu
#define BOOTROM_REG             0x000C000Cu
#define NMI_GP_REG_0            0x0000108Cu
#define M2M_MAC_ADDR_REG        0x000C0008u

#define M2M_FINISH_BOOT_ROM     0x10ADD09Eu
#define M2M_DRIVER_VER_MAGIC    0x13301361u  /* verified stock 0x601c4dbc -> NMI_GP_REG_0 */
#define M2M_START_FIRMWARE      0xEF522F61u  /* verified stock 0x601c4e08 -> BOOTROM_REG */
#define M2M_FINISH_INIT_STATE   0x02532636u  /* verified stock 0x601c4e40 <- NMI_GP_REG_0 */

/* M2M HIF groups & opcodes (verified against EX-word DY890 19.6.7 firmware) */
#define M2M_REQ_GROUP_WIFI      1u
#define M2M_REQ_DATA_PKT        0x80u

#define M2M_WIFI_REQ_SCAN               0x10u
#define M2M_WIFI_RESP_SCAN_DONE         0x11u
#define M2M_WIFI_REQ_SCAN_RESULT        0x12u
#define M2M_WIFI_RESP_SCAN_RESULT       0x13u
#define M2M_WIFI_REQ_SEND_ETH_PKT       0x1Cu
#define M2M_WIFI_RESP_ETH_RX_PKT        0x1Du
#define M2M_WIFI_REQ_DISCONNECT         0x2Bu
#define M2M_WIFI_RESP_CON_STATE_CHANGED 0x2Cu
#define M2M_WIFI_REQ_CONNECT            0x3Bu

#define M2M_HIF_HDR_OFFSET      8u
#define M2M_ETH_HDR_OFFSET      34u
#define M2M_ETH_DATA_OFFSET     (M2M_ETH_HDR_OFFSET - M2M_HIF_HDR_OFFSET) /* 26 */

#define WINC_MAX_SCAN_AP        24u

struct winc_hif_hdr {
	u8 gid;
	u8 op;
	__le16 length;
	__le32 pad;
} __packed;

struct winc_scan_entry {
	u8 valid;
	s8 rssi;
	u8 auth;
	u8 ch;
	u8 bssid[6];
	char ssid[34];
};

struct exword_winc {
	struct device *dev;
	struct net_device *ndev;

	void __iomem *pcc0;
	void __iomem *lpi2c3;
	void __iomem *rgpio0;
	void __iomem *pcc2;
	void __iomem *scg1;
	void __iomem *lpspi2;
	void __iomem *iomuxc1;
	void __iomem *rgpio1;

	struct mutex bus_lock;
	struct task_struct *worker;
	struct sk_buff_head tx_queue;
	bool stop_worker;

	bool crc_off;
	bool hw_ready;
	bool connected;
	bool suspended;      /* hardware powered down for system suspend */
	bool need_reinit;    /* worker must power up + reboot firmware */
	bool have_creds;     /* re-join saved_ssid after resume */
	char saved_ssid[33];
	char saved_pass[65];
	u32 chip_id;
	u8 mac_addr[ETH_ALEN];

	/* Scan state */
	struct mutex scan_lock;
	bool scan_in_progress;
	u8 scan_total;
	u8 scan_next_idx;
	struct winc_scan_entry scan_list[WINC_MAX_SCAN_AP];

	/* Pending connect/disconnect command */
	bool pending_scan;
	bool pending_connect;
	bool pending_disconnect;
	char req_ssid[33];
	char req_pass[65];

	u8 rx_buf[1600];
};

/* ---------------- CRC7 for initial ATWINC1500 SPI bringup ---------------- */
static u8 winc_crc7_byte(u8 crc, u8 b)
{
	int i;

	for (i = 0; i < 8; i++) {
		u8 bit = ((b >> (7 - i)) ^ (crc >> 6)) & 1u;
		crc = (crc << 1) & 0x7Fu;
		if (bit)
			crc ^= 0x09u;
	}
	return crc;
}

static u8 winc_crc7(const u8 *buf, size_t len)
{
	/* Verified against stock EX-word DY890 0x601c52cc / table 0x60163324:
	 * initial CRC7 seed is 0x7F (e.g. [CA 00 E8 24] -> 0xBC).
	 */
	u8 crc = 0x7Fu;
	size_t i;

	for (i = 0; i < len; i++)
		crc = winc_crc7_byte(crc, buf[i]);
	return (crc << 1) & 0xFEu;
}

/* ---------------- LPI2C3 PMIC power rail (0x4B reg 0x1B = 0xEA) ---------------- */
static int lpi2c3_write_reg(struct exword_winc *w, u8 addr7, u8 reg, u8 val)
{
	void __iomem *i2c = w->lpi2c3;
	bool already_on;
	int tries;

	already_on = !!(readl_relaxed(w->pcc0 + PCC0_LPI2C3_OFF) & BIT(30));
	if (!already_on) {
		/* Enable PCC0_LPI2C3 (0x41000000 = CGC | PCS=1) */
		writel_relaxed(0x41000000u, w->pcc0 + PCC0_LPI2C3_OFF);
		for (tries = 10000; tries > 0; tries--) {
			if (readl_relaxed(w->pcc0 + PCC0_LPI2C3_OFF) & BIT(30))
				break;
			udelay(1);
		}
	}

	/* Wait if M4 is currently using LPI2C3 (MSR bits 25:24 = MBF/BBF) */
	for (tries = 20000; tries > 0; tries--) {
		if (!(readl_relaxed(i2c + 0x14u) & 0x03000000u))
			break;
		udelay(2);
	}

	/* Only SW-reset/reinit LPI2C3 if M4 has not already enabled it */
	if (!(readl_relaxed(i2c + 0x10u) & 1u)) {
		writel_relaxed(readl_relaxed(i2c + 0x10u) | 2u, i2c + 0x10u);
		udelay(1000);
		writel_relaxed(readl_relaxed(i2c + 0x10u) & ~2u, i2c + 0x10u);
		for (tries = 10000; tries > 0; tries--) {
			if (!(readl_relaxed(i2c + 0x10u) & 2u))
				break;
			udelay(1);
		}

		writel_relaxed(0x00000000u, i2c + 0x20u); /* CFGR0 */
		writel_relaxed(0x00000001u, i2c + 0x24u); /* CFGR1: Master */
		writel_relaxed(0x00000000u, i2c + 0x28u); /* CFGR2 */
		writel_relaxed(0x000B0000u, i2c + 0x2Cu); /* CFGR3 */
		writel_relaxed(0x01040409u, i2c + 0x48u); /* MCCR0 (exact M4 value) */
		writel_relaxed(readl_relaxed(i2c + 0x10u) | 1u, i2c + 0x10u); /* MEN */
		writel_relaxed(0x00000000u, i2c + 0x58u); /* MFCR */
		dsb();
	}

	/* Clear flags and reset FIFOs */
	writel_relaxed(0x00003E00u, i2c + 0x14u);
	writel_relaxed(readl_relaxed(i2c + 0x10u) | 0x300u, i2c + 0x10u);
	dsb();

	/* START + addr_w, reg, val, STOP */
	writel_relaxed(0x400u | ((u32)addr7 << 1), i2c + 0x60u);
	writel_relaxed(0x000u | reg, i2c + 0x60u);
	writel_relaxed(0x000u | val, i2c + 0x60u);
	writel_relaxed(0x200u, i2c + 0x60u);
	dsb();

	/* Wait for STOP detect (MSR bit 9 = SDF) */
	for (tries = 50000; tries > 0; tries--) {
		u32 msr = readl_relaxed(i2c + 0x14u);
		if (msr & 0x00000200u) {
			writel_relaxed(msr & 0x00003E00u, i2c + 0x14u);
			return (msr & 0x00000400u) ? -EIO : 0; /* NDF check */
		}
		udelay(2);
	}
	return -ETIMEDOUT;
}

/* ---------------- LPSPI2 polling driver (manual GPIO CS on PTF5) ---------------- */
static inline void winc_cs_low(struct exword_winc *w)
{
	writel_relaxed(BIT(5), w->rgpio1 + PTF_OFF + GPIO_PCOR);
	dsb();
	ndelay(100);
}

static inline void winc_cs_high(struct exword_winc *w)
{
	ndelay(100);
	dsb();
	writel_relaxed(BIT(5), w->rgpio1 + PTF_OFF + GPIO_PSOR);
	dsb();
	ndelay(200);
}

static void lpspi2_init(struct exword_winc *w)
{
	void __iomem *spi = w->lpspi2;
	u32 fircdiv, div2, src_hz, sckdiv, ccr;
	int tries;

	/*
	 * Route LPSPI2 to independent fixed FIRC_BUS_CLK (PCC2 PCS=3, 48 MHz / DIV2)
	 * so CPU/SPLL/NIC frequency scaling never perturbs ATWINC1500 SPI timing.
	 */
	fircdiv = readl_relaxed(w->scg1 + SCG1_FIRCDIV_OFF);
	div2 = (fircdiv >> 8) & 0x7u;
	if (div2 == 0u) {
		/* FIRCDIV2 was gated: enable /1 (48 MHz) without touching DIV1 */
		fircdiv = (fircdiv & ~0x700u) | 0x100u;
		writel_relaxed(fircdiv, w->scg1 + SCG1_FIRCDIV_OFF);
		dsb();
		div2 = 1u;
	}
	src_hz = 48000000u >> (div2 - 1u);

	/* Safe PCC clock switch: gate CGC off first, then select PCS=3 (FIRC_BUS_CLK) | CGC */
	writel_relaxed(readl_relaxed(w->pcc2 + PCC2_LPSPI2_OFF) & ~BIT(30),
		       w->pcc2 + PCC2_LPSPI2_OFF);
	for (tries = 10000; tries > 0; tries--) {
		if (!(readl_relaxed(w->pcc2 + PCC2_LPSPI2_OFF) & BIT(30)))
			break;
		udelay(1);
	}
	writel_relaxed(0x43000000u, w->pcc2 + PCC2_LPSPI2_OFF);
	for (tries = 10000; tries > 0; tries--) {
		if (readl_relaxed(w->pcc2 + PCC2_LPSPI2_OFF) & BIT(30))
			break;
		udelay(1);
	}

	/* SW reset LPSPI2 + FIFOs */
	writel_relaxed(0x00000302u, spi + LPSPI_CR);
	udelay(1000);
	writel_relaxed(0x00000000u, spi + LPSPI_CR);
	dsb();

	/* Target ~8 MHz SCK with PRESCALE=0 (/1): SCK = src_hz / (sckdiv + 2) */
	if (src_hz > 16000000u)
		sckdiv = (src_hz + 7999999u) / 8000000u;
	else
		sckdiv = 2u;
	if (sckdiv < 2u)
		sckdiv = 2u;
	sckdiv -= 2u;
	if (sckdiv > 0xFFu)
		sckdiv = 0xFFu;
	ccr = (2u << 24) | (2u << 16) | (2u << 8) | sckdiv;

	writel_relaxed(0x00000000u, spi + LPSPI_IER);
	writel_relaxed(0x00000000u, spi + LPSPI_DER);
	writel_relaxed(0x00000000u, spi + LPSPI_CFGR0);
	writel_relaxed(0x00000003u, spi + LPSPI_CFGR1); /* MASTER=1, SAMPLE=1 */
	writel_relaxed(ccr, spi + LPSPI_CCR);
	writel_relaxed(0x00000000u, spi + LPSPI_FCR);
	writel_relaxed(0x00000001u, spi + LPSPI_CR);    /* MEN=1 */
	dsb();

	/* Set TCR once: PRESCALE=0 (/1), CPOL=0, CPHA=0, FRAMESZ=7 (8-bit) */
	writel_relaxed(0x00000007u, spi + LPSPI_TCR);
	dsb();
	for (tries = 10000; tries > 0; tries--) {
		if ((readl_relaxed(spi + LPSPI_FSR) & 0x7u) == 0u)
			break;
		udelay(1);
	}

	dev_info(w->dev, "LPSPI2 clocked from FIRC_BUS_CLK (%u Hz, SCK=%u Hz)\n",
		 src_hz, src_hz / (sckdiv + 2u));
}

static void lpspi2_xfer(struct exword_winc *w, const u8 *tx, u8 *rx, size_t len)
{
	void __iomem *spi = w->lpspi2;
	size_t tx_i = 0, rx_i = 0;
	unsigned int guard = 2000000u;

	/* Drain any stale RX bytes */
	while (!(readl_relaxed(spi + LPSPI_RSR) & BIT(1)) && guard--)
		(void)readl_relaxed(spi + LPSPI_RDR);

	guard = 2000000u;
	while (rx_i < len && guard--) {
		while (tx_i < len && ((readl_relaxed(spi + LPSPI_FSR) & 0x7u) < 3u)) {
			u8 b = tx ? tx[tx_i] : 0x00u;
			writel_relaxed(b, spi + LPSPI_TDR);
			tx_i++;
		}
		while (rx_i < tx_i && !(readl_relaxed(spi + LPSPI_RSR) & BIT(1))) {
			u8 b = (u8)readl_relaxed(spi + LPSPI_RDR);
			if (rx)
				rx[rx_i] = b;
			rx_i++;
		}
	}

	/* Ensure shifter finishes final edge (MBF=0) before caller raises CS */
	guard = 100000u;
	while ((readl_relaxed(spi + LPSPI_SR) & BIT(24)) && guard--)
		cpu_relax();
}

/* ---------------- ATWINC1500 SPI protocol layer ---------------- */
static int winc_spi_cmd(struct exword_winc *w, u8 cmd, u32 addr, u32 data,
			u32 sz, bool clockless)
{
	u8 bc[10];
	size_t len = 1;
	size_t ix;

	bc[0] = cmd;
	switch (cmd) {
	case CMD_SINGLE_READ:
		bc[1] = (addr >> 16) & 0xFFu;
		bc[2] = (addr >> 8) & 0xFFu;
		bc[3] = addr & 0xFFu;
		len = 4;
		break;
	case CMD_INTERNAL_READ:
		bc[1] = (addr >> 8) & 0xFFu;
		if (clockless)
			bc[1] |= 0x80u;
		bc[2] = addr & 0xFFu;
		bc[3] = 0x00u;
		len = 4;
		break;
	case CMD_SINGLE_WRITE:
		bc[1] = (addr >> 16) & 0xFFu;
		bc[2] = (addr >> 8) & 0xFFu;
		bc[3] = addr & 0xFFu;
		bc[4] = (data >> 24) & 0xFFu;
		bc[5] = (data >> 16) & 0xFFu;
		bc[6] = (data >> 8) & 0xFFu;
		bc[7] = data & 0xFFu;
		len = 8;
		break;
	case CMD_INTERNAL_WRITE:
		bc[1] = (addr >> 8) & 0xFFu;
		if (clockless)
			bc[1] |= 0x80u;
		bc[2] = addr & 0xFFu;
		bc[3] = (data >> 24) & 0xFFu;
		bc[4] = (data >> 16) & 0xFFu;
		bc[5] = (data >> 8) & 0xFFu;
		bc[6] = data & 0xFFu;
		len = 7;
		break;
	case CMD_DMA_EXT_READ:
	case CMD_DMA_EXT_WRITE:
		bc[1] = (addr >> 16) & 0xFFu;
		bc[2] = (addr >> 8) & 0xFFu;
		bc[3] = addr & 0xFFu;
		bc[4] = (sz >> 16) & 0xFFu;
		bc[5] = (sz >> 8) & 0xFFu;
		bc[6] = sz & 0xFFu;
		len = 7;
		break;
	case CMD_RESET:
		bc[1] = 0xFFu;
		bc[2] = 0xFFu;
		bc[3] = 0xFFu;
		len = 4;
		break;
	default:
		return -EINVAL;
	}

	if (!w->crc_off) {
		bc[len] = winc_crc7(bc, len);
		len++;
	}

	ix = len;
	lpspi2_xfer(w, bc, NULL, ix);
	return 0;
}

static int winc_spi_cmd_rsp(struct exword_winc *w, u8 cmd)
{
	u8 rsp = 0;
	int retry = 64;

	while (retry--) {
		lpspi2_xfer(w, NULL, &rsp, 1);
		if (rsp == cmd) {
			/* Match stock 0x601c53f0: poll up to 16 bytes for 0x00 status */
			int st_retry = 16;
			while (st_retry--) {
				lpspi2_xfer(w, NULL, &rsp, 1);
				if (rsp == 0x00u)
					return 0;
			}
			dev_err_ratelimited(w->dev, "SPI cmd 0x%02x bad status 0x%02x\n", cmd, rsp);
			return -EIO;
		}
		if (rsp != 0x00u && rsp != 0xFFu) {
			dev_err_ratelimited(w->dev, "SPI cmd 0x%02x unexpected rsp 0x%02x\n", cmd, rsp);
			return -EPROTO;
		}
	}
	dev_err_ratelimited(w->dev, "SPI cmd 0x%02x timeout (last=0x%02x)\n", cmd, rsp);
	return -ETIMEDOUT;
}

static int winc_spi_data_read(struct exword_winc *w, u8 *buf, size_t sz, bool clockless)
{
	u8 hdr = 0;
	int retry = 64;

	while (retry--) {
		lpspi2_xfer(w, NULL, &hdr, 1);
		/* Valid data start tokens are 0xF0..0xF3 (never 0xFF idle high!) */
		if ((hdr & 0xFCu) == 0xF0u) {
			lpspi2_xfer(w, NULL, buf, sz);
			if (!w->crc_off) {
				u8 crc[2];
				lpspi2_xfer(w, NULL, crc, 2);
			}
			return 0;
		}
	}
	dev_err_ratelimited(w->dev, "SPI data_read timeout (last=0x%02x)\n", hdr);
	return -ETIMEDOUT;
}

static int winc_spi_data_write(struct exword_winc *w, const u8 *buf, size_t sz)
{
	u8 hdr = 0xF3u;
	u8 crc[2] = { 0, 0 };
	u8 rsp = 0;
	int retry = 64;

	lpspi2_xfer(w, &hdr, NULL, 1);
	lpspi2_xfer(w, buf, NULL, sz);
	if (!w->crc_off)
		lpspi2_xfer(w, crc, NULL, 2);

	/* Wait for data response (0xC3) then 0x00 status */
	while (retry--) {
		lpspi2_xfer(w, NULL, &rsp, 1);
		if (rsp == 0xC3u) {
			int st_retry = 16;
			while (st_retry--) {
				lpspi2_xfer(w, NULL, &rsp, 1);
				if (rsp == 0x00u)
					return 0;
			}
			return -EIO;
		}
	}
	return -ETIMEDOUT;
}

static int winc_read_reg(struct exword_winc *w, u32 addr, u32 *val)
{
	u8 cmd = (addr <= 0x30u) ? CMD_INTERNAL_READ : CMD_SINGLE_READ;
	bool clockless = (addr <= 0x30u);
	u8 buf[4];
	int ret;

	winc_cs_low(w);
	winc_spi_cmd(w, cmd, addr, 0, 0, clockless);
	ret = winc_spi_cmd_rsp(w, cmd);
	if (!ret)
		ret = winc_spi_data_read(w, buf, 4, clockless);
	winc_cs_high(w);

	if (!ret)
		*val = (u32)buf[0] | ((u32)buf[1] << 8) |
		       ((u32)buf[2] << 16) | ((u32)buf[3] << 24);
	return ret;
}

static int winc_write_reg(struct exword_winc *w, u32 addr, u32 val)
{
	u8 cmd = (addr <= 0x30u) ? CMD_INTERNAL_WRITE : CMD_SINGLE_WRITE;
	bool clockless = (addr <= 0x30u);
	int ret;

	winc_cs_low(w);
	winc_spi_cmd(w, cmd, addr, val, 0, clockless);
	ret = winc_spi_cmd_rsp(w, cmd);
	winc_cs_high(w);
	return ret;
}

static int winc_read_block(struct exword_winc *w, u32 addr, u8 *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		size_t chunk = min_t(size_t, len - off, 512u);
		int ret;

		winc_cs_low(w);
		winc_spi_cmd(w, CMD_DMA_EXT_READ, addr + off, 0, chunk, false);
		ret = winc_spi_cmd_rsp(w, CMD_DMA_EXT_READ);
		if (!ret)
			ret = winc_spi_data_read(w, buf + off, chunk, false);
		winc_cs_high(w);
		if (ret)
			return ret;
		off += chunk;
	}
	return 0;
}

static int winc_write_block(struct exword_winc *w, u32 addr, const u8 *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		size_t chunk = min_t(size_t, len - off, 512u);
		int ret;

		winc_cs_low(w);
		winc_spi_cmd(w, CMD_DMA_EXT_WRITE, addr + off, 0, chunk, false);
		ret = winc_spi_cmd_rsp(w, CMD_DMA_EXT_WRITE);
		if (!ret)
			ret = winc_spi_data_write(w, buf + off, chunk);
		winc_cs_high(w);
		if (ret)
			return ret;
		off += chunk;
	}
	return 0;
}

static int winc_spi_protocol_init(struct exword_winc *w)
{
	u32 reg = 0;
	int ret;

	/* First try reading 0xE824 with CRC enabled (freshly reset chip) */
	w->crc_off = false;
	ret = winc_read_reg(w, NMI_SPI_PROTOCOL_CFG, &reg);
	if (ret) {
		dev_info(w->dev, "WINC1500 SPI read 0xE824 with CRC7 failed (%d), retrying CRC-off\n", ret);
		/* Maybe CRC was already disabled */
		w->crc_off = true;
		ret = winc_read_reg(w, NMI_SPI_PROTOCOL_CFG, &reg);
		if (ret)
			return ret;
	}
	dev_info(w->dev, "WINC1500 SPI 0xE824=0x%08x (crc_off=%d)\n", reg, w->crc_off);

	if (!w->crc_off) {
		/* Match stock 0x601c5ae4: set bits[6:2] = 0x14 (512B block, CRC7 OFF) */
		reg = (reg & ~0x7Cu) | 0x50u;
		ret = winc_write_reg(w, NMI_SPI_PROTOCOL_CFG, reg);
		if (ret)
			return ret;
		w->crc_off = true;
	}

	/* Verify chip ID readable with CRC off */
	ret = winc_read_reg(w, NMI_CHIPID, &w->chip_id);
	if (ret)
		return ret;

	/* Ensure 512B DMA block size (bits[6:4] = 5) */
	ret = winc_read_reg(w, NMI_SPI_PROTOCOL_CFG, &reg);
	if (!ret) {
		reg = (reg & ~0x70u) | 0x50u;
		winc_write_reg(w, NMI_SPI_PROTOCOL_CFG, reg);
	}
	return 0;
}

/* ---------------- ATWINC1500 Firmware Boot (Ethernet Bypass Mode) ---------------- */
static int winc_boot_ethernet_mode(struct exword_winc *w)
{
	u32 reg = 0, rf_rev = 0, efuse_addr = 0;
	u8 mac_hdr[8];
	int tries, ret;

	ret = winc_read_reg(w, NMI_REV_REG, &rf_rev);
	if (ret)
		return ret;
	dev_info(w->dev, "ATWINC1500 detected: chip_id=0x%08x rf_rev=0x%08x\n",
		 w->chip_id, rf_rev);

	/* 1. Wait for boot ROM ready (NMI_STATE_REG bit 31) */
	for (tries = 1000; tries > 0; tries--) {
		ret = winc_read_reg(w, NMI_STATE_REG, &reg);
		if (!ret && (reg & BIT(31)))
			break;
		msleep(1);
	}
	if (!tries) {
		dev_err(w->dev, "Timeout waiting for WINC1500 boot ROM (state=0x%08x)\n", reg);
		return -ETIMEDOUT;
	}

	/* 2. Check WAIT_FOR_HOST / BOOTROM_REG == M2M_FINISH_BOOT_ROM */
	ret = winc_read_reg(w, NMI_WAIT_FOR_HOST_REG, &reg);
	if (!ret && !(reg & 1u)) {
		for (tries = 1000; tries > 0; tries--) {
			ret = winc_read_reg(w, BOOTROM_REG, &reg);
			if (!ret && reg == M2M_FINISH_BOOT_ROM)
				break;
			msleep(1);
		}
		if (!tries) {
			dev_err(w->dev, "Timeout waiting for FINISH_BOOT_ROM (got 0x%08x)\n", reg);
			return -ETIMEDOUT;
		}
	}

	/* 3. Enable ETHERNET BYPASS MODE (verified exact stock 0x601c4dbc..0x601c4e14) */
	winc_write_reg(w, NMI_GP_REG_0, M2M_DRIVER_VER_MAGIC);
	reg = 0x180u | (((w->chip_id & 0xFFFu) >= 0x3A0u) ? 0x02u : 0x00u);
	winc_write_reg(w, NMI_GP_REG_2, reg);
	winc_write_reg(w, BOOTROM_REG, M2M_START_FIRMWARE);

	/* 4. Wait for M2M 19.6.7 firmware init completion (0x02532636 in NMI_GP_REG_0) */
	for (tries = 1000; tries > 0; tries--) {
		ret = winc_read_reg(w, NMI_GP_REG_0, &reg);
		if (!ret && reg == M2M_FINISH_INIT_STATE)
			break;
		msleep(2);
	}
	if (!tries) {
		dev_err(w->dev, "Timeout waiting for WINC1500 FW start (gp0=0x%08x)\n", reg);
		return -ETIMEDOUT;
	}
	winc_write_reg(w, NMI_GP_REG_0, 0);

	/* 5. Enable host interrupts on WINC1500 (exact stock 0x601c4950) */
	if (!winc_read_reg(w, NMI_PIN_MUX_0, &reg))
		winc_write_reg(w, NMI_PIN_MUX_0, reg | 0x00000100u);
	if (!winc_read_reg(w, NMI_INTR_ENABLE, &reg))
		winc_write_reg(w, NMI_INTR_ENABLE, reg | 0x00010000u);

	/* 6. Read factory MAC address (exact stock 0x601c4ef8) */
	eth_random_addr(w->mac_addr);
	if (!winc_read_reg(w, M2M_MAC_ADDR_REG, &efuse_addr) && efuse_addr) {
		if (!winc_read_block(w, efuse_addr | 0x30000u, mac_hdr, 8)) {
			u32 mac_ptr = (u32)mac_hdr[0] | ((u32)mac_hdr[1] << 8);
			u8 mac[6];

			if (!winc_read_block(w, mac_ptr | 0x30000u, mac, 6) &&
			    is_valid_ether_addr(mac))
				memcpy(w->mac_addr, mac, ETH_ALEN);
		}
	}

	dev_info(w->dev, "ATWINC1500 19.6.7 booted in Ethernet Bypass Mode! MAC=%pM\n",
		 w->mac_addr);
	return 0;
}

/* ---------------- HIF TX / RX Engine ---------------- */
static int winc_hif_send(struct exword_winc *w, u8 gid, u8 op,
			 const void *ctrl, u16 ctrl_sz,
			 const void *data, u16 data_sz, u16 data_off)
{
	struct winc_hif_hdr hdr;
	u16 total_len;
	u32 dma_addr = 0, reg = 0;
	int tries, ret;

	memset(&hdr, 0, sizeof(hdr));
	hdr.gid = gid;
	hdr.op = op & 0x7Fu;
	total_len = data ? (data_off + data_sz + M2M_HIF_HDR_OFFSET)
			 : (ctrl_sz + M2M_HIF_HDR_OFFSET);
	hdr.length = cpu_to_le16(total_len);

	if (total_len > 1600u)
		return -EMSGSIZE;

	/* Step 1: Request TX DMA buffer via NMI_GP_REG_0 (0x108C) + CTRL_2 (0x1078) */
	reg = (u32)gid | ((u32)op << 8) | ((u32)total_len << 16);
	ret = winc_write_reg(w, NMI_GP_REG_0, reg);
	if (ret)
		return ret;
	ret = winc_write_reg(w, WIFI_HOST_RCV_CTRL_2, 2u);
	if (ret)
		return ret;

	/* Step 2: Poll CTRL_2 bit 1 == 0 */
	for (tries = 1000; tries > 0; tries--) {
		ret = winc_read_reg(w, WIFI_HOST_RCV_CTRL_2, &reg);
		if (ret)
			return ret;
		if (!(reg & 2u))
			break;
		if (tries < 900)
			usleep_range(200, 500);
	}
	if (!tries)
		return -ETIMEDOUT;

	/* Step 3: Read allocated WINC DMA buffer address from 0x150400 */
	ret = winc_read_reg(w, WIFI_HOST_RCV_CTRL_4, &dma_addr);
	if (ret || !dma_addr)
		return ret ? ret : -ENOMEM;

	/* Step 4: Write HIF header, optional ctrl payload, optional data payload */
	ret = winc_write_block(w, dma_addr, (const u8 *)&hdr, sizeof(hdr));
	if (ret)
		return ret;
	if (ctrl && ctrl_sz) {
		ret = winc_write_block(w, dma_addr + M2M_HIF_HDR_OFFSET, ctrl, ctrl_sz);
		if (ret)
			return ret;
	}
	if (data && data_sz) {
		ret = winc_write_block(w, dma_addr + M2M_HIF_HDR_OFFSET + data_off,
				       data, data_sz);
		if (ret)
			return ret;
	}

	/* Step 5: Notify WINC1500 TX ready via CTRL_3 (0x106C) */
	return winc_write_reg(w, WIFI_HOST_RCV_CTRL_3, (dma_addr << 2) | 2u);
}

static void winc_hif_rx_done(struct exword_winc *w)
{
	u32 reg = 0;

	if (!winc_read_reg(w, WIFI_HOST_RCV_CTRL_0, &reg))
		winc_write_reg(w, WIFI_HOST_RCV_CTRL_0, reg | 2u);
}

static void winc_handle_wifi_rx(struct exword_winc *w, u8 op, u32 payload_addr, u16 payload_len)
{
	switch (op) {
	case M2M_WIFI_RESP_SCAN_DONE: {
		u8 buf[4];
		if (!winc_read_block(w, payload_addr, buf, 4)) {
			u8 num_ap = buf[0];
			s8 status = (s8)buf[1];

			dev_info(w->dev, "Wi-Fi scan done: %u APs found (status=%d)\n",
				 num_ap, status);
			mutex_lock(&w->scan_lock);
			memset(w->scan_list, 0, sizeof(w->scan_list));
			w->scan_total = min_t(u8, num_ap, WINC_MAX_SCAN_AP);
			w->scan_next_idx = 0;
			w->scan_in_progress = (w->scan_total > 0);
			mutex_unlock(&w->scan_lock);
		}
		winc_hif_rx_done(w);
		if (w->scan_in_progress) {
			u8 req[4] = { 0, 0, 0, 0 };
			winc_hif_send(w, M2M_REQ_GROUP_WIFI, M2M_WIFI_REQ_SCAN_RESULT,
				      req, 4, NULL, 0, 0);
		}
		return;
	}

	case M2M_WIFI_RESP_SCAN_RESULT: {
		u8 buf[44];
		u8 next_idx = 0;
		bool fetch_more = false;

		if (!winc_read_block(w, payload_addr, buf, 44)) {
			u8 idx = buf[0];
			s8 rssi = (s8)buf[1];
			u8 auth = buf[2];
			u8 ch = buf[3];

			mutex_lock(&w->scan_lock);
			if (idx < WINC_MAX_SCAN_AP) {
				struct winc_scan_entry *e = &w->scan_list[idx];
				e->valid = 1;
				e->rssi = rssi;
				e->auth = auth;
				e->ch = ch;
				memcpy(e->bssid, buf + 4, 6);
				memcpy(e->ssid, buf + 10, 33);
				e->ssid[33] = '\0';
				dev_info(w->dev, "  AP[%u]: %-24s ch=%2u rssi=%4d auth=%u (%pM)\n",
					 idx, e->ssid, ch, rssi, auth, e->bssid);
			}
			w->scan_next_idx = idx + 1;
			if (w->scan_next_idx < w->scan_total) {
				next_idx = w->scan_next_idx;
				fetch_more = true;
			} else {
				w->scan_in_progress = false;
			}
			mutex_unlock(&w->scan_lock);
		}
		winc_hif_rx_done(w);
		if (fetch_more) {
			u8 req[4] = { next_idx, 0, 0, 0 };
			winc_hif_send(w, M2M_REQ_GROUP_WIFI, M2M_WIFI_REQ_SCAN_RESULT,
				      req, 4, NULL, 0, 0);
		}
		return;
	}

	case M2M_WIFI_RESP_CON_STATE_CHANGED: {
		u8 buf[4];
		if (!winc_read_block(w, payload_addr, buf, 4)) {
			u8 state = buf[0];
			u8 err = buf[1];
			w->connected = (state == 1u);
			dev_info(w->dev, "Wi-Fi link %s (state=%u err=%u)\n",
				 w->connected ? "UP (CONNECTED)" : "DOWN (DISCONNECTED)",
				 state, err);
			if (w->connected) {
				netif_carrier_on(w->ndev);
				netif_wake_queue(w->ndev);
			} else {
				netif_carrier_off(w->ndev);
			}
		}
		winc_hif_rx_done(w);
		return;
	}

	case M2M_WIFI_RESP_ETH_RX_PKT: {
		__le16 rsvd[2];
		if (!winc_read_block(w, payload_addr, (u8 *)rsvd, 4)) {
			u16 pkt_sz = le16_to_cpu(rsvd[0]);
			u16 pkt_off = le16_to_cpu(rsvd[1]);

			if (pkt_sz >= ETH_HLEN && pkt_sz <= sizeof(w->rx_buf) &&
			    (u32)pkt_off + pkt_sz <= payload_len) {
				if (!winc_read_block(w, payload_addr + pkt_off,
						     w->rx_buf, pkt_sz)) {
					struct sk_buff *skb;

					skb = netdev_alloc_skb_ip_align(w->ndev, pkt_sz);
					if (skb) {
						skb_put_data(skb, w->rx_buf, pkt_sz);
						skb->protocol = eth_type_trans(skb, w->ndev);
						w->ndev->stats.rx_packets++;
						w->ndev->stats.rx_bytes += pkt_sz;
						netif_rx(skb);
					} else {
						w->ndev->stats.rx_dropped++;
					}
				}
			}
		}
		winc_hif_rx_done(w);
		return;
	}

	default:
		dev_dbg(w->dev, "HIF RX unhandled op=0x%02x len=%u\n", op, payload_len);
		winc_hif_rx_done(w);
		return;
	}
}

static bool winc_poll_rx(struct exword_winc *w)
{
	int budget = 16;
	bool got_any = false;

	while (budget--) {
		u32 ctrl0 = 0, rx_addr = 0;
		struct winc_hif_hdr hdr;
		u16 rx_sz;

		if (winc_read_reg(w, WIFI_HOST_RCV_CTRL_0, &ctrl0))
			break;
		if (!(ctrl0 & 1u))
			break;

		got_any = true;
		/* Clear interrupt bit 0 */
		winc_write_reg(w, WIFI_HOST_RCV_CTRL_0, ctrl0 & ~1u);
		rx_sz = (ctrl0 >> 2) & 0xFFFu;
		if (!rx_sz)
			continue;

		if (winc_read_reg(w, WIFI_HOST_RCV_CTRL_1, &rx_addr) || !rx_addr) {
			winc_hif_rx_done(w);
			continue;
		}

		if (winc_read_block(w, rx_addr, (u8 *)&hdr, sizeof(hdr))) {
			winc_hif_rx_done(w);
			continue;
		}

		if (le16_to_cpu(hdr.length) < M2M_HIF_HDR_OFFSET) {
			winc_hif_rx_done(w);
			continue;
		}

		if (hdr.gid == M2M_REQ_GROUP_WIFI)
			winc_handle_wifi_rx(w, hdr.op, rx_addr + M2M_HIF_HDR_OFFSET,
					    le16_to_cpu(hdr.length) - M2M_HIF_HDR_OFFSET);
		else
			winc_hif_rx_done(w);
	}
	return got_any;
}

static void winc_do_connect(struct exword_winc *w, const char *ssid, const char *pass)
{
	u8 hdr[0x30];
	size_t ssid_len = strlen(ssid);
	size_t pass_len = strlen(pass);

	if (ssid_len == 0 || ssid_len > 32)
		return;

	memset(hdr, 0, sizeof(hdr));
	hdr[2] = 0;    /* u8CredStoreFlags = 0 (do NOT overwrite Casio flash profile!) */
	hdr[3] = 0xFF; /* u8Channel = M2M_WIFI_CH_ALL */
	hdr[4] = (u8)ssid_len;
	memcpy(hdr + 5, ssid, ssid_len);

	if (pass_len == 0) {
		/* OPEN network (exact stock 0x601c71dc) */
		u16 cred_sz = 0x2Cu;
		hdr[0] = cred_sz & 0xFFu;
		hdr[1] = (cred_sz >> 8) & 0xFFu;
		hdr[0x2C] = 1u; /* M2M_WIFI_SEC_OPEN */
		dev_info(w->dev, "Connecting to OPEN SSID '%s'...\n", ssid);
		winc_hif_send(w, M2M_REQ_GROUP_WIFI, M2M_WIFI_REQ_CONNECT,
			      hdr, sizeof(hdr), NULL, 0, 0);
	} else {
		/* WPA2-PSK network (exact stock 0x601c72fc) */
		u8 psk[0x6C];
		u16 cred_sz = 0x2Cu + 0x6Cu;

		if (pass_len > 63)
			pass_len = 63;
		hdr[0] = cred_sz & 0xFFu;
		hdr[1] = (cred_sz >> 8) & 0xFFu;
		hdr[0x2C] = 2u; /* M2M_WIFI_SEC_WPA_PSK */
		memset(psk, 0, sizeof(psk));
		psk[0] = (u8)pass_len;
		memcpy(psk + 1, pass, pass_len);
		dev_info(w->dev, "Connecting to WPA2-PSK SSID '%s'...\n", ssid);
		winc_hif_send(w, M2M_REQ_GROUP_WIFI, M2M_WIFI_REQ_CONNECT | M2M_REQ_DATA_PKT,
			      hdr, sizeof(hdr), psk, sizeof(psk), sizeof(hdr));
	}
}

static int winc_hw_power_on(struct exword_winc *w);
static int winc_reinit_locked(struct exword_winc *w);

/* Max TX frames sent per worker iteration before RX is serviced */
#define WINC_TX_BUDGET	8

static int winc_worker_fn(void *arg)
{
	struct exword_winc *w = arg;
	unsigned int idle_ticks = 0;

	set_freezable();
	while (!kthread_should_stop() && !w->stop_worker) {
		bool did_work = false;
		bool irqn_low;
		unsigned int tx_budget;

		try_to_freeze();
		mutex_lock(&w->bus_lock);

		if (w->suspended) {
			mutex_unlock(&w->bus_lock);
			msleep(20);
			continue;
		}
		if (w->need_reinit) {
			int ret = winc_reinit_locked(w);

			mutex_unlock(&w->bus_lock);
			if (ret) {
				dev_err(w->dev, "WINC1500 re-init after resume failed: %d (retrying)\n", ret);
				msleep(1000);
			}
			continue;
		}

		if (w->pending_disconnect) {
			w->pending_disconnect = false;
			winc_hif_send(w, M2M_REQ_GROUP_WIFI, M2M_WIFI_REQ_DISCONNECT,
				      NULL, 0, NULL, 0, 0);
			did_work = true;
		}
		if (w->pending_scan) {
			u8 req[4] = { 0xFFu, 0, 0, 0 }; /* all channels */
			w->pending_scan = false;
			winc_hif_send(w, M2M_REQ_GROUP_WIFI, M2M_WIFI_REQ_SCAN,
				      req, 4, NULL, 0, 0);
			did_work = true;
		}
		if (w->pending_connect) {
			char ssid[33], pass[65];
			strscpy(ssid, w->req_ssid, sizeof(ssid));
			strscpy(pass, w->req_pass, sizeof(pass));
			w->pending_connect = false;
			winc_do_connect(w, ssid, pass);
			did_work = true;
		}

		/*
		 * Drain TX Ethernet queue, bounded per iteration so that RX
		 * polling and bus_lock release are never starved by a TX burst
		 * (#156). Leftover frames are sent on the next iteration.
		 */
		for (tx_budget = WINC_TX_BUDGET; tx_budget; tx_budget--) {
			struct sk_buff *skb = skb_dequeue(&w->tx_queue);
			if (!skb)
				break;
			if (w->connected && skb->len <= 1518u) {
				__le16 tx_info[2] = {
					cpu_to_le16(skb->len),
					cpu_to_le16(ETH_HLEN),
				};
				int ret = winc_hif_send(w, M2M_REQ_GROUP_WIFI,
							M2M_WIFI_REQ_SEND_ETH_PKT | M2M_REQ_DATA_PKT,
							tx_info, sizeof(tx_info),
							skb->data, skb->len,
							M2M_ETH_DATA_OFFSET);
				if (!ret) {
					w->ndev->stats.tx_packets++;
					w->ndev->stats.tx_bytes += skb->len;
				} else {
					w->ndev->stats.tx_errors++;
				}
			} else {
				w->ndev->stats.tx_dropped++;
			}
			dev_kfree_skb_any(skb);
			did_work = true;
		}

		/* Poll RX if IRQN (PTF0 active-low) is asserted, after TX, or every ~25ms */
		irqn_low = !(readl_relaxed(w->rgpio1 + PTF_OFF + GPIO_PDIR) & BIT(0));
		if (irqn_low || did_work || ++idle_ticks >= 8u) {
			idle_ticks = 0;
			if (winc_poll_rx(w))
				did_work = true;
		}

		mutex_unlock(&w->bus_lock);

		if (!did_work)
			usleep_range(2000, 4000);
	}
	return 0;
}

/* ---------------- Linux net_device ops ---------------- */
static int winc_net_open(struct net_device *ndev)
{
	struct exword_winc *w = netdev_priv(ndev);

	if (w->connected)
		netif_carrier_on(ndev);
	else
		netif_carrier_off(ndev);
	netif_start_queue(ndev);
	return 0;
}

static int winc_net_stop(struct net_device *ndev)
{
	netif_stop_queue(ndev);
	return 0;
}

static netdev_tx_t winc_net_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct exword_winc *w = netdev_priv(ndev);

	if (!w->connected) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (skb_queue_len(&w->tx_queue) >= 32) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	skb_queue_tail(&w->tx_queue, skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops winc_netdev_ops = {
	.ndo_open       = winc_net_open,
	.ndo_stop       = winc_net_stop,
	.ndo_start_xmit = winc_net_xmit,
};

/* ---------------- Sysfs control attributes on /sys/class/net/wlan0/ ---------------- */
static ssize_t winc_scan_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct exword_winc *w = netdev_priv(to_net_dev(dev));
	int len = 0;
	unsigned int i;

	mutex_lock(&w->scan_lock);
	if (w->scan_in_progress)
		len += sysfs_emit_at(buf, len, "# scanning...\n");
	for (i = 0; i < w->scan_total && i < WINC_MAX_SCAN_AP; i++) {
		const struct winc_scan_entry *e = &w->scan_list[i];
		const char *sec = (e->auth == 1) ? "OPEN" :
				  (e->auth == 2) ? "WPA2" :
				  (e->auth == 3) ? "WEP " : "OTH ";
		if (!e->valid)
			continue;
		len += sysfs_emit_at(buf, len, "%2u  ch=%2u  rssi=%4d  %s  %pM  %s\n",
				     i, e->ch, e->rssi, sec, e->bssid, e->ssid);
	}
	mutex_unlock(&w->scan_lock);
	return len;
}

static ssize_t winc_scan_store(struct device *dev, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct exword_winc *w = netdev_priv(to_net_dev(dev));

	mutex_lock(&w->scan_lock);
	memset(w->scan_list, 0, sizeof(w->scan_list));
	w->scan_total = 0;
	w->scan_next_idx = 0;
	w->scan_in_progress = true;
	mutex_unlock(&w->scan_lock);

	mutex_lock(&w->bus_lock);
	w->pending_scan = true;
	mutex_unlock(&w->bus_lock);
	return count;
}
static DEVICE_ATTR_RW(winc_scan);

static ssize_t winc_connect_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct exword_winc *w = netdev_priv(to_net_dev(dev));
	char tmp[128];
	char *sp, *nl;

	strscpy(tmp, buf, min(sizeof(tmp), count + 1));
	nl = strpbrk(tmp, "\r\n");
	if (nl)
		*nl = '\0';

	mutex_lock(&w->bus_lock);
	if (tmp[0] == '\0' || strcmp(tmp, "disconnect") == 0) {
		w->pending_disconnect = true;
		w->have_creds = false;
	} else {
		sp = strchr(tmp, ' ');
		if (sp) {
			*sp++ = '\0';
			strscpy(w->req_ssid, tmp, sizeof(w->req_ssid));
			strscpy(w->req_pass, sp, sizeof(w->req_pass));
		} else {
			strscpy(w->req_ssid, tmp, sizeof(w->req_ssid));
			w->req_pass[0] = '\0';
		}
		w->pending_connect = true;
		strscpy(w->saved_ssid, w->req_ssid, sizeof(w->saved_ssid));
		strscpy(w->saved_pass, w->req_pass, sizeof(w->saved_pass));
		w->have_creds = true;
	}
	mutex_unlock(&w->bus_lock);
	return count;
}
static DEVICE_ATTR_WO(winc_connect);

static ssize_t winc_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct exword_winc *w = netdev_priv(to_net_dev(dev));

	return sysfs_emit(buf, "ready=%d chip_id=0x%08x mac=%pM link=%s\n",
			  w->hw_ready, w->chip_id, w->mac_addr,
			  w->connected ? "UP" : "DOWN");
}
static DEVICE_ATTR_RO(winc_status);

static struct attribute *winc_attrs[] = {
	&dev_attr_winc_scan.attr,
	&dev_attr_winc_connect.attr,
	&dev_attr_winc_status.attr,
	NULL,
};

static const struct attribute_group winc_attr_group = {
	.attrs = winc_attrs,
};

/* ---------------- Hardware power-on & probe ---------------- */
static int winc_hw_power_on(struct exword_winc *w)
{
	int ret;

	/* 1. Configure IOMUXC1 pins for LPSPI2 (PTF8/9/10) + CS(PTF5) + RESET(PTF6) + IRQN(PTF0) */
	writel_relaxed(0x00010103u, w->iomuxc1 + 0x180u); /* PTF0: ALT1 GPIO input + pull-up */
	writel_relaxed(0x00000100u, w->iomuxc1 + 0x194u); /* PTF5: ALT1 GPIO CS */
	writel_relaxed(0x00000100u, w->iomuxc1 + 0x198u); /* PTF6: ALT1 GPIO RESET/EN */
	writel_relaxed(0x00000300u, w->iomuxc1 + 0x1A0u); /* PTF8: ALT3 LPSPI2_SIN */
	writel_relaxed(0x00000300u, w->iomuxc1 + 0x1A4u); /* PTF9: ALT3 LPSPI2_SOUT */
	writel_relaxed(0x00000300u, w->iomuxc1 + 0x1A8u); /* PTF10: ALT3 LPSPI2_SCK */
	writel_relaxed(3u, w->iomuxc1 + 0x2B0u);          /* SELECT_INPUT LPSPI2_SIN = PTF8 */
	writel_relaxed(3u, w->iomuxc1 + 0x2B4u);          /* SELECT_INPUT LPSPI2_SOUT = PTF9 */
	writel_relaxed(3u, w->iomuxc1 + 0x2ACu);          /* SELECT_INPUT LPSPI2_SCK = PTF10 */

	/* PTF5=HIGH (CS idle), PTF6=LOW (reset), PTF0=input */
	writel_relaxed(BIT(5), w->rgpio1 + PTF_OFF + GPIO_PSOR);
	writel_relaxed(BIT(6), w->rgpio1 + PTF_OFF + GPIO_PCOR);
	writel_relaxed((readl_relaxed(w->rgpio1 + PTF_OFF + GPIO_PDDR) & ~BIT(0)) |
		       BIT(5) | BIT(6),
		       w->rgpio1 + PTF_OFF + GPIO_PDDR);

	/* PTA0=LOW initially */
	writel_relaxed(BIT(0), w->rgpio0 + GPIO_PCOR);
	writel_relaxed(readl_relaxed(w->rgpio0 + GPIO_PDDR) | BIT(0),
		       w->rgpio0 + GPIO_PDDR);
	dsb();
	msleep(20);

	/* 2. Enable 3.3V Wi-Fi power rail on PMIC (slave 0x4B, reg 0x1B = 0xEA) */
	ret = lpi2c3_write_reg(w, 0x4Bu, 0x1Bu, 0xEAu);
	if (ret)
		dev_warn(w->dev, "PMIC LPI2C3 write 0x1B=0xEA returned %d (continuing)\n", ret);
	msleep(50);

	/* 3. Exact Casio power-on sequence (0x601c935c..0x601c9398): PTF6 HIGH -> 100ms -> PTA0 HIGH -> 10ms */
	writel_relaxed(BIT(6), w->rgpio1 + PTF_OFF + GPIO_PSOR);
	dsb();
	msleep(100);

	writel_relaxed(BIT(0), w->rgpio0 + GPIO_PSOR);
	dsb();
	msleep(20);

	/* 4. Initialize LPSPI2 */
	lpspi2_init(w);
	return 0;
}

/* Exact stock power-down (0x601c94c4 / 0x601d31bc) */
static void winc_hw_power_off(struct exword_winc *w)
{
	int tries;

	writel_relaxed(BIT(0), w->rgpio0 + GPIO_PCOR);		/* PTA0 LOW */
	for (tries = 1000; tries > 0; tries--) {
		if (!(readl_relaxed(w->rgpio0 + GPIO_PDIR) & BIT(0)))
			break;
		udelay(10);
	}
	msleep(50);
	writel_relaxed(BIT(6), w->rgpio1 + PTF_OFF + GPIO_PCOR);	/* PTF6 LOW */
	dsb();
	msleep(50);
	if (lpi2c3_write_reg(w, 0x4Bu, 0x1Bu, 0xEEu))		/* 3.3 V Wi-Fi rail off */
		dev_warn(w->dev, "PMIC LPI2C3 write 0x1B=0xEE failed\n");
	msleep(50);
}

static int winc_reinit_locked(struct exword_winc *w)
{
	int ret;

	winc_hw_power_on(w);
	ret = winc_spi_protocol_init(w);
	if (!ret)
		ret = winc_boot_ethernet_mode(w);
	if (ret) {
		winc_hw_power_off(w);
		return ret;
	}

	w->need_reinit = false;
	w->hw_ready = true;
	if (w->have_creds) {
		strscpy(w->req_ssid, w->saved_ssid, sizeof(w->req_ssid));
		strscpy(w->req_pass, w->saved_pass, sizeof(w->req_pass));
		w->pending_connect = true;
	}
	netif_device_attach(w->ndev);
	dev_info(w->dev, "WINC1500 powered up again after resume%s\n",
		 w->have_creds ? ", re-joining saved network" : "");
	return 0;
}

static int exword_winc_suspend(struct device *dev)
{
	struct net_device *ndev = dev_get_drvdata(dev);
	struct exword_winc *w;

	if (!ndev)
		return 0;
	w = netdev_priv(ndev);

	netif_device_detach(ndev);
	netif_carrier_off(ndev);
	skb_queue_purge(&w->tx_queue);

	mutex_lock(&w->bus_lock);
	w->suspended = true;
	w->connected = false;
	w->pending_scan = false;
	w->pending_connect = false;
	w->pending_disconnect = false;
	if (w->hw_ready || w->need_reinit) {
		w->hw_ready = false;
		winc_hw_power_off(w);
	}
	mutex_unlock(&w->bus_lock);

	mutex_lock(&w->scan_lock);
	w->scan_in_progress = false;
	mutex_unlock(&w->scan_lock);

	dev_info(dev, "WINC1500 powered off for suspend\n");
	return 0;
}

static int exword_winc_resume(struct device *dev)
{
	struct net_device *ndev = dev_get_drvdata(dev);
	struct exword_winc *w;

	if (!ndev)
		return 0;
	w = netdev_priv(ndev);

	/* Firmware boot takes ~0.3 s: let the (thawed) worker do it, keep resume fast */
	mutex_lock(&w->bus_lock);
	w->suspended = false;
	w->need_reinit = true;
	mutex_unlock(&w->bus_lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(exword_winc_pm_ops,
				exword_winc_suspend, exword_winc_resume);

static int exword_winc_probe(struct platform_device *pdev)
{
	struct net_device *ndev;
	struct exword_winc *w;
	int ret;

	ndev = alloc_etherdev(sizeof(*w));
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, &pdev->dev);
	strscpy(ndev->name, "wlan%d", IFNAMSIZ);
	ndev->netdev_ops = &winc_netdev_ops;
	ndev->sysfs_groups[0] = &winc_attr_group;

	w = netdev_priv(ndev);
	w->dev = &pdev->dev;
	w->ndev = ndev;
	mutex_init(&w->bus_lock);
	mutex_init(&w->scan_lock);
	skb_queue_head_init(&w->tx_queue);

	w->pcc0    = devm_ioremap(&pdev->dev, PCC0_PA, SZ_4K);
	w->lpi2c3  = devm_ioremap(&pdev->dev, LPI2C3_PA, SZ_4K);
	w->rgpio0  = devm_ioremap(&pdev->dev, RGPIO0_PA, SZ_4K);
	w->pcc2    = devm_ioremap(&pdev->dev, PCC2_PA, SZ_4K);
	w->scg1    = devm_ioremap(&pdev->dev, SCG1_PA, SZ_4K);
	w->lpspi2  = devm_ioremap(&pdev->dev, LPSPI2_PA, SZ_4K);
	w->iomuxc1 = devm_ioremap(&pdev->dev, IOMUXC1_PA, SZ_4K);
	w->rgpio1  = devm_ioremap(&pdev->dev, RGPIO1_PA, SZ_4K);
	if (!w->pcc0 || !w->lpi2c3 || !w->rgpio0 || !w->pcc2 || !w->scg1 ||
	    !w->lpspi2 || !w->iomuxc1 || !w->rgpio1) {
		ret = -ENOMEM;
		goto err_free;
	}

	winc_hw_power_on(w);

	ret = winc_spi_protocol_init(w);
	if (ret) {
		dev_err(&pdev->dev, "ATWINC1500 SPI init failed: %d (chip_id=0x%08x)\n",
			ret, w->chip_id);
		goto err_power_off;
	}

	ret = winc_boot_ethernet_mode(w);
	if (ret)
		goto err_power_off;

	eth_hw_addr_set(ndev, w->mac_addr);
	w->hw_ready = true;

	ret = register_netdev(ndev);
	if (ret)
		goto err_power_off;

	netif_carrier_off(ndev);
	platform_set_drvdata(pdev, ndev);

	w->worker = kthread_run(winc_worker_fn, w, "exword-winc1500");
	if (IS_ERR(w->worker)) {
		ret = PTR_ERR(w->worker);
		unregister_netdev(ndev);
		goto err_power_off;
	}

	return 0;

err_power_off:
	w->hw_ready = false;
	winc_hw_power_off(w);
err_free:
	free_netdev(ndev);
	return ret;
}

/* Stop the worker and cut Wi-Fi power unless suspend already did. */
static void winc_stop_and_power_off(struct exword_winc *w)
{
	w->stop_worker = true;
	if (w->worker && !IS_ERR(w->worker)) {
		kthread_stop(w->worker);
		w->worker = NULL;
	}

	mutex_lock(&w->bus_lock);
	if (w->hw_ready || w->need_reinit) {
		w->hw_ready = false;
		w->need_reinit = false;
		winc_hw_power_off(w);
	}
	w->suspended = true;
	mutex_unlock(&w->bus_lock);
}

static void exword_winc_remove(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);
	struct exword_winc *w = netdev_priv(ndev);

	unregister_netdev(ndev);
	winc_stop_and_power_off(w);
	skb_queue_purge(&w->tx_queue);
	free_netdev(ndev);
}

static void exword_winc_shutdown(struct platform_device *pdev)
{
	struct net_device *ndev = platform_get_drvdata(pdev);

	if (ndev)
		winc_stop_and_power_off(netdev_priv(ndev));
}

static const struct of_device_id exword_winc_of_match[] = {
	{ .compatible = "casio,exword-winc1500" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, exword_winc_of_match);

static struct platform_driver exword_winc_driver = {
	.probe  = exword_winc_probe,
	.remove = exword_winc_remove,
	.shutdown = exword_winc_shutdown,
	.driver = {
		.name           = "exword-winc1500",
		.of_match_table = exword_winc_of_match,
		.pm             = pm_sleep_ptr(&exword_winc_pm_ops),
	},
};
module_platform_driver(exword_winc_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CASIO EX-word DY890 ATWINC1500 SPI Wi-Fi Driver (Ethernet Bypass Mode)");
