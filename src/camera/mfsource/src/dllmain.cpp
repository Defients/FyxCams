// FyxCams.MFSource.dll - Media Foundation virtual camera media source.
//
// This DLL is loaded into the Windows Frame Server service (svchost, Local
// Service, session 0). It must therefore:
//   - read frames from the file-backed transport (the only shared-memory
//     flavor visible across the service boundary),
//   - keep all persistent state in instance members or DLL globals because
//     Frame Server creates and destroys fresh COM objects on probe cycles,
//   - never depend on user-session objects or environment variables.
//
// Configuration arrives through IMFActivate attributes set by the registering
// process via IMFVirtualCamera::SetItem (see camera_ids.h).

#include "fyxcam/camera/camera_ids.h"
#include "fyxcam/common/nv12_conversion.hpp"
#include "fyxcam/transport/frame_transport.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <ks.h>
#include <ksmedia.h>
#include <windows.h>
#include <wrl.h>

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;
using Microsoft::WRL::ClassicCom;

// Minimal WIL-style error macros (the real WIL is not available here).
#define RETURN_IF_FAILED(hr) do { const HRESULT fyxcam_hr_ = (hr); if (FAILED(fyxcam_hr_)) { return fyxcam_hr_; } } while (0)
#define RETURN_HR_IF(hr, cond) do { if (cond) { return (hr); } } while (0)
#define RETURN_HR_IF_NULL(hr, ptr) do { if ((ptr) == nullptr) { return (hr); } } while (0)

namespace {

void dll_debug_log(const char* message) {
    wchar_t temp_path[MAX_PATH]{};
    const DWORD length = GetTempPathW(MAX_PATH, temp_path);
    if (length == 0 || length >= MAX_PATH) {
        return;
    }
    const std::wstring path = std::wstring(temp_path) + L"fyxcam-mfsource-debug.log";
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = 0;
    SetFilePointerEx(file, pos, nullptr, FILE_END);
    std::string narrow(message);
    narrow += "\r\n";
    DWORD written = 0;
    WriteFile(file, narrow.data(), static_cast<DWORD>(narrow.size()), &written, nullptr);
    CloseHandle(file);
}

HRESULT copy_string_attribute(IMFAttributes* attributes, REFGUID key, std::wstring& output) {
    UINT32 length = 0;
    if (FAILED(attributes->GetStringLength(key, &length)) || length == 0 || length > 4096) {
        return E_INVALIDARG;
    }
    output.assign(length + 1, L'\0');
    UINT32 copied = 0;
    const HRESULT hr = attributes->GetString(key, output.data(), length + 1, &copied);
    if (FAILED(hr)) {
        return hr;
    }
    output.resize(copied);
    return S_OK;
}

class FyxCamMediaSource;

// ---------------------------------------------------------------------------
// FyxCamMediaStream: single video stream. Frame production is pull-driven:
// every RequestSample synchronously produces one frame, which matches how
// Frame Server paces camera sources.
// ---------------------------------------------------------------------------
class FyxCamMediaStream final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaStream> {
public:
    FyxCamMediaStream() = default;
    ~FyxCamMediaStream() override = default;

    HRESULT Initialize(IMFMediaSource* parent, std::uint32_t width, std::uint32_t height, std::uint32_t fps) {
        std::lock_guard lock(mutex_);
        width_ = width;
        height_ = height;
        fps_ = fps == 0 ? 30 : fps;

        ComPtr<IMFMediaType> media_type;
        RETURN_IF_FAILED(MFCreateMediaType(&media_type));
        RETURN_IF_FAILED(media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        RETURN_IF_FAILED(media_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
        RETURN_IF_FAILED(media_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        RETURN_IF_FAILED(media_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
        RETURN_IF_FAILED(MFSetAttributeSize(media_type.Get(), MF_MT_FRAME_SIZE, width, height));
        RETURN_IF_FAILED(MFSetAttributeRatio(media_type.Get(), MF_MT_FRAME_RATE, fps_, 1));
        RETURN_IF_FAILED(MFSetAttributeRatio(media_type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
        const std::uint32_t bitrate = width * height * 12 * fps_;
        RETURN_IF_FAILED(media_type->SetUINT32(MF_MT_AVG_BITRATE, bitrate));

        IMFMediaType* type_array[] = {media_type.Get()};
        RETURN_IF_FAILED(MFCreateStreamDescriptor(0, 1, type_array, &stream_descriptor_));
        ComPtr<IMFMediaTypeHandler> type_handler;
        RETURN_IF_FAILED(stream_descriptor_->GetMediaTypeHandler(&type_handler));
        RETURN_IF_FAILED(type_handler->SetCurrentMediaType(media_type.Get()));
        media_type_ = media_type;

        // Frame Server requires these on both the stream object and the
        // stream descriptor, exposed through IMFMediaSourceEx.
        RETURN_IF_FAILED(MFCreateAttributes(&stream_attributes_, 4));
        RETURN_IF_FAILED(stream_attributes_->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE));
        RETURN_IF_FAILED(stream_attributes_->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0));
        RETURN_IF_FAILED(stream_attributes_->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1));
        RETURN_IF_FAILED(stream_attributes_->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color));
        RETURN_IF_FAILED(stream_descriptor_->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE));
        RETURN_IF_FAILED(stream_descriptor_->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0));
        RETURN_IF_FAILED(stream_descriptor_->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1));
        RETURN_IF_FAILED(stream_descriptor_->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color));

        RETURN_IF_FAILED(MFCreateEventQueue(&event_queue_));
        parent_ = parent;
        return S_OK;
    }

    IMFAttributes* stream_attributes() const {
        return stream_attributes_.Get();
    }

    HRESULT Shutdown() {
        std::lock_guard lock(mutex_);
        shutdown_ = true;
        running_ = false;
        if (event_queue_) {
            event_queue_->Shutdown();
            event_queue_.Reset();
        }
        parent_.Reset();
        return S_OK;
    }

    HRESULT SetRunning(bool running) {
        std::lock_guard lock(mutex_);
        running_ = running;
        return S_OK;
    }

    // IMFMediaEventGenerator
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_ || event_queue_ == nullptr);
        return event_queue_->BeginGetEvent(callback, state);
    }

    IFACEMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_ || event_queue_ == nullptr);
        return event_queue_->EndGetEvent(result, event);
    }

    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override {
        ComPtr<IMFMediaEventQueue> queue;
        {
            std::lock_guard lock(mutex_);
            RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_ || event_queue_ == nullptr);
            queue = event_queue_;
        }
        return queue->GetEvent(flags, event);
    }

    IFACEMETHODIMP QueueEvent(MediaEventType type, REFGUID extended_type, HRESULT status, const PROPVARIANT* value) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_ || event_queue_ == nullptr);
        return event_queue_->QueueEventParamVar(type, extended_type, status, value);
    }

    // IMFMediaStream
    IFACEMETHODIMP GetMediaSource(IMFMediaSource** source) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF_NULL(E_POINTER, source);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_);
        return parent_.CopyTo(source);
    }

    IFACEMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** descriptor) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF_NULL(E_POINTER, descriptor);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_);
        return stream_descriptor_.CopyTo(descriptor);
    }

    IFACEMETHODIMP RequestSample(IUnknown* token) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_ || event_queue_ == nullptr);
        RETURN_HR_IF(MF_E_INVALIDREQUEST, !running_);

        if (fill_frame_ == nullptr) {
            return MF_E_UNEXPECTED;
        }

        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        const std::uint32_t frame_bytes = width_ * height_ * 3 / 2;
        RETURN_IF_FAILED(MFCreateSample(&sample));
        RETURN_IF_FAILED(MFCreateMemoryBuffer(frame_bytes, &buffer));
        RETURN_IF_FAILED(sample->AddBuffer(buffer.Get()));

        BYTE* raw = nullptr;
        DWORD max_length = 0;
        DWORD current_length = 0;
        RETURN_IF_FAILED(buffer->Lock(&raw, &max_length, &current_length));
        HRESULT fill_result = S_OK;
        if (max_length < frame_bytes) {
            fill_result = E_UNEXPECTED;
        } else {
            fill_result = fill_frame_(raw, frame_bytes);
        }
        buffer->Unlock();
        RETURN_IF_FAILED(fill_result);
        RETURN_IF_FAILED(buffer->SetCurrentLength(frame_bytes));

        RETURN_IF_FAILED(sample->SetSampleTime(MFGetSystemTime()));
        RETURN_IF_FAILED(sample->SetSampleDuration(10000000LL / fps_));
        if (token != nullptr) {
            RETURN_IF_FAILED(sample->SetUnknown(MFSampleExtension_Token, token));
        }
        RETURN_IF_FAILED(event_queue_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get()));
        return S_OK;
    }

    // Called by the owning source once configuration is known. The callback
    // fills an NV12 output buffer and is invoked under the stream lock. The
    // source owns this stream and outlives it, so binding it raw is safe.
    template <typename Fn>
    void SetFrameFillCallback(Fn&& fill) {
        fill_frame_ = std::forward<Fn>(fill);
    }

private:
    std::mutex mutex_;
    ComPtr<IMFMediaSource> parent_;
    ComPtr<IMFStreamDescriptor> stream_descriptor_;
    ComPtr<IMFMediaType> media_type_;
    ComPtr<IMFMediaEventQueue> event_queue_;
    ComPtr<IMFAttributes> stream_attributes_;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::uint32_t fps_ = 30;
    bool running_ = false;
    bool shutdown_ = false;
    std::function<HRESULT(std::uint8_t*, std::uint32_t)> fill_frame_;
};

// ---------------------------------------------------------------------------
// FyxCamMediaSource: one-stream video source reading the FyxCam transport.
// ---------------------------------------------------------------------------
class FyxCamMediaSource final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaSourceEx, IMFMediaSource> {
public:
    FyxCamMediaSource() = default;
    ~FyxCamMediaSource() override = default;

    HRESULT Initialize(IMFAttributes* attributes) {
        std::lock_guard lock(mutex_);

        RETURN_IF_FAILED(copy_string_attribute(attributes, FYXCAM_ATTR_TRANSPORT_PATH, transport_path_));
        RETURN_IF_FAILED(copy_string_attribute(attributes, FYXCAM_ATTR_INSTANCE_ID, instance_id_));

        UINT32 width = 0;
        UINT32 height = 0;
        UINT32 fps = 30;
        RETURN_IF_FAILED(attributes->GetUINT32(FYXCAM_ATTR_WIDTH, &width));
        RETURN_IF_FAILED(attributes->GetUINT32(FYXCAM_ATTR_HEIGHT, &height));
        (void)attributes->GetUINT32(FYXCAM_ATTR_FPS, &fps);
        if (width == 0 || height == 0 || width > 8192 || height > 8192) {
            return E_INVALIDARG;
        }
        width = (width / 2) * 2; // NV12 requires even dimensions
        height = (height / 2) * 2;
        width_ = width;
        height_ = height;
        fps_ = fps == 0 ? 30 : fps;

        // Source attribute store: the activation attributes are copied in and
        // a sensor profile collection is attached. The Legacy profile is
        // mandatory; without it Frame Server does not treat the source as a
        // camera at all.
        RETURN_IF_FAILED(MFCreateAttributes(&source_attributes_, 8));
        RETURN_IF_FAILED(attributes->CopyAllItems(source_attributes_.Get()));
        ComPtr<IMFSensorProfileCollection> profile_collection;
        ComPtr<IMFSensorProfile> profile;
        RETURN_IF_FAILED(MFCreateSensorProfileCollection(&profile_collection));
        RETURN_IF_FAILED(MFCreateSensorProfile(KSCAMERAPROFILE_Legacy, 0, nullptr, &profile));
        RETURN_IF_FAILED(profile->AddProfileFilter(0, L"((RES==;FRT<=120,1;SUT==))"));
        RETURN_IF_FAILED(profile_collection->AddProfile(profile.Get()));
        profile.Reset();
        RETURN_IF_FAILED(MFCreateSensorProfile(KSCAMERAPROFILE_HighFrameRate, 0, nullptr, &profile));
        RETURN_IF_FAILED(profile->AddProfileFilter(0, L"((RES==;FRT>=60,1;SUT==))"));
        RETURN_IF_FAILED(profile_collection->AddProfile(profile.Get()));
        RETURN_IF_FAILED(source_attributes_->SetUnknown(MF_DEVICEMFT_SENSORPROFILE_COLLECTION, profile_collection.Get()));

        RETURN_IF_FAILED(MFCreateEventQueue(&event_queue_));

        stream_ = Microsoft::WRL::Make<FyxCamMediaStream>();
        RETURN_HR_IF(E_OUTOFMEMORY, stream_ == nullptr);
        RETURN_IF_FAILED(stream_->Initialize(static_cast<IMFMediaSourceEx*>(this), width_, height_, fps_));
        stream_->SetFrameFillCallback([this](std::uint8_t* out, std::uint32_t bytes) { return fill_nv12_frame(out, bytes); });
        return S_OK;
    }

    HRESULT fill_nv12_frame(std::uint8_t* output, std::uint32_t output_bytes) {
        // Lazy-open the transport. The capture writer may start after the
        // camera; black frames are produced until real frames arrive.
        if (!transport_reader_) {
            // Retry roughly once per second rather than every frame.
            if (++transport_retry_count_ % 30 == 1 || transport_retry_count_ == 0) {
                open_transport();
            }
        }

        const std::size_t y_bytes = static_cast<std::size_t>(width_) * height_;
        const std::size_t frame_bytes = y_bytes + y_bytes / 2;
        if (output_bytes < frame_bytes) {
            return E_UNEXPECTED;
        }

        if (transport_reader_) {
            const bool writer_alive = transport_reader_->writer_alive();
            if (!writer_alive && frame_state_ != FrameState::writer_dead) {
                frame_state_ = FrameState::writer_dead;
                dll_debug_log("transport writer heartbeat stale; producing black frames");
            }

            if (writer_alive) {
                bool format_mismatch = false;
                // If no new source frame has been published, skip the large
                // BGRA transport copy entirely and repeat the cached NV12
                // output. This is both the low-latency camera behavior and a
                // major CPU saving on static or lower-motion desktops.
                const std::uint64_t latest_index = transport_reader_->last_frame_index();
                if (!cached_frame_valid_ || latest_index != cached_frame_index_) {
                    const HRESULT read_result = transport_reader_->read_latest(frame_copy_);
                    if (SUCCEEDED(read_result)) {
                        const bool valid_frame =
                            frame_copy_.width == width_ && frame_copy_.height == height_ &&
                            frame_copy_.pixel_format == fyxcam::PixelFormat::bgra32 &&
                            frame_copy_.payload.size() >= static_cast<std::size_t>(width_) * height_ * 4u;
                        if (valid_frame) {
                            if (cached_nv12_frame_.size() != frame_bytes) {
                                try {
                                    cached_nv12_frame_.resize(frame_bytes);
                                } catch (const std::bad_alloc&) {
                                    return E_OUTOFMEMORY;
                                }
                            }
                            fyxcam::convert_bgra_to_nv12_threadpool(
                                frame_copy_.payload.data(),
                                width_,
                                height_,
                                frame_copy_.stride_bytes,
                                cached_nv12_frame_.data(),
                                fyxcam::nv12_conversion_thread_count(width_, height_));
                            cached_frame_index_ = frame_copy_.frame_index;
                            cached_frame_valid_ = true;
                            transient_read_failures_ = 0;
                            if (frame_state_ != FrameState::real_frames) {
                                frame_state_ = FrameState::real_frames;
                                dll_debug_log("real frames flowing from transport");
                            }
                        } else {
                            format_mismatch = true;
                            if (frame_state_ != FrameState::format_mismatch) {
                                frame_state_ = FrameState::format_mismatch;
                                dll_debug_log("transport frame format does not match camera media type; producing black frames");
                            }
                        }
                    } else {
                        // A seqlock reader can lose a race while a large frame
                        // is being written. Repeating the previous complete
                        // frame is correct camera behavior; substituting black
                        // for a transient read failure is what users perceive
                        // as flicker.
                        ++transient_read_failures_;
                        if (transient_read_failures_ == 1) {
                            dll_debug_log("transport read contention; repeating last complete frame");
                        }
                    }
                }

                if (cached_frame_valid_ && !format_mismatch) {
                    std::memcpy(output, cached_nv12_frame_.data(), frame_bytes);
                    return S_OK;
                }
            }
        }

        // Neutral black in NV12: Y=16, U=V=128. This remains the standby
        // behavior before the first complete frame and after the writer is
        // genuinely dead rather than merely contended.
        std::memset(output, 16, y_bytes);
        std::memset(output + y_bytes, 128, y_bytes / 2);
        return S_OK;
    }

    // IMFMediaEventGenerator
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_ || event_queue_ == nullptr);
        return event_queue_->BeginGetEvent(callback, state);
    }

    IFACEMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_ || event_queue_ == nullptr);
        return event_queue_->EndGetEvent(result, event);
    }

    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override {
        ComPtr<IMFMediaEventQueue> queue;
        {
            std::lock_guard lock(mutex_);
            RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_ || event_queue_ == nullptr);
            queue = event_queue_;
        }
        return queue->GetEvent(flags, event);
    }

    IFACEMETHODIMP QueueEvent(MediaEventType type, REFGUID extended_type, HRESULT status, const PROPVARIANT* value) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_ || event_queue_ == nullptr);
        return event_queue_->QueueEventParamVar(type, extended_type, status, value);
    }

    // IMFMediaSourceEx
    IFACEMETHODIMP GetSourceAttributes(IMFAttributes** attributes) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF_NULL(E_POINTER, attributes);
        return source_attributes_.CopyTo(attributes);
    }

    IFACEMETHODIMP GetStreamAttributes(DWORD stream_id, IMFAttributes** attributes) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF_NULL(E_POINTER, attributes);
        RETURN_HR_IF(MF_E_INVALIDSTREAMNUMBER, stream_id != 0 || stream_ == nullptr);
        IMFAttributes* store = stream_->stream_attributes();
        store->AddRef();
        *attributes = store;
        return S_OK;
    }

    IFACEMETHODIMP SetD3DManager(IUnknown*) override {
        // Software source: no D3D device manager needed, accept and ignore.
        return S_OK;
    }

    // IMFMediaSource
    IFACEMETHODIMP GetCharacteristics(DWORD* characteristics) override {
        RETURN_HR_IF_NULL(E_POINTER, characteristics);
        *characteristics = 0;
        return S_OK;
    }

    IFACEMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** descriptor) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF_NULL(E_POINTER, descriptor);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_);
        RETURN_HR_IF(MF_E_NOT_INITIALIZED, stream_ == nullptr);

        ComPtr<IMFStreamDescriptor> stream_descriptor;
        RETURN_IF_FAILED(stream_->GetStreamDescriptor(&stream_descriptor));
        IMFStreamDescriptor* descriptors[] = {stream_descriptor.Get()};
        RETURN_IF_FAILED(MFCreatePresentationDescriptor(1, descriptors, descriptor));
        RETURN_IF_FAILED((*descriptor)->SelectStream(0));
        return S_OK;
    }

    IFACEMETHODIMP Start(IMFPresentationDescriptor*, const GUID*, const PROPVARIANT*) override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_);
        RETURN_HR_IF(MF_E_NOT_INITIALIZED, stream_ == nullptr);

        // A live camera source ignores the requested start position.
        RETURN_IF_FAILED(stream_->SetRunning(true));

        PROPVARIANT start_time;
        PropVariantInit(&start_time);
        start_time.vt = VT_I8;
        start_time.hVal.QuadPart = MFGetSystemTime();
        if (!new_stream_sent_) {
            new_stream_sent_ = true;
            RETURN_IF_FAILED(event_queue_->QueueEventParamUnk(MENewStream, GUID_NULL, S_OK, stream_.Get()));
        }
        RETURN_IF_FAILED(stream_->QueueEvent(MEStreamStarted, GUID_NULL, S_OK, &start_time));
        RETURN_IF_FAILED(event_queue_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &start_time));
        return S_OK;
    }

    IFACEMETHODIMP Stop() override {
        std::lock_guard lock(mutex_);
        RETURN_HR_IF(MF_E_SHUTDOWN, shutdown_);
        if (stream_ != nullptr) {
            RETURN_IF_FAILED(stream_->SetRunning(false));
        }
        PROPVARIANT empty;
        PropVariantInit(&empty);
        if (event_queue_) {
            RETURN_IF_FAILED(event_queue_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, &empty));
        }
        return S_OK;
    }

    IFACEMETHODIMP Pause() override {
        return MF_E_INVALID_STATE_TRANSITION;
    }

    IFACEMETHODIMP Shutdown() override {
        std::lock_guard lock(mutex_);
        if (shutdown_) {
            return MF_E_SHUTDOWN;
        }
        shutdown_ = true;
        if (stream_ != nullptr) {
            stream_->Shutdown();
        }
        if (event_queue_) {
            event_queue_->Shutdown();
        }
        return S_OK;
    }

private:
    void open_transport() {
        fyxcam::transport::TransportIdentity identity;
        identity.instance_id = instance_id_;
        identity.backing_file = transport_path_;
        std::wstring error;
        transport_reader_ = fyxcam::transport::open_file_backed_reader(identity, error);
        if (transport_reader_) {
            dll_debug_log("transport opened inside FrameServer");
        } else if (!transport_open_failure_logged_) {
            transport_open_failure_logged_ = true;
            dll_debug_log("transport open FAILED inside FrameServer; will retry");
        }
    }

    std::mutex mutex_;
    ComPtr<IMFMediaEventQueue> event_queue_;
    ComPtr<FyxCamMediaStream> stream_;
    std::wstring transport_path_;
    std::wstring instance_id_;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::uint32_t fps_ = 30;
    bool shutdown_ = false;
    bool new_stream_sent_ = false;
    ComPtr<IMFAttributes> source_attributes_;
    enum class FrameState { black, real_frames, writer_dead, format_mismatch };
    FrameState frame_state_ = FrameState::black;
    bool transport_open_failure_logged_ = false;
    std::uint32_t transport_retry_count_ = 0;
    std::unique_ptr<fyxcam::transport::IFrameTransportReader> transport_reader_;
    fyxcam::transport::FrameCopy frame_copy_;
    std::vector<std::uint8_t> cached_nv12_frame_;
    std::uint64_t cached_frame_index_ = 0;
    bool cached_frame_valid_ = false;
    std::uint32_t transient_read_failures_ = 0;
};

// ---------------------------------------------------------------------------
// FyxCamActivate: IMFActivate whose attribute store forwards into Frame
// Server activation. ActivateObject builds the media source from attributes.
// ---------------------------------------------------------------------------
class FyxCamActivate final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFActivate> {
public:
    FyxCamActivate() {
        // WRL Make does not reliably invoke RuntimeClassInitialize for this
        // class shape, so the attribute store is created eagerly here.
        dll_debug_log("FyxCamActivate constructor");
        MFCreateAttributes(&attributes_, 8);
        dll_debug_log(attributes_ != nullptr ? "attributes created" : "attributes creation FAILED");
    }

    IFACEMETHODIMP ActivateObject(REFIID iid, void** object) override {
        RETURN_HR_IF_NULL(E_POINTER, object);
        *object = nullptr;

        auto source = Microsoft::WRL::Make<FyxCamMediaSource>();
        RETURN_HR_IF(E_OUTOFMEMORY, source == nullptr);
        RETURN_IF_FAILED(source->Initialize(attributes_.Get()));
        media_source_ = source;
        return source.CopyTo(iid, object);
    }

    IFACEMETHODIMP ShutdownObject() override {
        if (media_source_ != nullptr) {
            media_source_->Shutdown();
        }
        return S_OK;
    }

    IFACEMETHODIMP DetachObject() override {
        media_source_.Reset();
        return S_OK;
    }

    // IMFAttributes: delegate everything to the inner attribute store.
    #define FYXCAM_DELEGATE0(method, rettype) \
        IFACEMETHODIMP method(rettype* out) override { return attributes_->method(out); }
    IFACEMETHODIMP GetItem(REFGUID key, PROPVARIANT* value) override { return attributes_->GetItem(key, value); }
    IFACEMETHODIMP GetItemType(REFGUID key, MF_ATTRIBUTE_TYPE* type) override { return attributes_->GetItemType(key, type); }
    IFACEMETHODIMP CompareItem(REFGUID key, REFPROPVARIANT value, BOOL* result) override { return attributes_->CompareItem(key, value, result); }
    IFACEMETHODIMP Compare(IMFAttributes* theirs, MF_ATTRIBUTES_MATCH_TYPE type, BOOL* result) override { return attributes_->Compare(theirs, type, result); }
    IFACEMETHODIMP GetUINT32(REFGUID key, UINT32* value) override { return attributes_->GetUINT32(key, value); }
    IFACEMETHODIMP GetUINT64(REFGUID key, UINT64* value) override { return attributes_->GetUINT64(key, value); }
    IFACEMETHODIMP GetDouble(REFGUID key, double* value) override { return attributes_->GetDouble(key, value); }
    IFACEMETHODIMP GetGUID(REFGUID key, GUID* value) override { return attributes_->GetGUID(key, value); }
    IFACEMETHODIMP GetStringLength(REFGUID key, UINT32* length) override { return attributes_->GetStringLength(key, length); }
    IFACEMETHODIMP GetString(REFGUID key, LPWSTR value, UINT32 size, UINT32* length) override { return attributes_->GetString(key, value, size, length); }
    IFACEMETHODIMP GetAllocatedString(REFGUID key, LPWSTR* value, UINT32* length) override { return attributes_->GetAllocatedString(key, value, length); }
    IFACEMETHODIMP GetBlobSize(REFGUID key, UINT32* size) override { return attributes_->GetBlobSize(key, size); }
    IFACEMETHODIMP GetBlob(REFGUID key, UINT8* buffer, UINT32 size, UINT32* written) override { return attributes_->GetBlob(key, buffer, size, written); }
    IFACEMETHODIMP GetAllocatedBlob(REFGUID key, UINT8** buffer, UINT32* size) override { return attributes_->GetAllocatedBlob(key, buffer, size); }
    IFACEMETHODIMP GetUnknown(REFGUID key, REFIID iid, LPVOID* out) override { return attributes_->GetUnknown(key, iid, out); }
    IFACEMETHODIMP SetItem(REFGUID key, REFPROPVARIANT value) override { return attributes_->SetItem(key, value); }
    IFACEMETHODIMP DeleteItem(REFGUID key) override { return attributes_->DeleteItem(key); }
    IFACEMETHODIMP DeleteAllItems() override { return attributes_->DeleteAllItems(); }
    IFACEMETHODIMP SetUINT32(REFGUID key, UINT32 value) override { return attributes_->SetUINT32(key, value); }
    IFACEMETHODIMP SetUINT64(REFGUID key, UINT64 value) override { return attributes_->SetUINT64(key, value); }
    IFACEMETHODIMP SetDouble(REFGUID key, double value) override { return attributes_->SetDouble(key, value); }
    IFACEMETHODIMP SetGUID(REFGUID key, REFGUID value) override { return attributes_->SetGUID(key, value); }
    IFACEMETHODIMP SetString(REFGUID key, LPCWSTR value) override {
        dll_debug_log(attributes_ != nullptr ? "SetString: attributes valid" : "SetString: attributes NULL");
        if (attributes_ == nullptr) {
            return E_UNEXPECTED;
        }
        return attributes_->SetString(key, value);
    }
    IFACEMETHODIMP SetBlob(REFGUID key, const UINT8* buffer, UINT32 size) override { return attributes_->SetBlob(key, buffer, size); }
    IFACEMETHODIMP SetUnknown(REFGUID key, IUnknown* unknown) override { return attributes_->SetUnknown(key, unknown); }
    IFACEMETHODIMP LockStore() override { return attributes_->LockStore(); }
    IFACEMETHODIMP UnlockStore() override { return attributes_->UnlockStore(); }
    IFACEMETHODIMP GetCount(UINT32* count) override { return attributes_->GetCount(count); }
    IFACEMETHODIMP GetItemByIndex(UINT32 index, GUID* key, PROPVARIANT* value) override { return attributes_->GetItemByIndex(index, key, value); }
    IFACEMETHODIMP CopyAllItems(IMFAttributes* destination) override { return attributes_->CopyAllItems(destination); }

private:
    ComPtr<IMFAttributes> attributes_;
    ComPtr<FyxCamMediaSource> media_source_;
};

class FyxCamActivateFactory final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IClassFactory> {
public:
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** object) override {
        RETURN_HR_IF_NULL(E_POINTER, object);
        *object = nullptr;
        RETURN_HR_IF(CLASS_E_NOAGGREGATION, outer != nullptr);
        dll_debug_log("factory CreateInstance");
        auto activate = Microsoft::WRL::Make<FyxCamActivate>();
        dll_debug_log(activate == nullptr ? "Make returned null" : "Make ok");
        RETURN_HR_IF(E_OUTOFMEMORY, activate == nullptr);
        return activate.CopyTo(iid, object);
    }

    IFACEMETHODIMP LockServer(BOOL lock) override {
        if (lock) {
            InterlockedIncrement(&module_lock_count_);
        } else {
            InterlockedDecrement(&module_lock_count_);
        }
        return S_OK;
    }

private:
    static long module_lock_count_;
};

long FyxCamActivateFactory::module_lock_count_ = 0;

} // namespace

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
    return reason == DLL_PROCESS_ATTACH || reason == DLL_PROCESS_DETACH ||
           reason == DLL_THREAD_ATTACH || reason == DLL_THREAD_DETACH;
}

extern "C" HRESULT WINAPI DllGetClassObjectImpl(REFCLSID clsid, REFIID iid, LPVOID* object) {
    if (object == nullptr) {
        return E_POINTER;
    }
    *object = nullptr;
    if (clsid != CLSID_FyxCamMediaSourceActivate) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    auto factory = Microsoft::WRL::Make<FyxCamActivateFactory>();
    if (factory == nullptr) {
        return E_OUTOFMEMORY;
    }
    return factory.CopyTo(iid, object);
}

// The .def file forwards the standard export names here.
HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID iid, LPVOID* object) {
    return DllGetClassObjectImpl(clsid, iid, object);
}

HRESULT __stdcall DllCanUnloadNow() {
    // Frame Server probes and recreates objects frequently; keeping the DLL
    // loaded avoids unload races with in-flight activation.
    return S_FALSE;
}

namespace {

const wchar_t* kClsidKeyPath = L"SOFTWARE\\Classes\\CLSID\\{5F1A8C42-9D3E-4B7A-A2E1-6C8D4F5B9A30}";
const wchar_t* kInprocKeyPath = L"SOFTWARE\\Classes\\CLSID\\{5F1A8C42-9D3E-4B7A-A2E1-6C8D4F5B9A30}\\InProcServer32";

HRESULT write_registry_string(HKEY key, const wchar_t* value_name, const wchar_t* data) {
    const LONG result = RegSetKeyValueW(
        key,
        nullptr,
        value_name,
        REG_SZ,
        data,
        static_cast<DWORD>((std::wcslen(data) + 1) * sizeof(wchar_t)));
    return HRESULT_FROM_WIN32(result);
}

} // namespace

// Machine-wide COM registration. Frame Server (Local Service) can only load
// virtual camera media sources registered under HKLM, so this requires the
// caller to be elevated; FyxCams.Install performs the one-time install.
HRESULT __stdcall DllRegisterServer() {
    wchar_t module_path[MAX_PATH * 2]{};
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&DllRegisterServer),
            &self)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    const DWORD length = GetModuleFileNameW(self, module_path, static_cast<DWORD>(std::size(module_path)));
    if (length == 0 || length >= std::size(module_path)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }

    HKEY clsid_key = nullptr;
    LONG result = RegCreateKeyExW(HKEY_LOCAL_MACHINE, kClsidKeyPath, 0, nullptr, 0, KEY_WRITE, nullptr, &clsid_key, nullptr);
    if (result != ERROR_SUCCESS) {
        return HRESULT_FROM_WIN32(result);
    }
    HRESULT hr = write_registry_string(clsid_key, nullptr, L"FyxCam Virtual Camera Media Source");
    RegCloseKey(clsid_key);
    if (FAILED(hr)) {
        return hr;
    }

    HKEY inproc_key = nullptr;
    result = RegCreateKeyExW(HKEY_LOCAL_MACHINE, kInprocKeyPath, 0, nullptr, 0, KEY_WRITE, nullptr, &inproc_key, nullptr);
    if (result != ERROR_SUCCESS) {
        return HRESULT_FROM_WIN32(result);
    }
    hr = write_registry_string(inproc_key, nullptr, module_path);
    if (SUCCEEDED(hr)) {
        hr = write_registry_string(inproc_key, L"ThreadingModel", L"Both");
    }
    RegCloseKey(inproc_key);
    return hr;
}

HRESULT __stdcall DllUnregisterServer() {
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, kInprocKeyPath);
    const LONG result = RegDeleteKeyW(HKEY_LOCAL_MACHINE, kClsidKeyPath);
    return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(result);
}
