#pragma once

#include <cstddef>
#include <cstdint>

namespace fyxcam::transport {

// Bytes 'F', 'Y', 'X', 'C' in memory order.
inline constexpr std::uint32_t frame_transport_magic = 0x43585946;
inline constexpr std::uint32_t frame_transport_abi_version = 1;
inline constexpr std::uint32_t frame_transport_header_size = 256;
inline constexpr std::uint32_t frame_transport_payload_offset = 256;
inline constexpr std::size_t frame_transport_instance_id_bytes = 64;

enum class TransportState : std::uint32_t {
    stopped = 0,
    starting = 1,
    live = 2,
    stale = 3,
    offline = 4,
    error = 5,
};

struct alignas(8) FrameHeader {
    std::uint32_t magic;
    std::uint32_t abi_version;
    std::uint32_t header_size;
    std::uint32_t payload_offset;
    std::uint32_t payload_capacity_bytes;
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t stride_bytes;
    std::uint32_t pixel_format;
    std::uint32_t fps_numerator;
    std::uint32_t fps_denominator;
    std::uint32_t state;
    std::uint32_t writer_process_id;
    std::uint32_t payload_size_bytes;

    // Even when stable. The writer increments to odd before mutation and to the
    // next even value after mutation; readers retry while odd or changing.
    volatile std::uint64_t sequence;
    volatile std::uint64_t frame_index;
    volatile std::int64_t frame_timestamp_100ns;
    volatile std::uint64_t writer_heartbeat_qpc;
    volatile std::int64_t source_timestamp_100ns;

    char instance_id_utf8[frame_transport_instance_id_bytes];
    // Zero in older producers. Set after IMFVirtualCamera::Start succeeds.
    volatile std::uint32_t camera_registered;
    std::uint8_t reserved[92];
};

static_assert(sizeof(FrameHeader) == frame_transport_header_size);
static_assert(offsetof(FrameHeader, sequence) == 56);
static_assert(offsetof(FrameHeader, instance_id_utf8) == 96);
static_assert(offsetof(FrameHeader, camera_registered) == 160);

} // namespace fyxcam::transport
