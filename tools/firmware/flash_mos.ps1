# Flash the Mos core (ESP32-S31 470) — APP ONLY during the transition.
#
#   powershell -File tools/firmware/flash_mos.ps1 -Port COM5 -BuildDir "$env:TEMPmos\mos-core-flash"
#
# Transition mode keeps the vendor bootloader and partition table: it writes the
# app at 0x80000 and otadata at 0xd000, exactly like a vendor app update. Nothing
# else on the flash changes, so rollback is reflashing the vendor app.
#
# -Full changes the partition table (0x2000 / 0x8000 / 0xf000 / 0x20000). Only do
# that after a 16 MB backup (tools/firmware/backup_flash.ps1) and read
# docs/FLASHING.md.

param(
    [Parameter(Mandatory = $true)][string]$Port,
    [Parameter(Mandatory = $true)][string]$BuildDir,
    [string]$Esptool = 'esptool',
    [switch]$Full,
    [switch]$Yes
)

$ErrorActionPreference = 'Stop'
$dir = (Resolve-Path -LiteralPath $BuildDir).Path
$app = Join-Path $dir 'mos_core.bin'
if (!(Test-Path -LiteralPath $app)) { throw "missing $app" }
# This helper's app-only offsets and rollback describe the transition layout.
# A peer-slot image must go through the reviewed full migration instead.
$stream = [System.IO.File]::OpenRead($app)
try {
    [void]$stream.Seek(0x120, [System.IO.SeekOrigin]::Begin)
    $marker = New-Object byte[] 8
    [void]$stream.Read($marker, 0, 8)
} finally { $stream.Dispose() }
if ([System.Text.Encoding]::ASCII.GetString($marker) -eq 'MOSWITCH') {
    throw 'Peer-slot image: use plan_host_migration.py and an approved full migration. Transition flash refused.'
}
if (!(Get-Command $Esptool -ErrorAction SilentlyContinue)) { throw "esptool not found: pip install esptool, or pass -Esptool <path>" }

$appItem = Get-Item -LiteralPath $app
$commit = 'unknown'
try { $commit = (git -C (Join-Path $PSScriptRoot '..\..') rev-parse --short HEAD).Trim() } catch {}

if ($Full) {
    Write-Host 'FULL mode: bootloader + partition table will be replaced (0x2000 / 0x8000 / 0xf000 / 0x20000).'
    $map = [ordered]@{
        '0x2000'  = Join-Path $dir 'bootloader/bootloader.bin'
        '0x8000'  = Join-Path $dir 'partition_table/partition-table.bin'
        '0xf000'  = Join-Path $dir 'ota_data_initial.bin'
        '0x20000' = $app
    }
    Write-Host 'Requires a 16 MB backup: tools/firmware/backup_flash.ps1.'
} else {
    Write-Host 'App-only mode: vendor bootloader and partition table stay; app + otadata are written.'
    $map = [ordered]@{
        '0xd000'  = Join-Path $dir 'ota_data_initial.bin'
        '0x80000' = $app
    }
}
foreach ($offset in $map.Keys) {
    if (!(Test-Path -LiteralPath $map[$offset])) { throw "missing $($map[$offset])" }
}

Write-Host "Port:      $Port"
Write-Host "Build:     $dir"
Write-Host "mos_core:  $([math]::Round($appItem.Length / 1MB, 2)) MB, $($appItem.LastWriteTime)"
Write-Host "Repo:      $commit"
Write-Host 'Rollback:  reflash the vendor app at 0x80000 (app-only mode changes nothing else).'

if (!$Yes) {
    $answer = Read-Host 'Type FLASH to continue'
    if ($answer -ne 'FLASH') { Write-Host 'Cancelled.'; exit 1 }
}

$arguments = @(
    '--chip', 'esp32s31', '-p', $Port, '-b', '460800',
    '--before', 'default-reset', '--after', 'watchdog-reset',
    'write-flash', '--flash-mode', 'dio', '--flash-size', '16MB', '--flash-freq', '80m'
)
foreach ($offset in $map.Keys) {
    $arguments += $offset
    $arguments += $map[$offset]
}
& $Esptool @arguments
if ($LASTEXITCODE -ne 0) { throw "esptool failed with exit code $LASTEXITCODE" }
Write-Host 'Flashed. Read the serial log at 115200; see docs/FLASHING.md.'
