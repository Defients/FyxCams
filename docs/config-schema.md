# FyxCam per-instance configuration schema

Each instance has one JSON file:

```text
%LOCALAPPDATA%\FyxCam\instances\<instance-id>\config.json
```

The schema is intentionally small. Unknown fields are preserved only when practical; they must not change behavior. Consumers must reject incompatible `schemaVersion` values rather than guessing.

## Example

```json
{
  "schemaVersion": 1,
  "instanceId": "cam1",
  "deviceName": "FyxCam cam1",
  "source": {
    "type": "monitor",
    "monitor": {
      "index": 0,
      "deviceName": ""
    },
    "window": {
      "hwnd": 0,
      "titleHint": "",
      "processName": ""
    },
    "webcam": {
      "deviceNameFilter": ""
    }
  },
  "output": {
    "width": 1920,
    "height": 1080,
    "fps": 60,
    "pixelFormat": "bgra32",
    "adaptive": true
  },
  "capture": {
    "cursor": false
  },
  "camera": {
    "backend": "auto",
    "lifetime": "session",
    "access": "current-user"
  },
  "logging": {
    "level": "info"
  }
}
```

## Fields

| Path | Type | Required | Values / notes |
| --- | --- | --- | --- |
| `schemaVersion` | number | yes | Must be `1` for v1. |
| `instanceId` | string | yes | Lowercase ASCII alphanumeric plus `-`/`_`, max 32 chars. Must match the directory/instance passed on the command line. |
| `deviceName` | string | yes | Friendly camera name shown to applications. Windows 11 may append its own virtual-camera suffix. Default: `FyxCam <instance-id>`. |
| `source.type` | string | yes | `monitor`, `window`, or `webcam`. |
| `source.monitor.index` | number | no | Zero-based monitor index used when `deviceName` is empty. Default `0`. |
| `source.monitor.deviceName` | string | no | Stable-ish Windows display device name when available. Empty means use index. |
| `source.window.hwnd` | number | no | Runtime/testing convenience only. HWNDs are not stable across reboots or application restarts. `0` means unresolved. |
| `source.window.titleHint` | string | no | Window title or unique substring. Matching favors a full title. |
| `source.window.processName` | string | no | Executable-name filter used with `titleHint`. |
| `source.webcam.deviceNameFilter` | string | no | Full webcam friendly name or unique substring. Empty selects the first device; use an explicit name to pin a source. |
| `output.width` | number | yes | Output width from 320 to 7680 pixels. |
| `output.height` | number | yes | Output height from 240 to 4320 pixels. |
| `output.fps` | number | yes | Frames per second. Required support: 60 at 1080p and 30 at 720p. Range 1-120. |
| `output.pixelFormat` | string | no | Default `bgra32`. The schema also accepts `nv12` with even dimensions. The current capture producer publishes BGRA32, and the media source handles camera delivery. |
| `output.adaptive` | boolean | no | Probe conversion/copy cost once at capture startup and choose a lower nearby resolution or frame rate when the requested mode appears unsustainable. Default `true`; disable with `--no-adaptive` or the controller checkbox. |
| `capture.cursor` | boolean | no | Whether to include the cursor in WGC capture. Default `false`. |
| `camera.backend` | string | no | The implemented backend is Media Foundation on Windows 11 build 22000+. The schema reserves `directshow` for future support. |
| `camera.lifetime` | string | no | `session` only in v1. `system` is reserved for a future persistent-install mode. |
| `camera.access` | string | no | `current-user` only in v1. `all-users` requires elevation and is reserved. |
| `logging.level` | string | no | `trace`, `debug`, `info`, `warning`, or `error`. Default `info`. |

## Write and validation rules

1. The controller validates before starting capture or registering a camera.
2. Instance IDs are normalized to lowercase and must not contain path separators, whitespace, or shell metacharacters.
3. `deviceName` must be non-empty after trimming and is limited to 96 UTF-16 code units.
4. Changes that affect transport size or media types require a clean instance restart.
5. Writes use a unique temporary file in the same folder and an atomic rename. Creation refuses an existing destination.
6. The visual picker stores the display device name for monitor selections and the title and handle for window selections. A configured title is checked before reusing a window handle.
