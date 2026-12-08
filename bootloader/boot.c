/*
 * boot.c - EX-word DY890 (i.MX 7ULP A7) permanent Linux Bootloader (EXUPDATE.bin).
 *
 * Linked at 0x63700080 (entry = 0x63700080).
 * Flow:
 *   1. Power on & initialize 864x480 FlexBus MIPI-DBI LCD (leaves it ON for Linux!).
 *   2. Power on SD card slot (PTD6=HIGH, PTD1/2/7..10=ALT8, PCC2_USDHC0=ON).
 *   3. Initialize SD/SDHC card via polling uSDHC0 (0x40370000) (zero IRQ, zero DMA).
 *   4. Mount FAT32/FAT16 root directory and load:
 *        - ZIMAGE     -> 0x61000000 (max 16 MiB, must end below live L1 table 0x62200000)
 *        - EXWORD.DTB -> 0x63000000 (max 2 MiB)
 *   5. Program CNTFRQ (Secure mode), clean+invalidate all D-cache levels (L1+L2),
 *      invalidate I-cache, switch to SVC mode with IRQ/FIQ disabled, disable MMU/caches,
 *      and jump to zImage(r0=0, r1=0xFFFFFFFF, r2=0x63000000).
 */
#include <stdint.h>

/* ---- Load addresses (inside verified 128 MiB DRAM 0x60000000..0x67FFFFFF) ---- */
#define ZIMAGE_ADDR     0x61000000u
#define DTB_ADDR        0x63000000u
#define BOOT_STACK_TOP  0x63780000u  /* dedicated bootloader stack (grows down) */
/* The stock RTOS MMU/L1 table (TTBR0=0x62200000, 16 KiB, see docs/HARDWARE.md) is
 * still live while we load from SD, and the RTOS data area follows it (0x622xxxxx).
 * The zImage window must therefore end below it (issue #162). Real zImage is ~4.4 MiB. */
#define L1_TABLE_ADDR   0x62200000u
#define ZIMAGE_MAX_SZ   (16u * 1024u * 1024u)   /* 0x61000000..0x61FFFFFF */
#define DTB_MAX_SZ      (2u * 1024u * 1024u)
_Static_assert(ZIMAGE_ADDR + ZIMAGE_MAX_SZ <= L1_TABLE_ADDR, "zImage window overlaps live L1 table");
_Static_assert(ZIMAGE_ADDR + ZIMAGE_MAX_SZ <= DTB_ADDR, "zImage window overlaps DTB window");
_Static_assert(DTB_ADDR + DTB_MAX_SZ <= 0x63700000u, "DTB window overlaps bootloader image");
#define ARCH_TIMER_FREQ 1000000u   /* i.MX 7ULP SYSCTR / Arch Timer (verified from DUMP.jpg) */

/* ---- LCD / GPIO / ROM helpers ---- */
#define RGPIO1_PSOR   (*(volatile uint32_t *)0x400F0004u)
#define RGPIO1_PCOR   (*(volatile uint32_t *)0x400F0008u)
#define RGPIO2_PSOR   (*(volatile uint32_t *)0x400F0044u) /* PTD */
#define RGPIO2_PCOR   (*(volatile uint32_t *)0x400F0048u)
#define RGPIO4_PSOR   (*(volatile uint32_t *)0x400F00C4u)
#define RGPIO4_PCOR   (*(volatile uint32_t *)0x400F00C8u)
#define RGPIO_BL2_SET (*(volatile uint32_t *)0x4100F044u)
#define LCD_PORT16    (*(volatile uint16_t *)0xB0000000u)
#define LCD_PORT32    (*(volatile uint32_t *)0xB0000000u)

#define PCC2_USDHC0   (*(volatile uint32_t *)0x403F00DCu)

/* uSDHC0 registers (0x40370000) */
#define SD_BASE       0x40370000u
#define SD_BLK_ATT    (*(volatile uint32_t *)(SD_BASE + 0x04u))
#define SD_CMD_ARG    (*(volatile uint32_t *)(SD_BASE + 0x08u))
#define SD_CMD_XFR    (*(volatile uint32_t *)(SD_BASE + 0x0Cu))
#define SD_RSP0       (*(volatile uint32_t *)(SD_BASE + 0x10u))
#define SD_DATA_PORT  (*(volatile uint32_t *)(SD_BASE + 0x20u))
#define SD_PRES_STATE (*(volatile uint32_t *)(SD_BASE + 0x24u))
#define SD_PROT_CTRL  (*(volatile uint32_t *)(SD_BASE + 0x28u))
#define SD_SYS_CTRL   (*(volatile uint32_t *)(SD_BASE + 0x2Cu))
#define SD_INT_STAT   (*(volatile uint32_t *)(SD_BASE + 0x30u))
#define SD_INT_STATEN (*(volatile uint32_t *)(SD_BASE + 0x34u))
#define SD_INT_SIGEN  (*(volatile uint32_t *)(SD_BASE + 0x38u))
#define SD_WTMK_LVL   (*(volatile uint32_t *)(SD_BASE + 0x44u))
#define SD_MIX_CTRL   (*(volatile uint32_t *)(SD_BASE + 0x48u))
#define SD_VEND_SPEC  (*(volatile uint32_t *)(SD_BASE + 0xC0u))

typedef void (*fn_delay_t)(uint32_t units);
typedef void (*fn_lcd_init_t)(const void *tbl);
typedef void (*fn_set_win_t)(uint32_t x0, uint32_t w, uint32_t y0, uint32_t h);

#define rom_delay     ((fn_delay_t)0x60001F18u)
#define rom_lcd_init  ((fn_lcd_init_t)0x60015238u)
#define rom_set_win   ((fn_set_win_t)0x6001537Cu)
#define LCD_INIT_TBL  ((const void *)0x6015F48Cu)

#define LCD_W 864u
#define LCD_H 480u

static inline void dmb(void) { __asm__ volatile("dmb sy" ::: "memory"); }
static inline void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }

void boot_main(void);

__attribute__((section(".text.entry"), naked))
void _start(void) {
    /* Switch off the stock RTOS stack (it may live inside the 0x61000000..
     * zImage/DTB load range) onto a dedicated stack just above this image
     * (image @ 0x63700080, ~tens of KiB; stack grows down from 0x63780000,
     * clear of zImage 0x61000000+24MiB and DTB 0x63000000+2MiB). */
    __asm__ volatile(
        "ldr sp, =%c0\n"
        "b boot_main\n"
        :: "i"(BOOT_STACK_TOP));
}

/* ---- Minimal LCD Console (2x font: 54 cols x 30 rows) ---- */
static void lcd_cmd(uint8_t c) {
    RGPIO1_PCOR = 0x00010000u; dmb();
    LCD_PORT16 = c;            dmb();
    RGPIO1_PSOR = 0x00010000u; dmb();
}
static void lcd_data(uint8_t d) { LCD_PORT16 = d; dmb(); }

static void lcd_power_on(void) {
    for (int i = 0; i < 10; i++) {
        RGPIO4_PSOR = 0x00040000u; dsb(); rom_delay(2);
        RGPIO4_PCOR = 0x00040000u; dsb(); rom_delay(2);
    }
    RGPIO4_PSOR = 0x00040000u; dsb();
    RGPIO1_PCOR = 0x00080000u; dsb(); rom_delay(10);
    RGPIO1_PSOR = 0x00080000u; dsb();
    for (int i = 0; i < 67; i++) rom_delay(10);

    rom_lcd_init(LCD_INIT_TBL); /* MADCTL=0x60 (landscape 864x480) */
    lcd_cmd(0x38);
    lcd_cmd(0x51); lcd_data(0xC6);
    RGPIO4_PCOR   = 0x00000010u; dsb();
    RGPIO_BL2_SET = 0x00000800u; dsb();
    lcd_cmd(0x29);
}

static void lcd_clear(uint16_t color) {
    uint32_t pair = ((uint32_t)color << 16) | color;
    rom_set_win(0, LCD_W, 0, LCD_H);
    for (uint32_t i = 0; i < (LCD_W * LCD_H) / 2u; i++) LCD_PORT32 = pair;
}

static const uint8_t font8x8[64][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x18,0x18,0x18,0x18,0x18,0x00,0x18,0x00},
    {0x66,0x66,0x24,0x00,0x00,0x00,0x00,0x00},
    {0x6C,0x6C,0xFE,0x6C,0xFE,0x6C,0x6C,0x00},
    {0x18,0x3E,0x60,0x3C,0x06,0x7C,0x18,0x00},
    {0x62,0x64,0x08,0x10,0x26,0x46,0x00,0x00},
    {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00},
    {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00},
    {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00},
    {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00},
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00},
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30},
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00},
    {0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x00},
    {0x3C,0x66,0x6E,0x76,0x66,0x66,0x3C,0x00},
    {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00},
    {0x3C,0x66,0x06,0x1C,0x30,0x60,0x7E,0x00},
    {0x3C,0x66,0x06,0x1C,0x06,0x66,0x3C,0x00},
    {0x0C,0x1C,0x3C,0x6C,0x7E,0x0C,0x0C,0x00},
    {0x7E,0x60,0x7C,0x06,0x06,0x66,0x3C,0x00},
    {0x3C,0x60,0x7C,0x66,0x66,0x66,0x3C,0x00},
    {0x7E,0x06,0x0C,0x18,0x30,0x30,0x30,0x00},
    {0x3C,0x66,0x66,0x3C,0x66,0x66,0x3C,0x00},
    {0x3C,0x66,0x66,0x3E,0x06,0x0C,0x38,0x00},
    {0x00,0x18,0x18,0x00,0x18,0x18,0x00,0x00},
    {0x00,0x18,0x18,0x00,0x18,0x18,0x30,0x00},
    {0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x00},
    {0x00,0x00,0x7E,0x00,0x7E,0x00,0x00,0x00},
    {0x30,0x18,0x0C,0x06,0x0C,0x18,0x30,0x00},
    {0x3C,0x66,0x0C,0x18,0x18,0x00,0x18,0x00},
    {0x3C,0x66,0x6E,0x6A,0x6E,0x60,0x3C,0x00},
    {0x18,0x3C,0x66,0x66,0x7E,0x66,0x66,0x00},
    {0x7C,0x66,0x66,0x7C,0x66,0x66,0x7C,0x00},
    {0x3C,0x66,0x60,0x60,0x60,0x66,0x3C,0x00},
    {0x78,0x6C,0x66,0x66,0x66,0x6C,0x78,0x00},
    {0x7E,0x60,0x60,0x78,0x60,0x60,0x7E,0x00},
    {0x7E,0x60,0x60,0x78,0x60,0x60,0x60,0x00},
    {0x3C,0x66,0x60,0x6E,0x66,0x66,0x3E,0x00},
    {0x66,0x66,0x66,0x7E,0x66,0x66,0x66,0x00},
    {0x3C,0x18,0x18,0x18,0x18,0x18,0x3C,0x00},
    {0x1E,0x0C,0x0C,0x0C,0x6C,0x6C,0x38,0x00},
    {0x66,0x6C,0x78,0x70,0x78,0x6C,0x66,0x00},
    {0x60,0x60,0x60,0x60,0x60,0x60,0x7E,0x00},
    {0x63,0x77,0x7F,0x6B,0x63,0x63,0x63,0x00},
    {0x66,0x76,0x7E,0x7E,0x6E,0x66,0x66,0x00},
    {0x3C,0x66,0x66,0x66,0x66,0x66,0x3C,0x00},
    {0x7C,0x66,0x66,0x7C,0x60,0x60,0x60,0x00},
    {0x3C,0x66,0x66,0x66,0x6A,0x6C,0x36,0x00},
    {0x7C,0x66,0x66,0x7C,0x6C,0x66,0x66,0x00},
    {0x3C,0x66,0x60,0x3C,0x06,0x66,0x3C,0x00},
    {0x7E,0x18,0x18,0x18,0x18,0x18,0x18,0x00},
    {0x66,0x66,0x66,0x66,0x66,0x66,0x3C,0x00},
    {0x66,0x66,0x66,0x66,0x66,0x3C,0x18,0x00},
    {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00},
    {0x66,0x66,0x3C,0x18,0x3C,0x66,0x66,0x00},
    {0x66,0x66,0x66,0x3C,0x18,0x18,0x18,0x00},
    {0x7E,0x06,0x0C,0x18,0x30,0x60,0x7E,0x00},
    {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00},
    {0x80,0x40,0x20,0x10,0x08,0x04,0x02,0x00},
    {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00},
    {0x18,0x3C,0x66,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x7E,0x00},
};

static uint32_t con_x = 0, con_y = 0;
static uint16_t con_fg = 0xFFFFu;

static void draw_glyph(uint32_t col, uint32_t row, char ch, uint16_t fg) {
    if (col >= 54 || row >= 30) return;
    if (ch >= 'a' && ch <= 'z') ch -= 32;
    if (ch < 0x20 || ch > 0x5F) ch = '?';
    const uint8_t *g = font8x8[(uint8_t)ch - 0x20];
    rom_set_win(col * 16u, 16u, row * 16u, 16u);
    uint32_t fg2 = ((uint32_t)fg << 16) | fg;
    for (int y = 0; y < 8; y++) {
        uint8_t bits = g[y];
        for (int dup = 0; dup < 2; dup++) {
            for (int x = 0; x < 8; x++)
                LCD_PORT32 = (bits & (0x80u >> x)) ? fg2 : 0u;
        }
    }
}

static void putc_lcd(char c) {
    if (c == '\n') { con_x = 0; if (++con_y >= 30) con_y = 0; return; }
    draw_glyph(con_x, con_y, c, con_fg);
    if (++con_x >= 54) { con_x = 0; if (++con_y >= 30) con_y = 0; }
}
static void puts_lcd(const char *s) { while (*s) putc_lcd(*s++); }
static void puthex(uint32_t v, int d) {
    static const char hx[] = "0123456789ABCDEF";
    for (int i = d - 1; i >= 0; i--) putc_lcd(hx[(v >> (i * 4)) & 0xFu]);
}
static void fail(const char *msg, uint32_t code) {
    con_fg = 0xF800u;
    puts_lcd("ERR: "); puts_lcd(msg); puts_lcd(" "); puthex(code, 8); putc_lcd('\n');
    for (;;) { __asm__ volatile("wfi"); }
}

/* ---- Polling uSDHC0 (0x40370000) SD / SDHC Driver ---- */
static uint32_t sd_is_sdhc = 0;
static uint32_t sd_rca = 0;

static void sd_set_clk(uint32_t sdclkfs, uint32_t dvs) {
    /* Wait for SDSTB */
    while (!(SD_PRES_STATE & 0x8u)) {}
    uint32_t sc = SD_SYS_CTRL;
    sc &= ~0x0000FFF0u;
    sc |= ((sdclkfs & 0xFFu) << 8) | ((dvs & 0xFu) << 4) | (0xEu << 16);
    SD_SYS_CTRL = sc;
    while (!(SD_PRES_STATE & 0x8u)) {}
}

static int sd_cmd(uint32_t idx, uint32_t arg, uint32_t rsptyp, uint32_t *rsp0) {
    /* Wait CIHB / CDIHB clear */
    uint32_t t = 2000000u;
    while ((SD_PRES_STATE & 3u) && --t) {}
    if (!t) return -1;

    SD_INT_STAT = 0xFFFFFFFFu;
    SD_MIX_CTRL = 0;
    SD_CMD_ARG  = arg;

    uint32_t xfr = (idx << 24) | (rsptyp << 16);
    if (rsptyp == 2 || rsptyp == 3) {
        if (idx != 41) xfr |= (1u << 19) | (1u << 20); /* CCCEN + CICEN (not for R3) */
    } else if (rsptyp == 1) {
        xfr |= (1u << 19); /* R2: CRC check only */
    }
    SD_CMD_XFR = xfr;

    t = 2000000u;
    while (--t) {
        uint32_t st = SD_INT_STAT;
        if (st & 0x007F0000u) {
            SD_INT_STAT = st;
            SD_SYS_CTRL |= (1u << 25); /* RSTC */
            while (SD_SYS_CTRL & (1u << 25)) {}
            return -(int)(st >> 16);
        }
        if (st & 1u) { /* CC */
            SD_INT_STAT = 1u;
            if (rsp0) *rsp0 = SD_RSP0;
            return 0;
        }
    }
    return -2;
}

static int sd_read_blocks(uint32_t lba, uint32_t count, uint8_t *dst) {
    while (count > 0) {
        uint32_t n = (count > 64u) ? 64u : count; /* chunks of up to 32 KiB */
        uint32_t t = 2000000u;
        while ((SD_PRES_STATE & 3u) && --t) {}
        if (!t) return -10;

        SD_INT_STAT = 0xFFFFFFFFu;
        SD_BLK_ATT  = (n << 16) | 512u;
        SD_WTMK_LVL = 0x00800080u;
        SD_CMD_ARG  = sd_is_sdhc ? lba : (lba << 9);

        uint32_t mix = (1u << 4); /* DTDSEL = read */
        uint32_t cmd = 17u;
        if (n > 1u) {
            cmd = 18u;
            mix |= (1u << 1) | (1u << 2) | (1u << 5); /* BCEN | AC12EN | MSBSEL */
        }
        SD_MIX_CTRL = mix;
        SD_CMD_XFR  = (cmd << 24) | (1u << 21) | (1u << 20) | (1u << 19) | (2u << 16);

        /* Wait CC */
        t = 2000000u;
        while (--t) {
            uint32_t st = SD_INT_STAT;
            if (st & 0x007F0000u) { SD_INT_STAT = st; return -(int)(st >> 16); }
            if (st & 1u) { SD_INT_STAT = 1u; break; }
        }
        if (!t) return -11;

        /* Poll FIFO for n * 128 words */
        uint32_t *wptr = (uint32_t *)dst;
        for (uint32_t b = 0; b < n; b++) {
            t = 4000000u;
            while (--t) {
                uint32_t st = SD_INT_STAT;
                if (st & 0x007F0000u) { SD_INT_STAT = st; return -(int)(st >> 16); }
                if ((st & (1u << 5)) || (SD_PRES_STATE & (1u << 11))) break; /* BRR / BREN */
            }
            if (!t) return -12;
            SD_INT_STAT = (1u << 5);
            for (int w = 0; w < 128; w++) *wptr++ = SD_DATA_PORT;
        }

        /* Wait TC */
        t = 2000000u;
        while (--t) {
            uint32_t st = SD_INT_STAT;
            if (st & 0x007F0000u) { SD_INT_STAT = st; return -(int)(st >> 16); }
            if (st & 2u) { SD_INT_STAT = 2u; break; }
        }
        if (!t) return -13;

        lba   += n;
        count -= n;
        dst   += n * 512u;
    }
    return 0;
}

static void sd_hw_init(void) {
    /* 1. Pinmux PTD1,2,7..10 -> ALT8 (stock 0x60035c8c sequence) */
    static const uint32_t sd_pads[6] = {
        0x40AC0084u, 0x40AC0088u, 0x40AC009Cu, 0x40AC00A0u, 0x40AC00A4u, 0x40AC00A8u
    };
    for (int i = 0; i < 6; i++) {
        volatile uint32_t *p = (volatile uint32_t *)sd_pads[i];
        *p = (*p & ~0x00000F02u) | 0x00000800u;
    }
    dsb();

    /* 2. Power ON SD slot: PTD6 HIGH */
    RGPIO2_PSOR = 0x00000040u; dsb();
    for (int i = 0; i < 10; i++) rom_delay(5);

    /* 3. Enable PCC2_USDHC0 (PCS=4, PCD=0, FRAC=0, CGC=1 — stock 0x60035bb0) */
    PCC2_USDHC0 &= ~0x40000000u;
    while (PCC2_USDHC0 & 0x40000000u) {}
    PCC2_USDHC0 = (PCC2_USDHC0 & ~0x0700000Fu) | 0x04000000u;
    PCC2_USDHC0 |= 0x40000000u;
    while (!(PCC2_USDHC0 & 0x40000000u)) {}
    while (!(SD_PRES_STATE & 0x8u)) {}

    /* 4. Reset uSDHC0 */
    SD_SYS_CTRL |= (1u << 24); /* RSTA */
    while (SD_SYS_CTRL & (1u << 24)) {}

    SD_VEND_SPEC |= (1u << 8);   /* FRC_SDCLK_ON */
    SD_PROT_CTRL  = 0x00000020u; /* 1-bit, Little-Endian */
    SD_INT_STATEN = 0xFFFFFFFFu;
    SD_INT_SIGEN  = 0x00000000u;
    SD_WTMK_LVL   = 0x00800080u;

    /* ~300-400 kHz init clock (SDCLKFS=0x80, DVS=3) */
    sd_set_clk(0x80u, 3u);

    /* 80 init clocks */
    SD_SYS_CTRL |= (1u << 27);
    while (SD_SYS_CTRL & (1u << 27)) {}

    uint32_t rsp = 0;
    int rc = sd_cmd(0, 0, 0, 0);
    if (rc) fail("CMD0", (uint32_t)-rc);

    /* CMD8: SDv2 voltage check (ignore error on SDv1) */
    int v2 = (sd_cmd(8, 0x000001AAu, 2, &rsp) == 0 && (rsp & 0xFFu) == 0xAAu);

    /* ACMD41 loop */
    uint32_t arg41 = v2 ? 0x40FF8000u : 0x00FF8000u;
    int tries = 500;
    do {
        rc = sd_cmd(55, 0, 2, &rsp);
        if (rc) fail("CMD55", (uint32_t)-rc);
        rc = sd_cmd(41, arg41, 2, &rsp);
        if (rc) fail("ACMD41", (uint32_t)-rc);
        if (rsp & 0x80000000u) break;
        rom_delay(5);
    } while (--tries);
    if (!tries) fail("ACMD41_TO", rsp);
    sd_is_sdhc = (rsp >> 30) & 1u;

    if ((rc = sd_cmd(2, 0, 1, 0)))         fail("CMD2", (uint32_t)-rc);
    if ((rc = sd_cmd(3, 0, 2, &rsp)))      fail("CMD3", (uint32_t)-rc);
    sd_rca = rsp & 0xFFFF0000u;
    if ((rc = sd_cmd(7, sd_rca, 3, &rsp))) fail("CMD7", (uint32_t)-rc);
    if (!sd_is_sdhc) {
        if ((rc = sd_cmd(16, 512u, 2, &rsp))) fail("CMD16", (uint32_t)-rc);
    }

    /* Switch to fast data clock (~12-25 MHz: SDCLKFS=0x04, DVS=1) */
    sd_set_clk(0x04u, 1u);
}

/* ---- Minimal FAT32 / FAT16 Root Directory File Loader ---- */
static uint8_t sec_buf[512] __attribute__((aligned(4)));
static uint8_t fat_buf[512] __attribute__((aligned(4)));
static uint32_t fat_cached_lba = 0xFFFFFFFFu;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

typedef struct {
    uint32_t is_fat32;
    uint32_t spc;
    uint32_t fat_lba;
    uint32_t root_lba;   /* FAT16 only */
    uint32_t root_secs;  /* FAT16 only */
    uint32_t root_clus;  /* FAT32 only */
    uint32_t data_lba;
    uint32_t fat_ents;   /* number of FAT entries (upper bound for cluster numbers) */
} fat_fs_t;

static fat_fs_t fs;

static void fat_mount(void) {
    int rc = sd_read_blocks(0, 1, sec_buf);
    if (rc) fail("RD_MBR", (uint32_t)-rc);
    if (sec_buf[510] != 0x55 || sec_buf[511] != 0xAA) fail("NO_55AA", rd16(sec_buf + 510));

    uint32_t part_lba = 0;
    /* Detect MBR vs VBR: check if BPB bytes/sector == 512 and jmp is EB/E9 */
    uint16_t bps = rd16(sec_buf + 11);
    uint8_t  spc = sec_buf[13];
    int looks_vbr = (bps == 512 && spc != 0 && (spc & (spc - 1)) == 0 &&
                     (sec_buf[0] == 0xEB || sec_buf[0] == 0xE9));
    if (!looks_vbr) {
        part_lba = rd32(sec_buf + 446 + 8);
        if (!part_lba) fail("NO_PART", 0);
        if ((rc = sd_read_blocks(part_lba, 1, sec_buf))) fail("RD_VBR", (uint32_t)-rc);
    }

    bps = rd16(sec_buf + 11);
    fs.spc = sec_buf[13];
    uint32_t rsvd  = rd16(sec_buf + 14);
    uint32_t nfats = sec_buf[16];
    uint32_t nroot = rd16(sec_buf + 17);
    uint32_t fsz16 = rd16(sec_buf + 22);
    uint32_t fsz32 = rd32(sec_buf + 36);
    uint32_t fsz   = fsz16 ? fsz16 : fsz32;
    if (bps != 512 || fs.spc == 0 || fsz == 0) fail("BAD_BPB", bps);

    fs.fat_lba   = part_lba + rsvd;
    fs.root_lba  = fs.fat_lba + nfats * fsz;
    fs.root_secs = ((nroot * 32u) + 511u) / 512u;
    fs.data_lba  = fs.root_lba + fs.root_secs;
    fs.is_fat32  = (fsz16 == 0);
    fs.root_clus = fs.is_fat32 ? rd32(sec_buf + 44) : 0;
    fs.fat_ents  = (fsz * 512u) / (fs.is_fat32 ? 4u : 2u);
    fat_cached_lba = 0xFFFFFFFFu;
}

static uint32_t fat_next_clus(uint32_t clus) {
    uint32_t byte_off = fs.is_fat32 ? (clus * 4u) : (clus * 2u);
    uint32_t lba = fs.fat_lba + (byte_off >> 9);
    uint32_t off = byte_off & 511u;
    if (lba != fat_cached_lba) {
        int rc = sd_read_blocks(lba, 1, fat_buf);
        if (rc) fail("RD_FAT", (uint32_t)-rc);
        fat_cached_lba = lba;
    }
    if (fs.is_fat32) {
        uint32_t v = rd32(fat_buf + off) & 0x0FFFFFFFu;
        return (v >= 0x0FFFFFF8u) ? 0u : v;
    } else {
        uint32_t v = rd16(fat_buf + off);
        return (v >= 0xFFF8u) ? 0u : v;
    }
}

static uint32_t clus_to_lba(uint32_t c) { return fs.data_lba + (c - 2u) * fs.spc; }

static int match83(const uint8_t *ent, const char *name11) {
    for (int i = 0; i < 11; i++) {
        uint8_t a = ent[i];
        if (a >= 'a' && a <= 'z') a -= 32;
        if (a != (uint8_t)name11[i]) return 0;
    }
    return 1;
}

static uint32_t fat_load_file(const char *name11, uint8_t *dst, uint32_t max_sz) {
    uint32_t start_clus = 0, file_sz = 0;
    int found = 0;

    if (fs.is_fat32) {
        uint32_t c = fs.root_clus;
        while (c >= 2u && !found) {
            uint32_t base = clus_to_lba(c);
            for (uint32_t s = 0; s < fs.spc && !found; s++) {
                if (sd_read_blocks(base + s, 1, sec_buf)) fail("RD_DIR", base + s);
                for (uint32_t o = 0; o < 512u; o += 32u) {
                    if (sec_buf[o] == 0x00) { c = 0; break; }
                    if (sec_buf[o] == 0xE5 || (sec_buf[o + 11] & 0x18u)) continue;
                    if (match83(sec_buf + o, name11)) {
                        start_clus = ((uint32_t)rd16(sec_buf + o + 20) << 16) | rd16(sec_buf + o + 26);
                        file_sz    = rd32(sec_buf + o + 28);
                        found = 1; break;
                    }
                }
            }
            if (c) c = fat_next_clus(c);
        }
    } else {
        for (uint32_t s = 0; s < fs.root_secs && !found; s++) {
            if (sd_read_blocks(fs.root_lba + s, 1, sec_buf)) fail("RD_R16", s);
            for (uint32_t o = 0; o < 512u; o += 32u) {
                if (sec_buf[o] == 0x00) { s = fs.root_secs; break; }
                if (sec_buf[o] == 0xE5 || (sec_buf[o + 11] & 0x18u)) continue;
                if (match83(sec_buf + o, name11)) {
                    start_clus = rd16(sec_buf + o + 26);
                    file_sz    = rd32(sec_buf + o + 28);
                    found = 1; break;
                }
            }
        }
    }

    if (!found) return 0;
    if (file_sz > max_sz) fail("TOO_BIG", file_sz);

    /* Read contiguous runs of clusters for maximum speed */
    uint32_t rem = (file_sz + 511u) >> 9; /* sectors remaining */
    uint32_t c = start_clus;
    uint8_t *out = dst;
    while (rem > 0 && c >= 2u) {
        uint32_t run_start = c;
        uint32_t run_clus = 1;
        if (c >= fs.fat_ents) fail("BAD_CLUS", c);
        uint32_t next = fat_next_clus(c);
        while (next == c + 1u && (run_clus * fs.spc) < rem && run_clus < 128u) {
            c = next;
            run_clus++;
            if (c >= fs.fat_ents) fail("BAD_CLUS", c);
            next = fat_next_clus(c);
        }
        uint32_t secs = run_clus * fs.spc;
        if (secs > rem) secs = rem;
        int rc = sd_read_blocks(clus_to_lba(run_start), secs, out);
        if (rc) fail("RD_DATA", (uint32_t)-rc);
        out += secs * 512u;
        rem -= secs;
        c = next;
    }
    /* Chain ended (EOC/free -> next==0) before file_sz bytes were read */
    if (rem != 0) fail("TRUNC_FAT", rem);
    return file_sz;
}

/*
 * Quiesce A7-side state left by the stock RTOS / this bootloader before Linux.
 * Deliberately NOT touched (see PR for rationale):
 *   - eDMA0/DMAMUX0 (0x41008000/0x41020000): shared with the M4 audio path and
 *     programmed by exword_audio; Linux drivers expect M4-owned state intact.
 *   - WDOG0 (M4/A7 reset path used by exword_power) and WDOG1 (0x403D0000):
 *     measured EN=0 (docs/HARDWARE.md); WDOG regs are write-once after unlock.
 *   - SYSCTR (0x410A2000) CNTCR: left as the RTOS configured it (1 MHz).
 */
#define GICD_BASE      0x40021000u
#define GICC_BASE      0x40022000u
#define GICD_CTLR      (*(volatile uint32_t *)(GICD_BASE + 0x000u))
#define GICD_ICENABLER(n) (*(volatile uint32_t *)(GICD_BASE + 0x180u + 4u * (n)))
#define GICD_ICPENDR(n)   (*(volatile uint32_t *)(GICD_BASE + 0x280u + 4u * (n)))
#define GICC_CTLR      (*(volatile uint32_t *)(GICC_BASE + 0x000u))
#define GIC_NREGS      5u   /* GICD_TYPER=0xFC04 -> 160 IRQs */

static void quiesce_peripherals(void) {
    /* Arch timer: mask + disable A7 physical and virtual timers */
    uint32_t zero = 0;
    __asm__ volatile("mcr p15, 0, %0, c14, c2, 1" :: "r"(zero)); /* CNTP_CTL */
    __asm__ volatile("mcr p15, 0, %0, c14, c3, 1" :: "r"(zero)); /* CNTV_CTL */
    __asm__ volatile("isb sy" ::: "memory");

    /* uSDHC0: stop forcing SDCLK, mask all status events and signals, clear status */
    SD_INT_SIGEN  = 0;
    SD_INT_STATEN = 0;
    SD_INT_STAT   = 0xFFFFFFFFu;
    SD_VEND_SPEC &= ~(1u << 8);   /* FRC_SDCLK_ON */
    dsb();

    /* GIC-400: CPU interface + distributor off, disable and clear all pending IRQs */
    GICC_CTLR = 0;
    GICD_CTLR = 0;
    for (uint32_t i = 0; i < GIC_NREGS; i++) {
        GICD_ICENABLER(i) = 0xFFFFFFFFu;
        GICD_ICPENDR(i)   = 0xFFFFFFFFu;
    }
    dsb();
}

/* ---- Clean+Invalidate all ARMv7 D-cache levels, disable MMU/caches, jump to Linux ---- */
__attribute__((noreturn, naked))
static void boot_linux_handover(uint32_t zimage_pa, uint32_t dtb_pa, uint32_t cntfrq) {
    __asm__ volatile(
        "mov r4, r0\n"              /* r4 = zImage PA */
        "mov r5, r1\n"              /* r5 = DTB PA */
        "mov r6, r2\n"              /* r6 = CNTFRQ */

        /* Switch to SVC mode (0x13) with IRQ + FIQ disabled */
        "cpsid if, #0x13\n"

        /* Set CNTFRQ in Secure mode */
        "mcr p15, 0, r6, c14, c0, 0\n"
        "isb sy\n"

        /* Disable D-cache (SCTLR.C) first so nothing (incl. the prefetcher)
         * can re-allocate lines while we clean+invalidate. The asm below
         * uses registers only (no stack/data access). */
        "mrc p15, 0, r0, c1, c0, 0\n"
        "bic r0, r0, #0x00000004\n"    /* C */
        "mcr p15, 0, r0, c1, c0, 0\n"
        "dsb sy\n"
        "isb sy\n"

        /* Clean & invalidate all D-cache levels (ARMv7 ARM standard sequence) */
        "dmb sy\n"
        "mrc p15, 1, r0, c0, c0, 1\n"   /* CLIDR */
        "ands r3, r0, #0x07000000\n"
        "mov r3, r3, lsr #23\n"         /* LoC << 1 */
        "beq 5f\n"
        "mov r10, #0\n"                 /* level << 1 */
        "1:\n"
        "add r2, r10, r10, lsr #1\n"
        "mov r1, r0, lsr r2\n"
        "and r1, r1, #7\n"
        "cmp r1, #2\n"
        "blt 4f\n"
        "mcr p15, 2, r10, c0, c0, 0\n"  /* CSSELR */
        "isb sy\n"
        "mrc p15, 1, r1, c0, c0, 0\n"   /* CCSIDR */
        "and r2, r1, #7\n"
        "add r2, r2, #4\n"              /* line len shift */
        "movw r7, #0x3ff\n"
        "ands r7, r7, r1, lsr #3\n"     /* max way */
        "clz r8, r7\n"                  /* way shift */
        "movw r9, #0x7fff\n"
        "ands r9, r9, r1, lsr #13\n"    /* max set */
        "2:\n"
        "mov r11, r7\n"
        "3:\n"
        "orr r12, r10, r11, lsl r8\n"
        "orr r12, r12, r9, lsl r2\n"
        "mcr p15, 0, r12, c7, c14, 2\n" /* DCCISW */
        "subs r11, r11, #1\n"
        "bge 3b\n"
        "subs r9, r9, #1\n"
        "bge 2b\n"
        "4:\n"
        "add r10, r10, #2\n"
        "cmp r3, r10\n"
        "bgt 1b\n"
        "5:\n"
        "mov r0, #0\n"
        "mcr p15, 2, r0, c0, c0, 0\n"
        "dsb sy\n"
        "isb sy\n"

        /* Disable MMU (bit0), Branch Pred (bit11), I-cache (bit12); C already cleared above */
        "mrc p15, 0, r0, c1, c0, 0\n"
        "bic r0, r0, #0x00000005\n"     /* M | C */
        "bic r0, r0, #0x00001800\n"     /* Z | I */
        "mcr p15, 0, r0, c1, c0, 0\n"
        "dsb sy\n"
        "isb sy\n"

        /* Invalidate I-cache, BTB, TLB */
        "mov r0, #0\n"
        "mcr p15, 0, r0, c7, c5, 0\n"   /* ICIALLU */
        "mcr p15, 0, r0, c7, c5, 6\n"   /* BPIALL */
        "mcr p15, 0, r0, c8, c7, 0\n"   /* TLBIALL */
        "dsb sy\n"
        "isb sy\n"

        /* ARM Linux boot ABI: r0=0, r1=~0 (DT), r2=DTB PA, jump to zImage */
        "mov r0, #0\n"
        "mvn r1, #0\n"
        "mov r2, r5\n"
        "bx r4\n"
    );
}

void boot_main(void) {
    lcd_power_on();
    lcd_clear(0x0000u);

    con_fg = 0x07FFu;
    puts_lcd("=== EX-WORD DY890 LINUX BOOTLOADER ===\n");
    con_fg = 0xFFFFu;

    puts_lcd("1. INIT USDHC0 SD CARD... ");
    sd_hw_init();
    con_fg = 0x07E0u;
    puts_lcd(sd_is_sdhc ? "OK (SDHC)\n" : "OK (SDSC)\n");
    con_fg = 0xFFFFu;

    puts_lcd("2. MOUNT FAT... ");
    fat_mount();
    con_fg = 0x07E0u;
    puts_lcd(fs.is_fat32 ? "OK (FAT32)\n" : "OK (FAT16)\n");
    con_fg = 0xFFFFu;

    puts_lcd("3. LOAD EXWORD.DTB -> 0X63000000... ");
    uint32_t dtb_sz = fat_load_file("EXWORD  DTB", (uint8_t *)DTB_ADDR, DTB_MAX_SZ);
    if (!dtb_sz) fail("NO EXWORD.DTB", 0);
    uint32_t dtb_magic = *(volatile uint32_t *)DTB_ADDR;
    if (dtb_magic != 0xEDFE0DD0u) fail("BAD DTB MAGIC", dtb_magic);
    con_fg = 0x07E0u; puthex(dtb_sz, 6); puts_lcd("B OK\n"); con_fg = 0xFFFFu;

    puts_lcd("4. LOAD ZIMAGE     -> 0X61000000... ");
    uint32_t z_sz = fat_load_file("ZIMAGE     ", (uint8_t *)ZIMAGE_ADDR, ZIMAGE_MAX_SZ);
    if (!z_sz) fail("NO ZIMAGE", 0);
    uint32_t z_magic = *(volatile uint32_t *)(ZIMAGE_ADDR + 0x24u);
    if (z_magic != 0x016F2818u) fail("BAD ZIMAGE MAGIC", z_magic);
    con_fg = 0x07E0u; puthex(z_sz, 6); puts_lcd("B OK\n"); con_fg = 0xFFFFu;

    con_fg = 0xFFE0u;
    puts_lcd("5. JUMPING TO LINUX KERNEL...\n");
    quiesce_peripherals();
    boot_linux_handover(ZIMAGE_ADDR, DTB_ADDR, ARCH_TIMER_FREQ);
}
