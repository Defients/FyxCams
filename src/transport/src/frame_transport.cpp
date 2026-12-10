#include "fyxcam/transport/frame_transport.hpp"

#include "fyxcam/common/instance.hpp"

namespace fyxcam::transport {

TransportIdentity make_transport_identity(const AppPaths& paths, const std::wstring& instance_id) {
    require_valid_instance_id(instance_id);

    TransportIdentity identity;
    identity.instance_id = instance_id;
    identity.user_sid = current_user_sid_string();

    const std::wstring leaf_name = identity.user_sid + L"-" + instance_id + L".fxf";
    identity.backing_file = paths.transport_dir / leaf_name;
    identity.control_pipe_name = L"\\\\.\\pipe\\FyxCam.Control." + identity.user_sid + L"." + instance_id;
    return identity;
}

std::unique_ptr<IFrameTransportWriter> create_file_backed_writer(
    const TransportIdentity&,
    const VideoFormat&,
    std::wstring& error_message) {
    error_message = L"FyxCam frame transport writer is implemented in Phase 2";
    return nullptr;
}

std::unique_ptr<IFrameTransportReader> open_file_backed_reader(
    const TransportIdentity&,
    std::wstring& error_message) {
    error_message = L"FyxCam frame transport reader is implemented in Phase 2";
    return nullptr;
}

} // namespace fyxcam::transport
