/*
 * dumper.c (v2) - EX-word DY890 (i.MX 7ULP A7) bare-metal hardware info dumper.
 *
 * Linked at 0x63700080 (entry = 0x63700080 = vector table +0x00).
 * Probes:
 *   - CBAR (PERIPHBASE) & GIC-400 @ 0xF0001000 / 0xF0002000
 *   - Exact descending-write alias RAM probe across:
 *       CS0 window 0x60..0x6F (256 MiB)
 *       CS1 window 0x80..0x97 (384 MiB)
 *   - uSDHC0 (0x40370000) & uSDHC1 (0x40380000)
 *   - LPUART4/5/6/7 (0x402D/0x402E/0x40A8/0x40A9)
 *   - USB0 (0x40330000), FlexBus candidates (0x40440000 / 0x40A00000)
 *   - SYSCTR candidates (0x410A2000 / 0x40A10000) & rom_delay (0x20002090)
 */
#include <stdint.h>

#define RGPIO1_PSOR   (*(volatile uint32_t *)0x400F0004u)
#define RGPIO1_PCOR   (*(volatile uint32_t *)0x400F0008u)
#define RGPIO4_PSOR   (*(volatile uint32_t *)0x400F00C4u)
#define RGPIO4_PCOR   (*(volatile uint32_t *)0x400F00C8u)
#define RGPIO_BL2_SET (*(volatile uint32_t *)0x4100F044u)
#define LCD_PORT16    (*(volatile uint16_t *)0xB0000000u)
#define LCD_PORT32    (*(volatile uint32_t *)0xB0000000u)

typedef void (*fn_delay_t)(uint32_t ms);
typedef void (*fn_lcd_init_t)(const void *tbl);
typedef void (*fn_set_win_t)(uint32_t x0, uint32_t w, uint32_t y0, uint32_t h);

#define rom_delay_ms  ((fn_delay_t)0x60001F18u)
#define rom_lcd_init  ((fn_lcd_init_t)0x60015238u)
#define rom_set_win   ((fn_set_win_t)0x6001537Cu)
#define LCD_INIT_TBL  ((const void *)0x6015F48Cu)

#define LCD_W 864u
#define LCD_H 480u

static inline void dmb(void) { __asm__ volatile("dmb sy" ::: "memory"); }
static inline void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void isb(void) { __asm__ volatile("isb sy" ::: "memory"); }

volatile uint32_t g_fault = 0;

/* Private stack for UND/ABT handlers: SP_und/SP_abt are banked and are
 * not initialised by the stock RTOS state we are launched from, so the
 * handlers must not rely on them (#30). */
uint32_t g_exc_stack[64] __attribute__((aligned(8)));

void dumper_main(void);

__attribute__((section(".text.entry"), naked))
void _vectors(void) {
    __asm__ volatile(
        "b _start\n"
        "b _und_handler\n"
        "b .\n"
        "b .\n"
        "b _dabt_handler\n"
        "b .\n"
        "b .\n"
        "b .\n"
        "_und_handler:\n"
        "ldr sp, =g_exc_stack+256\n"
        "push {r0, r1}\n"
        "ldr r0, =g_fault\n"
        "mov r1, #1\n"
        "str r1, [r0]\n"
        "pop {r0, r1}\n"
        "movs pc, lr\n"
        "_dabt_handler:\n"
        "ldr sp, =g_exc_stack+256\n"
        "push {r0, r1}\n"
        "ldr r0, =g_fault\n"
        "mov r1, #2\n"
        "str r1, [r0]\n"
        "pop {r0, r1}\n"
        "subs pc, lr, #4\n"
        "_start:\n"
        "b dumper_main\n"
    );
}

static uint32_t safe_read32(uint32_t addr, uint32_t *fault_out) {
    uint32_t val = 0;
    g_fault = 0;
    dsb();
    __asm__ volatile(
        "ldr %0, [%1]\n"
        "dsb sy\n"
        : "=r"(val) : "r"(addr) : "memory"
    );
    if (fault_out) *fault_out = g_fault;
    return val;
}

static uint32_t safe_write32(uint32_t addr, uint32_t val) {
    g_fault = 0;
    dsb();
    __asm__ volatile(
        "str %0, [%1]\n"
        "dsb sy\n"
        :: "r"(val), "r"(addr) : "memory"
    );
    return g_fault;
}

/* Clean+invalidate the D-cache line holding VA (DCCIMVAC) so that
 * accesses through our Strongly-Ordered scratch mapping cannot collide
 * with dirty/stale cacheable lines of the same PA left by the RTOS. */
static void dcache_flush_va(uint32_t va) {
    dsb();
    __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(va & ~31u) : "memory");
    dsb();
}

static void lcd_cmd(uint8_t c) {
    RGPIO1_PCOR = 0x00010000u; dmb();
    LCD_PORT16 = c;            dmb();
    RGPIO1_PSOR = 0x00010000u; dmb();
}
static void lcd_data(uint8_t d) {
    LCD_PORT16 = d; dmb();
}

static void lcd_power_on(void) {
    for (int i = 0; i < 10; i++) {
        RGPIO4_PSOR = 0x00040000u; dsb(); rom_delay_ms(2);
        RGPIO4_PCOR = 0x00040000u; dsb(); rom_delay_ms(2);
    }
    RGPIO4_PSOR = 0x00040000u; dsb();

    RGPIO1_PCOR = 0x00080000u; dsb(); rom_delay_ms(10);
    RGPIO1_PSOR = 0x00080000u; dsb();
    for (int i = 0; i < 67; i++) rom_delay_ms(10);

    rom_lcd_init(LCD_INIT_TBL);
    lcd_cmd(0x38);
    lcd_cmd(0x51); lcd_data(0xC6);
    RGPIO4_PCOR   = 0x00000010u; dsb();
    RGPIO_BL2_SET = 0x00000800u; dsb();
    lcd_cmd(0x29);
}

static void lcd_clear(uint16_t color) {
    uint32_t pair = ((uint32_t)color << 16) | color;
    rom_set_win(0, LCD_W, 0, LCD_H);
    for (uint32_t i = 0; i < (LCD_W * LCD_H) / 2u; i++) {
        LCD_PORT32 = pair;
    }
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
static uint16_t con_fg = 0xFFFFu, con_bg = 0x0000u;

static void draw_glyph2x(uint32_t col, uint32_t row, char ch, uint16_t fg, uint16_t bg) {
    if (col >= 54 || row >= 30) return;
    if (ch >= 'a' && ch <= 'z') ch -= 32;
    if (ch < 0x20 || ch > 0x5F) ch = '?';
    const uint8_t *g = font8x8[(uint8_t)ch - 0x20];
    rom_set_win(col * 16u, 16u, row * 16u, 16u);
    uint32_t fg2 = ((uint32_t)fg << 16) | fg;
    uint32_t bg2 = ((uint32_t)bg << 16) | bg;
    for (int y = 0; y < 8; y++) {
        uint8_t bits = g[y];
        for (int dup = 0; dup < 2; dup++) {
            for (int x = 0; x < 8; x++) {
                LCD_PORT32 = (bits & (0x80u >> x)) ? fg2 : bg2;
            }
        }
    }
}

static void putc_lcd(char c) {
    if (c == '\n') { con_x = 0; if (con_y < 29) con_y++; return; }
    draw_glyph2x(con_x, con_y, c, con_fg, con_bg);
    if (++con_x >= 54) { con_x = 0; if (con_y < 29) con_y++; }
}
static void puts_lcd(const char *s) { while (*s) putc_lcd(*s++); }
static void puthex(uint32_t v, int digits) {
    static const char hx[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; i--) putc_lcd(hx[(v >> (i * 4)) & 0xFu]);
}
static void put_kv(const char *k, uint32_t v) { puts_lcd(k); puthex(v, 8); }

static void map_1mb(uint32_t l1_base, uint32_t va_mb, uint32_t pa_mb) {
    volatile uint32_t *l1 = (volatile uint32_t *)l1_base;
    l1[va_mb] = (pa_mb << 20) | 0x00000C02u;
    uint32_t entry_va = (uint32_t)&l1[va_mb];
    dsb();
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(entry_va) : "memory");
    dsb();
    __asm__ volatile("mcr p15, 0, %0, c8, c7, 0" :: "r"(0) : "memory");
    dsb(); isb();
}

static void unmap_1mb(uint32_t l1_base, uint32_t va_mb) {
    volatile uint32_t *l1 = (volatile uint32_t *)l1_base;
    l1[va_mb] = 0;
    uint32_t entry_va = (uint32_t)&l1[va_mb];
    dsb();
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(entry_va) : "memory");
    dsb();
    __asm__ volatile("mcr p15, 0, %0, c8, c7, 0" :: "r"(0) : "memory");
    dsb(); isb();
}

/*
 * Exact alias-detecting RAM probe:
 *   slots[0..N-1] = list of 16MB-aligned base_hi bytes (e.g. 0x60..0x6F, 0x80..0x97).
 *   Probes PA = (base_hi << 24) | 0x00FFF000 via scratch VA 0x5F0FF000.
 *   1) Save originals (skipping ABT).
 *   2) Write unique tag (0xA55A0000 | base_hi) in DESCENDING order -> lowest addr wins any alias!
 *   3) Read back in ASCENDING order:
 *        tag == (0xA55A0000 | base_hi) -> unique real RAM ("OK")
 *        tag == (0xA55A0000 | X)       -> alias of X ("XX" in yellow)
 *        other                         -> "BD" (red)
 *   4) Restore originals.
 */
static const uint8_t probe_bases[32] = {
    0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67,
    0x68,0x69,0x6A,0x6B,0x6C,0x6D,0x6E,0x6F,
    0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8A,0x8B,0x8C,0x8D,0x8E,0x8F,
};

static void dump_periph_line(const char *tag, uint32_t base, uint32_t o0, uint32_t o1, uint32_t o2) {
    uint32_t f0, f1, f2;
    uint32_t v0 = safe_read32(base + o0, &f0);
    uint32_t v1 = safe_read32(base + o1, &f1);
    uint32_t v2 = safe_read32(base + o2, &f2);
    puts_lcd(tag);
    if (f0) puts_lcd("ABT     "); else puthex(v0, 8);
    putc_lcd(' ');
    if (f1) puts_lcd("ABT     "); else puthex(v1, 8);
    putc_lcd(' ');
    if (f2) puts_lcd("ABT     "); else puthex(v2, 8);
    putc_lcd('\n');
}

void dumper_main(void) {
    uint32_t my_vbar = (uint32_t)_vectors;
    uint32_t sctlr;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
    sctlr &= ~(1u << 13); /* SCTLR.V=0: use VBAR, not high vectors */
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 0" :: "r"(sctlr));
    __asm__ volatile("mcr p15, 0, %0, c12, c0, 0" :: "r"(my_vbar));
    isb();

    lcd_power_on();
    lcd_clear(0x0000u);

    con_fg = 0x07FFu;
    puts_lcd("=== DY890 HW DUMP V3 (GIC/SD/UART/CS1) ===\n");
    con_fg = 0xFFFFu;

    /* 1. CBAR & GIC-400 @ CBAR+0x1000 / CBAR+0x2000 (0x40021000 / 0x40022000) */
    uint32_t ttbr0, cbar = 0, f0;
    __asm__ volatile("mrc p15, 0, %0, c2, c0, 0" : "=r"(ttbr0));
    g_fault = 0;
    __asm__ volatile("mrc p15, 4, %0, c15, c0, 0" : "=r"(cbar));
    uint32_t gic_base = cbar & 0xFFFF8000u;
    put_kv("CBAR:", cbar); putc_lcd('\n');
    dump_periph_line("GICD(00/04/08):", gic_base + 0x1000u, 0x00u, 0x04u, 0x08u);
    dump_periph_line("GICC(00/04/FC):", gic_base + 0x2000u, 0x00u, 0x04u, 0xFCu);

    /* 2. uSDHC0 & uSDHC1 */
    con_fg = 0xFFE0u; puts_lcd("-- USDHC0/1 (24=PRES 28=PROT 40=CAP) --\n"); con_fg = 0xFFFFu;
    dump_periph_line("SD0(4037):", 0x40370000u, 0x24u, 0x28u, 0x40u);
    dump_periph_line("SD1(4038):", 0x40380000u, 0x24u, 0x28u, 0x40u);

    /* 3. LPUART4/5/6/7 (00=VERID 10=BAUD 18=CTRL) */
    con_fg = 0xFFE0u; puts_lcd("-- LPUART4-7 (00=VER 10=BAUD 18=CTRL) --\n"); con_fg = 0xFFFFu;
    dump_periph_line("U4(402D):", 0x402D0000u, 0x00u, 0x10u, 0x18u);
    dump_periph_line("U5(402E):", 0x402E0000u, 0x00u, 0x10u, 0x18u);
    dump_periph_line("U6(40A8):", 0x40A80000u, 0x00u, 0x10u, 0x18u);
    dump_periph_line("U7(40A9):", 0x40A90000u, 0x00u, 0x10u, 0x18u);

    /* 4. FlexBus & USB0 & SYSCTR & rom_delay */
    con_fg = 0xFFE0u; puts_lcd("-- FLEXBUS / USB0 / SYSCTR / DLY --\n"); con_fg = 0xFFFFu;
    dump_periph_line("FB_4030:", 0x40300000u, 0x00u, 0x04u, 0x08u);
    dump_periph_line("FB_4044:", 0x40440000u, 0x00u, 0x04u, 0x08u);
    dump_periph_line("FB_40A0:", 0x40A00000u, 0x00u, 0x04u, 0x08u);
    dump_periph_line("USB0   :", 0x40330000u, 0x00u, 0x140u, 0x184u);
    dump_periph_line("SYSC_A2:", 0x410A2000u, 0x00u, 0x08u, 0x20u);
    dump_periph_line("DLY_200:", 0x20002090u, 0x00u, 0x04u, 0x08u);

    /* 5. Incremental RAM Probe LAST (prints each addr BEFORE probing!) */
    con_fg = 0x07E0u;
    puts_lcd("-- RAM PROBE (CS0 60..6F, CS1 80..8F) --\n");
    con_fg = 0xFFFFu;

    uint32_t l1_base = ttbr0 & 0xFFFFC000u;
    uint32_t prb_va  = 0x5F0FF000u;
    uint32_t ok_mb   = 0;

    /* Probe CS0 (0x60..0x6F, 16 slots) + CS1 (0x80..0x8F, 16 slots) one by one */
    for (uint32_t i = 0; i < 32u; i++) {
        uint8_t b = probe_bases[i];
        puthex(b, 2); putc_lcd(':'); /* printed BEFORE touching bus! */
        uint32_t sec_mb = ((uint32_t)b << 4) | 0xFu;
        map_1mb(l1_base, 0x5F0u, sec_mb);
        dcache_flush_va(prb_va);
        uint32_t orig = safe_read32(prb_va, &f0);
        if (f0) {
            con_fg = 0xF800u; puts_lcd("AB"); con_fg = 0xFFFFu;
        } else {
            uint32_t pat = 0xA55A0000u | b;
            /* Check alias against 0x60 (for >=0x61) and 0x80 (for >=0x81) via 0x5F1 */
            uint32_t f_w = safe_write32(prb_va, pat);
            uint32_t rd  = safe_read32(prb_va, &f0);
            uint32_t alias = 0;
            if (!f_w && !f0 && rd == pat) {
                /* Check if writing to b modified (b - 8) when b>=0x68 or modified 0x60 */
                if ((b >= 0x68u && b <= 0x6Fu) || (b >= 0x88u && b <= 0x8Fu)) {
                    uint8_t prev = b - 8u;
                    map_1mb(l1_base, 0x5F1u, ((uint32_t)prev << 4) | 0xFu);
                    dcache_flush_va(0x5F1FF000u);
                    uint32_t pv = safe_read32(0x5F1FF000u, &f0);
                    if (!f0 && pv == pat) alias = prev;
                    unmap_1mb(l1_base, 0x5F1u);
                }
                if (!alias && b >= 0x80u) {
                    map_1mb(l1_base, 0x5F1u, ((uint32_t)(b - 0x20u) << 4) | 0xFu);
                    dcache_flush_va(0x5F1FF000u);
                    uint32_t pv = safe_read32(0x5F1FF000u, &f0);
                    if (!f0 && pv == pat) alias = b - 0x20u;
                    unmap_1mb(l1_base, 0x5F1u);
                }
            }
            safe_write32(prb_va, orig);
            dcache_flush_va(prb_va);
            if (f_w || f0) {
                con_fg = 0xF800u; puts_lcd("AB"); con_fg = 0xFFFFu;
            } else if (rd != pat) {
                con_fg = 0xF800u; puts_lcd("BD"); con_fg = 0xFFFFu;
            } else if (alias) {
                con_fg = 0xFFE0u; puthex(alias, 2); con_fg = 0xFFFFu;
            } else {
                con_fg = 0x07E0u; puts_lcd("OK"); con_fg = 0xFFFFu;
                ok_mb += 16u;
            }
        }
        putc_lcd(((i & 7u) == 7u) ? '\n' : ' ');
    }
    unmap_1mb(l1_base, 0x5F0u);

    puts_lcd("UNIQUE RAM(MB HEX): 0X"); puthex(ok_mb, 4);
    con_fg = 0x07E0u; puts_lcd(" [V3 DONE]\n");
    for (;;) { __asm__ volatile("wfi"); }
}
