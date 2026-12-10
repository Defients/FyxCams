# Packages the FyxCam portable distribution into a single folder.
# The folder is self-contained (static MSVC runtime, no dependencies).
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File scripts\package-portable.ps1 [-OutputDir <path>]
#
# After packaging, register the media source once per machine (elevated):
#   FyxCam.Install.exe --in-place
# See README.md "Portable mode" for the rules that apply.

param(
    [string]$OutputDir = (Join-Path $PSScriptRoot "..\dist\FyxCam-Portable")
)

$ErrorActionPreference = "Stop"
$repoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
$buildDir = Join-Path $repoRoot "build"

$required = @(
    "FyxCam.Controller.exe",
    "FyxCam.Capture.exe",
    "FyxCam.Install.exe",
    "FyxCam.MFSource.dll"
)

foreach ($file in $required) {
    if (-not (Test-Path (Join-Path $buildDir $file))) {
        Write-Error "missing build artifact: $file - build first (scripts\build.ps1 -Configuration Release)"
        exit 1
    }
}

if (Test-Path $OutputDir) {
    Remove-Item $OutputDir -Recurse -Force
}
New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null

foreach ($file in $required) {
    Copy-Item (Join-Path $buildDir $file) (Join-Path $OutputDir $file)
}

$quickstart = @"
FyxCam - portable quickstart
============================

ONE-TIME SETUP (per machine, requires administrator):

    1. Open an administrator terminal in this folder
    2. Run:  FyxCam.Install.exe --in-place

    This registers the virtual camera driver component WHERE IT SITS -
    nothing is copied anywhere else. Do not move or delete this folder
    afterwards without first running:  FyxCam.Install.exe --uninstall

    Keep this folder OUT of cloud-synced directories (OneDrive/Dropbox):
    files-on-demand can evict the DLL and break the camera.

DAILY USE:

    Run FyxCam.Controller.exe
      - "New instance" to create a camera
      - pick source (Monitor/Window/Webcam), resolution, fps, device name
      - Save, then Start
      - the camera appears in apps as "FyxCam <name> (Windows Virtual Camera)"

    Closing the window keeps FyxCam running in the system tray.
    "Exit" in the tray menu stops everything.

COMMAND LINE (optional):

    FyxCam.Capture.exe --instance demo --camera --monitor 0
    FyxCam.Capture.exe --instance demo --camera --webcam "Logi"
    FyxCam.Capture.exe --help

UNINSTALL:

    FyxCam.Install.exe --uninstall   (administrator, removes registration)
    then delete this folder.

Per-machine config and logs live under %LOCALAPPDATA%\FyxCam.
"@

Set-Content -Path (Join-Path $OutputDir "QUICKSTART.txt") -Value $quickstart -Encoding UTF8

Write-Output "portable package created: $OutputDir"
Get-ChildItem $OutputDir | ForEach-Object { Write-Output ("  " + $_.Name + "  (" + [math]::Round($_.Length/1KB) + " KB)") }
