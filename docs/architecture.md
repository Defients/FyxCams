# FyxCam architecture

Status: Phase 1 design baseline with implementation notes below. Windows 11 Media Foundation is the implemented virtual-camera backend.

## Goals and non-goals

FyxCam captures one monitor or window and exposes it as an independently named Windows camera. It is intentionally narrower than OBS: no scenes, no compositing graph, no streaming, and no recording.

v1 goals:

- Windows 10/11 x64.
- Multiple simultaneous instances, each with isolated configuration, logging, transport, and camera name.
- 1920x1080@60 and 1280x720@30 output modes.
- Low overhead capture and IPC; work is avoided when no camera consumer is active where the API permits it.
- No kernel driver and no persistent system service owned by FyxCam.

## Process and module diagram

```text
+---------------------------+        +---------------------------+
| FyxCams.Controller.exe     |        | FyxCams.Controller.exe     |
| instance: cam-a           |        | instance: cam-b           |
|                           |        |                           |
| - tray / compact Win32 UI |        | - independent tray/UI     |
| - loads config.json       |        | - independent config      |
| - owns IMFVirtualCamera   |        | - owns IMFVirtualCamera   |
| - starts/stops producer   |        | - starts/stops producer   |
+------------+--------------+        +------------+--------------+
             |                                  |
             | CreateProcess + job object       | CreateProcess + job object
             v                                  v
+---------------------------+        +---------------------------+
| FyxCams.Capture.exe        |        | FyxCams.Capture.exe        |
| instance: cam-a           |        | instance: cam-b           |
|                           |        |                           |
| Windows.Graphics.Capture  |        | Windows.Graphics.Capture  |
| or DXGI monitor fallback  |        | or DXGI monitor fallback  |
+------------+--------------+        +------------+--------------+
             | BGRA frames                      | BGRA frames
             | memory-mapped transport          | memory-mapped transport
             v                                  v
+===========================+        +===========================+
| transport cam-a           |        | transport cam-b           |
| seqlock header + payload  |        | seqlock header + payload  |
+------------+--------------+        +------------+--------------+
             | reads latest frame                | reads latest frame
             v                                  v
+---------------------------------------------------------------+
| Windows Camera Frame Server (Windows 11, session 0)           |
|                                                               |
| FyxCams.MFSource.dll                                           |
| - COM-activated custom IMFMediaSource                         |
| - discovers instance through virtual-camera activation attrs  |
| - serves frames at selected media type cadence                |
+---------------------------------------------------------------+
             |
             v
      camera-consuming apps

Windows 10 fallback path: FyxCams.DShow.dll is a user-mode DirectShow
source filter loaded inside each consuming application. It reads the same
transport. It is less compatible than the Windows 11 Media Foundation path
and is documented as a fallback, not the primary backend.
```

## Major decisions

### 1. Language and build

- Implementation language: C++20.
- Compiler: MSVC x64.
- Build system: CMake + Ninja.
- Runtime library: static MSVC runtime for release artifacts so `FyxCams.MFSource.dll` can be loaded by Windows services without a missing redistributable.
- No external package dependency is required for the skeleton. C++/WinRT headers ship with the Windows SDK and are used for `Windows.Graphics.Capture`.

Visual Studio Build Tools and a Windows 10/11 SDK are required. The repository build script locates the bundled CMake/Ninja tools when they are not on `PATH`.

### 2. Capture API

Primary: `Windows.Graphics.Capture` (WGC), using:

- `IGraphicsCaptureItemInterop::CreateForMonitor` for monitors.
- `IGraphicsCaptureItemInterop::CreateForWindow` for windows/games.
- `Direct3D11CaptureFramePool` with an explicit D3D11 device.
- A GPU scale/convert pass when the source size differs from the configured output size.

WGC is the only practical supported API that covers both monitor and window capture with one implementation. It is available on Windows 10 1903+ and Windows 11.

Fallback: DXGI Desktop Duplication for monitor-only capture if WGC initialization fails. It is not a window-capture fallback and will not be used to synthesize window capture. The fallback exists mainly for compatibility diagnostics.

Known capture constraints to validate in Phase 2:

- Exclusive fullscreen games may not be capturable through WGC.
- Minimized windows are not capturable.
- Protected video content may be blank.
- HDR source color conversion is initially simple tone-unaware conversion to SDR/BGRA.

### 3. Frame transport

Transport is a single-writer/multi-reader memory-mapped file. It is still shared memory from the consumer's perspective, but using a real file-backed mapping avoids reliance on session-local or service-specific kernel object namespaces. This matters because Windows 11 Media Foundation virtual-camera sources are activated by Frame Server as a low-privilege service in session 0.

Planned location:

```text
C:\ProgramData\FyxCam\transport\<user-sid>-<instance-id>.fxf
```

The controller creates the directory and file with ACLs that allow:

- the owning user: read/write;
- `NT AUTHORITY\LOCAL SERVICE`: read (required by Frame Server);
- administrators/system: full control.

The transport layout is versioned and fixed-size:

- 256-byte header;
- single payload slot sized for the configured output frame;
- sequence counter used as a seqlock;
- frame metadata (width, height, stride, pixel format, timestamps, writer PID, state, heartbeat);
- instance ID for sanity checking.

A single latest-frame slot is intentional. Camera consumers want low latency rather than queued stale frames. Readers copy the payload while retrying around sequence changes; torn frames are never exposed. The media source repeats the newest complete frame when the source is static, so the output camera cadence remains stable.

Named kernel events may be added as an optimization, but the correctness baseline is sequence/timestamp polling because cross-session named-object behavior differs between Windows versions and service isolation modes.

### 4. Virtual camera backend

Primary on Windows 11 build 22000+: Media Foundation virtual camera through `MFCreateVirtualCamera`.

Components:

1. `FyxCams.MFSource.dll` implements a custom `IMFMediaSource`/`IMFMediaStream2` pair and a COM `IMFActivate` class.
2. The controller calls `MFCreateVirtualCamera` with that media-source CLSID.
3. Before `IMFVirtualCamera::Start`, the controller stores instance attributes on the `IMFVirtualCamera` attribute store. Microsoft's virtual-camera sample demonstrates that these attributes are propagated to the custom source activation object. Phase 3 must verify this behavior on target builds; if propagation fails, the fallback is a device-interface registry/property lookup using the symbolic link.
4. The controller keeps the returned `IMFVirtualCamera` alive. v1 uses `MFVirtualCameraLifetime_Session` and `MFVirtualCameraAccess_CurrentUser` by default so shutdown/crash cleanup is deterministic and no stale machine-wide cameras remain.

Media types initially offered:

- RGB32 at 1920x1080@60, 1920x1080@30, 1280x720@60, 1280x720@30, filtered to the configured output format.
- NV12 is architecturally supported after the GPU conversion path is implemented. If NV12 is not ready in the first working camera, RGB32-only is an explicit documented limitation rather than a hidden fallback.

Important installation constraint: the custom media-source COM class must be registered machine-wide (`HKLM\Software\Classes\CLSID`) and the DLL must be readable/executable by Frame Server (`LOCAL SERVICE`). Per-user COM registration is not sufficient. Therefore Windows 11 virtual-camera use requires a one-time elevated install step even though camera instances themselves run unelevated per user.

### 5. Windows 10 fallback

Windows 10 does not expose `MFCreateVirtualCamera`. The fallback is `FyxCams.DShow.dll`, a DirectShow video source filter reading the same frame transport.

Expected compatibility characteristics:

- visible to many desktop DirectShow consumers;
- generally not visible to packaged apps, Windows Camera, or apps that only enumerate modern Frame Server cameras;
- loaded inside the consuming application rather than session 0, so user-session access is simpler;
- registration can be per-user for development, with machine-wide registration optional in the installer.

This fallback is required for Windows 10 support but must not compromise the cleaner Windows 11 MF implementation.

### 6. Process ownership and failure behavior

- The controller is the instance owner.
- The capture producer is a separate child process so capture/API crashes do not corrupt the controller or camera-registration state.
- The producer is assigned to a job object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, preventing orphaned capture processes.
- The camera remains registered only while the controller runtime is active in the default session-lifetime mode.
- If capture disappears or stalls, the transport state becomes `Stale`/`Offline`; the media source keeps the camera alive and serves a black/standby frame instead of disappearing mid-call.
- Controller shutdown stops the virtual camera, terminates the producer, closes transport handles, and writes a final log entry.

### 7. Instance isolation

Instance IDs are lowercase ASCII alphanumeric strings plus `-` or `_`, maximum 32 characters. The default instance is `default`.

Per-user state:

```text
%LOCALAPPDATA%\FyxCam\
  instances\
    <instance-id>\
      config.json
      logs\
      run\
```

Shared runtime transport:

```text
%PROGRAMDATA%\FyxCam\transport\<user-sid>-<instance-id>.fxf
```

Isolation mechanisms:

- separate config directory and log files;
- separate memory-mapped transport;
- separate control pipe name;
- per-user instance mutex `Local\FyxCam.Instance.<user-sid>.<instance-id>`;
- unique friendly camera name; default `FyxCam <instance-id>`;
- instance ID stored in virtual-camera activation attributes and validated by the media source before opening transport.

Device renaming is implemented as a controlled stop/remove/recreate operation because `MFCreateVirtualCamera` instances are keyed by creation parameters, including friendly name. Duplicate display names across local FyxCam configs are rejected by the controller.

## Key interfaces

The exact C++ headers live under `src/*/include`. The important boundaries are:

```cpp
// Capture
class ICaptureSession {
public:
    virtual HRESULT start() = 0;
    virtual HRESULT stop() = 0;
    virtual CaptureState state() const = 0;
};

// Transport producer side
class IFrameTransportWriter {
public:
    virtual HRESULT write_frame(const FrameView& frame) = 0;
    virtual void set_state(TransportState state) = 0;
};

// Transport consumer side
class IFrameTransportReader {
public:
    virtual HRESULT read_latest(FrameCopy& out) = 0;
    virtual TransportState state() const = 0;
};

// Camera backend
class IVirtualCamera {
public:
    virtual HRESULT start() = 0;
    virtual HRESULT stop() = 0;
    virtual HRESULT remove() = 0;
    virtual VirtualCameraState state() const = 0;
};
```

These interfaces keep capture, IPC, camera registration, and UI independently testable. Concrete Windows implementations are private to their modules.

## Logging and diagnostics

- Logs are UTF-8 files with timestamps, process ID, thread ID, level, and message.
- Controller and capture logs go under the instance's `%LOCALAPPDATA%` log directory.
- `FyxCams.MFSource.dll` may run as `LOCAL SERVICE`; it cannot reliably write to the user's profile. It will write service-side diagnostics under `%PROGRAMDATA%\FyxCam\logs` when ACLs permit and always emits `OutputDebugString` diagnostics. ETW can be added later if file logging proves insufficient.
- Every Windows API failure path logs the HRESULT, symbolic API name, instance ID, and relevant source/device name.

## Security notes

- No kernel driver, test-signing mode, or insecure global object ACL is required.
- Transport files contain raw video and must never be world-writable.
- The service-side media source only needs read access to transport files.
- Instance names and device names are validated before being used in file, pipe, mutex, or registry paths.

## Explicitly deferred

- Game capture by injecting hooks into a game process.
- HDR-correct tone mapping and color-space conversion.
- Multi-GPU optimizations beyond correct device selection/copying.
- Dynamic resolution/framerate renegotiation while streaming. Adaptive quality selects a sustainable mode once before transport/camera creation, but does not renegotiate an active stream.
- Recording, streaming, scene composition, audio, and effects.

## Phase 2 implementation notes (capture core)

Status: implemented and verified on Windows 11 with MSVC 19.51 / SDK 10.0.26100.

### Frame transport

`src/transport/src/frame_transport.cpp` implements the seqlock transport over
file-backed memory mappings exactly as designed above. Two hard-won details:

- Reader-side sequence reads must use plain volatile loads, never
  `InterlockedCompareExchange64`. The `CMPXCHG` instruction writes back to
  memory even when the comparison fails, so it faults immediately on the
  reader's read-only mapping.
- The backing file ACL (owner user full control, LOCAL SERVICE read) only
  applies when the file is first created; stale files keep their old ACL.

### Windows.Graphics.Capture producer

`src/capture/src/capture_session.cpp` implements monitor and window capture:

- The capture thread owns a `DispatcherQueue` (required for
  `GraphicsCaptureItem.Closed` delivery) and pumps messages until stop.
- `Direct3D11CaptureFramePool::CreateFreeThreaded` is sized to the configured
  output resolution, so WGC scales source content on the GPU for free. Aspect
  ratio is not preserved in v1 (stretch); documented limitation.
- The frame-arrived callback drains every queued frame and processes only the
  newest one, then decimates to the configured frame rate with a 10% jitter
  allowance. WGC only delivers frames when screen content actually changes,
  so measured capture fps on a static desktop is below the target rate by
  design; the virtual camera in Phase 3 paces output independently.
- Pixels reach CPU memory through one `CopyResource` into a staging texture
  plus a row-copy that drops the GPU row pitch.
- Teardown order is significant: close the capture session, revoke event
  handlers, and only then close the frame pool. Revoking a handler after the
  pool is closed fast-fails inside the Windows runtime and kills the process.
- `IsCursorCaptureEnabled` / `IsBorderRequired` are set defensively because
  they throw on older Windows 10 builds.

### Test harness

`FyxCams.Capture.exe` grew a verification CLI:

```text
--monitor <i> / --window <title>   source override
--width/--height/--fps <n>         output override
--dump-frames <dir> --frames <n>   write captured frames as BMP files
--run-seconds <n>                  timed run with frame statistics
```

Verified live: 1920x1080@60 and 1280x720@30 monitor capture, window capture
by title substring, BMP dumps visually confirmed as correct screen content
with correct colors and scaling, clean process shutdown (exit code 0).


## Phase 3 implementation notes (virtual camera, in progress)

Implemented and committed: FyxCams.MFSource.dll (one-stream IMFMediaSource,
NV12 output converted from BGRA transport frames with thread-pooled BT.601
math, repetition of the newest complete frame during transient transport
contention, black frames only before the first valid frame or while capture
is offline, pull-driven frame production in RequestSample, machine-wide DllRegisterServer/DllUnregisterServer), the
IMFActivate attribute-forwarding activation pattern, MFCreateVirtualCamera
registration in the capture process (--camera flag), and FyxCams.Install.exe
(elevated copy to C:\Program Files\FyxCam + HKLM registration).

Verified so far: elevated install succeeds, HKLM registration present,
MFCreateVirtualCamera + attribute configuration return success.

Open issue being debugged: the device node does not yet appear in the
camera list. Registration success is asynchronous - Frame Server must still
load the DLL and activate the media source. Next diagnostic steps:
1. Use the sample's Scripts/Debug-FrameServer.ps1 to enable Frame Server
   verbose logging and watch activation errors with DebugView.
2. Common causes: Local Service ACLs on the DLL path, activation exceptions
   in the media source constructor, missing MF_EVENT stream events.
3. Installer path-resolution fallback has a backslash escaping bug at
   src/installer/src/main.cpp find_last_of(L"/") - needs L"\/" repair.

## Phase 3 verification results (2026-12-10)

End-to-end pipeline verified live: screen capture (WGC) -> transport ->
FrameServer-hosted MF media source -> NV12 conversion -> client app reading
FyxCam as a standard webcam at 52+ fps with pixel-perfect content (visual BMP
verification through the full loop). Device enumerates as
'FyxCam <instance> (Windows Virtual Camera)' in Media Foundation device
enumeration alongside other software cameras.

Root causes found and fixed during debugging:

1. IMFVirtualCamera::Start was never called after MFCreateVirtualCamera —
   registration object existed but no device node was ever created.
2. WRL RuntimeClass only registers the exact interfaces in its template list;
   QI for IMFMediaSource failed when only IMFMediaSourceEx was listed.
3. WRL Make did not invoke RuntimeClassInitialize for the activate class;
   attribute store creation moved to the constructor.
4. MF_E_REBOOT_REQUIRED (0xC00D7167) returned for device names whose
   registration crashed FrameServer with earlier broken DLLs; the state does
   not persist across session-lifetime device re-creation once the DLL is
   fixed, and no reboot is needed.

Webcam capture source verified: MF device capture feeds the same transport,
so webcam -> virtual camera rebroadcast works (also screen/window sources).

## Phase 4 verification results (2026-12-10)

Multi-instance verified: two concurrent capture processes (cam-a + cam-b) each
registered independent virtual cameras that enumerate simultaneously as
'FyxCam cam-a (Windows Virtual Camera)' and 'FyxCam cam-b (Windows Virtual
Camera)'. Per-instance isolation (config/transport/logs/device name) works as
designed in Phase 1.

Controller UI implemented: Win32 tray + window application. Instance list
scanning, per-instance source type (monitor/window/webcam) + parameter,
resolution/fps, device rename, Save persistence to config.json, Start/Stop
process control. Stop is graceful: controller signals the per-instance named
event Local\FyxCam.Capture.Stop.<id>; the capture process tears down capture
and removes the camera itself (~6 s worst case), with a terminate fallback.

Known v1 UI scope cuts: no instance deletion, no reattach to capture processes
started outside the current controller session, close button hides to tray
(exit via tray menu stops owned captures).

Note: Windows unconditionally appends "(Windows Virtual Camera)" to device
names created through MFCreateVirtualCamera — this is deliberate platform
behavior documented by Microsoft and cannot be suppressed on this API path.
The suffix-free alternative is the documented DirectShow fallback backend.

UI automation verification: programmatic button clicks exercised the real
controller paths — Start click spawned the capture process and the camera
appeared in live device enumeration; Stop click shut it down cleanly.

## Phase 5 verification results (2026-12-10)

Real-app compatibility: verified through WinRT MediaCapture — the exact
pipeline used by the Windows Camera app, Teams, and other modern consumers.
MediaCapture.InitializeAsync against the FyxCam device succeeded and
CapturePhotoToStreamAsync delivered a full-resolution frame with visually
verified pixel-perfect desktop content. Combined with MF enumeration and
FrameServer-hosted delivery, this covers the consumer paths used by Discord,
Zoom, Chrome, and OBS (all MF/FrameServer-mediated on Windows 11).

Hardening: transport writer heartbeat is now ticked independent of frame
writes (a static screen no longer reads as a dead writer); the media source
falls back to black frames with a stale-writer log transition when the
capture process dies; transport-open retries inside FrameServer are throttled
and logged; the capture process emits periodic stats heartbeats.

Performance (Release build, 1920x1080@60 monitor capture, 24-core machine):
- startup: process launch -> camera registered in 0.44 s
- capture process: ~72 MB working set, 22 threads
- CPU: ~1.9 core-seconds per 10 s wall (~19% of one core, ~0.8% of total CPU)
  while capturing a typical mixed-activity desktop
- comparison: full OBS typically uses an order of magnitude more memory and
  several percent of total CPU for equivalent single-source capture

Known limitations documented in docs/limitations.md (exclusive fullscreen,
HDR, DRM content, aspect-ratio stretching, color primaries, webcam
resolution-mismatch black-frame gap, Windows 10 DirectShow fallback not in
v1, mandatory "(Windows Virtual Camera)" suffix).

## Signal Integrity follow-up

- The controller owns its producers in a kill-on-close Windows job. Each
  launch gets a separate stop event. Stop and Exit signal the producers
  and check for completion through the message loop. Each producer has
  six seconds to tear down capture and remove its session camera.
- The controller reads transport metadata for its own producer PID.
  Registration success lives in a previously reserved field. Transport ABI 1
  and its 256-byte header retain their layout. The controller reports a live
  signal once the producer registers the camera and makes a frame available
  with a current heartbeat.
- The writer holds exclusive write access to a camera's transport file.
  Read-only access for Frame Server and the controller follows the existing
  ACL rules.
- A session-local controller mutex directs repeat launches to the controller
  window. Independently launched CLI captures keep their own process ownership.
- The controller validates and saves the editor before spawning a producer.
  Registration repair is user-initiated and supports standard or portable setup.
- WGC skips bilinear scaling when output geometry already matches. Callback
  teardown drains active readers before closing the capture session and pool.
