# Builds testrom/hooktest.gba (in-game hotkey / cheat test, see hooktest.c)
# and testrom/hooktest.cht (its test cheat).
$ErrorActionPreference = 'Stop'
$dkp = if ($env:DEVKITPRO -and (Test-Path $env:DEVKITPRO)) { $env:DEVKITPRO } else { 'C:\devkitPro' }
$bin = Join-Path $dkp 'devkitARM\bin'
$here = $PSScriptRoot

& (Join-Path $bin 'arm-none-eabi-gcc.exe') -mthumb -mthumb-interwork -O2 -Wall "-specs=gba.specs" `
    (Join-Path $here 'hooktest.c') -o (Join-Path $here 'hooktest.elf')
if ($LASTEXITCODE -ne 0) { throw 'gcc failed' }
& (Join-Path $bin 'arm-none-eabi-objcopy.exe') -O binary (Join-Path $here 'hooktest.elf') (Join-Path $here 'hooktest.gba')
& (Join-Path $dkp 'tools\bin\gbafix.exe') (Join-Path $here 'hooktest.gba') '-tHOOKTEST' '-cEZHT' '-m01'
if ($LASTEXITCODE -ne 0) { throw 'gbafix failed' }
Set-Content -Encoding ascii (Join-Path $here 'hooktest.cht') "[Green screen]`r`nON=2001000,5A`r`n`r`n[GameInfo]`r`nName=hooktest`r`nSystem=GBA`r`nText=`r`n"
Write-Host "Built: $(Join-Path $here 'hooktest.gba') and hooktest.cht"
