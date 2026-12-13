/*
 * hooktest.gba: checks the in-game hotkeys (see source/hook.c).
 *
 * Every frame it clears a byte at 0x02001000, reads the keypad, and shows:
 *   green  the byte is 0x5A: a cheat wrote it (cheats on)
 *   red    the byte is still 0 (no cheat, or cheats off)
 *   white  A is held (key reads still reach the game)
 * Test cheat (ezf2/hooktest.cht):  [Green screen]  ON=2001000,5A
 * L+R+SELECT -> red, L+R+START -> green, R+A+B+SELECT+START -> EZ menu.
 */
#include <stdint.h>

#define REG_DISPCNT  (*(volatile uint16_t *)0x04000000)
#define REG_VCOUNT   (*(volatile uint16_t *)0x04000006)
#define REG_KEYINPUT (*(volatile uint16_t *)0x04000130)
#define BACKDROP     (*(volatile uint16_t *)0x05000000)
#define TARGET       (*(volatile uint8_t  *)0x02001000)

/* A separate function, so it compiles to "ldr rN, =KEYINPUT; ldrh rX, [rN]"
 * like games' keypad routines. */
__attribute__((noinline)) static uint16_t readKeys(void)
{
    return REG_KEYINPUT;
}

int main(void)
{
    REG_DISPCNT = 0;                        /* mode 0, no layers: backdrop */
    for (;;) {
        while (REG_VCOUNT >= 160) { }
        while (REG_VCOUNT < 160) { }
        TARGET = 0;
        uint16_t k = readKeys();
        uint16_t c = TARGET == 0x5A ? 0x03E0 : 0x001F;
        if (!(k & 1)) c = 0x7FFF;
        BACKDROP = c;
    }
}
