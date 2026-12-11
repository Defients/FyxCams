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
#include <cwctype>
#include <exception>
#include <future>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace fyxcam::capture {
namespace {

std::wstring lowercase(std::wstring value) {
    for (auto& ch : value) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return value;
}

std::wstring read_registry_string(HKEY key, const wchar_t* subkey, const wchar_t* value_name) {
    wchar_t buffer[512]{};
    DWORD size = sizeof(buffer) - sizeof(wchar_t);
    if (RegGetValueW(key, subkey, value_name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
                     nullptr, buffer, &size) != ERROR_SUCCESS) {
        return {};
    }
    return buffer;
}

// Windows virtual cameras record their media source CLSID in the device
// interface registry key. Phone Link registers its source as "Cross Device
// Virtual Camera Source", which identifies it without ever activating it.
bool is_phone_camera_link(const std::wstring& symbolic_link) {
    const std::wstring link = lowercase(symbolic_link);
    const std::wstring marker = L"vcamdevapi#";
    const std::size_t start = link.find(marker);
    if (start == std::wstring::npos) {
        return false;
    }
    const std::size_t hash_begin = start + marker.size();
    const std::size_t hash_end = link.find(L'#', hash_begin);
    const std::wstring needle = marker + link.substr(hash_begin, hash_end - hash_begin);

    HKEY classes = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Control\\DeviceClasses\\{e5323777-f976-4f5b-9b55-b94699c46e44}",
                      0, KEY_READ | KEY_WOW64_64KEY, &classes) != ERROR_SUCCESS) {
        return false;
    }
    bool phone = false;
    wchar_t name[512];
    for (DWORD index = 0; !phone; ++index) {
        DWORD name_length = static_cast<DWORD>(std::size(name));
        if (RegEnumKeyExW(classes, index, name, &name_length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        if (lowercase(name).find(needle) == std::wstring::npos) {
            continue;
        }
        // The parameters live under the interface reference-string subkey
        // (e.g. "#\{fcebba03-...}\Device Parameters").
        std::wstring clsid;
        HKEY interface_key = nullptr;
        if (RegOpenKeyExW(classes, name, 0, KEY_READ | KEY_WOW64_64KEY, &interface_key) == ERROR_SUCCESS) {
            wchar_t reference[512];
            for (DWORD sub = 0; clsid.empty(); ++sub) {
                DWORD reference_length = static_cast<DWORD>(std::size(reference));
                if (RegEnumKeyExW(interface_key, sub, reference, &reference_length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
                    break;
                }
                const std::wstring parameters = std::wstring(reference) + L"\\Device Parameters";
                clsid = read_registry_string(interface_key, parameters.c_str(), L"CustomCaptureSourceClsid");
            }
            RegCloseKey(interface_key);
        }
        if (clsid.empty()) {
            break;
        }
        const std::wstring clsid_key = L"SOFTWARE\\Classes\\CLSID\\" + clsid;
        const std::wstring description = lowercase(read_registry_string(HKEY_LOCAL_MACHINE, clsid_key.c_str(), nullptr));
        const std::wstring server = lowercase(
            read_registry_string(HKEY_LOCAL_MACHINE, (clsid_key + L"\\InprocServer32").c_str(), nullptr));
        for (const std::wstring& text : {description, server}) {
            if (text.find(L"cross device") != std::wstring::npos || text.find(L"crossdevice") != std::wstring::npos ||
                text.find(L"phone link") != std::wstring::npos || text.find(L"yourphone") != std::wstring::npos) {
                phone = true;
            }
        }
        break;
    }
    RegCloseKey(classes);
    return phone;
}

std::vector<WebcamDeviceInfo> enumerate_webcam_devices_impl() {
    std::vector<WebcamDeviceInfo> names;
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
                    WebcamDeviceInfo info;
                    info.name = name;
                    CoTaskMemFree(name);
                    wchar_t* link = nullptr;
                    UINT32 link_length = 0;
                    if (SUCCEEDED(devices[i]->GetAllocatedString(
                            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &link_length)) && link) {
                        info.phone_camera = is_phone_camera_link(link);
                        CoTaskMemFree(link);
                    }
                    names.push_back(std::move(info));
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
        running_ = true;
        std::promise<HRESULT> started;
        auto result = started.get_future();
        capture_thread_ = std::thread([this, started = std::move(started)]() mutable {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const HRESULT mf = FAILED(com) ? com : MFStartup(MF_VERSION, MFSTARTUP_FULL);
            bool startup_reported = false;
            try {
                const HRESULT hr = FAILED(mf) ? mf : open_device();
                if (FAILED(mf)) {
                    set_error(hresult_message(mf, FAILED(com) ? L"CoInitializeEx" : L"MFStartup"));
                }
                state_ = SUCCEEDED(hr) ? CaptureState::running : CaptureState::failed;
                started.set_value(hr);
                startup_reported = true;
                if (SUCCEEDED(hr)) {
                    capture_loop();
                }
            } catch (const std::exception& error) {
                const std::string what = error.what();
                set_error(L"Webcam capture failed: " + std::wstring(what.begin(), what.end()));
                state_ = CaptureState::failed;
                if (!startup_reported) started.set_value(E_FAIL);
            }
            close_device();
            if (SUCCEEDED(mf)) MFShutdown();
            if (SUCCEEDED(com)) CoUninitialize();
        });
        return result.get();
    }

    HRESULT stop() override {
        running_ = false;
        if (capture_thread_.joinable()) {
            capture_thread_.join();
        }
        if (state_ == CaptureState::running) state_ = CaptureState::stopped;
        return S_OK;
    }

    CaptureState state() const override { return state_.load(); }
    std::uint64_t frames_written() const override { return frames_written_.load(); }
    std::wstring last_error() const override {
        std::lock_guard lock(error_mutex_);
        return last_error_;
    }

private:
    void set_error(const std::wstring& message) {
        std::lock_guard lock(error_mutex_);
        last_error_ = message;
        process_logger().error(message);
    }

    HRESULT open_device() {
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = MFCreateAttributes(&attrs, 1);
        if (SUCCEEDED(hr)) {
            hr = attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        }
        if (FAILED(hr)) {
            set_error(hresult_message(hr, L"Configuring webcam enumeration"));
            return hr;
        }

        IMFActivate** devices = nullptr;
        UINT32 count = 0;
        hr = MFEnumDeviceSources(attrs.Get(), &devices, &count);
        if (FAILED(hr) || count == 0) {
            set_error(L"No webcam devices found");
            return FAILED(hr) ? hr : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }

        ComPtr<IMFActivate> exact;
        ComPtr<IMFActivate> partial;
        unsigned int exact_count = 0;
        unsigned int partial_count = 0;
        const std::wstring filter = lowercase(config_.source.webcam.device_name_filter);
        for (UINT32 i = 0; i < count; ++i) {
            wchar_t* name = nullptr;
            UINT32 len = 0;
            devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
            const std::wstring device_name = name ? name : L"";
            if (name) CoTaskMemFree(name);
            process_logger().info(L"webcam device: '" + device_name + L"'");
            const std::wstring name_key = lowercase(device_name);
            if (filter.empty()) {
                if (i == 0) exact = devices[i];
            } else if (name_key == filter) {
                exact = devices[i];
                ++exact_count;
            } else if (name_key.find(filter) != std::wstring::npos) {
                partial = devices[i];
                ++partial_count;
            }
            devices[i]->Release();
        }
        CoTaskMemFree(devices);

        if (exact_count > 1 || (!exact && partial_count > 1)) {
            set_error(L"More than one webcam matches '" + config_.source.webcam.device_name_filter + L"'. Use its full name.");
            return HRESULT_FROM_WIN32(ERROR_DUP_NAME);
        }
        const auto& chosen = exact ? exact : partial;
        if (!chosen) {
            set_error(L"No webcam matches '" + config_.source.webcam.device_name_filter + L"'");
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }

        hr = chosen->ActivateObject(IID_PPV_ARGS(&media_source_));
        if (FAILED(hr)) {
            set_error(hresult_message(hr, L"Opening webcam"));
            return hr;
        }

        ComPtr<IMFAttributes> reader_attrs;
        hr = MFCreateAttributes(&reader_attrs, 2);
        if (SUCCEEDED(hr)) hr = reader_attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromMediaSource(media_source_.Get(), reader_attrs.Get(), &reader_);
        if (FAILED(hr)) {
            set_error(hresult_message(hr, L"Creating webcam reader"));
            return hr;
        }

        // Request RGB32 output at the configured resolution/framerate. The
        // source reader's video processor converts and scales as needed.
        ComPtr<IMFMediaType> out_type;
        hr = MFCreateMediaType(&out_type);
        if (FAILED(hr)) {
            set_error(hresult_message(hr, L"Creating webcam format"));
            return hr;
        }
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
            set_error(hresult_message(hr, L"Negotiating webcam format"));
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

    void wait_before_reopen() {
        for (int i = 0; i < 20 && running_; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    void capture_loop() {
        std::vector<std::uint8_t> frame_buffer;
        while (running_) {
            if (!reader_) {
                wait_before_reopen();
                if (!running_) {
                    break;
                }
                close_device();
                if (SUCCEEDED(open_device())) {
                    state_ = CaptureState::running;
                    process_logger().info(L"webcam reopened after source loss");
                }
                continue;
            }

            DWORD stream_flags = 0;
            LONGLONG timestamp = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &stream_flags, &timestamp, &sample);
            if (FAILED(hr) || (stream_flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                set_error(L"Webcam stopped delivering frames");
                writer_.set_state(transport::TransportState::offline);
                state_ = CaptureState::source_lost;
                close_device();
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

    const InstanceConfig config_;
    transport::IFrameTransportWriter& writer_;
    std::atomic<CaptureState> state_{CaptureState::stopped};
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> frames_written_{0};
    mutable std::mutex error_mutex_;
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

std::vector<WebcamDeviceInfo> enumerate_webcam_device_info() {
    return enumerate_webcam_devices_impl();
}

std::vector<std::wstring> enumerate_webcam_devices() {
    std::vector<std::wstring> names;
    for (auto& info : enumerate_webcam_devices_impl()) {
        names.push_back(std::move(info.name));
    }
    return names;
}

} // namespace fyxcam::capture
