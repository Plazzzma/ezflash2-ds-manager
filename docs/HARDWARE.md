# EZ-Flash II (Power Star) — hardware notes

Everything here was found by disassembling the cart's own boot menu
("EZLoader", which ships on the cart) and by testing on one EZ-Flash II Power
Star 512 Mbit. Other EZ-Flash II revisions may differ: the EZLoader supports
several chip types and reads its configuration from its own header.

Addresses: `08xxxxxx`/`09xxxxxx` are GBA bus addresses; "window offset" is the
offset inside the 32 MB GBA ROM window; "cart offset" is the offset in the
whole 64 MB cart.

## CPLD registers

All registers are written as 16-bit values wrapped in the unlock/lock sequence
(from YoshKoz/ez-flash-ii-usb-flasher, identical in the EZLoader):

```
09FE0000 = D200
08000000 = 1500
08020000 = D200
08040000 = 1500
<register> = value
09FC0000 = 1500        ; lock
```

| Register | Meaning |
|---|---|
| `09880000` | ROM page, unit 32 KB. `0x0000` = lower 32 MB, `0x0400` = upper 32 MB. The EZLoader launches a game by setting the page to the game's offset / 32 KB and soft-resetting. |
| `09C40000` | Flash write enable: `1500` on, `D200` off. The flash chips ignore all commands while it is off. |
| `09C00000` | Save-RAM page (see *Saves*). |
| `09E00000` | Unknown; the EZLoader sets it with the same wrapper. |

From a DS (libnds 2.x / calico), call `gbacartOpen()` before touching the GBA
slot: calico keeps the GBA address space blocked by the MPU until then.

## ROM flash

- Intel-style command set. On the tested cart the chips identify as `001C`/`002B`
  (CFI: 8 MB each, 8 × 8 KB + 127 × 64 KB blocks, 256-byte write buffer).
- **Four chips per 32 MB half, interleaved in 8 KB stripes**: window offset bits
  13–14 select the chip. Chip address of window offset `o` is
  `((o >> 15) << 13) | (o & 0x1FFF)`.
  - A 64 KB chip block therefore covers a 256 KB, 256 KB-aligned "erase unit" of
    the window. Erase and read-array commands must be sent to all four chips:
    unit `+0`, `+0x2000`, `+0x4000`, `+0x6000`.
  - A chip left in status mode reads `0x0080` across a wide range until it gets
    `0xFF`.
- **Boot-block layout differs per chip.** Chip 0 is bottom-boot (8 KB blocks at
  chip address 0). Chip 3 is top-boot: its first block is 64 KB, i.e. eight 8 KB
  stripes at window `0x6000 + j*0x8000`, including EZLoader code at
  `0x6000`–`0x7FFF`. Read the chip's own CFI before erasing inside the first
  256 KB.
- Commands used by the EZLoader for this chip type (header `0xBB` = 0, `0xBF`
  bits 0–2 = 2):
  - Erase: `20`, `D0` → poll until status reads exactly `0x0080` → `FF`.
    No block unlock is needed.
  - Word program: `40`, data → poll `0x0080`.
  - Buffered program: `41`, 128 data words, `0E`, `D0` → poll → `FF`.
    ezf2tool uses this for whole 256 KB units, starting one 256-byte chunk on
    each of the four chips before polling, so the chips program in parallel.

## Game list ("chain")

The EZLoader (256 KB at cart offset 0) is entry 0. Each entry is a GBA header
with EZ fields:

| Header byte | Meaning |
|---|---|
| `B5` | `C0` (set by the EZ Client) |
| `B8`–`B9` | Entry size in 32 KB units; the next entry starts right after |
| `BA` | Save size in 4 KB SRAM pages (`0x20` = 128 KB) |
| `BC` | `03` (set by the EZ Client; not read by the EZLoader) |
| `BD` | Standard GBA header checksum (recomputed) |
| `BE` | `CE` = more entries follow, `CF` = last entry |

Appending a game only needs `CF`→`CE` on the previous last entry (clears one bit,
no erase).

## Menu tables (inside the EZLoader block)

- **Names** at cart `0xFA00`: records `[0x18][len][name]`, terminated by `0xFF`,
  at most `0x500` bytes parsed, matched to games by list order. The menu shows
  these, not the GBA header titles. A game without a record shows as a blank
  line.
- **Config block** at `08007308`: (tag, pointer) pairs `52137896` → splash image,
  `AD326745` → menu background, `AB3D4562` → password table; words 6–7 are the
  image sizes. Without images the EZ Client stores tag + 1 as the pointer. A cart
  written by a newer EZ Client (blue splash, clouds background) has the same
  EZLoader code, with the images at `08010000` and the password table after them
  (`08015BF0`).
- **Passwords**: an 8-byte-per-game table (cart `0xA5C4` on a cart without
  images). If a game's
  first byte is non-zero, the menu asks for a PASSWORD. The EZ Client writes
  zeros; blank flash (`FF`) therefore means "locked".

## Saves

- **512 KB battery-backed SRAM**, 128 pages × 4 KB. Register `09C00000` selects
  the page shown at the start of the 64 KB GBA save window; the window continues
  through the following pages and wraps. Bit 7 of the value is ignored.
- The save area answers a flash ID query with **`32:1B`** (Panasonic 64 KB) but
  also takes plain writes: the CPLD emulates a 64 KB flash chip over the SRAM.
  So SRAM and 64 KB flash games need no patch.
- At launch the EZLoader sets the page to the running total of the `BA` values
  of all earlier entries.
- 128 KB flash (`FLASH1M`) games are patched by the EZ Client: the bank-switch
  routine becomes "unlock; `09C00000 = (bank << 4) + C`; lock". `C` must equal the
  game's page from the running total. On the tested cart the EZ Client had
  written inconsistent values (two games shared a save area); *Fix save areas*
  rewrites them.
  The full EZ Client patch for `FLASH1M_V103` (found by comparing a clean
  Pokémon Emerald with the EZ Client's copy) changes 7 places: bank switch, ID
  read (command writes become reads), ID check (forced to `1362`), chip and
  sector erase (return 0), byte and sector program (bank switch, then plain
  stores). Its byte-program routine ignores the sector inside the bank (a
  `lsls` where a `lsrs` belongs), so single-byte writes land in the bank's
  first sector; `source/flash1m.c` does the same patch with that fixed.
- Games may run across the 32 MB boundary: the EZLoader launches by 32 KB page.
- EEPROM games are patched by the EZ Client too (seen in two `EEPROM_V124`
  games it wrote): `ReadEepromDword` and `ProgramEepromDword(Ex)` become byte
  copies from/to SRAM `0E000000 + block × 8`, most significant byte first, and
  the game gets `BA = 2` (8 KB). `VerifyEepromDword` calls `ReadEepromDword`, so
  it is covered. `source/eeprom.c` does the same.
- A game's save is its `BA` pages starting at its page, which is exactly the
  standard `.sav` layout.

## In-game hotkeys (EZ Client "Soft Reset" / "GoldenFinger")

Found by reading the EZ Client 3.25 program (not run). When writing a game
with these options, the EZ Client:

- hooks every `ldr rN, =0x04000130` (KEYINPUT) in the game listed in its
  encrypted per-game database `Sysbin/ez_flash.bin`; for the games checked,
  that list is exactly every such Thumb instruction in the ROM;
- replaces the literal with the address of a copy of its hook and the next
  instruction with `bx rN`; the hook redoes both and returns through a spare
  register named in the database;
- puts the hook copies and the cheat list in the last 32 KB of the ROM.

Its hook: R+A+B+SELECT+START = unlock, `09880000 = 0`, lock, SoftReset (back
to the EZ menu); A+B+SELECT+START = restart the game; L+R+START / L+R+SELECT
= cheats on / off (state in `03007FFA`); cheats are address / value / size /
repeat entries, written every 15th call.

This tool does the same with its own code (`source/hook.c`, `gbahook.s`). It
finds the hook sites itself (`ldr rN, =KEYINPUT` directly followed by
`ldrh rX, [rN]`, the literal used by nothing else, no branch to the `ldrh`),
returns through the stack instead of a spare register, keeps the CPU flags,
keeps its state at `03007FF4`, and puts its code in the ROM's end padding or
after its end.

## Clock (RTC)

A Seiko S-3511 on the GPIO port, as on Pokémon carts, used the same way by the
EZLoader's clock screen (ROM `08005768`-) and by games: `080000C4` data (bit 0
SCK, bit 1 SIO, bit 2 CS), `080000C6` direction, `080000C8` = 1 to make the port
readable. No CPLD setup is needed, and games launched from the menu reach it
(Pokémon Emerald's clock works on a cart whose clock ticks). Tools → *Clock check*
reads it without changing anything.

## EZLoader internals (for reference)

- At boot, ROM `07D94`–`0A5C4` is copied to IWRAM `0300004C`; the flash
  erase/program routines run from there.
- Game-list walker: IWRAM `03000260`. Name table reader: ROM `08000704`.
  Password check: ROM `08001B62`. Save page helper: ROM `080054B4`.
