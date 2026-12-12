/* Patch for games using Nintendo's 128KB flash save library (FLASH1M_V103),
 * so they save to the EZ-Flash II's paged SRAM. See flash1m.c. */
#ifndef FLASH1M_H
#define FLASH1M_H

#include <stdint.h>
#include <stdbool.h>

#define F1M_ANCHOR_LEN 36       /* bytes of SwitchFlashBank + its literals */
#define F1M_SPAN       0x8F4    /* library bytes f1mBuild() needs, from the anchor */
#define F1M_MAX        8
#define F1M_MAXLEN     0x48

typedef struct {
    uint32_t off;               /* file offset */
    uint16_t len;
    uint8_t  data[F1M_MAXLEN];
} F1mPatch;

/* Offset of the library's SwitchFlashBank in buf[0..len), or -1. */
long f1mFindAnchor(const uint8_t *buf, uint32_t len);

/* lib = F1M_SPAN file bytes starting at the anchor (file offset libOff).
 * page = the game's first 4KB save page (running total of the menu's BA
 * values). Returns the number of patches, or 0 with *err set if the library
 * isn't the known version. */
int f1mBuild(const uint8_t *lib, uint32_t libOff, uint8_t page,
             F1mPatch *out, const char **err);

/* Apply the patches to buf, which holds file bytes [bufOff, bufOff+len). */
void f1mApply(const F1mPatch *p, int n, uint8_t *buf, uint32_t bufOff, uint32_t len);

#endif
