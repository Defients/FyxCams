// Webcam capture source backed by Media Foundation device capture.
//
// Uses MFCreateDeviceSource + IMFSourceReader with the video processor
// enabled, which performs format conversion (NV12/MJPEG/YUY2 -> RGB32)
// and scaling to the configured output resolution on the GPU/driver
// where possible. RGB32 in MF memory layout is B,G,R,X byte order,
// which matches the transport's BGRA32 pixel format.

#include "fyxcam/capture/capture_session.hpp"
#include "fyxcam/common/logging.hpp"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>

#include <atomic>
#include <cmath>
#include <chrono>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace fyxcam::capture {
namespace {

std::vector<std::wstring> enumerate_webcam_devices_impl() {
    std::vector<std::wstring> names;
    HRESULT hr_init = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr_init)) {
        return names;
    }
    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 1))) {
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        IMFActivate** devices = nullptr;
        UINT32 count = 0;
        if (SUCCEEDED(MFEnumDeviceSources(attrs.Get(), &devices, &count))) {
            for (UINT32 i = 0; i < count; ++i) {
                wchar_t* name = nullptr;
                UINT32 len = 0;
                if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len)) && name) {
                    names.emplace_back(name);
                    CoTaskMemFree(name);
                }
                devices[i]->Release();
            }
            CoTaskMemFree(devices);
        }
    }
    MFShutdown();
    return names;
}

class WebcamSession : public ICaptureSession {
public:
    WebcamSession(const InstanceConfig& config, transport::IFrameTransportWriter& writer)
        : config_(config), writer_(writer) {}

    ~WebcamSession() override {
        stop();
    }

    HRESULT start() override {
        state_ = CaptureState::starting;
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        if (FAILED(hr)) {
            last_error_ = L"MFStartup failed 0x" + hex(hr);
            state_ = CaptureState::failed;
            return hr;
        }
        hr = open_device();
        if (FAILED(hr)) {
            state_ = CaptureState::failed;
            return hr;
        }
        running_ = true;
        capture_thread_ = std::thread([this] { capture_loop(); });
        state_ = CaptureState::running;
        return S_OK;
    }

    HRESULT stop() override {
        if (!running_.exchange(false)) {
            return S_OK;
        }
        if (capture_thread_.joinable()) {
            capture_thread_.join();
        }
        close_device();
        MFShutdown();
        state_ = CaptureState::stopped;
        return S_OK;
    }

    CaptureState state() const override { return state_.load(); }
    std::uint64_t frames_written() const override { return frames_written_.load(); }
    std::wstring last_error() const override { return last_error_; }

private:
    static std::wstring hex(HRESULT hr) {
        wchar_t buf[16]{};
        swprintf_s(buf, L"%08lx", static_cast<unsigned long>(hr));
        return buf;
    }

    HRESULT open_device() {
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = MFCreateAttributes(&attrs, 1);
        if (FAILED(hr)) {
            last_error_ = L"MFCreateAttributes failed 0x" + hex(hr);
            return hr;
        }
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

        IMFActivate** devices = nullptr;
        UINT32 count = 0;
        hr = MFEnumDeviceSources(attrs.Get(), &devices, &count);
        if (FAILED(hr) || count == 0) {
            last_error_ = L"no webcam devices enumerated";
            return FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }

        ComPtr<IMFActivate> chosen;
        const std::wstring& filter = config_.source.webcam.device_name_filter;
        for (UINT32 i = 0; i < count; ++i) {
            wchar_t* name = nullptr;
            UINT32 len = 0;
            devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
            const std::wstring device_name = name ? name : L"";
            if (name) CoTaskMemFree(name);
            process_logger().info(L"webcam device: '" + device_name + L"'");
            if (!chosen || (!filter.empty() && device_name.find(filter) != std::wstring::npos)) {
                chosen = devices[i];
                if (!filter.empty() && device_name.find(filter) != std::wstring::npos) break;
            }
        }
        for (UINT32 i = 0; i < count; ++i) {
            if (devices[i] != chosen.Get()) devices[i]->Release();
        }
        CoTaskMemFree(devices);

        if (!chosen) {
            last_error_ = L"no webcam matched filter";
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }

        hr = chosen->ActivateObject(IID_PPV_ARGS(&media_source_));
        if (FAILED(hr)) {
            last_error_ = L"webcam ActivateObject failed 0x" + hex(hr);
            return hr;
        }

        ComPtr<IMFAttributes> reader_attrs;
        MFCreateAttributes(&reader_attrs, 2);
        reader_attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        hr = MFCreateSourceReaderFromMediaSource(media_source_.Get(), reader_attrs.Get(), &reader_);
        if (FAILED(hr)) {
            last_error_ = L"MFCreateSourceReader failed 0x" + hex(hr);
            return hr;
        }

        // Request RGB32 output at the configured resolution/framerate. The
        // source reader's video processor converts and scales as needed.
        ComPtr<IMFMediaType> out_type;
        MFCreateMediaType(&out_type);
        out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, config_.output.width, config_.output.height);
        MFSetAttributeRatio(out_type.Get(), MF_MT_FRAME_RATE, config_.output.fps, 1);
        hr = reader_->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, out_type.Get());
        if (FAILED(hr)) {
            // Fall back to the native type; conversion still applies for RGB32 request failures.
            process_logger().info(L"webcam exact media type rejected, trying without frame rate constraint");
            out_type->DeleteAllItems();
            out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            MFSetAttributeSize(out_type.Get(), MF_MT_FRAME_SIZE, config_.output.width, config_.output.height);
            hr = reader_->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, out_type.Get());
        }
        if (FAILED(hr)) {
            last_error_ = L"SetCurrentMediaType failed 0x" + hex(hr);
            return hr;
        }

        ComPtr<IMFMediaType> actual;
        if (SUCCEEDED(reader_->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actual))) {
            UINT32 w = 0, h = 0;
            MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &w, &h);
            if (w != 0 && h != 0) {
                actual_width_ = w;
                actual_height_ = h;
            }
            process_logger().info(L"webcam reader output: " + std::to_wstring(w) + L"x" + std::to_wstring(h));
        }
        return S_OK;
    }

    void close_device() {
        reader_.Reset();
        if (media_source_) {
            media_source_->Shutdown();
            media_source_.Reset();
        }
    }

    // Bilinear BGRA resample. Webcams deliver their native resolution while
    // the camera pipeline requires frames at the configured output size, so
    // mismatched input is scaled here before entering the transport.
    static void scale_bgra_bilinear(
        const std::uint8_t* src, std::uint32_t sw, std::uint32_t sh,
        std::uint8_t* dst, std::uint32_t dw, std::uint32_t dh) {
        for (std::uint32_t y = 0; y < dh; ++y) {
            const double fy = (static_cast<double>(y) + 0.5) * sh / dh - 0.5;
            const std::uint32_t y0 = static_cast<std::uint32_t>(std::max(0.0, std::floor(fy)));
            const std::uint32_t y1 = std::min(y0 + 1, sh - 1);
            const double wy = fy - std::floor(fy);
            for (std::uint32_t x = 0; x < dw; ++x) {
                const double fx = (static_cast<double>(x) + 0.5) * sw / dw - 0.5;
                const std::uint32_t x0 = static_cast<std::uint32_t>(std::max(0.0, std::floor(fx)));
                const std::uint32_t x1 = std::min(x0 + 1, sw - 1);
                const double wx = fx - std::floor(fx);
                const std::uint8_t* p00 = src + (static_cast<size_t>(y0) * sw + x0) * 4;
                const std::uint8_t* p01 = src + (static_cast<size_t>(y0) * sw + x1) * 4;
                const std::uint8_t* p10 = src + (static_cast<size_t>(y1) * sw + x0) * 4;
                const std::uint8_t* p11 = src + (static_cast<size_t>(y1) * sw + x1) * 4;
                std::uint8_t* out = dst + (static_cast<size_t>(y) * dw + x) * 4;
                for (int c = 0; c < 4; ++c) {
                    const double top = p00[c] * (1.0 - wx) + p01[c] * wx;
                    const double bottom = p10[c] * (1.0 - wx) + p11[c] * wx;
                    out[c] = static_cast<std::uint8_t>(top * (1.0 - wy) + bottom * wy + 0.5);
                }
            }
        }
    }

    void capture_loop() {
        std::vector<std::uint8_t> frame_buffer;
        while (running_) {
            DWORD stream_flags = 0;
            LONGLONG timestamp = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &stream_flags, &timestamp, &sample);
            if (FAILED(hr) || (stream_flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                process_logger().error(L"webcam read failed/ended 0x" + hex(hr) + L"; attempting reopen");
                state_ = CaptureState::source_lost;
                close_device();
                std::this_thread::sleep_for(std::chrono::seconds(2));
                if (!running_) break;
                if (SUCCEEDED(open_device())) {
                    state_ = CaptureState::running;
                    process_logger().info(L"webcam reopened after source loss");
                    continue;
                }
                continue;
            }
            if (!sample) {
                continue; // stream tick without data
            }

            ComPtr<IMFMediaBuffer> buffer;
            if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) continue;
            BYTE* data = nullptr;
            DWORD length = 0;
            if (FAILED(buffer->Lock(&data, nullptr, &length))) continue;

            const std::uint32_t src_width = actual_width_ != 0 ? actual_width_ : config_.output.width;
            const std::uint32_t src_height = actual_height_ != 0 ? actual_height_ : config_.output.height;
            const std::size_t src_expected = static_cast<std::size_t>(src_width) * src_height * 4;
            if (length >= src_expected) {
                const std::uint32_t out_width = config_.output.width;
                const std::uint32_t out_height = config_.output.height;
                const std::uint8_t* payload = data;
                if (src_width != out_width || src_height != out_height) {
                    const std::size_t out_bytes = static_cast<std::size_t>(out_width) * out_height * 4;
                    if (scaled_buffer_.size() < out_bytes) {
                        scaled_buffer_.resize(out_bytes);
                    }
                    scale_bgra_bilinear(data, src_width, src_height, scaled_buffer_.data(), out_width, out_height);
                    payload = scaled_buffer_.data();
                }
                transport::FrameView view{};
                view.payload = payload;
                view.payload_bytes = static_cast<std::size_t>(out_width) * out_height * 4;
                view.width = out_width;
                view.height = out_height;
                view.stride_bytes = out_width * 4;
                view.pixel_format = PixelFormat::bgra32;
                view.frame_timestamp_100ns = timestamp;
                view.source_timestamp_100ns = timestamp;
                if (SUCCEEDED(writer_.write_frame(view))) {
                    ++frames_written_;
                }
            }
            buffer->Unlock();
        }
    }

    const InstanceConfig& config_;
    transport::IFrameTransportWriter& writer_;
    std::atomic<CaptureState> state_{CaptureState::stopped};
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> frames_written_{0};
    std::wstring last_error_;
    ComPtr<IMFMediaSource> media_source_;
    ComPtr<IMFSourceReader> reader_;
    std::uint32_t actual_width_ = 0;
    std::uint32_t actual_height_ = 0;
    std::vector<std::uint8_t> scaled_buffer_;
    std::thread capture_thread_;
};

} // namespace

std::unique_ptr<ICaptureSession> create_webcam_session(
    const InstanceConfig& config,
    transport::IFrameTransportWriter& frame_writer) {
    return std::make_unique<WebcamSession>(config, frame_writer);
}

std::vector<std::wstring> enumerate_webcam_devices() {
    return enumerate_webcam_devices_impl();
}

} // namespace fyxcam::capture
