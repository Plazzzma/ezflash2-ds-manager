/*
 * ezf2tool - EZ-Flash II (Power Star) manager for Nintendo DS / DS Lite
 *
 * Writes and deletes games on an EZ-Flash II from a DS (Slot-2), with the
 * hardware details reverse-engineered from the cart's own EZLoader.
 * See README.md for the hardware table.
 *
 * Output and backups go to /ezf2/ on the Slot-1 flashcart's SD card.
 */
#include <nds.h>
#include <fat.h>
#include <stdio.h>
#include <time.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <strings.h>

#include "flash1m.h"
#include "eeprom.h"
#include "hook.h"

/* ---- Slot-2 (GBA cart) access --------------------------------------- */

#define ROM16(a)    (*(vu16 *)(0x08000000u + (u32)(a)))   /* a = byte offset */
#define SRAM8(a)    (*(vu8  *)(0x0A000000u + (u32)(a)))
#define ROM_WINDOW  (32u * 1024u * 1024u)                 /* visible GBA ROM window */
#define SAVE_BANK   (64u * 1024u)
#define OUTDIR      "/ezf2"

/*
 * libnds 2.x / calico keeps the GBA address space blocked (MPU) until the
 * ARM9 claims the slot with gbacartOpen(); touching 0x08000000 before that
 * is a data abort. Flipping EXMEMCNT bit 7 by hand is NOT enough.
 */
static bool slot2Init(void)
{
    if (!gbacartOpen()) return false;
    /* Slowest, safest timings: SRAM 18, ROM first access 18, ROM seq 6. */
    gbacartSetTiming(GBA_WAIT_SRAM_MASK | GBA_WAIT_ROM_MASK,
                     GBA_WAIT_SRAM_18 | GBA_WAIT_ROM_N_18 | GBA_WAIT_ROM_S_6);
    return true;
}

static void shortDelay(void)
{
    for (volatile int i = 0; i < 4000; i++) { }
}

/* ---- Output: console + /ezf2/log.txt ---------------------------------- */

/*
 * The log is collected in RAM and appended to the SD card (open, write,
 * close) by flushLog(). libfat only updates a file's size on disk when the
 * file is closed, so a log kept open until power-off ends up 0 bytes.
 */
#define LOG_PATH OUTDIR "/log.txt"
static char   g_logBuf[16384];
static size_t g_logLen;
static bool   g_fat;

static void flushLog(void)
{
    if (!g_fat || g_logLen == 0) return;
    FILE *f = fopen(LOG_PATH, "a");
    if (f) {
        fwrite(g_logBuf, 1, g_logLen, f);
        fclose(f);
    }
    g_logLen = 0;
}

static void logAppendV(const char *fmt, va_list ap)
{
    if (!g_fat) return;
    if (g_logLen > sizeof g_logBuf - 512) flushLog();
    int n = vsnprintf(g_logBuf + g_logLen, sizeof g_logBuf - g_logLen, fmt, ap);
    if (n > 0) {
        g_logLen += (size_t)n;
        if (g_logLen >= sizeof g_logBuf) g_logLen = sizeof g_logBuf - 1;
    }
}

static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    va_start(ap, fmt); logAppendV(fmt, ap); va_end(ap);
}

/* Log file only (for long hex dumps that don't fit the screen). */
static void logOnly(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt); logAppendV(fmt, ap); va_end(ap);
}

static void logHexWords(const char *label, const u16 *w, int n)
{
    logOnly("%s:\n", label);
    for (int i = 0; i < n; i++)
        logOnly("%s%04X%s", (i % 8) ? "" : "  ", w[i], (i % 8 == 7 || i == n - 1) ? "\n" : " ");
}

static void waitKey(void)
{
    flushLog();
    printf("\nPress A to continue.");
    for (;;) {
        swiWaitForVBlank();
        scanKeys();
        if (keysDown() & (KEY_A | KEY_B)) break;
    }
}

static bool confirm(const char *what)
{
    printf("\n%s\nA = go, B = cancel\n", what);
    for (;;) {
        swiWaitForVBlank();
        scanKeys();
        u32 k = keysDown();
        if (k & KEY_A) return true;
        if (k & KEY_B) return false;
    }
}

/* confirm() for anything that erases or programs the cart's flash: losing
 * power in the middle can damage what's being rewritten, so warn when the
 * DS battery is low and the charger isn't plugged in. (DS and DS Lite only
 * report "low" or "high".) */
static bool confirmWrite(const char *what)
{
    unsigned b = pmGetBatteryState();
    if (!(b & PM_BATT_CHARGING) && PM_BATT_LEVEL(b) <= 3) {
        printf("\n\x1b[31mDS BATTERY LOW.\x1b[39m Plug in the\ncharger first: losing power\n"
               "while writing can damage the\ncart's contents.\n");
        if (!confirm("Write anyway?")) return false;
    }
    return confirm(what);
}

/* ---- EZ-Flash CPLD register access ------------------------------------
 * Unlock/lock sequence documented by the YoshKoz/ez-flash-ii-usb-flasher
 * project (captured from the original EZ Client) and shared with later
 * EZ-Flash carts. Writing a CPLD register is not destructive; a power
 * cycle restores the defaults.
 */
static void ezUnlock(void)
{
    ROM16(0x01FE0000) = 0xD200;   /* 0x09FE0000 */
    ROM16(0x00000000) = 0x1500;   /* 0x08000000 */
    ROM16(0x00020000) = 0xD200;   /* 0x08020000 */
    ROM16(0x00040000) = 0x1500;   /* 0x08040000 */
}

static void ezLock(void)
{
    ROM16(0x01FC0000) = 0x1500;   /* 0x09FC0000 */
}

static void ezWriteReg(u32 gbaAddr, u16 val)
{
    ezUnlock();
    *(vu16 *)gbaAddr = val;
    ezLock();
}

/* ROM page register: unit = 32KB. 0x0000 = lower 32MB, 0x0400 = upper 32MB
 * (from the EZLoader's game-list walker, IWRAM 0x030003CE). */
#define PAGE_LOWER 0x0000
#define PAGE_UPPER 0x0400

static u16 g_curPage = 0xFFFF;   /* unknown until first set */

static void ezSetRomPage(u16 page)
{
    ezWriteReg(0x09880000, page);
    g_curPage = page;
}

/* Read a halfword at a cart offset (0..64MB), switching halves as needed. */
static u16 cartRead16(u32 off)
{
    u16 p = off >= ROM_WINDOW ? PAGE_UPPER : PAGE_LOWER;
    if (p != g_curPage) ezSetRomPage(p);
    return ROM16(off & (ROM_WINDOW - 1));
}

static u32 cartRead32(u32 off)
{
    return cartRead16(off) | ((u32)cartRead16(off + 2) << 16);
}

static u8 cartByte(u32 off)
{
    u16 w = cartRead16(off & ~1u);
    return (off & 1) ? (w >> 8) : (w & 0xFF);
}

/* Flash write-enable (EZLoader IWRAM 0x03002790): 0x1500 on, 0xD200 off. */
static void ezWriteEnable(bool on)
{
    ezWriteReg(0x09C40000, on ? 0x1500 : 0xD200);
}

/* ---- Cart info -------------------------------------------------------- */

static bool looksLikeOpenBus(void)
{
    /* With no cart, the DS returns (address/2) & 0xFFFF on ROM reads. */
    for (int i = 0; i < 16; i++)
        if (ROM16(i * 2) != (u16)i) return false;
    return true;
}

static void sanitize(char *s, int n)
{
    for (int i = 0; i < n; i++)
        if (s[i] < 0x20 || s[i] > 0x7E) s[i] = (s[i] == 0) ? ' ' : '.';
    s[n] = 0;
}

static void showHeader(const char *label)
{
    u8 hdr[0xC0];
    for (int i = 0; i < 0xC0; i += 2) {
        u16 w = ROM16(i);
        hdr[i] = w & 0xFF;
        hdr[i + 1] = w >> 8;
    }
    char title[13], code[5];
    memcpy(title, &hdr[0xA0], 12); sanitize(title, 12);
    memcpy(code,  &hdr[0xAC], 4);  sanitize(code, 4);

    u8 chk = 0;
    for (int i = 0xA0; i <= 0xBC; i++) chk -= hdr[i];
    chk -= 0x19;

    out("%s\n", label);
    out(" Title: '%s'  Code: '%s'\n", title, code);
    out(" Header checksum: %s\n", (chk == hdr[0xBD]) ? "valid" : "INVALID");
    out(" First word: %02X%02X%02X%02X\n", hdr[3], hdr[2], hdr[1], hdr[0]);
}

static bool sameBlock(u32 a, u32 b, u32 len)
{
    for (u32 i = 0; i < len; i += 2)
        if (ROM16(a + i) != ROM16(b + i)) return false;
    return true;
}

static void mirrorCheck(void)
{
    for (u32 mb = 1; mb <= 16; mb <<= 1) {
        if (sameBlock(0, mb << 20, 0x1000)) {
            out(" Data repeats at %luMB\n  (visible size may be %luMB)\n",
                (unsigned long)mb, (unsigned long)mb);
            return;
        }
    }
    out(" No mirror found below 16MB\n");
}

static void actionCartInfo(void)
{
    consoleClear();
    out("\n=== Cart info ===\n");
    if (looksLikeOpenBus()) {
        out("Slot-2 looks EMPTY (open bus).\nInsert the EZ-Flash II and\nrestart the program.\n");
        waitKey();
        return;
    }
    ezSetRomPage(PAGE_LOWER);
    showHeader("Default mapping @08000000:");
    mirrorCheck();
    waitKey();
}

/* ---- Game list ---------------------------------------------------------
 * The EZLoader keeps its game list as a chain of GBA headers:
 *   header+0xB8 (u16) = entry size in 32KB units (next entry follows it)
 *   header+0xBE (u8)  = 0xCE (entry) or 0xCF (last entry)
 * (EZLoader IWRAM 0x03000260.)
 */
#define CART_SIZE (64u * 1024u * 1024u)

static void actionGameList(void)
{
    consoleClear();
    out("\n=== Game list (EZLoader chain) ===\n");
    u32 off = 0;
    for (int n = 0; n < 64; n++) {
        if (off >= CART_SIZE) { out("Chain runs past 64MB.\n"); break; }
        ezSetRomPage(off >= ROM_WINDOW ? PAGE_UPPER : PAGE_LOWER);
        u32 w = off & (ROM_WINDOW - 1);

        u16 b8 = ROM16(w + 0xB8);
        u8  be = ROM16(w + 0xBE) & 0xFF;
        if (be != 0xCE && be != 0xCF) {
            out("%07lX: end (free space)\n", (unsigned long)off);
            break;
        }
        char title[13];
        for (int i = 0; i < 12; i += 2) {
            u16 v = ROM16(w + 0xA0 + i);
            title[i] = v & 0xFF;
            title[i + 1] = v >> 8;
        }
        sanitize(title, 12);
        out("%07lX %5luK %s\n", (unsigned long)off,
            (unsigned long)b8 * 32, title);
        if (be == 0xCF || b8 == 0) { out("(last entry)\n"); break; }
        off += (u32)b8 * 0x8000u;
    }
    ezSetRomPage(PAGE_LOWER);
    waitKey();
}

/* ---- Flash write test ---------------------------------------------------
 * Uses the same commands as the EZLoader's own routines for this cart
 * (chip type 0, subtype 2: erase IWRAM 0x030010C0, program 0x03002094):
 *   erase:   0x20, 0xD0 -> poll status until 0x80 -> 0xFF
 *   program: 0x40, data -> poll status until 0x80 ... -> 0xFF
 * Unlike the loader, every wait has a timeout and errors are reported.
 */
/* Test area: a 6MB run of blank (0xFF) padding inside Pokemon Sapphire
 * (cart 0x32A0000-0x38DFFFF in rom_upper.bin). The test leaves it 0xFF
 * again, so the game is byte-for-byte unchanged. GBA address 0x0948xxxx
 * is well away from the CPLD registers at 0x0988xxxx and above. */
#define TEST_PAGE    PAGE_UPPER
#define TEST_AREA    0x01400000u   /* window offset; cart offset 0x03400000   */
#define TEST_AREALEN 0x00100000u   /* 1MB that must be blank before testing   */
#define TEST_BLOCK   0x01480000u   /* 64KB test block; cart offset 0x03480000 */
#define BLOCK_SIZE   0x00010000u

/*
 * Chip interleave (found by write test 2026-12-05, matches EZLoader erase
 * at IWRAM 0x030010C0): within each 32KB of the GBA window, the four 8KB
 * stripes come from four different flash chips (window offset bits 13-14
 * pick the chip). One chip's 64KB erase block therefore covers a 256KB,
 * 256KB-aligned "erase unit" of the window, and every erase / read-array
 * command must be sent to all four chips: unit + 0, +0x2000, +0x4000, +0x6000.
 */
#define STRIPE      0x2000u
#define NCHIPS      4
#define ERASE_UNIT  0x40000u

static u16 g_buf[32768];   /* 64KB scratch (ROM dump chunks / test pattern) */

static bool allFF(u32 off, u32 len)
{
    for (u32 i = 0; i < len; i += 2)
        if (ROM16(off + i) != 0xFFFF) return false;
    return true;
}

/* Wait for status bit 7 (ready). Returns false on timeout. */
static bool flashWaitReady(u32 off, u16 *status)
{
    for (u32 i = 0; i < 40000000u; i++) {
        u16 s = ROM16(off);
        if (s & 0x80) { *status = s; return true; }
    }
    *status = ROM16(off);
    return false;
}

static bool flashCheckDone(u32 off, const char *what)
{
    u16 st;
    bool ready = flashWaitReady(off, &st);
    if (!ready || (st & 0xFF) != 0x80) {
        out("%s FAILED @%08lX\n status %04X%s\n", what,
            (unsigned long)(0x08000000u + off), st, ready ? "" : " (timeout)");
        ROM16(off) = 0x0050;   /* clear status register */
        ROM16(off) = 0x00FF;   /* back to read-array    */
        return false;
    }
    return true;
}

/* Put all four chips back in read-array mode around window offset off.
 * Needs write-enable on (the CPLD blocks commands otherwise). */
static void flashReadArrayAll(u32 off)
{
    u32 base = off & ~(4 * STRIPE - 1);
    for (int c = 0; c < NCHIPS; c++)
        ROM16(base + c * STRIPE) = 0x00FF;
}

/* Erase the 256KB erase unit containing off (one 64KB block in each chip). */
static bool flashEraseUnit(u32 off)
{
    u32 base = off & ~(ERASE_UNIT - 1);
    bool ok = true;
    for (int c = 0; c < NCHIPS; c++) {
        ROM16(base + c * STRIPE) = 0x0020;
        ROM16(base + c * STRIPE) = 0x00D0;
    }
    for (int c = 0; c < NCHIPS; c++)
        if (!flashCheckDone(base + c * STRIPE, "Erase")) ok = false;
    flashReadArrayAll(base);
    return ok;
}

static bool flashProgramWords(u32 off, const u16 *src, u32 words)
{
    bool ok = true;
    for (u32 i = 0; i < words; i++) {
        u32 a = off + i * 2;
        ROM16(a) = 0x0040;
        ROM16(a) = src[i];
        if (!flashCheckDone(a, "Program")) { ok = false; break; }
    }
    /* Every chip touched is now in status mode; reset all of them. */
    for (u32 o = off & ~(4 * STRIPE - 1); o < off + words * 2; o += 4 * STRIPE)
        flashReadArrayAll(o);
    return ok;
}

/* ---- Programming a whole 256KB erase unit ----------------------------
 * Word programming (40, data, poll) works on every chip type. For the chip
 * type these carts have (loader header BB = 0, BF bits 0-2 = 2) the
 * EZLoader instead programs 256-byte chunks: 41 to the chunk, its 128 data
 * words, 0E, D0, poll for 0x80, FF. A chunk lies inside one chip's 8KB
 * stripe, so a chunk is started on all four chips before polling any:
 * the chips program in parallel. If that ever fails, the unit is erased
 * again and written word by word, and word mode is used from then on. */
#define BUF_BYTES 256u

static int g_bufMode = -1;                /* -1 unknown, 0 word, 1 buffered */

static bool bufferedOK(void)
{
    if (g_bufMode < 0) {
        u16 page = g_curPage;
        u8 bb = cartByte(0xBB), bf = cartByte(0xBF);
        if (page != 0xFFFF && page != g_curPage) ezSetRomPage(page);
        g_bufMode = (bb == 0 && (bf & 7) == 2) ? 1 : 0;
        logOnly("loader chip type %02X/%02X: %s programming\n", bb, bf,
                g_bufMode ? "buffered" : "word");
    }
    return g_bufMode == 1;
}

/* w = window offset of an erased unit, d = its 256KB of data. */
static bool programUnitWords(u32 w, const u16 *d)
{
    bool ok = true;
    for (u32 i = 0; i < ERASE_UNIT / 2 && ok; i++) {
        if (d[i] == 0xFFFF) continue;              /* erased already */
        u32 a = w + i * 2;
        ROM16(a) = 0x0040;
        ROM16(a) = d[i];
        if (!flashCheckDone(a, "Program")) ok = false;
    }
    for (u32 g = 0; g < ERASE_UNIT; g += 4 * STRIPE) flashReadArrayAll(w + g);
    return ok;
}

static bool programUnitBuffered(u32 w, const u16 *d)
{
    bool ok = true;
    for (u32 row = 0; row < ERASE_UNIT && ok; row += NCHIPS * STRIPE)
        for (u32 q = 0; q < STRIPE && ok; q += BUF_BYTES) {
            bool busy[NCHIPS];
            for (int c = 0; c < NCHIPS; c++) {
                u32 o = row + c * STRIPE + q;      /* offset in the unit */
                const u16 *src = d + o / 2;
                busy[c] = false;
                for (u32 k = 0; k < BUF_BYTES / 2; k++)
                    if (src[k] != 0xFFFF) { busy[c] = true; break; }
                if (!busy[c]) continue;            /* blank chunk */
                ROM16(w + o) = 0x0041;
                for (u32 k = 0; k < BUF_BYTES / 2; k++) ROM16(w + o + k * 2) = src[k];
                ROM16(w + o) = 0x000E;
                ROM16(w + o) = 0x00D0;
            }
            for (int c = 0; c < NCHIPS; c++) {     /* wait for every chip started */
                if (!busy[c]) continue;
                u32 a = w + row + c * STRIPE + q;
                if (!flashCheckDone(a, "Buffered program")) ok = false;
                ROM16(a) = 0x00FF;
            }
        }
    for (u32 g = 0; g < ERASE_UNIT; g += 4 * STRIPE) flashReadArrayAll(w + g);
    if (!ok) return false;
    for (u32 i = 0; i < ERASE_UNIT / 2; i++)
        if (ROM16(w + i * 2) != d[i]) {
            out("Buffered write: wrong data\n @window %07lX\n", (unsigned long)(w + i * 2));
            return false;
        }
    return true;
}

/* Program an erased unit (window offset w). Write-enable on. */
static bool programUnit(u32 w, const u16 *d)
{
    if (bufferedOK()) {
        if (programUnitBuffered(w, d)) return true;
        out("Buffered write failed; redoing\nthis unit word by word.\n");
        g_bufMode = 0;
        if (!flashEraseUnit(w)) return false;
    }
    return programUnitWords(w, d);
}

/* Test-pattern word for window offset o inside the test block. */
static u16 testPattern(u32 o)
{
    u32 i = (o - TEST_BLOCK) / 2;
    return (u16)(i * 0x9E37u + 0x1234u);
}

/* True if the test area is blank, apart from leftover test pattern
 * from an earlier interrupted/failed test inside the test block. */
static bool testAreaClean(u32 *leftover)
{
    *leftover = 0;
    for (u32 o = TEST_AREA; o < TEST_AREA + TEST_AREALEN; o += 2) {
        u16 v = ROM16(o);
        if (v == 0xFFFF) continue;
        if (o >= TEST_BLOCK && o < TEST_BLOCK + BLOCK_SIZE && v == testPattern(o)) {
            (*leftover)++;
            continue;
        }
        out(" unexpected %04X @cart %07lX\n", v,
            (unsigned long)(0x2000000u + o));
        return false;
    }
    return true;
}

static void actionTestWrite(void)
{
    consoleClear();
    printf("\n=== Flash write test v2 ===\n"
           "Erases one 256KB erase unit\n(cart 0x3480000, blank space\n"
           "in Sapphire), writes a 64KB\npattern, checks it, then\n"
           "erases the unit again.\n\n"
           "Power-cycle the DS before\nrunning this.\n");
    if (!confirmWrite("Run the write test?")) return;

    consoleClear();
    out("\n=== Flash write test v2 ===\n");
    bool pass = false;
    u32 leftover;

    for (u32 i = 0; i < 32768; i++)
        g_buf[i] = (u16)(i * 0x9E37u + 0x1234u);

    ezSetRomPage(TEST_PAGE);
    ezWriteEnable(true);
    /* Recover chips left in status mode by an earlier test. */
    flashReadArrayAll(TEST_BLOCK);
    flashReadArrayAll(TEST_BLOCK + 4 * STRIPE);

    out("Checking 1MB test area...\n");
    if (!testAreaClean(&leftover)) {
        out("NOT blank - aborted, nothing\nwritten.\n");
        goto off;
    }
    if (leftover)
        out(" blank, plus %lu words of old\n test pattern (will be erased)\n",
            (unsigned long)leftover);
    else
        out(" blank\n");

    out("1. Erase 256KB unit (4 chips)\n");
    if (!flashEraseUnit(TEST_BLOCK)) goto off;
    if (!allFF(TEST_BLOCK & ~(ERASE_UNIT - 1), ERASE_UNIT)) {
        out(" not blank after erase!\n");
        goto off;
    }
    out(" OK\n");

    out("2. Program 64KB pattern\n");
    if (!flashProgramWords(TEST_BLOCK, g_buf, 32768)) goto off;
    u32 bad = 0, firstBad = 0;
    for (u32 i = 0; i < 32768; i++) {
        if (ROM16(TEST_BLOCK + i * 2) != g_buf[i]) {
            if (!bad) firstBad = i;
            bad++;
        }
    }
    if (bad) {
        out(" VERIFY FAILED: %lu bad words\n first @+%05lX: got %04X want %04X\n",
            (unsigned long)bad, (unsigned long)firstBad * 2,
            ROM16(TEST_BLOCK + firstBad * 2), g_buf[firstBad]);
        /* still erase below to put the block back */
    } else {
        out(" OK, pattern verified\n");
    }

    out("3. Erase unit again\n");
    if (!flashEraseUnit(TEST_BLOCK)) goto off;
    out(" OK\n");

    out("4. Check 1MB area blank again\n");
    if (!allFF(TEST_AREA, TEST_AREALEN)) {
        out(" NOT blank! Something else was\n written. Do a fresh upper dump.\n");
        goto off;
    }
    out(" OK\n");
    pass = (bad == 0);

off:
    flashReadArrayAll(TEST_BLOCK);
    flashReadArrayAll(TEST_BLOCK + 4 * STRIPE);
    ezWriteEnable(false);
    ezSetRomPage(PAGE_LOWER);
    out("\nRESULT: %s\n", pass ? "PASS" : "FAIL");
    waitKey();
}

/* ---- Add game to end of chain -------------------------------------------
 * Entry header format, copied from the EZ Client's entries on this cart:
 *   B5 = C0, B8-B9 = size in 32KB units, BA = save size (4KB units),
 *   BB = 00, BC = 03, BD = header checksum, BE = CF (last) / CE, BF = 00.
 * The new entry gets BA = 0 (no save slot) and games that save are refused
 * for now: the loader derives each game's save-RAM page from the BA values
 * and the SRAM size is not known yet, so a save slot could land on an
 * existing game's save.
 */
typedef struct {
    u32  off, size;      /* cart offset, bytes (from header B8)            */
    u8   ba, be;         /* save pages (4KB), chain marker                 */
    char title[13];
} Entry;

#define MAX_ENTRIES 64
static Entry g_ent[MAX_ENTRIES];

static bool writeFile(const char *path, const void *data, size_t len);
static void loadUnit(u32 unit);
static bool rewriteUnit(u32 unit, bool backup);
static int  loadNames(char names[][31 + 1], int max);
static bool writeNameTable(char names[][31 + 1], int n);
static int  loadEntries(void);
static u32  saveUsedPages(void);
static void sramFillPages(int first, int count, u8 v);

#define GAMES_DIR "/ezf2"
#define MAX_FILES 24

static u16 g_unit[ERASE_UNIT / 2];   /* one 256KB erase unit */

/* Files in dir ending in ext (case-insensitive, ext includes the dot). */
static int listFiles(const char *dir, const char *ext, char names[][64])
{
    int n = 0;
    size_t el = strlen(ext);
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < MAX_FILES) {
        size_t len = strlen(e->d_name);
        if (len > el && len < 64 && strcasecmp(e->d_name + len - el, ext) == 0)
            strcpy(names[n++], e->d_name);
    }
    closedir(d);
    return n;
}

static int listGbaFiles(char names[][64])
{
    return listFiles(GAMES_DIR, ".gba", names);
}

static int pickFileT(const char *title, char names[][64], int n)
{
    int sel = 0;
    for (;;) {
        consoleClear();
        printf("%s\n\n", title);
        for (int i = 0; i < n; i++)
            printf("%c %.29s\n", i == sel ? '>' : ' ', names[i]);
        printf("\nA = choose, B = cancel\n");
        for (;;) {
            swiWaitForVBlank();
            scanKeys();
            u32 k = keysDown();
            if (k & KEY_UP)   { sel = (sel + n - 1) % n; break; }
            if (k & KEY_DOWN) { sel = (sel + 1) % n; break; }
            if (k & KEY_A) return sel;
            if (k & KEY_B) return -1;
        }
    }
}

/* Scan the whole file for the Nintendo save-library ID strings. *ver gets
 * the three digits after it (e.g. 124 for "EEPROM_V124"), or 0. */
static const char *findSaveType(FILE *f, int *ver)
{
    *ver = 0;
    static const char *ids[] = { "EEPROM_V", "SRAM_F_V", "SRAM_V",
                                 "FLASH1M_V", "FLASH512_V", "FLASH_V" };
    u8 *buf = (u8 *)g_unit;
    const size_t CH = sizeof g_unit - 16;
    size_t keep = 0;
    fseek(f, 0, SEEK_SET);
    for (;;) {
        size_t got = fread(buf + keep, 1, CH, f);
        size_t len = keep + got;
        for (size_t i = 0; i + 10 <= len; i++) {
            u8 c = buf[i];
            if (c != 'E' && c != 'S' && c != 'F') continue;
            for (unsigned t = 0; t < sizeof ids / sizeof ids[0]; t++) {
                size_t L = strlen(ids[t]);
                if (i + L <= len && memcmp(buf + i, ids[t], L) == 0) {
                    const u8 *d = buf + i + L;
                    if (i + L + 3 <= len && d[0] >= '0' && d[0] <= '9' &&
                        d[1] >= '0' && d[1] <= '9' && d[2] >= '0' && d[2] <= '9')
                        *ver = (d[0] - '0') * 100 + (d[1] - '0') * 10 + (d[2] - '0');
                    return ids[t];
                }
            }
        }
        if (got == 0) return NULL;
        keep = len < 16 ? len : 16;
        memmove(buf, buf + len - keep, keep);
    }
}

#define WRITE_JOURNAL OUTDIR "/writing.txt"

/* Find an EEPROM game's save routines and build the patches that move its
 * save to SRAM (see eeprom.c). Returns 0 if not possible. */
static int buildEepromPatches(FILE *f, int ver, F1mPatch *p, int max)
{
    static EepScan sc;
    u8 *buf = (u8 *)g_unit;
    eepInit(&sc, ver);
    out("Looking for its save code...\n");
    for (u32 pos = 0;; pos += sizeof g_unit - EEP_OVERLAP) {
        fseek(f, pos, SEEK_SET);
        size_t got = fread(buf, 1, sizeof g_unit, f);
        bool last = got < sizeof g_unit;
        eepScanChunk(&sc, buf, (u32)got, pos, last);
        if (last) break;
    }
    const char *err = "?";
    int n = eepBuild(&sc, p, max, &err);
    if (n) {
        for (int i = 0; i < sc.nrd; i++)
            out(" patched @%06lX/%06lX\n", (unsigned long)sc.rd[i], (unsigned long)sc.wr[i]);
    } else {
        out("Unknown EEPROM_V%d save code\n (%s);\nnot supported.\n", ver, err);
    }
    return n;
}

/* Find a FLASH1M game's save code in the file and build the patches that
 * point it at save page `page` (see flash1m.c). Returns 0 if not possible. */
static int buildFlash1mPatches(FILE *f, u8 page, F1mPatch *p)
{
    u8 *buf = (u8 *)g_unit;
    out("Looking for its save code...\n");
    for (u32 pos = 0;; pos += sizeof g_unit - F1M_ANCHOR_LEN) {
        fseek(f, pos, SEEK_SET);
        size_t got = fread(buf, 1, sizeof g_unit, f);
        long a = got >= F1M_ANCHOR_LEN ? f1mFindAnchor(buf, got) : -1;
        if (a >= 0) {
            u32 A = pos + (u32)a;
            fseek(f, A, SEEK_SET);
            const char *err = "file too short";
            int n = fread(buf, 1, F1M_SPAN, f) == F1M_SPAN ? f1mBuild(buf, A, page, p, &err) : 0;
            if (n) out(" patched @%06lX, save page %02X\n", (unsigned long)A, page);
            else out("Unknown FLASH1M save code\n (%s differs);\nnot supported.\n", err);
            return n;
        }
        if (got < sizeof g_unit) break;
    }
    out("FLASH1M save code not found;\nnot supported.\n");
    return 0;
}

/* Find the keypad reads the in-game hotkeys can hook (see hook.c). */
static void scanHookSites(FILE *f, u32 fsize, HookScan *hs)
{
    u8 *buf = (u8 *)g_unit;
    memset(hs, 0, sizeof *hs);
    for (u32 pos = 0;; pos += sizeof g_unit - 2 * HOOK_OVERLAP) {
        fseek(f, pos, SEEK_SET);
        size_t got = fread(buf, 1, sizeof g_unit, f);
        hookScanChunk(hs, buf, (u32)got, pos, fsize);
        if (pos + got >= fsize || got < sizeof g_unit) break;
    }
}

/* Load ezf2/<game>.cht next to the .gba, if there is one. */
static bool loadCheats(const char *gbaName, HookCheats *hc)
{
    char path[112];
    snprintf(path, sizeof path, GAMES_DIR "/%s", gbaName);
    char *dot = strrchr(path, '.');
    if (!dot) return false;
    strcpy(dot, ".cht");
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    static char text[65536];
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = 0;
    hookParseCht(hc, text);
    return true;
}

/* Pick cheats: returns false if cancelled (then none are used). */
static bool pickCheats(HookCheats *hc)
{
    int sel = 0, top = 0;
    const int ROWS = 17;
    for (;;) {
        if (sel < top) top = sel;
        if (sel >= top + ROWS) top = sel - ROWS + 1;
        consoleClear();
        int on = 0;
        for (int i = 0; i < hc->n; i++) on += hc->c[i].on;
        printf("Cheats (%d of %d on)\n\n", on, hc->n);
        for (int i = top; i < hc->n && i < top + ROWS; i++)
            printf(hc->c[i].nrom ? "%c[%c] %.21s (ROM)\n" : "%c[%c] %.27s\n",
                   i == sel ? '>' : ' ', hc->c[i].on ? 'X' : ' ', hc->c[i].name);
        printf("\x1b[19;0H(ROM) = patches the game: always\n on, not turned off by L+R+SEL\n"
               "A = on/off, START = done\nB = no cheats\n");
        for (;;) {
            swiWaitForVBlank();
            scanKeys();
            u32 k = keysDown();
            if (k & KEY_UP)    { sel = (sel + hc->n - 1) % hc->n; break; }
            if (k & KEY_DOWN)  { sel = (sel + 1) % hc->n; break; }
            if (k & KEY_LEFT)  { sel = sel > ROWS ? sel - ROWS : 0; break; }
            if (k & KEY_RIGHT) { sel = sel + ROWS < hc->n ? sel + ROWS : hc->n - 1; break; }
            if (k & KEY_A)     { hc->c[sel].on = !hc->c[sel].on; break; }
            if (k & KEY_START) return true;
            if (k & KEY_B) {
                for (int i = 0; i < hc->n; i++) hc->c[i].on = false;
                return false;
            }
        }
    }
}

/* Copy the part of code (at file offset at, len bytes) that falls in
 * buf = file bytes [bufOff, bufOff + n). */
static void overlayApply(u8 *buf, u32 bufOff, u32 n, const u8 *code, u32 at, u32 len)
{
    u32 a = at > bufOff ? at : bufOff;
    u32 b = at + len < bufOff + n ? at + len : bufOff + n;
    if (a < b) memcpy(buf + (a - bufOff), code + (a - at), b - a);
}

/* Find the last chain entry. Returns false if the chain looks broken. */
static bool findChainEnd(u32 *lastOff, u32 *freeOff)
{
    u32 off = 0;
    for (int n = 0; n < 64 && off < CART_SIZE; n++) {
        ezSetRomPage(off >= ROM_WINDOW ? PAGE_UPPER : PAGE_LOWER);
        u32 w = off & (ROM_WINDOW - 1);
        u16 b8 = ROM16(w + 0xB8);
        u8  be = ROM16(w + 0xBE) & 0xFF;
        if ((be != 0xCE && be != 0xCF) || b8 == 0) break;
        if (be == 0xCF) {
            *lastOff = off;
            *freeOff = off + (u32)b8 * 0x8000u;
            ezSetRomPage(PAGE_LOWER);
            return true;
        }
        off += (u32)b8 * 0x8000u;
    }
    ezSetRomPage(PAGE_LOWER);
    return false;
}

/* ---- Display-name table -------------------------------------------------
 * The EZLoader menu shows names from a table at cart offset 0xFA00 (inside
 * its own block), not the GBA header titles (EZLoader ROM 0x08000704):
 *   repeated records [0x18][len][len bytes of name], then 0xFF (erased).
 * It parses at most 0x500 bytes; names are matched to games by list order.
 * Appending only programs erased (0xFF) bytes, so no erase is needed.
 */
#define NAME_TABLE     0xFA00u
#define NAME_TABLE_MAX 0x4F0u
#define EZ_NAME_MAX       31

static u8 romByte(u32 off)
{
    u16 w = ROM16(off & ~1u);
    return (off & 1) ? (w >> 8) : (w & 0xFF);
}

/* Lower page must be selected. Returns record count; *end = append offset. */
static int readNameTable(u32 *end)
{
    u32 p = NAME_TABLE;
    int n = 0;
    while (p + 2 <= NAME_TABLE + NAME_TABLE_MAX && romByte(p) == 0x18) {
        p += 2 + romByte(p + 1);
        n++;
    }
    *end = p;
    return n;
}

/* Program bytes into erased flash at window offset off (page + write-enable
 * already set). Refuses if any target byte is not 0xFF. */
static bool programErasedBytes(u32 off, const u8 *src, u32 len)
{
    for (u32 o = off; o < off + len; o++)
        if (romByte(o) != 0xFF) {
            out("Target byte @%05lX not blank\n", (unsigned long)o);
            return false;
        }
    bool ok = true;
    for (u32 a = off & ~1u; a < off + len && ok; a += 2) {
        u16 cur = ROM16(a), want = cur;
        if (a >= off)                want = (want & 0xFF00) | src[a - off];
        if (a + 1 < off + len)       want = (want & 0x00FF) | (src[a + 1 - off] << 8);
        if (want == cur) continue;
        ROM16(a) = 0x0040;
        ROM16(a) = want;
        if (!flashCheckDone(a, "Name write")) ok = false;
    }
    flashReadArrayAll(off);
    for (u32 o = 0; o < len && ok; o++)
        if (romByte(off + o) != src[o]) {
            out("Name verify failed @%05lX\n", (unsigned long)(off + o));
            ok = false;
        }
    return ok;
}

/* Walk the chain; returns entry count including the loader, and
 * fills offs[] (cart offsets) for up to max entries. */
static int walkChain(u32 *offs, int max)
{
    u32 off = 0;
    int n = 0;
    while (n < max && off < CART_SIZE) {
        ezSetRomPage(off >= ROM_WINDOW ? PAGE_UPPER : PAGE_LOWER);
        u32 w = off & (ROM_WINDOW - 1);
        u16 b8 = ROM16(w + 0xB8);
        u8  be = ROM16(w + 0xBE) & 0xFF;
        if ((be != 0xCE && be != 0xCF) || b8 == 0) break;
        offs[n++] = off;
        if (be == 0xCF) break;
        off += (u32)b8 * 0x8000u;
    }
    ezSetRomPage(PAGE_LOWER);
    return n;
}

/* Append one name record. Lower page + write-enable must already be set. */
static bool appendName(const char *name)
{
    u32 end;
    readNameTable(&end);
    u8 rec[2 + EZ_NAME_MAX];
    u32 len = strlen(name);
    if (len > EZ_NAME_MAX) len = EZ_NAME_MAX;
    if (end + 2 + len > NAME_TABLE + NAME_TABLE_MAX) {
        out("Name table full.\n");
        return false;
    }
    rec[0] = 0x18;
    rec[1] = (u8)len;
    memcpy(rec + 2, name, len);
    out("Adding name '%.*s'\n", (int)len, name);

    /* Junk after the table (e.g. a name write cut off by power loss) can't
     * be programmed over: rewrite the whole table instead, which clears it. */
    bool blank = true;
    for (u32 o = end; o < end + 2 + len; o++) if (romByte(o) != 0xFF) blank = false;
    if (!blank) {
        out("Junk after the name table:\n");
        for (u32 o = end; o < end + 8; o++) out(" %02X", romByte(o));
        out("\n");
        static char nm[64][EZ_NAME_MAX + 1];
        int n = loadNames(nm, 63);
        snprintf(nm[n], sizeof nm[n], "%.*s", (int)len, name);
        return writeNameTable(nm, n + 1);
    }
    return programErasedBytes(end, rec, 2 + len);
}

/* ---- Per-game password table --------------------------------------------
 * EZLoader 0x08000218 reads a config block at 0x08007308 made of
 * (tag, pointer) pairs: 0x52137896 -> splash image, 0xAD326745 -> menu
 * background, 0xAB3D4562 -> password table (words 6-7: image sizes).
 * Without images the EZ Client leaves tag+1 as the pointer (cart #1: table
 * at 0x0800A5C4); with images (cart #2) they sit at 0x08010000 and the
 * table follows them (0x08015BF0). 8 bytes per game; the menu asks for a
 * PASSWORD if the first byte is non-zero (0x08001B84). The EZ Client writes
 * zeros for games without a password; blank flash (0xFF) means "locked".
 */
#define LOADER_SIZE 0x40000u

static u32 romWord(u32 o) { return ROM16(o) | ((u32)ROM16(o + 2) << 16); }

static u32 findPasswordTable(void)
{
    for (u32 o = 0; o + 24 <= 0x10000; o += 4) {
        if (romWord(o) != 0x52137896 || romWord(o + 8) != 0xAD326745 ||
            romWord(o + 16) != 0xAB3D4562) continue;
        u32 p = romWord(o + 20);
        if (p >= 0x08000100 && p < 0x08000000 + LOADER_SIZE) return p - 0x08000000;
    }
    return 0;
}

/* Clear (write 8 zero bytes to) game index g's password slot if it is blank.
 * Lower page + write-enable must be set. */
static bool clearPassword(u32 table, int g)
{
    u32 e = table + (u32)g * 8;
    bool blank = true, zero = true;
    for (int i = 0; i < 8; i++) {
        u8 b = romByte(e + i);
        if (b != 0xFF) blank = false;
        if (b != 0x00) zero = false;
    }
    if (zero) return true;
    if (!blank) {
        out("Game %d has a real password;\n left as is.\n", g + 1);
        return true;
    }
    static const u8 zeros[8] = { 0 };
    out("Clearing password slot %d\n", g + 1);
    return programErasedBytes(e, zeros, 8);
}

/* Give every unnamed game a name from its header title and clear blank
 * password slots. Leaves lower page selected; write-enable must be on. */
static bool repairNames(void)
{
    u32 offs[64];
    int entries = walkChain(offs, 64);
    int games = entries - 1;                 /* entry 0 is the loader */
    ezSetRomPage(PAGE_LOWER);
    u32 end;
    int names = readNameTable(&end);
    out("Games: %d, names: %d\n", games, names);
    if (names > games) {
        static char nm[64][EZ_NAME_MAX + 1];
        loadNames(nm, 64);
        out("Removing %d extra name(s)\n", names - games);
        if (!writeNameTable(nm, games)) return false;
        names = games;
    }
    for (int g = names; g < games; g++) {
        u32 off = offs[g + 1];
        ezSetRomPage(off >= ROM_WINDOW ? PAGE_UPPER : PAGE_LOWER);
        char t[13];
        for (int i = 0; i < 12; i++) t[i] = romByte((off & (ROM_WINDOW - 1)) + 0xA0 + i);
        t[12] = 0;
        for (int i = 11; i >= 0 && (t[i] == ' ' || t[i] == 0); i--) t[i] = 0;
        for (int i = 0; t[i]; i++) if (t[i] < 0x20 || t[i] > 0x7E) t[i] = '?';
        ezSetRomPage(PAGE_LOWER);
        if (!appendName(t[0] ? t : "Untitled")) return false;
    }

    u32 pw = findPasswordTable();
    if (!pw) { out("Password table not found.\n"); return false; }
    for (int g = 0; g < games; g++)
        if (!clearPassword(pw, g)) return false;
    return true;
}

static void actionRepairNames(void)
{
    consoleClear();
    printf("\n=== Repair game list ===\n"
           "Adds menu names for games that\nhave none (uses header title)\n"
           "and clears blank password\nslots. Only fills blank bytes\n"
           "in the EZLoader tables.\n");
    if (!confirmWrite("Run the repair?")) return;
    consoleClear();
    out("\n=== Repair game list ===\n");
    ezSetRomPage(PAGE_LOWER);
    ezWriteEnable(true);
    bool ok = repairNames();
    ezWriteEnable(false);
    ezSetRomPage(PAGE_LOWER);
    out(ok ? "DONE\n" : "FAILED\n");
    waitKey();
}

/* Menu name from a file name: "Game (USA, Europe) [!].gba" -> "Game". */
static void menuName(const char *file, char *nm)
{
    snprintf(nm, EZ_NAME_MAX + 1, "%s", file);
    char *dot = strrchr(nm, '.');
    if (dot) *dot = 0;
    for (char *t = nm; *t; t++)
        if (t > nm && t[-1] == ' ' && (*t == '(' || *t == '[')) { t[-1] = 0; break; }
    for (int i = 0; nm[i]; i++) if (nm[i] < 0x20 || nm[i] > 0x7E) nm[i] = '?';
}

/* The game's bytes as they go on the cart, for file offsets [fileOff,
 * fileOff + n): file data (0xFF past its end), save patches, hotkey code. */
static bool fillGame(u8 *buf, FILE *f, u32 fsize, u32 wsize, u32 fileOff, u32 n,
                     const F1mPatch *p, int np, const u8 *code, u32 at, u32 len)
{
    memset(buf, 0xFF, n);
    if (fileOff < fsize) {
        u32 m = n < fsize - fileOff ? n : fsize - fileOff;
        fseek(f, fileOff, SEEK_SET);
        if (fread(buf, 1, m, f) != m) { out("SD read error.\n"); return false; }
    }
    if (fileOff < wsize) {
        f1mApply(p, np, buf, fileOff, n);
        overlayApply(buf, fileOff, n, code, at, len);
    }
    return true;
}

/* Rewrite a game already on the cart (cart range [start, end), same size)
 * in place, e.g. with different cheats. Only erase units whose content
 * changes are rewritten; other games sharing a unit keep their bytes. Each
 * unit is backed up to SD before it is erased, and a journal names the unit
 * being rewritten: if power is lost, the next update of this game takes
 * that unit's other bytes from the SD backup instead of the damaged flash. */
#define UPDATE_JOURNAL OUTDIR "/updating.txt"

static bool updateGame(FILE *f, u32 fsize, u32 wsize, u32 start, u32 end, const u8 *hdr,
                       const F1mPatch *p, int np, const u8 *code, u32 at, u32 len)
{
    unsigned long jUnit = 0;
    FILE *jf = fopen(UPDATE_JOURNAL, "r");
    if (jf) {
        if (fscanf(jf, "unit=%lx", &jUnit) != 1) jUnit = 0;
        fclose(jf);
    }
    /* Units in order, but an interrupted one first, so the journal never
     * names another unit while that one is still damaged. */
    static u32 order[CART_SIZE / ERASE_UNIT];
    int nu = 0;
    u32 first = start & ~(ERASE_UNIT - 1);
    if (jUnit && (jUnit & (ERASE_UNIT - 1)) == 0 && jUnit >= first && jUnit < end)
        order[nu++] = (u32)jUnit;
    else
        jUnit = 0;
    for (u32 cu = first; cu < end; cu += ERASE_UNIT)
        if (cu != jUnit) order[nu++] = cu;

    u8 *ub = (u8 *)g_unit;
    int changed = 0;
    bool ok = true;
    ezWriteEnable(true);
    for (int k = 0; k < nu && ok; k++) {
        u32 cu = order[k];
        printf("\x1b[20;0H unit %07lX: check   ", (unsigned long)cu);
        loadUnit(cu);
        if (jUnit && cu == jUnit) {
            char bpath[64];
            snprintf(bpath, sizeof bpath, OUTDIR "/unit_%07lX.bin", (unsigned long)cu);
            FILE *bf = fopen(bpath, "rb");
            bool got = bf && fread(g_unit, 1, ERASE_UNIT, bf) == ERASE_UNIT;
            if (bf) fclose(bf);
            if (!got) { out("\nCan't read %s;\nnothing erased.\n", bpath); ok = false; break; }
            out("\nUnit %07lX: earlier update was\n interrupted; using SD backup.\n", (unsigned long)cu);
        }
        u32 from = cu < start ? start : cu;
        u32 to = cu + ERASE_UNIT < end ? cu + ERASE_UNIT : end;
        if (!fillGame(ub + (from - cu), f, fsize, wsize, from - start, to - from,
                      p, np, code, at, len)) { ok = false; break; }
        if (start >= cu && start < cu + ERASE_UNIT) memcpy(ub + (start - cu), hdr, 0xC0);

        bool same = true;
        for (u32 i = 0; i < ERASE_UNIT / 2 && same; i++)
            if (cartRead16(cu + i * 2) != g_unit[i]) same = false;
        if (same) continue;

        /* The backup must not overwrite a good one from an interrupted run. */
        bool backup = !(jUnit && cu == jUnit);
        if (backup) {
            FILE *w = fopen(UPDATE_JOURNAL, "w");
            bool jok = w && fprintf(w, "unit=%07lX\n", (unsigned long)cu) > 0;
            if (w && fclose(w) != 0) jok = false;
            if (!jok) { out("\nCouldn't write " UPDATE_JOURNAL ";\nnothing erased.\n"); ok = false; break; }
        }
        printf("\x1b[20;0H unit %07lX: rewrite ", (unsigned long)cu);
        logOnly("  update: rewriting unit %07lX\n", (unsigned long)cu);
        ok = rewriteUnit(cu, backup);
        if (ok) { remove(UPDATE_JOURNAL); jUnit = 0; changed++; }
    }
    ezWriteEnable(false);
    ezSetRomPage(PAGE_LOWER);
    printf("\n");
    if (ok) out("%d unit%s rewritten.\n", changed, changed == 1 ? "" : "s");
    return ok;
}

static void actionAddGame(void)
{
    consoleClear();
    if (!g_fat) { out("No SD access.\n"); waitKey(); return; }

    static char names[MAX_FILES][64];
    int n = listGbaFiles(names);
    if (n == 0) {
        printf("\nNo .gba files found.\nCopy a game to " GAMES_DIR "/ on\nthe SD card.\n");
        waitKey();
        return;
    }
    int pick = pickFileT("Pick a game (" GAMES_DIR "/*.gba)", names, n);
    if (pick < 0) return;

    char path[96];
    snprintf(path, sizeof path, GAMES_DIR "/%s", names[pick]);
    consoleClear();
    out("\n=== Add game ===\n%s\n", names[pick]);

    FILE *f = fopen(path, "rb");
    if (!f) { out("Can't open file.\n"); waitKey(); return; }
    fseek(f, 0, SEEK_END);
    u32 fsize = (u32)ftell(f);

    u8 hdr[0xC0];
    fseek(f, 0, SEEK_SET);
    if (fsize < 0xC0 || fread(hdr, 1, 0xC0, f) != 0xC0) {
        out("File too small.\n"); fclose(f); waitKey(); return;
    }
    u8 chk = 0;
    for (int i = 0xA0; i <= 0xBC; i++) chk -= hdr[i];
    chk -= 0x19;
    if (chk != hdr[0xBD] || hdr[0xB2] != 0x96) {
        out("Not a valid GBA ROM header.\n"); fclose(f); waitKey(); return;
    }
    char title[13];
    memcpy(title, &hdr[0xA0], 12);
    sanitize(title, 12);
    out("Title '%s', %lu KB\n", title, (unsigned long)(fsize >> 10));

    /* Already on the cart (same menu name and header title)? Then offer to
     * update that copy in place: e.g. new cheats without a second copy. */
    char nm[EZ_NAME_MAX + 1];
    menuName(names[pick], nm);
    int upd = -1;                        /* chain entry to update */
    Entry old;
    u32 oldPage = 0;                     /* its first save page */
    {
        static char cn[MAX_ENTRIES][EZ_NAME_MAX + 1];
        int ne = loadEntries();
        int nn = loadNames(cn, MAX_ENTRIES);
        char t[13];
        memcpy(t, title, sizeof t);
        for (int i = 11; i >= 0 && t[i] == ' '; i--) t[i] = 0;
        int copies = 0;
        for (int i = 0; nn == ne - 1 && i < nn; i++)
            if (strcmp(cn[i], nm) == 0 && strcmp(g_ent[i + 1].title, t) == 0)
                if (copies++ == 0) upd = i + 1;
        if (upd > 0) {
            old = g_ent[upd];
            for (int i = 0; i < upd; i++) oldPage += g_ent[i].ba;
            printf("\nAlready on the cart%s\n (at %07lX).\n"
                   " A = update that copy (keeps\n     its save and place)\n"
                   " X = add another copy\n B = cancel\n",
                   copies > 1 ? ", more than\n once; first copy" : "", (unsigned long)old.off);
            for (;;) {
                swiWaitForVBlank();
                scanKeys();
                u32 k = keysDown();
                if (k & KEY_A) break;
                if (k & KEY_X) { upd = -1; break; }
                if (k & KEY_B) { fclose(f); return; }
            }
            consoleClear();
            out("\n=== %s game ===\n%s\n", upd > 0 ? "Update" : "Add", names[pick]);
            if (upd > 0) out("Updating the copy at %07lX\n", (unsigned long)old.off);
        }
    }

    out("Checking save type...\n");
    int saveVer;
    const char *save = findSaveType(f, &saveVer);
    u8 ba = 0;                         /* save size in 4KB SRAM pages */
    if (!save) {
        out(" no save\n");
    } else if (strncmp(save, "SRAM", 4) == 0) {
        ba = 8;                        /* 32KB SRAM: native */
    } else if (strcmp(save, "FLASH_V") == 0 || strcmp(save, "FLASH512_V") == 0) {
        ba = 16;                       /* 64KB flash: cart emulates it */
    } else if (strcmp(save, "FLASH1M_V") == 0) {
        ba = 32;                       /* 128KB flash: patched, see flash1m.c */
    } else if (strcmp(save, "EEPROM_V") == 0) {
        ba = EEP_PAGES;                /* EEPROM: patched, see eeprom.c */
    } else {
        out("Save type %s%d needs a\npatch that isn't built yet.\n", save, saveVer);
        fclose(f); waitKey(); return;
    }
    if (save) out(" %s%d: %d KB save\n", save, saveVer, ba * 4);
    if (upd > 0 && ba != old.ba) {
        out("The copy on the cart has a\n%d KB save area, this needs\n%d KB: can't update in place.\n",
            old.ba * 4, ba * 4);
        fclose(f); waitKey(); return;
    }
    u32 usedPages = upd > 0 ? oldPage : saveUsedPages();   /* this game's first save page */
    if (upd < 0 && usedPages + ba > 128) {
        out("Not enough SAVE memory:\n %lu KB free, game needs %d KB.\n"
            "Delete a game that saves\nfirst.\n",
            (unsigned long)(128 - (usedPages > 128 ? 128 : usedPages)) * 4, ba * 4);
        fclose(f); waitKey(); return;
    }
    static F1mPatch f1m[2 * EEP_MAX + EEP_MAX + 2 * HOOK_MAX_SITES + HOOK_MAX_ROM];   /* >= F1M_MAX */
    int nf1m = 0;
    if (ba == 32) {
        nf1m = buildFlash1mPatches(f, (u8)usedPages, f1m);
        if (!nf1m) { fclose(f); waitKey(); return; }
    } else if (save && strcmp(save, "EEPROM_V") == 0) {
        nf1m = buildEepromPatches(f, saveVer, f1m, sizeof f1m / sizeof f1m[0]);
        if (!nf1m) { fclose(f); waitKey(); return; }
    }

    /* In-game hotkeys (optional). */
    static HookScan hs;
    static HookCheats hc;
    static u8 hookCode[0x400 + HOOK_CHEAT_BYTES + HOOK_MAX_SITES * 0x24];
    u32 wsize = fsize, hookAt = 0, hookLen = 0;
    out("Looking for keypad reads...\n");
    scanHookSites(f, fsize, &hs);
    out(" %d hookable, %d not\n", hs.n, hs.skipped);
    if (hs.n) {
        bool haveCht = loadCheats(names[pick], &hc);
        if (!haveCht) memset(&hc, 0, sizeof hc);
        if (haveCht) out(" cheat file: %d cheats%s\n", hc.n,
                         hc.badLines ? " (some lines skipped)" : "");
        if (haveCht && hc.unsupported)
            out(" %d cheat%s left out: code\n type not supported\n", hc.unsupported,
                hc.unsupported == 1 ? "" : "s");
        printf("\nIn-game hotkeys:\n R+A+B+SELECT+START: EZ menu\n");
        if (hc.n) printf(" L+R+START / L+R+SELECT:\n   cheats on / off\n");
        if (confirm("Add the hotkeys?")) {
            if (hc.n) {
                pickCheats(&hc);
                consoleClear();
                out("\n=== Add game ===\n%s\n", names[pick]);
            }
            hookLen = hookSize(&hs, &hc);
            u32 tl = fsize < 0x10000 ? fsize : 0x10000;
            u8 *tail = (u8 *)g_unit;
            fseek(f, fsize - tl, SEEK_SET);
            if (fread(tail, 1, tl, f) != tl) tl = 0;
            hookAt = hookPlace(tail, tl, fsize, hookLen, &wsize);
            int np = hookAt ? hookBuild(&hs, &hc, true, hookAt, hookCode,
                                        f1m + nf1m, (int)(sizeof f1m / sizeof f1m[0]) - nf1m) : 0;
            if (!np) {
                out("Hotkeys don't fit; game\nwritten without them.\n");
                hookLen = 0; wsize = fsize;
            } else {
                int on = 0;
                for (int i = 0; i < hc.n; i++) on += hc.c[i].on;
                nf1m += np;
                int nr = hookRomPatches(&hc, fsize, f1m + nf1m, (int)(sizeof f1m / sizeof f1m[0]) - nf1m);
                if (nr < 0) {
                    out("A cheat's ROM patch is outside\nthe game; ROM patches skipped.\n");
                    nr = 0;
                }
                nf1m += nr;
                if (nr) out(" %d ROM patch%s from cheats\n", nr, nr == 1 ? "" : "es");
                out(" hotkeys: %d hooks, %d cheats,\n code @%06lX%s\n", hs.n, on,
                    (unsigned long)hookAt, wsize > fsize ? " (appended)" : "");
                for (int i = 0; i < hs.n; i++)
                    logOnly("  hook site %06lX r%d\n", (unsigned long)hs.site[i].off, hs.site[i].rn);
            }
        }
    }

    if (upd > 0) {
        u32 units = (wsize + 0x7FFF) / 0x8000;
        if (units * 0x8000 != old.size) {
            out("New version is %lu KB, the\ncart copy %lu KB: can't update\nin place. Delete the old copy\nand write it again.\n",
                (unsigned long)(units * 32), (unsigned long)(old.size >> 10));
            fclose(f); waitKey(); return;
        }
        if (!confirmWrite("Update the game on the cart?")) { fclose(f); return; }
        hdr[0xB5] = 0xC0;
        hdr[0xB8] = units & 0xFF;
        hdr[0xB9] = units >> 8;
        hdr[0xBA] = ba;
        hdr[0xBB] = 0x00;
        hdr[0xBC] = 0x03;
        chk = 0;
        for (int i = 0xA0; i <= 0xBC; i++) chk -= hdr[i];
        hdr[0xBD] = (u8)(chk - 0x19);
        hdr[0xBE] = old.be;        /* keeps its place in the chain */
        hdr[0xBF] = 0x00;
        consoleClear();
        out("\n=== Updating %s ===\n", title);
        bool ok = updateGame(f, fsize, wsize, old.off, old.off + old.size, hdr,
                             f1m, nf1m, hookCode, hookAt, hookLen);
        fclose(f);
        out(ok ? "\nDONE. The save was kept.\n"
               : "\nFAILED - see above. Run the\nupdate again; it picks up where\nit stopped.\n");
        waitKey();
        return;
    }

    u32 lastOff, start;
    if (!findChainEnd(&lastOff, &start)) {
        out("Couldn't read the game list.\n"); fclose(f); waitKey(); return;
    }
    u32 units = (wsize + 0x7FFF) / 0x8000;
    u32 end = start + units * 0x8000;
    out("Write to cart %07lX-%07lX\n", (unsigned long)start, (unsigned long)end);
    if (end > CART_SIZE) {
        out("Doesn't fit: %lu KB free.\n", (unsigned long)((CART_SIZE - start) >> 10));
        fclose(f); waitKey(); return;
    }
    if (!confirmWrite("Write this game to the cart?")) { fclose(f); return; }

    /* Entry header as the EZ Client writes it. */
    hdr[0xB5] = 0xC0;
    hdr[0xB8] = units & 0xFF;
    hdr[0xB9] = units >> 8;
    hdr[0xBA] = ba;            /* save size, 4KB pages */
    hdr[0xBB] = 0x00;
    hdr[0xBC] = 0x03;
    chk = 0;
    for (int i = 0xA0; i <= 0xBC; i++) chk -= hdr[i];
    hdr[0xBD] = (u8)(chk - 0x19);
    hdr[0xBE] = 0xCF;          /* new last entry */
    hdr[0xBF] = 0x00;

    consoleClear();
    out("\n=== Writing %s ===\n", title);
    time_t t0 = time(NULL);

    /* Cart offsets. Erase units are 256KB-aligned, so each lies wholly in
     * one 32MB half; a game may run across the boundary (the EZLoader
     * launches by 32KB page, and the EZ Client writes games that way). */
    u8 *ub = (u8 *)g_unit;
    bool ok = true;

    /* A journal file marks a write in progress until the game is linked
     * in. If one for this same spot is left over (power lost mid-write), the
     * flash unit shared with the previous game may have been half-erased:
     * its SD backup from that attempt is then the good copy, and must not be
     * overwritten by whatever is in flash now. Everything after the previous
     * game is simply written again (it was never linked into the list). */
    bool resume = false;
    FILE *jf = fopen(WRITE_JOURNAL, "r");
    if (jf) {
        unsigned long js = 0;
        resume = fscanf(jf, "start=%lx", &js) == 1 && js == start;
        fclose(jf);
        out(resume ? "Earlier write here was\ninterrupted; redoing it.\n"
                   : "(old interrupted-write note\n for another spot ignored)\n");
    }
    char jtext[32];
    int jlen = snprintf(jtext, sizeof jtext, "start=%07lX\n", (unsigned long)start);

    for (u32 cu = start & ~(ERASE_UNIT - 1); cu < end && ok; cu += ERASE_UNIT) {
        ezSetRomPage(cu >= ROM_WINDOW ? PAGE_UPPER : PAGE_LOWER);
        ezWriteEnable(true);
        u32 unit = cu & (ROM_WINDOW - 1);       /* window offset */

        /* Start from what's in flash (keeps the previous game's tail). */
        for (u32 i = 0; i < ERASE_UNIT / 2; i++) g_unit[i] = ROM16(unit + i * 2);

        /* A unit shared with the previous game: save its original content
         * to SD before erasing, so a failure can't lose that game's tail. */
        if (cu < start) {
            char bpath[64];
            snprintf(bpath, sizeof bpath, OUTDIR "/unit_%07lX.bin", (unsigned long)cu);
            if (resume) {
                static u16 bk[ERASE_UNIT / 2];
                FILE *bf = fopen(bpath, "rb");
                bool got = bf && fread(bk, 1, ERASE_UNIT, bf) == ERASE_UNIT;
                if (bf) fclose(bf);
                if (!got) {
                    out("Can't read %s;\nnothing erased.\n", bpath);
                    ok = false;
                    break;
                }
                u32 bad = 0;
                for (u32 i = 0; i < (start - cu) / 2; i++)
                    if (g_unit[i] != bk[i]) { bad++; g_unit[i] = bk[i]; }
                out("Previous game's tail: %s\n", bad ? "damaged,\n restoring it from SD" : "intact");
            } else if (!writeFile(bpath, g_unit, ERASE_UNIT)) {
                out("Couldn't save unit backup;\nnothing erased.\n");
                ok = false;
                break;
            }
        }
        if (cu == (start & ~(ERASE_UNIT - 1)) && !writeFile(WRITE_JOURNAL, jtext, jlen)) {
            out("Couldn't write " WRITE_JOURNAL ";\nnothing erased.\n");
            ok = false;
            break;
        }

        u32 from = cu < start ? start : cu;               /* new data range */
        u32 to   = cu + ERASE_UNIT;
        if (!fillGame(ub + (from - cu), f, fsize, wsize, from - start, to - from,
                      f1m, nf1m, hookCode, hookAt, hookLen)) { ok = false; break; }
        if (start >= cu && start < cu + ERASE_UNIT)
            memcpy(ub + (start - cu), hdr, 0xC0);

        /* Already right (a retry after a late failure): leave it alone. */
        bool same = true;
        for (u32 i = 0; i < ERASE_UNIT / 2 && same; i++)
            if (ROM16(unit + i * 2) != g_unit[i]) same = false;
        if (same) {
            printf("\x1b[20;0H unit %07lX: already OK", (unsigned long)cu);
            continue;
        }

        printf("\x1b[20;0H unit %07lX: erase   ", (unsigned long)cu);
        if (!flashEraseUnit(unit)) { ok = false; break; }
        printf("\x1b[20;0H unit %07lX: program ", (unsigned long)cu);
        if (!programUnit(unit, g_unit)) { ok = false; break; }
        printf("\x1b[20;0H unit %07lX: verify  ", (unsigned long)cu);
        for (u32 i = 0; i < ERASE_UNIT / 2; i++) {
            if (ROM16(unit + i * 2) != g_unit[i]) {
                out("\nVERIFY FAILED @cart %07lX\n got %04X want %04X\n",
                    (unsigned long)(cu + i * 2), ROM16(unit + i * 2), g_unit[i]);
                ok = false;
                break;
            }
        }
    }
    fclose(f);
    printf("\n");

    if (ok) {
        /* Menu name (from the file name), written before linking: an extra
         * name is harmless, a linked game without one shows as a blank line. */
        ezSetRomPage(PAGE_LOWER);
        if (!repairNames() || !appendName(nm)) {
            out("Name table update failed;\ngame NOT linked into list.\n");
            ok = false;
        }
    }

    if (ok) {
        /* New game's password slot: index = number of games before it. */
        u32 offs[64];
        int games = walkChain(offs, 64) - 1;
        ezSetRomPage(PAGE_LOWER);
        u32 pw = findPasswordTable();
        if (!pw || !clearPassword(pw, games)) {
            out("Password slot update failed;\ngame NOT linked into list.\n");
            ok = false;
        }
    }

    if (ok) {
        /* Link it in: previous last entry's marker CF -> CE (clears 1 bit). */
        ezSetRomPage(lastOff >= ROM_WINDOW ? PAGE_UPPER : PAGE_LOWER);
        u32 m = (lastOff & (ROM_WINDOW - 1)) + 0xBE;
        u16 cur = ROM16(m);
        u16 want = (cur & 0xFF00) | 0x00CE;
        out("Linking into game list...\n");
        if ((cur & 0xFF) != 0xCF || !flashProgramWords(m, &want, 1) || ROM16(m) != want) {
            out("FAILED to update marker\n (now %04X). Game written but\n not in the list.\n", ROM16(m));
            ok = false;
        }
        flashReadArrayAll(m & ~0x7FFFu);
    }

    ezWriteEnable(false);
    ezSetRomPage(PAGE_LOWER);
    if (ok) remove(WRITE_JOURNAL);
    if (ok && ba) {
        out("Clearing its save area\n (pages %02lX-%02lX)\n",
            (unsigned long)usedPages, (unsigned long)(usedPages + ba - 1));
        sramFillPages((int)usedPages, ba, 0xFF);
    }
    if (ok) out("Took %ld s (%s writes).\n", (long)(time(NULL) - t0),
                g_bufMode == 1 ? "buffered" : "word");
    out(ok ? "\nDONE. Run 'Game list' to check,\nthen try it from the EZ menu.\n"
           : "\nFAILED - see above. Back up the\nupper half before retrying.\n");
    waitKey();
}

/* ---- SRAM layout / battery test -----------------------------------------
 * The EZLoader sets the save-RAM page register 0x09C00000 at launch to the
 * running total of the entries' BA values (4KB units), and the EZ Client
 * patches FLASH1M games to write (bank << 4) + C to it themselves (C differs
 * per game: 0x42, 0x60, 0x22 on this cart). This test maps out what the
 * register actually selects. It overwrites SRAM contents (no saves to keep).
 */
#define BATT_SIG     "EZF2BATT"
#define BATT_OFF     0xFF00u

static void ezSetRamPage(u16 v)
{
    ezWriteReg(0x09C00000, v);
}

static void actionSramProbe(void)
{
    consoleClear();
    printf("\n=== SRAM layout test ===\n"
           "Writes a marker under every\nsave-RAM page value (0-255)\n"
           "and records where each lands.\n\nOVERWRITES SAVE MEMORY.\n");
    if (!confirm("Run the SRAM test?")) return;

    consoleClear();
    out("\n=== SRAM layout test ===\n");

    /* Is it RAM? (page 0, offset 0x10) */
    ezSetRamPage(0);
    u8 keep = SRAM8(0x10);
    SRAM8(0x10) = 0x5A;
    bool ram1 = SRAM8(0x10) == 0x5A;
    SRAM8(0x10) = 0xA5;
    bool ram2 = SRAM8(0x10) == 0xA5;
    SRAM8(0x10) = keep;
    out("Writable like RAM: %s\n", (ram1 && ram2) ? "yes" : "NO");

    /* Marker v at offset 0 under page v, in increasing order. */
    for (int v = 0; v < 256; v++) {
        ezSetRamPage((u16)v);
        SRAM8(0) = (u8)v;
        SRAM8(1) = (u8)~v;
    }
    /* Read offsets 0, 0x1000 ... 0xF000 under every page value. */
    logOnly("page: bytes at offset 0x0000,0x1000,...,0xF000\n");
    int distinct = 0;
    for (int v = 0; v < 256; v++) {
        ezSetRamPage((u16)v);
        u8 r[16];
        for (int k = 0; k < 16; k++) r[k] = SRAM8(k * 0x1000);
        if (r[0] == (u8)v && SRAM8(1) == (u8)~v) distinct++;
        logOnly("%02X:", v);
        for (int k = 0; k < 16; k++) logOnly(" %02X", r[k]);
        logOnly("\n");
    }
    out("Pages keeping their own marker:\n %d of 256\n", distinct);

    /* Battery signature on page 0. */
    ezSetRamPage(0);
    for (int i = 0; i < 8; i++) SRAM8(BATT_OFF + i) = BATT_SIG[i];
    out("Battery signature written.\n\nNow switch the DS OFF, wait a\n"
        "few minutes, switch on (DS\nmode) and run Battery check.\n"
        "Don't start GBA mode between.\n");
    out("Full table in " OUTDIR "/log.txt\n");
    waitKey();
}

static void actionBatteryCheck(void)
{
    consoleClear();
    out("\n=== Battery check ===\n");
    ezSetRamPage(0);
    char s[9];
    for (int i = 0; i < 8; i++) s[i] = SRAM8(BATT_OFF + i);
    s[8] = 0;
    bool kept = memcmp(s, BATT_SIG, 8) == 0;
    for (int i = 0; i < 8; i++) if (s[i] < 0x20 || s[i] > 0x7E) s[i] = '.';
    out("Read: '%s'\n", s);
    out(kept ? "SRAM KEPT its data while off:\nbattery is OK.\n"
             : "SRAM LOST its data while off:\nbattery is dead or missing\n(or the test wasn't run first).\n");
    waitKey();
}

/* ======================================================================
 * Game management: entries, unit rewrite, save areas, delete
 * ====================================================================== */

/* Load the chain (entry 0 = EZLoader). Returns entry count. */
static int loadEntries(void)
{
    u32 off = 0;
    int n = 0;
    while (n < MAX_ENTRIES && off < CART_SIZE) {
        u16 b8 = cartRead16(off + 0xB8);
        u8  be = cartRead16(off + 0xBE) & 0xFF;
        if ((be != 0xCE && be != 0xCF) || b8 == 0) break;
        Entry *e = &g_ent[n++];
        e->off = off;
        e->size = (u32)b8 * 0x8000u;
        e->ba = cartRead16(off + 0xBA) & 0xFF;
        e->be = be;
        for (int i = 0; i < 12; i++) e->title[i] = cartByte(off + 0xA0 + i);
        sanitize(e->title, 12);
        for (int i = 11; i >= 0 && e->title[i] == ' '; i--) e->title[i] = 0;
        if (be == 0xCF) break;
        off += e->size;
    }
    return n;
}

/* SRAM pages (4KB) allocated by all entries. */
static u32 saveUsedPages(void)
{
    int n = loadEntries();
    u32 used = 0;
    for (int i = 0; i < n; i++) used += g_ent[i].ba;
    return used;
}

/* Read the menu name table (lower half). */
static int loadNames(char names[][EZ_NAME_MAX + 1], int max)
{
    u32 p = NAME_TABLE;
    int n = 0;
    while (n < max && p + 2 <= NAME_TABLE + NAME_TABLE_MAX && cartByte(p) == 0x18) {
        u8 len = cartByte(p + 1);
        int L = len > EZ_NAME_MAX ? EZ_NAME_MAX : len;
        for (int i = 0; i < L; i++) names[n][i] = cartByte(p + 2 + i);
        names[n][L] = 0;
        p += 2 + len;
        n++;
    }
    return n;
}

/* ---- SRAM pages ---- */

static void sramFillPages(int first, int count, u8 v)
{
    for (int i = 0; i < count; i++) {
        ezSetRamPage((u16)((first + i) & 0x7F));
        for (u32 j = 0; j < 0x1000; j++) SRAM8(j) = v;
    }
    ezSetRamPage(0);
}

/* Copy save pages down (dst < src), lowest first. */
static void sramCopyPages(int src, int dst, int count)
{
    u8 *b = (u8 *)g_buf;
    for (int i = 0; i < count; i++) {
        ezSetRamPage((u16)((src + i) & 0x7F));
        for (u32 j = 0; j < 0x1000; j++) b[j] = SRAM8(j);
        ezSetRamPage((u16)((dst + i) & 0x7F));
        for (u32 j = 0; j < 0x1000; j++) SRAM8(j) = b[j];
    }
    ezSetRamPage(0);
}

/* ---- Rewrite one 256KB erase unit (cart offset) with g_unit ----
 * Skips if unchanged; optional SD backup of the old content first.
 * Write-enable must be on. Units in the first 256KB (EZLoader, 8KB boot
 * blocks) are refused. */
static bool rewriteUnit(u32 unit, bool backup)
{
    if (unit < ERASE_UNIT || (unit & (ERASE_UNIT - 1)) || unit >= CART_SIZE) {
        out("internal: bad unit %07lX\n", (unsigned long)unit);
        return false;
    }
    ezSetRomPage(unit >= ROM_WINDOW ? PAGE_UPPER : PAGE_LOWER);
    u32 w = unit & (ROM_WINDOW - 1);

    bool same = true;
    for (u32 i = 0; i < ERASE_UNIT / 2; i++)
        if (ROM16(w + i * 2) != g_unit[i]) { same = false; break; }
    if (same) return true;

    if (backup) {
        char p[64];
        snprintf(p, sizeof p, OUTDIR "/unit_%07lX.bin", (unsigned long)unit);
        FILE *f = fopen(p, "wb");
        if (!f) { out("Can't write backup %s\n", p); return false; }
        for (u32 c = 0; c < ERASE_UNIT; c += sizeof g_buf) {
            for (u32 i = 0; i < 32768; i++) g_buf[i] = ROM16(w + c + i * 2);
            if (fwrite(g_buf, 1, sizeof g_buf, f) != sizeof g_buf) {
                fclose(f); out("Backup write failed\n"); return false;
            }
        }
        fclose(f);
        ezSetRomPage(unit >= ROM_WINDOW ? PAGE_UPPER : PAGE_LOWER);
    }

    if (!flashEraseUnit(w)) return false;
    if (!programUnit(w, g_unit)) return false;
    for (u32 i = 0; i < ERASE_UNIT / 2; i++)
        if (ROM16(w + i * 2) != g_unit[i]) {
            out("VERIFY FAILED @cart %07lX\n", (unsigned long)(unit + i * 2));
            return false;
        }
    return true;
}

static void loadUnit(u32 unit)
{
    for (u32 i = 0; i < ERASE_UNIT / 2; i++) g_unit[i] = cartRead16(unit + i * 2);
}

/* ---- Erase blocks inside the EZLoader area (lower half, first 256KB) ----
 * Within each 32KB of window, chip c owns the 8KB stripe at c*0x2000, so
 * chip address ca of chip c is window ((ca>>13)<<15) | (c<<13) | (ca&0x1FFF).
 * The four chips do NOT share a block layout: chip 0 is bottom-boot (8KB
 * blocks at chip address 0), chip 3 is top-boot (its first block is 64KB,
 * i.e. eight stripes spread over window 0x0-0x3FFFF, including EZLoader
 * code). So every erase here asks the chip's own CFI for the block size. */
#define BLOCK_BACKUP OUTDIR "/names_block.bin"

static u32 chipWin(int c, u32 ca)
{
    return ((ca >> 13) << 15) | ((u32)c << 13) | (ca & 0x1FFF);
}

/* Size of the erase block holding chip address ca of chip c (0 = unknown).
 * Write-enable on, lower page. */
static u32 chipBlockSize(int c, u32 ca)
{
    ezSetRomPage(PAGE_LOWER);
    u32 b = chipWin(c, 0);                 /* CFI word i at b + 2i (i < 0x1000) */
    ROM16(b + 0xAA) = 0x0098;
    shortDelay();
    bool qry = (ROM16(b + 0x20) & 0xFF) == 'Q' && (ROM16(b + 0x22) & 0xFF) == 'R' &&
               (ROM16(b + 0x24) & 0xFF) == 'Y';
    u32 regions = ROM16(b + 0x2C * 2) & 0xFF;
    u32 a = 0, bs = 0;
    for (u32 r = 0; r < regions && r < 4 && qry; r++) {
        u32 q = b + (0x2D + r * 4) * 2;
        u32 nblk = ((ROM16(q) & 0xFF) | ((ROM16(q + 2) & 0xFF) << 8)) + 1;
        u32 bsz  = ((ROM16(q + 4) & 0xFF) | ((ROM16(q + 6) & 0xFF) << 8)) * 256;
        if (ca < a + nblk * bsz) { bs = bsz; break; }
        a += nblk * bsz;
    }
    ROM16(b) = 0x00FF;
    shortDelay();
    out("Chip %d CFI %s: block at %05lX\n is %lu KB\n", c, qry ? "ok" : "MISSING",
        (unsigned long)ca, (unsigned long)(bs >> 10));
    return qry ? bs : 0;
}

static void readChipBlock(int c, u32 ca0, u32 bs, u16 *buf)
{
    ezSetRomPage(PAGE_LOWER);
    for (u32 j = 0; j < bs / STRIPE; j++)
        for (u32 i = 0; i < STRIPE / 2; i++)
            buf[j * (STRIPE / 2) + i] = ROM16(chipWin(c, ca0 + j * STRIPE) + i * 2);
}

static bool chipBlockMatches(int c, u32 ca0, u32 bs, const u16 *buf)
{
    for (u32 j = 0; j < bs / STRIPE; j++)
        for (u32 i = 0; i < STRIPE / 2; i++)
            if (ROM16(chipWin(c, ca0 + j * STRIPE) + i * 2) != buf[j * (STRIPE / 2) + i])
                return false;
    return true;
}

/* Erase chip c's block at ca0 (size bs) and program it from buf.
 * Write-enable on, lower page. One retry on failure. */
static bool writeChipBlock(int c, u32 ca0, u32 bs, const u16 *buf)
{
    u32 e = chipWin(c, ca0);
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt) out("Retrying block write...\n");
        ROM16(e) = 0x0020;
        ROM16(e) = 0x00D0;
        bool ok = flashCheckDone(e, "Erase block");
        ROM16(e) = 0x00FF;
        for (u32 j = 0; ok && j < bs / STRIPE; j++)
            if (!allFF(chipWin(c, ca0 + j * STRIPE), STRIPE)) {
                out("Block not blank after erase\n");
                ok = false;
            }
        for (u32 j = 0; ok && j < bs / STRIPE; j++)
            for (u32 i = 0; i < STRIPE / 2; i++) {
                u16 v = buf[j * (STRIPE / 2) + i];
                if (v == 0xFFFF) continue;
                u32 a = chipWin(c, ca0 + j * STRIPE) + i * 2;
                ROM16(a) = 0x0040;
                ROM16(a) = v;
                if (!flashCheckDone(a, "Program block")) { ok = false; break; }
            }
        for (u32 j = 0; j < bs / STRIPE; j++) ROM16(chipWin(c, ca0 + j * STRIPE)) = 0x00FF;
        if (ok && chipBlockMatches(c, ca0, bs, buf)) return true;
        out("Block verify failed\n");
    }
    return false;
}

/* Locate the block that holds the name table. */
static bool nameBlock(int *c, u32 *ca0, u32 *bs)
{
    *c = (NAME_TABLE >> 13) & 3;
    u32 ca = ((NAME_TABLE >> 15) << 13) | (NAME_TABLE & 0x1FFF);
    *bs = chipBlockSize(*c, ca);
    if (*bs != 0x2000 && *bs != 0x10000) {
        out("Unexpected block size;\nnot erasing.\n");
        return false;
    }
    *ca0 = ca & ~(*bs - 1);
    return true;
}

static bool writeNameTable(char names[][EZ_NAME_MAX + 1], int n)
{
    int c;
    u32 ca0, bs;
    if (!nameBlock(&c, &ca0, &bs)) return false;

    u16 *buf = g_buf;                             /* up to 64KB */
    readChipBlock(c, ca0, bs, buf);
    if (!writeFile(BLOCK_BACKUP, buf, bs)) return false;
    out("Backed up block to\n " BLOCK_BACKUP "\n");

    /* Byte position of the table inside the block buffer. */
    u32 ca = ((NAME_TABLE >> 15) << 13) | (NAME_TABLE & 0x1FFF);
    u8 *b = (u8 *)buf;
    u32 t = (ca - ca0);
    memset(b + t, 0xFF, NAME_TABLE_MAX);
    u32 p = t;
    for (int i = 0; i < n; i++) {
        u32 len = strlen(names[i]);
        if (p + 2 + len > t + NAME_TABLE_MAX) { out("Name table full\n"); return false; }
        b[p] = 0x18;
        b[p + 1] = (u8)len;
        memcpy(b + p + 2, names[i], len);
        p += 2 + len;
    }
    ezSetRomPage(PAGE_LOWER);
    if (chipBlockMatches(c, ca0, bs, buf)) return true;
    out("Rewriting menu name table\n (%lu KB block, chip %d)...\n", (unsigned long)(bs >> 10), c);
    return writeChipBlock(c, ca0, bs, buf);
}

static void actionRestoreNameBlock(void)
{
    consoleClear();
    printf("\n=== Restore name block ===\n"
           "Writes " BLOCK_BACKUP "\nback to the cart (the block\n"
           "holding the menu name table).\nUse only if a name-table\n"
           "rewrite failed.\n");
    if (!confirmWrite("Restore it?")) return;
    consoleClear();
    out("\n=== Restore name block ===\n");
    FILE *f = fopen(BLOCK_BACKUP, "rb");
    if (!f) { out("No backup file found.\n"); waitKey(); return; }
    size_t got = fread(g_buf, 1, sizeof g_buf, f);
    fclose(f);
    ezWriteEnable(true);
    int c;
    u32 ca0, bs;
    bool ok = nameBlock(&c, &ca0, &bs) && got == bs;
    if (!ok) out("Backup size %lu doesn't match\nthe block.\n", (unsigned long)got);
    if (ok) ok = writeChipBlock(c, ca0, bs, g_buf);
    ezWriteEnable(false);
    ezSetRomPage(PAGE_LOWER);
    out(ok ? "Restored.\n" : "FAILED\n");
    waitKey();
}

/* ---- Save areas of EZ-patched 128KB-flash games ----
 * The EZ Client rewrites a FLASH1M game's bank switch as:
 *   lsls rX, rY, #4 ; adds rX, #C ; ... strh -> 0x09C00000 (with the CPLD
 *   unlock literals 0x09FE0000 ... in the same literal pool).
 * C must equal the game's save page from the menu (running BA total). */
static int findSaveSites(const Entry *e, u32 *sites, int max)
{
    int n = 0;
    for (u32 o = 24; o + 4 <= e->size && n < max; o += 4) {
        u32 a = e->off + o;
        if (cartRead16(a + 2) != 0x09C0 || cartRead16(a) != 0x0000) continue;
        bool lit = false;
        for (u32 b = 4; b <= 24; b += 4)
            if (cartRead32(a - b) == 0x09FE0000) lit = true;
        if (!lit) continue;
        u32 site = 0;
        u32 from = o >= 0x60 ? a - 0x60 : e->off;
        for (u32 p = from; p + 4 <= a; p += 2) {
            u16 h1 = cartRead16(p), h2 = cartRead16(p + 2);
            if ((h1 & 0xFFC0) == 0x0100 && (h2 & 0xF800) == 0x3000) site = p + 2;
        }
        if (site) sites[n++] = site;
    }
    return n;
}

/* Write-enable must be on. */
static bool fixSaveAreas(void)
{
    int n = loadEntries();
    u32 cum = 0;
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        if (i == 0) { cum += g_ent[0].ba; continue; }
        Entry e = g_ent[i];
        u8 want = (u8)cum;
        cum += e.ba;
        if (e.ba == 0) continue;
        printf("\x1b[22;0H scanning %-12s        ", e.title);
        u32 sites[8];
        int ns = findSaveSites(&e, sites, 8);
        if (ns == 0) continue;
        bool need = false;
        for (int s = 0; s < ns; s++)
            if ((cartRead16(sites[s]) & 0xFF) != want) need = true;
        out("\n%s: save page %02X%s\n", e.title, want, need ? " (fixing)" : " ok");
        if (!need) continue;
        for (int s = 0; s < ns && ok; s++) {
            u32 unit = sites[s] & ~(ERASE_UNIT - 1);
            bool done = false;
            for (int t = 0; t < s; t++)
                if ((sites[t] & ~(ERASE_UNIT - 1)) == unit) done = true;
            if (done) continue;
            loadUnit(unit);
            for (int t = s; t < ns; t++)
                if ((sites[t] & ~(ERASE_UNIT - 1)) == unit) {
                    u32 idx = (sites[t] - unit) / 2;
                    g_unit[idx] = (g_unit[idx] & 0xFF00) | want;
                }
            ok = rewriteUnit(unit, true);
        }
    }
    printf("\x1b[22;0H                                ");
    ezSetRomPage(PAGE_LOWER);
    return ok;
}

static void actionFixSaves(void)
{
    consoleClear();
    printf("\n=== Fix save areas ===\n"
           "Points each EZ-patched game's\nsave code at its own area of\n"
           "save memory (as the menu\nexpects). Rewrites the parts\n"
           "of those games that change.\n");
    if (!confirmWrite("Run it?")) return;
    consoleClear();
    out("\n=== Fix save areas ===\n");
    ezWriteEnable(true);
    bool ok = fixSaveAreas();
    ezWriteEnable(false);
    ezSetRomPage(PAGE_LOWER);
    out(ok ? "\nDONE\n" : "\nFAILED - see above\n");
    waitKey();
}

/* ---- Save backup / restore ----
 * A game's save is its BA pages starting at its running-total page, which
 * is exactly the standard .sav layout (FLASH1M bank 1 = pages +16..+31). */
#define SAVE_DIR OUTDIR "/saves"

static int pickFromList(const char *title, char items[][EZ_NAME_MAX + 1], int n);

typedef struct {
    char name[EZ_NAME_MAX + 1];
    int  page, ba;
} SaveSlot;

static int loadSaveSlots(SaveSlot *s, int max)
{
    static char nm[MAX_ENTRIES][EZ_NAME_MAX + 1];
    int n = loadEntries();
    int nn = loadNames(nm, MAX_ENTRIES);
    int cum = 0, k = 0;
    for (int i = 0; i < n && k < max; i++) {
        if (i > 0) {
            snprintf(s[k].name, sizeof s[k].name, "%s",
                     (i - 1 < nn) ? nm[i - 1] : g_ent[i].title);
            s[k].page = cum;
            s[k].ba = g_ent[i].ba;
            k++;
        }
        cum += g_ent[i].ba;
    }
    ezSetRomPage(PAGE_LOWER);
    return k;
}

static void savePath(char *dst, size_t n, const char *name, const char *suffix)
{
    char s[EZ_NAME_MAX + 1];
    int j = 0;
    for (int i = 0; name[i] && j < EZ_NAME_MAX; i++) {
        char c = name[i];
        if (strchr("\\/:*?\"<>|", c) || c < 0x20) c = '_';
        s[j++] = c;
    }
    s[j] = 0;
    snprintf(dst, n, SAVE_DIR "/%s%s", s, suffix);
}

static void sramReadPages(int first, int count, u8 *dst)
{
    for (int i = 0; i < count; i++) {
        ezSetRamPage((u16)((first + i) & 0x7F));
        for (u32 j = 0; j < 0x1000; j++) dst[i * 0x1000 + j] = SRAM8(j);
    }
    ezSetRamPage(0);
}

static bool sramWritePages(int first, int count, const u8 *src)
{
    for (int i = 0; i < count; i++) {
        ezSetRamPage((u16)((first + i) & 0x7F));
        for (u32 j = 0; j < 0x1000; j++) SRAM8(j) = src[i * 0x1000 + j];
    }
    bool ok = true;
    for (int i = 0; i < count && ok; i++) {
        ezSetRamPage((u16)((first + i) & 0x7F));
        for (u32 j = 0; j < 0x1000; j++)
            if (SRAM8(j) != src[i * 0x1000 + j]) {
                out("Save verify failed: page %02X\n +%03lX\n", (first + i) & 0x7F, (unsigned long)j);
                ok = false;
                break;
            }
    }
    ezSetRamPage(0);
    return ok;
}

/* Back up one game's save to SAVE_DIR/<name><suffix>. ".sav" keeps one
 * previous copy as ".old.sav". */
static bool backupSave(const SaveSlot *s, const char *suffix)
{
    if (s->ba == 0) return true;
    mkdir(SAVE_DIR, 0777);
    u8 *buf = (u8 *)g_unit;
    u32 len = (u32)s->ba * 0x1000;
    sramReadPages(s->page, s->ba, buf);
    char path[96];
    savePath(path, sizeof path, s->name, suffix);
    if (strcmp(suffix, ".sav") == 0) {
        char old[96];
        savePath(old, sizeof old, s->name, ".old.sav");
        remove(old);
        rename(path, old);
    }
    FILE *f = fopen(path, "wb");
    bool ok = f && fwrite(buf, 1, len, f) == len;
    if (f) fclose(f);
    out("%s %-18.18s %3luK\n", ok ? "saved " : "FAILED", s->name, (unsigned long)(len >> 10));
    return ok;
}

static void actionBackupSaves(void)
{
    consoleClear();
    out("\n=== Back up all saves ===\n");
    if (!g_fat) { out("No SD access.\n"); waitKey(); return; }
    static SaveSlot slots[MAX_ENTRIES];
    int n = loadSaveSlots(slots, MAX_ENTRIES);
    int done = 0, fail = 0;
    for (int i = 0; i < n; i++) {
        if (!slots[i].ba) continue;
        if (backupSave(&slots[i], ".sav")) done++; else fail++;
    }
    out("\n%d saved, %d failed -> " SAVE_DIR "\n(previous copies kept as\n *.old.sav)\n", done, fail);
    waitKey();
}

static void actionRestoreSave(void)
{
    consoleClear();
    if (!g_fat) { out("No SD access.\n"); waitKey(); return; }
    static SaveSlot slots[MAX_ENTRIES];
    static char items[MAX_ENTRIES][EZ_NAME_MAX + 1];
    static int  map[MAX_ENTRIES];
    int n = loadSaveSlots(slots, MAX_ENTRIES), m = 0;
    for (int i = 0; i < n; i++)
        if (slots[i].ba) { strcpy(items[m], slots[i].name); map[m++] = i; }
    if (!m) { out("\nNo games with saves.\n"); waitKey(); return; }
    int g = pickFromList("Restore save for which game?", items, m);
    if (g < 0) return;
    SaveSlot *s = &slots[map[g]];

    static char files[MAX_FILES][64];
    mkdir(SAVE_DIR, 0777);
    int nf = listFiles(SAVE_DIR, ".sav", files);
    if (!nf) { consoleClear(); out("\nNo .sav files in\n" SAVE_DIR "\n"); waitKey(); return; }
    int fi = pickFileT("Pick a save (" SAVE_DIR ")", files, nf);
    if (fi < 0) return;

    char path[96];
    snprintf(path, sizeof path, SAVE_DIR "/%s", files[fi]);
    consoleClear();
    out("\n=== Restore save ===\n%s\n <- %s\n", s->name, files[fi]);
    FILE *f = fopen(path, "rb");
    if (!f) { out("Can't open file.\n"); waitKey(); return; }
    fseek(f, 0, SEEK_END);
    u32 fsize = (u32)ftell(f);
    u32 need = (u32)s->ba * 0x1000;
    /* A 4 Kbit EEPROM game's emulator save is 512 bytes: the rest of the
     * 8KB area is unused (filled with FF). */
    u32 take = (s->ba == EEP_PAGES && fsize == 512) ? 512 : need;
    if (take == need && (fsize < need || fsize > need + 64)) {
        out("Size mismatch: file %lu bytes,\n game's save is %lu bytes.\n",
            (unsigned long)fsize, (unsigned long)need);
        fclose(f); waitKey(); return;
    }
    if (take < need) out("(512-byte EEPROM save; rest\n of the 8KB area set to FF)\n");
    else if (fsize != need) out("(ignoring %lu extra bytes at\n the end, e.g. emulator clock)\n",
                           (unsigned long)(fsize - need));
    if (!confirm("Overwrite this game's save?")) { fclose(f); return; }

    out("Backing up current save...\n");
    if (!backupSave(s, ".before-restore.sav")) {
        out("Backup failed; not restoring.\n"); fclose(f); waitKey(); return;
    }
    u8 *buf = (u8 *)g_unit;
    fseek(f, 0, SEEK_SET);
    memset(buf, 0xFF, need);
    bool ok = fread(buf, 1, take, f) == take;
    fclose(f);
    if (ok) ok = sramWritePages(s->page, s->ba, buf);
    out(ok ? "Restored and verified.\n" : "FAILED\n");
    waitKey();
}

/* ---- Delete ---- */

/* Move everything in [start + delta, oldEnd) down to start. */
static bool moveDown(u32 start, u32 delta, u32 oldEnd)
{
    u32 newEnd = oldEnd - delta;
    u32 first = start & ~(ERASE_UNIT - 1);
    for (u32 unit = first; unit < newEnd; unit += ERASE_UNIT) {
        printf("\x1b[21;0H moving: %3lu%%  (%07lX)   ",
               (unsigned long)((unit - first) * 100 / (newEnd - first)), (unsigned long)unit);
        for (u32 i = 0; i < ERASE_UNIT / 2; i++) {
            u32 x = unit + i * 2;
            g_unit[i] = x < start ? cartRead16(x)
                      : x < newEnd ? cartRead16(x + delta) : 0xFFFF;
        }
        if (!rewriteUnit(unit, unit < start)) return false;
    }
    printf("\x1b[21;0H moving: 100%%                    \n");
    return true;
}

static int pickFromList(const char *title, char items[][EZ_NAME_MAX + 1], int n)
{
    int sel = 0;
    for (;;) {
        consoleClear();
        printf("%s\n\n", title);
        for (int i = 0; i < n; i++)
            printf("%c %.29s\n", i == sel ? '>' : ' ', items[i]);
        printf("\nA = choose, B = cancel\n");
        for (;;) {
            swiWaitForVBlank();
            scanKeys();
            u32 k = keysDown();
            if (k & KEY_UP)   { sel = (sel + n - 1) % n; break; }
            if (k & KEY_DOWN) { sel = (sel + 1) % n; break; }
            if (k & KEY_A) return sel;
            if (k & KEY_B) return -1;
        }
    }
}

static void actionDeleteGame(void)
{
    static char names[MAX_ENTRIES][EZ_NAME_MAX + 1];
    consoleClear();
    if (!g_fat) { out("No SD access (needed for\nbackups).\n"); waitKey(); return; }

    int n = loadEntries();
    int games = n - 1;
    int nn = loadNames(names, MAX_ENTRIES);
    if (games < 2) {
        out("\nOnly %d game on the cart;\nthe last game can't be deleted.\n", games);
        waitKey(); return;
    }
    if (nn != games) {
        out("\nMenu names (%d) don't match\ngames (%d). Run Tools >\nRepair game list first.\n", nn, games);
        waitKey(); return;
    }
    int pick = pickFromList("Delete which game?", names, games);
    if (pick < 0) return;
    int k = pick + 1;                       /* entry index */
    Entry del = g_ent[k];

    /* Password slots that would shift must all be empty (zero). */
    ezSetRomPage(PAGE_LOWER);
    u32 pw = findPasswordTable();
    if (!pw) { out("Password table not found.\n"); waitKey(); return; }
    for (int g = pick; g < games; g++)
        for (int i = 0; i < 8; i++)
            if (cartByte(pw + g * 8 + i) != 0) {
                out("Game %d has a password set;\nnot supported.\n", g + 1);
                waitKey(); return;
            }

    u32 oldEnd = g_ent[n - 1].off + g_ent[n - 1].size;
    u32 moveBytes = oldEnd - (del.off + del.size);
    u32 cumK = 0, after = 0;
    for (int i = 0; i < k; i++) cumK += g_ent[i].ba;
    for (int i = k + 1; i < n; i++) after += g_ent[i].ba;

    consoleClear();
    out("\n=== Delete game ===\n%s\n %lu KB at cart %07lX\n",
        names[pick], (unsigned long)(del.size >> 10), (unsigned long)del.off);
    if (moveBytes)
        out("Later games move down:\n %lu MB to rewrite. This can\n take several minutes. Keep\n the DS charged!\n",
            (unsigned long)((moveBytes + 0xFFFFF) >> 20));
    if (!confirmWrite("Delete it?")) return;

    if (del.ba) {
        SaveSlot s;
        snprintf(s.name, sizeof s.name, "%s", names[pick]);
        s.page = (int)cumK;
        s.ba = del.ba;
        out("Backing up its save first...\n");
        if (!backupSave(&s, ".sav")) {
            out("Save backup failed; not\ndeleting.\n");
            waitKey(); return;
        }
    }

    ezWriteEnable(true);
    bool ok = true;

    if (k < n - 1) {
        ok = moveDown(del.off, del.size, oldEnd);
    } else {
        /* Deleting the last game: the previous entry becomes the last. */
        u32 h = g_ent[k - 1].off;
        u32 unit = h & ~(ERASE_UNIT - 1);
        out("Marking previous game as last\n");
        loadUnit(unit);
        u32 idx = (h + 0xBE - unit) / 2;
        g_unit[idx] = (g_unit[idx] & 0xFF00) | 0xCF;
        ok = rewriteUnit(unit, true);
    }

    if (ok) {
        for (int i = pick; i < nn - 1; i++) strcpy(names[i], names[i + 1]);
        ok = writeNameTable(names, nn - 1);
    }
    if (ok && del.ba && after) {
        out("Moving later games' saves\n");
        sramCopyPages((int)(cumK + del.ba), (int)cumK, (int)after);
    }
    if (ok) ok = fixSaveAreas();

    ezWriteEnable(false);
    ezSetRomPage(PAGE_LOWER);
    out(ok ? "\nDONE. Check the Game list.\n"
           : "\nFAILED - see above. Keep the\nSD backups (unit_*.bin,\nnames_E000.bin) and send me\nthe log.\n");
    waitKey();
}

/* ---- Save dump -------------------------------------------------------- */

static u8 g_save[2][SAVE_BANK];

static bool writeFile(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) { out("ERROR: can't open %s\n", path); return false; }
    size_t n = fwrite(data, 1, len, f);
    fclose(f);
    if (n != len) { out("ERROR: short write %s\n", path); return false; }
    out("Wrote %s\n", path);
    return true;
}

static void readSaveBank(u8 *dst)
{
    for (u32 i = 0; i < SAVE_BANK; i++) dst[i] = SRAM8(i);
}

static void actionDumpSave(void)
{
    consoleClear();
    out("\n=== Save dump ===\n");
    if (!g_fat) { out("No SD access.\n"); waitKey(); return; }

    /* 1. Raw read of the first 64KB. Nothing is written before this. */
    readSaveBank(g_save[0]);
    if (!writeFile(OUTDIR "/save_raw64k.bin", g_save[0], SAVE_BANK)) { waitKey(); return; }

    /* 2. Try a flash-save ID query. On SRAM these writes land in RAM,
     *    so we detect that afterwards and put the original bytes back. */
    u8 orig5555 = g_save[0][0x5555], orig2aaa = g_save[0][0x2AAA];

    SRAM8(0x5555) = 0xAA; SRAM8(0x2AAA) = 0x55; SRAM8(0x5555) = 0x90;
    shortDelay();
    u8 man = SRAM8(0), dev = SRAM8(1);
    SRAM8(0x5555) = 0xAA; SRAM8(0x2AAA) = 0x55; SRAM8(0x5555) = 0xF0;
    shortDelay();

    bool ramLike = (SRAM8(0x5555) != orig5555) || (SRAM8(0x2AAA) != orig2aaa);
    if (ramLike) {
        SRAM8(0x5555) = orig5555;
        SRAM8(0x2AAA) = orig2aaa;
        bool ok = (SRAM8(0x5555) == orig5555) && (SRAM8(0x2AAA) == orig2aaa);
        out("Save type: SRAM (restored %s)\n", ok ? "OK" : "FAILED!");
        waitKey();
        return;
    }

    bool idChanged = (man != g_save[0][0]) || (dev != g_save[0][1]);
    out("Flash ID query: man=%02X dev=%02X %s\n", man, dev, idChanged ? "" : "(no change)");
    if (!idChanged) {
        out("Could not identify save chip.\nRaw 64KB dump kept.\n");
        waitKey();
        return;
    }

    /* 128KB flash chips: Macronix C2:09, Sanyo 62:13 */
    bool is128k = (man == 0xC2 && dev == 0x09) || (man == 0x62 && dev == 0x13);
    if (!is128k) {
        out("64KB flash save. Raw dump is\nthe full save.\n");
        waitKey();
        return;
    }

    /* Bank switch: AA/55/B0 then bank number to 0x0000. */
    SRAM8(0x5555) = 0xAA; SRAM8(0x2AAA) = 0x55; SRAM8(0x5555) = 0xB0; SRAM8(0) = 1;
    shortDelay();
    readSaveBank(g_save[1]);
    SRAM8(0x5555) = 0xAA; SRAM8(0x2AAA) = 0x55; SRAM8(0x5555) = 0xB0; SRAM8(0) = 0;
    shortDelay();
    readSaveBank(g_save[0]);   /* re-read bank 0 under the same state */

    writeFile(OUTDIR "/save_flash128k.bin", g_save, sizeof g_save);
    waitKey();
}

/* ---- ROM dump --------------------------------------------------------- */

static void dumpRomWindow(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) { out("ERROR: can't open %s\n", path); return; }

    out("Dumping 32MB to\n %s\nB = cancel\n", path);
    for (u32 off = 0; off < ROM_WINDOW; off += sizeof g_buf) {
        vu16 *src = (vu16 *)(0x08000000u + off);
        for (int i = 0; i < 32768; i++) g_buf[i] = src[i];

        if (fwrite(g_buf, 1, sizeof g_buf, f) != sizeof g_buf) {
            out("\nERROR: write failed at %08lX\n", (unsigned long)off);
            fclose(f);
            return;
        }
        if ((off & 0xFFFFF) == 0)
            printf("\x1b[20;0H %2lu / 32 MB   ", (unsigned long)(off >> 20) + 1);

        scanKeys();
        if (keysDown() & KEY_B) { out("\nCancelled.\n"); fclose(f); return; }
    }
    fclose(f);
    out("\nDone.\n");
}

static void actionDumpRomHalf(bool upper)
{
    consoleClear();
    out("\n=== ROM dump: %s 32MB ===\n", upper ? "upper" : "lower");
    if (!g_fat) { out("No SD access.\n"); waitKey(); return; }
    ezSetRomPage(upper ? PAGE_UPPER : PAGE_LOWER);
    dumpRomWindow(upper ? OUTDIR "/rom_upper.bin" : OUTDIR "/rom_lower.bin");
    ezSetRomPage(PAGE_LOWER);
    waitKey();
}

/* ---- ROM flash chip probe ---------------------------------------------
 * Sends ONLY identification / query / reset commands:
 *   Intel/Sharp: 0x90 (read ID), 0x98 (CFI query), 0xFF (read array)
 *   AMD/JEDEC:   AA/55/90 (autoselect), 0xF0 (reset)
 * No erase (0x20/0x80) or program (0x40/0x10/0xE8/0xA0) commands are sent.
 */
#define PROBE_WORDS 0x40

static void readWords(u16 *dst, u32 off, int n)
{
    for (int i = 0; i < n; i++) dst[i] = ROM16(off + i * 2);
}

static int diffCount(const u16 *a, const u16 *b, int n)
{
    int d = 0;
    for (int i = 0; i < n; i++) if (a[i] != b[i]) d++;
    return d;
}

static void flashReset(void)
{
    ROM16(0) = 0x00F0; shortDelay();   /* AMD reset          */
    ROM16(0) = 0x00FF; shortDelay();   /* Intel read-array   */
}

static void probeOnce(const char *mode, const u16 *base)
{
    u16 r[PROBE_WORDS];
    char label[64];

    out("-- %s --\n", mode);

    /* Intel / Sharp read identifier */
    ROM16(0) = 0x0090; shortDelay();
    readWords(r, 0, 4);
    flashReset();
    out(" Intel ID: %04X %04X%s\n", r[0], r[1], diffCount(r, base, 2) ? "  <-- RESPONDED" : "");
    snprintf(label, sizeof label, "[%s] Intel 0x90 words 0-3", mode);
    logHexWords(label, r, 4);

    /* CFI query (word address 0x55 = byte 0xAA) */
    ROM16(0xAA) = 0x0098; shortDelay();
    readWords(r, 0, PROBE_WORDS);
    flashReset();
    snprintf(label, sizeof label, "[%s] CFI 0x98 words 0-3F", mode);
    logHexWords(label, r, PROBE_WORDS);
    bool qry = (r[0x10] & 0xFF) == 'Q' && (r[0x11] & 0xFF) == 'R' && (r[0x12] & 0xFF) == 'Y';
    if (qry) {
        u16 cmdset = (r[0x13] & 0xFF) | ((r[0x14] & 0xFF) << 8);
        u32 size = 1u << (r[0x27] & 0xFF);
        u32 wbuf = (r[0x2A] & 0xFF) ? (1u << (r[0x2A] & 0xFF)) : 0;
        int regions = r[0x2C] & 0xFF;
        out(" CFI 'QRY' FOUND\n");
        out("  cmd set %04X (%s)\n", cmdset,
            cmdset == 1 ? "Intel/Sharp ext" : cmdset == 2 ? "AMD/Fujitsu" :
            cmdset == 3 ? "Intel std" : "other");
        out("  size %luKB, wbuf %luB\n", (unsigned long)(size >> 10), (unsigned long)wbuf);
        for (int k = 0; k < regions && k < 4; k++) {
            int b = 0x2D + k * 4;
            u32 nblk = ((r[b] & 0xFF) | ((r[b + 1] & 0xFF) << 8)) + 1;
            u32 bsz  = ((r[b + 2] & 0xFF) | ((r[b + 3] & 0xFF) << 8)) * 256;
            out("  region%d: %lu x %luKB\n", k, (unsigned long)nblk, (unsigned long)(bsz >> 10));
        }
    } else {
        out(" CFI: no 'QRY'%s\n", diffCount(r, base, PROBE_WORDS) ? " (data changed)" : "");
    }

    /* AMD / JEDEC autoselect (x16: word 0x555 / 0x2AA) */
    ROM16(0xAAA) = 0x00AA; ROM16(0x554) = 0x0055; ROM16(0xAAA) = 0x0090; shortDelay();
    readWords(r, 0, 0x10);
    flashReset();
    out(" AMD ID: %04X %04X%s\n", r[0], r[1], diffCount(r, base, 2) ? "  <-- RESPONDED" : "");
    snprintf(label, sizeof label, "[%s] AMD autoselect words 0-F", mode);
    logHexWords(label, r, 0x10);
}

static bool checkReadMode(const u16 *base, const char *when)
{
    u16 now[PROBE_WORDS];
    readWords(now, 0, PROBE_WORDS);
    if (diffCount(now, base, PROBE_WORDS) == 0) return true;
    flashReset();
    readWords(now, 0, PROBE_WORDS);
    if (diffCount(now, base, PROBE_WORDS) == 0) return true;
    out("WARNING (%s): data at 08000000\n differs from baseline.\n Power-cycle the DS before\n anything else.\n", when);
    logHexWords("post-probe data", now, PROBE_WORDS);
    return false;
}

static void actionProbe(void)
{
    consoleClear();
    printf("\n=== ROM flash chip probe ===\n"
           "Sends ID/query/reset commands\nonly. No erase, no program.\n"
           "Back up the ROM first!\n");
    if (!confirm("Run the probe?")) return;

    consoleClear();
    out("\n=== ROM flash chip probe ===\n");
    ezSetRomPage(PAGE_LOWER);

    u16 base[PROBE_WORDS], again[PROBE_WORDS];
    readWords(base, 0, PROBE_WORDS);
    readWords(again, 0, PROBE_WORDS);
    if (diffCount(base, again, PROBE_WORDS)) {
        out("Bus reads are unstable; aborting.\nReseat the cart.\n");
        waitKey();
        return;
    }
    logHexWords("baseline words 0-3F", base, PROBE_WORDS);

    /* Mode 1: cart as-is. */
    probeOnce("plain", base);
    bool ok = checkReadMode(base, "plain");

    /* Mode 2: EZ-Flash 3in1/EZ4-style write-enable register (0x09C40000).
     * Unconfirmed on EZ-Flash II; it is a CPLD register, not a flash command. */
    if (ok) {
        ezWriteReg(0x09C40000, 0x1500);
        u16 base2[PROBE_WORDS];
        readWords(base2, 0, PROBE_WORDS);
        if (diffCount(base2, base, PROBE_WORDS))
            out("(mapping changed after 9C40000\n write; using new baseline)\n");
        probeOnce("EZ write-enable", base2);
        checkReadMode(base2, "write-enable");
        ezWriteReg(0x09C40000, 0xD200);
        checkReadMode(base, "after disable");
    }

    out("Full detail in " OUTDIR "/log.txt\n");
    waitKey();
}

/* ---- Menu ------------------------------------------------------------- */

/* Simple list menu. Returns the chosen index, or -1 for B (if allowed). */
static int runMenu(const char *title, const char *const *items, int n, int *sel, bool allowBack)
{
    for (;;) {
        consoleClear();
        printf("ezf2tool - EZ-Flash II manager\n");
        printf("--------------------------------\n");
        printf("%s   SD: %s\n\n", title, g_fat ? "OK" : "NOT FOUND");
        for (int i = 0; i < n; i++)
            printf("%c %s\n", i == *sel ? '>' : ' ', items[i]);
        printf("\nUp/Down select, A run%s\n", allowBack ? ", B back" : "");
        for (;;) {
            swiWaitForVBlank();
            scanKeys();
            u32 k = keysDown();
            if (k & KEY_UP)   { *sel = (*sel + n - 1) % n; break; }
            if (k & KEY_DOWN) { *sel = (*sel + 1) % n; break; }
            if (k & KEY_A) return *sel;
            if ((k & KEY_B) && allowBack) return -1;
        }
    }
}

static void actionCartSummary(void)
{
    consoleClear();
    out("\n=== Cart contents ===\n");
    int n = loadEntries();
    u32 used = 0;
    for (int i = 0; i < n; i++) {
        used += g_ent[i].ba;
        if (i == 0) continue;
        out("%-12s %5luK save %3dK\n", g_ent[i].title,
            (unsigned long)(g_ent[i].size >> 10), g_ent[i].ba * 4);
    }
    u32 end = n ? g_ent[n - 1].off + g_ent[n - 1].size : 0;
    out("\nFree game space: %lu KB\n", (unsigned long)((CART_SIZE - end) >> 10));
    out("Free save space: %lu KB\n", (unsigned long)(used >= 128 ? 0 : (128 - used) * 4));
    ezSetRomPage(PAGE_LOWER);
    waitKey();
}

/* ---- Cart clock (RTC) check ---------------------------------------------
 * A Seiko S-3511 on the cart's GPIO port, as on Pokemon carts; the
 * EZLoader's clock screen uses it the same way (ROM 08005768-): 080000C4 =
 * data (bit 0 SCK, bit 1 SIO, bit 2 CS), 080000C6 = direction (1 = output),
 * 080000C8 = 1 makes the port readable. A command goes out MSB first
 * (0110 ccc r); data comes back LSB first. Only the "read status" and "read
 * date/time" commands are sent: nothing on the chip is changed.
 */
#define GPIO_DATA ROM16(0xC4)
#define GPIO_DIR  ROM16(0xC6)
#define GPIO_CTRL ROM16(0xC8)
#define RTC_RD_STATUS   0x63
#define RTC_RD_DATETIME 0x65

static void rtcPut(u16 v)
{
    for (int i = 0; i < 4; i++) GPIO_DATA = v;   /* repeated: hold time */
}

static void rtcRead(u8 cmd, u8 *buf, int n)
{
    GPIO_DATA = 1;
    GPIO_DATA = 1 | 4;                         /* CS high */
    GPIO_DIR = 7;
    for (int i = 7; i >= 0; i--) {
        u16 b = ((cmd >> i) & 1) << 1;
        rtcPut(b | 4);
        rtcPut(b | 4 | 1);                     /* clocked in on SCK rising */
    }
    GPIO_DIR = 5;                              /* SIO now input */
    for (int k = 0; k < n; k++) {
        u8 v = 0;
        for (int i = 0; i < 8; i++) {
            rtcPut(4);
            rtcPut(4 | 1);
            v |= ((GPIO_DATA >> 1) & 1) << i;
        }
        buf[k] = v;
    }
    GPIO_DATA = 1;                             /* CS low */
    GPIO_DATA = 1;
}

static int bcd(u8 v)
{
    return ((v >> 4) > 9 || (v & 15) > 9) ? -1 : (v >> 4) * 10 + (v & 15);
}

/* t: year, month, day, weekday, hour, minute, second (BCD) */
static void rtcFormat(char *s, size_t n, const u8 *t)
{
    snprintf(s, n, "20%02X-%02X-%02X %02X:%02X:%02X",
             t[0], t[1], t[2], t[4] & 0x7F, t[5], t[6] & 0x7F);
}

static void actionClockCheck(void)
{
    consoleClear();
    printf("\n=== Cart clock check ===\n"
           "Reads the cart's clock chip\n(read only) for 6 seconds and\n"
           "checks that it ticks, plus\nthe things Pokemon games\n"
           "check at start-up.\n");
    if (!confirm("Run it?")) return;
    consoleClear();
    out("\n=== Cart clock check ===\n");
    ezSetRomPage(PAGE_LOWER);
    GPIO_CTRL = 1;

    u8 st, t[7];
    rtcRead(RTC_RD_STATUS, &st, 1);
    rtcRead(RTC_RD_DATETIME, t, 7);
    char s[32];
    rtcFormat(s, sizeof s, t);
    out("Status %02X  raw %02X %02X %02X %02X %02X %02X %02X\n",
        st, t[0], t[1], t[2], t[3], t[4], t[5], t[6]);

    bool allFFs = st == 0xFF, allZero = st == 0;
    for (int i = 0; i < 7; i++) {
        if (t[i] != 0xFF) allFFs = false;
        if (t[i] != 0x00) allZero = false;
    }
    if (allFFs || allZero) {
        out("\nNo answer from a clock chip\n(all %s).\n", allFFs ? "FF" : "00");
        GPIO_CTRL = 0;
        waitKey();
        return;
    }
    out("Time: %s\n", s);

    /* Pokemon Ruby/Sapphire/Emerald's start-up checks (pokeemerald
     * RtcCheckInfo); any of them -> "internal battery has run dry". */
    static const u8 mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int y = bcd(t[0]), mo = bcd(t[1]), d = bcd(t[2]);
    int h = bcd(t[4] & 0x7F), mi = bcd(t[5]), se = bcd(t[6] & 0x7F);
    int errs = 0;
    out("Game checks:\n");
    if (st & 0x80)  { out(" power-loss flag SET\n"); errs++; }
    if (!(st & 0x40)) { out(" 12-hour mode (games reset it)\n"); errs++; }
    if (y < 0)      { out(" year invalid\n"); errs++; }
    if (mo < 1 || mo > 12) { out(" month invalid\n"); errs++; }
    else {
        int dm = mdays[mo - 1] + (mo == 2 && y >= 0 && y % 4 == 0);
        if (d < 0 || d > dm) { out(" day invalid\n"); errs++; }
    }
    if (h < 0 || h > 24)  { out(" hour invalid\n"); errs++; }
    if (mi < 0 || mi > 60) { out(" minute invalid\n"); errs++; }
    if (se < 0 || se > 60) { out(" second invalid\n"); errs++; }
    if (t[6] & 0x80) out(" test-mode bit set (games\n reset the chip)\n");
    out(errs ? " -> games will say the\n    battery has run dry\n" : " all OK\n");

    /* Watch it for 6 seconds. */
    out("Watching for 6 s...\n");
    u8 lastSec = t[6];
    int changes = 0;
    for (int f = 1; f <= 360; f++) {
        swiWaitForVBlank();
        if (f % 15) continue;
        u8 n[7];
        rtcRead(RTC_RD_DATETIME, n, 7);
        if (n[6] != lastSec) { changes++; lastSec = n[6]; }
        rtcFormat(s, sizeof s, n);
        printf("\x1b[22;0H %s  (%d)  ", s, changes);
    }
    printf("\n");
    rtcFormat(s, sizeof s, t);
    out("\n%s -> ", s);
    u8 e[7];
    rtcRead(RTC_RD_DATETIME, e, 7);
    rtcFormat(s, sizeof s, e);
    out("%s\n", s);
    GPIO_CTRL = 0;

    if (changes >= 5 && changes <= 7)
        out("TICKING: %d second changes in\n6 s. The clock runs.\n", changes);
    else if (changes == 0)
        out("FROZEN: no change in 6 s.\nThe chip answers but its\n"
            "32.768 kHz crystal isn't\nrunning.\n");
    else
        out("IRREGULAR: %d second changes\nin 6 s (expected 6).\n", changes);
    waitKey();
}

static void toolsMenu(void)
{
    static const char *const items[] = {
        "Cart info",
        "Game list (raw chain)",
        "Repair game list",
        "Dump save to SD",
        "Dump ROM lower 32MB",
        "Dump ROM upper 32MB",
        "Probe ROM flash chip",
        "Flash write test (1 block)",
        "SRAM layout test",
        "Battery check",
        "Restore name block from SD",
        "Clock check",
    };
    int sel = 0;
    for (;;) {
        int c = runMenu("Tools", items, sizeof items / sizeof items[0], &sel, true);
        switch (c) {
        case -1: return;
        case 0: actionCartInfo(); break;
        case 1: actionGameList(); break;
        case 2: actionRepairNames(); break;
        case 3: actionDumpSave(); break;
        case 4: actionDumpRomHalf(false); break;
        case 5: actionDumpRomHalf(true); break;
        case 6: actionProbe(); break;
        case 7: actionTestWrite(); break;
        case 8: actionSramProbe(); break;
        case 9: actionBatteryCheck(); break;
        case 10: actionRestoreNameBlock(); break;
        case 11: actionClockCheck(); break;
        }
    }
}

int main(void)
{
    consoleDemoInit();
    defaultExceptionHandler();   /* show a crash screen instead of freezing */

    if (!slot2Init()) {
        printf("ERROR: could not take control\nof Slot-2 (GBA slot).\n\n"
               "This needs an original DS or\nDS Lite running in DS mode.\n");
        for (;;) swiWaitForVBlank();
    }

    printf("Mounting SD...\n");
    g_fat = fatInitDefault();
    if (g_fat) {
        mkdir(OUTDIR, 0777);
        logOnly("\n==== ezf2tool session ====\n");
        flushLog();
    }

    static const char *const items[] = {
        "Write a game",
        "Delete a game",
        "Cart contents",
        "Back up all saves",
        "Restore a save",
        "Fix save areas",
        "Tools...",
    };
    int sel = 0;
    for (;;) {
        switch (runMenu("Main menu", items, sizeof items / sizeof items[0], &sel, false)) {
        case 0: actionAddGame(); break;
        case 1: actionDeleteGame(); break;
        case 2: actionCartSummary(); break;
        case 3: actionBackupSaves(); break;
        case 4: actionRestoreSave(); break;
        case 5: actionFixSaves(); break;
        case 6: toolsMenu(); break;
        }
    }
}
