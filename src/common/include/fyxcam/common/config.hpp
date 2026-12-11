#pragma once

#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/video_format.hpp"

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>

namespace fyxcam {

class ConfigError : public std::runtime_error {
public:
    explicit ConfigError(const std::string& message) : std::runtime_error(message) {}
};

enum class CaptureSourceType {
    monitor,
    window,
    webcam,
};

enum class CameraBackend {
    automatic,
    media_foundation,
    directshow,
};

enum class CameraLifetime {
    session,
};

enum class CameraAccess {
    current_user,
};

struct MonitorSourceConfig {
    std::uint32_t index = 0;
    std::wstring device_name;
};

struct WindowSourceConfig {
    std::uintptr_t hwnd = 0;
    std::wstring title_hint;
    std::wstring process_name;
};

struct WebcamSourceConfig {
    std::wstring device_name_filter;
};

struct CaptureSourceConfig {
    CaptureSourceType type = CaptureSourceType::monitor;
    MonitorSourceConfig monitor;
    WindowSourceConfig window;
    WebcamSourceConfig webcam;
};

struct OutputConfig {
    std::uint32_t width = 1920;
    std::uint32_t height = 1080;
    std::uint32_t fps = 60;
    PixelFormat pixel_format = PixelFormat::bgra32;
    bool adaptive = true;

    [[nodiscard]] VideoFormat video_format() const noexcept;
};

struct CaptureSettings {
    bool cursor = false;
};

struct CameraConfig {
    CameraBackend backend = CameraBackend::automatic;
    CameraLifetime lifetime = CameraLifetime::session;
    CameraAccess access = CameraAccess::current_user;
};

struct LoggingConfig {
    LogLevel level = LogLevel::info;
};

struct InstanceConfig {
    std::uint32_t schema_version = 1;
    std::wstring instance_id = L"default";
    std::wstring device_name = L"FyxCam default";
    CaptureSourceConfig source;
    OutputConfig output;
    CaptureSettings capture;
    CameraConfig camera;
    LoggingConfig logging;

    [[nodiscard]] static InstanceConfig make_default(std::wstring_view instance_id);
    void validate() const;
};

[[nodiscard]] InstanceConfig parse_config_json(std::string_view json_text);
[[nodiscard]] std::string config_to_json(const InstanceConfig& config);
[[nodiscard]] InstanceConfig load_config_file(const std::filesystem::path& path);
enum class ConfigWriteMode { replace, create_new };
void save_config_file(const std::filesystem::path& path, const InstanceConfig& config,
                      ConfigWriteMode mode = ConfigWriteMode::replace);

[[nodiscard]] std::wstring pixel_format_name(PixelFormat format);
[[nodiscard]] PixelFormat parse_pixel_format(std::wstring_view value);

} // namespace fyxcam
