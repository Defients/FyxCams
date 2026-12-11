<div align="center">

<img src="docs/screenshots/fyx-logo.png" width="112" alt="FyxCams interlocking FYX lens emblem">

# FyxCams

**One system. Multiple perspectives.**

A lightweight, native virtual camera studio for Windows.<br>
Turn monitors, windows and webcams into independently configured virtual cameras.

![Windows 11](https://img.shields.io/badge/Windows-11%20x64-430C19?style=flat-square&logo=windows&logoColor=FFF3E9)
![C++20](https://img.shields.io/badge/C%2B%2B-20-BFA06A?style=flat-square&logo=cplusplus&logoColor=100D0F)
![Version](https://img.shields.io/badge/version-1.1.0-C31D38?style=flat-square)
![INTEN II](https://img.shields.io/badge/design-INTEN%20II-100D0F?style=flat-square)

[Features](#features) · [Quick start](#quick-start) · [Portable mode](#portable-mode) · [Build](#build) · [Technical details](#technical-details)

<img src="docs/screenshots/fyxcams-main.jpg" width="1062" alt="FyxCams main application with Camera Bank, viewfinder and source controls">

*INTEN II — The Original Impulse. Defiance by design. Nothing without intent.*

</div>

## Why FyxCams?

Sometimes you need a camera feed, not an entire broadcast production suite. FyxCams turns individual sources into standard Windows virtual camera devices, each with its own name, resolution and frame rate. Create multiple cameras, organize them in the Camera Bank, and start or stop them independently.

## Features

| | |
|---|---|
| **Multi-camera workflow** | Create separate virtual cameras for different sources and applications. |
| **Flexible capture** | Capture a monitor, application window, or physical webcam. |
| **Visual source browser** | Find sources with live thumbnails instead of guessing from device names. |
| **Camera Bank** | Drag to reorder or use **Actions** to move a camera, open its logs, reload settings or delete a stopped camera. |
| **Live viewfinder** | Preview a source before starting its virtual camera. |
| **Independent output settings** | Set camera names, resolutions and frame rates per instance. |
| **Adaptive quality** | Probe performance at startup and select a nearby sustainable mode when necessary; disable for a fixed mode. |
| **Camera status** | Follow startup and shutdown in the Viewfinder. Live cameras display their active output dimensions and FPS. |
| **Native and portable** | Windows C++20 application, no managed or web runtime; supports in-place registration. |
| **Tray operation** | Keep cameras running while the main window is closed. |

### Find your source

<div align="center">
<img src="docs/screenshots/fyxcams-browse.jpg" width="600" alt="FyxCams Browse dialog showing live monitor and application window thumbnails and collapsed webcam section">

*Browse monitors, windows and webcams from one visual picker.*
</div>

Monitors get prominent tiles, windows have their own grid, and hovering over a window reveals a larger preview. Webcams remain unopened until you expand their section; collapsing it releases them. Phone Link cameras require an explicit click to activate preview, then another click to select.

## Quick start

[Download FyxCams v1.1.0 for Windows x64](https://raw.githubusercontent.com/Defients/FyxCams/main/downloads/FyxCams-v1.1.0-Portable-win-x64.zip) · [SHA-256](https://raw.githubusercontent.com/Defients/FyxCams/main/downloads/FyxCams-v1.1.0-Portable-win-x64.zip.sha256)

**Requirements:** Windows 11 x64 (build 22000 or later); administrator access for one-time virtual camera registration.

1. Obtain the Windows Release binaries or build them from source.
2. Launch `FyxCams.Controller.exe`.
3. Choose **Camera setup** from the title-bar system menu for Standard or Portable registration. Local preview is available before setup.
4. Select **New camera**, then choose Monitor, Window or Webcam, or use **Browse** to find a source.
5. Configure the output resolution, frame rate and camera name. Preview if desired.
6. Select **Start camera** to validate and save the camera settings, then launch the capture.
7. When the Viewfinder shows **LIVE**, select the named device in your conferencing, streaming or browser application.

Windows automatically appends **(Windows Virtual Camera)** to its device name. Closing the FyxCams window keeps the cameras running in the tray; use **Exit** to stop everything.

### Standard installation

Open an administrator terminal in the folder containing the binaries:

```powershell
.\FyxCams.Install.exe --install
```

This installs and registers the Media Foundation source DLL machine-wide. The controller offers setup when you start a camera with missing or stale registration.

## Portable mode

After extracting the archive, run **Create desktop shortcut.cmd** to create
**FyxCams.lnk** beside the controller. Drag or copy that shortcut to the
desktop. Run the creator again if the application folder moves.

Keep the application binaries together in one folder, outside cloud-synced directories. Open an administrator terminal there:

```powershell
.\FyxCams.Install.exe --in-place
```

The DLL is registered where it sits; no copy to Program Files is required. Windows Frame Server loads the source as a system service, so portable mode still requires one-time elevated registration.

> [!IMPORTANT]
> Do not move or delete the registered folder before unregistering it. OneDrive and other file-on-demand services can also evict the DLL and break activation.

To unregister either installation mode, run as administrator:

```powershell
.\FyxCams.Install.exe --uninstall
```

Daily use does not require elevation. Configurations and logs remain local to the machine under `%LOCALAPPDATA%\FyxCam`; they do not travel with the portable folder.

## Build

Install Visual Studio Build Tools with MSVC, Windows SDK 10.0.22000 or newer, CMake 3.24+ and Ninja. The repository script locates bundled tools where necessary.

From the repository root:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Release
```

The script configures, compiles and runs CTest. Outputs are in `build\`.

To package a portable distribution:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\package-portable.ps1
```

The package is generated in `dist\FyxCams-Portable\`. Use `-OutputDir` to choose a fresh destination and `-Zip` to create an archive and SHA-256 checksum alongside the folder.

<details>
<summary>Manual build and smoke tests</summary>

From an x64 Native Tools Command Prompt:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

From PowerShell:

```powershell
.\build\FyxCams.Controller.exe --help
.\build\FyxCams.Controller.exe --instance demo --validate-config
.\build\FyxCams.Capture.exe --instance demo --smoke-test
.\build\FyxCams.Install.exe --help
```

</details>

## Technical details

FyxCams uses native Windows capture and a Media Foundation virtual camera backend. Independent capture processes publish frames through a versioned, file-backed memory-mapped transport using a latest-frame seqlock. The registered source serves those frames to Windows camera consumers.

| Component | Responsibility |
|---|---|
| `FyxCams.Controller.exe` | Camera Bank, source browser, preview, per-camera configuration and process management |
| `FyxCams.Capture.exe` | Capture producer, camera registration and frame publication |
| `FyxCams.MFSource.dll` | Media Foundation source loaded by Windows Frame Server |
| `FyxCams.Install.exe` | Elevated machine-wide COM registration and removal |

Instance configuration and logs reside in `%LOCALAPPDATA%\FyxCam\instances\<id>\`; transport files reside in `%PROGRAMDATA%\FyxCam\transport`. These existing internal paths retain their original spelling for compatibility.

### Command-line capture

```powershell
.\FyxCams.Capture.exe --instance demo --camera
.\FyxCams.Capture.exe --instance demo --camera --monitor 0
.\FyxCams.Capture.exe --instance demo --camera --window "Zoom"
.\FyxCams.Capture.exe --instance demo --camera --webcam "Logi"
```

Additional flags include `--width`, `--height`, `--fps`, `--no-adaptive`, `--run-seconds`, `--dump-frames`, `--smoke-test` and `--help`.

## Compatibility and limitations

- Windows 11 is required for virtual camera output. Windows 10 DirectShow support is not implemented.
- RGB32 and NV12 output formats; no MJPG.
- Mismatched source and output aspect ratios are stretched.
- Minimized windows, protected content and true exclusive fullscreen may be unavailable for capture.
- Adaptive quality operates at startup, not continuously.
- Virtual cameras exist while their capture processes are running.
- The controller does not reattach to capture processes started externally.
- Windows camera privacy settings apply; local transport files may be readable by other processes with sufficient access.

If a camera does not appear, confirm registration, Windows camera permissions and that its capture is running. Compatibility varies by consuming application.

See the [full limitations](docs/limitations.md) for more details.

## Project documentation

- [Architecture](docs/architecture.md)
- [Configuration schema](docs/config-schema.md)
- [Known limitations](docs/limitations.md)
- [INTEN design language](docs/inten.md)
- [Signal Integrity patch notes](docs/FYX-SIGNAL-INTEGRITY-PATCH-NOTES.md)

## Development status

The Windows 11 capture pipeline, Media Foundation camera backend and multi-instance controller are implemented. v1.0.0 is preparing for release; broader clean-machine installation and application compatibility qualification remain release checks. Windows 10 fallback support is a future possibility, not a current feature.

---

<div align="center">

**FYX // INTEN II**

*Built by Deffy Pyah Urz.*

</div>
