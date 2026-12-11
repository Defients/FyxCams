#include "source_picker.hpp"

#include "memory_frame_writer.hpp"
#include "inten_theme.hpp"

#include "fyxcam/capture/capture_session.hpp"

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fyxcam::controller {
namespace {

constexpr wchar_t kPickerClassName[] = L"FyxCamSourcePickerWindow";
constexpr wchar_t kTooltipClassName[] = L"FyxCamSourcePickerTooltip";

constexpr std::size_t kMaxMonitors = 8;
constexpr std::size_t kMaxWindows = 12;
constexpr std::size_t kMaxWebcams = 12;

constexpr int kWindowColumns = 4;
constexpr int kMargin = 14;
constexpr int kHeaderHeight = 66;
constexpr int kSectionLabelHeight = 24;
constexpr int kGapX = 12;
constexpr int kGapY = 12;
constexpr int kLabelAreaHeight = 42;
constexpr int kWindowTileWidth = 160;
constexpr int kWindowThumbHeight = 90;
constexpr int kBarHeight = 34;
constexpr int kMonitorMaxThumbHeight = 190;
constexpr int kMonitorSingleMaxThumbHeight = 200;
constexpr int kClientWidth = kMargin * 2 + kWindowColumns * kWindowTileWidth + (kWindowColumns - 1) * kGapX;

constexpr int kToggleButtonId = 900;
constexpr int kTileIdBase = 1000;
constexpr UINT_PTR kPickerTimerId = 1;
constexpr UINT kPickerTimerMs = 200;
constexpr UINT_PTR kHoverTimerId = 2;
constexpr UINT kHoverTimerMs = 30;

constexpr ULONGLONG kHoverDelayMs = 1000;
constexpr double kFadeMs = 500.0;
constexpr int kTooltipMaxWidth = 480;
constexpr int kTooltipMaxHeight = 270;
constexpr int kTooltipPadding = 4;
constexpr int kTooltipCaptionHeight = 24;

constexpr DWORD kPickerWindowExStyle = WS_EX_TOOLWINDOW;
constexpr DWORD kPickerWindowStyle = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VSCROLL | WS_CLIPCHILDREN;

HWND g_picker_hwnd = nullptr;
std::atomic<int> g_workers{0};

struct MonitorInfo {
    std::uint32_t index = 0;
    std::wstring device_name;
    int width = 0;
    int height = 0;
    bool primary = false;
};

struct WindowInfo {
    HWND hwnd = nullptr;
    std::wstring title;
    int width = 0;
    int height = 0;
};

std::wstring unavailable_text(CaptureSourceType type) {
    switch (type) {
    case CaptureSourceType::monitor: return L"monitor unavailable";
    case CaptureSourceType::window: return L"window unavailable";
    case CaptureSourceType::webcam: return L"webcam unavailable";
    }
    return L"source unavailable";
}

// Capture sessions are started and stopped on worker threads: a stuck window
// or camera can block start() for tens of seconds, and that must never freeze
// the picker. The slot owns the writer so late frames from a session that is
// still shutting down always have somewhere valid to go.
struct SessionSlot {
    std::shared_ptr<MemoryFrameWriter> writer;
    std::mutex mutex;
    std::unique_ptr<capture::ICaptureSession> session;
    std::wstring error;
    std::atomic<bool> cancelled{false};
    bool failed = false;
};

void fail_slot(SessionSlot& slot, const std::wstring& message) {
    std::lock_guard lock(slot.mutex);
    slot.error = message;
    slot.failed = true;
}

struct PickerEntry {
    CaptureSourceType type = CaptureSourceType::monitor;
    std::wstring kind;
    std::wstring label;
    std::uint32_t monitor_index = 0;
    std::wstring monitor_device_name;
    HWND window_hwnd = nullptr;
    std::wstring window_title;
    std::wstring webcam_name;
    int source_width = 0;
    int source_height = 0;
    bool phone_camera = false;

    // Phone Link cameras wake the paired phone, so they only open after the
    // user explicitly activates them from the tile.
    bool activated = false;
    bool started = false;

    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    int thumb_h = 0;

    std::shared_ptr<MemoryFrameWriter> writer = std::make_shared<MemoryFrameWriter>();
    std::shared_ptr<SessionSlot> slot;
    HWND tile = nullptr;
    std::wstring error;
};

struct Size {
    int w = 0;
    int h = 0;
};

// Largest size with the source's aspect ratio that fits the bounds. Sources
// are never upscaled beyond their native size.
Size fit_size(int source_w, int source_h, int max_w, int max_h) {
    if (source_w <= 0 || source_h <= 0) {
        return {max_w, max_h};
    }
    const double scale = (std::min)({1.0, static_cast<double>(max_w) / source_w, static_cast<double>(max_h) / source_h});
    return {(std::max)(16, static_cast<int>(source_w * scale)), (std::max)(16, static_cast<int>(source_h * scale))};
}

std::vector<MonitorInfo> enumerate_monitors() {
    std::vector<MonitorInfo> result;
    struct Context {
        std::vector<MonitorInfo>* output;
    } context{&result};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM param) -> BOOL {
        auto* context = reinterpret_cast<Context*>(param);
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoW(monitor, &info)) {
            MonitorInfo entry;
            entry.index = static_cast<std::uint32_t>(context->output->size());
            entry.device_name = info.szDevice;
            entry.width = info.rcMonitor.right - info.rcMonitor.left;
            entry.height = info.rcMonitor.bottom - info.rcMonitor.top;
            entry.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
            context->output->push_back(entry);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&context));
    return result;
}

std::vector<WindowInfo> enumerate_windows() {
    std::vector<WindowInfo> result;
    struct Context {
        std::vector<WindowInfo>* output;
        DWORD current_process_id;
    } context{&result, GetCurrentProcessId()};

    // EnumWindows returns top-level windows in Z-order, which puts the most
    // recently active candidates first when the grid has to be capped.
    EnumWindows([](HWND hwnd, LPARAM param) -> BOOL {
        auto* context = reinterpret_cast<Context*>(param);
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
            return TRUE;
        }
        DWORD process_id = 0;
        GetWindowThreadProcessId(hwnd, &process_id);
        if (process_id == context->current_process_id) {
            return TRUE; // never capture the controller or picker itself
        }
        const LONG_PTR ex_style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((ex_style & WS_EX_TOOLWINDOW) != 0) {
            return TRUE; // mouse overlays, handwriting canvases, and similar utility surfaces
        }
        wchar_t class_name[64]{};
        GetClassNameW(hwnd, class_name, static_cast<int>(std::size(class_name)));
        if (wcscmp(class_name, L"Progman") == 0 || wcscmp(class_name, L"WorkerW") == 0 ||
            wcscmp(class_name, L"Windows.UI.Core.CoreWindow") == 0) {
            return TRUE;
        }
        const int length = GetWindowTextLengthW(hwnd);
        if (length < 3) {
            return TRUE;
        }
        std::wstring title(length + 1, L'\0');
        GetWindowTextW(hwnd, title.data(), length + 1);
        title.resize(length);
        RECT rect{};
        GetWindowRect(hwnd, &rect);
        context->output->push_back(WindowInfo{hwnd, title, rect.right - rect.left, rect.bottom - rect.top});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&context));
    return result;
}

// Order matters: monitors, then windows, then webcams.
std::vector<std::unique_ptr<PickerEntry>> enumerate_picker_entries() {
    std::vector<std::unique_ptr<PickerEntry>> entries;
    const auto monitors = enumerate_monitors();
    const auto windows = enumerate_windows();
    const auto webcams = capture::enumerate_webcam_device_info();

    for (std::size_t i = 0; i < (std::min)(monitors.size(), kMaxMonitors); ++i) {
        const MonitorInfo& monitor = monitors[i];
        auto entry = std::make_unique<PickerEntry>();
        entry->type = CaptureSourceType::monitor;
        entry->kind = L"Monitor";
        entry->label = std::to_wstring(monitor.index) + L" · " +
                       std::to_wstring(monitor.width) + L"x" + std::to_wstring(monitor.height) +
                       (monitor.primary ? L" · primary" : L"");
        entry->monitor_index = monitor.index;
        entry->monitor_device_name = monitor.device_name;
        entry->source_width = monitor.width;
        entry->source_height = monitor.height;
        entries.push_back(std::move(entry));
    }

    for (std::size_t i = 0; i < (std::min)(windows.size(), kMaxWindows); ++i) {
        const WindowInfo& window = windows[i];
        auto entry = std::make_unique<PickerEntry>();
        entry->type = CaptureSourceType::window;
        entry->kind = L"Window";
        entry->label = window.title;
        entry->window_hwnd = window.hwnd;
        entry->window_title = window.title;
        entry->source_width = window.width;
        entry->source_height = window.height;
        entries.push_back(std::move(entry));
    }

    for (std::size_t i = 0; i < (std::min)(webcams.size(), kMaxWebcams); ++i) {
        auto entry = std::make_unique<PickerEntry>();
        entry->type = CaptureSourceType::webcam;
        entry->kind = webcams[i].phone_camera ? L"Webcam · Phone Link" : L"Webcam";
        entry->label = webcams[i].name;
        entry->webcam_name = webcams[i].name;
        entry->phone_camera = webcams[i].phone_camera;
        entries.push_back(std::move(entry));
    }

    return entries;
}

int monitor_columns(std::size_t count) {
    if (count <= 3) return static_cast<int>(count);
    if (count == 4) return 2;
    if (count <= 6) return 3;
    return 4;
}

class SourcePickerWindow {
public:
    SourcePickerWindow(HWND owner, SourcePickerCallback callback, void* context)
        : owner_(owner), callback_(callback), callback_context_(context) {
        dpi_ = owner ? GetDpiForWindow(owner) : GetDpiForSystem();
        entries_ = enumerate_picker_entries();
        for (const auto& entry : entries_) {
            switch (entry->type) {
            case CaptureSourceType::monitor: ++monitor_count_; break;
            case CaptureSourceType::window: ++window_count_; break;
            case CaptureSourceType::webcam: break;
            }
        }
        compute_layout();
    }

    int client_width() const { return inten::px(kClientWidth,dpi_); }
    int client_height() const { return inten::px(client_height_,dpi_); }

    RECT window_bounds() const {
        RECT desired{0,0,client_width(),client_height()};
        AdjustWindowRectExForDpi(&desired,kPickerWindowStyle,FALSE,kPickerWindowExStyle,dpi_);
        // AdjustWindowRectExForDpi excludes the standard scrollbar extent.
        desired.right+=GetSystemMetricsForDpi(SM_CXVSCROLL,dpi_);
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromWindow(hwnd_?hwnd_:owner_,MONITOR_DEFAULTTONEAREST),&mi)) {
            desired.bottom=desired.top+(std::min)(desired.bottom-desired.top,mi.rcWork.bottom-mi.rcWork.top-16);
        }
        return desired;
    }

    void attach(HWND hwnd) { hwnd_ = hwnd; }

    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
        case WM_CREATE:
            inten::caption(hwnd_);
            inten::style_scrollbar(hwnd_);
            create_fonts();
            create_controls();
            SetTimer(hwnd_, kPickerTimerId, kPickerTimerMs, nullptr);
            SetTimer(hwnd_, kHoverTimerId, kHoverTimerMs, nullptr);
            return 0;

        case WM_SIZE:
            update_scroll();
            apply_layout();
            return 0;
        case WM_VSCROLL: {
            SCROLLINFO si{sizeof(si),SIF_ALL}; GetScrollInfo(hwnd_,SB_VERT,&si);
            int next=scroll_y_;
            switch (LOWORD(wparam)) {
                case SB_LINEUP: next-=48; break; case SB_LINEDOWN: next+=48; break;
                case SB_PAGEUP: next-=static_cast<int>(si.nPage); break;
                case SB_PAGEDOWN: next+=static_cast<int>(si.nPage); break;
                case SB_THUMBTRACK: case SB_THUMBPOSITION: next=si.nTrackPos; break;
                case SB_TOP: next=0; break; case SB_BOTTOM: next=client_height_; break;
            }
            scroll_to(next); return 0;
        }
        case WM_MOUSEWHEEL:
            scroll_to(scroll_y_-GET_WHEEL_DELTA_WPARAM(wparam)*64/WHEEL_DELTA); return 0;
        case WM_DPICHANGED: {
            dpi_=HIWORD(wparam);
            create_fonts();
            const RECT* suggested=reinterpret_cast<const RECT*>(lparam);
            SetWindowPos(hwnd_,nullptr,suggested->left,suggested->top,suggested->right-suggested->left,suggested->bottom-suggested->top,SWP_NOZORDER|SWP_NOACTIVATE);
            resize_window_to_client(); update_scroll(); apply_layout();
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC dc=reinterpret_cast<HDC>(wparam);
            SetTextColor(dc,inten::ivory); SetBkMode(dc,TRANSPARENT);
            return reinterpret_cast<LRESULT>(inten::background_brush());
        }

        case WM_TIMER:
            if (wparam == kPickerTimerId) {
                on_timer();
            } else if (wparam == kHoverTimerId) {
                on_hover_timer();
            }
            return 0;

        case WM_DRAWITEM: {
            const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
            if (!item) return FALSE;
            if (item->CtlID==kToggleButtonId) {
                inten::draw_button(*item,inten::ButtonKind::secondary,font_,dpi_); return TRUE;
            }
            const int index = static_cast<int>(item->CtlID) - kTileIdBase;
            if (index >= 0 && index < static_cast<int>(entries_.size())) {
                paint_tile(*item, index);
                return TRUE;
            }
            return 0;
        }

        case WM_COMMAND: {
            const int id = LOWORD(wparam);
            const int notification = HIWORD(wparam);
            if (id == kToggleButtonId && notification == BN_CLICKED) {
                toggle_webcams();
                return 0;
            }
            const int index = id - kTileIdBase;
            if (notification == BN_CLICKED && index >= 0 && index < static_cast<int>(entries_.size())) {
                click_tile(index);
            } else if (notification==BN_SETFOCUS && index>=0 && index<static_cast<int>(entries_.size())) {
                RECT rc{}; GetClientRect(hwnd_,&rc);
                const int page=MulDiv(rc.bottom,96,static_cast<int>(dpi_));
                const auto& entry=*entries_[static_cast<size_t>(index)];
                if (entry.y<scroll_y_) scroll_to(entry.y-kMargin);
                else if (entry.y+entry.h>scroll_y_+page) scroll_to(entry.y+entry.h-page+kMargin);
            }
            return 0;
        }

        case WM_CLOSE:
            DestroyWindow(hwnd_);
            return 0;

        case WM_DESTROY:
            shutdown();
            return 0;

        case WM_NCDESTROY:
            if (font_) DeleteObject(font_);
            if (heading_font_) DeleteObject(heading_font_);
            if (mono_font_) DeleteObject(mono_font_);
            g_picker_hwnd = nullptr;
            SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }

    void paint_tooltip(HWND tooltip) {
        PAINTSTRUCT paint{};
        HDC target = BeginPaint(tooltip, &paint);
        RECT client{};
        GetClientRect(tooltip, &client);
        const int width = client.right;
        const int height = client.bottom;

        HDC dc = CreateCompatibleDC(target);
        HBITMAP bitmap = CreateCompatibleBitmap(target, width, height);
        HGDIOBJ old_bitmap = SelectObject(dc, bitmap);

        HBRUSH background = CreateSolidBrush(inten::panel);
        FillRect(dc, &client, background);
        DeleteObject(background);

        if (shown_index_ >= 0 && shown_index_ < static_cast<int>(entries_.size())) {
            PickerEntry& entry = *entries_[static_cast<std::size_t>(shown_index_)];
            const RECT image{kTooltipPadding, kTooltipPadding, width - kTooltipPadding,
                             height - kTooltipPadding - kTooltipCaptionHeight};
            SetBkMode(dc, TRANSPARENT);
            HFONT old_font = static_cast<HFONT>(SelectObject(dc, font_));
            if (!draw_frame(dc, entry, image)) {
                RECT message = image;
                SetTextColor(dc, entry.error.empty() ? inten::ash : inten::danger);
                const std::wstring text = entry.error.empty() ? L"waiting for frames..." : entry.error;
                DrawTextW(dc, text.c_str(), -1, &message, DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX);
            }
            SetTextColor(dc, inten::ivory);
            RECT caption{kTooltipPadding + 2, height - kTooltipCaptionHeight - 1, width - kTooltipPadding - 2, height - 2};
            DrawTextW(dc, entry.label.c_str(), -1, &caption,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SelectObject(dc, old_font);
        }

        inten::border(dc,client,inten::relic);
        BitBlt(target, 0, 0, width, height, dc, 0, 0, SRCCOPY);

        SelectObject(dc, old_bitmap);
        DeleteObject(bitmap);
        DeleteDC(dc);
        EndPaint(tooltip, &paint);
    }

private:
    static constexpr int kNoIndex = -1;

    std::size_t webcam_count() const { return entries_.size() - monitor_count_ - window_count_; }
    std::size_t webcam_begin() const { return monitor_count_ + window_count_; }

    void create_fonts() {
        HFONT old=font_, old_heading=heading_font_, old_mono=mono_font_;
        font_=inten::make_font(dpi_,13);
        heading_font_=inten::make_font(dpi_,21,FW_BOLD);
        mono_font_=inten::make_font(dpi_,12,FW_SEMIBOLD,L"Consolas");
        if (heading_) SendMessageW(heading_,WM_SETFONT,reinterpret_cast<WPARAM>(heading_font_),TRUE);
        for (HWND label : {subtitle_,monitors_label_,windows_label_}) if (label) SendMessageW(label,WM_SETFONT,reinterpret_cast<WPARAM>(mono_font_),TRUE);
        if (toggle_button_) SendMessageW(toggle_button_,WM_SETFONT,reinterpret_cast<WPARAM>(font_),TRUE);
        if (old) DeleteObject(old); if (old_heading) DeleteObject(old_heading); if (old_mono) DeleteObject(old_mono);
    }

    void update_scroll() {
        RECT rc{}; GetClientRect(hwnd_,&rc);
        const int page=(std::max)(1,MulDiv(rc.bottom,96,static_cast<int>(dpi_)));
        scroll_y_=(std::clamp)(scroll_y_,0,(std::max)(0,client_height_-page));
        SCROLLINFO si{sizeof(si),SIF_RANGE|SIF_PAGE|SIF_POS|SIF_DISABLENOSCROLL,0,(std::max)(0,client_height_-1),static_cast<UINT>(page),scroll_y_,0};
        SetScrollInfo(hwnd_,SB_VERT,&si,TRUE);
    }

    void scroll_to(int y) {
        scroll_y_=y; update_scroll(); hide_tooltip_now(); apply_layout(); InvalidateRect(hwnd_,nullptr,TRUE);
    }

    // Assigns every tile its geometry. Monitors fill the full width, evenly,
    // so fewer monitors mean larger tiles; windows use a fixed grid below;
    // webcams sit in a collapsible section at the bottom.
    void compute_layout() {
        const int content_width = kClientWidth - kMargin * 2;
        int y = kHeaderHeight;

        if (monitor_count_ > 0) {
            monitors_label_y_ = y;
            y += kSectionLabelHeight;
            const int columns = monitor_columns(monitor_count_);
            std::size_t index = 0;
            while (index < monitor_count_) {
                const int in_row = static_cast<int>((std::min)(static_cast<std::size_t>(columns), monitor_count_ - index));
                const int tile_width = (content_width - (in_row - 1) * kGapX) / in_row;
                const int max_thumb = in_row == 1 ? kMonitorSingleMaxThumbHeight : kMonitorMaxThumbHeight;
                const int thumb_height = (std::min)(tile_width * 9 / 16, max_thumb);
                for (int k = 0; k < in_row; ++k) {
                    PickerEntry& entry = *entries_[index + static_cast<std::size_t>(k)];
                    entry.x = kMargin + k * (tile_width + kGapX);
                    entry.y = y;
                    entry.w = tile_width;
                    entry.thumb_h = thumb_height;
                    entry.h = thumb_height + kLabelAreaHeight;
                }
                y += thumb_height + kLabelAreaHeight + kGapY;
                index += static_cast<std::size_t>(in_row);
            }
        }

        if (window_count_ > 0) {
            windows_label_y_ = y;
            y += kSectionLabelHeight;
            y = place_small_grid(monitor_count_, window_count_, y);
        }

        if (webcam_count() > 0) {
            bar_y_ = y;
            y += kBarHeight + kGapY;
            if (webcams_expanded_) {
                y = place_small_grid(webcam_begin(), webcam_count(), y);
            }
        }

        client_height_ = y - kGapY + kMargin;
    }

    int place_small_grid(std::size_t first, std::size_t count, int y) {
        for (std::size_t i = 0; i < count; ++i) {
            PickerEntry& entry = *entries_[first + i];
            const int row = static_cast<int>(i / kWindowColumns);
            const int column = static_cast<int>(i % kWindowColumns);
            entry.x = kMargin + column * (kWindowTileWidth + kGapX);
            entry.y = y + row * (kWindowThumbHeight + kLabelAreaHeight + kGapY);
            entry.w = kWindowTileWidth;
            entry.thumb_h = kWindowThumbHeight;
            entry.h = kWindowThumbHeight + kLabelAreaHeight;
        }
        const int rows = static_cast<int>((count + kWindowColumns - 1) / kWindowColumns);
        return y + rows * (kWindowThumbHeight + kLabelAreaHeight + kGapY);
    }

    void apply_layout() {
        auto move=[&](HWND child,int x,int y,int w,int h) {
            if (child) MoveWindow(child,inten::px(x,dpi_),inten::px(y-scroll_y_,dpi_),inten::px(w,dpi_),inten::px(h,dpi_),TRUE);
        };
        move(heading_,kMargin,9,kClientWidth-2*kMargin,28);
        move(subtitle_,kMargin,40,kClientWidth-2*kMargin,20);
        if (monitors_label_ != nullptr) {
            move(monitors_label_,kMargin,monitors_label_y_,kClientWidth-kMargin*2,kSectionLabelHeight-2);
        }
        if (windows_label_ != nullptr) {
            move(windows_label_,kMargin,windows_label_y_,kClientWidth-kMargin*2,kSectionLabelHeight-2);
        }
        if (toggle_button_ != nullptr) {
            move(toggle_button_,kMargin,bar_y_,kClientWidth-kMargin*2,kBarHeight);
        }
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            PickerEntry& entry = *entries_[i];
            if (entry.tile != nullptr) {
                move(entry.tile,entry.x,entry.y,entry.w,entry.h);
            }
        }
    }

    HWND make_label(const wchar_t* text, HINSTANCE instance) {
        HWND label = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT,
                                     0, 0, 10, 10, hwnd_, nullptr, instance, nullptr);
        SendMessageW(label, WM_SETFONT, reinterpret_cast<WPARAM>(mono_font_), TRUE);
        return label;
    }

    void create_controls() {
        HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(hwnd_, GWLP_HINSTANCE));
        heading_=make_label(L"Choose a source",instance);
        SendMessageW(heading_,WM_SETFONT,reinterpret_cast<WPARAM>(heading_font_),TRUE);
        subtitle_=make_label(L"FYX  /  SIGNAL ACQUISITION    ·    Select a live tile to route it",instance);

        if (monitor_count_ > 0) {
            monitors_label_ = make_label(L"01  /  MONITORS", instance);
        }
        if (window_count_ > 0) {
            windows_label_ = make_label(L"02  /  WINDOWS", instance);
        }

        for (std::size_t i = 0; i < entries_.size(); ++i) {
            const bool is_webcam = entries_[i]->type == CaptureSourceType::webcam;
            entries_[i]->tile = CreateWindowExW(
                0, L"BUTTON", entries_[i]->label.c_str(),
                WS_CHILD | (is_webcam ? 0 : WS_VISIBLE) | WS_TABSTOP | BS_OWNERDRAW | BS_NOTIFY,
                0, 0, 10, 10,
                hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kTileIdBase + i)),
                instance, nullptr);
            inten::watch_hover(entries_[i]->tile);
        }

        if (webcam_count() > 0) {
            toggle_button_ = CreateWindowExW(
                0, L"BUTTON", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 10, 10,
                hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(kToggleButtonId)),
                instance, nullptr);
            SendMessageW(toggle_button_, WM_SETFONT,
                         reinterpret_cast<WPARAM>(font_), TRUE);
            inten::watch_hover(toggle_button_);
            update_toggle_text();
        }

        tooltip_hwnd_ = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kTooltipClassName, L"", WS_POPUP, 0, 0, 10, 10, hwnd_, nullptr, instance, nullptr);
        if (tooltip_hwnd_ != nullptr) {
            SetWindowLongPtrW(tooltip_hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            SetLayeredWindowAttributes(tooltip_hwnd_, 0, 0, LWA_ALPHA);
        }

        update_scroll(); apply_layout();
    }

    void update_toggle_text() {
        const std::wstring count = std::to_wstring(webcam_count());
        const std::wstring text = webcams_expanded_
            ? L"Hide webcams (" + count + L")  \u25B2"
            : L"Show webcams (" + count + L") - activates all  \u25BC";
        SetWindowTextW(toggle_button_, text.c_str());
    }

    void resize_window_to_client() {
        const RECT desired=window_bounds();
        RECT current{}; GetWindowRect(hwnd_,&current);
        MONITORINFO mi{sizeof(mi)};
        int y=current.top;
        if (GetMonitorInfoW(MonitorFromWindow(hwnd_,MONITOR_DEFAULTTONEAREST),&mi)) {
            y=static_cast<int>((std::clamp)(current.top,mi.rcWork.top,(std::max)(mi.rcWork.top,mi.rcWork.bottom-(desired.bottom-desired.top))));
        }
        SetWindowPos(hwnd_,nullptr,current.left,y,desired.right-desired.left,desired.bottom-desired.top,SWP_NOZORDER|SWP_NOACTIVATE);
    }

    void toggle_webcams() {
        webcams_expanded_ = !webcams_expanded_;
        for (std::size_t i = webcam_begin(); i < entries_.size(); ++i) {
            PickerEntry& entry = *entries_[i];
            ShowWindow(entry.tile, webcams_expanded_ ? SW_SHOW : SW_HIDE);
            if (!webcams_expanded_) {
                stop_entry(entry);
                entry.writer->clear();
                entry.error.clear();
                entry.started = false;
                entry.activated = false;
            }
        }
        hide_tooltip_now();
        update_toggle_text();
        compute_layout();
        resize_window_to_client();
        update_scroll(); apply_layout();
        InvalidateRect(hwnd_, nullptr, TRUE);
    }

    bool start_entry(PickerEntry& entry) {
        entry.error.clear();
        entry.started = true;

        InstanceConfig config = InstanceConfig::make_default(L"picker");
        config.source.type = entry.type;
        switch (entry.type) {
        case CaptureSourceType::monitor: {
            const Size size = fit_size(entry.source_width, entry.source_height, entry.w, entry.thumb_h);
            config.output.width = static_cast<std::uint32_t>(size.w);
            config.output.height = static_cast<std::uint32_t>(size.h);
            config.source.monitor.index = entry.monitor_index;
            config.source.monitor.device_name = entry.monitor_device_name;
            break;
        }
        case CaptureSourceType::window: {
            // Large enough for the hover tooltip; the tile just scales it down.
            const Size size = fit_size(entry.source_width, entry.source_height, kTooltipMaxWidth, kTooltipMaxHeight);
            config.output.width = static_cast<std::uint32_t>(size.w);
            config.output.height = static_cast<std::uint32_t>(size.h);
            config.source.window.hwnd = reinterpret_cast<std::uintptr_t>(entry.window_hwnd);
            config.source.window.title_hint = entry.window_title;
            break;
        }
        case CaptureSourceType::webcam:
            config.output.width = 320;
            config.output.height = 180;
            config.source.webcam.device_name_filter = entry.webcam_name;
            break;
        }
        config.output.fps = 3;

        auto slot = std::make_shared<SessionSlot>();
        slot->writer = entry.writer;
        entry.slot = slot;
        const CaptureSourceType type = entry.type;
        ++g_workers;
        std::thread([slot, config, type] {
            std::wstring error;
            auto session = capture::create_capture_session(config, *slot->writer, error);
            if (session == nullptr) {
                fail_slot(*slot, unavailable_text(type));
            } else {
                const HRESULT hr = session->start();
                if (FAILED(hr)) {
                    wchar_t code[32]{};
                    swprintf_s(code, L" (0x%08lX)", static_cast<unsigned long>(hr));
                    fail_slot(*slot, unavailable_text(type) + code);
                    session->stop();
                } else {
                    {
                        std::lock_guard lock(slot->mutex);
                        if (!slot->cancelled) {
                            slot->session = std::move(session);
                        }
                    }
                    // Still set only if the entry was stopped while starting.
                    if (session) {
                        session->stop();
                    }
                }
            }
            --g_workers;
        }).detach();
        return true;
    }

    void stop_entry(PickerEntry& entry) {
        std::shared_ptr<SessionSlot> slot = std::move(entry.slot);
        entry.slot.reset();
        if (!slot) {
            return;
        }
        {
            std::lock_guard lock(slot->mutex);
            slot->cancelled = true;
        }
        ++g_workers;
        std::thread([slot] {
            std::unique_ptr<capture::ICaptureSession> session;
            {
                std::lock_guard lock(slot->mutex);
                session = std::move(slot->session);
            }
            if (session) {
                session->stop();
            }
            --g_workers;
        }).detach();
    }
    void start_next_non_webcam_entry() {
        if (next_start_ < webcam_begin()) {
            start_entry(*entries_[next_start_++]);
        }
    }

    void start_next_webcam_entry() {
        // Webcams stay completely idle until the section is expanded, and
        // Phone Link cameras additionally wait for an explicit click. Devices
        // open one per tick so the UI never blocks on a long enumeration.
        if (!webcams_expanded_) {
            return;
        }
        for (std::size_t i = webcam_begin(); i < entries_.size(); ++i) {
            PickerEntry& entry = *entries_[i];
            if (entry.started || (entry.phone_camera && !entry.activated)) {
                continue;
            }
            start_entry(entry);
            return;
        }
    }

    void update_failures() {
        for (const auto& entry : entries_) {
            if (!entry->slot) {
                continue;
            }
            std::wstring error;
            bool stop = false;
            {
                std::lock_guard lock(entry->slot->mutex);
                if (entry->slot->failed) {
                    error = entry->slot->error;
                    stop = true;
                } else if (entry->slot->session) {
                    const capture::CaptureState state = entry->slot->session->state();
                    if (state == capture::CaptureState::failed) {
                        error = unavailable_text(entry->type) + L": " + entry->slot->session->last_error();
                        stop = true;
                    } else if (state == capture::CaptureState::source_lost) {
                        error = L"source closed";
                        stop = true;
                    }
                }
            }
            if (stop) {
                entry->error = error;
                stop_entry(*entry);
            }
        }
    }
    void on_timer() {
        start_next_non_webcam_entry();
        start_next_webcam_entry();
        update_failures();
        for (const auto& entry : entries_) {
            if (entry->tile != nullptr) {
                InvalidateRect(entry->tile, nullptr, FALSE);
            }
        }
    }

    // Draws the newest frame letterboxed into `area`; returns false if there
    // is no frame yet.
    bool draw_frame(HDC dc, PickerEntry& entry, const RECT& area) {
        std::vector<std::uint8_t> pixels;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        if (!entry.error.empty() || !entry.writer->grab_frame(pixels, width, height) || width == 0 || height == 0) {
            return false;
        }
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(info.bmiHeader);
        info.bmiHeader.biWidth = static_cast<LONG>(width);
        info.bmiHeader.biHeight = -static_cast<LONG>(height);
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;

        const double area_w = static_cast<double>(area.right - area.left);
        const double area_h = static_cast<double>(area.bottom - area.top);
        const double scale = (std::min)(area_w / width, area_h / height);
        const int draw_w = static_cast<int>(width * scale);
        const int draw_h = static_cast<int>(height * scale);
        const int draw_x = area.left + static_cast<int>((area_w - draw_w) / 2);
        const int draw_y = area.top + static_cast<int>((area_h - draw_h) / 2);
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        StretchDIBits(dc, draw_x, draw_y, draw_w, draw_h, 0, 0, width, height,
                      pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
        return true;
    }

    void paint_tile(const DRAWITEMSTRUCT& item, int index) {
        PickerEntry& entry = *entries_[static_cast<std::size_t>(index)];
        HDC dc = item.hDC;
        RECT tile_rect = item.rcItem;
        const bool hot=inten::hovered(item.hwndItem) || (item.itemState & ODS_FOCUS);
        inten::fill(dc,tile_rect,inten::blackheart);
        inten::clipped_panel(dc,tile_rect,hot?inten::bloodglass:inten::panel,hot?inten::relic:inten::seam,inten::px(5,dpi_));
        const int pad=inten::px(2,dpi_);
        RECT image_rect{pad,pad,tile_rect.right-pad,inten::px(entry.thumb_h,dpi_)};
        inten::fill(dc,image_rect,inten::blackheart);

        HFONT old_font = static_cast<HFONT>(SelectObject(dc, font_));
        SetBkMode(dc, TRANSPARENT);

        if (!draw_frame(dc, entry, image_rect)) {
            RECT text_rect = image_rect;
            text_rect.left += inten::px(6,dpi_);
            text_rect.right -= inten::px(6,dpi_);
            std::wstring status = entry.error;
            if (status.empty()) {
                if (entry.phone_camera && !entry.activated) {
                    status = L"Phone camera - click to activate preview";
                } else {
                    status = entry.type == CaptureSourceType::webcam ? L"starting webcam..." : L"waiting for frames...";
                }
            }
            SetTextColor(dc, entry.error.empty() ? inten::ash : inten::danger);
            DrawTextW(dc, status.c_str(), -1, &text_rect,
                      DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX);
        }

        inten::border(dc,image_rect,hot?inten::relic:inten::seam);
        RECT kind_rect=inten::rect(8,entry.thumb_h+3,entry.w-16,17,dpi_);
        inten::text(dc,entry.kind,kind_rect,mono_font_,hot?inten::flare:inten::relic);
        RECT label_rect=inten::rect(8,entry.thumb_h+20,entry.w-16,19,dpi_);
        inten::text(dc,entry.label,label_rect,font_,inten::ivory);
        if (item.itemState & ODS_FOCUS) inten::focus(dc,tile_rect,dpi_);

        SelectObject(dc, old_font);
    }

    // Window tiles preview in an enlarged, fading tooltip. Tiles are children
    // of the picker, so hit-testing the cursor against them is enough; the
    // tooltip itself is click-through and never steals the hover.
    int hovered_window_index() const {
        POINT point{};
        GetCursorPos(&point);
        const HWND under = WindowFromPoint(point);
        if (under == nullptr) {
            return kNoIndex;
        }
        for (std::size_t i = monitor_count_; i < webcam_begin(); ++i) {
            if (entries_[i]->tile == under) {
                return static_cast<int>(i);
            }
        }
        return kNoIndex;
    }

    void position_tooltip(PickerEntry& entry) {
        std::vector<std::uint8_t> pixels;
        std::uint32_t frame_w = 0;
        std::uint32_t frame_h = 0;
        Size inner{320, 180};
        if (entry.writer->grab_frame(pixels, frame_w, frame_h) && frame_w != 0 && frame_h != 0) {
            inner = fit_size(static_cast<int>(frame_w), static_cast<int>(frame_h), kTooltipMaxWidth, kTooltipMaxHeight);
            inner.w = (std::max)(inner.w, 240);
            inner.h = (std::max)(inner.h, 135);
        }
        const int width = inner.w + kTooltipPadding * 2;
        const int height = inner.h + kTooltipPadding * 2 + kTooltipCaptionHeight;

        POINT cursor{};
        GetCursorPos(&cursor);
        MONITORINFO monitor_info{};
        monitor_info.cbSize = sizeof(monitor_info);
        GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor_info);
        const RECT work = monitor_info.rcWork;

        int x = cursor.x - width / 2;
        int y = cursor.y - height - 20;
        if (y < work.top) {
            y = cursor.y + 28; // not enough room above the cursor
        }
        x = (std::max)(static_cast<int>(work.left), (std::min)(x, static_cast<int>(work.right) - width));
        y = (std::max)(static_cast<int>(work.top), (std::min)(y, static_cast<int>(work.bottom) - height));
        SetWindowPos(tooltip_hwnd_, HWND_TOPMOST, x, y, width, height, SWP_NOACTIVATE);
    }

    void set_tooltip_alpha() {
        SetLayeredWindowAttributes(tooltip_hwnd_, 0, static_cast<BYTE>((std::min)(255.0, (std::max)(0.0, tooltip_alpha_))), LWA_ALPHA);
    }

    void hide_tooltip_now() {
        if (tooltip_hwnd_ == nullptr) {
            return;
        }
        tooltip_alpha_ = 0.0;
        shown_index_ = kNoIndex;
        hover_index_ = kNoIndex;
        ShowWindow(tooltip_hwnd_, SW_HIDE);
    }

    void on_hover_timer() {
        if (tooltip_hwnd_ == nullptr) {
            return;
        }
        const ULONGLONG now = GetTickCount64();
        const double elapsed_ms = last_hover_tick_ms_ == 0 ? kHoverTimerMs : static_cast<double>(now - last_hover_tick_ms_);
        last_hover_tick_ms_ = now;

        const int hovered = hovered_window_index();
        if (hovered != hover_index_) {
            hover_index_ = hovered;
            hover_start_ms_ = now;
        }

        // Fade in after a steady 1s hover; if the cursor moves to another
        // tile (or away), fade the current tooltip out first.
        bool want_visible = hovered != kNoIndex && now - hover_start_ms_ >= kHoverDelayMs;
        if (shown_index_ != kNoIndex && shown_index_ != hovered) {
            want_visible = false;
        }
        if (shown_index_ == kNoIndex && want_visible) {
            shown_index_ = hovered;
            tooltip_alpha_ = 0.0;
            position_tooltip(*entries_[static_cast<std::size_t>(shown_index_)]);
            set_tooltip_alpha();
            last_tooltip_frame_ = ~0ull;
            ShowWindow(tooltip_hwnd_, SW_SHOWNOACTIVATE);
        }
        if (shown_index_ == kNoIndex) {
            return;
        }

        const double step = 255.0 * elapsed_ms / kFadeMs;
        tooltip_alpha_ += want_visible ? step : -step;
        tooltip_alpha_ = (std::min)(255.0, (std::max)(0.0, tooltip_alpha_));
        if (tooltip_alpha_ <= 0.0 && !want_visible) {
            ShowWindow(tooltip_hwnd_, SW_HIDE);
            shown_index_ = kNoIndex;
            return;
        }
        set_tooltip_alpha();

        const std::uint64_t frame = entries_[static_cast<std::size_t>(shown_index_)]->writer->frame_index();
        if (frame != last_tooltip_frame_) {
            last_tooltip_frame_ = frame;
            InvalidateRect(tooltip_hwnd_, nullptr, FALSE);
        }
    }

    void click_tile(int index) {
        PickerEntry& entry = *entries_[static_cast<std::size_t>(index)];
        if (entry.phone_camera && !entry.activated) {
            // First click only wakes the phone camera preview; a second click
            // on the live tile selects it.
            entry.activated = true;
            InvalidateRect(entry.tile, nullptr, FALSE);
            return;
        }
        select_tile(index);
    }

    void select_tile(int index) {
        if (selecting_) {
            return;
        }
        selecting_ = true;

        const PickerEntry& entry = *entries_[static_cast<std::size_t>(index)];
        SourcePickerSelection selection;
        selection.type = entry.type;
        selection.monitor_index = entry.monitor_index;
        selection.monitor_device_name = entry.monitor_device_name;
        selection.window_title = entry.window_title;
        selection.window_hwnd = reinterpret_cast<std::uintptr_t>(entry.window_hwnd);
        selection.webcam_name = entry.webcam_name;
        if (callback_ != nullptr) {
            callback_(callback_context_, selection);
        }
        DestroyWindow(hwnd_);
    }

    void shutdown() {
        if (shutdown_done_) {
            return;
        }
        shutdown_done_ = true;
        KillTimer(hwnd_, kPickerTimerId);
        KillTimer(hwnd_, kHoverTimerId);
        if (tooltip_hwnd_ != nullptr) {
            DestroyWindow(tooltip_hwnd_);
            tooltip_hwnd_ = nullptr;
        }
        for (const auto& entry : entries_) {
            stop_entry(*entry);
        }
        // Let in-flight worker threads finish so no capture session outlives
        // the process teardown, but never wait forever on a stuck source.
        for (int waited = 0; g_workers.load() > 0 && waited < 3000; waited += 10) {
            Sleep(10);
        }
    }

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    SourcePickerCallback callback_ = nullptr;
    void* callback_context_ = nullptr;
    std::vector<std::unique_ptr<PickerEntry>> entries_;
    std::size_t monitor_count_ = 0;
    std::size_t window_count_ = 0;
    std::size_t next_start_ = 0;
    bool webcams_expanded_ = false;
    int client_height_ = 0;
    int monitors_label_y_ = 0;
    int windows_label_y_ = 0;
    int bar_y_ = 0;
    UINT dpi_=96;
    int scroll_y_=0;
    HFONT font_=nullptr,heading_font_=nullptr,mono_font_=nullptr;
    HWND heading_=nullptr,subtitle_=nullptr;
    HWND monitors_label_ = nullptr;
    HWND windows_label_ = nullptr;
    HWND toggle_button_ = nullptr;
    HWND tooltip_hwnd_ = nullptr;
    int hover_index_ = kNoIndex;
    int shown_index_ = kNoIndex;
    ULONGLONG hover_start_ms_ = 0;
    ULONGLONG last_hover_tick_ms_ = 0;
    double tooltip_alpha_ = 0.0;
    std::uint64_t last_tooltip_frame_ = 0;
    bool selecting_ = false;
    bool shutdown_done_ = false;
};

LRESULT CALLBACK picker_window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        auto* self = static_cast<SourcePickerWindow*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->attach(hwnd);
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    auto* self = reinterpret_cast<SourcePickerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr) {
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }
    if (message == WM_NCDESTROY) {
        const LRESULT result = self->handle_message(message, wparam, lparam);
        delete self;
        return result;
    }
    return self->handle_message(message, wparam, lparam);
}

LRESULT CALLBACK tooltip_window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_ERASEBKGND) {
        return 1;
    }
    if (message == WM_PAINT) {
        auto* picker = reinterpret_cast<SourcePickerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (picker != nullptr) {
            picker->paint_tooltip(hwnd);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

bool register_picker_classes(HINSTANCE instance) {
    static bool registered = false;
    if (registered) {
        return true;
    }
    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = picker_window_proc;
    window_class.hInstance = instance;
    window_class.lpszClassName = kPickerClassName;
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.hbrBackground = inten::background_brush();
    window_class.hIcon = LoadIconW(instance,MAKEINTRESOURCEW(101));
    if (!RegisterClassExW(&window_class)) {
        return false;
    }

    WNDCLASSEXW tooltip_class{};
    tooltip_class.cbSize = sizeof(tooltip_class);
    tooltip_class.lpfnWndProc = tooltip_window_proc;
    tooltip_class.hInstance = instance;
    tooltip_class.lpszClassName = kTooltipClassName;
    tooltip_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&tooltip_class)) {
        return false;
    }
    registered = true;
    return true;
}

} // namespace

bool open_source_picker(HINSTANCE instance, HWND owner, SourcePickerCallback callback, void* context) {
    if (g_picker_hwnd != nullptr && IsWindow(g_picker_hwnd)) {
        SetForegroundWindow(g_picker_hwnd);
        return true;
    }
    if (!register_picker_classes(instance)) {
        return false;
    }

    auto* picker = new SourcePickerWindow(owner, callback, context);
    const RECT desired=picker->window_bounds();
    const int width = desired.right - desired.left;
    const int height = desired.bottom - desired.top;

    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    if (owner != nullptr) {
        RECT owner_rect{};
        if (GetWindowRect(owner, &owner_rect)) {
            x = owner_rect.left + ((owner_rect.right - owner_rect.left) - width) / 2;
            y = owner_rect.top + ((owner_rect.bottom - owner_rect.top) - height) / 2;
            MONITORINFO info{sizeof(info)};
            if (GetMonitorInfoW(MonitorFromWindow(owner,MONITOR_DEFAULTTONEAREST),&info)) {
                x=(std::clamp)(x,static_cast<int>(info.rcWork.left),static_cast<int>((std::max)(info.rcWork.left,info.rcWork.right-width)));
                y=(std::clamp)(y,static_cast<int>(info.rcWork.top),static_cast<int>((std::max)(info.rcWork.top,info.rcWork.bottom-height)));
            }
        }
    }

    HWND hwnd = CreateWindowExW(
        kPickerWindowExStyle,
        kPickerClassName,
        L"FyxCams  |  Source browser",
        kPickerWindowStyle,
        x, y, width, height,
        owner,
        nullptr,
        instance,
        picker);
    if (hwnd == nullptr) {
        delete picker;
        return false;
    }

    g_picker_hwnd = hwnd;
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    return true;
}

void close_source_picker() {
    if (g_picker_hwnd != nullptr && IsWindow(g_picker_hwnd)) {
        DestroyWindow(g_picker_hwnd);
    }
}

bool source_picker_open() {
    return g_picker_hwnd != nullptr && IsWindow(g_picker_hwnd);
}

bool source_picker_process_message(MSG& message) {
    return source_picker_open() && (message.hwnd==g_picker_hwnd || IsChild(g_picker_hwnd,message.hwnd)) &&
        IsDialogMessageW(g_picker_hwnd,&message);
}

} // namespace fyxcam::controller
