# Packages the FyxCam portable distribution into a single folder.
# The folder is self-contained (static MSVC runtime, no dependencies).
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File scripts\package-portable.ps1 [-OutputDir <new folder>] [-Zip]
#
# After packaging, register the media source once per machine (elevated):
#   FyxCams.Install.exe --in-place
# See README.md "Portable mode" for the rules that apply.

param(
    [string]$OutputDir = (Join-Path $PSScriptRoot "..\dist\FyxCams-Portable"),
    [string]$BuildDir = (Join-Path $PSScriptRoot "..\build"),
    [switch]$Zip
)

$ErrorActionPreference = "Stop"
$buildDirectory = (Resolve-Path -LiteralPath $BuildDir).Path
$cache = Join-Path $buildDirectory 'CMakeCache.txt'
if (-not (Test-Path -LiteralPath $cache -PathType Leaf) -or
    -not (Select-String -LiteralPath $cache -Pattern '^CMAKE_BUILD_TYPE:STRING=Release$' -Quiet)) {
    throw "Build the Release configuration before packaging: $buildDirectory"
}

$required = @(
    "FyxCams.Controller.exe",
    "FyxCams.Capture.exe",
    "FyxCams.Install.exe",
    "FyxCams.MFSource.dll"
)

foreach ($file in $required) {
    if (-not (Test-Path -LiteralPath (Join-Path $buildDirectory $file) -PathType Leaf)) {
        Write-Error "missing build artifact: $file - build first (scripts\build.ps1 -Configuration Release)"
        exit 1
    }
}

$OutputDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDir)
$zipPath = "$OutputDir.zip"
$hashPath = "$zipPath.sha256"
if ((Test-Path -LiteralPath $OutputDir) -or ($Zip -and ((Test-Path -LiteralPath $zipPath) -or (Test-Path -LiteralPath $hashPath)))) {
    throw "The destination exists. Choose a fresh -OutputDir to keep earlier packages intact: $OutputDir"
}
New-Item -ItemType Directory -Path $OutputDir | Out-Null

foreach ($file in $required) {
    Copy-Item -LiteralPath (Join-Path $buildDirectory $file) -Destination (Join-Path $OutputDir $file)
}

$shortcutCreator = @'
@echo off
setlocal
set "FYXCAMS_SHORTCUT_DIR=%~dp0"
powershell.exe -NoProfile -Command "$ErrorActionPreference = 'Stop'; $folder = $env:FYXCAMS_SHORTCUT_DIR; $exe = Join-Path $folder 'FyxCams.Controller.exe'; if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { throw 'Keep this shortcut creator beside FyxCams.Controller.exe.' }; $shell = New-Object -ComObject WScript.Shell; $link = $shell.CreateShortcut((Join-Path $folder 'FyxCams.lnk')); $link.TargetPath = $exe; $link.WorkingDirectory = $folder; $link.IconLocation = $exe + ',0'; $link.Description = 'Open FyxCams'; $link.Save()"
if errorlevel 1 (
    echo Could not create the FyxCams shortcut.
    pause
    exit /b 1
)
'@
Set-Content -LiteralPath (Join-Path $OutputDir "Create desktop shortcut.cmd") -Value $shortcutCreator -Encoding ASCII

$quickstart = @"
FyxCams - INTEN II portable quickstart
============================
Windows 11 x64 (build 22000 or later).

ONE-TIME SETUP (per machine, requires administrator):

    1. Open an administrator terminal in this folder
    2. Run:  FyxCams.Install.exe --in-place

    This registers the virtual camera driver component WHERE IT SITS -
    nothing is copied anywhere else. Do not move or delete this folder
    afterwards without first running:  FyxCams.Install.exe --uninstall

    Keep this folder OUT of cloud-synced directories (OneDrive/Dropbox):
    files-on-demand can evict the DLL and break the camera.

DAILY USE:

    Optional desktop shortcut: after extracting the ZIP to its permanent
    folder, double-click "Create desktop shortcut.cmd". It creates
    "FyxCams.lnk" beside the controller. Drag or copy the shortcut to the
    desktop and leave the application files together in their folder.
    If you relocate the application, run the shortcut creator again.

    Open the FyxCams shortcut or run FyxCams.Controller.exe
      - "New camera" to create a camera
      - drag Camera Bank entries or use Actions to reorder
      - pick source (Monitor/Window/Webcam), resolution, fps, device name
      - Start camera validates and saves your settings
      - when the viewfinder reports LIVE, select your named camera in the
        consuming app (Windows adds the "Windows Virtual Camera" suffix)

    If a new camera is missing in Discord, press Ctrl+R in Discord to
    refresh it. If needed, quit and reopen the app using the camera.
    The info button beside Signal routing shows this tip in FyxCams.

    Closing the window keeps FyxCams running in the system tray.
    "Exit" in the tray menu or "Exit FyxCams" in the title-bar system
    menu stops everything.

COMMAND LINE (optional):

    FyxCams.Capture.exe --instance demo --camera --monitor 0
    FyxCams.Capture.exe --instance demo --camera --webcam "Logi"
    FyxCams.Capture.exe --help

UNINSTALL:

    FyxCams.Install.exe --uninstall   (administrator, removes registration)
    then delete this folder.

Per-machine config and logs live under %LOCALAPPDATA%\FyxCam.
"@

Set-Content -LiteralPath (Join-Path $OutputDir "QUICKSTART.txt") -Value $quickstart -Encoding UTF8

if ($Zip) {
    $files = Get-ChildItem -LiteralPath $OutputDir -File
    Compress-Archive -LiteralPath $files.FullName -DestinationPath $zipPath
    $sha = (Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
    Set-Content -LiteralPath $hashPath -Value "$sha  $(Split-Path -Leaf $zipPath)" -Encoding ASCII
    Write-Output "Archive: $zipPath"
    Write-Output "SHA-256: $sha"
}

Write-Output "portable package created: $OutputDir"
Get-ChildItem -LiteralPath $OutputDir | ForEach-Object { Write-Output ("  " + $_.Name + "  (" + [math]::Round($_.Length/1KB) + " KB)") }
