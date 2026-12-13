/* Patch for games using Nintendo's EEPROM save library (EEPROM_V120-V126),
 * so they save to the EZ-Flash II's battery-backed SRAM. See eeprom.c. */
#ifndef EEPROM_H
#define EEPROM_H

#include <stdint.h>
#include <stdbool.h>
#include "flash1m.h"            /* F1mPatch, f1mApply: same patch format */

#define EEP_MAX      8          /* library copies handled per ROM */
#define EEP_OVERLAP  0x100      /* bytes a match may need past its start */
#define EEP_PAGES    2          /* save area: 8KB = 2 x 4KB SRAM pages */

typedef struct {
    int      ver;               /* 120..126, from the "EEPROM_V1xx" string */
    uint32_t rd[EEP_MAX], wr[EEP_MAX], id[EEP_MAX];
    int      nrd, nwr, nid;
    bool     overflow;
} EepScan;

/* ver: the three digits after "EEPROM_V" (e.g. 124). */
void eepInit(EepScan *s, int ver);

/* Feed the ROM file in chunks. buf holds file bytes [fileOff, fileOff+len).
 * Consecutive chunks must overlap by EEP_OVERLAP bytes; matches starting in
 * the last EEP_OVERLAP bytes are left for the next chunk unless last. */
void eepScanChunk(EepScan *s, const uint8_t *buf, uint32_t len,
                  uint32_t fileOff, bool last);

/* Build the patches. Returns their number, or 0 with *err set. */
int eepBuild(const EepScan *s, F1mPatch *out, int max, const char **err);

#endif
