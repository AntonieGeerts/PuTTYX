# Install PuTTYX over the installed PuTTY, so every existing shortcut
# (Start Menu, desktop, taskbar, PATH) opens the new version.
#
#   powershell -ExecutionPolicy Bypass -File install-windows.ps1 [-Source <putty.exe>] [-Target <dir>]
#
# Needs administrator rights (it writes to Program Files); it re-launches
# itself elevated if necessary. The original putty.exe is kept once as
# putty-original.exe next to it; restore-windows.ps1 puts it back.
param(
    [string]$Source = (Join-Path $PSScriptRoot '..\dist\putty.exe'),
    [string]$Target = 'C:\Program Files\PuTTY',
    [string]$Log = ''
)
$ErrorActionPreference = 'Stop'

function Say($msg) { Write-Host $msg; if ($Log) { Add-Content -Path $Log -Value $msg } }

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
           ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"",
              '-Source', "`"$Source`"", '-Target', "`"$Target`"")
    if ($Log) { $argList += @('-Log', "`"$Log`"") }
    $p = Start-Process powershell -Verb RunAs -ArgumentList $argList -Wait -PassThru
    exit $p.ExitCode
}

try {
    if (-not (Test-Path $Source)) { throw "New putty.exe not found: $Source" }
    $dest = Join-Path $Target 'putty.exe'
    $backup = Join-Path $Target 'putty-original.exe'
    if (-not (Test-Path $dest)) { throw "No installed PuTTY at $dest" }

    $running = Get-Process putty -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $dest }
    if ($running) { throw "PuTTY is running from $dest (pid $($running.Id -join ', ')). Close it and retry." }

    if (-not (Test-Path $backup)) {
        Copy-Item $dest $backup
        Say "Backed up original to $backup ($((Get-Item $backup).VersionInfo.ProductVersion))"
    } else {
        Say "Backup already present: $backup ($((Get-Item $backup).VersionInfo.ProductVersion))"
    }

    Copy-Item $Source $dest -Force
    $v = (Get-Item $dest).VersionInfo
    Say "Installed $dest : $($v.ProductVersion) (file version $($v.FileVersion))"
    exit 0
} catch {
    Say "FAILED: $($_.Exception.Message)"
    exit 1
}
