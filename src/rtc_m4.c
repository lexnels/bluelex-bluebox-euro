/*
 * Clock test, M4 side (test build only): does the bluebox have a working real-time clock?
 *
 * The stock firmware never starts the STM32's RTC: SystemClock_Config (M7 0x0805DB10) turns on HSE + HSI48 only, and
 * the RTC peripheral is used just for its backup registers (BKP0R = boot-mode flag). FatFs' get_fattime (M4
 * 0x08117FCC) returns 0, so every file the bluebox writes is dated 1980.
 *
 * This test, once per boot: notes what the backup domain looked like at power-up, turns on the 32.768 kHz crystal
 * oscillator (LSE), and when it runs, clocks the RTC from it. If the calendar was never set, it sets it to
 * 01-01-26 00:00:00. A readout at the bottom left shows:
 *   BOOT L1 R1 C1   what survived the power-off: L = crystal still on, R = RTC still enabled, C = calendar still set
 *   XTAL OK         crystal: WAIT (starting, up to 5 s), OK, or NONE (never started: no crystal fitted)
 *   hh:mm:ss yy-mm-dd   the RTC's time, ticking once a second
 * If the time keeps counting across a power-off, the board has a backup battery and a real clock is possible.
 *
 * Never touches BDRST (that would wipe the backup registers the firmware uses). RTCSEL is only written while 0.
 */
#include <stdint.h>

#define FN(addr) ((addr) | 1u)
typedef uint8_t *(*backbuf_fn)(void *display, int layer);
#define fw_backbuf ((backbuf_fn)FN(0x081013d2))
typedef void (*present_fn)(void *display, int layer, int a2, int a3);
typedef void (*tick_fn)(uint8_t *pages, uint8_t *flags);
#define next_present ((present_fn)(CPU_PRESENT | 1u))   /* cpu_present, src/cm4_cpu.c */
#define next_tick    ((tick_fn)(COMP_TICK | 1u))        /* comp_tick, src/cm4_cpu.c */

#define REG(a) (*(volatile uint32_t *)(a))
#define PWR_CR1     REG(0x58024800u)   /* bit 8 DBP */
#define RCC_BDCR    REG(0x58024470u)   /* 0 LSEON, 1 LSERDY, 3-4 LSEDRV, 8-9 RTCSEL, 15 RTCEN, 16 BDRST */
#define RCC_APB4ENR REG(0x580244f4u)   /* bit 16 RTCAPBEN */
#define RTC_TR   REG(0x58004000u)
#define RTC_DR   REG(0x58004004u)
#define RTC_CR   REG(0x58004008u)
#define RTC_ISR  REG(0x5800400cu)      /* 4 INITS, 5 RSF, 6 INITF, 7 INIT */
#define RTC_PRER REG(0x58004010u)
#define RTC_WPR  REG(0x58004024u)
#define SYSTICK_CVR REG(0xe000e018u)

/* Run state, in a free 32-byte line of backup SRAM (0x38800ec0; dly_shared ends at 0xe5c, sfx SEEN at 0xe60). */
struct rtc_test {
    uint32_t magic;
    uint32_t boot_bdcr;    /* RCC_BDCR as found at power-up */
    uint8_t  state;        /* 0 = not started, 1 = waiting for the crystal, 2 = running, 3 = no crystal */
    uint8_t  boot_l, boot_r, boot_c;
    uint32_t last_tr;
    uint32_t last_tick;    /* TICKS at the last call */
    uint32_t start_tick;   /* TICKS when the crystal was turned on */
};
#define RT ((volatile struct rtc_test *)0x38800ec0u)
#define RT_MAGIC 0x4b4c4352u   /* "RCLK" */

/* RT lives in backup SRAM, which may outlive a power-off, so a new boot is told apart by the FreeRTOS tick count
 * (xTickCount, ms since boot; read by FUN_0811ca38): it restarts near 0, below the last value we saw. */
#define TICKS REG(0x30017b08u)

static void rtc_unlock(void) { RTC_WPR = 0xcau; RTC_WPR = 0x53u; }
static void rtc_lock(void)   { RTC_WPR = 0xffu; }

static void rtc_set_default(void)
{
    rtc_unlock();
    RTC_ISR |= 1u << 7;                                    /* INIT */
    for (int i = 0; i < 200000 && !(RTC_ISR & (1u << 6)); i++)
        ;
    if (RTC_ISR & (1u << 6)) {
        RTC_PRER = 0xffu;                                  /* synchronous prescaler 255 ... */
        RTC_PRER = 0x7fu << 16 | 0xffu;                    /* ... then asynchronous 127: 32768 / 128 / 256 = 1 Hz */
        RTC_CR &= ~(1u << 6);                              /* 24-hour */
        RTC_TR = 0;                                        /* 00:00:00 */
        RTC_DR = 0x2u << 20 | 0x6u << 16 | 0x4u << 13 | 0x0u << 12 | 0x1u << 8 | 0x0u << 4 | 0x1u;  /* Thu 01-01-26 */
        RTC_ISR &= ~(1u << 7);
    }
    rtc_lock();
}

static void rtc_step(void)
{
    volatile struct rtc_test *t = RT;
    PWR_CR1 |= 1u << 8;
    RCC_APB4ENR |= 1u << 16;
    (void)RCC_APB4ENR;
    uint32_t now = TICKS;
    if (t->magic != RT_MAGIC || now < t->last_tick) {      /* first call since power-up or reset */
        uint32_t bd = RCC_BDCR;
        t->magic = RT_MAGIC;
        t->boot_l = (bd & 2u) != 0;
        t->boot_r = (bd & (1u << 15)) != 0;
        t->boot_c = (RTC_ISR & (1u << 4)) != 0;
        t->boot_bdcr = bd;
        t->state = 0;
        t->last_tr = 0xffffffffu;
    }
    t->last_tick = now;
    uint32_t bd = RCC_BDCR;
    switch (t->state) {
    case 0:
        if (!(bd & 1u))
            RCC_BDCR = bd | 3u << 3 | 1u;                  /* LSEDRV high, LSEON */
        t->state = 1;
        t->start_tick = now;
        break;
    case 1:
        if (bd & 2u) {                                     /* LSERDY */
            if (((bd >> 8) & 3u) == 0u)
                RCC_BDCR = (bd & ~(3u << 8)) | 1u << 8;    /* RTCSEL = LSE */
            bd = RCC_BDCR;
            if (((bd >> 8) & 3u) == 1u && !(bd & (1u << 15)))
                RCC_BDCR = bd | 1u << 15;                  /* RTCEN */
            if (!(RTC_ISR & (1u << 4)))
                rtc_set_default();
            t->state = 2;
        } else if (now - t->start_tick > 5000u) {          /* 5 s: no crystal */
            t->state = 3;
        }
        break;
    }
}

/* ---- tiny 3x5 font, drawn 2x ---- */
static const char GLYPHS[] = "0123456789:- ABCDEGHIKLNORSTWX";
static const uint16_t FONT[] = {   /* 5 rows of 3 bits, top row in bits 14..12 */
    0x7b6f, 0x2c97, 0x73e7, 0x72cf, 0x5bc9, 0x79cf, 0x79ef, 0x7249, 0x7bef, 0x7bcf, /* 0-9 */
    0x0410, 0x01c0, 0x0000,                                                         /* : - space */
    0x2bed, 0x6bae, 0x7927, 0x6b6e, 0x79e7, 0x796f, 0x5bed, 0x7497, 0x5d6d, 0x4927,  /* A B C D E G H I K L */
    0x6b6d, 0x7b6f, 0x6bad, 0x79cf, 0x7492, 0x5bfd, 0x5aad,                         /* N O R S T W X */
};

static void put(uint8_t *p, unsigned fmt, uint32_t c)
{
    unsigned r = c >> 16 & 0xff, g = c >> 8 & 0xff, b = c & 0xff;
    switch (fmt) {
    case 1: *(uint32_t *)p = 0xff000000u | c; break;
    case 2: p[0] = (uint8_t)b; p[1] = (uint8_t)g; p[2] = (uint8_t)r; break;
    case 3: *(uint16_t *)p = (uint16_t)(0x8000u | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3); break;
    case 4: *(uint16_t *)p = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3); break;
    }
}

struct surf { uint8_t *px; unsigned w, fmt, bpp; };

static void fill(const struct surf *s, int x0, int y0, int w, int h, uint32_t c)
{
    for (int y = y0; y < y0 + h; y++) {
        uint8_t *p = s->px + ((unsigned)y * s->w + (unsigned)x0) * s->bpp;
        for (int x = 0; x < w; x++, p += s->bpp)
            put(p, s->fmt, c);
    }
}

static void text(const struct surf *s, int x, int y, const char *str, uint32_t c)
{
    for (; *str; str++, x += 8) {
        int gi = -1;
        for (int k = 0; GLYPHS[k]; k++)
            if (GLYPHS[k] == *str) { gi = k; break; }
        if (gi < 0)
            continue;
        uint16_t g = FONT[gi];
        for (int r = 0; r < 5; r++)
            for (int col = 0; col < 3; col++)
                if (g >> (14 - r * 3 - col) & 1u)
                    fill(s, x + col * 2, y + r * 2, 2, 2, c);
    }
}

static char *hex2(char *o, uint32_t bcd) { *o++ = (char)('0' + (bcd >> 4 & 0xf)); *o++ = (char)('0' + (bcd & 0xf)); return o; }

#define BOX_X 2
#define BOX_Y 196           /* rows 196..237 (top-down), bottom left: clear of the top bar's clock and CPU meter */
#define BOX_W 156
#define BOX_H 42

static void draw(const uint8_t *d)
{
    if (!d)
        return;
    struct surf s = { *(uint8_t *const *)d, *(const uint16_t *)(d + 4), d[8], *(const uint16_t *)(d + 10) };
    unsigned h = *(const uint16_t *)(d + 6);
    uint32_t a = (uint32_t)s.px;
    if (s.w != 320 || h != 240 || s.fmt < 1 || s.fmt > 4 || (s.bpp != 2 && s.bpp != 3 && s.bpp != 4))
        return;
    if (!((a >= 0xc0000000u && a < 0xc4000000u) || (a >= 0x24000000u && a < 0x24080000u) ||
          (a >= 0x30000000u && a < 0x30048000u)))
        return;
    volatile struct rtc_test *t = RT;
    if (t->magic != RT_MAGIC)
        return;

    fill(&s, BOX_X, BOX_Y, BOX_W, BOX_H, 0x000000u);
    char line[20];
    char *o = line;
    const char *b = "BOOT L0 R0 C0";
    for (int i = 0; b[i]; i++) line[i] = b[i];
    line[6] = (char)('0' + t->boot_l); line[9] = (char)('0' + t->boot_r); line[12] = (char)('0' + t->boot_c); line[13] = 0;
    text(&s, BOX_X + 4, BOX_Y + 3, line, 0xffffffu);

    const char *xs = t->state == 2 ? "XTAL OK" : t->state == 3 ? "XTAL NONE" : "XTAL WAIT";
    text(&s, BOX_X + 4, BOX_Y + 16, xs, t->state == 2 ? 0x40e060u : t->state == 3 ? 0xff5050u : 0xffc000u);

    if (t->state == 2) {
        uint32_t tr = RTC_TR, dr = RTC_DR;                 /* reading TR locks DR until it is read */
        o = line;
        o = hex2(o, tr >> 16 & 0x3f); *o++ = ':';
        o = hex2(o, tr >> 8 & 0x7f);  *o++ = ':';
        o = hex2(o, tr & 0x7f);       *o++ = ' ';
        o = hex2(o, dr >> 16 & 0xff); *o++ = '-';
        o = hex2(o, dr >> 8 & 0x1f);  *o++ = '-';
        o = hex2(o, dr & 0x3f);       *o = 0;
        text(&s, BOX_X + 4, BOX_Y + 29, line, 0xffffffu);
    }
}

/* Replaces the bl to cpu_present @0x0813861A (patches/cpu.py). */
void rtc_present(void *display, int layer, int a2, int a3)
{
    rtc_step();
    draw(fw_backbuf(display, layer));
    next_present(display, layer, a2, a3);
}

/* Replaces the bl to comp_tick @0x081351A6 (patches/master.py): redraw once a second while the clock ticks, and while
 * the crystal is starting, so the readout stays current (the UI only redraws on change). */
void rtc_tick(uint8_t *pages, uint8_t *flags)
{
    volatile struct rtc_test *t = RT;
    PWR_CR1 |= 1u << 8;
    if (t->magic == RT_MAGIC && TICKS >= t->last_tick) {
        uint32_t tr = t->state == 2 ? RTC_TR : 0;
        if (t->state == 2)
            (void)RTC_DR;
        if (t->state == 1 || tr != t->last_tr) {
            pages[0x38] = 1;
            pages[0x39] = 1;
            t->last_tr = tr;
        }
    }
    next_tick(pages, flags);
}
