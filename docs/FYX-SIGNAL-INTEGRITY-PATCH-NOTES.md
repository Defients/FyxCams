# FyxCams · Signal Integrity

Development patch for the 1.0.0 working tree, December 11, 2026.

## Camera lifecycle

- The Viewfinder and Camera Bank show **Starting**, **Live**, **Stopping**, **Signal lost**, **Source lost**, **Stopped**, **Forced stop**, and **Failed** as applicable. The header counts cameras with live signals.
- **Live** requires successful virtual camera registration, a frame, and a current producer heartbeat. The Viewfinder displays the active output dimensions and frame rate, including changes made by Adaptive quality.
- Stop requests graceful capture teardown and camera removal while the window stays responsive. After six seconds, the controller can terminate its unresponsive producer. Exit signals all owned cameras together.
- A Windows Job Object owns controller-launched producers and cleans them up if the controller exits unexpectedly. A per-launch event carries graceful Stop to the matching child, including during startup.
- Source loss, capture failure, and removal failure return distinct exit results. **Actions** opens the camera logs for troubleshooting.
- The transport header reports registration success in reserved space, with the same ABI version and byte layout. Exclusive writer access prevents simultaneous producers from overwriting the same transport.

## Camera settings and sources

- **Start camera** launches only after the current settings validate and save. Width, height, FPS, monitor index, name, and source type have explicit validation. Duplicate virtual camera names in the bank are flagged.
- Save uses a unique temporary file and atomic replacement. Config creation refuses an occupied destination. New camera creation skips existing folders and displays a clear message when all 99 generated IDs are occupied.
- The editor marks unsaved changes and confirms discard before switching cameras, creating another camera, reloading settings, or exiting. Unreadable or mismatched config files show a repair state with access to the camera folder.
- Monitor selections from Browse or the dropdown retain the Windows display device name. Window resolution verifies a saved handle against its title when available, honors an optional executable filter, and rejects ambiguous title matches.
- A named webcam request requires an exact or unique partial match. Webcam setup, reads, and teardown stay on one COM-initialized worker, with Media Foundation cleanup on failure.
- Local preview validates the selected source independently of the output format. Source edits clear an obsolete view, and startup or source-loss errors appear in the Viewfinder. Preview repaint ticks run during an active preview.
- Windows Graphics Capture skips bilinear resampling when source and output dimensions agree. Event processing is serialized through queue drain and frame copy, and teardown waits for active callbacks before closing WGC resources. The preview buffer validates pixel format, stride, and payload size.

## Studio and setup

- **Actions** replaces the unlabeled Camera Bank menu. It exposes keyboard-accessible move controls, camera logs or config folder, settings reload, and deletion. Camera cards also support a context menu.
- Deletion identifies the camera by friendly name and ID. Active controller-owned or recently active external captures must stop before removal.
- Drag ordering uses the held card's midpoint. Windows' animation preference controls whether cards ease into position or move immediately.
- The source browser has a **Cancel** button and supports Escape. The Viewfinder explains what to do in standby, repair, and active-camera states.
- **Camera setup** is available from the title-bar and tray menus. Setup checks the machine-wide registry path and file, offers Standard or Portable installation, and reports cancellation or installer outcome. Preview opens without a first-run setup dialog.
- **About FyxCams** displays the build version from CMake. A second GUI launch opens the existing controller for the session.
- Tray commands identify the selected-camera actions. The first close with an active camera explains tray operation. FyxCams restores its tray icon after Explorer restarts.
- The tray menu uses the INTEN™ palette, FYX Optical mark, camera status, and custom action icons. Start and Stop reflect availability, and Exit has a distinct accent. Keyboard shortcuts, Escape dismissal, and system contrast themes are supported.
- Restored the controller's documented `--help` and `--validate-config` CLI entry points and kept capture smoke tests read-only.

## Build and packaging

- Release builds keep CTest assertions active. Regression coverage checks non-overwriting config creation, rejection of invalid NV12 dimensions, writer exclusivity, and registration metadata visibility.
- The portable script requires a Release build and a fresh destination. Optional ZIP generation writes an accompanying SHA-256 checksum. The included quickstart reflects the updated setup and camera workflow.
- The README, configuration schema, known limitations, and architecture describe the implemented Windows 11 backend and current controller behavior.

## Verification

- Release and Debug passed CTest. Debug used MSVC's `/Z7` option after the host's PDB manager failed during CMake's compiler check.
- Controller, capture, and installer help commands passed. The controller rejected an invalid instance ID. A positive CLI load of an existing desktop camera could not be exercised through the sandboxed profile.
- Native UI smoke checks covered the empty Camera Bank, disabled Start and Preview controls, About, the Camera Setup dialog, cancellation without elevation, and exit. Config save and transport metadata behavior were independently exercised in CTest.
- The portable ZIP passed archive integrity and SHA-256 checks. All five entries matched the staging folder byte for byte, including the four current Release binaries. The packager rejects Debug builds and existing output destinations.

Hardware webcams, Frame Server activation in a clean install, the populated-bank workflow, DPI behavior, and compatibility across consumer apps still need qualification.
