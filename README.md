# FyxCam

FyxCam is a lightweight multi-instance virtual camera application for Windows 10/11. It captures a monitor, a window, or a webcam and exposes it as a standard Windows camera device — without the size and complexity of a full OBS installation.

Current status: **v1.1.0 — working virtual camera on Windows 11.** Screen/window/webcam capture, the Media Foundation virtual camera backend, and the multi-instance tray UI are implemented and verified end-to-end: clients (browser, Teams, etc.) see FyxCam as a normal webcam.

## Components

- `FyxCam.Controller.exe` — tray/window UI. Enumerates instances, edits per-instance config (source, resolution, fps, camera name), starts/stops capture, close-to-tray.
- `FyxCam.Capture.exe` — capture producer. Runs a capture session, registers the virtual camera (`--camera`), and publishes frames. Usable standalone from the command line.
- `FyxCam.MFSource.dll` — Windows 11 Media Foundation custom camera source. Loaded by Frame Server; reads frames from the transport and serves them at the configured cadence.
- `FyxCam.Install.exe` — one-time elevated installer: copies `FyxCam.MFSource.dll` to `C:\Program Files\FyxCam` and registers its COM class machine-wide (`HKLM`).
- `FyxCam.DShow.dll` — planned Windows 10 DirectShow fallback (not yet implemented).
- Frames move through a versioned, file-backed memory-mapped transport using a latest-frame seqlock; readers never see torn frames.

See [docs/architecture.md](docs/architecture.md) and [docs/config-schema.md](docs/config-schema.md).

## Requirements

- Windows 11 for the virtual camera backend (`MFCreateVirtualCamera`). Windows 10 capture works, but the DirectShow camera fallback is not implemented yet.
- x64.
- To build: Visual Studio Build Tools (MSVC), Windows SDK 10.0.22000+, CMake 3.24+ and Ninja. The build script can use the copies bundled with Visual Studio Build Tools.

## Install

The media source COM class must be registered machine-wide because Frame Server loads it as `LOCAL SERVICE`. From an elevated terminal, in the directory containing the built binaries:

```powershell
.\FyxCam.Install.exe --install
```

If the registration is missing, the controller detects it at startup and
offers to run this step for you (one UAC prompt).

## Portable mode

Fully zero-install operation is impossible for any Windows virtual camera:
Frame Server is a system service that loads the camera DLL in its own
process, and cross-process COM activation can only resolve through the
machine-wide registry. Every virtual camera product on Windows (including
OBS) requires the same one-time elevated registration.

What *is* possible — no copying, no Program Files, everything in one folder:

```powershell
.\FyxCam.Install.exe --in-place
```

This registers the DLL **where it already sits** instead of copying it to
Program Files. Verified working with frames streaming end-to-end. Rules:

- Do not move or delete the folder without `.\FyxCam.Install.exe --uninstall`
  first (the registry points at the DLL path).
- Keep the folder out of cloud-synced directories (OneDrive/Dropbox) — files
  on demand can evict the DLL and break activation until re-downloaded.
- Configs and logs still live in `%LOCALAPPDATA%\FyxCam` per machine; they
  do not travel with the folder.

Uninstalling (`--uninstall`) removes the registration keys regardless of
which mode was used.

To remove: `.\FyxCam.Install.exe --uninstall` (also elevated). Day-to-day camera use afterwards is per-user and does not require elevation.

## Use

Run `FyxCam.Controller.exe`. Click **New instance**, pick a source type (Monitor / Window / Webcam) and parameter, set resolution/fps and the camera device name, then **Save** and **Start**. The camera appears in apps as `FyxCam <instance> (Windows Virtual Camera)`. Closing the window keeps FyxCam in the tray; **Exit** from the tray menu stops all captures.

Each instance stores config and logs under `%LOCALAPPDATA%\FyxCam\instances\<id>\`; transports live under `%PROGRAMDATA%\FyxCam\transport`.

The capture producer also works standalone:

```powershell
FyxCam.Capture.exe --instance demo --camera                 # use saved config
FyxCam.Capture.exe --instance demo --camera --monitor 0     # override source
FyxCam.Capture.exe --instance demo --camera --window "Zoom"
FyxCam.Capture.exe --instance demo --camera --webcam "Logi"
```

Other flags: `--width/--height/--fps`, `--run-seconds`, `--dump-frames`, `--smoke-test`, `--help`.

## Build

From PowerShell in the repository root:

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Release
```

Or manually from an **x64 Native Tools Command Prompt** when CMake/Ninja are available:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

Artifacts are under `build\`.

## Command-line smoke tests

```powershell
.\build\FyxCam.Controller.exe --help
.\build\FyxCam.Capture.exe --instance demo --smoke-test
.\build\FyxCam.Install.exe --help
```

## Known limitations

- Virtual camera requires Windows 11; the Windows 10 DirectShow fallback is not implemented yet.
- RGB32/NV12 media types only; MJPG is not offered.
- Aspect ratio is not preserved when the source differs from the output resolution (stretch).
- Minimized windows and protected content cannot be captured; exclusive-fullscreen games are hit-or-miss.
- The controller does not reattach to capture processes started outside it.

## Roadmap

1. ~~Architecture and skeleton~~
2. ~~Windows.Graphics.Capture producer and shared-memory writer~~
3. ~~Media Foundation virtual camera~~ / Windows 10 DirectShow fallback
4. ~~Multi-instance tray/window UI~~
5. Hardening, compatibility testing, and performance measurement
