# FyxCam

FyxCam is a lightweight multi-instance virtual camera application for Windows 10/11. It captures a monitor or window and exposes it as a standard camera device without the size and complexity of a full OBS installation.

Current status: **Phase 1 skeleton**. The architecture, configuration schema, project structure, logging, interfaces, and build system are in place. Capture and virtual-camera streaming are implemented in later phases.

## Architecture summary

- `FyxCam.Controller.exe` owns one instance, its tray/window UI, camera registration, and capture-process lifecycle.
- `FyxCam.Capture.exe` is the isolated capture producer.
- `FyxCam.MFSource.dll` is the Windows 11 Media Foundation custom camera source.
- `FyxCam.DShow.dll` is the planned Windows 10 DirectShow fallback.
- Frames move through a versioned memory-mapped transport using a latest-frame seqlock.

See [docs/architecture.md](docs/architecture.md) and [docs/config-schema.md](docs/config-schema.md).

## Requirements

- Windows 10 version 1903+ or Windows 11 x64.
- Visual Studio Build Tools with the MSVC x64 toolchain.
- Windows SDK 10.0.22000+; SDK 10.0.26100 is known to be present in the current development environment.
- CMake 3.24+ and Ninja. The build script can use the copies bundled with Visual Studio Build Tools.

Windows 11 Media Foundation virtual cameras require a one-time elevated installation/registration step because Frame Server loads the custom media source as a service. The runtime instances themselves are per-user and do not need to remain elevated.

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

## Phase 1 command-line smoke tests

```powershell
.\build\FyxCam.Controller.exe --help
.\build\FyxCam.Controller.exe --instance demo --validate-config
.\build\FyxCam.Capture.exe --help
.\build\FyxCam.Install.exe --help
```

`--validate-config` creates a default per-instance config if none exists, validates it, and exits. The controller does not start capture or register a camera in Phase 1.

## Roadmap

1. Architecture and skeleton (current)
2. Windows.Graphics.Capture producer and shared-memory writer
3. Media Foundation virtual camera and Windows 10 fallback
4. Multi-instance tray/window UI
5. Hardening, compatibility testing, and performance measurement
