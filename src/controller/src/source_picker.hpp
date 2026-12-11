#pragma once

#include "fyxcam/common/config.hpp"

#include <cstdint>
#include <string>

#include <windows.h>

namespace fyxcam::controller {

struct SourcePickerSelection {
    CaptureSourceType type = CaptureSourceType::monitor;
    std::uint32_t monitor_index = 0;
    std::wstring monitor_device_name;
    std::wstring window_title;
    std::uintptr_t window_hwnd = 0;
    std::wstring webcam_name;
};

using SourcePickerCallback = void (*)(void* context, const SourcePickerSelection& selection);

// Opens the singleton source picker above the owner window. The callback runs
// on the UI thread immediately before the picker closes after a selection.
bool open_source_picker(HINSTANCE instance, HWND owner, SourcePickerCallback callback, void* context);
void close_source_picker();
bool source_picker_open();
bool source_picker_process_message(MSG& message);

} // namespace fyxcam::controller
