/*
 * Patch for games using Nintendo's 128KB flash save library (FLASH1M_V103).
 *
 * The EZ-Flash II has no flash save chip: saves live in 512KB of paged,
 * battery-backed SRAM, and register 09C00000 picks which 4KB page appears at
 * the start of the 64KB save window. A 128KB flash game switches between two
 * 64KB banks with flash commands, so it has to be rewritten to set the page
 * register instead. This does what the original EZ Client does (worked out
 * by comparing a clean Pokemon Emerald with the EZ Client's copy on a cart):
 *
 *   SwitchFlashBank     -> call H(bank)
 *   ReadFlashId         -> its command writes turned into reads
 *   IdentifyFlash       -> ID forced to 0x1362 (Sanyo 128KB: MX routines)
 *   EraseFlashChip/Sector -> return 0 (SRAM needs no erase)
 *   ProgramFlashByte    -> H(bank), plain byte store
 *   ProgramFlashSector  -> H(bank), plain 4KB copy
 *   H(bank): unlock; 09C00000 = (bank << 4) + page; lock
 *
 * Unlike the EZ Client's copy, ProgramFlashByte here adds the sector's offset
 * inside its bank (the EZ Client's version always writes into the bank's
 * first sector; Emerald uses that call for link and Battle Frontier saves).
 *
 * H keeps the EZ Client's "lsls rX, rY, #4 ; adds rX, #page" form and literal
 * pool, so "Fix save areas" finds and updates it like an EZ Client patch.
 *
 * The library is located by its SwitchFlashBank routine and checked function
 * by function (CRC over the code with BL offsets and pointers masked out)
 * before anything is changed. Checked against Pokemon Emerald; Ruby,
 * Sapphire and FireRed have the same layout.
 */
#include <string.h>
#include "flash1m.h"

/* SwitchFlashBank (MX/Sanyo): AA->5555, 55->2AAA, B0->5555, bank->0000. */
static const uint8_t ANCHOR[F1M_ANCHOR_LEN] = {
    0x00, 0x06, 0x00, 0x0E, 0x05, 0x4B, 0xAA, 0x21, 0x19, 0x70, 0x05, 0x4A,
    0x55, 0x21, 0x11, 0x70, 0xB0, 0x21, 0x19, 0x70, 0xE0, 0x21, 0x09, 0x05,
    0x08, 0x70, 0x70, 0x47, 0x55, 0x55, 0x00, 0x0E, 0xAA, 0x2A, 0x00, 0x0E,
};

/* Functions to check, relative to the anchor. */
enum { R_READID, R_IDENT, R_ERASECHIP, R_ERASESECT, R_PROGBYTE, R_PROGSECT, R_COUNT };
static const struct { uint16_t rel, len; uint32_t crc; const char *name; } REGION[R_COUNT] = {
    { 0x024, 0x2C, 0xEC65903C, "ReadFlashId" },
    { 0x500, 0x1C, 0x680A991B, "IdentifyFlash" },
    { 0x640, 0x5C, 0xB5F03288, "EraseFlashChip" },
    { 0x6B4, 0xCC, 0xD002A026, "EraseFlashSector" },
    { 0x784, 0x94, 0xF9D52491, "ProgramFlashByte" },
    { 0x850, 0xA4, 0x584DC008, "ProgramFlashSector" },
};
#define H_REL (0x6B4 + 8)       /* bank helper, in EraseFlashSector's body */

long f1mFindAnchor(const uint8_t *buf, uint32_t len)
{
    for (uint32_t i = 0; i + F1M_ANCHOR_LEN <= len; i += 2)
        if (buf[i] == 0x00 && buf[i + 1] == 0x06 &&
            memcmp(buf + i, ANCHOR, F1M_ANCHOR_LEN) == 0)
            return (long)i;
    return -1;
}

static uint32_t crc32(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

/* CRC of code with BL pairs and pointer-like literal words (02/03/08/09
 * xxxxxx) zeroed: those differ from game to game. off = file offset of p. */
static uint32_t maskedCrc(const uint8_t *p, uint32_t off, uint32_t n)
{
    uint8_t m[0x100];
    if (n > sizeof m) return 0;
    memcpy(m, p, n);
    for (uint32_t i = 0; i + 3 < n; i += 2) {
        uint16_t h = p[i] | (p[i + 1] << 8), l = p[i + 2] | (p[i + 3] << 8);
        if ((h & 0xF800) == 0xF000 && (l & 0xF800) == 0xF800) memset(m + i, 0, 4);
        uint8_t top = p[i + 3];
        if (((off + i) & 3) == 0 && (top == 2 || top == 3 || top == 8 || top == 9))
            memset(m + i, 0, 4);
    }
    return crc32(m, n);
}

static void put16(F1mPatch *p, uint16_t v)
{
    p->data[p->len++] = (uint8_t)v;
    p->data[p->len++] = (uint8_t)(v >> 8);
}

static void put32(F1mPatch *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p, (uint16_t)(v >> 16));
}

/* Thumb BL from the current position to file offset target. */
static void putBL(F1mPatch *p, uint32_t target)
{
    int32_t d = (int32_t)target - (int32_t)(p->off + p->len + 4);
    put16(p, (uint16_t)(0xF000 | ((d >> 12) & 0x7FF)));
    put16(p, (uint16_t)(0xF800 | ((d >> 1) & 0x7FF)));
}

static F1mPatch *start(F1mPatch *out, int *n, uint32_t off)
{
    F1mPatch *p = &out[(*n)++];
    p->off = off;
    p->len = 0;
    return p;
}

int f1mBuild(const uint8_t *lib, uint32_t A, uint8_t page,
             F1mPatch *out, const char **err)
{
    if (A & 3) { *err = "library not word-aligned"; return 0; }
    if (memcmp(lib, ANCHOR, F1M_ANCHOR_LEN) != 0) { *err = "SwitchFlashBank not found"; return 0; }
    for (int r = 0; r < R_COUNT; r++)
        if (maskedCrc(lib + REGION[r].rel, A + REGION[r].rel, REGION[r].len) != REGION[r].crc) {
            *err = REGION[r].name;
            return 0;
        }

    int n = 0;
    const uint32_t H = A + H_REL;
    F1mPatch *p;

    /* SwitchFlashBank(bank): push {lr}; bl H; pop {r1}; bx r1 */
    p = start(out, &n, A);
    put16(p, 0xB500); putBL(p, H); put16(p, 0xBC02); put16(p, 0x4708);

    /* ReadFlashId: the three command stores (strb) become loads (ldrb). */
    p = start(out, &n, A + 0x36);
    for (uint32_t i = 0; i < 0x0C; i += 2) {
        uint16_t h = lib[0x36 + i] | (lib[0x37 + i] << 8);
        if (i == 0x00 || i == 0x06 || i == 0x0A) h |= 0x0800;
        put16(p, h);
    }

    /* IdentifyFlash: "bl ReadFlashId; r3 = (u16)r0" -> r3 = 0x1362 */
    p = start(out, &n, A + 0x510);
    put16(p, 0x2313);           /* movs r3, #0x13   */
    put16(p, 0x021B);           /* lsls r3, r3, #8  */
    put16(p, 0x2062);           /* movs r0, #0x62   */
    put16(p, 0x4303);           /* orrs r3, r0      */

    /* EraseFlashChip: return 0 */
    p = start(out, &n, A + 0x640);
    put16(p, 0x2000); put16(p, 0x4770);

    /* EraseFlashSector: return 0; then H in the rest of its body. */
    p = start(out, &n, A + 0x6B4);
    put16(p, 0x2000);           /* movs r0, #0      */
    put16(p, 0x4770);           /* bx lr            */
    put16(p, 0x46C0); put16(p, 0x46C0);
    /* H (r0 = bank; uses r1-r3): */
    put16(p, 0x4909);           /* ldr r1, =09FE0000 */
    put16(p, 0x22D2);           /* movs r2, #0xD2    */
    put16(p, 0x0212);           /* lsls r2, r2, #8   */
    put16(p, 0x800A);           /* strh r2, [r1]     */
    put16(p, 0x4908);           /* ldr r1, =08000000 */
    put16(p, 0x2315);           /* movs r3, #0x15    */
    put16(p, 0x021B);           /* lsls r3, r3, #8   */
    put16(p, 0x800B);           /* strh r3, [r1]     */
    put16(p, 0x4907);           /* ldr r1, =08020000 */
    put16(p, 0x800A);           /* strh r2, [r1]     */
    put16(p, 0x4907);           /* ldr r1, =08040000 */
    put16(p, 0x800B);           /* strh r3, [r1]     */
    put16(p, 0x4907);           /* ldr r1, =09C00000 */
    put16(p, 0x0100);           /* lsls r0, r0, #4   */
    put16(p, 0x3000 | page);    /* adds r0, #page    */
    put16(p, 0x8008);           /* strh r0, [r1]     */
    put16(p, 0x4906);           /* ldr r1, =09FC0000 */
    put16(p, 0x800B);           /* strh r3, [r1]     */
    put16(p, 0x4770);           /* bx lr             */
    put16(p, 0x46C0);           /* nop (align pool)  */
    put32(p, 0x09FE0000); put32(p, 0x08000000); put32(p, 0x08020000);
    put32(p, 0x08040000); put32(p, 0x09C00000); put32(p, 0x09FC0000);

    /* ProgramFlashByte(sector r0, offset r1, data r2) */
    p = start(out, &n, A + 0x784);
    put16(p, 0xB530);           /* push {r4, r5, lr}   */
    put16(p, 0x0703);           /* lsls r3, r0, #28    */
    put16(p, 0x0C1B);           /* lsrs r3, r3, #16    sector-in-bank * 4KB */
    put16(p, 0x18CC);           /* adds r4, r1, r3     */
    put16(p, 0x23E0);           /* movs r3, #0xE0      */
    put16(p, 0x051B);           /* lsls r3, r3, #20    0E000000 */
    put16(p, 0x18E4);           /* adds r4, r4, r3     */
    put16(p, 0x1C15);           /* adds r5, r2, #0     */
    put16(p, 0x0400);           /* lsls r0, r0, #16    */
    put16(p, 0x0D00);           /* lsrs r0, r0, #20    bank */
    putBL(p, H);
    put16(p, 0x7025);           /* strb r5, [r4]       */
    put16(p, 0x2000);           /* movs r0, #0         */
    put16(p, 0xBC30);           /* pop {r4, r5}        */
    put16(p, 0xBC02);           /* pop {r1}            */
    put16(p, 0x4708);           /* bx r1               */

    /* ProgramFlashSector(sector r0, src r1) */
    p = start(out, &n, A + 0x850);
    put16(p, 0xB530);           /* push {r4, r5, lr}   */
    put16(p, 0x1C0D);           /* adds r5, r1, #0     */
    put16(p, 0x0704);           /* lsls r4, r0, #28    */
    put16(p, 0x0C24);           /* lsrs r4, r4, #16    */
    put16(p, 0x23E0);           /* movs r3, #0xE0      */
    put16(p, 0x051B);           /* lsls r3, r3, #20    */
    put16(p, 0x18E4);           /* adds r4, r4, r3     */
    put16(p, 0x0400);           /* lsls r0, r0, #16    */
    put16(p, 0x0D00);           /* lsrs r0, r0, #20    */
    putBL(p, H);
    put16(p, 0x2301);           /* movs r3, #1         */
    put16(p, 0x031B);           /* lsls r3, r3, #12    4096 */
    put16(p, 0x7828);           /* 1: ldrb r0, [r5]    */
    put16(p, 0x7020);           /*    strb r0, [r4]    */
    put16(p, 0x3501);           /*    adds r5, #1      */
    put16(p, 0x3401);           /*    adds r4, #1      */
    put16(p, 0x3B01);           /*    subs r3, #1      */
    put16(p, 0xD1F9);           /*    bne 1b           */
    put16(p, 0x2000);           /* movs r0, #0         */
    put16(p, 0xBC30);           /* pop {r4, r5}        */
    put16(p, 0xBC02);           /* pop {r1}            */
    put16(p, 0x4708);           /* bx r1               */

    return n;
}

void f1mApply(const F1mPatch *p, int n, uint8_t *buf, uint32_t bufOff, uint32_t len)
{
    for (int i = 0; i < n; i++) {
        uint32_t a = p[i].off > bufOff ? p[i].off : bufOff;
        uint32_t b = p[i].off + p[i].len;
        if (b > bufOff + len) b = bufOff + len;
        if (a < b) memcpy(buf + (a - bufOff), p[i].data + (a - p[i].off), b - a);
    }
}
