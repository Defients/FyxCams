# FyxCam agent notes

## Build and verification

Use the repository script; it imports `vcvars64.bat` and locates the CMake/Ninja copies bundled with Visual Studio Build Tools when they are not on `PATH`:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Debug
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\build.ps1 -Configuration Release
```

The script configures Ninja, builds all targets, and runs CTest. Artifacts are in `build\`.

Useful smoke tests after a build:

```powershell
.\build\FyxCams.Controller.exe --help
.\build\FyxCams.Controller.exe --instance demo --validate-config
.\build\FyxCams.Capture.exe --instance demo --smoke-test
.\build\FyxCams.Install.exe --help
```

The controller is a Windows-subsystem executable, but it writes CLI output correctly both to consoles and inherited output pipes.

## Project constraints

- Windows-only C++20/MSVC. Do not introduce a non-Windows dependency or a managed runtime requirement.
- Keep `FyxCams.MFSource.dll` self-contained; it will eventually be loaded by Windows Frame Server as `LOCAL SERVICE`.
- Machine-wide COM registration is required for the Windows 11 Media Foundation backend. Do not claim HKCU registration is sufficient.
- Frame Server runs outside the user session. Do not assume `Local\` kernel objects or user-profile paths are visible to the media source.
- Preserve the phase boundaries in `docs/architecture.md`; substantial capture/camera implementation belongs to later phases.
