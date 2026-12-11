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
// INTEN II presentation: native controls and GDI, without a managed runtime.

#include "fyxcam/common/config.hpp"
#include "fyxcam/common/instance.hpp"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/paths.hpp"
#include "fyxcam/transport/frame_transport.hpp"
#include "fyxcam/capture/capture_session.hpp"
#include "fyxcam/camera/camera_ids.h"

#include "memory_frame_writer.hpp"
#include "source_picker.hpp"
#include "inten_theme.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <windowsx.h>
#include <map>
#include <string>
#include <mutex>
#include <cstring>
#include <vector>

#include <windows.h>
#include <shellapi.h>
#include <uxtheme.h>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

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
constexpr int IDC_CAMERA_HELP = 123;
constexpr wchar_t kCameraHelpTitle[] = L"Camera missing from the list?";
constexpr wchar_t kCameraHelpText[] =
    L"After FyxCams shows LIVE, press Ctrl+R in the Discord desktop app to refresh its camera list. "
    L"If the camera still doesn’t appear, quit and reopen Discord or the app using the camera.";

constexpr int IDM_TRAY_OPEN = 200;
constexpr int IDM_TRAY_START = 201;
constexpr int IDM_TRAY_STOP = 202;
constexpr int IDM_TRAY_EXIT = 203;
constexpr int IDM_DELETE_INSTANCE = 204;
constexpr int IDM_OPEN_LOGS = 205;
constexpr int IDM_RELOAD_CONFIG = 206;
constexpr int IDM_MOVE_UP = 207;
constexpr int IDM_MOVE_DOWN = 208;
constexpr int IDM_CAMERA_SETUP = 209;
constexpr int IDM_ABOUT = 210;
constexpr UINT IDM_SYSTEM_EXIT = 0x1F10;
constexpr UINT IDM_SYSTEM_SETUP = 0x1F20;
constexpr UINT IDM_SYSTEM_ABOUT = 0x1F30;

constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT WM_SHOW_CONTROLLER = WM_APP + 2;
const UINT WM_TASKBAR_CREATED = RegisterWindowMessageW(L"TaskbarCreated");
constexpr UINT_PTR POLL_TIMER_ID = 1;
constexpr UINT POLL_TIMER_MS = 250;

constexpr int WINDOW_WIDTH = 1060;
constexpr int WINDOW_HEIGHT = 630;
constexpr int MIN_WIDTH = 920;
constexpr int MIN_HEIGHT = 600;
constexpr DWORD WINDOW_STYLE = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
constexpr wchar_t kWindowClassName[] = L"FyxCamControllerWindow";
constexpr wchar_t kWindowTitle[] = L"FyxCams  |  INTEN II";

// ---------------------------------------------------------------------------
// Per-instance process tracking
// ---------------------------------------------------------------------------
struct TrackedProcess {
    HANDLE process_handle = nullptr;
    HANDLE stop_event = nullptr;
    DWORD process_id = 0;
    DWORD exit_code = 0;
    ULONGLONG stop_deadline = 0;
    bool force_requested = false;
    bool was_live = false;
    fyxcam::transport::TransportIdentity identity;
    std::unique_ptr<fyxcam::transport::IFrameTransportReader> reader;
    std::optional<fyxcam::VideoFormat> live_format;
};

struct EditorFields {
    int source_type = -1;
    std::wstring source;
    std::wstring width;
    std::wstring height;
    std::wstring fps;
    std::wstring device_name;
    bool adaptive = false;
    std::wstring monitor_device;
    std::uintptr_t window_handle = 0;
    bool operator==(const EditorFields&) const = default;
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
    HWND camera_help_tip = nullptr;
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
    bool tray_version4 = false;
    bool tray_explained = false;
    int drag_source = -1;
    int drag_insert = -1;
    POINT drag_start{};
    bool dragging = false;
    bool animate_drag = true;
    std::vector<double> drag_offsets;
    double drag_card_y = 0;
    int drag_grab_offset = 0;
    ULONGLONG drag_last_scroll = 0;
    ULONGLONG drag_last_frame = 0;
    std::vector<std::wstring> instances;
    std::map<std::wstring,std::wstring> display_names;
    std::wstring selected_instance;
    std::optional<EditorFields> saved_fields;
    bool config_load_failed = false;
    std::wstring status_signature;
    std::map<std::wstring, TrackedProcess> processes;
    bool exiting = false;
    HANDLE capture_job = nullptr;
    HANDLE installer_process = nullptr;
    std::unique_ptr<fyxcam::capture::ICaptureSession> preview_session;
    HWND preview_surface = nullptr;
    HWND preview_toggle = nullptr;
    bool preview_active = false;
    std::wstring preview_error;
    std::uintptr_t picked_window_hwnd = 0;
    std::wstring picked_window_title;
    std::wstring picked_monitor_index;
    std::wstring picked_monitor_name;
    std::vector<std::wstring> monitor_names;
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
void update_status();
void move_camera(HWND list, int source, int insertion);
bool ensure_media_source(HWND parent);
void poll_install();
void offer_elevated_install(HWND parent);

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
        auto id = entry.path().filename().wstring();
        if (fyxcam::is_valid_instance_id(id) && std::filesystem::exists(entry.path() / L"config.json", ec)) {
            result.push_back(std::move(id));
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

std::uint32_t parse_number(std::wstring_view text, std::uint32_t minimum, std::uint32_t maximum, const char* message) {
    std::uint64_t value = 0;
    if (text.empty()) throw fyxcam::ConfigError(message);
    for (wchar_t digit : text) {
        if (digit < L'0' || digit > L'9') throw fyxcam::ConfigError(message);
        value = value * 10 + (digit - L'0');
        if (value > maximum) throw fyxcam::ConfigError(message);
    }
    if (value < minimum) throw fyxcam::ConfigError(message);
    return static_cast<std::uint32_t>(value);
}

EditorFields read_editor() {
    EditorFields fields{
        static_cast<int>(SendMessageW(g_state.source_type, CB_GETCURSEL, 0, 0)),
        get_window_text_string(g_state.source_param),
        get_window_text_string(g_state.width_edit),
        get_window_text_string(g_state.height_edit),
        get_window_text_string(g_state.fps_edit),
        get_window_text_string(g_state.device_name_edit),
        SendMessageW(g_state.adaptive_check, BM_GETCHECK, 0, 0) == BST_CHECKED,
    };
    if (fields.source_type == 0 && fields.source == g_state.picked_monitor_index) fields.monitor_device = g_state.picked_monitor_name;
    if (fields.source_type == 1 && fields.source == g_state.picked_window_title) fields.window_handle = g_state.picked_window_hwnd;
    return fields;
}

bool editor_dirty() {
    return g_state.saved_fields && read_editor() != *g_state.saved_fields;
}

bool confirm_discard() {
    return !editor_dirty() || MessageBoxW(g_state.hwnd, L"Discard the unsaved changes to this camera?",
        L"FyxCams", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
}

void apply_editor_source(fyxcam::CaptureSourceConfig& source, const EditorFields& editor) {
    switch (editor.source_type) {
    case 0:
        source.type = fyxcam::CaptureSourceType::monitor;
        source.monitor.index = parse_number(editor.source, 0, (std::numeric_limits<std::uint32_t>::max)(),
                                            "Enter a zero-based monitor index or select a display in Browse.");
        source.monitor.device_name = editor.monitor_device;
        break;
    case 1:
        source.type = fyxcam::CaptureSourceType::window;
        if (source.window.title_hint != editor.source) source.window.process_name.clear();
        source.window.title_hint = editor.source;
        source.window.hwnd = editor.window_handle;
        if (editor.source.find_first_not_of(L" \t\r\n") == std::wstring::npos && source.window.hwnd == 0) {
            throw fyxcam::ConfigError("Enter a window title or select a window in Browse.");
        }
        break;
    case 2:
        source.type = fyxcam::CaptureSourceType::webcam;
        source.webcam.device_name_filter = editor.source;
        break;
    default:
        throw fyxcam::ConfigError("Select a source type.");
    }
}

// ---------------------------------------------------------------------------
// Config <-> UI fields
// ---------------------------------------------------------------------------
void load_fields(const std::wstring& instance_id) {
    g_state.saved_fields.reset();
    g_state.config_load_failed = false;
    g_state.picked_window_hwnd = 0;
    g_state.picked_window_title.clear();
    g_state.picked_monitor_index.clear();
    g_state.picked_monitor_name.clear();
    fyxcam::InstanceConfig config;
    try {
        config = fyxcam::load_config_file(fyxcam::resolve_app_paths(instance_id).config_file);
        if (config.instance_id != instance_id) throw fyxcam::ConfigError("instanceId does not match the folder.");
    } catch (const std::exception&) {
        g_state.config_load_failed = true;
        SendMessageW(g_state.source_type, CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
        SendMessageW(g_state.source_param, CB_RESETCONTENT, 0, 0);
        for (HWND field : {g_state.source_param, g_state.width_edit, g_state.height_edit,
                           g_state.fps_edit, g_state.device_name_edit}) {
            SetWindowTextW(field, L"");
        }
        SendMessageW(g_state.adaptive_check, BM_SETCHECK, BST_UNCHECKED, 0);
        return;
    }

    int type_index = 0;
    std::wstring param;
    std::wstring param_label;
    switch (config.source.type) {
    case fyxcam::CaptureSourceType::monitor:
        type_index = 0;
        param = std::to_wstring(config.source.monitor.index);
        g_state.picked_monitor_index = param;
        g_state.picked_monitor_name = config.source.monitor.device_name;
        param_label = L"Monitor index:";
        break;
    case fyxcam::CaptureSourceType::window:
        type_index = 1;
        param = config.source.window.title_hint;
        g_state.picked_window_title = param;
        g_state.picked_window_hwnd = config.source.window.hwnd;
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
    g_state.saved_fields = read_editor();
}

bool save_fields(const std::wstring& instance_id) {
    try {
        const auto paths = fyxcam::resolve_app_paths(instance_id);
        auto config = fyxcam::load_config_file(paths.config_file);
        if (config.instance_id != instance_id) throw fyxcam::ConfigError("instanceId does not match the camera folder.");
        const auto editor = read_editor();
        apply_editor_source(config.source, editor);
        config.output.width = parse_number(editor.width, 320, 7680, "Enter a width from 320 to 7680 pixels.");
        config.output.height = parse_number(editor.height, 240, 4320, "Enter a height from 240 to 4320 pixels.");
        config.output.fps = parse_number(editor.fps, 1, 120, "Enter a frame rate from 1 to 120 FPS.");
        config.output.adaptive = editor.adaptive;
        config.device_name = editor.device_name;
        if (config.device_name.find_first_not_of(L" \t\r\n") == std::wstring::npos) {
            throw fyxcam::ConfigError("Enter a virtual camera name.");
        }
        for (const auto& [id, name] : g_state.display_names) {
            if (id != instance_id && CompareStringOrdinal(name.c_str(), -1, config.device_name.c_str(), -1,
                                                          TRUE) == CSTR_EQUAL) {
                throw fyxcam::ConfigError("That virtual camera name is already used in the Camera Bank.");
            }
        }
        fyxcam::save_config_file(paths.config_file, config);
        g_state.saved_fields = editor;
        g_state.display_names[instance_id] = config.device_name;
        g_state.status_signature.clear();
        update_status();
        return true;
    } catch (const std::exception& error) {
        MessageBoxA(g_state.hwnd, error.what(), "FyxCams could not save this camera", MB_ICONWARNING | MB_OK);
        return false;
    }
}

// ---------------------------------------------------------------------------
// Capture process management
// ---------------------------------------------------------------------------
bool is_instance_running(const std::wstring& instance_id) {
    const auto it = g_state.processes.find(instance_id);
    return it != g_state.processes.end() && it->second.process_handle != nullptr;
}

std::wstring capture_state_label(const TrackedProcess& tracked) {
    if (tracked.process_handle) {
        if (tracked.stop_deadline != 0) return L"STOPPING";
        if (tracked.live_format) return L"LIVE";
        return tracked.was_live ? L"SIGNAL LOST" : L"STARTING";
    }
    if (tracked.force_requested) return L"FORCED STOP";
    if (tracked.exit_code == static_cast<DWORD>(fyxcam::capture::CaptureExitCode::source_lost)) return L"SOURCE LOST";
    return tracked.exit_code == 0 ? L"STOPPED" : L"FAILED";
}

void poll_processes() {
    const auto now = GetTickCount64();
    for (auto& [id, tracked] : g_state.processes) {
        if (!tracked.process_handle) continue;
        if (WaitForSingleObject(tracked.process_handle, 0) == WAIT_OBJECT_0) {
            GetExitCodeProcess(tracked.process_handle, &tracked.exit_code);
            CloseHandle(tracked.process_handle);
            CloseHandle(tracked.stop_event);
            tracked.process_handle = nullptr;
            tracked.stop_event = nullptr;
            tracked.reader.reset();
            tracked.live_format.reset();
            continue;
        }
        if (tracked.stop_deadline != 0) {
            if (now >= tracked.stop_deadline && !tracked.force_requested) {
                tracked.force_requested = TerminateProcess(tracked.process_handle, 1) != FALSE;
            }
            continue;
        }
        if (!tracked.reader) {
            std::wstring error;
            auto reader = fyxcam::transport::open_file_backed_reader(tracked.identity, error);
            if (reader && reader->camera_status().writer_process_id == tracked.process_id) {
                tracked.reader = std::move(reader);
            }
        }
        if (tracked.reader) {
            const auto status = tracked.reader->camera_status();
            const bool live = status.registered && status.format.valid() && tracked.reader->writer_alive() &&
                tracked.reader->state() == fyxcam::transport::TransportState::live && tracked.reader->last_frame_index() > 0;
            tracked.live_format = live ? std::optional{status.format} : std::nullopt;
            tracked.was_live |= live;
        }
    }
}

void start_capture(const std::wstring& instance_id) {
    if (g_state.exiting || g_state.installer_process || is_instance_running(instance_id) ||
        g_state.config_load_failed || !save_fields(instance_id) || !ensure_media_source(g_state.hwnd)) return;

    const auto exe = capture_exe_path();
    std::error_code error;
    if (!std::filesystem::is_regular_file(exe, error)) {
        MessageBoxW(g_state.hwnd, L"FyxCams.Capture.exe could not be found beside the controller.",
                    L"FyxCams", MB_ICONERROR | MB_OK);
        return;
    }
    if (!g_state.capture_job) {
        MessageBoxW(g_state.hwnd, L"Windows could not create the job that owns FyxCams capture processes.",
                    L"FyxCams", MB_ICONERROR | MB_OK);
        return;
    }

    TrackedProcess tracked;
    try {
        tracked.identity = fyxcam::transport::make_transport_identity(fyxcam::resolve_app_paths(instance_id), instance_id);
    } catch (const std::exception& details) {
        MessageBoxA(g_state.hwnd, details.what(), "FyxCams could not open the transport", MB_ICONERROR | MB_OK);
        return;
    }

    // Only this child observes the signal, even if a CLI capture with the
    // same instance ID is running or the user stops while the child starts.
    const std::wstring event_name = stop_event_name(instance_id) + L"." +
        std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    std::wstring command = L"\"" + exe.wstring() + L"\" --instance " + instance_id +
        L" --camera --controller-stop-event " + event_name;
    auto& slot = g_state.processes.try_emplace(instance_id).first->second;
    stop_preview();
    tracked.stop_event = CreateEventW(nullptr, TRUE, FALSE, event_name.c_str());
    if (!tracked.stop_event) {
        MessageBoxW(g_state.hwnd, L"Windows could not create a stop signal for this camera.", L"FyxCams", MB_ICONERROR | MB_OK);
        return;
    }
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    const bool created = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE,
                                        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &process) != FALSE;
    if (!created || !AssignProcessToJobObject(g_state.capture_job, process.hProcess) ||
        ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        const DWORD code = GetLastError();
        if (created) {
            TerminateProcess(process.hProcess, 1);
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
        }
        CloseHandle(tracked.stop_event);
        const auto message = fyxcam::hresult_message(HRESULT_FROM_WIN32(code), L"Starting the capture process");
        MessageBoxW(g_state.hwnd, message.c_str(), L"FyxCams", MB_ICONERROR | MB_OK);
        return;
    }
    CloseHandle(process.hThread);
    tracked.process_handle = process.hProcess;
    tracked.process_id = process.dwProcessId;
    slot = std::move(tracked);
    SetTimer(g_state.hwnd, POLL_TIMER_ID, POLL_TIMER_MS, nullptr);
}

void stop_capture(const std::wstring& instance_id) {
    auto it = g_state.processes.find(instance_id);
    if (it == g_state.processes.end() || !it->second.process_handle || it->second.stop_deadline != 0) return;
    SetEvent(it->second.stop_event);
    it->second.stop_deadline = GetTickCount64() + 6000;
}

bool captures_active() {
    return std::any_of(g_state.processes.begin(), g_state.processes.end(),
        [](const auto& entry) { return entry.second.process_handle != nullptr; });
}

void request_exit() {
    if (g_state.exiting || !confirm_discard()) return;
    fyxcam::controller::close_source_picker();
    stop_preview();
    g_state.exiting = true;
    for (const auto& [id, tracked] : g_state.processes) stop_capture(id);
    if (captures_active()) {
        ShowWindow(g_state.hwnd, SW_SHOW);
        update_status();
    } else {
        DestroyWindow(g_state.hwnd);
    }
}

// ---------------------------------------------------------------------------
// UI updates
// ---------------------------------------------------------------------------
void update_status() {
    const bool selected = !g_state.selected_instance.empty();
    const bool running = selected && is_instance_running(g_state.selected_instance);
    const bool editable = selected && !g_state.exiting && !g_state.config_load_failed;
    const auto active = g_state.processes.find(g_state.selected_instance);
    const bool stopping = running && active->second.stop_deadline != 0;
    std::wstring signature = g_state.selected_instance + (g_state.exiting ? L"|exit" : L"") +
        (g_state.config_load_failed ? L"|config" : L"") + (editor_dirty() ? L"|dirty" : L"") +
        (g_state.installer_process ? L"|install" : L"");
    for (const auto& id : g_state.instances) {
        signature += L"|" + id;
        const auto it = g_state.processes.find(id);
        if (it != g_state.processes.end()) signature += L"=" + capture_state_label(it->second);
    }
    if (signature==g_state.status_signature) return;
    g_state.status_signature=std::move(signature);
    const HWND settings[] = {g_state.source_type, g_state.source_param, g_state.width_edit,
        g_state.height_edit, g_state.fps_edit, g_state.device_name_edit, g_state.adaptive_check,
        GetDlgItem(g_state.hwnd, IDC_BROWSE_SOURCE)};
    for (HWND control : settings) EnableWindow(control, editable);
    EnableWindow(g_state.preview_toggle, editable && !running);
    EnableWindow(GetDlgItem(g_state.hwnd, IDC_NEW_INSTANCE), !g_state.exiting);
    EnableWindow(GetDlgItem(g_state.hwnd, IDC_NEW_INSTANCE_MENU), selected && !g_state.exiting);
    ShowWindow(GetDlgItem(g_state.hwnd, IDC_EMPTY_LIST), selected ? SW_HIDE : SW_SHOW);
    if (g_state.selected_instance.empty()) {
        set_text_if_changed(g_state.status_text, L"NO CAMERA SELECTED");
        set_text_if_changed(g_state.start_stop_button, L"Start camera");
        EnableWindow(g_state.start_stop_button, FALSE);
        EnableWindow(g_state.save_button, FALSE);
    } else {
        EnableWindow(g_state.save_button, editable);
        EnableWindow(g_state.start_stop_button, (running && !stopping && !g_state.exiting) ||
                     (editable && !running && !g_state.installer_process));
        set_text_if_changed(g_state.start_stop_button, stopping ? L"Stopping..." : running ? L"Stop camera" : L"Start camera");
        std::wstring status = L"STANDBY";
        if (active != g_state.processes.end()) {
            status = capture_state_label(active->second);
            const auto& format = active->second.live_format;
            if (format && !stopping) {
                status += L"  /  " + std::to_wstring(format->width) + L"x" + std::to_wstring(format->height) +
                    L" @ " + std::to_wstring(format->fps_numerator) + L" FPS";
            } else if (!running && active->second.exit_code != 0) {
                status += L"  /  SEE CAMERA LOGS";
            }
        }
        if (g_state.config_load_failed && !running) status = L"CONFIG NEEDS REPAIR";
        set_text_if_changed(g_state.status_text, status);
    }
    InvalidateRect(g_state.instance_list, nullptr, FALSE);
    const RECT header = inten::rect(0, 0, g_state.client_w, 86, g_state.dpi);
    InvalidateRect(g_state.hwnd, &header, FALSE);
    const RECT heading = inten::rect(g_state.center_x+14,130,g_state.center_w-28,27,g_state.dpi);
    InvalidateRect(g_state.hwnd, &heading, FALSE);
    InvalidateRect(g_state.status_text, nullptr, FALSE);
    InvalidateRect(g_state.start_stop_button, nullptr, FALSE);
    InvalidateRect(g_state.preview_surface, nullptr, FALSE);
    InvalidateRect(g_state.hwnd, nullptr, FALSE);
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
        g_state.saved_fields.reset();
        g_state.config_load_failed = false;
    }
    update_status();
}

void delete_selected_instance() {
    if (g_state.selected_instance.empty() || g_state.exiting || is_instance_running(g_state.selected_instance)) return;
    const std::wstring instance_id = g_state.selected_instance;
    const std::wstring prompt = L"Delete " + display_name(instance_id) + L" (" + instance_id +
        L")? This permanently removes its configuration and logs.";
    if (MessageBoxW(g_state.hwnd, prompt.c_str(), L"FyxCams",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    const auto paths = fyxcam::resolve_app_paths(instance_id);
    const auto identity = fyxcam::transport::make_transport_identity(paths, instance_id);
    std::wstring reader_error;
    auto reader = fyxcam::transport::open_file_backed_reader(identity, reader_error);
    if (reader && reader->writer_alive() && reader->state() != fyxcam::transport::TransportState::stopped) {
        MessageBoxW(g_state.hwnd, L"Stop the external capture for this camera before deleting it.",
                    L"FyxCams", MB_ICONWARNING | MB_OK);
        return;
    }
    reader.reset();
    stop_preview();
    std::error_code ec;
    std::filesystem::remove_all(paths.instance_root, ec);
    if (ec) {
        MessageBoxW(g_state.hwnd, L"Windows could not fully remove the camera folder.",
                    L"FyxCams", MB_ICONWARNING | MB_OK);
        refresh_instance_list(instance_id);
        return;
    }
    std::filesystem::remove(identity.backing_file, ec);

    g_state.processes.erase(instance_id);
    g_state.selected_instance.clear();
    refresh_instance_list(L"");
}

void open_selected_folder(bool logs) {
    if (g_state.selected_instance.empty()) return;
    const auto paths = fyxcam::resolve_app_paths(g_state.selected_instance);
    std::error_code ec;
    const auto& target = logs && std::filesystem::is_directory(paths.log_dir, ec) ? paths.log_dir : paths.instance_root;
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(g_state.hwnd, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) {
        MessageBoxW(g_state.hwnd, target.c_str(), L"FyxCams camera folder", MB_ICONINFORMATION | MB_OK);
    }
}

void show_camera_menu(POINT position) {
    if (g_state.selected_instance.empty() || g_state.exiting) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    const auto selected = SendMessageW(g_state.instance_list, LB_GETCURSEL, 0, 0);
    AppendMenuW(menu, MF_STRING | (selected > 0 ? 0 : MF_GRAYED), IDM_MOVE_UP, L"Move up");
    AppendMenuW(menu, MF_STRING | (selected >= 0 && selected + 1 < static_cast<LRESULT>(g_state.instances.size()) ? 0 : MF_GRAYED),
                IDM_MOVE_DOWN, L"Move down");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_OPEN_LOGS, g_state.config_load_failed ? L"Open camera folder" : L"Open camera logs");
    AppendMenuW(menu, MF_STRING, IDM_RELOAD_CONFIG, L"Reload camera settings");
    AppendMenuW(menu, MF_STRING | (is_instance_running(g_state.selected_instance) ? MF_GRAYED : 0),
                IDM_DELETE_INSTANCE, L"Delete selected camera...");
    TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
                   position.x, position.y, 0, g_state.hwnd, nullptr);
    DestroyMenu(menu);
}

void create_new_instance() {
    if (g_state.exiting || !confirm_discard()) return;
    try {
        std::filesystem::create_directories(instances_root());
        for (int n = 1; n < 100; ++n) {
            const auto candidate = L"cam" + std::to_wstring(n);
            const auto paths = fyxcam::resolve_app_paths(candidate);
            if (!std::filesystem::create_directory(paths.instance_root)) continue;
            auto config = fyxcam::InstanceConfig::make_default(candidate);
            config.device_name = L"FyxCam #" + std::to_wstring(n);
            try {
                fyxcam::save_config_file(paths.config_file, config, fyxcam::ConfigWriteMode::create_new);
            } catch (...) {
                std::error_code cleanup_error;
                std::filesystem::remove(paths.instance_root, cleanup_error);
                throw;
            }
            stop_preview();
            refresh_instance_list(candidate);
            return;
        }
        MessageBoxW(g_state.hwnd, L"All 99 camera IDs are in use.", L"FyxCams", MB_ICONWARNING | MB_OK);
    } catch (const std::exception& error) {
        MessageBoxA(g_state.hwnd, error.what(), "FyxCams could not create a camera", MB_ICONERROR | MB_OK);
    }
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
    std::wstring device_name;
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
            entry.device_name = info.szDevice;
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
fyxcam::controller::MemoryFrameWriter g_preview_writer;

fyxcam::InstanceConfig build_preview_config() {
    auto config = fyxcam::load_config_file(fyxcam::resolve_app_paths(g_state.selected_instance).config_file);
    apply_editor_source(config.source, read_editor());
    // Small and slow: enough to judge framing, cheap enough to run open.
    config.output = {480, 270, 10, fyxcam::PixelFormat::bgra32, false};
    return config;
}

void stop_preview() {
    KillTimer(g_state.hwnd, PREVIEW_TIMER_ID);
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
    if (g_state.selected_instance.empty() || g_state.config_load_failed || g_state.exiting ||
        is_instance_running(g_state.selected_instance)) return;
    g_preview_writer.clear();
    try {
        const auto config = build_preview_config();
        std::wstring error;
        auto session = fyxcam::capture::create_capture_session(config, g_preview_writer, error);
        if (!session) {
            g_state.preview_error = error.empty() ? L"Preview unavailable" : error;
        } else if (const HRESULT result = session->start(); FAILED(result)) {
            g_state.preview_error = session->last_error();
            if (g_state.preview_error.empty()) g_state.preview_error = fyxcam::hresult_message(result, L"Starting preview");
        } else {
            g_state.preview_session = std::move(session);
            g_state.preview_active = true;
            SetWindowTextW(g_state.preview_toggle, L"Stop preview");
            SetTimer(g_state.hwnd, PREVIEW_TIMER_ID, PREVIEW_TIMER_MS, nullptr);
        }
    } catch (const std::exception& error) {
        const std::string detail = error.what();
        g_state.preview_error.assign(detail.begin(), detail.end());
    }
    InvalidateRect(g_state.preview_surface, nullptr, FALSE);
}

// Populates the source parameter combo with real, currently available
// sources for the selected type. The combo stays editable for custom input.
void populate_source_param_combo() {
    SendMessageW(g_state.source_param, CB_RESETCONTENT, 0, 0);
    g_state.monitor_names.clear();
    const int type_index = static_cast<int>(SendMessageW(g_state.source_type, CB_GETCURSEL, 0, 0));
    if (type_index == 0) {
        for (const auto& monitor : enumerate_monitors()) {
            SendMessageW(g_state.source_param, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(monitor.label.c_str()));
            g_state.monitor_names.push_back(monitor.device_name);
        }
    } else if (type_index == 1) {
        for (const auto& title : enumerate_window_titles()) {
            SendMessageW(g_state.source_param, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(title.c_str()));
        }
    } else if (type_index == 2) {
        for (const auto& name : fyxcam::capture::enumerate_webcam_devices()) {
            SendMessageW(g_state.source_param, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name.c_str()));
        }
    }
}

void apply_source_picker_selection(void*, const fyxcam::controller::SourcePickerSelection& selection) {
    g_state.applying_picker_selection = true;
    g_state.picked_monitor_index.clear();
    g_state.picked_monitor_name.clear();

    int type_index = 0;
    std::wstring param;
    switch (selection.type) {
    case fyxcam::CaptureSourceType::monitor:
        type_index = 0;
        param = std::to_wstring(selection.monitor_index);
        g_state.picked_monitor_index = param;
        g_state.picked_monitor_name = selection.monitor_device_name;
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
    update_status();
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
std::wstring registration_issue() {
    wchar_t clsid[39]{};
    StringFromGUID2(CLSID_FyxCamMediaSourceActivate, clsid, static_cast<int>(std::size(clsid)));
    const std::wstring key = L"SOFTWARE\\Classes\\CLSID\\" + std::wstring(clsid) + L"\\InProcServer32";
    constexpr DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_SUBKEY_WOW6464KEY;
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), nullptr, flags, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
        bytes <= sizeof(wchar_t)) {
        return L"The FyxCams media source is missing from machine-wide camera registration.";
    }
    std::vector<wchar_t> path(bytes / sizeof(wchar_t) + 1, L'\0');
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.c_str(), nullptr, flags, nullptr, path.data(), &bytes) != ERROR_SUCCESS) {
        return L"Windows could not read the registered FyxCams media source path.";
    }
    const std::filesystem::path source(path.data());
    const DWORD attrs = GetFileAttributesW(source.c_str());
    if (!source.is_absolute() || _wcsicmp(source.extension().c_str(), L".dll") != 0 ||
        attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE))) {
        return L"The registered media source is unavailable.\n\n" + source.wstring();
    }
    return {};
}

void offer_elevated_install(HWND parent) {
    if (g_state.installer_process || g_state.exiting) return;
    if (captures_active()) {
        MessageBoxW(parent, L"Stop all FyxCams cameras before changing camera registration.", L"Camera setup", MB_ICONINFORMATION);
        return;
    }
    constexpr int standard = 500;
    constexpr int portable = 501;
    const TASKDIALOG_BUTTON buttons[] = {
        {standard, L"Standard setup\nCopy the media source to Program Files\\FyxCam and register it."},
        {portable, L"Portable setup\nRegister the media source in the current folder."},
    };
    std::wstring details = registration_issue();
    if (details.empty()) details = L"The registered media source file is present.";
    details += L"\n\nBoth setup options require administrator approval. For portable setup, keep the folder outside "
               L"cloud sync and unregister before moving it.";
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = parent;
    dialog.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION;
    dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    dialog.pszWindowTitle = L"FyxCams camera setup";
    dialog.pszMainInstruction = L"Set up virtual camera output";
    dialog.pszContent = details.c_str();
    dialog.cButtons = static_cast<UINT>(std::size(buttons));
    dialog.pButtons = buttons;
    dialog.nDefaultButton = IDCANCEL;

    int choice = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&dialog, &choice, nullptr, nullptr))) {
        MessageBoxW(parent, L"Run FyxCams.Install.exe beside the controller from an administrator terminal. "
                    L"Use --install for standard setup or --in-place for portable setup.", L"Camera setup", MB_ICONINFORMATION);
        return;
    }
    if (choice != standard && choice != portable) return;

    const auto installer = capture_exe_path().parent_path() / L"FyxCams.Install.exe";
    SHELLEXECUTEINFOW shell{};
    shell.cbSize = sizeof(shell);
    shell.fMask = SEE_MASK_NOCLOSEPROCESS;
    shell.hwnd = parent;
    shell.lpVerb = L"runas";
    shell.lpFile = installer.c_str();
    shell.lpParameters = choice == portable ? L"--in-place" : L"--install";
    shell.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&shell) || !shell.hProcess) {
        const auto error = GetLastError();
        const auto message = error == ERROR_CANCELLED ? L"Administrator approval was cancelled." :
            fyxcam::hresult_message(HRESULT_FROM_WIN32(error), L"Launching the FyxCams installer");
        MessageBoxW(parent, message.c_str(), L"Camera setup", MB_ICONINFORMATION);
        return;
    }
    g_state.installer_process = shell.hProcess;
    SetTimer(g_state.hwnd, POLL_TIMER_ID, POLL_TIMER_MS, nullptr);
    update_status();
}

bool ensure_media_source(HWND parent) {
    if (registration_issue().empty()) return true;
    offer_elevated_install(parent);
    return false;
}

void poll_install() {
    if (!g_state.installer_process || WaitForSingleObject(g_state.installer_process, 0) != WAIT_OBJECT_0) return;
    DWORD result = 1;
    GetExitCodeProcess(g_state.installer_process, &result);
    CloseHandle(g_state.installer_process);
    g_state.installer_process = nullptr;
    std::wstring details = registration_issue();
    if (result != 0) {
        details = L"Installer exited with code " + std::to_wstring(result) +
            L". Run it in an administrator terminal to see the error.\n\n" + details;
    } else if (details.empty()) {
        details = L"Windows can find the registered media source. Select Start camera to start the selected camera.";
    }
    MessageBoxW(g_state.hwnd, details.c_str(), L"FyxCams camera setup",
                MB_OK | (result == 0 ? MB_ICONINFORMATION : MB_ICONWARNING));
}

// ---------------------------------------------------------------------------
// Tray
// ---------------------------------------------------------------------------
#include "tray_menu.inl"

void tray_add() {
    g_state.tray.cbSize = sizeof(g_state.tray);
    g_state.tray.hWnd = g_state.hwnd;
    g_state.tray.uID = 1;
    g_state.tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    g_state.tray.uCallbackMessage = WM_TRAYICON;
    g_state.tray.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
    wcscpy_s(g_state.tray.szTip, L"FyxCams");
    g_state.tray_added = Shell_NotifyIconW(NIM_ADD, &g_state.tray) != FALSE;
    g_state.tray.uVersion = NOTIFYICON_VERSION_4;
    g_state.tray_version4 = g_state.tray_added && Shell_NotifyIconW(NIM_SETVERSION, &g_state.tray);
}

void tray_remove() {
    if (g_state.tray_added) {
        Shell_NotifyIconW(NIM_DELETE, &g_state.tray);
        g_state.tray_added = false;
    }
}

void show_tray_menu() {
    if (active_tray_menu) return;
    const auto tracked = g_state.processes.find(g_state.selected_instance);
    const bool running = is_instance_running(g_state.selected_instance);
    const bool selected = !g_state.selected_instance.empty();
    const bool can_start = selected && !running && !g_state.config_load_failed &&
        !g_state.installer_process && !g_state.exiting;
    const bool can_stop = running && tracked->second.stop_deadline == 0;

    POINT anchor{};
    GetCursorPos(&anchor);
    POINT dpi_point = anchor;
    TPMPARAMS positioning{sizeof(positioning)};
    NOTIFYICONIDENTIFIER icon{sizeof(icon)};
    icon.hWnd = g_state.hwnd;
    icon.uID = g_state.tray.uID;
    const bool has_icon_rect = Shell_NotifyIconGetRect(&icon, &positioning.rcExclude) == S_OK &&
                               !IsRectEmpty(&positioning.rcExclude);
    if (has_icon_rect) {
        const auto& rect = positioning.rcExclude;
        anchor = {rect.right, rect.top};
        dpi_point = {(rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2};
    }

    std::wstring state;
    if (selected) {
        if (running) state = capture_state_label(tracked->second);
        else if (g_state.config_load_failed) state = L"CONFIG NEEDS REPAIR";
        else state = tracked != g_state.processes.end() ? capture_state_label(tracked->second) : L"STANDBY";
    }
    const UINT dpi = GetDpiForWindow(WindowFromPoint(dpi_point));
    UINT chosen = 0;
    {
        TrayMenu menu(dpi ? dpi : g_state.dpi,
                      selected ? display_name(g_state.selected_instance) : L"No camera selected",
                      std::move(state), can_start, can_stop);
        if (!menu.create()) return;
        SetForegroundWindow(g_state.hwnd);
        active_tray_menu = &menu;
        chosen = menu.track(g_state.hwnd, anchor, has_icon_rect ? &positioning : nullptr);
        active_tray_menu = nullptr;
    }
    PostMessageW(g_state.hwnd, WM_NULL, 0, 0);
    if (chosen) SendMessageW(g_state.hwnd, WM_COMMAND, chosen, 0);
    else if (g_state.tray_added) Shell_NotifyIconW(NIM_SETFOCUS, &g_state.tray);
}

void show_main_window() {
    ShowWindow(g_state.hwnd, IsIconic(g_state.hwnd) ? SW_RESTORE : SW_SHOW);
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
    const double blend = g_state.animate_drag ? 1.0 - std::pow(0.08, static_cast<double>(elapsed) / 140.0) : 1.0;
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
    const int height = static_cast<int>(SendMessageW(list, LB_GETITEMHEIGHT, 0, 0));
    const int card_center = p.y - g_state.drag_grab_offset + height / 2;
    int insertion = count;
    for (int i = top; i < count; ++i) {
        RECT r{};
        if (SendMessageW(list, LB_GETITEMRECT, i, reinterpret_cast<LPARAM>(&r)) == LB_ERR) break;
        if (card_center < (r.top + r.bottom) / 2) { insertion = i; break; }
    }
    g_state.drag_insert = insertion;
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
                BOOL animations_enabled = TRUE;
                SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations_enabled, 0);
                g_state.animate_drag = animations_enabled != FALSE;
                g_state.drag_offsets.assign(g_state.instances.size(),0.0);
                g_state.drag_insert=g_state.drag_source;
                g_state.drag_last_frame=g_state.drag_last_scroll=GetTickCount64();
                SetTimer(list, BANK_DRAG_TIMER, g_state.animate_drag ? 16 : 110, nullptr);
            }
            if (g_state.dragging) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
                track_bank_drag(list, p, false);
                if (!g_state.animate_drag) animate_bank(list);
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
    if (g_state.selected_instance.empty()) {
        text = L"NO CAMERA SELECTED";
    } else if (g_state.config_load_failed) {
        text = L"CONFIG NEEDS REPAIR";
    } else if (is_instance_running(g_state.selected_instance)) {
        text = L"LOCAL PREVIEW PAUSED";
    } else if (!g_state.preview_error.empty()) {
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
    const auto tracked = g_state.processes.find(id);
    const bool live = tracked != g_state.processes.end() && tracked->second.live_format && tracked->second.stop_deadline == 0;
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
    inten::fill(item.hDC,dot,live?inten::rogue:inten::offline);
    RECT status{x+inten::px(12,dpi),y+inten::px(20,dpi),rc.right-inten::px(10,dpi),rc.bottom};
    const auto state = tracked != g_state.processes.end() ? capture_state_label(tracked->second) : L"STANDBY";
    inten::text(item.hDC,state + L"  /  " + id,status,g_state.mono_font,live?inten::rogue:inten::ash);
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
    if (WM_TASKBAR_CREATED != 0 && message == WM_TASKBAR_CREATED) {
        tray_add();
        if (!g_state.tray_added) show_main_window();
        return 0;
    }
    switch (message) {
    case WM_CREATE:
        g_state.hwnd=hwnd;
        g_state.dpi=GetDpiForWindow(hwnd);
        inten::caption(hwnd);
        if (HMENU menu=GetSystemMenu(hwnd,FALSE)) {
            AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
            AppendMenuW(menu,MF_STRING,IDM_SYSTEM_SETUP,L"Camera setup...");
            AppendMenuW(menu,MF_STRING,IDM_SYSTEM_ABOUT,L"About FyxCams");
            AppendMenuW(menu,MF_STRING,IDM_SYSTEM_EXIT,L"Exit FyxCams");
        }
        build_controls(hwnd);
        refresh_instance_list(L"");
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
        if (measure && active_tray_menu && active_tray_menu->measure(*measure)) return TRUE;
        if (measure->CtlType==ODT_LISTBOX) { measure->itemHeight=inten::px(48,g_state.dpi); return TRUE; }
        if (measure->CtlType==ODT_COMBOBOX) { measure->itemHeight=inten::px(30,g_state.dpi); return TRUE; }
        return FALSE;
    }

    case WM_DRAWITEM: {
        const auto* draw_item = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
        if (draw_item && active_tray_menu && active_tray_menu->draw(*draw_item)) return TRUE;
        if (draw_item != nullptr && draw_item->CtlID == IDC_PREVIEW_SURFACE) {
            paint_preview_surface(*draw_item);
            return TRUE;
        }
        if (!draw_item) return FALSE;
        if (draw_item->CtlID==IDC_INSTANCE_LIST) { paint_list_item(*draw_item); return TRUE; }
        if (draw_item->CtlID==IDC_SOURCE_TYPE) { paint_combo_item(*draw_item); return TRUE; }
        if (draw_item->CtlID == IDC_CAMERA_HELP) {
            draw_camera_help(*draw_item);
            return TRUE;
        }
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

    case WM_MENUCHAR:
        if (active_tray_menu) {
            if (const auto result = active_tray_menu->mnemonic(reinterpret_cast<HMENU>(lparam), LOWORD(wparam))) {
                return *result;
            }
        }
        break;

    case WM_TIMER:
        if (wparam == POLL_TIMER_ID) {
            poll_processes();
            if (g_state.exiting && !captures_active()) {
                DestroyWindow(hwnd);
                return 0;
            }
            poll_install();
            update_status();
            if (!captures_active() && !g_state.installer_process) KillTimer(hwnd, POLL_TIMER_ID);
        }
        if (wparam == PREVIEW_TIMER_ID && g_state.preview_active) {
            const auto state = g_state.preview_session->state();
            if (state == fyxcam::capture::CaptureState::source_lost ||
                state == fyxcam::capture::CaptureState::failed || state == fyxcam::capture::CaptureState::stopped) {
                auto error = g_state.preview_session->last_error();
                stop_preview();
                g_state.preview_error = error.empty() ? L"Preview source closed. Select a source and try again." : std::move(error);
            }
            InvalidateRect(g_state.preview_surface, nullptr, FALSE);
        }
        return 0;

    case WM_CONTEXTMENU:
        if (reinterpret_cast<HWND>(wparam) == g_state.instance_list) {
            POINT position{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            if (position.x == -1 && position.y == -1) {
                RECT item{};
                const auto selected = SendMessageW(g_state.instance_list, LB_GETCURSEL, 0, 0);
                SendMessageW(g_state.instance_list, LB_GETITEMRECT, selected, reinterpret_cast<LPARAM>(&item));
                position = {item.left, item.bottom};
                ClientToScreen(g_state.instance_list, &position);
            } else {
                POINT local = position;
                ScreenToClient(g_state.instance_list, &local);
                const auto hit = SendMessageW(g_state.instance_list, LB_ITEMFROMPOINT, 0, MAKELPARAM(local.x, local.y));
                if (HIWORD(hit) || LOWORD(hit) >= g_state.instances.size()) return 0;
                SendMessageW(g_state.instance_list, LB_SETCURSEL, LOWORD(hit), 0);
                SendMessageW(hwnd, WM_COMMAND, MAKEWPARAM(IDC_INSTANCE_LIST, LBN_SELCHANGE), 0);
                if (SendMessageW(g_state.instance_list, LB_GETCURSEL, 0, 0) != LOWORD(hit)) return 0;
            }
            show_camera_menu(position);
            return 0;
        }
        break;

    case WM_COMMAND: {
        const int id = LOWORD(wparam);
        const int notification = HIWORD(wparam);

        if (id == IDC_INSTANCE_LIST && notification == LBN_SELCHANGE) {
            const int index = static_cast<int>(SendMessageW(g_state.instance_list, LB_GETCURSEL, 0, 0));
            if (index >= 0 && index < static_cast<int>(g_state.instances.size())) {
                if (g_state.instances[index] == g_state.selected_instance) return 0;
                if (g_state.exiting || !confirm_discard()) {
                    const auto current = std::find(g_state.instances.begin(), g_state.instances.end(), g_state.selected_instance);
                    SendMessageW(g_state.instance_list, LB_SETCURSEL, current - g_state.instances.begin(), 0);
                    return 0;
                }
                stop_preview();
                g_state.selected_instance = g_state.instances[index];
                load_fields(g_state.selected_instance);
                update_status();
            }
            return 0;
        }
        if (id == IDC_SOURCE_TYPE && notification == CBN_SELCHANGE) {
            if (!g_state.applying_picker_selection) {
                g_state.picked_window_hwnd = 0;
                g_state.picked_window_title.clear();
                g_state.picked_monitor_index.clear();
                g_state.picked_monitor_name.clear();
            }
            stop_preview();
            update_param_label_for_selection();
            populate_source_param_combo();
            if (SendMessageW(g_state.source_type, CB_GETCURSEL, 0, 0) == 0) SetWindowTextW(g_state.source_param, L"0");
            update_status();
            return 0;
        }
        if (id == IDC_NEW_INSTANCE) {
            create_new_instance();
            return 0;
        }
        if (id == IDC_NEW_INSTANCE_MENU) {
            RECT button{};
            GetWindowRect(GetDlgItem(hwnd, IDC_NEW_INSTANCE_MENU), &button);
            show_camera_menu({button.left, button.bottom});
            return 0;
        }
        if (id == IDM_MOVE_UP || id == IDM_MOVE_DOWN) {
            const int index = static_cast<int>(SendMessageW(g_state.instance_list, LB_GETCURSEL, 0, 0));
            move_camera(g_state.instance_list, index, index + (id == IDM_MOVE_UP ? -1 : 2));
            return 0;
        }
        if (id == IDM_OPEN_LOGS) {
            open_selected_folder(!g_state.config_load_failed);
            return 0;
        }
        if (id == IDM_RELOAD_CONFIG && !g_state.selected_instance.empty() && confirm_discard()) {
            stop_preview();
            refresh_instance_list(g_state.selected_instance);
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
                g_state.picked_monitor_index.clear();
                g_state.picked_monitor_name.clear();
                stop_preview();
            }
            update_status();
            return 0;
        }
        if (id == IDC_SOURCE_PARAM && notification == CBN_SELCHANGE) {
            if (!g_state.applying_picker_selection) {
                g_state.picked_window_hwnd = 0;
                g_state.picked_window_title.clear();
                g_state.picked_monitor_index.clear();
                g_state.picked_monitor_name.clear();
            }
            // Monitor entries are decorated; reduce the edit text to the
            // bare leading index the capture config expects.
            const int type_index = static_cast<int>(SendMessageW(g_state.source_type, CB_GETCURSEL, 0, 0));
            if (type_index == 0) {
                const int sel = static_cast<int>(SendMessageW(g_state.source_param, CB_GETCURSEL, 0, 0));
                if (sel >= 0 && static_cast<std::size_t>(sel) < g_state.monitor_names.size()) {
                    const auto index = std::to_wstring(sel);
                    SetWindowTextW(g_state.source_param, index.c_str());
                    g_state.picked_monitor_index = index;
                    g_state.picked_monitor_name = g_state.monitor_names[sel];
                }
            }
            stop_preview();
            update_status();
            return 0;
        }
        if ((notification == EN_CHANGE && (id == IDC_WIDTH || id == IDC_HEIGHT || id == IDC_FPS || id == IDC_DEVICE_NAME)) ||
            (id == IDC_ADAPTIVE_QUALITY && notification == BN_CLICKED)) {
            update_status();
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
            request_exit();
            return 0;
        }
        if (id == IDM_CAMERA_SETUP) {
            offer_elevated_install(hwnd);
            return 0;
        }
        if (id == IDM_ABOUT) {
            MessageBoxW(hwnd, L"FyxCams " FYXCAMS_VERSION L"  /  INTEN II\n\n"
                L"Virtual camera studio for Windows 11 x64.\n\n"
                L"Closing the window leaves cameras in the tray. Exit FyxCams stops all cameras started here.",
                L"About FyxCams", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        return 0;
    }

    case WM_TRAYICON: {
        const UINT notification = g_state.tray_version4 ? LOWORD(lparam) : static_cast<UINT>(lparam);
        if (notification == WM_CONTEXTMENU || (!g_state.tray_version4 && notification == WM_RBUTTONUP)) {
            show_tray_menu();
        } else if (notification == WM_LBUTTONDBLCLK || notification == NIN_KEYSELECT) {
            show_main_window();
        }
        return 0;
    }
    case WM_SHOW_CONTROLLER:
        show_main_window();
        return 0;

    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0) == IDM_SYSTEM_EXIT) { request_exit(); return 0; }
        if ((wparam & 0xFFF0) == IDM_SYSTEM_SETUP) { SendMessageW(hwnd, WM_COMMAND, IDM_CAMERA_SETUP, 0); return 0; }
        if ((wparam & 0xFFF0) == IDM_SYSTEM_ABOUT) { SendMessageW(hwnd, WM_COMMAND, IDM_ABOUT, 0); return 0; }
        break;

    case WM_CLOSE:
        if (g_state.exiting) return 0;
        if (!g_state.tray_added) { request_exit(); return 0; }
        fyxcam::controller::close_source_picker();
        stop_preview();
        ShowWindow(hwnd, SW_HIDE);
        if (!g_state.tray_explained && captures_active()) {
            auto notice = g_state.tray;
            notice.uFlags = NIF_INFO;
            wcscpy_s(notice.szInfoTitle, L"FyxCams is still running");
            wcscpy_s(notice.szInfo, L"Open FyxCams from the tray, or choose Exit and stop cameras.");
            notice.dwInfoFlags = NIIF_INFO;
            Shell_NotifyIconW(NIM_MODIFY, &notice);
            g_state.tray_explained = true;
        }
        return 0;

    case WM_DESTROY:
        g_state.exiting = true;
        fyxcam::controller::close_source_picker();
        stop_preview();
        if (g_state.capture_job) CloseHandle(g_state.capture_job);
        for (const auto& [id, tracked] : g_state.processes) {
            if (tracked.process_handle) CloseHandle(tracked.process_handle);
            if (tracked.stop_event) CloseHandle(tracked.stop_event);
        }
        if (g_state.installer_process) CloseHandle(g_state.installer_process);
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

void write_cli(std::wstring_view text) {
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    if ((!output || output == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS)) {
        output = GetStdHandle(STD_OUTPUT_HANDLE);
    }
    if (!output || output == INVALID_HANDLE_VALUE) return;
    const std::wstring line = std::wstring(text) + L"\n";
    DWORD written = 0;
    DWORD console_mode = 0;
    if (GetConsoleMode(output, &console_mode)) {
        WriteConsoleW(output, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        return;
    }
    const auto length = static_cast<int>(line.size());
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, line.data(), length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return;
    std::string utf8(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, line.data(), length, utf8.data(), bytes, nullptr, nullptr);
    WriteFile(output, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
}

std::optional<int> run_cli() {
    int argc = 0;
    std::unique_ptr<wchar_t*, decltype(&LocalFree)> args(CommandLineToArgvW(GetCommandLineW(), &argc), LocalFree);
    if (!args) return 2;
    if (argc == 1) return std::nullopt;
    std::wstring instance_id = L"default";
    bool validate = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg = args.get()[i];
        if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            write_cli(L"FyxCams.Controller.exe [--instance <id>] --validate-config\n"
                      L"  Create the default config if needed, validate it, and exit.\n"
                      L"FyxCams.Controller.exe --help");
            return 0;
        }
        if (arg == L"--validate-config") {
            validate = true;
        } else if (arg == L"--instance" && i + 1 < argc) {
            instance_id = args.get()[++i];
        } else {
            write_cli(L"Invalid argument: " + std::wstring(arg) + L". Use --help for syntax.");
            return 2;
        }
    }
    if (!validate) {
        write_cli(L"--instance requires --validate-config.");
        return 2;
    }
    try {
        instance_id = fyxcam::normalize_instance_id(instance_id);
        const auto paths = fyxcam::resolve_app_paths(instance_id);
        if (!std::filesystem::exists(paths.config_file)) {
            fyxcam::save_config_file(paths.config_file, fyxcam::InstanceConfig::make_default(instance_id),
                                     fyxcam::ConfigWriteMode::create_new);
        }
        const auto config = fyxcam::load_config_file(paths.config_file);
        if (config.instance_id != instance_id) throw fyxcam::ConfigError("instanceId does not match --instance");
        write_cli(L"FyxCams config is valid: " + paths.config_file.wstring());
        return 0;
    } catch (const std::exception& error) {
        const std::string detail = error.what();
        write_cli(L"FyxCams config error: " + std::wstring(detail.begin(), detail.end()));
        return 2;
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
    if (const auto result = run_cli()) return *result;
    const auto mutex_name = L"Local\\FyxCams.Controller." + fyxcam::current_user_sid_string();
    HANDLE mutex = CreateMutexW(nullptr, FALSE, mutex_name.c_str());
    const DWORD mutex_error = GetLastError();
    if (!mutex) return 1;
    std::unique_ptr<void, decltype(&CloseHandle)> controller_lock(mutex, CloseHandle);
    if (mutex_error == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(kWindowClassName, nullptr)) PostMessageW(existing, WM_SHOW_CONTROLLER, 0, 0);
        return 0;
    }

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

    if (HANDLE job = CreateJobObjectW(nullptr, nullptr)) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            g_state.capture_job = job;
        } else {
            CloseHandle(job);
        }
    }
    tray_add();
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
