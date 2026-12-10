// FyxCam Controller — minimal tray + window UI for multi-instance management.
//
// Responsibilities:
//  - enumerate instances from %LOCALAPPDATA%\FyxCam\instances\<id>\config.json
//  - edit per-instance source/resolution/fps/device-name and persist to JSON
//  - start/stop capture processes (FyxCam.Capture.exe --instance <id> --camera)
//  - stop is graceful: the capture process watches a named event and shuts
//    down capture + removes the virtual camera itself
//  - tray icon: close-to-tray, context menu with open/start/stop/exit
//
// Deliberate v1 scope cuts: no instance deletion UI, no reattach to capture
// processes started by a previous controller run, classic Win32 controls
// without a visual-styles manifest.

#include "fyxcam/common/config.hpp"
#include "fyxcam/common/instance.hpp"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/paths.hpp"
#include "fyxcam/transport/frame_transport.hpp"
#include "fyxcam/capture/capture_session.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <mutex>
#include <cstring>
#include <vector>

#include <windows.h>
#include <shellapi.h>

namespace {

// ---------------------------------------------------------------------------
// Control IDs and layout
// ---------------------------------------------------------------------------
constexpr int IDC_INSTANCE_LIST = 100;
constexpr int IDC_NEW_INSTANCE = 101;
constexpr int IDC_NEW_INSTANCE_MENU = 112;
constexpr int IDC_PREVIEW_TOGGLE = 113;
constexpr int IDC_PREVIEW_SURFACE = 114;
constexpr UINT_PTR PREVIEW_TIMER_ID = 2;
constexpr UINT PREVIEW_TIMER_MS = 200;
constexpr int IDC_SOURCE_TYPE = 102;
constexpr int IDC_SOURCE_PARAM_LABEL = 103;
constexpr int IDC_SOURCE_PARAM = 104;
constexpr int IDC_WIDTH = 105;
constexpr int IDC_HEIGHT = 106;
constexpr int IDC_FPS = 107;
constexpr int IDC_DEVICE_NAME = 108;
constexpr int IDC_SAVE = 109;
constexpr int IDC_START_STOP = 110;
constexpr int IDC_STATUS = 111;

constexpr int IDM_TRAY_OPEN = 200;
constexpr int IDM_TRAY_START = 201;
constexpr int IDM_TRAY_STOP = 202;
constexpr int IDM_TRAY_EXIT = 203;
constexpr int IDM_DELETE_INSTANCE = 204;

constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT_PTR POLL_TIMER_ID = 1;
constexpr UINT POLL_TIMER_MS = 1000;

constexpr int WINDOW_WIDTH = 470;
constexpr int WINDOW_HEIGHT = 500;
constexpr wchar_t kWindowClassName[] = L"FyxCamControllerWindow";
constexpr wchar_t kWindowTitle[] = L"FyxCam";

// ---------------------------------------------------------------------------
// Per-instance process tracking
// ---------------------------------------------------------------------------
struct TrackedProcess {
    HANDLE process_handle = nullptr;
    DWORD process_id = 0;
    bool exited = false;
    DWORD exit_code = 0;
};

struct ControllerState {
    HWND hwnd = nullptr;
    HWND instance_list = nullptr;
    HWND source_type = nullptr;
    HWND source_param_label = nullptr;
    HWND source_param = nullptr;
    HWND width_edit = nullptr;
    HWND height_edit = nullptr;
    HWND fps_edit = nullptr;
    HWND device_name_edit = nullptr;
    HWND save_button = nullptr;
    HWND start_stop_button = nullptr;
    HWND status_text = nullptr;
    HFONT font = nullptr;
    NOTIFYICONDATAW tray = {};
    bool tray_added = false;
    std::vector<std::wstring> instances;
    std::wstring selected_instance;
    std::map<std::wstring, TrackedProcess> processes;
    bool exiting = false;
    std::unique_ptr<fyxcam::capture::ICaptureSession> preview_session;
    HWND preview_surface = nullptr;
    HWND preview_toggle = nullptr;
    bool preview_active = false;
    std::wstring preview_error;
};

ControllerState g_state;

// Defined further below; needed by earlier functions.
void stop_preview();
void start_preview();
void populate_source_param_combo();

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
std::filesystem::path instances_root() {
    return fyxcam::resolve_app_paths(L"default").instance_root.parent_path();
}

std::vector<std::wstring> scan_instances() {
    std::vector<std::wstring> result;
    const std::filesystem::path root = instances_root();
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) {
        return result;
    }
    for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
        if (!entry.is_directory()) {
            continue;
        }
        if (std::filesystem::exists(entry.path() / L"config.json")) {
            result.push_back(entry.path().filename().wstring());
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

std::wstring stop_event_name(const std::wstring& instance_id) {
    return L"Local\\FyxCam.Capture.Stop." + instance_id;
}

std::filesystem::path capture_exe_path() {
    wchar_t module_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    return std::filesystem::path(module_path).parent_path() / L"FyxCam.Capture.exe";
}

void set_control_font(HWND control) {
    SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(g_state.font), TRUE);
}

std::wstring get_window_text_string(HWND control) {
    const int length = GetWindowTextLengthW(control);
    std::wstring text(length + 1, L'\0');
    GetWindowTextW(control, text.data(), length + 1);
    text.resize(length);
    return text;
}

void set_edit_number(HWND control, std::uint32_t value) {
    SetWindowTextW(control, std::to_wstring(value).c_str());
}

std::uint32_t get_edit_number(HWND control, std::uint32_t fallback) {
    const std::wstring text = get_window_text_string(control);
    if (text.empty()) {
        return fallback;
    }
    const unsigned long parsed = std::wcstoul(text.c_str(), nullptr, 10);
    return parsed == 0 ? fallback : static_cast<std::uint32_t>(parsed);
}

// ---------------------------------------------------------------------------
// Config <-> UI fields
// ---------------------------------------------------------------------------
void load_fields(const std::wstring& instance_id) {
    const fyxcam::AppPaths paths = fyxcam::resolve_app_paths(instance_id);
    fyxcam::InstanceConfig config;
    try {
        config = fyxcam::load_config_file(paths.config_file);
    } catch (...) {
        config = fyxcam::InstanceConfig::make_default(instance_id);
    }

    int type_index = 0;
    std::wstring param;
    std::wstring param_label;
    switch (config.source.type) {
    case fyxcam::CaptureSourceType::monitor:
        type_index = 0;
        param = std::to_wstring(config.source.monitor.index);
        param_label = L"Monitor index:";
        break;
    case fyxcam::CaptureSourceType::window:
        type_index = 1;
        param = config.source.window.title_hint;
        param_label = L"Window title contains:";
        break;
    case fyxcam::CaptureSourceType::webcam:
        type_index = 2;
        param = config.source.webcam.device_name_filter;
        param_label = L"Webcam name filter:";
        break;
    }

    SendMessageW(g_state.source_type, CB_SETCURSEL, type_index, 0);
    populate_source_param_combo();
    SetWindowTextW(g_state.source_param_label, param_label.c_str());
    SetWindowTextW(g_state.source_param, param.c_str());
    set_edit_number(g_state.width_edit, config.output.width);
    set_edit_number(g_state.height_edit, config.output.height);
    set_edit_number(g_state.fps_edit, config.output.fps);
    SetWindowTextW(g_state.device_name_edit, config.device_name.c_str());
}

void save_fields(const std::wstring& instance_id) {
    const fyxcam::AppPaths paths = fyxcam::resolve_app_paths(instance_id);
    fyxcam::ensure_instance_directories(paths);

    fyxcam::InstanceConfig config;
    try {
        config = fyxcam::load_config_file(paths.config_file);
    } catch (...) {
        config = fyxcam::InstanceConfig::make_default(instance_id);
    }
    config.instance_id = instance_id;

    const int type_index = static_cast<int>(SendMessageW(g_state.source_type, CB_GETCURSEL, 0, 0));
    const std::wstring param = get_window_text_string(g_state.source_param);
    switch (type_index) {
    case 0:
        config.source.type = fyxcam::CaptureSourceType::monitor;
        config.source.monitor.index = static_cast<std::uint32_t>(std::wcstoul(param.c_str(), nullptr, 10));
        break;
    case 1:
        config.source.type = fyxcam::CaptureSourceType::window;
        config.source.window.title_hint = param;
        config.source.window.hwnd = 0;
        break;
    case 2:
        config.source.type = fyxcam::CaptureSourceType::webcam;
        config.source.webcam.device_name_filter = param;
        break;
    }

    config.output.width = get_edit_number(g_state.width_edit, 1280);
    config.output.height = get_edit_number(g_state.height_edit, 720);
    config.output.fps = get_edit_number(g_state.fps_edit, 30);
    config.device_name = get_window_text_string(g_state.device_name_edit);
    if (config.device_name.empty()) {
        config.device_name = L"FyxCam " + instance_id;
    }

    try {
        config.validate();
        fyxcam::save_config_file(paths.config_file, config);
    } catch (const std::exception& error) {
        MessageBoxA(g_state.hwnd, error.what(), "FyxCam configuration error", MB_ICONWARNING | MB_OK);
    }
}

// ---------------------------------------------------------------------------
// Capture process management
// ---------------------------------------------------------------------------
bool is_instance_running(const std::wstring& instance_id) {
    const auto it = g_state.processes.find(instance_id);
    return it != g_state.processes.end() && !it->second.exited;
}

void poll_processes() {
    for (auto& [id, tracked] : g_state.processes) {
        if (tracked.exited || tracked.process_handle == nullptr) {
            continue;
        }
        if (WaitForSingleObject(tracked.process_handle, 0) == WAIT_OBJECT_0) {
            GetExitCodeProcess(tracked.process_handle, &tracked.exit_code);
            CloseHandle(tracked.process_handle);
            tracked.process_handle = nullptr;
            tracked.exited = true;
        }
    }
}

void start_capture(const std::wstring& instance_id) {
    if (is_instance_running(instance_id)) {
        return;
    }
    // The preview may hold the same source (fatal for webcams); drop it.
    stop_preview();
    save_fields(instance_id);

    const std::filesystem::path exe = capture_exe_path();
    if (!std::filesystem::exists(exe)) {
        MessageBoxW(g_state.hwnd, L"FyxCam.Capture.exe not found next to the controller.", L"FyxCam", MB_ICONERROR | MB_OK);
        return;
    }

    std::wstring command_line = L"\"" + exe.wstring() + L"\" --instance " + instance_id + L" --camera";

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process_info{};
    std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
    mutable_command.push_back(L'\0');

    if (!CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process_info)) {
        MessageBoxW(g_state.hwnd, L"Could not launch the capture process.", L"FyxCam", MB_ICONERROR | MB_OK);
        return;
    }
    CloseHandle(process_info.hThread);

    TrackedProcess tracked;
    tracked.process_handle = process_info.hProcess;
    tracked.process_id = process_info.dwProcessId;
    g_state.processes[instance_id] = tracked;
}

void stop_capture(const std::wstring& instance_id) {
    auto it = g_state.processes.find(instance_id);
    if (it == g_state.processes.end() || it->second.exited) {
        return;
    }

    // Signal the graceful-stop event. CreateEvent opens the existing event if
    // the capture process already created it, or creates it otherwise; either
    // way the watcher in the capture process observes the signal.
    HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, stop_event_name(instance_id).c_str());
    if (stop_event != nullptr) {
        SetEvent(stop_event);
    }

    if (WaitForSingleObject(it->second.process_handle, 6000) == WAIT_TIMEOUT) {
        TerminateProcess(it->second.process_handle, 1);
        WaitForSingleObject(it->second.process_handle, 2000);
    }

    // Reset before closing so a future capture starting before all handles
    // close does not observe a stale signaled event.
    if (stop_event != nullptr) {
        ResetEvent(stop_event);
        CloseHandle(stop_event);
    }
    poll_processes();
}

void stop_all_captures() {
    for (const auto& [id, tracked] : g_state.processes) {
        if (!tracked.exited) {
            stop_capture(id);
        }
    }
}

// ---------------------------------------------------------------------------
// UI updates
// ---------------------------------------------------------------------------
void update_status() {
    if (g_state.selected_instance.empty()) {
        SetWindowTextW(g_state.status_text, L"Select or create an instance");
        EnableWindow(g_state.start_stop_button, FALSE);
        EnableWindow(g_state.save_button, FALSE);
        return;
    }
    EnableWindow(g_state.save_button, TRUE);
    EnableWindow(g_state.start_stop_button, TRUE);

    const auto it = g_state.processes.find(g_state.selected_instance);
    if (it != g_state.processes.end() && !it->second.exited) {
        SetWindowTextW(g_state.status_text, (L"running (pid " + std::to_wstring(it->second.process_id) + L")").c_str());
        SetWindowTextW(g_state.start_stop_button, L"Stop");
    } else {
        std::wstring text = L"stopped";
        if (it != g_state.processes.end() && it->second.exited) {
            text = L"exited (code " + std::to_wstring(it->second.exit_code) + L")";
        }
        SetWindowTextW(g_state.status_text, text.c_str());
        SetWindowTextW(g_state.start_stop_button, L"Start");
    }
}

void refresh_instance_list(const std::wstring& select_after) {
    g_state.instances = scan_instances();
    SendMessageW(g_state.instance_list, LB_RESETCONTENT, 0, 0);
    int select_index = -1;
    for (size_t i = 0; i < g_state.instances.size(); ++i) {
        SendMessageW(g_state.instance_list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(g_state.instances[i].c_str()));
        if (g_state.instances[i] == select_after) {
            select_index = static_cast<int>(i);
        }
    }
    if (select_index < 0 && !g_state.instances.empty()) {
        select_index = 0;
    }
    if (select_index >= 0) {
        SendMessageW(g_state.instance_list, LB_SETCURSEL, select_index, 0);
        g_state.selected_instance = g_state.instances[select_index];
        load_fields(g_state.selected_instance);
    } else {
        g_state.selected_instance.clear();
    }
    update_status();
}

// Deletes the selected instance: stops its capture first, then removes the
// instance directory (config + logs) and any transport backing files.
// Destructive, so it confirms first.
void delete_selected_instance() {
    if (g_state.selected_instance.empty()) {
        return;
    }
    const std::wstring instance_id = g_state.selected_instance;
    const std::wstring prompt = L"Delete instance '" + instance_id +
        L"'? This permanently removes its configuration and logs.";
    if (MessageBoxW(g_state.hwnd, prompt.c_str(), L"FyxCam delete instance",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }

    if (is_instance_running(instance_id)) {
        stop_capture(instance_id);
    }

    const fyxcam::AppPaths paths = fyxcam::resolve_app_paths(instance_id);
    std::error_code ec;
    std::filesystem::remove_all(paths.instance_root, ec);
    if (ec) {
        MessageBoxW(g_state.hwnd, L"Could not fully remove the instance folder. It may still be in use.",
                    L"FyxCam", MB_ICONWARNING | MB_OK);
    }
    // Transport backing files are keyed by instance id; remove best-effort.
    const fyxcam::transport::TransportIdentity identity =
        fyxcam::transport::make_transport_identity(paths, instance_id);
    std::filesystem::remove(identity.backing_file, ec);

    g_state.processes.erase(instance_id);
    g_state.selected_instance.clear();
    refresh_instance_list(L"");
}

void show_new_instance_menu(HWND arrow_button) {
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) {
        return;
    }
    std::wstring delete_label = L"Delete instance";
    if (!g_state.selected_instance.empty()) {
        delete_label += L" '" + g_state.selected_instance + L"'";
    }
    AppendMenuW(menu, MF_STRING, IDM_DELETE_INSTANCE, delete_label.c_str());
    if (g_state.selected_instance.empty()) {
        EnableMenuItem(menu, IDM_DELETE_INSTANCE, MF_GRAYED);
    }

    RECT rect{};
    GetWindowRect(arrow_button, &rect);
    SetForegroundWindow(g_state.hwnd);
    TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_TOPALIGN, rect.left, rect.bottom, 0, g_state.hwnd, nullptr);
    DestroyMenu(menu);
}

void create_new_instance() {
    const std::vector<std::wstring> existing = scan_instances();
    std::wstring candidate;
    for (int n = 1; n < 100; ++n) {
        candidate = L"cam" + std::to_wstring(n);
        if (std::find(existing.begin(), existing.end(), candidate) == existing.end()) {
            break;
        }
    }

    fyxcam::InstanceConfig config = fyxcam::InstanceConfig::make_default(candidate);
    // Instance ids stay filesystem-friendly (cam-N); the user-facing device
    // name follows the prettier "FyxCam #N" scheme.
    config.device_name = L"FyxCam #" + candidate.substr(3);
    const fyxcam::AppPaths paths = fyxcam::resolve_app_paths(candidate);
    try {
        fyxcam::ensure_instance_directories(paths);
        fyxcam::save_config_file(paths.config_file, config);
    } catch (const std::exception& error) {
        MessageBoxA(g_state.hwnd, error.what(), "FyxCam could not create instance", MB_ICONERROR | MB_OK);
        return;
    }
    refresh_instance_list(candidate);
}

void update_param_label_for_selection() {
    const int type_index = static_cast<int>(SendMessageW(g_state.source_type, CB_GETCURSEL, 0, 0));
    const wchar_t* label = L"Monitor index:";
    if (type_index == 1) {
        label = L"Window title contains:";
    } else if (type_index == 2) {
        label = L"Webcam name filter:";
    }
    SetWindowTextW(g_state.source_param_label, label);
}

// ---------------------------------------------------------------------------
// Source enumeration for the picker combos
// ---------------------------------------------------------------------------
struct MonitorEntry {
    std::uint32_t index = 0;
    std::wstring label;
};

std::vector<MonitorEntry> enumerate_monitors() {
    std::vector<MonitorEntry> result;
    struct Ctx { std::vector<MonitorEntry>* out; };
    Ctx ctx{&result};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto* ctx = reinterpret_cast<Ctx*>(lp);
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoW(monitor, &info)) {
            MonitorEntry entry;
            entry.index = static_cast<std::uint32_t>(ctx->out->size());
            const int w = info.rcMonitor.right - info.rcMonitor.left;
            const int h = info.rcMonitor.bottom - info.rcMonitor.top;
            entry.label = std::to_wstring(entry.index) + L" - " + info.szDevice +
                L" (" + std::to_wstring(w) + L"x" + std::to_wstring(h) +
                ((info.dwFlags & MONITORINFOF_PRIMARY) ? L", primary" : L"") + L")";
            ctx->out->push_back(entry);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return result;
}

std::vector<std::wstring> enumerate_window_titles() {
    std::vector<std::wstring> result;
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* out = reinterpret_cast<std::vector<std::wstring>*>(lp);
        if (!IsWindowVisible(hwnd)) {
            return TRUE;
        }
        const int length = GetWindowTextLengthW(hwnd);
        if (length < 3) {
            return TRUE;
        }
        std::wstring title(length + 1, L'\0');
        GetWindowTextW(hwnd, title.data(), length + 1);
        title.resize(length);
        if (title != L"FyxCam") {
            out->push_back(title);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&result));
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

// ---------------------------------------------------------------------------
// Live preview: an in-process capture session writing into memory
// ---------------------------------------------------------------------------
// Implements the transport writer interface but keeps the newest frame in a
// plain buffer. The capture code is identical to what the capture process
// runs, so the preview shows exactly what the camera will carry.
class PreviewWriter final : public fyxcam::transport::IFrameTransportWriter {
public:
    HRESULT write_frame(const fyxcam::transport::FrameView& frame) override {
        if (frame.payload == nullptr || frame.width == 0 || frame.height == 0) {
            return E_INVALIDARG;
        }
        std::lock_guard lock(mutex_);
        const std::size_t row_bytes = static_cast<std::size_t>(frame.width) * 4;
        pixels_.resize(row_bytes * frame.height);
        const std::size_t stride = frame.stride_bytes >= row_bytes ? frame.stride_bytes : row_bytes;
        for (std::uint32_t y = 0; y < frame.height; ++y) {
            std::memcpy(pixels_.data() + row_bytes * y, frame.payload + stride * y, row_bytes);
        }
        width_ = frame.width;
        height_ = frame.height;
        has_frame_ = true;
        return S_OK;
    }
    void set_state(fyxcam::transport::TransportState) override {}
    void update_heartbeat() override {}

    bool grab_frame(std::vector<std::uint8_t>& out, std::uint32_t& w, std::uint32_t& h) {
        std::lock_guard lock(mutex_);
        if (!has_frame_) {
            return false;
        }
        out = pixels_;
        w = width_;
        h = height_;
        return true;
    }

private:
    std::mutex mutex_;
    std::vector<std::uint8_t> pixels_;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    bool has_frame_ = false;
};

PreviewWriter g_preview_writer;

fyxcam::InstanceConfig build_preview_config() {
    fyxcam::InstanceConfig config = fyxcam::InstanceConfig::make_default(L"preview");
    const int type_index = static_cast<int>(SendMessageW(g_state.source_type, CB_GETCURSEL, 0, 0));
    const std::wstring param = get_window_text_string(g_state.source_param);
    switch (type_index) {
    case 0:
        config.source.type = fyxcam::CaptureSourceType::monitor;
        config.source.monitor.index = static_cast<std::uint32_t>(std::wcstoul(param.c_str(), nullptr, 10));
        break;
    case 1:
        config.source.type = fyxcam::CaptureSourceType::window;
        config.source.window.title_hint = param;
        config.source.window.hwnd = 0;
        break;
    case 2:
        config.source.type = fyxcam::CaptureSourceType::webcam;
        config.source.webcam.device_name_filter = param;
        break;
    }
    // Small and slow: enough to judge framing, cheap enough to run open.
    config.output.width = 480;
    config.output.height = 270;
    config.output.fps = 10;
    return config;
}

void stop_preview() {
    if (g_state.preview_session) {
        g_state.preview_session->stop();
        g_state.preview_session.reset();
    }
    g_state.preview_active = false;
    if (g_state.preview_toggle) {
        SetWindowTextW(g_state.preview_toggle, L"Preview");
    }
}

void start_preview() {
    stop_preview();
    g_state.preview_error.clear();
    const fyxcam::InstanceConfig config = build_preview_config();
    std::wstring error;
    auto session = fyxcam::capture::create_capture_session(config, g_preview_writer, error);
    if (session == nullptr || FAILED(session->start())) {
        g_state.preview_error = error.empty() ? L"preview unavailable" : error;
        return;
    }
    g_state.preview_session = std::move(session);
    g_state.preview_active = true;
    SetWindowTextW(g_state.preview_toggle, L"Stop preview");
}

// Populates the source parameter combo with real, currently available
// sources for the selected type. The combo stays editable for custom input.
void populate_source_param_combo() {
    SendMessageW(g_state.source_param, CB_RESETCONTENT, 0, 0);
    const int type_index = static_cast<int>(SendMessageW(g_state.source_type, CB_GETCURSEL, 0, 0));
    if (type_index == 0) {
        for (const auto& monitor : enumerate_monitors()) {
            SendMessageW(g_state.source_param, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(monitor.label.c_str()));
        }
    } else if (type_index == 1) {
        for (const auto& title : enumerate_window_titles()) {
            SendMessageW(g_state.source_param, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(title.c_str()));
        }
    } else {
        for (const auto& name : fyxcam::capture::enumerate_webcam_devices()) {
            SendMessageW(g_state.source_param, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name.c_str()));
        }
    }
}

// ---------------------------------------------------------------------------
// One-time registration check
// ---------------------------------------------------------------------------
// Frame Server resolves the media source through machine-wide COM
// registration; without it no camera can activate. The controller offers to
// run the elevated installer once at startup rather than failing obscurely
// when the user first presses Start.
bool media_source_registered() {
    HKEY key = nullptr;
    const LONG result = RegOpenKeyExW(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Classes\\CLSID\\{5F1A8C42-9D3E-4B7A-A2E1-6C8D4F5B9A30}\\InProcServer32",
        0, KEY_READ, &key);
    if (result == ERROR_SUCCESS) {
        RegCloseKey(key);
        return true;
    }
    return false;
}

void offer_elevated_install(HWND parent) {
    const int choice = MessageBoxW(
        parent,
        L"FyxCam needs a one-time elevated registration before virtual cameras can be created.\n\n"
        L"Install now? (Windows will show a UAC prompt)\n\n"
        L"For portable mode (no Program Files copy), run:\n"
        L"  FyxCam.Install.exe --in-place\n"
        L"from an administrator terminal instead.",
        L"FyxCam first-run setup",
        MB_YESNO | MB_ICONINFORMATION);
    if (choice != IDYES) {
        return;
    }
    wchar_t module_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    std::wstring installer = std::filesystem::path(module_path).parent_path() / L"FyxCam.Install.exe";
    const HINSTANCE result = ShellExecuteW(nullptr, L"runas", installer.c_str(), L"--install", nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<intptr_t>(result) <= 32) {
        MessageBoxW(parent, L"Could not launch the installer. Run FyxCam.Install.exe --install as administrator.",
                    L"FyxCam", MB_ICONERROR | MB_OK);
    } else {
        MessageBoxW(parent, L"Once the installer finishes, press Start to create your camera.",
                    L"FyxCam", MB_ICONINFORMATION | MB_OK);
    }
}

// ---------------------------------------------------------------------------
// Tray
// ---------------------------------------------------------------------------
void tray_add() {
    g_state.tray.cbSize = sizeof(g_state.tray);
    g_state.tray.hWnd = g_state.hwnd;
    g_state.tray.uID = 1;
    g_state.tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_state.tray.uCallbackMessage = WM_TRAYICON;
    g_state.tray.hIcon = LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
    wcscpy_s(g_state.tray.szTip, L"FyxCam");
    g_state.tray_added = Shell_NotifyIconW(NIM_ADD, &g_state.tray) != FALSE;
}

void tray_remove() {
    if (g_state.tray_added) {
        Shell_NotifyIconW(NIM_DELETE, &g_state.tray);
        g_state.tray_added = false;
    }
}

void show_tray_menu() {
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) {
        return;
    }
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN, L"Open FyxCam");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_START, L"Start");
    AppendMenuW(menu, MF_STRING, IDM_TRAY_STOP, L"Stop");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"Exit");

    if (!g_state.selected_instance.empty()) {
        const bool running = is_instance_running(g_state.selected_instance);
        EnableMenuItem(menu, IDM_TRAY_START, running ? MF_GRAYED : MF_ENABLED);
        EnableMenuItem(menu, IDM_TRAY_STOP, running ? MF_ENABLED : MF_GRAYED);
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    SetForegroundWindow(g_state.hwnd);
    TrackPopupMenu(menu, TPM_BOTTOMALIGN | TPM_LEFTALIGN, cursor.x, cursor.y, 0, g_state.hwnd, nullptr);
    DestroyMenu(menu);
}

void show_main_window() {
    ShowWindow(g_state.hwnd, SW_SHOW);
    SetForegroundWindow(g_state.hwnd);
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------
HWND create_control(const wchar_t* class_name, const wchar_t* text, DWORD style,
                    int x, int y, int width, int height, int id, HWND parent) {
    DWORD full_style = WS_CHILD | WS_VISIBLE | style;
    DWORD ex_style = 0;
    if (wcscmp(class_name, L"EDIT") == 0) {
        full_style |= WS_BORDER;
    }
    HWND control = CreateWindowExW(ex_style, class_name, text, full_style,
                                   x, y, width, height, parent,
                                   reinterpret_cast<HMENU>(static_cast<intptr_t>(id)), nullptr, nullptr);
    set_control_font(control);
    return control;
}

HWND create_label(const wchar_t* text, int x, int y, int width, HWND parent) {
    return create_control(L"STATIC", text, SS_LEFT, x, y, width, 18, 0, parent);
}

void build_controls(HWND hwnd) {
    g_state.font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

    create_label(L"Instances", 10, 8, 120, hwnd);
    g_state.instance_list = create_control(L"LISTBOX", L"", WS_VSCROLL | LBS_NOTIFY | WS_BORDER,
                                           10, 26, 130, 196, IDC_INSTANCE_LIST, hwnd);
    // Split-button look: the action button and its dropdown arrow are two
    // flush-adjacent push buttons reading as one control.
    create_control(L"BUTTON", L"New instance", BS_PUSHBUTTON,
                   10, 228, 106, 24, IDC_NEW_INSTANCE, hwnd);
    create_control(L"BUTTON", L"\u25BC", BS_PUSHBUTTON,
                   116, 228, 24, 24, IDC_NEW_INSTANCE_MENU, hwnd);

    const int px = 155;   // right panel x
    const int pw = 295;   // right panel width
    create_label(L"Source type", px, 8, pw, hwnd);
    g_state.source_type = create_control(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL,
                                         px, 26, pw, 200, IDC_SOURCE_TYPE, hwnd);
    SendMessageW(g_state.source_type, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Monitor (screen)"));
    SendMessageW(g_state.source_type, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Window"));
    SendMessageW(g_state.source_type, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Webcam"));

    g_state.source_param_label = create_label(L"Monitor index:", px, 56, pw, hwnd);
    g_state.source_param = create_control(L"COMBOBOX", L"", CBS_DROPDOWN | WS_VSCROLL,
                                          px, 74, pw, 200, IDC_SOURCE_PARAM, hwnd);

    create_label(L"Width", px, 104, 60, hwnd);
    g_state.width_edit = create_control(L"EDIT", L"1280", ES_AUTOHSCROLL,
                                        px, 122, 80, 22, IDC_WIDTH, hwnd);
    create_label(L"Height", px + 95, 104, 60, hwnd);
    g_state.height_edit = create_control(L"EDIT", L"720", ES_AUTOHSCROLL,
                                         px + 95, 122, 80, 22, IDC_HEIGHT, hwnd);
    create_label(L"FPS", px + 190, 104, 40, hwnd);
    g_state.fps_edit = create_control(L"EDIT", L"30", ES_AUTOHSCROLL,
                                      px + 190, 122, 60, 22, IDC_FPS, hwnd);

    create_label(L"Camera device name", px, 152, pw, hwnd);
    g_state.device_name_edit = create_control(L"EDIT", L"", ES_AUTOHSCROLL,
                                              px, 170, pw, 22, IDC_DEVICE_NAME, hwnd);

    g_state.save_button = create_control(L"BUTTON", L"Save", BS_PUSHBUTTON,
                                         px, 204, 90, 26, IDC_SAVE, hwnd);
    g_state.start_stop_button = create_control(L"BUTTON", L"Start", BS_PUSHBUTTON,
                                               px + 100, 204, 90, 26, IDC_START_STOP, hwnd);

    create_label(L"Status", px, 240, 40, hwnd);
    g_state.status_text = create_label(L"", px + 45, 240, pw - 45, hwnd);

    g_state.preview_toggle = create_control(L"BUTTON", L"Preview", BS_PUSHBUTTON,
                                            px, 266, 90, 24, IDC_PREVIEW_TOGGLE, hwnd);
    g_state.preview_surface = create_control(L"STATIC", L"", SS_OWNERDRAW | SS_NOTIFY,
                                             px, 296, pw, 166, IDC_PREVIEW_SURFACE, hwnd);
}

// Paints the newest preview frame letterboxed into the owner-drawn surface,
// or a status line when no frame is available yet.
void paint_preview_surface(const DRAWITEMSTRUCT& item) {
    RECT rc = item.rcItem;
    HDC dc = item.hDC;
    FillRect(dc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));

    std::vector<std::uint8_t> pixels;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    if (g_state.preview_active && g_preview_writer.grab_frame(pixels, w, h)) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = static_cast<LONG>(w);
        info.bmiHeader.biHeight = -static_cast<LONG>(h); // top-down rows
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        const double surface_w = static_cast<double>(rc.right - rc.left);
        const double surface_h = static_cast<double>(rc.bottom - rc.top);
        const double scale = (std::min)(surface_w / w, surface_h / h);
        const int dw = static_cast<int>(w * scale);
        const int dh = static_cast<int>(h * scale);
        const int dx = rc.left + static_cast<int>((surface_w - dw) / 2);
        const int dy = rc.top + static_cast<int>((surface_h - dh) / 2);
        SetStretchBltMode(dc, HALFTONE);
        StretchDIBits(dc, dx, dy, dw, dh, 0, 0, w, h, pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
        return;
    }

    SetTextColor(dc, RGB(160, 160, 160));
    SetBkMode(dc, TRANSPARENT);
    std::wstring text = L"preview off";
    if (!g_state.preview_error.empty()) {
        text = g_state.preview_error;
    } else if (g_state.preview_active) {
        text = L"waiting for frames...";
    }
    DrawTextW(dc, text.c_str(), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CREATE:
        build_controls(hwnd);
        refresh_instance_list(L"");
        SetTimer(hwnd, POLL_TIMER_ID, POLL_TIMER_MS, nullptr);
        SetTimer(hwnd, PREVIEW_TIMER_ID, PREVIEW_TIMER_MS, nullptr);
        return 0;

    case WM_DRAWITEM: {
        const auto* draw_item = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
        if (draw_item != nullptr && draw_item->CtlID == IDC_PREVIEW_SURFACE) {
            paint_preview_surface(*draw_item);
            return TRUE;
        }
        return 0;
    }

    case WM_TIMER:
        if (wparam == POLL_TIMER_ID) {
            poll_processes();
            update_status();
        }
        if (wparam == PREVIEW_TIMER_ID && g_state.preview_active) {
            InvalidateRect(g_state.preview_surface, nullptr, FALSE);
        }
        return 0;

    case WM_COMMAND: {
        const int id = LOWORD(wparam);
        const int notification = HIWORD(wparam);

        if (id == IDC_INSTANCE_LIST && notification == LBN_SELCHANGE) {
            const int index = static_cast<int>(SendMessageW(g_state.instance_list, LB_GETCURSEL, 0, 0));
            if (index >= 0 && index < static_cast<int>(g_state.instances.size())) {
                g_state.selected_instance = g_state.instances[index];
                load_fields(g_state.selected_instance);
                update_status();
                // A different instance means different source settings; the
                // running preview is stale, so rebuild it from the new fields.
                if (g_state.preview_active) {
                    start_preview();
                }
            }
            return 0;
        }
        if (id == IDC_SOURCE_TYPE && notification == CBN_SELCHANGE) {
            update_param_label_for_selection();
            populate_source_param_combo();
            if (g_state.preview_active) {
                start_preview();
            }
            return 0;
        }
        if (id == IDC_NEW_INSTANCE) {
            create_new_instance();
            return 0;
        }
        if (id == IDC_NEW_INSTANCE_MENU) {
            show_new_instance_menu(reinterpret_cast<HWND>(lparam));
            return 0;
        }
        if (id == IDM_DELETE_INSTANCE) {
            delete_selected_instance();
            return 0;
        }
        if (id == IDC_PREVIEW_TOGGLE) {
            if (is_instance_running(g_state.selected_instance)) {
                return 0; // never share devices with a live capture
            }
            if (g_state.preview_active) {
                stop_preview();
            } else {
                start_preview();
            }
            InvalidateRect(g_state.preview_surface, nullptr, TRUE);
            return 0;
        }
        if (id == IDC_SOURCE_PARAM && notification == CBN_SELCHANGE) {
            if (g_state.preview_active) {
                start_preview();
            }
            // Monitor entries are decorated; reduce the edit text to the
            // bare leading index the capture config expects.
            const int type_index = static_cast<int>(SendMessageW(g_state.source_type, CB_GETCURSEL, 0, 0));
            if (type_index == 0) {
                const int sel = static_cast<int>(SendMessageW(g_state.source_param, CB_GETCURSEL, 0, 0));
                if (sel >= 0) {
                    SetWindowTextW(g_state.source_param, std::to_wstring(sel).c_str());
                }
            }
            return 0;
        }
        if (id == IDC_SAVE) {
            if (!g_state.selected_instance.empty()) {
                save_fields(g_state.selected_instance);
            }
            return 0;
        }
        if (id == IDC_START_STOP) {
            if (!g_state.selected_instance.empty()) {
                if (is_instance_running(g_state.selected_instance)) {
                    stop_capture(g_state.selected_instance);
                } else {
                    start_capture(g_state.selected_instance);
                }
                update_status();
            }
            return 0;
        }
        // Tray menu commands arrive with notification == 0.
        if (id == IDM_TRAY_OPEN) {
            show_main_window();
            return 0;
        }
        if (id == IDM_TRAY_START) {
            if (!g_state.selected_instance.empty() && !is_instance_running(g_state.selected_instance)) {
                start_capture(g_state.selected_instance);
                update_status();
            }
            return 0;
        }
        if (id == IDM_TRAY_STOP) {
            if (!g_state.selected_instance.empty() && is_instance_running(g_state.selected_instance)) {
                stop_capture(g_state.selected_instance);
                update_status();
            }
            return 0;
        }
        if (id == IDM_TRAY_EXIT) {
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;
    }

    case WM_TRAYICON:
        if (lparam == WM_RBUTTONUP || lparam == WM_CONTEXTMENU) {
            show_tray_menu();
        } else if (lparam == WM_LBUTTONDBLCLK) {
            show_main_window();
        }
        return 0;

    case WM_CLOSE:
        // Close-to-tray: hide rather than exit. Exit happens via tray menu.
        stop_preview();
        ShowWindow(hwnd, SW_HIDE);
        return 0;

    case WM_DESTROY:
        g_state.exiting = true;
        stop_preview();
        stop_all_captures();
        tray_remove();
        KillTimer(hwnd, POLL_TIMER_ID);
        KillTimer(hwnd, PREVIEW_TIMER_ID);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = instance;
    window_class.lpszClassName = kWindowClassName;
    window_class.hIcon = LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    if (!RegisterClassExW(&window_class)) {
        return 1;
    }

    g_state.hwnd = CreateWindowExW(
        0, kWindowClassName, kWindowTitle,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, WINDOW_WIDTH, WINDOW_HEIGHT,
        nullptr, nullptr, instance, nullptr);
    if (g_state.hwnd == nullptr) {
        return 1;
    }

    tray_add();
    if (!media_source_registered()) {
        offer_elevated_install(g_state.hwnd);
    }
    ShowWindow(g_state.hwnd, show_command);
    UpdateWindow(g_state.hwnd);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}
