# Undo install-windows.ps1: put the original putty.exe back.
#
#   powershell -ExecutionPolicy Bypass -File restore-windows.ps1 [-Target <dir>]
param([string]$Target = 'C:\Program Files\PuTTY')
$ErrorActionPreference = 'Stop'

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
           ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    $p = Start-Process powershell -Verb RunAs -Wait -PassThru -ArgumentList @(
        '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"", '-Target', "`"$Target`"")
    exit $p.ExitCode
}

$dest = Join-Path $Target 'putty.exe'
$backup = Join-Path $Target 'putty-original.exe'
if (-not (Test-Path $backup)) { Write-Host "No backup at $backup; nothing to restore."; exit 1 }
Copy-Item $backup $dest -Force
Remove-Item $backup
Write-Host "Restored $dest to $((Get-Item $dest).VersionInfo.ProductVersion)"
