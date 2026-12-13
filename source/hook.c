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
    if (p != end || n == 0 || !validRam(addr, n)) return false;
    uint32_t need = 8 + ((n + 3) & ~3u);
    if (ch->used + need > HOOK_CHEAT_BYTES - 4) return false;
    wr32(ch->data, ch->used, addr);
    wr32(ch->data, ch->used + 4, n);
    memset(ch->data + ch->used + 8, 0, (n + 3) & ~3u);
    memcpy(ch->data + ch->used + 8, bytes, n);
    ch->used += need;
    return true;
}

void hookParseCht(HookCheats *ch, const char *text)
{
    memset(ch, 0, sizeof *ch);
    Cheat *cur = NULL;
    for (const char *line = text; *line; ) {
        const char *eol = line;
        while (*eol && *eol != '\n' && *eol != '\r') eol++;
        const char *p = skipSp(line);
        if (*p == '[') {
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
        }
        line = eol;
        while (*line == '\n' || *line == '\r') line++;
    }
    /* Drop cheats with nothing usable. */
    int k = 0;
    for (int i = 0; i < ch->n; i++) if (ch->c[i].len) ch->c[k++] = ch->c[i];
    ch->n = k;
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
