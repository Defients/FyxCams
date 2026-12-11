#pragma once

#include "fyxcam/common/config.hpp"
#include "fyxcam/transport/frame_transport.hpp"

#include <memory>
#include <string>
#include <vector>

namespace fyxcam::capture {

enum class CaptureExitCode : DWORD {
    success = 0,
    runtime_failure = 4,
    source_lost = 5,
    camera_removal_failed = 6,
};

enum class CaptureState {
    stopped,
    starting,
    running,
    source_lost,
    failed,
};

class ICaptureSession {
public:
    virtual ~ICaptureSession() = default;
    virtual HRESULT start() = 0;
    virtual HRESULT stop() = 0;
    virtual CaptureState state() const = 0;
    virtual std::uint64_t frames_written() const = 0;
    virtual std::wstring last_error() const = 0;
};

// Implemented in Phase 2 using Windows.Graphics.Capture. DXGI Desktop
// Duplication is a monitor-only diagnostic fallback, not a second feature path.
[[nodiscard]] std::unique_ptr<ICaptureSession> create_capture_session(
    const InstanceConfig& config,
    transport::IFrameTransportWriter& frame_writer,
    std::wstring& error_message);

struct WebcamDeviceInfo {
    std::wstring name;
    // True for Phone Link / Cross Device virtual cameras. Activating one
    // wakes the paired phone's camera, so callers must never open it as a
    // side effect of merely listing or previewing devices.
    bool phone_camera = false;
};

// Enumerates video capture device friendly names for source pickers.
[[nodiscard]] std::vector<std::wstring> enumerate_webcam_devices();

// Like enumerate_webcam_devices, but also classifies each device without
// activating it.
[[nodiscard]] std::vector<WebcamDeviceInfo> enumerate_webcam_device_info();

[[nodiscard]] std::unique_ptr<ICaptureSession> create_webcam_session(
    const InstanceConfig& config,
    transport::IFrameTransportWriter& frame_writer);

} // namespace fyxcam::capture
