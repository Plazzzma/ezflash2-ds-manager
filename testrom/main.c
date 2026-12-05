/*
 * ezf2test.gba - self-checking test ROM for the ezf2tool writer.
 *
 * The ROM file carries generated filler data from 0x10000 to 0x200000
 * (added by make_testrom.py). At boot it recomputes every word and
 * compares it with what the cart returns:
 *   green screen = all data correct, red screen = mismatch.
 * No save functionality.
 */
#include <stdint.h>

#define REG_DISPCNT (*(volatile uint16_t *)0x04000000)
#define VRAM        ((volatile uint16_t *)0x06000000)
#define RGB(r, g, b) ((uint16_t)((r) | ((g) << 5) | ((b) << 10)))

#define PAD_START 0x10000u
#define PAD_END   0x200000u

static void rect(int x0, int y0, int x1, int y1, uint16_t c)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            VRAM[y * 240 + x] = c;
}

int main(void)
{
    REG_DISPCNT = 3 | (1 << 10);            /* mode 3 bitmap, BG2 on */
    rect(0, 0, 240, 160, RGB(0, 0, 12));    /* blue while checking   */

    const volatile uint32_t *rom = (const volatile uint32_t *)0x08000000;
    uint32_t bad = 0;
    for (uint32_t o = PAD_START; o < PAD_END; o += 4) {
        uint32_t want = o * 0x9E3779B1u + 0x12345678u;
        if (rom[o >> 2] != want) bad++;
        if ((o & 0x3FFF) == 0)
            rect(20, 70, 20 + (int)((o - PAD_START) * 200u / (PAD_END - PAD_START)), 90,
                 RGB(31, 31, 31));
    }

    rect(0, 0, 240, 160, bad ? RGB(31, 0, 0) : RGB(0, 31, 0));
    for (int y = 10; y < 160; y += 30)      /* white stripes: "this is the test ROM" */
        rect(0, y, 240, y + 6, RGB(31, 31, 31));
    for (;;) { }
}
