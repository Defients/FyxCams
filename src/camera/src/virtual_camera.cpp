// Implements the virtual camera registration boundary. The implementation
// deliberately loads everything at link time only for Windows 11; the caller
// is responsible for the documented DirectShow fallback decision on Win10.

#include "fyxcam/camera/virtual_camera.hpp"

#include "fyxcam/camera/camera_ids.h"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/paths.hpp"
#include "fyxcam/transport/frame_transport.hpp"

#include <mutex>

#include <mfapi.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <wrl.h>

using Microsoft::WRL::ComPtr;

namespace fyxcam::camera {
namespace {

class MfVirtualCamera final : public IVirtualCamera {
public:
    MfVirtualCamera(InstanceConfig config, AppPaths paths)
        : config_(std::move(config)), paths_(std::move(paths)) {}

    HRESULT start() override {
        std::lock_guard lock(mutex_);
        if (virtual_camera_ != nullptr) {
            return S_OK;
        }
        state_ = VirtualCameraState::starting;

        const transport::TransportIdentity identity = transport::make_transport_identity(paths_, config_.instance_id);

        ComPtr<IMFVirtualCamera> virtual_camera;
        HRESULT hr = MFCreateVirtualCamera(
            MFVirtualCameraType_SoftwareCameraSource,
            MFVirtualCameraLifetime_Session,
            MFVirtualCameraAccess_CurrentUser,
            config_.device_name.c_str(),
            L"{5F1A8C42-9D3E-4B7A-A2E1-6C8D4F5B9A30}",
            nullptr,
            0,
            &virtual_camera);
        if (FAILED(hr)) {
            state_ = VirtualCameraState::failed;
            process_logger().error(L"MFCreateVirtualCamera failed for '" + config_.device_name + L"'");
            return hr;
        }

        // Configuration forwarded to the media source inside Frame Server.
        hr = virtual_camera->SetString(FYXCAM_ATTR_TRANSPORT_PATH, identity.backing_file.c_str());
        if (SUCCEEDED(hr)) {
            hr = virtual_camera->SetString(FYXCAM_ATTR_INSTANCE_ID, config_.instance_id.c_str());
        }
        if (SUCCEEDED(hr)) {
            hr = virtual_camera->SetUINT32(FYXCAM_ATTR_WIDTH, config_.output.width);
        }
        if (SUCCEEDED(hr)) {
            hr = virtual_camera->SetUINT32(FYXCAM_ATTR_HEIGHT, config_.output.height);
        }
        if (SUCCEEDED(hr)) {
            hr = virtual_camera->SetUINT32(FYXCAM_ATTR_FPS, config_.output.fps);
        }
        if (FAILED(hr)) {
            virtual_camera->Remove();
            state_ = VirtualCameraState::failed;
            process_logger().error(L"Unable to configure FyxCam virtual camera attributes");
            return hr;
        }

        // MFCreateVirtualCamera only creates the registration object; Start
        // is what actually creates the device node and begins Frame Server
        // hosting. Passing nullptr means no completion callback — the device
        // appears asynchronously shortly after.
        hr = virtual_camera->Start(nullptr);
        if (FAILED(hr)) {
            virtual_camera->Remove();
            state_ = VirtualCameraState::failed;
            process_logger().error(L"IMFVirtualCamera::Start failed for '" + config_.device_name + L"'");
            return hr;
        }

        virtual_camera_ = virtual_camera;
        state_ = VirtualCameraState::running;
        process_logger().info(L"FyxCam virtual camera registered: '" + config_.device_name + L"'");
        return S_OK;
    }

    HRESULT stop() override {
        return remove();
    }

    HRESULT remove() override {
        std::lock_guard lock(mutex_);
        if (virtual_camera_ == nullptr) {
            state_ = VirtualCameraState::stopped;
            return S_OK;
        }
        const HRESULT hr = virtual_camera_->Remove();
        virtual_camera_.Reset();
        state_ = VirtualCameraState::stopped;
        return hr;
    }

    VirtualCameraState state() const override {
        return state_;
    }

    std::wstring device_name() const override {
        return config_.device_name;
    }

private:
    InstanceConfig config_;
    AppPaths paths_;
    std::mutex mutex_;
    ComPtr<IMFVirtualCamera> virtual_camera_;
    VirtualCameraState state_ = VirtualCameraState::stopped;
};

} // namespace

std::unique_ptr<IVirtualCamera> create_virtual_camera(
    const InstanceConfig& config,
    std::wstring& error_message) {
    error_message.clear();
    if (config.device_name.empty()) {
        error_message = L"FyxCam device name must not be empty";
        return nullptr;
    }
    return std::make_unique<MfVirtualCamera>(config, resolve_app_paths(config.instance_id));
}

} // namespace fyxcam::camera
