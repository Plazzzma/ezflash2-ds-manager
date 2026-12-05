# Builds ezf2tool.nds with devkitPro.
# make can't handle spaces in paths (this folder has several), so the
# sources are copied to %TEMP%\ezf2tool-build, built there, and the .nds
# is copied back here.
$ErrorActionPreference = 'Stop'

$dkp = if ($env:DEVKITPRO -and (Test-Path $env:DEVKITPRO)) { $env:DEVKITPRO } else { 'C:\devkitPro' }
$bash = Join-Path $dkp 'msys2\usr\bin\bash.exe'
if (-not (Test-Path $bash)) {
    throw "devkitPro not found at $dkp. Install it with the devkitPro Graphical Installer (select 'NDS Development')."
}

$work = Join-Path $env:TEMP 'ezf2tool-build'
if ($work -match ' ') { throw "Temp path contains spaces: $work" }
if (Test-Path $work) { Remove-Item -Recurse -Force $work }
New-Item -ItemType Directory $work | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'Makefile') $work
Copy-Item -Recurse (Join-Path $PSScriptRoot 'source') $work

$drive = $work.Substring(0, 1).ToLower()
$unixWork = "/$drive" + ($work.Substring(2) -replace '\\', '/')

& $bash -lc "cd '$unixWork' && make"
if ($LASTEXITCODE -ne 0) { throw "make failed (exit $LASTEXITCODE)" }

Copy-Item (Join-Path $work 'ezf2tool.nds') $PSScriptRoot -Force
Write-Host "Built: $(Join-Path $PSScriptRoot 'ezf2tool.nds')"

# Variant for old flashcart kernels (original R4 and clones): mark the ROM
# as DS-only (unit code 0x00 instead of 0x02 "DSi-enhanced") and fix the
# header CRC. The DSi-only parts of the file are then ignored by loaders.
$dsOnly = Join-Path $PSScriptRoot 'ezf2tool_ds.nds'
$bytes = [IO.File]::ReadAllBytes((Join-Path $PSScriptRoot 'ezf2tool.nds'))
$bytes[0x12] = 0x00
[IO.File]::WriteAllBytes($dsOnly, $bytes)
& (Join-Path $dkp 'tools\bin\ndstool.exe') -f $dsOnly | Out-Null
if ($LASTEXITCODE -ne 0) { throw "ndstool -f failed (exit $LASTEXITCODE)" }
Write-Host "Built: $dsOnly (DS-only header, for old R4 kernels)"
