#pragma once

#include "fyxcam/transport/frame_transport.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include <windows.h>

namespace fyxcam::controller {

// Implements the transport writer interface but keeps the newest frame in a
// plain buffer. Used by controller-hosted previews where no cross-process
// transport is needed.
class MemoryFrameWriter final : public transport::IFrameTransportWriter {
public:
    HRESULT write_frame(const transport::FrameView& frame) override {
        const std::size_t row_bytes = static_cast<std::size_t>(frame.width) * 4;
        const std::size_t stride = frame.stride_bytes;
        if (!frame.payload || !frame.width || !frame.height || frame.pixel_format != PixelFormat::bgra32 ||
            stride < row_bytes || frame.payload_bytes / stride < frame.height) {
            return E_INVALIDARG;
        }
        std::lock_guard lock(mutex_);
        try {
            pixels_.resize(row_bytes * frame.height);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        for (std::uint32_t y = 0; y < frame.height; ++y) {
            std::memcpy(pixels_.data() + row_bytes * y, frame.payload + stride * y, row_bytes);
        }
        width_ = frame.width;
        height_ = frame.height;
        ++frame_index_;
        has_frame_ = true;
        return S_OK;
    }

    void set_state(transport::TransportState) override {}
    void update_heartbeat() override {}

    bool grab_frame(std::vector<std::uint8_t>& out, std::uint32_t& width, std::uint32_t& height) const {
        std::lock_guard lock(mutex_);
        if (!has_frame_) {
            return false;
        }
        out = pixels_;
        width = width_;
        height = height_;
        return true;
    }

    std::uint64_t frame_index() const {
        std::lock_guard lock(mutex_);
        return frame_index_;
    }

    void clear() {
        std::lock_guard lock(mutex_);
        pixels_.clear();
        width_ = 0;
        height_ = 0;
        frame_index_ = 0;
        has_frame_ = false;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::uint8_t> pixels_;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::uint64_t frame_index_ = 0;
    bool has_frame_ = false;
};

} // namespace fyxcam::controller
