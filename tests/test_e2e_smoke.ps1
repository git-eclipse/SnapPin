param(
    [string]$ExePath = (Join-Path (Split-Path $PSScriptRoot -Parent) "build\SnapPin.exe")
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path $ExePath)) {
    Write-Host "[FAIL] Executable not found: $ExePath"
    exit 1
}

function Get-SnapPinProcesses {
    Get-Process -Name "SnapPin" -ErrorAction SilentlyContinue
}

# Ensure no leftover instance before starting
$existing = @(Get-SnapPinProcesses)
if ($existing.Count -gt 0) {
    Write-Host "[INFO] Stopping $($existing.Count) pre-existing SnapPin process(es)..."
    Start-Process -FilePath $ExePath -ArgumentList "--quit" -Wait -ErrorAction SilentlyContinue | Out-Null
    Start-Sleep -Milliseconds 500
    Get-SnapPinProcesses | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 300
}

$failed = $false

# 1. --self-test gate
Write-Host "[TEST] Running --self-test..."
$stdoutFile = [System.IO.Path]::GetTempFileName()
$stderrFile = [System.IO.Path]::GetTempFileName()
try {
    $stProc = Start-Process -FilePath $ExePath -ArgumentList "--self-test" -PassThru -Wait `
        -RedirectStandardOutput $stdoutFile -RedirectStandardError $stderrFile
    $stOut = Get-Content -Path $stdoutFile -Raw -ErrorAction SilentlyContinue
    $stErr = Get-Content -Path $stderrFile -Raw -ErrorAction SilentlyContinue
    if ($stOut) { Write-Host $stOut.TrimEnd() }
    if ($stErr) { Write-Host "[STDERR] $($stErr.TrimEnd())" }
    if ($stProc.ExitCode -ne 0) {
        Write-Host "[FAIL] --self-test exited with code $($stProc.ExitCode)"
        $failed = $true
    } else {
        Write-Host "[PASS] --self-test exited 0"
    }
} finally {
    Remove-Item $stdoutFile, $stderrFile -Force -ErrorAction SilentlyContinue
}

# 2. Live tray process + 3s idle WorkingSet64 < 20 MB
Write-Host "[TEST] Starting live tray instance..."
$trayProc = Start-Process -FilePath $ExePath -PassThru
Start-Sleep -Seconds 3

$trayProc.Refresh()
if ($trayProc.HasExited) {
    Write-Host "[FAIL] Live tray process exited prematurely (code $($trayProc.ExitCode))"
    $failed = $true
} else {
    $wsBytes = $trayProc.WorkingSet64
    $wsMb = [Math]::Round($wsBytes / 1MB, 2)
    $limitBytes = 20MB
    if ($wsBytes -ge $limitBytes) {
        Write-Host "[FAIL] Idle WorkingSet64 = $wsMb MB (>= 20 MB limit)"
        $failed = $true
    } else {
        Write-Host "[PASS] Idle WorkingSet64 = $wsMb MB (< 20 MB limit)"
    }
}

# 3. Verify no capture overlay popped on startup & single-instance guard
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class SnapPinWinCheck {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindow(string cls, string title);
}
"@
if ([SnapPinWinCheck]::FindWindow("SnapPinCaptureOverlay", $null) -ne [IntPtr]::Zero) {
    Write-Host "[FAIL] Capture overlay unexpectedly opened on startup!"
    $failed = $true
} else {
    Write-Host "[PASS] Startup stays silently in background (no auto-capture overlay)"
}

Write-Host "[TEST] Verifying single-instance guard (second launch must NOT auto-capture)..."
$second = Start-Process -FilePath $ExePath -PassThru
$secondExited = $second.WaitForExit(5000)
Start-Sleep -Milliseconds 400
$procsAfter = @(Get-SnapPinProcesses)
if (-not $secondExited) {
    Write-Host "[FAIL] Second instance did not exit within 5 seconds"
    $failed = $true
    $second | Stop-Process -Force -ErrorAction SilentlyContinue
} elseif ($procsAfter.Count -ne 1) {
    Write-Host "[FAIL] Expected exactly 1 SnapPin process, found $($procsAfter.Count)"
    $failed = $true
} elseif ([SnapPinWinCheck]::FindWindow("SnapPinCaptureOverlay", $null) -ne [IntPtr]::Zero) {
    Write-Host "[FAIL] Second launch unexpectedly triggered capture overlay!"
    $failed = $true
} else {
    Write-Host "[PASS] Single-instance guard verified (1 process running, second exited cleanly with code $($second.ExitCode), no auto-capture)"
}

# 4. Graceful exit via --quit & no lingering process
Write-Host "[TEST] Sending --quit for clean exit..."
$quitProc = Start-Process -FilePath $ExePath -ArgumentList "--quit" -PassThru
$quitProc.WaitForExit(5000) | Out-Null

$deadline = (Get-Date).AddSeconds(5)
while ((Get-Date) -lt $deadline) {
    if (@(Get-SnapPinProcesses).Count -eq 0) { break }
    Start-Sleep -Milliseconds 200
}

$lingering = @(Get-SnapPinProcesses)
if ($lingering.Count -gt 0) {
    Write-Host "[FAIL] $($lingering.Count) lingering SnapPin process(es) after --quit"
    $lingering | Stop-Process -Force -ErrorAction SilentlyContinue
    $failed = $true
} else {
    Write-Host "[PASS] Clean exit verified (0 lingering SnapPin processes)"
}

if ($failed) {
    Write-Host "[FAIL] test_e2e_smoke failed."
    exit 1
}
Write-Host "[PASS] test_e2e_smoke: all checks passed."
exit 0
