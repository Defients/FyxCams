#pragma once

#include "fyxcam/common/config.hpp"

#include <memory>
#include <string>

#include <windows.h>

namespace fyxcam::camera {

enum class VirtualCameraState {
    stopped,
    starting,
    running,
    failed,
};

class IVirtualCamera {
public:
    virtual ~IVirtualCamera() = default;
    virtual HRESULT start() = 0;
    virtual HRESULT stop() = 0;
    virtual HRESULT remove() = 0;
    virtual VirtualCameraState state() const = 0;
    virtual std::wstring device_name() const = 0;
};

// Implemented in Phase 3. The Windows 11 implementation dynamically loads
// mfsensorgroup.dll so the same controller binary can still start on Windows 10
// and select the documented DirectShow fallback.
[[nodiscard]] std::unique_ptr<IVirtualCamera> create_virtual_camera(
    const InstanceConfig& config,
    std::wstring& error_message);

} // namespace fyxcam::camera
