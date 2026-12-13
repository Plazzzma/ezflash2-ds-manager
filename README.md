# ezflash2-ds-manager

Manage an **EZ-Flash II** (tested on an EZ-Flash II **Power Star**, 512 Mbit) GBA
flash cartridge **from a Nintendo DS** — no original EZ-Writer USB linker and no
Windows XP-era EZ Client needed.

Lost the writer that came with your EZ-Flash II? Put the cart in Slot-2 of a DS,
run `ezf2tool.nds` from a Slot-1 flashcart, and you can:

- **Write a game** from the SD card onto the cart (it shows up in the EZ-Flash's
  own boot menu, with its name, ready to play)
- **Delete a game** (later games are moved down to close the gap)
- **Back up and restore saves** as standard `.sav` files (emulator-compatible)
- **Fix save areas** so every game gets its own slice of the cart's save memory
- **Back up the whole cart** (both 32 MB halves) to the SD card

Everything was worked out by reverse-engineering the EZ-Flash II's boot menu
("EZLoader") and testing on real hardware. Details are in
[docs/HARDWARE.md](docs/HARDWARE.md).

> **Use at your own risk.** This writes to your flash cart. Back up the whole cart
> first (Tools → *Dump ROM lower/upper 32MB*) and keep the files on your PC.
> This project is not affiliated with the EZ-Flash team.

## What you need

- An **original Nintendo DS or DS Lite**. The DSi and 3DS have no GBA slot.
- A **Slot-1 DS flashcart** with an SD card, able to run current homebrew.
  Many R4-style clone cards can't start homebrew built with current devkitPro
  (they hang on "Loading..."); installing
  [TWiLight Menu++](https://wiki.ds-homebrew.com/twilightmenu/installing-flashcard)
  on the card fixes that.
- An **EZ-Flash II** in Slot-2.

## Quick start

1. Download `ezf2tool.nds` from the
   [Releases](../../releases) page (or build it, see below) and copy it to the
   SD card.
2. Put your `.gba` files in a folder called `ezf2` on the SD card.
3. Insert the EZ-Flash II in Slot-2 and start `ezf2tool`.
4. **First time:** run Tools → *Dump ROM lower 32MB* and *Dump ROM upper 32MB*,
   then *Back up all saves*, and copy the `ezf2` folder to your PC.
5. Use **Write a game** / **Delete a game**. Then start the DS in GBA mode and
   pick the game from the EZ-Flash menu as usual.

Files the tool creates (all in `ezf2/` on the SD card):

| File | What it is |
|---|---|
| `log.txt` | Everything the tool printed, for troubleshooting |
| `rom_lower.bin`, `rom_upper.bin` | Full cart backup (2 × 32 MB) |
| `saves/<game>.sav` | Save backups (previous copy kept as `.old.sav`) |
| `unit_*.bin`, `names_block.bin` | Automatic backups taken before erasing anything you keep |

## Main menu

| Item | What it does |
|---|---|
| Write a game | Pick a `.gba` from `ezf2/`, check that the cart has enough game **and** save space, write it after the last game, verify every 256 KB, add its menu name, link it into the EZ menu. If the game is already on the cart, it offers to **update that copy in place** instead (e.g. to change cheats): only the changed 256 KB blocks are rewritten, and the save and menu position are kept |
| Delete a game | Backs up the game's save, moves later games down, updates the menu names, moves later saves down |
| Cart contents | Games, their sizes and save sizes, free game space and free save space |
| Back up all saves | Every game's save → `ezf2/saves/<menu name>.sav` |
| Restore a save | Pick a game and a `.sav` file; the current save is backed up first, the result is verified |
| Fix save areas | Repoints the save code of games patched by the EZ Client so no two games share save memory |
| Tools... | Cart info, raw game list, repair game list, dumps, chip probe, write test, SRAM test, battery check, restore name block, clock check (reads the cart's clock chip and checks that it ticks) |

## Supported games / save types

| Save type | Status |
|---|---|
| No save | ✅ |
| SRAM (32 KB) | ✅ native, no patch needed |
| Flash 64 KB (`FLASH_V`, `FLASH512_V`) | ✅ the cart emulates the chip |
| Flash 128 KB (`FLASH1M_V103`, e.g. Pokémon) | ⚠️ patched while writing, like the EZ Client does (checked on Pokémon Emerald; other games with a different version of the save code are refused). Games the EZ Client wrote also work, and *Fix save areas* corrects them |
| EEPROM (`EEPROM_V120`–`V126`) | ✅ patched while writing, like the EZ Client does: the save moves to 8 KB of SRAM (tested on hardware with *The Minish Cap*, `EEPROM_V124`; other versions are matched like the EZ Client matches them). `EEPROM_V111` is refused. Restore accepts 512-byte (4 Kbit) and 8 KB `.sav` files |

The cart has 512 KB of battery-backed save SRAM. The tool refuses to write a game
if there isn't enough free save memory left (four Pokémon games use all of it).

## In-game hotkeys and cheats

When writing a game, the tool can add hotkeys to it (it asks):

| Keys | Effect |
|---|---|
| R + A + B + SELECT + START | Back to the EZ-Flash menu |
| L + R + START | Cheats on (the default) |
| L + R + SELECT | Cheats off |

For cheats, put a `.cht` file with the same name as the game next to it
(`ezf2/Game.gba` + `ezf2/Game.cht`); the tool then lets you pick which cheats
to include. The format is the one the EZ Client and EmuCheat use:

```
[Infinite Health]
ON=2011CA4,63;200A7C5,63
```

Each `ON=` line lists `address,byte,byte,...` groups separated by `;`
(addresses in EWRAM `2000000`-`203FFFF` or IWRAM `3000000`-`3007EFF`). The
bytes are written to RAM continuously while cheats are on.

Codes for cheat devices can be pasted in as printed (one or several per line)
under a `[Name]` heading; the tool converts them:

```
[Max coins (CodeBreaker)]
33003D10 0063

[99 coins (GameShark)]
8C1A761B 31E2378B
```

- **CodeBreaker** (`XXXXXXXX YYYY`, unencrypted): 8- and 16-bit writes, 16-bit
  OR / AND, and "if equal / not equal" conditions (types 2, 3, 6, 7, 8, A).
- **GameShark / Action Replay v1-v2** and **Action Replay v3 / GameShark SP**
  (`XXXXXXXX YYYYYYYY`, encrypted): 8-, 16- and 32-bit writes and conditions
  that guard the next code(s) (GameShark D / E; Action Replay v3's =, !=, <, >
  and AND tests). The two formats look alike; the tool decodes each cheat with
  both devices' keys and uses the one that gives valid codes.
- **Action Replay v3 ROM patches** are applied to the game when it's written.
  They're marked `(ROM)` in the cheat list and stay on: L+R+SELECT doesn't
  turn them off (update the game without the cheat to remove it).

Conditions are how "press a button" cheats work: e.g. `74000130 03FE` then
`33003C56 00FF` (CodeBreaker) writes only while A alone is held. Master
codes are skipped automatically. A cheat with a code type that isn't
supported (the cheat device's own button, pointers, adds, multi-line blocks,
encrypted CodeBreaker codes after a `9xxxxxxx` line) is left out whole, and
the tool says how many were left out.
To change the cheats later, write the same game again and choose **update
that copy**.

The hotkeys work by hooking the places where the game reads the buttons, the
same way the EZ Client does (see [docs/HARDWARE.md](docs/HARDWARE.md)). Games
that read the buttons in an unusual way can't be hooked; the tool says so.
Tested on hardware with the hotkey test ROM and Mario Kart: Super Circuit
(8 hooks, cheat toggling and return to the menu).

## Building

1. Install [devkitPro](https://github.com/devkitPro/installer/releases) with
   **NDS Development** selected.
2. Windows: run `.\build.ps1` (it builds in `%TEMP%` because `make` can't handle
   spaces in paths, then copies `ezf2tool.nds` here).
   Linux/macOS: run `make` with devkitPro's environment set up.

`build.ps1` also produces `ezf2tool_ds.nds`, the same program marked as a plain
DS ROM, for old flashcart menus that choke on DSi-enhanced files.

### Self-checking test ROM

`testrom/` contains a tiny GBA ROM (no save) with 2 MB of generated data. At boot
it re-checks every word: **green screen = all data correct**, red = mismatch.
Useful for testing writes without risking a real game. Build it with
`testrom\build_testrom.ps1`.

`testrom\build_hooktest.ps1` builds `hooktest.gba` and `hooktest.cht`, a tiny
ROM for testing the hotkeys: red screen, green when its test cheat is on,
white while A is held.

## Credits

- [YoshKoz/ez-flash-ii-usb-flasher](https://github.com/YoshKoz/ez-flash-ii-usb-flasher):
  the EZ-Flash CPLD unlock/lock sequence, captured from the original EZ Client.
- [Dartz150/EZFlash3in1](https://github.com/Dartz150/EZFlash3in1): NDS homebrew
  writer for the EZ-Flash 3in1, a useful reference.
- [devkitPro](https://devkitpro.org/) (devkitARM, libnds, calico, libfat).

## License

[MIT](LICENSE)
