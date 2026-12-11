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
| `source.type` | string | yes | `monitor` or `window`. |
| `source.monitor.index` | number | no | Zero-based monitor index used when `deviceName` is empty or not found. Default `0`. |
| `source.monitor.deviceName` | string | no | Stable-ish Windows display device name when available. Empty means use index. |
| `source.window.hwnd` | number | no | Runtime/testing convenience only. HWNDs are not stable across reboots or application restarts. `0` means unresolved. |
| `source.window.titleHint` | string | no | Window-title substring used to re-resolve a window. |
| `source.window.processName` | string | no | Executable-name filter used with `titleHint`. |
| `source.webcam.deviceNameFilter` | string | no | Substring of the webcam friendly name used when `source.type` is `webcam`. Empty selects the first device. |
| `output.width` | number | yes | Output width. v1 presets: 1920 or 1280. Parser accepts sane ranges for testing but UI should expose presets. |
| `output.height` | number | yes | Output height. v1 presets: 1080 or 720. |
| `output.fps` | number | yes | Frames per second. Required support: 60 at 1080p and 30 at 720p. Range 1-120. |
| `output.pixelFormat` | string | no | `bgra32` (initial transport format) or `nv12` (when GPU conversion is available). Default `bgra32`. |
| `output.adaptive` | boolean | no | Probe conversion/copy cost once at capture startup and choose a lower nearby resolution or frame rate when the requested mode appears unsustainable. Default `true`; disable with `--no-adaptive` or the controller checkbox. |
| `capture.cursor` | boolean | no | Whether to include the cursor in WGC capture. Default `false`. |
| `camera.backend` | string | no | `auto`, `media-foundation`, or `directshow`. `auto` chooses MF on Windows 11 build 22000+ and DirectShow on Windows 10. |
| `camera.lifetime` | string | no | `session` only in v1. `system` is reserved for a future persistent-install mode. |
| `camera.access` | string | no | `current-user` only in v1. `all-users` requires elevation and is reserved. |
| `logging.level` | string | no | `trace`, `debug`, `info`, `warning`, or `error`. Default `info`. |

## Write and validation rules

1. The controller validates before starting capture or registering a camera.
2. Instance IDs are normalized to lowercase and must not contain path separators, whitespace, or shell metacharacters.
3. `deviceName` must be non-empty after trimming and is limited to 96 UTF-16 code units.
4. Changes that affect transport size or media types require a clean instance restart.
5. Writes are atomic: write `config.json.tmp`, flush, then replace `config.json`.
6. Window handles are accepted for CLI/testing but are not a durable identity. The UI stores title/process hints for re-resolution.
