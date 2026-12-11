# FyxCam known limitations (v1)

## Capture

- **Exclusive fullscreen cannot be captured.** Windows.Graphics.Capture (like
  DXGI Desktop Duplication) only sees content that goes through the desktop
  compositor. Games running in true exclusive-fullscreen mode either cannot
  be captured or capture as black/stale frames. Run games in borderless or
  windowed mode. This is a platform restriction, not a FyxCam bug.
- **DRM/protected content is blacked out by Windows.** HDCP-protected video
  (streaming apps, some players) is intentionally invisible to capture.
- **HDR is not preserved.** Capture output is 8-bit BGRA; HDR content is
  tone-mapped by the compositor. No HDR passthrough in v1.
- **Aspect ratio is stretched, not letterboxed.** The capture scales the
  source to the configured output exactly; mismatched aspect ratios distort.
- **Content-driven frame delivery.** WGC only produces frames when pixels
  change. A static desktop writes few frames to the transport; the virtual
  camera still serves frames at the negotiated rate by repeating the latest
  image. Reported capture-side fps is therefore content-dependent and not a
  performance measurement.
- **Adaptive quality is startup-time only.** The camera media type and
  transport layout cannot be renegotiated mid-stream, so FyxCam probes cost
  once when capture starts. It does not continuously react to load changes;
  restart capture to probe again, or disable adaptation for an exact fixed
  mode.
- **Multi-GPU is not optimized.** Capture uses the GPU that composites the
  desktop. Hybrid-graphics laptops may keep the dGPU awake.
- **Anti-cheat software** in some games blocks capture or virtual cameras
  entirely; behavior varies per title.

## Virtual camera

- **"(Windows Virtual Camera)" suffix is mandatory.** Windows appends it to
  the friendly name of every camera created through `MFCreateVirtualCamera`
  so users can distinguish virtual from physical cameras. It cannot be
  suppressed on this API path. The suffix-free alternative is a DirectShow
  backend (not in v1), which modern MF-only consumers cannot see.
- **Windows 11 only in practice.** `MFCreateVirtualCamera` requires build
  22000+. The architecture documents a DirectShow fallback for Windows 10
  but it is not implemented in v1.
- **Session lifetime.** Cameras exist only while their capture process runs.
  They do not persist across sign-out or reboot; start the instance again.
- **One-time elevated install.** The media source DLL is registered machine
  wide (HKLM) because FrameServer loads it in a service context. Reinstall
  with `FyxCams.Install.exe` after updating the DLL; stop the FrameServer
  service if the file is locked.
- **Webcam scaling is CPU bilinear.** Webcam input is resampled to the
  configured output size in the capture process (aspect ratio preserved only
  when configured to match). GPU-accelerated scaling is a future optimization.
- **Color conversion is BT.601 studio swing** for the BGRA→NV12 conversion.
  The media type does not tag color primaries; consumer apps that assume
  BT.709 for HD content may render slightly shifted colors.

## Privacy and security

- **Camera privacy settings apply.** Windows Settings → Privacy & security →
  Camera must be enabled, including "Let desktop apps access your camera".
- The file-backed transport is readable by any process running as the same
  user (and by services). Do not capture sensitive content you would not
  want other software on the machine to potentially read.

## Controller / multi-instance

- Only stopped cameras can be deleted through **Actions**. Deletion removes
  that camera's configuration and logs after confirmation.
- The controller does not reattach to capture processes started outside the
  current controller session.
- The controller requests graceful shutdown and displays **STOPPING** while
  waiting. After six seconds it can terminate its own unresponsive producer.
- **LIVE** means camera registration returned successfully and the producer
  delivered a frame with a fresh heartbeat. Individual consumer apps can
  take longer to enumerate a device.
- A physical webcam with a slow driver can still delay starting or stopping
  local preview. The virtual camera producer runs in a separate process.
