#include "fyxcam/capture/capture_session.hpp"

namespace fyxcam::capture {

std::unique_ptr<ICaptureSession> create_capture_session(
    const InstanceConfig&,
    transport::IFrameTransportWriter&,
    std::wstring& error_message) {
    error_message = L"FyxCam capture is implemented in Phase 2";
    return nullptr;
}

} // namespace fyxcam::capture
