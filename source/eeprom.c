/*
 * Patch for games using Nintendo's EEPROM save library (EEPROM_V120-V126).
 *
 * The EZ-Flash II has no EEPROM: an EEPROM is a serial chip the game talks
 * to with DMA at 0x0Dxxxxxx, and the cart only has paged SRAM at 0x0E000000
 * (the EZLoader selects the game's pages before starting it). So, like the
 * original EZ Client, the library's two data routines are replaced with byte
 * copies to/from SRAM:
 *
 *   ReadEepromDword(addr, u16 *dst)        -> 8 bytes from SRAM
 *   ProgramEepromDword[Ex](addr, u16 *src) -> 8 bytes to SRAM
 *
 * Each 64-bit EEPROM block `addr` lives at SRAM addr * 8, most significant
 * byte first (the order the bits come off the real chip), which is the
 * usual emulator .sav layout. 64 Kbit EEPROMs need 8KB, so every EEPROM game
 * gets 8KB (2 pages), as the EZ Client gives it. VerifyEepromDword calls
 * ReadEepromDword, so it needs no patch. In V120-V122 IdentifyEeprom is also
 * made to always report success, as the EZ Client does.
 *
 * The routines are found by their first 16 (V126: 32) bytes, as the EZ
 * Client finds them. For V124, which two EZ Client-written games on a test
 * cart use, the code after the replaced part is checked too: those bytes
 * survive in the EZ Client's copies and are the same in both games.
 * Tested on hardware with The Minish Cap (V124): saves persist.
 * EEPROM_V111 (a different, older library) is not supported.
 */
#include <string.h>
#include "eeprom.h"

#define REPL_LEN 0x1E

/* ReadEepromDword, V120-V126: push {r4-r6,lr}; sub sp,#0x88; ... */
static const uint8_t SIG_READ[16] = {
    0x70, 0xB5, 0xA2, 0xB0, 0x0D, 0x1C, 0x00, 0x04,
    0x03, 0x0C, 0x03, 0x48, 0x00, 0x68, 0x80, 0x88 };
/* ProgramEepromDword, V120-V123 */
static const uint8_t SIG_PROG[16] = {
    0x30, 0xB5, 0xA9, 0xB0, 0x0D, 0x1C, 0x00, 0x04,
    0x04, 0x0C, 0x03, 0x48, 0x00, 0x68, 0x80, 0x88 };
/* ProgramEepromDwordEx, V124 */
static const uint8_t SIG_PROGEX[16] = {
    0xF0, 0xB5, 0xAC, 0xB0, 0x0D, 0x1C, 0x00, 0x04,
    0x01, 0x0C, 0x12, 0x06, 0x17, 0x0E, 0x03, 0x48 };
/* ProgramEepromDwordEx, V126 */
static const uint8_t SIG_PROGEX126[32] = {
    0xF0, 0xB5, 0x47, 0x46, 0x80, 0xB4, 0xAC, 0xB0,
    0x0E, 0x1C, 0x00, 0x04, 0x05, 0x0C, 0x12, 0x06,
    0x12, 0x0E, 0x90, 0x46, 0x03, 0x48, 0x00, 0x68,
    0x80, 0x88, 0x85, 0x42, 0x06, 0xD3, 0x02, 0x48 };
/* IdentifyEeprom body after its push, V120-V123; +0x36 is "movs r2, #1"
 * (the "unknown size" result), which becomes "movs r2, #0". */
static const uint8_t SIG_IDENT[16] = {
    0x00, 0x04, 0x00, 0x0C, 0x00, 0x22, 0x04, 0x28,
    0x08, 0xD1, 0x02, 0x49, 0x02, 0x48, 0x08, 0x60 };
#define IDENT_FIX 0x36

/* V124: ReadEepromDword +0x28..+0xAC and ProgramEepromDwordEx +0x28..+0x64,
 * identical in PETZVET and DOGZ2 (no pointers or BLs out of the library). */
static const uint8_t V124_READ_TAIL[0x84] = {
    0x48,0x00,0x6c,0x46,0x02,0x19,0x02,0x32,0x00,0x24,0x8c,0x42,0x09,0xd2,0x13,0x80,
    0x02,0x3a,0x5b,0x08,0x60,0x1c,0x00,0x06,0x04,0x0e,0x30,0x68,0x00,0x7a,0x84,0x42,
    0xf5,0xd3,0x01,0x20,0x10,0x80,0x02,0x3a,0x10,0x80,0xd0,0x24,0x24,0x05,0x15,0x48,
    0x00,0x68,0x02,0x7a,0x03,0x32,0x68,0x46,0x21,0x1c,0xff,0xf7,0x8d,0xff,0x20,0x1c,
    0x69,0x46,0x44,0x22,0xff,0xf7,0x88,0xff,0x02,0xaa,0x06,0x35,0x00,0x24,0x01,0x26,
    0x00,0x21,0x00,0x23,0x49,0x04,0x10,0x88,0x30,0x40,0x09,0x0c,0x01,0x43,0x02,0x32,
    0x58,0x1c,0x00,0x06,0x03,0x0e,0x0f,0x2b,0xf4,0xd9,0x29,0x80,0x02,0x3d,0x60,0x1c,
    0x00,0x06,0x04,0x0e,0x03,0x2c,0xeb,0xd9,0x00,0x20,0x22,0xb0,0x70,0xbc,0x02,0xbc,
    0x08,0x47,0x00,0x00 };
static const uint8_t V124_PROG_TAIL[0x3C] = {
    0x00,0x7a,0x40,0x00,0x6a,0x46,0x83,0x18,0x84,0x33,0x00,0x20,0x18,0x80,0x02,0x3b,
    0x00,0x24,0x2a,0x88,0x02,0x35,0x00,0x20,0x1a,0x80,0x02,0x3b,0x52,0x08,0x01,0x30,
    0x00,0x06,0x00,0x0e,0x0f,0x28,0xf7,0xd9,0x60,0x1c,0x00,0x06,0x04,0x0e,0x03,0x2c,
    0xef,0xd9,0x00,0x24,0x01,0x48,0x02,0x1c,0x00,0x68,0x08,0xe0 };
#define V124_PROG_AFTER_READ 0xC4

/* Replacement routines (Thumb). r0 = block number, r1 = buffer. */
static const uint16_t REPL_READ[REPL_LEN / 2] = {
    0x0400,     /* lsls r0, r0, #16     */
    0x0B40,     /* lsrs r0, r0, #13     r0 = block * 8 */
    0x22E0,     /* movs r2, #0xE0       */
    0x0512,     /* lsls r2, r2, #20     r2 = 0x0E000000 */
    0x1812,     /* adds r2, r2, r0      */
    0x3207,     /* adds r2, #7          last byte of the block */
    0x2308,     /* movs r3, #8          */
    0x7810,     /* 1: ldrb r0, [r2]     */
    0x7008,     /*    strb r0, [r1]     */
    0x3A01,     /*    subs r2, #1       */
    0x3101,     /*    adds r1, #1       */
    0x3B01,     /*    subs r3, #1       */
    0xD1F9,     /*    bne 1b            */
    0x2000,     /* movs r0, #0          OK */
    0x4770,     /* bx lr                */
};
static const uint16_t REPL_PROG[REPL_LEN / 2] = {
    0x0400, 0x0B40, 0x22E0, 0x0512, 0x1812, 0x3207, 0x2308,
    0x7808,     /* 1: ldrb r0, [r1]     */
    0x7010,     /*    strb r0, [r2]     */
    0x3A01, 0x3101, 0x3B01, 0xD1F9, 0x2000, 0x4770,
};

void eepInit(EepScan *s, int ver)
{
    memset(s, 0, sizeof *s);
    s->ver = ver;
}

static void add(uint32_t *list, int *n, bool *overflow, uint32_t off)
{
    for (int i = 0; i < *n; i++) if (list[i] == off) return;
    if (*n < EEP_MAX) list[(*n)++] = off;
    else *overflow = true;
}

void eepScanChunk(EepScan *s, const uint8_t *buf, uint32_t len,
                  uint32_t fileOff, bool last)
{
    uint32_t lim = last ? len : (len > EEP_OVERLAP ? len - EEP_OVERLAP : 0);
    for (uint32_t i = 0; i < lim; i += 2) {
        uint32_t room = len - i;
        uint8_t b = buf[i];
        if (b == 0x70 && room >= 16 && memcmp(buf + i, SIG_READ, 16) == 0)
            add(s->rd, &s->nrd, &s->overflow, fileOff + i);
        else if (b == 0x30 && room >= 16 && memcmp(buf + i, SIG_PROG, 16) == 0) {
            if (s->ver <= 123) add(s->wr, &s->nwr, &s->overflow, fileOff + i);
        } else if (b == 0xF0 && room >= 32) {
            if ((s->ver == 124 && memcmp(buf + i, SIG_PROGEX, 16) == 0) ||
                (s->ver == 126 && memcmp(buf + i, SIG_PROGEX126, 32) == 0))
                add(s->wr, &s->nwr, &s->overflow, fileOff + i);
        } else if (b == 0x00 && room >= IDENT_FIX + 2 && s->ver <= 123 &&
                   memcmp(buf + i, SIG_IDENT, 16) == 0) {
            if (buf[i + IDENT_FIX] == 0x01 && buf[i + IDENT_FIX + 1] == 0x22)
                add(s->id, &s->nid, &s->overflow, fileOff + i);
            else
                add(s->id, &s->nid, &s->overflow, 0xFFFFFFFFu);   /* unknown */
        }
        /* V124: what follows the replaced bytes must match too. */
        if (s->ver == 124 && room >= 16) {
            if (b == 0x70 && memcmp(buf + i, SIG_READ, 16) == 0 &&
                (room < 0x28 + sizeof V124_READ_TAIL ||
                 memcmp(buf + i + 0x28, V124_READ_TAIL, sizeof V124_READ_TAIL) != 0))
                add(s->rd, &s->nrd, &s->overflow, 0xFFFFFFFFu);
            if (b == 0xF0 && memcmp(buf + i, SIG_PROGEX, 16) == 0 &&
                (room < 0x28 + sizeof V124_PROG_TAIL ||
                 memcmp(buf + i + 0x28, V124_PROG_TAIL, sizeof V124_PROG_TAIL) != 0))
                add(s->wr, &s->nwr, &s->overflow, 0xFFFFFFFFu);
        }
    }
}

static F1mPatch *patch(F1mPatch *out, int *n, uint32_t off, const void *data, uint16_t len)
{
    F1mPatch *p = &out[(*n)++];
    p->off = off;
    p->len = len;
    memcpy(p->data, data, len);
    return p;
}

static bool hasBad(const uint32_t *l, int n)
{
    for (int i = 0; i < n; i++) if (l[i] == 0xFFFFFFFFu) return true;
    return false;
}

int eepBuild(const EepScan *s, F1mPatch *out, int max, const char **err)
{
    if (s->ver < 120 || s->ver > 126 || s->ver == 125) { *err = "library version"; return 0; }
    if (s->overflow) { *err = "too many copies"; return 0; }
    if (hasBad(s->rd, s->nrd)) { *err = "ReadEepromDword"; return 0; }
    if (hasBad(s->wr, s->nwr)) { *err = "ProgramEepromDword"; return 0; }
    if (hasBad(s->id, s->nid)) { *err = "IdentifyEeprom"; return 0; }
    if (s->nrd == 0) { *err = "ReadEepromDword not found"; return 0; }
    if (s->nwr == 0) { *err = "ProgramEepromDword not found"; return 0; }
    if (s->nrd != s->nwr) { *err = "read/program count"; return 0; }
    if (s->nrd * 2 + s->nid > max) { *err = "too many copies"; return 0; }

    /* Each program routine must sit next to a read routine (same library). */
    for (int i = 0; i < s->nwr; i++) {
        bool near = false;
        for (int j = 0; j < s->nrd; j++) {
            uint32_t d = s->wr[i] > s->rd[j] ? s->wr[i] - s->rd[j] : s->rd[j] - s->wr[i];
            if (s->ver == 124 ? s->wr[i] == s->rd[j] + V124_PROG_AFTER_READ : d < 0x400)
                near = true;
        }
        if (!near) { *err = "library layout"; return 0; }
    }

    int n = 0;
    uint8_t r[REPL_LEN], w[REPL_LEN];
    for (int i = 0; i < REPL_LEN / 2; i++) {
        r[i * 2] = REPL_READ[i] & 0xFF; r[i * 2 + 1] = REPL_READ[i] >> 8;
        w[i * 2] = REPL_PROG[i] & 0xFF; w[i * 2 + 1] = REPL_PROG[i] >> 8;
    }
    for (int i = 0; i < s->nrd; i++) patch(out, &n, s->rd[i], r, REPL_LEN);
    for (int i = 0; i < s->nwr; i++) patch(out, &n, s->wr[i], w, REPL_LEN);
    static const uint8_t movs_r2_0[2] = { 0x00, 0x22 };
    for (int i = 0; i < s->nid; i++) patch(out, &n, s->id[i] + IDENT_FIX, movs_r2_0, 2);
    return n;
}
