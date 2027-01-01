# Monitor the Mos console over USB-C (USB-Serial-JTAG) and keep a log.
#
#   powershell -File tools\firmware\monitor.ps1
#   powershell -File tools\firmware\monitor.ps1 -Out crash.log -Seconds 60
#   powershell -File tools\firmware\monitor.ps1 -Match "mos.app","Guru","crash" -Reset
#
# Writes every line to the log file (default: %TEMP%mos\mos-monitor.log)
# and prints the ones that match -Match (or all of them when no filter is set).
# -Reset pulses the reset line first, so a boot/crash is captured from the top.
# DTR/RTS are kept low by default: on this board toggling them resets the chip
# and can drop the USB port.
param(
    [string]$Port = "COM5",
    [int]$Baud = 115200,
    [string]$Out = "",
    [string[]]$Match = @(),
    [switch]$Reset,
    [int]$Seconds = 0,
    [switch]$All
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($Out)) {
    $Out = Join-Path $env:TEMP "mos\mos-monitor.log"
}
$dir = Split-Path -Parent $Out
if ($dir -and -not (Test-Path -LiteralPath $dir)) {
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
}

$sp = New-Object System.IO.Ports.SerialPort $Port, $Baud, "None", 8, "One"
$sp.ReadTimeout = 300
$sp.DtrEnable = $false
$sp.RtsEnable = $false
try {
    $sp.Open()
} catch {
    Write-Error "cannot open ${Port} at $Baud`: $($_.Exception.Message)"
    exit 1
}

Write-Host "monitor: $Port @ $Baud -> $Out (Ctrl+C to stop)"
if ($Match.Count -gt 0) {
    Write-Host "filter : $($Match -join ', ')"
}
if ($Reset) {
    $sp.RtsEnable = $true
    Start-Sleep -Milliseconds 200
    $sp.RtsEnable = $false
    Write-Host "reset  : pulsed"
}

$writer = New-Object System.IO.StreamWriter($Out, $true, [System.Text.Encoding]::UTF8)
$writer.AutoFlush = $true
$buffer = New-Object System.Text.StringBuilder
$started = Get-Date
$printed = 0

function Emit([string]$line) {
    $stamp = (Get-Date).ToString("HH:mm:ss.fff")
    $writer.WriteLine("[$stamp] $line")
    $show = $All -or ($Match.Count -eq 0)
    if (-not $show) {
        foreach ($m in $Match) {
            if ($line -match $m) { $show = $true; break }
        }
    }
    if ($show) {
        Write-Host $line
    }
}

try {
    while ($true) {
        if ($Seconds -gt 0 -and ((Get-Date) - $started).TotalSeconds -ge $Seconds) {
            break
        }
        $chunk = $sp.ReadExisting()
        if ([string]::IsNullOrEmpty($chunk)) {
            Start-Sleep -Milliseconds 40
            continue
        }
        [void]$buffer.Append($chunk)
        $text = $buffer.ToString()
        $last = $text.LastIndexOf("`n")
        if ($last -lt 0) { continue }
        $complete = $text.Substring(0, $last + 1)
        $rest = $text.Substring($last + 1)
        [void]$buffer.Clear()
        [void]$buffer.Append($rest)
        foreach ($line in ($complete -split "`r?`n")) {
            if ($line.Length -gt 0) { Emit $line }
        }
    }
} finally {
    if ($buffer.Length -gt 0) { Emit $buffer.ToString() }
    $writer.Flush()
    $writer.Close()
    $sp.Close()
}

Write-Host "monitor: stopped, log at $Out"
