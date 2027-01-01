# Update mOS over USB on a device that already has the four-slot layout.
#
#   powershell -File tools/firmware/flash_mos.ps1 -Port COM5 -App install\mos.bin
#
# Writes only mOS, at 0x10000. Settings, the recovery app and the reader and
# writer firmware stay. For a first install, or a device on another layout, use
# install_args instead: docs/FLASHING.md.

param(
    [Parameter(Mandatory = $true)][string]$Port,
    [Parameter(Mandatory = $true)][string]$App,
    [string]$Esptool = 'esptool',
    [switch]$Yes
)

$ErrorActionPreference = 'Stop'
$app = (Resolve-Path -LiteralPath $App).Path
if (!(Get-Command $Esptool -ErrorAction SilentlyContinue)) { throw "esptool not found: pip install esptool, or pass -Esptool <path>" }

# The image must be mOS built for this layout: marker at 0x120, id at 0x130.
$bytes = [System.IO.File]::ReadAllBytes($app)
if ($bytes.Length -lt 0x200 -or $bytes.Length -gt 0x480000) { throw "$app is not the size of an mOS image" }
$marker = [System.Text.Encoding]::ASCII.GetString($bytes, 0x120, 8)
$id = [System.Text.Encoding]::ASCII.GetString($bytes, 0x130, 4)
if ($marker -ne 'MOSWITCH' -or $id -ne "mos$([char]0)") { throw "$app is not an mOS build for the four-slot layout" }

# The device must already use the layout.
$table = Join-Path ([System.IO.Path]::GetTempPath()) "mos-table-$PID.bin"
& $Esptool --chip esp32s31 -p $Port --after watchdog-reset read-flash 0x8000 0xc00 $table
if ($LASTEXITCODE -ne 0) { throw "could not read the device (exit code $LASTEXITCODE)" }
$read = [System.IO.File]::ReadAllBytes($table)
Remove-Item -LiteralPath $table
$slot = $null
for ($i = 0; $i -lt $read.Length -and $read[$i] -eq 0xAA -and $read[$i + 1] -eq 0x50; $i += 32) {
    if ($read[$i + 2] -eq 0 -and $read[$i + 3] -eq 0x10) {
        $slot = @([BitConverter]::ToUInt32($read, $i + 4), [BitConverter]::ToUInt32($read, $i + 8))
    }
}
if ($null -eq $slot -or $slot[0] -ne 0x10000 -or $slot[1] -ne 0x480000) {
    throw 'This device does not have the four-slot layout. Do a first install instead: docs/FLASHING.md. Nothing was written.'
}

Write-Host "Port: $Port"
Write-Host "mOS:  $app ($($bytes.Length) bytes)"
if (!$Yes) {
    $answer = Read-Host 'Type FLASH to continue'
    if ($answer -ne 'FLASH') { Write-Host 'Cancelled. Nothing was written.'; exit 1 }
}
& $Esptool --chip esp32s31 -p $Port -b 460800 --after watchdog-reset write-flash 0x10000 $app
if ($LASTEXITCODE -ne 0) { throw "esptool failed with exit code $LASTEXITCODE" }
Write-Host 'Done. Read the serial log at 115200; see docs/DEBUGGING.md.'
