#pragma once

#include "fyxcam/common/paths.hpp"
#include "fyxcam/common/video_format.hpp"
#include "fyxcam/transport/frame_layout.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <windows.h>

namespace fyxcam::transport {

struct TransportIdentity {
    std::wstring instance_id;
    std::wstring user_sid;
    std::filesystem::path backing_file;
    std::wstring control_pipe_name;
};

struct FrameView {
    const std::uint8_t* payload = nullptr;
    std::size_t payload_bytes = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride_bytes = 0;
    PixelFormat pixel_format = PixelFormat::unknown;
    std::int64_t frame_timestamp_100ns = 0;
    std::int64_t source_timestamp_100ns = 0;
};

struct FrameCopy {
    std::vector<std::uint8_t> payload;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride_bytes = 0;
    PixelFormat pixel_format = PixelFormat::unknown;
    std::uint64_t frame_index = 0;
    std::int64_t frame_timestamp_100ns = 0;
    std::int64_t source_timestamp_100ns = 0;
    TransportState state = TransportState::stopped;
};

struct CameraTransportStatus {
    DWORD writer_process_id = 0;
    bool registered = false;
    VideoFormat format;
};

class IFrameTransportWriter {
public:
    virtual ~IFrameTransportWriter() = default;
    virtual HRESULT write_frame(const FrameView& frame) = 0;
    virtual void set_state(TransportState state) = 0;
    virtual void update_heartbeat() = 0;
    virtual void set_camera_registered(bool) {}
};

class IFrameTransportReader {
public:
    virtual ~IFrameTransportReader() = default;
    virtual HRESULT read_latest(FrameCopy& output) = 0;
    virtual TransportState state() const = 0;
    virtual std::uint64_t last_frame_index() const = 0;
    // True when the writer's heartbeat is fresh (within ~2 s). Cross-process
    // safe: heartbeat values are machine-global QPC ticks.
    virtual bool writer_alive() const = 0;
    virtual CameraTransportStatus camera_status() const = 0;
};

[[nodiscard]] TransportIdentity make_transport_identity(const AppPaths& paths, const std::wstring& instance_id);

// Implemented in Phase 2. Factories are declared now so capture and camera code
// depend on the boundary rather than concrete shared-memory details.
[[nodiscard]] std::unique_ptr<IFrameTransportWriter> create_file_backed_writer(
    const TransportIdentity& identity,
    const VideoFormat& format,
    std::wstring& error_message);

[[nodiscard]] std::unique_ptr<IFrameTransportReader> open_file_backed_reader(
    const TransportIdentity& identity,
    std::wstring& error_message);

} // namespace fyxcam::transport
