# Backup the whole flash before changing the partition table.
#
#   powershell -File tools/firmware/backup_flash.ps1 -Port COM5 -Out "$env:USERPROFILE\Documents\mos-backup-$(Get-Date -f yyyyMMdd-HHmm).bin"
#
# Read-only: it only reads the 16 MB flash to a file. Running it costs a couple of minutes
# and is the difference between "restore in 3 minutes" and "the vendor model partition is gone".

param(
    [Parameter(Mandatory = $true)][string]$Port,
    [Parameter(Mandatory = $true)][string]$Out,
    [string]$Esptool = 'esptool',
    [switch]$Yes
)

$ErrorActionPreference = 'Stop'
if (!(Get-Command $Esptool -ErrorAction SilentlyContinue)) { throw "esptool not found: pip install esptool, or pass -Esptool <path>" }

Write-Host "Port: $Port"
Write-Host "Out:  $Out  (16 MB)"
if (!$Yes) {
    $answer = Read-Host "Type BACKUP to read the whole flash"
    if ($answer -ne 'BACKUP') { Write-Host 'Cancelled.'; exit 1 }
}

& $Esptool --chip esp32s31 -p $Port -b 460800 read-flash 0x0 0x1000000 $Out
if ($LASTEXITCODE -ne 0) { throw "esptool failed with exit code $LASTEXITCODE" }

$file = Get-Item -LiteralPath $Out
$hash = (Get-FileHash -LiteralPath $Out -Algorithm SHA256).Hash
Write-Host ("Backup: {0} ({1:N0} bytes) sha256 {2}" -f $file.FullName, $file.Length, $hash)
