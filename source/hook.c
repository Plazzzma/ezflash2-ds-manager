/*
 * In-game hotkeys for games written to the EZ-Flash II: R+A+B+Select+Start
 * returns to the EZ menu, L+R+Start / L+R+Select turn cheats on / off.
 *
 * Like the original EZ Client, this hooks the places where the game reads
 * the keypad. A keypad read compiled from C usually looks like
 *
 *     ldr  rN, =0x04000130      @ literal in the function's pool
 *     ldrh rX, [rN]
 *
 * Only reads of exactly that form are hooked, and only if nothing else uses
 * the literal and nothing branches to the ldrh. The literal becomes the
 * address of a stub, and the ldrh becomes "bx rN":
 *
 *     ldr  rN, =stub+1
 *     bx   rN
 *
 * The stub (built here, one per site) saves r0-r7 and lr, calls the shared
 * hook_core (gbahook.s), restores everything, redoes the two original
 * instructions and returns to the instruction after them via the stack, so
 * no spare register is needed. hook_core keeps the CPU flags.
 *
 * The code goes into padding at the end of the ROM if there is enough
 * (0x00 or 0xFF), else it is appended (the ROM may grow up to 32MB).
 */
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include "hook.h"

/* gbahook.s: the code, and { offset of its flags word, its length }. */
extern const uint8_t  gbahook_core[];
extern const uint32_t gbahook_info[2];

#define KEYINPUT   0x04000130u
#define STUB_LEN   0x24
#define ROM_MAX    0x02000000u

static uint16_t rd16(const uint8_t *b, uint32_t o) { return b[o] | b[o + 1] << 8; }
static uint32_t rd32(const uint8_t *b, uint32_t o)
{
    return b[o] | b[o + 1] << 8 | b[o + 2] << 16 | (uint32_t)b[o + 3] << 24;
}
static void wr16(uint8_t *b, uint32_t o, uint16_t v) { b[o] = v; b[o + 1] = v >> 8; }
static void wr32(uint8_t *b, uint32_t o, uint32_t v)
{
    b[o] = v; b[o + 1] = v >> 8; b[o + 2] = v >> 16; b[o + 3] = v >> 24;
}

/* Thumb "ldr rX, [pc, #]" or "add rX, pc, #" at o: the address it uses. */
static uint32_t thumbPcRef(uint16_t h, uint32_t o)
{
    return ((o + 4) & ~3u) + (h & 0xFF) * 4u;
}

/* Number of instructions in buf that use the word at lit (searching back
 * as far as each kind of instruction reaches). */
static int litUsers(const uint8_t *buf, uint32_t lit)
{
    int n = 0;
    for (uint32_t o = lit > 1024 ? lit - 1024 : 0; o < lit; o += 2) {
        uint16_t h = rd16(buf, o);
        if (((h >> 11) == 9 || (h & 0xF800) == 0xA000) && thumbPcRef(h, o) == lit) n++;
    }
    for (uint32_t o = (lit > 4104 ? lit - 4104 : 0) & ~3u; o < lit; o += 4) {
        uint32_t w = rd32(buf, o);
        if ((w & 0x0E1F0000) == 0x041F0000) {          /* LDR/LDRB rX, [pc, #imm] */
            uint32_t a = (w & (1u << 23)) ? o + 8 + (w & 0xFFF) : o + 8 - (w & 0xFFF);
            if (a == lit) n++;
        }
    }
    return n;
}

/* Does any Thumb branch near t jump to t? */
static bool branchTarget(const uint8_t *buf, uint32_t len, uint32_t t)
{
    uint32_t from = t > 2052 ? t - 2052 : 0, to = t + 2048 < len ? t + 2048 : len - 2;
    for (uint32_t o = from; o < to; o += 2) {
        uint16_t h = rd16(buf, o);
        int32_t dest;
        if ((h & 0xF000) == 0xD000 && (h & 0x0F00) < 0x0E00)
            dest = (int32_t)o + 4 + (int8_t)(h & 0xFF) * 2;
        else if ((h & 0xF800) == 0xE000)
            dest = (int32_t)o + 4 + ((int32_t)((h & 0x7FF) << 21) >> 20);
        else continue;
        if ((uint32_t)dest == t) return true;
    }
    return false;
}

void hookScanChunk(HookScan *s, const uint8_t *buf, uint32_t len,
                   uint32_t fileOff, uint32_t fileSize)
{
    uint32_t lo = fileOff == 0 ? 0 : HOOK_OVERLAP;
    uint32_t hi = fileOff + len >= fileSize ? len : len - HOOK_OVERLAP;
    for (uint32_t i = lo; i + 4 <= hi; i += 2) {
        uint16_t h = rd16(buf, i);
        if ((h >> 11) != 9) continue;
        uint32_t lit = thumbPcRef(h, i);
        if (lit + 4 > len || rd32(buf, lit) != KEYINPUT) continue;
        uint8_t rn = (h >> 8) & 7;
        uint16_t next = rd16(buf, i + 2);
        /* Our own stub (a ROM that already has the hotkeys): leave it. */
        if (i >= 0x0C && rd16(buf, i - 0x0C) == 0xB5FF && rd16(buf, i - 0x06) == 0xBCFF) {
            s->skipped++;
            continue;
        }
        bool ok = (next & 0xFFC0) == 0x8800 && ((next >> 3) & 7) == rn &&
                  litUsers(buf, lit) == 1 && !branchTarget(buf, len, i + 2);
        if (!ok || s->n >= HOOK_MAX_SITES) { s->skipped++; continue; }
        HookSite *t = &s->site[s->n++];
        t->off = fileOff + i;
        t->lit = fileOff + lit;
        t->next = next;
        t->rn = rn;
    }
}

/* ---- .cht files ---- */

static const char *skipSp(const char *p)
{
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static bool hexNum(const char **pp, uint32_t *v)
{
    const char *p = skipSp(*pp);
    char *end;
    unsigned long x = strtoul(p, &end, 16);
    if (end == p) return false;
    *v = (uint32_t)x;
    *pp = skipSp(end);
    return true;
}

static bool validRam(uint32_t a, uint32_t n)
{
    return (a >= 0x02000000 && a + n <= 0x02040000) ||
           (a >= 0x03000000 && a + n <= 0x03007F00);   /* not the BIOS area */
}

/* Append one write (addr, n bytes) to the cheat list. */
static bool addWrite(HookCheats *ch, uint32_t addr, const uint8_t *bytes, uint32_t n)
{
    if (n == 0 || !validRam(addr, n)) return false;
    uint32_t need = 8 + ((n + 3) & ~3u);
    if (ch->used + need > HOOK_CHEAT_BYTES - 4) return false;
    wr32(ch->data, ch->used, addr);
    wr32(ch->data, ch->used + 4, n);
    memset(ch->data + ch->used + 8, 0, (n + 3) & ~3u);
    memcpy(ch->data + ch->used + 8, bytes, n);
    ch->used += need;
    ch->entries++;
    return true;
}

/* Value operations and conditions (see gbahook.s). */
enum { OP_OR = 1, OP_AND = 2, OP_IF_EQ = 0x10, OP_IF_NE, OP_IF_LT, OP_IF_GT,
       OP_IF_ULT, OP_IF_UGT, OP_IF_AND };

static bool readable(uint32_t a, uint32_t n)
{
    return validRam(a, n) || (a >= 0x04000000 && a + n <= 0x04000400) ||
           (a >= 0x08000000 && a + n <= 0x0A000000);
}

/* op on width bytes at addr; for a condition, skip = entries it guards. */
static bool addOp(HookCheats *ch, uint32_t op, uint32_t addr, int width,
                  uint32_t operand, uint32_t skip)
{
    bool cond = op >= OP_IF_EQ;
    if (addr & (uint32_t)(width - 1)) return false;
    if (cond ? !readable(addr, (uint32_t)width) : !validRam(addr, (uint32_t)width)) return false;
    if (cond && (skip == 0 || skip > 0xFFFF)) return false;
    if (ch->used + 12 > HOOK_CHEAT_BYTES - 4) return false;
    if (width < 4) operand &= (1u << (8 * width)) - 1;
    uint32_t wc = width == 1 ? 0 : width == 2 ? 1 : 2;
    wr32(ch->data, ch->used, addr);
    wr32(ch->data, ch->used + 4, op << 24 | wc << 16 | (cond ? skip : 0));
    wr32(ch->data, ch->used + 8, operand);
    ch->used += 12;
    ch->entries++;
    if (cond && ch->entries + skip > ch->need) ch->need = ch->entries + skip;
    return true;
}

/* One "ADDR,b1,b2,..." group. Returns false if it is malformed. */
static bool parseGroup(HookCheats *ch, const char *p, const char *end)
{
    uint32_t addr, v;
    uint8_t bytes[256];
    uint32_t n = 0;
    if (!hexNum(&p, &addr) || p >= end || *p != ',') return false;
    while (p < end && *p == ',') {
        p++;
        if (!hexNum(&p, &v) || v > 0xFF || n >= sizeof bytes) return false;
        bytes[n++] = (uint8_t)v;
    }
    if (p != end) return false;
    return addWrite(ch, addr, bytes, n);
}

/* ---- cheat-device codes ----
 * Lines of hex digits in a cheat section are codes as printed for cheat
 * devices (several per line is fine), converted here:
 *   XXXXXXXX YYYY      CodeBreaker (unencrypted)
 *   XXXXXXXX YYYYYYYY  GameShark / Action Replay v1-v2, or Action Replay
 *                      v3 / GameShark SP. Both are TEA-encrypted with the
 *                      device's standard key and look alike, so each cheat
 *                      is decoded with both keys and the one that gives
 *                      sensible codes is used (a wrong key gives random
 *                      addresses).
 * Supported: RAM writes; OR / AND; conditions that guard the next code(s)
 * (CodeBreaker 7 / A, GameShark D / E, Action Replay v3 "next one / two");
 * and Action Replay v3 ROM patches (applied to the game when it is written,
 * so always on). Master codes are skipped. A cheat with any other code type
 * (cheat-device buttons, pointers, adds, blocks...) is dropped whole, since
 * half of it could do something unintended. */

typedef struct { uint32_t hi, lo; uint8_t digits; } Code;
#define MAX_CODES 64

static int hexVal(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void toCode(const char *d, int n, Code *c)
{
    c->hi = c->lo = 0;
    for (int i = 0; i < n; i++) {
        if (i < 8) c->hi = c->hi << 4 | (uint32_t)hexVal(d[i]);
        else       c->lo = c->lo << 4 | (uint32_t)hexVal(d[i]);
    }
    c->digits = (uint8_t)n;
}

/* Codes on one line. Returns how many, 0 if the line has anything but hex
 * digits and spaces, -1 if the digits don't split into codes. */
static int lineCodes(const char *p, const char *end, Code *out, int max)
{
    const char *tok[48];
    int len[48], nt = 0, total = 0;
    char all[48 * 16];
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end) break;
        const char *t = p;
        while (p < end && *p != ' ' && *p != '\t') {
            if (hexVal(*p) < 0) return 0;
            p++;
        }
        if (nt == 48 || total + (p - t) > (int)sizeof all) return -1;
        tok[nt] = t;
        len[nt] = (int)(p - t);
        memcpy(all + total, t, len[nt]);
        total += len[nt++];
    }
    if (nt == 0) return 0;

    /* As printed: "8+8", "8+4", or 16 / 12 digits in one piece. */
    int n = 0, i = 0;
    while (i < nt && n < max) {
        char d[16];
        if (len[i] == 16 || len[i] == 12) {
            toCode(tok[i], len[i], &out[n++]);
            i++;
        } else if (len[i] == 8 && i + 1 < nt && (len[i + 1] == 8 || len[i + 1] == 4)) {
            memcpy(d, tok[i], 8);
            memcpy(d + 8, tok[i + 1], len[i + 1]);
            toCode(d, 8 + len[i + 1], &out[n++]);
            i += 2;
        } else {
            break;
        }
    }
    if (i == nt) return n;

    /* Spacing garbled (e.g. "B6A8021 86B502C2D"): split all the digits. */
    int step = total == 12 ? 12 : total % 16 == 0 ? 16 : total % 12 == 0 ? 12 : 0;
    if (!step || total / step > max) return -1;
    for (n = 0; n * step < total; n++) toCode(all + n * step, step, &out[n]);
    return n;
}

static void teaDecrypt(uint32_t *v0, uint32_t *v1, const uint32_t k[4])
{
    uint32_t a = *v0, b = *v1, sum = 0xC6EF3720u;
    for (int i = 0; i < 32; i++) {
        b -= ((a << 4) + k[2]) ^ (a + sum) ^ ((a >> 5) + k[3]);
        a -= ((b << 4) + k[0]) ^ (b + sum) ^ ((b >> 5) + k[1]);
        sum -= 0x9E3779B9u;
    }
    *v0 = a;
    *v1 = b;
}

static bool writeLE(HookCheats *ch, uint32_t addr, uint32_t v, int n)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    return addWrite(ch, addr, b, (uint32_t)n);
}

/* value written count times, width bytes each */
static bool fill(HookCheats *ch, uint32_t addr, uint32_t v, int width, uint32_t count)
{
    uint8_t b[256];
    if (count * width > sizeof b) return false;
    for (uint32_t i = 0; i < count * width; i++) b[i] = (uint8_t)(v >> (8 * (i % width)));
    return addWrite(ch, addr, b, count * width);
}

static bool addRom(HookCheats *ch, uint32_t off, uint16_t v)
{
    if (ch->nrom >= HOOK_MAX_ROM || (off & 1) || off >= 0x02000000) return false;
    ch->rom[ch->nrom].off = off;
    ch->rom[ch->nrom].val = v;
    ch->nrom++;
    return true;
}

/* Each returns 1 = converted, 0 = skipped (master code), -1 = not supported. */
static int codeCB(HookCheats *ch, uint32_t a, uint32_t v)
{
    if (ch->cbEncrypted) return -1;
    uint32_t addr = a & 0x0FFFFFFF;
    switch (a >> 28) {
    case 0x0: case 0x1: return 0;                       /* master code */
    case 0x2: return addOp(ch, OP_OR,  addr, 2, v, 0) ? 1 : -1;
    case 0x3: return writeLE(ch, addr, v & 0xFF, 1) ? 1 : -1;
    case 0x6: return addOp(ch, OP_AND, addr, 2, v, 0) ? 1 : -1;
    case 0x7: return addOp(ch, OP_IF_EQ, addr, 2, v, 1) ? 1 : -1;  /* next code */
    case 0x8: return writeLE(ch, addr, v, 2) ? 1 : -1;
    case 0x9: ch->cbEncrypted = true; return -1;        /* encryption seed */
    case 0xA: return addOp(ch, OP_IF_NE, addr, 2, v, 1) ? 1 : -1;
    default:  return -1;
    }
}

static const uint32_t keyGS[4] = { 0x09F4FBBD, 0x9681884A, 0x352027E9, 0xF3DEE5A7 };
static const uint32_t keyAR[4] = { 0x7AA9648F, 0x7FAE6994, 0xC0EFAAD5, 0x42712C57 };

static int codeGS(HookCheats *ch, uint32_t a, uint32_t v)
{
    teaDecrypt(&a, &v, keyGS);
    if (a == 0xDEADFACE) return -1;                      /* key change */
    if (v == 0x001DC0DE) return 0;                       /* master: game ID */
    uint32_t addr = a & 0x0FFFFFFF;
    switch (a >> 28) {
    case 0x0: return v <= 0xFF   && writeLE(ch, addr, v, 1) ? 1 : -1;
    case 0x1: return v <= 0xFFFF && writeLE(ch, addr, v, 2) ? 1 : -1;
    case 0x2: return writeLE(ch, addr, v, 4) ? 1 : -1;
    case 0xD:                                            /* if ==, next code */
        return v <= 0xFFFF && addOp(ch, OP_IF_EQ, addr, 2, v, 1) ? 1 : -1;
    case 0xE:                                            /* "E0zzvvvv aaaaaaaa": */
        if ((a >> 24) != 0xE0 || ((a >> 16) & 0xFF) == 0) return -1;   /* next zz */
        return addOp(ch, OP_IF_EQ, v, 2, a & 0xFFFF, (a >> 16) & 0xFF) ? 1 : -1;
    case 0xF: return (a & 0x0F000000) == 0x08000000 ? 0 : -1;   /* master: hook */
    default:  return -1;
    }
}

/* Action Replay v3: a ROM patch takes two codes, so *patch carries the
 * address (+1, 0 = none) from the first to the second. */
static int codeAR(HookCheats *ch, uint32_t a, uint32_t v, uint32_t *patch)
{
    teaDecrypt(&a, &v, keyAR);
    if (*patch) {                                        /* "0000vvvv 00000000" */
        uint32_t off = *patch - 1;
        *patch = 0;
        return v == 0 && a <= 0xFFFF && addRom(ch, off, (uint16_t)a) ? 1 : -1;
    }
    if (a == 0xDEADFACE) return -1;                      /* key change */
    if (v == 0x001DC0DE) return 0;                       /* master: game ID */
    if (a == 0) {                                        /* special codes */
        uint32_t t = v >> 24;
        if (t == 0x18 || t == 0x1A || t == 0x1C || t == 0x1E) {   /* ROM patch */
            *patch = ((v & 0x01FFFFFF) << 1) + 1;
            return 1;
        }
        return -1;
    }
    /* "TTaaaaaa": bits 20-23 of aaaaaa are the address's top nibble. */
    uint32_t addr = ((a & 0x00F00000) << 4) | (a & 0x000FFFFF);
    if (a & 0x38000000) {
        /* Condition: bits 27-29 the test, 25-26 the width, 30-31 how many
         * codes it guards (next one, next two; blocks aren't supported). */
        static const uint8_t ops[8] = { 0, OP_IF_EQ, OP_IF_NE, OP_IF_LT, OP_IF_GT,
                                        OP_IF_ULT, OP_IF_UGT, OP_IF_AND };
        uint32_t w = (a >> 25) & 3, act = a >> 30;
        if (w == 3 || act > 1) return -1;
        return addOp(ch, ops[(a >> 27) & 7], addr, 1 << w, v, act + 1) ? 1 : -1;
    }
    switch (a >> 24) {
    case 0x00: return fill(ch, addr, v & 0xFF,   1, (v >> 8) + 1)  ? 1 : -1;
    case 0x02: return fill(ch, addr, v & 0xFFFF, 2, (v >> 16) + 1) ? 1 : -1;
    case 0x04: return writeLE(ch, addr, v, 4) ? 1 : -1;
    case 0xC4: case 0xC6: return 0;                      /* master: hook */
    default:   return -1;
    }
}

/* Decode the 16-digit codes of one cheat with one key. Returns the number of
 * codes converted, or -1 (then nothing is kept). */
static int tryCodes(HookCheats *ch, const Code *c, int n, bool ar)
{
    uint32_t used = ch->used, nrom = ch->nrom, ent = ch->entries, need = ch->need, patch = 0;
    int got = 0;
    for (int i = 0; i < n && got >= 0; i++) {
        if (c[i].digits != 16) continue;
        int r = ar ? codeAR(ch, c[i].hi, c[i].lo, &patch) : codeGS(ch, c[i].hi, c[i].lo);
        if (r < 0) got = -1;
        else got += r;
    }
    if (patch) got = -1;                                 /* patch value missing */
    if (got <= 0) { ch->used = used; ch->nrom = nrom; ch->entries = ent; ch->need = need; }
    return got;
}

/* Convert the codes collected for cheat cur. */
static void flushCodes(HookCheats *ch, Cheat *cur, const Code *c, int n)
{
    if (!cur || cur->bad || n == 0) return;
    bool any16 = false;
    for (int i = 0; i < n; i++) {
        if (c[i].digits == 12) {
            if (codeCB(ch, c[i].hi, c[i].lo) < 0) cur->bad = true;
        } else {
            any16 = true;
        }
    }
    if (any16 && !cur->bad) {
        int gs = tryCodes(ch, c, n, false);
        if (gs < 0) gs = 0;
        int ar = gs > 0 ? 0 : tryCodes(ch, c, n, true);
        if (gs == 0 && ar <= 0) {
            /* Neither key gives sensible codes; all-master is fine. */
            bool master = true;
            for (int i = 0; i < n && master; i++) {
                if (c[i].digits != 16) continue;
                uint32_t a = c[i].hi, v = c[i].lo, b = a, w = v;
                teaDecrypt(&a, &v, keyGS);
                teaDecrypt(&b, &w, keyAR);
                master = v == 0x001DC0DE || w == 0x001DC0DE ||
                         (a >> 28 == 0xF && (a & 0x0F000000) == 0x08000000) ||
                         b >> 24 == 0xC4 || b >> 24 == 0xC6;
            }
            if (!master) cur->bad = true;
        }
    }
    /* A condition must not reach past the cheat's own codes. */
    if (ch->need > ch->entries) cur->bad = true;
    cur->len = (uint16_t)(ch->used - cur->start);
    cur->nrom = (uint8_t)(ch->nrom - cur->romStart);
}

void hookParseCht(HookCheats *ch, const char *text)
{
    memset(ch, 0, sizeof *ch);
    Cheat *cur = NULL;
    static Code codes[MAX_CODES];
    int nc = 0;
    for (const char *line = text; ; ) {
        const char *eol = line;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        const char *p = skipSp(line);
        if (*p == '[' || !*line) {
            flushCodes(ch, cur, codes, nc);
            nc = 0;
            if (!*line) break;
            const char *q = memchr(p, ']', eol - p);
            cur = NULL;
            if (q) {
                int n = (int)(q - p - 1);
                bool info = n == 8 && strncasecmp(p + 1, "GameInfo", 8) == 0;
                if (!info && ch->n < HOOK_MAX_CHEATS) {
                    cur = &ch->c[ch->n++];
                    memset(cur, 0, sizeof *cur);
                    if (n > HOOK_NAME_LEN) n = HOOK_NAME_LEN;
                    memcpy(cur->name, p + 1, n);
                    for (int i = 0; i < n; i++)
                        if ((unsigned char)cur->name[i] < 0x20 || (unsigned char)cur->name[i] > 0x7E)
                            cur->name[i] = '?';
                    cur->start = (uint16_t)ch->used;
                    cur->romStart = (uint8_t)ch->nrom;
                    ch->need = 0;
                }
            }
        } else if (cur && strncasecmp(p, "ON=", 3) == 0) {
            p += 3;
            uint32_t mark = ch->used;
            bool ok = true;
            while (p < eol && ok) {
                const char *g = p;
                while (p < eol && *p != ';') p++;
                const char *ge = p;
                while (ge > g && (ge[-1] == ' ' || ge[-1] == '\t')) ge--;
                if (ge > g) ok = parseGroup(ch, g, ge);
                if (p < eol) p++;
            }
            if (!ok) { ch->used = mark; ch->badLines++; }
            cur->len = (uint16_t)(ch->used - cur->start);
        } else if (cur) {
            int k = lineCodes(p, eol, codes + nc, MAX_CODES - nc);
            if (k < 0) cur->bad = true;
            else nc += k;
        }
        line = eol;
        while (*line == '\n' || *line == '\r') line++;
    }
    /* Drop cheats with nothing usable. Bytes of dropped cheats stay in the
     * buffers, but nothing refers to them. */
    int k = 0;
    for (int i = 0; i < ch->n; i++) {
        if (ch->c[i].bad) ch->unsupported++;
        else if (ch->c[i].len || ch->c[i].nrom) ch->c[k++] = ch->c[i];
    }
    ch->n = k;
}

int hookRomPatches(const HookCheats *ch, uint32_t fileSize, F1mPatch *p, int max)
{
    int np = 0;
    for (int i = 0; ch && i < ch->n; i++) {
        if (!ch->c[i].on) continue;
        for (int j = 0; j < ch->c[i].nrom; j++) {
            const HookRom *r = &ch->rom[ch->c[i].romStart + j];
            if (r->off + 2 > fileSize || np >= max) return -1;
            p[np].off = r->off;
            p[np].len = 2;
            wr16(p[np].data, 0, r->val);
            np++;
        }
    }
    return np;
}

/* ---- building ---- */

static uint32_t coreLen(void) { return gbahook_info[1]; }

static uint32_t cheatBytes(const HookCheats *ch)
{
    uint32_t n = 0;
    if (ch) for (int i = 0; i < ch->n; i++) if (ch->c[i].on) n += ch->c[i].len;
    return n;
}

uint32_t hookSize(const HookScan *s, const HookCheats *ch)
{
    return coreLen() + cheatBytes(ch) + 4 + (uint32_t)s->n * STUB_LEN;
}

uint32_t hookPlace(const uint8_t *tail, uint32_t tailLen, uint32_t fileSize,
                   uint32_t need, uint32_t *newSize)
{
    /* Padding: the run of 0x00 or 0xFF bytes at the end. Leave 256 bytes of
     * it in front of the code, in case the game reads just past its data. */
    if (tailLen) {
        uint8_t pad = tail[tailLen - 1];
        uint32_t run = 0;
        if (pad == 0x00 || pad == 0xFF)
            while (run < tailLen && tail[tailLen - 1 - run] == pad) run++;
        if (run >= need + 0x100) {
            *newSize = fileSize;
            return (fileSize - need) & ~3u;
        }
    }
    uint32_t at = (fileSize + 3) & ~3u;
    if (at + need > ROM_MAX) return 0;
    *newSize = at + need;
    return at;
}

int hookBuild(const HookScan *s, const HookCheats *ch, bool menuReturn,
              uint32_t at, uint8_t *code, F1mPatch *p, int max)
{
    if (s->n == 0 || s->n * 2 > max || (at & 3)) return 0;
    uint32_t base = 0x08000000u + at;
    uint32_t cl = coreLen(), pos;

    memcpy(code, gbahook_core, cl);
    wr32(code, gbahook_info[0], menuReturn ? 1 : 0);
    pos = cl;
    if (ch)
        for (int i = 0; i < ch->n; i++)
            if (ch->c[i].on) {
                memcpy(code + pos, ch->data + ch->c[i].start, ch->c[i].len);
                pos += ch->c[i].len;
            }
    wr32(code, pos, 0);                     /* end of cheat list */
    pos += 4;

    int np = 0;
    for (int i = 0; i < s->n; i++, pos += STUB_LEN) {
        const HookSite *t = &s->site[i];
        uint8_t *q = code + pos;
        uint32_t stub = base + pos, rn = t->rn;
        int32_t off = (int32_t)(base - (stub + 2 + 4));   /* bl hook_core */
        wr16(q, 0x00, 0xB5FF);                  /* push {r0-r7, lr}       */
        wr16(q, 0x02, 0xF000 | ((off >> 12) & 0x7FF));
        wr16(q, 0x04, 0xF800 | ((off >> 1) & 0x7FF));
        wr16(q, 0x06, 0xBCFF);                  /* pop {r0-r7}            */
        wr16(q, 0x08, 0xBC00 | (1u << rn));     /* pop {rN}  (saved lr)   */
        wr16(q, 0x0A, 0x4686 | (rn << 3));      /* mov lr, rN             */
        wr16(q, 0x0C, 0x4803 | (rn << 8));      /* ldr rN, =0x04000130    */
        wr16(q, 0x0E, t->next);                 /* ldrh rX, [rN]          */
        wr16(q, 0x10, 0xB082);                  /* sub sp, #8             */
        wr16(q, 0x12, 0x9000);                  /* str r0, [sp]           */
        wr16(q, 0x14, 0x4802);                  /* ldr r0, =return        */
        wr16(q, 0x16, 0x9001);                  /* str r0, [sp, #4]       */
        wr16(q, 0x18, 0xBD01);                  /* pop {r0, pc}           */
        wr16(q, 0x1A, 0x46C0);                  /* nop                    */
        wr32(q, 0x1C, KEYINPUT);
        wr32(q, 0x20, 0x08000000u + t->off + 4 + 1);

        /* The game's "ldr rN, =KEYINPUT; ldrh rX, [rN]" -> "ldr rN, =stub; bx rN" */
        F1mPatch *a = &p[np++];
        a->off = t->lit; a->len = 4;
        wr32(a->data, 0, stub + 1);
        F1mPatch *b = &p[np++];
        b->off = t->off + 2; b->len = 2;
        wr16(b->data, 0, 0x4700 | (rn << 3));
    }
    return np;
}
