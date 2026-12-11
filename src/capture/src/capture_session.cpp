#include "fyxcam/capture/capture_session.hpp"

#include "fyxcam/common/logging.hpp"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <dispatcherqueue.h>
#include <dxgi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.System.h>

namespace fyxcam::capture {
namespace {

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd3d = winrt::Windows::Graphics::DirectX::Direct3D11;
namespace wgdx = winrt::Windows::Graphics::DirectX;

std::wstring narrow_to_wide(std::string_view value) {
    if (value.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring output(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), output.data(), length);
    return output;
}

std::wstring winrt_error_message(const winrt::hresult_error& error, std::wstring_view context) {
    std::wstring message(context);
    message += L": ";
    message += error.message().c_str();
    return message;
}

std::wstring winrt_error_message(const winrt::hresult_error& error) {
    return winrt_error_message(error, L"Windows.Graphics.Capture error");
}

// Creates a DispatcherQueue bound to the calling thread. The queue is required
// because GraphicsCaptureItem.Closed and other WGC events are only raised when
// the thread that created the item pumps messages through a dispatcher.
winrt::Windows::System::DispatcherQueueController create_dispatcher_queue_controller() {
    DispatcherQueueOptions options{};
    options.dwSize = sizeof(options);
    options.threadType = DQTYPE_THREAD_CURRENT;
    options.apartmentType = DQTAT_COM_NONE;

    winrt::Windows::System::DispatcherQueueController controller{nullptr};
    winrt::check_hresult(CreateDispatcherQueueController(
        options,
        reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(winrt::put_abi(controller))));
    return controller;
}

struct MonitorEnumerationContext {
    std::vector<HMONITOR> monitors;
};

BOOL CALLBACK monitor_enum_proc(HMONITOR monitor, HDC, LPRECT, LPARAM param) {
    auto* context = reinterpret_cast<MonitorEnumerationContext*>(param);
    context->monitors.push_back(monitor);
    return TRUE;
}

HMONITOR resolve_monitor(const MonitorSourceConfig& config, std::wstring& error_message) {
    MonitorEnumerationContext context;
    if (!EnumDisplayMonitors(nullptr, nullptr, monitor_enum_proc, reinterpret_cast<LPARAM>(&context)) ||
        context.monitors.empty()) {
        error_message = L"FyxCam could not enumerate any display monitors";
        return nullptr;
    }

    if (!config.device_name.empty()) {
        for (HMONITOR monitor : context.monitors) {
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) && config.device_name == info.szDevice) {
                return monitor;
            }
        }
        error_message = L"FyxCam could not find monitor '" + config.device_name + L"'";
        return nullptr;
    }

    if (config.index >= context.monitors.size()) {
        error_message = L"FyxCam monitor index " + std::to_wstring(config.index) +
                        L" is out of range; " + std::to_wstring(context.monitors.size()) + L" monitor(s) present";
        return nullptr;
    }
    return context.monitors[config.index];
}

struct WindowSearchContext {
    std::wstring title_hint;
    std::wstring process_name;
    HWND result = nullptr;
};

BOOL CALLBACK window_enum_proc(HWND hwnd, LPARAM param) {
    auto* context = reinterpret_cast<WindowSearchContext*>(param);
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }

    wchar_t title[512]{};
    const int title_length = GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)));
    if (title_length <= 0) {
        return TRUE;
    }

    const std::wstring title_string(title, static_cast<std::size_t>(title_length));
    if (!context->title_hint.empty()) {
        std::wstring haystack = title_string;
        std::wstring needle = context->title_hint;
        for (auto& ch : haystack) { ch = static_cast<wchar_t>(towlower(ch)); }
        for (auto& ch : needle) { ch = static_cast<wchar_t>(towlower(ch)); }
        if (haystack.find(needle) == std::wstring::npos) {
            return TRUE;
        }
    }

    context->result = hwnd;
    return FALSE;
}

HWND resolve_window(const WindowSourceConfig& config, std::wstring& error_message) {
    if (config.hwnd != 0) {
        const HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(config.hwnd));
        if (IsWindow(hwnd)) {
            return hwnd;
        }
        // Window handles are useful for exact same-session selection but are
        // not durable identifiers. If a saved handle is stale, fall back to
        // the title hint instead of making the configuration unusable.
        if (config.title_hint.empty()) {
            error_message = L"FyxCam capture window no longer exists";
            return nullptr;
        }
    }

    if (!config.title_hint.empty()) {
        WindowSearchContext context;
        context.title_hint = config.title_hint;
        context.process_name = config.process_name;
        EnumWindows(window_enum_proc, reinterpret_cast<LPARAM>(&context));
        if (context.result == nullptr) {
            error_message = L"FyxCam could not find a visible window matching '" + config.title_hint + L"'";
            return nullptr;
        }
        return context.result;
    }

    error_message = L"FyxCam window capture requires a window handle or title hint";
    return nullptr;
}

class WgcCaptureSession final : public ICaptureSession {
public:
    WgcCaptureSession(InstanceConfig config, transport::IFrameTransportWriter& frame_writer)
        : config_(std::move(config)), writer_(frame_writer) {}

    WgcCaptureSession(const WgcCaptureSession&) = delete;
    WgcCaptureSession& operator=(const WgcCaptureSession&) = delete;

    ~WgcCaptureSession() override {
        stop();
    }

    HRESULT start() override {
        if (state_.load() == CaptureState::running || capture_thread_.joinable()) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
        }

        stop_requested_.store(false);
        init_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (init_event_ == nullptr) {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        init_result_ = E_UNEXPECTED;
        init_error_.clear();
        state_.store(CaptureState::starting);
        capture_thread_ = std::thread([this] { run_capture_thread(); });

        const DWORD wait_result = WaitForSingleObject(init_event_, 30000);
        // The event handle stays open until stop() joins the capture thread;
        // the thread may still call SetEvent on it after a timeout.
        if (wait_result != WAIT_OBJECT_0) {
            stop();
            set_error(L"FyxCam capture initialization timed out");
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        if (FAILED(init_result_)) {
            stop();
            state_.store(CaptureState::failed);
            return init_result_;
        }
        return S_OK;
    }

    HRESULT stop() override {
        stop_requested_.store(true);
        const DWORD thread_id = thread_id_.load();
        if (thread_id != 0) {
            PostThreadMessageW(thread_id, WM_QUIT, 0, 0);
        }
        if (capture_thread_.joinable()) {
            capture_thread_.join();
        }
        if (init_event_ != nullptr) {
            CloseHandle(init_event_);
            init_event_ = nullptr;
        }
        if (state_.load() == CaptureState::running) {
            state_.store(CaptureState::stopped);
        }
        return S_OK;
    }

    CaptureState state() const override {
        return state_.load();
    }

    std::uint64_t frames_written() const override {
        return frames_written_.load();
    }

    std::wstring last_error() const override {
        std::lock_guard lock(error_mutex_);
        return last_error_;
    }

private:
    void set_error(const std::wstring& message) {
        std::lock_guard lock(error_mutex_);
        last_error_ = message;
        if (!message.empty()) {
            process_logger().error(message);
        }
    }

    void run_capture_thread() {
        thread_id_.store(GetCurrentThreadId());
        HRESULT hr = S_OK;
        std::wstring error;

        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (const winrt::hresult_error& init_error) {
            set_error(winrt_error_message(init_error, L"Unable to initialize COM for FyxCam capture"));
            finish_initialization(E_FAIL);
            return;
        }

        try {
            hr = run_capture_loop(error);
        } catch (const winrt::hresult_error& capture_error) {
            error = winrt_error_message(capture_error);
            hr = capture_error.code();
        } catch (const std::exception& capture_error) {
            error = narrow_to_wide(capture_error.what());
            if (error.empty()) {
                error = L"Unknown capture exception";
            }
            hr = E_FAIL;
        }

        if (FAILED(hr) && state_.load() != CaptureState::source_lost) {
            set_error(error);
            state_.store(CaptureState::failed);
        }
        if (state_.load() == CaptureState::running) {
            state_.store(CaptureState::stopped);
        }
        writer_.set_state(
            state_.load() == CaptureState::failed ? transport::TransportState::error
                                                  : transport::TransportState::stopped);
        process_logger().info(L"FyxCam capture thread finalizing COM");
        winrt::uninit_apartment();
        process_logger().info(L"FyxCam capture thread exiting");
        thread_id_.store(0);
    }

    void finish_initialization(HRESULT result) {
        init_result_ = result;
        if (init_event_ != nullptr) {
            SetEvent(init_event_);
        }
    }

    HRESULT run_capture_loop(std::wstring& error_message) {
        auto dispatcher_controller = create_dispatcher_queue_controller();

        // D3D11 device. BGRA support is required by WGC frame pools.
        winrt::com_ptr<ID3D11Device> d3d_device;
        winrt::com_ptr<ID3D11DeviceContext> d3d_context;
        const D3D_FEATURE_LEVEL feature_levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
        };
        HRESULT hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            feature_levels,
            static_cast<UINT>(std::size(feature_levels)),
            D3D11_SDK_VERSION,
            d3d_device.put(),
            nullptr,
            d3d_context.put());
        if (FAILED(hr)) {
            // Some remote/virtualized environments lack a hardware device.
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                feature_levels,
                static_cast<UINT>(std::size(feature_levels)),
                D3D11_SDK_VERSION,
                d3d_device.put(),
                nullptr,
                d3d_context.put());
        }
        if (FAILED(hr)) {
            error_message = L"FyxCam could not create a Direct3D 11 device";
            finish_initialization(hr);
            return hr;
        }

        const winrt::com_ptr<IDXGIDevice> dxgi_device = d3d_device.as<IDXGIDevice>();
        winrt::com_ptr<IInspectable> inspectable;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.get(), inspectable.put());
        if (FAILED(hr)) {
            error_message = L"FyxCam could not create the WinRT Direct3D device wrapper";
            finish_initialization(hr);
            return hr;
        }
        const wgd3d::IDirect3DDevice winrt_device = inspectable.as<wgd3d::IDirect3DDevice>();

        // Resolve the capture source.
        wgc::GraphicsCaptureItem item{nullptr};
        const auto interop_factory =
            winrt::get_activation_factory<wgc::GraphicsCaptureItem>().as<IGraphicsCaptureItemInterop>();
        if (config_.source.type == CaptureSourceType::monitor) {
            const HMONITOR monitor = resolve_monitor(config_.source.monitor, error_message);
            if (monitor == nullptr) {
                finish_initialization(E_INVALIDARG);
                return E_INVALIDARG;
            }
            hr = interop_factory->CreateForMonitor(
                monitor,
                winrt::guid_of<wgc::GraphicsCaptureItem>(),
                winrt::put_abi(item));
        } else {
            const HWND hwnd = resolve_window(config_.source.window, error_message);
            if (hwnd == nullptr) {
                finish_initialization(E_INVALIDARG);
                return E_INVALIDARG;
            }
            hr = interop_factory->CreateForWindow(
                hwnd,
                winrt::guid_of<wgc::GraphicsCaptureItem>(),
                winrt::put_abi(item));
        }
        if (FAILED(hr) || item == nullptr) {
            error_message = L"FyxCam could not create the capture item; "
                            L"Windows.Graphics.Capture requires Windows 10 version 1903 or newer";
            finish_initialization(FAILED(hr) ? hr : E_FAIL);
            return FAILED(hr) ? hr : E_FAIL;
        }

        // The frame pool is sized to the SOURCE content size: WGC clips
        // frames to the pool rather than scaling them, so a smaller pool
        // would capture only the top-left portion. Scaling to the output
        // resolution happens in software after readback (bilinear).
        const auto native_size = item.Size();
        const winrt::Windows::Graphics::SizeInt32 output_size{
            native_size.Width,
            native_size.Height};

        auto frame_pool = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrt_device,
            wgdx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2,
            output_size);

        // Staging texture for CPU readback. Capture textures are GPU-only, so
        // pixels must round-trip through a staging resource.
        winrt::com_ptr<ID3D11Texture2D> staging_texture;
        D3D11_TEXTURE2D_DESC staging_desc{};
        staging_desc.Width = static_cast<UINT>(native_size.Width);
        staging_desc.Height = static_cast<UINT>(native_size.Height);
        staging_desc.MipLevels = 1;
        staging_desc.ArraySize = 1;
        staging_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        staging_desc.SampleDesc.Count = 1;
        staging_desc.Usage = D3D11_USAGE_STAGING;
        staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = d3d_device->CreateTexture2D(&staging_desc, nullptr, staging_texture.put());
        if (FAILED(hr)) {
            error_message = L"FyxCam could not create the capture staging texture";
            finish_initialization(hr);
            return hr;
        }

        const std::size_t row_bytes = static_cast<std::size_t>(native_size.Width) * 4u;
        std::vector<std::uint8_t> copy_buffer(row_bytes * static_cast<std::size_t>(native_size.Height));
        const std::size_t out_row_bytes = static_cast<std::size_t>(config_.output.width) * 4u;
        std::vector<std::uint8_t> scaled_buffer(out_row_bytes * config_.output.height);

        LARGE_INTEGER qpc_frequency{};
        QueryPerformanceFrequency(&qpc_frequency);
        const std::uint32_t target_fps = (std::max)(1u, config_.output.fps);
        const double frame_interval_seconds = 1.0 / static_cast<double>(target_fps);

        // Shared mutable state used by the frame-arrived callback. The callback
        // runs on free-threaded frame-pool worker threads while the objects it
        // uses are owned by the capture thread, so both concurrent processing
        // and teardown entry/exit must be synchronized explicitly.
        struct CallbackState {
            LARGE_INTEGER last_write_qpc{};
            bool have_last_write = false;
            // CreateFreeThreaded does not serialize frame-arrived callbacks.
            // The D3D immediate context, staging texture, and CPU scale
            // buffers below are all single-threaded resources, so the whole
            // frame-processing section must be serialized explicitly.
            std::mutex processing_mutex;

            // Free-threaded event revocation does not wait for callbacks that
            // are already running (or that were dispatched concurrently).
            // Track entry/exit explicitly so teardown cannot destroy the D3D
            // context, staging texture, or scale buffers underneath one.
            std::mutex lifecycle_mutex;
            std::condition_variable callbacks_idle;
            bool accepting_callbacks = true;
            std::size_t active_callbacks = 0;
        };
        struct CallbackActivityGuard {
            explicit CallbackActivityGuard(const std::shared_ptr<CallbackState>& state) : state(state) {
                std::lock_guard lock(state->lifecycle_mutex);
                if (state->accepting_callbacks) {
                    ++state->active_callbacks;
                    active = true;
                }
            }
            ~CallbackActivityGuard() {
                if (!active) {
                    return;
                }
                std::lock_guard lock(state->lifecycle_mutex);
                if (--state->active_callbacks == 0) {
                    state->callbacks_idle.notify_all();
                }
            }
            std::shared_ptr<CallbackState> state;
            bool active = false;
        };
        auto callback_state = std::make_shared<CallbackState>();

        auto session = frame_pool.CreateCaptureSession(item);

        // Optional session properties. They require newer Windows versions, so
        // failures are logged rather than fatal.
        try {
            session.IsCursorCaptureEnabled(config_.capture.cursor);
        } catch (const winrt::hresult_error&) {
            process_logger().warning(L"IsCursorCaptureEnabled is not supported on this Windows version");
        }
        try {
            session.IsBorderRequired(false);
        } catch (const winrt::hresult_error&) {
            process_logger().warning(L"IsBorderRequired is not supported on this Windows version");
        }

        std::atomic<bool> closed_received{false};
        auto closed_revoker = item.Closed(winrt::auto_revoke, [&closed_received, this](auto&&, auto&&) {
            closed_received.store(true);
            const DWORD thread_id = thread_id_.load();
            if (thread_id != 0) {
                PostThreadMessageW(thread_id, WM_QUIT, 0, 0);
            }
        });

        auto arrived_revoker = frame_pool.FrameArrived(winrt::auto_revoke, [&, callback_state](auto&& pool, auto&&) {
            const CallbackActivityGuard callback_activity(callback_state);
            if (!callback_activity.active) {
                return;
            }
            // Drain every queued frame and process only the newest one. This
            // keeps latency low when delivery outpaces the target frame rate.
            wgc::Direct3D11CaptureFrame frame{nullptr};
            while (true) {
                wgc::Direct3D11CaptureFrame next{nullptr};
                try {
                    next = pool.TryGetNextFrame();
                } catch (const winrt::hresult_error&) {
                    return;
                }
                if (next == nullptr) {
                    break;
                }
                frame = next;
            }
            if (frame == nullptr || stop_requested_.load()) {
                return;
            }

            std::lock_guard processing_lock(callback_state->processing_mutex);
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const double elapsed = callback_state->have_last_write
                ? static_cast<double>(now.QuadPart - callback_state->last_write_qpc.QuadPart) /
                      static_cast<double>(qpc_frequency.QuadPart)
                : frame_interval_seconds;
            if (elapsed < frame_interval_seconds * 0.9) {
                return; // decimate: too early for the target frame rate
            }

            winrt::com_ptr<ID3D11Texture2D> frame_texture;
            try {
                const auto access = frame.Surface().as<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                winrt::check_hresult(access->GetInterface(
                    winrt::guid_of<ID3D11Texture2D>(),
                    frame_texture.put_void()));
            } catch (const winrt::hresult_error&) {
                return;
            }

            D3D11_TEXTURE2D_DESC frame_desc{};
            frame_texture->GetDesc(&frame_desc);
            if (frame_desc.Width != staging_desc.Width || frame_desc.Height != staging_desc.Height) {
                return; // pool resize in flight; wait for a correctly sized frame
            }

            d3d_context->CopyResource(staging_texture.get(), frame_texture.get());

            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(d3d_context->Map(staging_texture.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                return;
            }

            const auto* source = static_cast<const std::uint8_t*>(mapped.pData);
            for (std::uint32_t row = 0; row < staging_desc.Height; ++row) {
                std::memcpy(
                    copy_buffer.data() + static_cast<std::size_t>(row) * row_bytes,
                    source + static_cast<std::size_t>(row) * mapped.RowPitch,
                    row_bytes);
            }
            d3d_context->Unmap(staging_texture.get(), 0);

            // Bilinear scale native -> configured output size. Integer math
            // with 8-bit fractional precision; fast enough at preview sizes
            // and correct at camera output sizes.
            const std::uint32_t sw = staging_desc.Width;
            const std::uint32_t sh = staging_desc.Height;
            const std::uint32_t dw = config_.output.width;
            const std::uint32_t dh = config_.output.height;
            for (std::uint32_t y = 0; y < dh; ++y) {
                const std::uint32_t sy = (std::min)((y * sh) / dh, sh - 1);
                const std::uint32_t fy = ((y * sh) % dh) * 256 / dh;
                const std::uint32_t sy2 = (std::min)(sy + 1, sh - 1);
                const std::uint8_t* row_a = copy_buffer.data() + static_cast<std::size_t>(sy) * row_bytes;
                const std::uint8_t* row_b = copy_buffer.data() + static_cast<std::size_t>(sy2) * row_bytes;
                std::uint8_t* out_row = scaled_buffer.data() + static_cast<std::size_t>(y) * out_row_bytes;
                for (std::uint32_t x = 0; x < dw; ++x) {
                    const std::uint32_t sx = (std::min)((x * sw) / dw, sw - 1);
                    const std::uint32_t fx = ((x * sw) % dw) * 256 / dw;
                    const std::uint32_t sx2 = (std::min)(sx + 1, sw - 1);
                    const std::uint8_t* p00 = row_a + sx * 4;
                    const std::uint8_t* p10 = row_a + sx2 * 4;
                    const std::uint8_t* p01 = row_b + sx * 4;
                    const std::uint8_t* p11 = row_b + sx2 * 4;
                    std::uint8_t* dst = out_row + x * 4;
                    for (int c = 0; c < 4; ++c) {
                        const std::uint32_t top = p00[c] * (256 - fx) + p10[c] * fx;
                        const std::uint32_t bot = p01[c] * (256 - fx) + p11[c] * fx;
                        dst[c] = static_cast<std::uint8_t>((top * (256 - fy) + bot * fy) >> 16);
                    }
                }
            }

            transport::FrameView view;
            view.payload = scaled_buffer.data();
            view.payload_bytes = scaled_buffer.size();
            view.width = config_.output.width;
            view.height = config_.output.height;
            view.stride_bytes = config_.output.width * 4u;
            view.pixel_format = PixelFormat::bgra32;
            view.frame_timestamp_100ns = now.QuadPart;
            try {
                view.source_timestamp_100ns = frame.SystemRelativeTime().count();
            } catch (const winrt::hresult_error&) {
                view.source_timestamp_100ns = 0;
            }

            if (SUCCEEDED(writer_.write_frame(view))) {
                callback_state->last_write_qpc = now;
                callback_state->have_last_write = true;
                frames_written_.fetch_add(1);
            }
        });

        session.StartCapture();
        writer_.set_state(transport::TransportState::live);
        state_.store(CaptureState::running);
        process_logger().info(L"FyxCam capture session started");
        finish_initialization(S_OK);

        // Message pump. Required for GraphicsCaptureItem.Closed delivery.
        MSG message{};
        while (!stop_requested_.load()) {
            const BOOL result = GetMessageW(&message, nullptr, 0, 0);
            if (result == 0 || result == -1) {
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (closed_received.load()) {
            state_.store(CaptureState::source_lost);
            process_logger().warning(L"FyxCam capture source was closed or disconnected");
        }

        process_logger().info(L"FyxCam capture session stopping");

        // Teardown order matters for Windows.Graphics.Capture: stop producing
        // frames first, revoke event handlers while the objects they are
        // attached to are still open (revoking after Close() fast-fails inside
        // the runtime), and only then close the frame pool.
        try {
            session.Close();
        } catch (const winrt::hresult_error&) {
        }
        process_logger().info(L"FyxCam capture session closed");
        try {
            arrived_revoker.revoke();
            closed_revoker.revoke();
        } catch (const winrt::hresult_error&) {
        }
        process_logger().info(L"FyxCam capture handlers revoked");
        {
            std::unique_lock lifecycle_lock(callback_state->lifecycle_mutex);
            callback_state->accepting_callbacks = false;
            callback_state->callbacks_idle.wait(lifecycle_lock, [&] {
                return callback_state->active_callbacks == 0;
            });
        }
        try {
            frame_pool.Close();
        } catch (const winrt::hresult_error&) {
        }
        process_logger().info(L"FyxCam capture frame pool closed");
        session = nullptr;
        frame_pool = nullptr;
        item = nullptr;
        process_logger().info(L"FyxCam capture objects released");
        return S_OK;
    }

    InstanceConfig config_;
    transport::IFrameTransportWriter& writer_;
    std::atomic<CaptureState> state_{CaptureState::stopped};
    std::atomic<bool> stop_requested_{false};
    std::atomic<DWORD> thread_id_{0};
    std::atomic<std::uint64_t> frames_written_{0};
    std::thread capture_thread_;
    HANDLE init_event_ = nullptr;
    HRESULT init_result_ = E_UNEXPECTED;
    std::wstring init_error_;
    mutable std::mutex error_mutex_;
    std::wstring last_error_;
};

} // namespace

std::unique_ptr<ICaptureSession> create_capture_session(
    const InstanceConfig& config,
    transport::IFrameTransportWriter& frame_writer,
    std::wstring& error_message) {
    error_message.clear();
    if (config.output.width == 0 || config.output.height == 0 || config.output.width > 8192 ||
        config.output.height > 8192) {
        error_message = L"FyxCam capture output dimensions are invalid";
        return nullptr;
    }
    if (config.source.type == CaptureSourceType::webcam) {
        return create_webcam_session(config, frame_writer);
    }
    return std::make_unique<WgcCaptureSession>(config, frame_writer);
}

} // namespace fyxcam::capture
