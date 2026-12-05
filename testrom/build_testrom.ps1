# Builds testrom/ezf2test.gba: a self-checking GBA test ROM (green = OK).
$ErrorActionPreference = 'Stop'
$dkp = if ($env:DEVKITPRO -and (Test-Path $env:DEVKITPRO)) { $env:DEVKITPRO } else { 'C:\devkitPro' }
$bin = Join-Path $dkp 'devkitARM\bin'
$here = $PSScriptRoot

& (Join-Path $bin 'arm-none-eabi-gcc.exe') -mthumb -mthumb-interwork -O2 -Wall "-specs=gba.specs" `
    (Join-Path $here 'main.c') -o (Join-Path $here 'ezf2test.elf')
if ($LASTEXITCODE -ne 0) { throw 'gcc failed' }
& (Join-Path $bin 'arm-none-eabi-objcopy.exe') -O binary (Join-Path $here 'ezf2test.elf') (Join-Path $here 'code.bin')
python (Join-Path $here 'make_testrom.py') (Join-Path $here 'code.bin') (Join-Path $here 'ezf2test.gba')
& (Join-Path $dkp 'tools\bin\gbafix.exe') (Join-Path $here 'ezf2test.gba') '-tEZF2TEST' '-cEZFT' '-m01'
