/* In-game hotkeys (return to the EZ menu, cheats on/off) for games written
 * to the cart. See hook.c and gbahook.s. */
#ifndef HOOK_H
#define HOOK_H

#include <stdint.h>
#include <stdbool.h>
#include "flash1m.h"            /* F1mPatch, f1mApply */

#define HOOK_MAX_SITES   16
#define HOOK_OVERLAP     0x1800 /* chunk overlap hookScanChunk needs */
#define HOOK_MAX_CHEATS  64
#define HOOK_CHEAT_BYTES 0x2000 /* cheat list size limit */
#define HOOK_NAME_LEN    28

typedef struct {
    uint32_t off;               /* file offset of "ldr rN, =0x04000130" */
    uint32_t lit;               /* file offset of its literal */
    uint16_t next;              /* the "ldrh rX, [rN]" after it */
    uint8_t  rn;
} HookSite;

typedef struct {
    HookSite site[HOOK_MAX_SITES];
    int      n;
    int      skipped;           /* keypad reads that can't be hooked safely */
} HookScan;

typedef struct {
    char     name[HOOK_NAME_LEN + 1];
    bool     on;
    uint16_t start, len;        /* entries in HookCheats.data (list format) */
} Cheat;

typedef struct {
    Cheat    c[HOOK_MAX_CHEATS];
    int      n;
    uint8_t  data[HOOK_CHEAT_BYTES];
    uint32_t used;
    int      badLines;          /* lines skipped (bad address, syntax) */
} HookCheats;

/* Feed the ROM file in chunks. buf holds file bytes [fileOff, fileOff+len),
 * fileSize is the whole file's size. Chunks must overlap by 2*HOOK_OVERLAP:
 * only sites in [fileOff + HOOK_OVERLAP, fileOff + len - HOOK_OVERLAP) are
 * taken, except at the start and end of the file. */
void hookScanChunk(HookScan *s, const uint8_t *buf, uint32_t len,
                   uint32_t fileOff, uint32_t fileSize);

/* Parse a .cht file's text (EZ Client / EmuCheat format). */
void hookParseCht(HookCheats *ch, const char *text);

/* Where the hook code goes: in the padding at the end of the file if it is
 * long enough (tail = the last 0x10000 bytes of the file), else appended.
 * Returns the code's file offset and sets *newSize, or returns 0 if it
 * doesn't fit in 32MB. */
uint32_t hookPlace(const uint8_t *tail, uint32_t tailLen, uint32_t fileSize,
                   uint32_t need, uint32_t *newSize);

/* Size of the hook code for the scan and cheats. */
uint32_t hookSize(const HookScan *s, const HookCheats *ch);

/* Build the hook code (*code, hookSize bytes, to go at file offset at) and
 * the patches to the game's keypad reads (2 per site) into p. */
int hookBuild(const HookScan *s, const HookCheats *ch, bool menuReturn,
              uint32_t at, uint8_t *code, F1mPatch *p, int max);

#endif
