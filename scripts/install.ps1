<#
.SYNOPSIS
    XcitedStream 1-Command Windows Installer (zero Administrator privileges required).

.DESCRIPTION
    Downloads the latest XcitedStream-windows-x64.exe from GitHub Releases, verifies its
    SHA-256 checksum against update-manifest.json, installs to %LOCALAPPDATA%\XcitedStream,
    and creates Start Menu and Desktop shortcuts.

.EXAMPLE
    irm https://raw.githubusercontent.com/skyking83/XcitedStream/main/scripts/install.ps1 | iex
#>

[CmdletBinding()]
param(
    [string]$InstallDir = (Join-Path $env:LOCALAPPDATA "XcitedStream"),
    [switch]$Uninstall,
    [switch]$NoDesktopShortcut,
    [switch]$Launch
)

$ErrorActionPreference = "Stop"

$Repo = "skyking83/XcitedStream"
$AssetName = "XcitedStream-windows-x64.exe"
$ReleaseBase = "https://github.com/$Repo/releases/latest/download"
$ExePath = Join-Path $InstallDir "XcitedStream.exe"
$StartMenuShortcut = Join-Path $env:APPDATA "Microsoft\Windows\Start Menu\Programs\XcitedStream.lnk"
$DesktopShortcut = Join-Path ([Environment]::GetFolderPath("Desktop")) "XcitedStream.lnk"

Write-Host ""
Write-Host "========================================================" -ForegroundColor Green
Write-Host "  XCITED STREAM - Windows Installer" -ForegroundColor White
Write-Host "========================================================" -ForegroundColor Green
Write-Host ""

if ($Uninstall) {
    Write-Host "[XcitedStream] Stopping any running XcitedStream process..." -ForegroundColor Cyan
    Get-Process -Name "XcitedStream" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 400
    Remove-Item -Path $StartMenuShortcut -Force -ErrorAction SilentlyContinue
    Remove-Item -Path $DesktopShortcut -Force -ErrorAction SilentlyContinue
    if (Test-Path $InstallDir) {
        Remove-Item -Path $InstallDir -Recurse -Force
    }
    Write-Host "[  OK  ] Uninstalled XcitedStream." -ForegroundColor Green
    return
}

# Architecture check
$arch = $env:PROCESSOR_ARCHITECTURE
if ($arch -ne "AMD64" -and $arch -ne "ARM64") {
    throw "Unsupported Windows architecture: $arch (64-bit Windows is required)."
}
if ($arch -eq "ARM64") {
    Write-Host "[XcitedStream] Windows ARM64 detected; installing x64 build (runs via Windows 11 Prism emulation)." -ForegroundColor Yellow
} else {
    Write-Host "[XcitedStream] Detected Windows x64 ($arch)." -ForegroundColor Cyan
}

# Stop running instance if updating
$running = Get-Process -Name "XcitedStream" -ErrorAction SilentlyContinue
if ($running) {
    Write-Host "[XcitedStream] Closing running XcitedStream instance..." -ForegroundColor Cyan
    $running | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500
}

New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
$tmpExe = "$ExePath.download"

Write-Host "[XcitedStream] Downloading $AssetName from GitHub Releases..." -ForegroundColor Cyan
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
Invoke-WebRequest -Uri "$ReleaseBase/$AssetName" -OutFile $tmpExe -UseBasicParsing

# Verify SHA-256 checksum against published update-manifest.json
try {
    $manifest = Invoke-RestMethod -Uri "$ReleaseBase/update-manifest.json" -UseBasicParsing
    if ($manifest.windowsSha256) {
        $actualHash = (Get-FileHash -Path $tmpExe -Algorithm SHA256).Hash.ToLowerInvariant()
        $expectedHash = $manifest.windowsSha256.ToLowerInvariant()
        if ($actualHash -ne $expectedHash) {
            Remove-Item -Path $tmpExe -Force -ErrorAction SilentlyContinue
            throw "SHA-256 verification failed (expected $expectedHash, got $actualHash)."
        }
        Write-Host "[  OK  ] SHA-256 verified ($($manifest.shortCommit))." -ForegroundColor Green
    }
} catch {
    if ($_.Exception.Message -like "SHA-256 verification failed*") { throw }
    Write-Host "[ WARN ] Could not fetch update-manifest.json for checksum verification; continuing." -ForegroundColor Yellow
}

Move-Item -Path $tmpExe -Destination $ExePath -Force
Write-Host "[  OK  ] Installed XcitedStream to: $ExePath" -ForegroundColor Green

# Create Start Menu & Desktop shortcuts
$wsh = New-Object -ComObject WScript.Shell
$sc = $wsh.CreateShortcut($StartMenuShortcut)
$sc.TargetPath = $ExePath
$sc.WorkingDirectory = $InstallDir
$sc.Description = "XcitedStream - Low-Latency Xbox Remote Play Client"
$sc.IconLocation = "$ExePath,0"
$sc.Save()
Write-Host "[  OK  ] Created Start Menu shortcut." -ForegroundColor Green

if (-not $NoDesktopShortcut) {
    $dsc = $wsh.CreateShortcut($DesktopShortcut)
    $dsc.TargetPath = $ExePath
    $dsc.WorkingDirectory = $InstallDir
    $dsc.Description = "XcitedStream - Low-Latency Xbox Remote Play Client"
    $dsc.IconLocation = "$ExePath,0"
    $dsc.Save()
    Write-Host "[  OK  ] Created Desktop shortcut." -ForegroundColor Green
}

Write-Host ""
Write-Host "XcitedStream is ready!" -ForegroundColor Green
Write-Host "  * Launch from Start Menu or Desktop -> XcitedStream"
Write-Host "  * Automatic GitHub updates are built in."
Write-Host ""

if ($Launch) {
    Start-Process -FilePath $ExePath -WorkingDirectory $InstallDir
}
