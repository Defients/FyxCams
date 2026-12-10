// FyxCam.MFSource.dll - Media Foundation virtual camera media source.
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
#include "fyxcam/transport/frame_transport.hpp"

#include <atomic>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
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

// Converts one BGRA32 frame to NV12 (BT.601 studio swing) in place-ish. The
// NV12 layout is a full-width Y plane followed by the interleaved UV plane.
void convert_bgra_to_nv12(
    const std::uint8_t* bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t stride,
    std::uint8_t* nv12) {
    std::uint8_t* y_plane = nv12;
    std::uint8_t* uv_plane = nv12 + static_cast<std::size_t>(width) * height;

    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint8_t* row = bgra + static_cast<std::size_t>(y) * stride;
        std::uint8_t* y_row = y_plane + static_cast<std::size_t>(y) * width;
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint32_t b = row[x * 4 + 0];
            const std::uint32_t g = row[x * 4 + 1];
            const std::uint32_t r = row[x * 4 + 2];
            y_row[x] = static_cast<std::uint8_t>(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
        }
    }

    for (std::uint32_t y = 0; y < height; y += 2) {
        std::uint8_t* uv_row = uv_plane + static_cast<std::size_t>(y / 2) * width;
        for (std::uint32_t x = 0; x < width; x += 2) {
            // Average the 2x2 block (clamped at edges for odd dimensions).
            std::uint32_t b_sum = 0;
            std::uint32_t g_sum = 0;
            std::uint32_t r_sum = 0;
            std::uint32_t count = 0;
            for (std::uint32_t dy = 0; dy < 2; ++dy) {
                const std::uint32_t sy = y + dy;
                if (sy >= height) {
                    continue;
                }
                const std::uint8_t* row = bgra + static_cast<std::size_t>(sy) * stride;
                for (std::uint32_t dx = 0; dx < 2; ++dx) {
                    const std::uint32_t sx = x + dx;
                    if (sx >= width) {
                        continue;
                    }
                    b_sum += row[sx * 4 + 0];
                    g_sum += row[sx * 4 + 1];
                    r_sum += row[sx * 4 + 2];
                    ++count;
                }
            }
            if (count == 0) {
                count = 1;
            }
            const std::uint32_t b = b_sum / count;
            const std::uint32_t g = g_sum / count;
            const std::uint32_t r = r_sum / count;
            uv_row[x] = static_cast<std::uint8_t>(((-38 * static_cast<int>(r) - 74 * static_cast<int>(g) + 112 * static_cast<int>(b) + 128) >> 8) + 128);
            uv_row[x + 1] = static_cast<std::uint8_t>(((112 * static_cast<int>(r) - 94 * static_cast<int>(g) - 18 * static_cast<int>(b) + 128) >> 8) + 128);
        }
    }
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

        RETURN_IF_FAILED(MFCreateEventQueue(&event_queue_));
        parent_ = parent;
        return S_OK;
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
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaSource> {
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

        RETURN_IF_FAILED(MFCreateEventQueue(&event_queue_));

        stream_ = Microsoft::WRL::Make<FyxCamMediaStream>();
        RETURN_HR_IF(E_OUTOFMEMORY, stream_ == nullptr);
        RETURN_IF_FAILED(stream_->Initialize(this, width_, height_, fps_));
        stream_->SetFrameFillCallback([this](std::uint8_t* out, std::uint32_t bytes) { return fill_nv12_frame(out, bytes); });
        return S_OK;
    }

    HRESULT fill_nv12_frame(std::uint8_t* output, std::uint32_t output_bytes) {
        // Lazy-open the transport. The capture writer may start after the
        // camera; black frames are produced until real frames arrive.
        if (!transport_reader_) {
            open_transport();
        }

        const std::size_t y_bytes = static_cast<std::size_t>(width_) * height_;
        bool have_frame = false;
        if (transport_reader_) {
            if (SUCCEEDED(transport_reader_->read_latest(frame_copy_)) &&
                frame_copy_.width == width_ && frame_copy_.height == height_ &&
                frame_copy_.pixel_format == fyxcam::PixelFormat::bgra32 &&
                frame_copy_.payload.size() >= static_cast<std::size_t>(width_) * height_ * 4u) {
                have_frame = true;
            }
        }

        if (!have_frame) {
            // Neutral black in NV12: Y=16, U=V=128.
            std::memset(output, 16, y_bytes);
            std::memset(output + y_bytes, 128, y_bytes / 2);
            return S_OK;
        }

        convert_bgra_to_nv12(
            frame_copy_.payload.data(),
            width_,
            height_,
            frame_copy_.stride_bytes,
            output);
        return output_bytes >= y_bytes + y_bytes / 2 ? S_OK : E_UNEXPECTED;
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

        PROPVARIANT empty;
        PropVariantInit(&empty);
        if (!new_stream_sent_) {
            new_stream_sent_ = true;
            RETURN_IF_FAILED(event_queue_->QueueEventParamUnk(MENewStream, GUID_NULL, S_OK, stream_.Get()));
        }
        RETURN_IF_FAILED(event_queue_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &empty));
        RETURN_IF_FAILED(stream_->QueueEvent(MEStreamStarted, GUID_NULL, S_OK, &empty));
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
    std::unique_ptr<fyxcam::transport::IFrameTransportReader> transport_reader_;
    fyxcam::transport::FrameCopy frame_copy_;
};

// ---------------------------------------------------------------------------
// FyxCamActivate: IMFActivate whose attribute store forwards into Frame
// Server activation. ActivateObject builds the media source from attributes.
// ---------------------------------------------------------------------------
class FyxCamActivate final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFActivate> {
public:
    HRESULT RuntimeClassInitialize() {
        return MFCreateAttributes(&attributes_, 8);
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
    IFACEMETHODIMP SetString(REFGUID key, LPCWSTR value) override { return attributes_->SetString(key, value); }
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
        auto activate = Microsoft::WRL::Make<FyxCamActivate>();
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
// caller to be elevated; FyxCam.Install performs the one-time install.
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
