// FyxCam Controller — minimal tray + window UI for multi-instance management.
//
// Responsibilities:
//  - enumerate instances from %LOCALAPPDATA%\FyxCam\instances\<id>\config.json
//  - edit per-instance source/resolution/fps/device-name and persist to JSON
//  - start/stop capture processes (FyxCams.Capture.exe --instance <id> --camera)
//  - stop is graceful: the capture process watches a named event and shuts
//    down capture + removes the virtual camera itself
//  - tray icon: close-to-tray, context menu with open/start/stop/exit
//
// INTEN I presentation: native controls and GDI, without a managed runtime.

#include "fyxcam/common/config.hpp"
#include "fyxcam/common/instance.hpp"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/paths.hpp"
#include "fyxcam/transport/frame_transport.hpp"
#include "fyxcam/capture/capture_session.hpp"

#include "memory_frame_writer.hpp"
#include "source_picker.hpp"
#include "inten_theme.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <windowsx.h>
#include <map>
#include <string>
#include <mutex>
#include <cstring>
#include <vector>

#include <windows.h>
#include <shellapi.h>

namespace {
namespace inten = fyxcam::controller::inten;

// ---------------------------------------------------------------------------
// Control IDs and layout
// ---------------------------------------------------------------------------
constexpr int IDC_INSTANCE_LIST = 100;
constexpr int IDC_NEW_INSTANCE = 101;
constexpr int IDC_NEW_INSTANCE_MENU = 112;
constexpr int IDC_PREVIEW_TOGGLE = 113;
constexpr int IDC_PREVIEW_SURFACE = 114;
constexpr int IDC_ADAPTIVE_QUALITY = 115;
constexpr int IDC_BROWSE_SOURCE = 116;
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
constexpr int IDC_SOURCE_LABEL = 117;
constexpr int IDC_WIDTH_LABEL = 118;
constexpr int IDC_HEIGHT_LABEL = 119;
constexpr int IDC_FPS_LABEL = 120;
constexpr int IDC_NAME_LABEL = 121;
constexpr int IDC_EMPTY_LIST = 122;

constexpr int IDM_TRAY_OPEN = 200;
constexpr int IDM_TRAY_START = 201;
constexpr int IDM_TRAY_STOP = 202;
constexpr int IDM_TRAY_EXIT = 203;
constexpr int IDM_DELETE_INSTANCE = 204;
constexpr UINT IDM_SYSTEM_EXIT = 0x1F10;

constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT_PTR POLL_TIMER_ID = 1;
constexpr UINT POLL_TIMER_MS = 1000;

constexpr int WINDOW_WIDTH = 1060;
constexpr int WINDOW_HEIGHT = 630;
constexpr int MIN_WIDTH = 920;
constexpr int MIN_HEIGHT = 600;
constexpr DWORD WINDOW_STYLE = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
constexpr wchar_t kWindowClassName[] = L"FyxCamControllerWindow";
constexpr wchar_t kWindowTitle[] = L"FyxCams  |  INTEN I";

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
    HWND adaptive_check = nullptr;
    HWND device_name_edit = nullptr;
    HWND save_button = nullptr;
    HWND start_stop_button = nullptr;
    HWND status_text = nullptr;
    HFONT font = nullptr;
    HFONT label_font = nullptr;
    HFONT heading_font = nullptr;
    HFONT title_font = nullptr;
    HFONT mono_font = nullptr;
    HICON logo = nullptr;
    UINT dpi = 96;
    int client_w = WINDOW_WIDTH;
    int client_h = WINDOW_HEIGHT;
    int center_x = 0;
    int center_w = 0;
    int right_x = 0;
    int preview_bottom = 0;
    NOTIFYICONDATAW tray = {};
    bool tray_added = false;
    int drag_source = -1;
    int drag_insert = -1;
    POINT drag_start{};
    bool dragging = false;
    std::vector<double> drag_offsets;
    double drag_card_y = 0;
    int drag_grab_offset = 0;
    ULONGLONG drag_last_scroll = 0;
    ULONGLONG drag_last_frame = 0;
    std::vector<std::wstring> instances;
    std::map<std::wstring,std::wstring> display_names;
    std::wstring selected_instance;
    std::wstring status_signature;
    std::map<std::wstring, TrackedProcess> processes;
    bool exiting = false;
    std::unique_ptr<fyxcam::capture::ICaptureSession> preview_session;
    HWND preview_surface = nullptr;
    HWND preview_toggle = nullptr;
    bool preview_active = false;
    std::wstring preview_error;
    std::uintptr_t picked_window_hwnd = 0;
    std::wstring picked_window_title;
    bool applying_picker_selection = false;
};

ControllerState g_state;

const std::wstring& display_name(const std::wstring& id) {
    const auto it=g_state.display_names.find(id);
    return it==g_state.display_names.end()||it->second.empty()?id:it->second;
}

// Defined further below; needed by earlier functions.
void stop_preview();
void start_preview();
void populate_source_param_combo();
void layout_controls(HWND hwnd);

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
    // Ignore stale and duplicate entries; newly discovered cameras go last.
    std::wifstream saved(root / L"camera-order.txt");
    std::vector<std::wstring> ordered;
    for (std::wstring id; std::getline(saved, id);) {
        auto it = std::find(result.begin(), result.end(), id);
        if (it != result.end()) {
            ordered.push_back(*it);
            result.erase(it);
        }
    }
    ordered.insert(ordered.end(), result.begin(), result.end());
    return ordered;
}

std::wstring stop_event_name(const std::wstring& instance_id) {
    return L"Local\\FyxCam.Capture.Stop." + instance_id;
}

std::filesystem::path capture_exe_path() {
    wchar_t module_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    return std::filesystem::path(module_path).parent_path() / L"FyxCams.Capture.exe";
}

void set_text_if_changed(HWND control, const std::wstring& text) {
    if (inten::window_text(control) != text) SetWindowTextW(control, text.c_str());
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
    g_state.picked_window_hwnd = 0;
    g_state.picked_window_title.clear();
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
    SendMessageW(g_state.source_param,CB_SETEDITSEL,0,MAKELPARAM(0,0));
    set_edit_number(g_state.width_edit, config.output.width);
    set_edit_number(g_state.height_edit, config.output.height);
    set_edit_number(g_state.fps_edit, config.output.fps);
    SendMessageW(g_state.adaptive_check, BM_SETCHECK,
                 config.output.adaptive ? BST_CHECKED : BST_UNCHECKED, 0);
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
        config.source.window.hwnd =
            param == g_state.picked_window_title ? g_state.picked_window_hwnd : 0;
        break;
    case 2:
        config.source.type = fyxcam::CaptureSourceType::webcam;
        config.source.webcam.device_name_filter = param;
        break;
    }

    config.output.width = get_edit_number(g_state.width_edit, 1280);
    config.output.height = get_edit_number(g_state.height_edit, 720);
    config.output.fps = get_edit_number(g_state.fps_edit, 30);
    config.output.adaptive = SendMessageW(g_state.adaptive_check, BM_GETCHECK, 0, 0) == BST_CHECKED;
    config.device_name = get_window_text_string(g_state.device_name_edit);
    if (config.device_name.empty()) {
        config.device_name = L"FyxCam " + instance_id;
    }

    try {
        config.validate();
        fyxcam::save_config_file(paths.config_file, config);
        g_state.display_names[instance_id]=config.device_name;
        InvalidateRect(g_state.instance_list,nullptr,FALSE);
        InvalidateRect(g_state.hwnd,nullptr,FALSE);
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
        MessageBoxW(g_state.hwnd, L"FyxCams.Capture.exe not found next to the controller.", L"FyxCam", MB_ICONERROR | MB_OK);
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
    const bool selected = !g_state.selected_instance.empty();
    const bool running = selected && is_instance_running(g_state.selected_instance);
    std::wstring signature=L"|"+g_state.selected_instance;
    for (const auto& id : g_state.instances) {
        signature+=L"|"+id;
        const auto it=g_state.processes.find(id);
        if (it!=g_state.processes.end()) signature+=it->second.exited?L"=E"+std::to_wstring(it->second.exit_code):L"=R"+std::to_wstring(it->second.process_id);
    }
    if (signature==g_state.status_signature) return;
    g_state.status_signature=std::move(signature);
    const HWND settings[] = {g_state.source_type, g_state.source_param, g_state.width_edit,
        g_state.height_edit, g_state.fps_edit, g_state.device_name_edit, g_state.adaptive_check,
        GetDlgItem(g_state.hwnd, IDC_BROWSE_SOURCE)};
    for (HWND control : settings) EnableWindow(control, selected);
    EnableWindow(g_state.preview_toggle, selected && !running);
    ShowWindow(GetDlgItem(g_state.hwnd, IDC_EMPTY_LIST), selected ? SW_HIDE : SW_SHOW);
    if (g_state.selected_instance.empty()) {
        set_text_if_changed(g_state.status_text, L"NO CAMERA SELECTED");
        set_text_if_changed(g_state.start_stop_button, L"Start camera");
        EnableWindow(g_state.start_stop_button, FALSE);
        EnableWindow(g_state.save_button, FALSE);
    } else {
        EnableWindow(g_state.save_button, TRUE);
        EnableWindow(g_state.start_stop_button, TRUE);
        const auto it = g_state.processes.find(g_state.selected_instance);
        if (running) {
            set_text_if_changed(g_state.status_text, L"RUNNING  /  PID " + std::to_wstring(it->second.process_id));
            set_text_if_changed(g_state.start_stop_button, L"Stop camera");
        } else {
            std::wstring text = L"STANDBY  /  READY TO START";
            if (it != g_state.processes.end() && it->second.exited) {
                text = it->second.exit_code == 0 ? L"STOPPED  /  CLEAN EXIT" : L"EXITED  /  CODE " + std::to_wstring(it->second.exit_code);
            }
            set_text_if_changed(g_state.status_text, text);
            set_text_if_changed(g_state.start_stop_button, L"Start camera");
        }
    }
    InvalidateRect(g_state.instance_list, nullptr, FALSE);
    const RECT header = inten::rect(0, 0, g_state.client_w, 86, g_state.dpi);
    InvalidateRect(g_state.hwnd, &header, FALSE);
    const RECT heading = inten::rect(g_state.center_x+14,130,g_state.center_w-28,27,g_state.dpi);
    InvalidateRect(g_state.hwnd, &heading, FALSE);
    InvalidateRect(g_state.status_text, nullptr, FALSE);
    InvalidateRect(g_state.start_stop_button, nullptr, FALSE);
}

void refresh_instance_list(const std::wstring& select_after) {
    g_state.instances = scan_instances();
    g_state.display_names.clear();
    g_state.status_signature.clear();
    SendMessageW(g_state.instance_list, LB_RESETCONTENT, 0, 0);
    int select_index = -1;
    for (size_t i = 0; i < g_state.instances.size(); ++i) {
        try {
            const auto config=fyxcam::load_config_file(fyxcam::resolve_app_paths(g_state.instances[i]).config_file);
            g_state.display_names[g_state.instances[i]]=config.device_name;
        } catch (...) { /* retain the instance id as the presentation fallback */ }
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
        stop_preview();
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
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != GetCurrentProcessId()) {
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
// The capture code is identical to what the capture process runs, so the
// preview shows exactly what the camera will carry.
fyxcam::controller::MemoryFrameWriter g_preview_writer;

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
        config.source.window.hwnd =
            param == g_state.picked_window_title ? g_state.picked_window_hwnd : 0;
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
        SetWindowTextW(g_state.preview_toggle, L"Start preview");
    }
    g_state.preview_error.clear();
    if (g_state.preview_surface) InvalidateRect(g_state.preview_surface, nullptr, FALSE);
}

void start_preview() {
    stop_preview();
    g_state.preview_error.clear();
    g_preview_writer.clear();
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

void apply_source_picker_selection(void*, const fyxcam::controller::SourcePickerSelection& selection) {
    g_state.applying_picker_selection = true;

    int type_index = 0;
    std::wstring param;
    switch (selection.type) {
    case fyxcam::CaptureSourceType::monitor:
        type_index = 0;
        param = std::to_wstring(selection.monitor_index);
        g_state.picked_window_hwnd = 0;
        g_state.picked_window_title.clear();
        break;
    case fyxcam::CaptureSourceType::window:
        type_index = 1;
        param = selection.window_title;
        g_state.picked_window_hwnd = selection.window_hwnd;
        g_state.picked_window_title = selection.window_title;
        break;
    case fyxcam::CaptureSourceType::webcam:
        type_index = 2;
        param = selection.webcam_name;
        g_state.picked_window_hwnd = 0;
        g_state.picked_window_title.clear();
        break;
    }

    SendMessageW(g_state.source_type, CB_SETCURSEL, type_index, 0);
    update_param_label_for_selection();
    populate_source_param_combo();
    SetWindowTextW(g_state.source_param, param.c_str());
    SendMessageW(g_state.source_param,CB_SETEDITSEL,0,MAKELPARAM(0,0));
    g_state.applying_picker_selection = false;
}

void browse_for_source() {
    // The picker may need the same webcam or window capture resources, so the
    // single-source preview is suspended while the picker is open.
    stop_preview();
    HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(g_state.hwnd, GWLP_HINSTANCE));
    if (!fyxcam::controller::open_source_picker(
            instance, g_state.hwnd, apply_source_picker_selection, nullptr)) {
        MessageBoxW(g_state.hwnd, L"Could not open the source picker.", L"FyxCam", MB_ICONERROR | MB_OK);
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
        L"  FyxCams.Install.exe --in-place\n"
        L"from an administrator terminal instead.",
        L"FyxCam first-run setup",
        MB_YESNO | MB_ICONINFORMATION);
    if (choice != IDYES) {
        return;
    }
    wchar_t module_path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module_path, MAX_PATH);
    std::wstring installer = std::filesystem::path(module_path).parent_path() / L"FyxCams.Install.exe";
    const HINSTANCE result = ShellExecuteW(nullptr, L"runas", installer.c_str(), L"--install", nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<intptr_t>(result) <= 32) {
        MessageBoxW(parent, L"Could not launch the installer. Run FyxCams.Install.exe --install as administrator.",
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
    g_state.tray.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
    wcscpy_s(g_state.tray.szTip, L"FyxCams");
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
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN, L"Open FyxCams");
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
// Camera Bank order is presentation-only: IDs, capture processes and editor state stay intact.
bool save_camera_order(const std::vector<std::wstring>& order) {
    const auto path = instances_root() / L"camera-order.txt";
    const auto temp = instances_root() / (L"camera-order-" + std::to_wstring(GetCurrentProcessId()) + L".tmp");
    std::wofstream out(temp, std::ios::trunc);
    for (const auto& id : order) out << id << L'\n';
    out.close();
    if (out && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    std::error_code ec;
    std::filesystem::remove(temp, ec);
    return false;
}

void move_camera(HWND list, int source, int insertion) {
    auto order = g_state.instances;
    if (source < 0 || source >= static_cast<int>(order.size()) || insertion < 0 || insertion > static_cast<int>(order.size())) return;
    if (insertion > source) --insertion;
    if (source == insertion) return;
    auto id = order[source];
    order.erase(order.begin() + source);
    order.insert(order.begin() + insertion, id);
    if (!save_camera_order(order)) {
        MessageBoxW(g_state.hwnd, L"Could not save the Camera Bank order.", L"FyxCams", MB_OK | MB_ICONWARNING);
        return;
    }
    const auto top = SendMessageW(list, LB_GETTOPINDEX, 0, 0);
    g_state.instances = std::move(order);
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < g_state.instances.size(); ++i) {
        SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(g_state.instances[i].c_str()));
        if (g_state.instances[i] == g_state.selected_instance)
            SendMessageW(list, LB_SETCURSEL, i, 0);
    }
    SendMessageW(list, LB_SETTOPINDEX, top, 0);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    update_status();
    InvalidateRect(list, nullptr, TRUE);
}

constexpr UINT_PTR BANK_DRAG_TIMER = 41;
void paint_list_item(const DRAWITEMSTRUCT& item);

int bank_destination() {
    return g_state.drag_insert - (g_state.drag_insert > g_state.drag_source ? 1 : 0);
}

// Render the provisional order independently of the native listbox. Only a
// successful drop changes the actual list, selection, or persisted order.
void paint_drag_bank(HWND list) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(list, &ps);
    RECT client{}; GetClientRect(list, &client);
    HDC buffer = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, client.right, client.bottom);
    if (!buffer || !bitmap) {
        if (buffer) DeleteDC(buffer);
        if (bitmap) DeleteObject(bitmap);
        EndPaint(list, &ps);
        return;
    }
    HGDIOBJ old = SelectObject(buffer, bitmap);
    inten::material_fill(buffer,client,inten::field,inten::Material::graphite);
    const int count = static_cast<int>(g_state.instances.size());
    const int height = static_cast<int>(SendMessageW(list, LB_GETITEMHEIGHT, 0, 0));
    const int top = static_cast<int>(SendMessageW(list, LB_GETTOPINDEX, 0, 0));
    const int destination = bank_destination();
    const int source = g_state.drag_source;
    // A subtle vacant slot marks where the floating card will land.
    int gap_y = (destination-top)*height;
    RECT gap{2,gap_y+2,client.right-2,gap_y+height-3};
    inten::clipped_panel(buffer,gap,inten::bloodglass,inten::rogue,inten::px(4,g_state.dpi));
    auto draw = [&](int i, int y) {
        if (y+height <= 0 || y >= client.bottom) return;
        DRAWITEMSTRUCT item{};
        item.CtlID=IDC_INSTANCE_LIST; item.itemID=i; item.hDC=buffer; item.hwndItem=list;
        item.rcItem={0,y,client.right,y+height};
        if (g_state.instances[i]==g_state.selected_instance) item.itemState=ODS_SELECTED;
        paint_list_item(item);
    };
    for (int i=0; i<count; ++i) {
        if (i==source) continue;
        draw(i,(i-top)*height+static_cast<int>(g_state.drag_offsets[i]));
    }
    // Draw the picked-up card last, above the sliding neighbors.
    const int y = static_cast<int>(g_state.drag_card_y);
    RECT shadow{3,y+3,client.right,y+height+2};
    inten::fill(buffer,shadow,inten::blackheart);
    draw(source,y);
    BitBlt(dc,0,0,client.right,client.bottom,buffer,0,0,SRCCOPY);
    SelectObject(buffer,old); DeleteObject(bitmap); DeleteDC(buffer);
    EndPaint(list,&ps);
}

void animate_bank(HWND list) {
    const auto now=GetTickCount64();
    const auto elapsed=std::min<ULONGLONG>(now-g_state.drag_last_frame,64);
    g_state.drag_last_frame=now;
    const double blend=1.0-std::pow(0.08,static_cast<double>(elapsed)/140.0);
    const int height=static_cast<int>(SendMessageW(list,LB_GETITEMHEIGHT,0,0));
    const int source=g_state.drag_source, dest=bank_destination();
    for (int i=0;i<static_cast<int>(g_state.drag_offsets.size());++i) {
        const double target=(i>source && i<=dest)?-height:(i<source && i>=dest)?height:0;
        auto& offset=g_state.drag_offsets[i];
        offset+=(target-offset)*blend;
        if (std::abs(target-offset)<0.5) offset=target;
    }
    InvalidateRect(list,nullptr,FALSE);
}
void clear_bank_drag(HWND list) {
    g_state.drag_source = g_state.drag_insert = -1;
    g_state.dragging = false;
    g_state.drag_offsets.clear();
    KillTimer(list, BANK_DRAG_TIMER);
    if (GetCapture() == list) ReleaseCapture();
    InvalidateRect(list, nullptr, FALSE);
}

void track_bank_drag(HWND list, POINT p, bool scroll) {
    RECT client{};
    GetClientRect(list, &client);
    const int count = static_cast<int>(g_state.instances.size());
    int top = static_cast<int>(SendMessageW(list, LB_GETTOPINDEX, 0, 0));
    if (scroll && GetTickCount64()-g_state.drag_last_scroll>=110) {
        g_state.drag_last_scroll=GetTickCount64();
        const int edge = inten::px(18, g_state.dpi);
        if (p.y < edge && top > 0) SendMessageW(list, LB_SETTOPINDEX, top - 1, 0);
        else if (p.y > client.bottom - edge && top + 1 < count) {
            RECT last{};
            SendMessageW(list, LB_GETITEMRECT, count - 1, reinterpret_cast<LPARAM>(&last));
            if (last.bottom > client.bottom) SendMessageW(list, LB_SETTOPINDEX, top + 1, 0);
        }
        top = static_cast<int>(SendMessageW(list, LB_GETTOPINDEX, 0, 0));
    }
    int insertion = count;
    for (int i = top; i < count; ++i) {
        RECT r{};
        if (SendMessageW(list, LB_GETITEMRECT, i, reinterpret_cast<LPARAM>(&r)) == LB_ERR) break;
        if (p.y < (r.top + r.bottom) / 2) { insertion = i; break; }
    }
    g_state.drag_insert = insertion;
    const int height=static_cast<int>(SendMessageW(list,LB_GETITEMHEIGHT,0,0));
    g_state.drag_card_y=std::clamp<int>(p.y-g_state.drag_grab_offset,0,std::max<int>(0,client.bottom-height));
    InvalidateRect(list, nullptr, FALSE);
}

LRESULT CALLBACK bank_drag_proc(HWND list, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR subclass, DWORD_PTR) {
    switch (msg) {
    case WM_PAINT:
        if (g_state.dragging) { paint_drag_bank(list); return 0; }
        break;
    case WM_ERASEBKGND:
        if (g_state.dragging) return 1;
        break;
    case WM_LBUTTONDOWN: {
        const auto hit = SendMessageW(list, LB_ITEMFROMPOINT, 0, lp);
        if (HIWORD(hit) || LOWORD(hit) >= g_state.instances.size()) break;
        SetFocus(list);
        g_state.drag_source = LOWORD(hit);
        g_state.drag_start = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        RECT item{}; SendMessageW(list,LB_GETITEMRECT,g_state.drag_source,reinterpret_cast<LPARAM>(&item));
        g_state.drag_grab_offset=g_state.drag_start.y-item.top;
        SetCapture(list);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g_state.drag_source >= 0) {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (!g_state.dragging && (std::abs(p.x - g_state.drag_start.x) >= GetSystemMetrics(SM_CXDRAG) ||
                std::abs(p.y - g_state.drag_start.y) >= GetSystemMetrics(SM_CYDRAG))) {
                g_state.dragging = true;
                g_state.drag_offsets.assign(g_state.instances.size(),0.0);
                g_state.drag_insert=g_state.drag_source;
                g_state.drag_last_frame=g_state.drag_last_scroll=GetTickCount64();
                SetTimer(list, BANK_DRAG_TIMER, 16, nullptr);
            }
            if (g_state.dragging) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
                track_bank_drag(list, p, false);
            }
            return 0;
        }
        break;
    case WM_TIMER:
        if (wp == BANK_DRAG_TIMER && g_state.dragging) {
            POINT p{}; GetCursorPos(&p); ScreenToClient(list, &p);
            track_bank_drag(list, p, true);
            animate_bank(list);
            return 0;
        }
        break;
    case WM_LBUTTONUP:
        if (g_state.drag_source >= 0) {
            const int source = g_state.drag_source;
            const bool dragging = g_state.dragging;
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            RECT r{}; GetClientRect(list, &r);
            if (dragging) track_bank_drag(list, p, false);
            const int insertion = g_state.drag_insert;
            clear_bank_drag(list);
            if (dragging) {
                if (PtInRect(&r, p)) move_camera(list, source, insertion);
            } else if (PtInRect(&r, p) && SendMessageW(list, LB_GETCURSEL, 0, 0) != source) {
                SendMessageW(list, LB_SETCURSEL, source, 0);
                SendMessageW(GetParent(list), WM_COMMAND, MAKEWPARAM(IDC_INSTANCE_LIST, LBN_SELCHANGE), reinterpret_cast<LPARAM>(list));
            }
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE && g_state.drag_source >= 0) { clear_bank_drag(list); return 0; }
        break;
    case WM_CANCELMODE:
    case WM_CAPTURECHANGED:
        if (g_state.drag_source >= 0) clear_bank_drag(list);
        break;
    case WM_NCDESTROY:
        clear_bank_drag(list);
        RemoveWindowSubclass(list, bank_drag_proc, subclass);
        break;
    }
    return DefSubclassProc(list, msg, wp, lp);
}

#include "controller_layout.inl"

// Paints the newest preview frame letterboxed into the owner-drawn surface,
// or a status line when no frame is available yet.
void paint_preview_surface(const DRAWITEMSTRUCT& item) {
    RECT rc = item.rcItem;
    HDC dc = item.hDC;
    inten::fill(dc,rc,inten::blackheart);

    std::vector<std::uint8_t> pixels;
    std::uint32_t w = 0;
    std::uint32_t h = 0;
    if (g_state.preview_active && g_preview_writer.grab_frame(pixels, w, h) && w && h) {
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
        inten::border(dc,rc,inten::relic);
        return;
    }

    const UINT dpi = g_state.dpi;
    const int cx = (rc.left + rc.right)/2, cy = (rc.top + rc.bottom)/2;
    const int cut = inten::px(15,dpi), inset = inten::px(9,dpi);
    for (int sign : {-1, 1}) {
        const int x = sign < 0 ? rc.left+inset : rc.right-inset-1;
        inten::line(dc,x,rc.top+inset,x-sign*cut,rc.top+inset,inten::relic);
        inten::line(dc,x,rc.top+inset,x,rc.top+inset+cut,inten::relic);
        inten::line(dc,x,rc.bottom-inset-1,x-sign*cut,rc.bottom-inset-1,inten::relic);
        inten::line(dc,x,rc.bottom-inset-1,x,rc.bottom-inset-1-cut,inten::relic);
    }
    if (g_state.logo) DrawIconEx(dc,cx-inten::px(24,dpi),cy-inten::px(51,dpi),g_state.logo,inten::px(48,dpi),inten::px(48,dpi),0,nullptr,DI_NORMAL);
    std::wstring text = L"PREVIEW STANDBY";
    if (!g_state.preview_error.empty()) {
        text = g_state.preview_error;
    } else if (g_state.preview_active) {
        text = L"WAITING FOR FRAMES";
    }
    RECT caption{rc.left+inset,cy+inten::px(5,dpi),rc.right-inset,rc.bottom-inset};
    inten::text(dc,text,caption,g_state.mono_font,g_state.preview_error.empty()?inten::ash:inten::danger,DT_CENTER|DT_WORDBREAK);
    inten::border(dc,rc,g_state.preview_active?inten::rebel:inten::seam);
}

void paint_list_item(const DRAWITEMSTRUCT& item) {
    const UINT dpi=g_state.dpi;
    if (item.itemID == static_cast<UINT>(-1) || item.itemID >= g_state.instances.size()) return;
    const auto& id=g_state.instances[item.itemID];
    const bool selected=(item.itemState & ODS_SELECTED)!=0;
    const bool running=is_instance_running(id);
    const bool held=g_state.dragging && g_state.drag_source==static_cast<int>(item.itemID);
    RECT rc=item.rcItem;
    inten::material_fill(item.hDC,rc,inten::field,inten::Material::graphite);
    rc.bottom-=inten::px(3,dpi);
    inten::clipped_panel(item.hDC,rc,held?inten::drag_tint:selected?inten::bloodglass:inten::panel,held?inten::rogue:selected?inten::relic:inten::seam,inten::px(4,dpi));
    if (held || selected) inten::fill(item.hDC,{rc.left,rc.top+inten::px(4,dpi),rc.left+inten::px(3,dpi),rc.bottom-inten::px(4,dpi)},inten::rogue);
    const int x=rc.left+inten::px(12,dpi), y=rc.top+inten::px(4,dpi);
    RECT name{x,y,rc.right-inten::px(held?58:10,dpi),y+inten::px(20,dpi)};
    if (held) {
        RECT badge{rc.right-inten::px(52,dpi),y,rc.right-inten::px(5,dpi),y+inten::px(20,dpi)};
        inten::text(item.hDC,L"HELD",badge,g_state.mono_font,inten::rogue,DT_RIGHT|DT_SINGLELINE|DT_VCENTER);
    }
    inten::text(item.hDC,display_name(id),name,g_state.font,inten::ivory);
    RECT dot{x,y+inten::px(24,dpi),x+inten::px(6,dpi),y+inten::px(30,dpi)};
    inten::fill(item.hDC,dot,running?inten::rogue:inten::offline);
    RECT status{x+inten::px(12,dpi),y+inten::px(20,dpi),rc.right-inten::px(10,dpi),rc.bottom};
    inten::text(item.hDC,(running?L"RUNNING  /  ":L"STANDBY  /  ")+id,status,g_state.mono_font,running?inten::rogue:inten::ash);
    if (item.itemState & ODS_FOCUS) inten::focus(item.hDC,rc,dpi);

}

void paint_combo_item(const DRAWITEMSTRUCT& item) {
    const bool selected=(item.itemState & ODS_SELECTED)!=0;
    const bool disabled=(item.itemState & ODS_DISABLED)!=0;
    inten::fill(item.hDC,item.rcItem,selected?inten::bloodglass:inten::field);
    if (item.itemID != static_cast<UINT>(-1)) {
        const LRESULT size=SendMessageW(item.hwndItem,CB_GETLBTEXTLEN,item.itemID,0);
        if (size != CB_ERR) {
            std::wstring s(static_cast<size_t>(size)+1,L'\0');
            SendMessageW(item.hwndItem,CB_GETLBTEXT,item.itemID,reinterpret_cast<LPARAM>(s.data()));
            s.resize(static_cast<size_t>(size));
            RECT r=item.rcItem; r.left+=inten::px(7,g_state.dpi);
            inten::text(item.hDC,s,r,g_state.font,disabled?inten::dim:inten::ivory);
        }
    }
    if (item.itemState & ODS_FOCUS) inten::focus(item.hDC,item.rcItem,g_state.dpi);
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_CREATE:
        g_state.hwnd=hwnd;
        g_state.dpi=GetDpiForWindow(hwnd);
        inten::caption(hwnd);
        if (HMENU menu=GetSystemMenu(hwnd,FALSE)) {
            AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
            AppendMenuW(menu,MF_STRING,IDM_SYSTEM_EXIT,L"Exit FyxCams");
        }
        build_controls(hwnd);
        refresh_instance_list(L"");
        SetTimer(hwnd, POLL_TIMER_ID, POLL_TIMER_MS, nullptr);
        SetTimer(hwnd, PREVIEW_TIMER_ID, PREVIEW_TIMER_MS, nullptr);
        return 0;

    case WM_SIZE:
        if (wparam != SIZE_MINIMIZED) layout_controls(hwnd);
        return 0;
    case WM_GETMINMAXINFO: {
        auto* info=reinterpret_cast<MINMAXINFO*>(lparam);
        const UINT dpi=GetDpiForWindow(hwnd);
        RECT size{0,0,inten::px(MIN_WIDTH,dpi),inten::px(MIN_HEIGHT,dpi)};
        AdjustWindowRectExForDpi(&size,WINDOW_STYLE,FALSE,0,dpi);
        info->ptMinTrackSize={size.right-size.left,size.bottom-size.top};
        return 0;
    }
    case WM_DPICHANGED: {
        g_state.dpi=HIWORD(wparam);
        release_fonts(); create_fonts(hwnd);
        const RECT* r=reinterpret_cast<const RECT*>(lparam);
        SetWindowPos(hwnd,nullptr,r->left,r->top,r->right-r->left,r->bottom-r->top,SWP_NOZORDER|SWP_NOACTIVATE);
        layout_controls(hwnd);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint_workspace(hwnd); return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLORBTN: {
        HWND child=reinterpret_cast<HWND>(lparam); HDC dc=reinterpret_cast<HDC>(wparam);
        if (child == g_state.status_text) {
            SetTextColor(dc,is_instance_running(g_state.selected_instance)?inten::rogue:inten::flare);
            SetBkMode(dc,TRANSPARENT);
            return reinterpret_cast<LRESULT>(inten::panel_brush());
        }
        return inten::control_color(message,dc,child);
    }
    case WM_MEASUREITEM: {
        auto* measure=reinterpret_cast<MEASUREITEMSTRUCT*>(lparam);
        if (measure->CtlType==ODT_LISTBOX) { measure->itemHeight=inten::px(48,g_state.dpi); return TRUE; }
        if (measure->CtlType==ODT_COMBOBOX) { measure->itemHeight=inten::px(30,g_state.dpi); return TRUE; }
        return FALSE;
    }

    case WM_DRAWITEM: {
        const auto* draw_item = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
        if (draw_item != nullptr && draw_item->CtlID == IDC_PREVIEW_SURFACE) {
            paint_preview_surface(*draw_item);
            return TRUE;
        }
        if (!draw_item) return FALSE;
        if (draw_item->CtlID==IDC_INSTANCE_LIST) { paint_list_item(*draw_item); return TRUE; }
        if (draw_item->CtlID==IDC_SOURCE_TYPE) { paint_combo_item(*draw_item); return TRUE; }
        if (draw_item->CtlType==ODT_BUTTON) {
            auto kind=inten::ButtonKind::secondary;
            if (draw_item->CtlID==IDC_NEW_INSTANCE || draw_item->CtlID==IDC_START_STOP) kind=inten::ButtonKind::primary;
            if (draw_item->CtlID==IDC_START_STOP && is_instance_running(g_state.selected_instance)) kind=inten::ButtonKind::stop;
            if (draw_item->CtlID==IDC_NEW_INSTANCE_MENU) kind=inten::ButtonKind::quiet;
            inten::draw_button(*draw_item,kind,g_state.font,g_state.dpi);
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
                    if (is_instance_running(g_state.selected_instance)) stop_preview();
                    else start_preview();
                }
            }
            return 0;
        }
        if (id == IDC_SOURCE_TYPE && notification == CBN_SELCHANGE) {
            if (!g_state.applying_picker_selection) {
                g_state.picked_window_hwnd = 0;
                g_state.picked_window_title.clear();
            }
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
        if (id == IDC_BROWSE_SOURCE) {
            browse_for_source();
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
        if (id == IDC_SOURCE_PARAM && notification == CBN_EDITCHANGE) {
            if (!g_state.applying_picker_selection) {
                g_state.picked_window_hwnd = 0;
                g_state.picked_window_title.clear();
            }
            return 0;
        }
        if (id == IDC_SOURCE_PARAM && notification == CBN_SELCHANGE) {
            if (!g_state.applying_picker_selection) {
                g_state.picked_window_hwnd = 0;
                g_state.picked_window_title.clear();
            }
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

    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0)==IDM_SYSTEM_EXIT) { DestroyWindow(hwnd); return 0; }
        break;

    case WM_CLOSE:
        // Close-to-tray: hide rather than exit. Exit happens via tray menu.
        fyxcam::controller::close_source_picker();
        stop_preview();
        ShowWindow(hwnd, SW_HIDE);
        return 0;

    case WM_DESTROY:
        g_state.exiting = true;
        fyxcam::controller::close_source_picker();
        stop_preview();
        stop_all_captures();
        tray_remove();
        KillTimer(hwnd, POLL_TIMER_ID);
        KillTimer(hwnd, PREVIEW_TIMER_ID);
        PostQuitMessage(0);
        return 0;
    case WM_NCDESTROY:
        release_fonts();
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    INITCOMMONCONTROLSEX controls{sizeof(controls),ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = instance;
    window_class.lpszClassName = kWindowClassName;
    window_class.hIcon = LoadIconW(instance,MAKEINTRESOURCEW(101));
    window_class.hIconSm = static_cast<HICON>(LoadImageW(instance,MAKEINTRESOURCEW(101),IMAGE_ICON,16,16,LR_SHARED));
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hbrBackground = inten::background_brush();
    if (!RegisterClassExW(&window_class)) {
        return 1;
    }

    const UINT dpi=GetDpiForSystem();
    RECT desired{0,0,inten::px(WINDOW_WIDTH,dpi),inten::px(WINDOW_HEIGHT,dpi)};
    AdjustWindowRectExForDpi(&desired,WINDOW_STYLE,FALSE,0,dpi);
    g_state.hwnd = CreateWindowExW(
        0, kWindowClassName, kWindowTitle,
        WINDOW_STYLE,
        CW_USEDEFAULT, CW_USEDEFAULT, desired.right-desired.left, desired.bottom-desired.top,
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
        if (fyxcam::controller::source_picker_process_message(message)) continue;
        if (IsWindowVisible(g_state.hwnd) && (message.hwnd==g_state.hwnd || IsChild(g_state.hwnd,message.hwnd)) &&
            IsDialogMessageW(g_state.hwnd,&message)) continue;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return static_cast<int>(message.wParam);
}
