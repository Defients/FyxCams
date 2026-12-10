#include "fyxcam/common/config.hpp"
#include "fyxcam/common/instance.hpp"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/paths.hpp"
#include "fyxcam/transport/frame_layout.hpp"
#include "fyxcam/transport/frame_transport.hpp"

#include <cassert>
#include <filesystem>
#include <iostream>
#include <string>

int main() {
    using namespace fyxcam;

    assert(is_valid_instance_id(L"default"));
    assert(is_valid_instance_id(L"cam-1_test"));
    assert(!is_valid_instance_id(L""));
    assert(!is_valid_instance_id(L"Cam"));
    assert(!is_valid_instance_id(L"bad/name"));
    assert(normalize_instance_id(L"Cam1") == L"cam1");

    static_assert(transport::frame_transport_header_size == 256);
    static_assert(sizeof(transport::FrameHeader) == 256);
    static_assert(offsetof(transport::FrameHeader, sequence) == 56);

    InstanceConfig config = InstanceConfig::make_default(L"Cam1");
    assert(config.instance_id == L"cam1");
    assert(config.device_name == L"FyxCam cam1");
    config.output.width = 1280;
    config.output.height = 720;
    config.output.fps = 30;
    config.output.pixel_format = PixelFormat::nv12;
    config.device_name = L"FyxCam Test Camera";
    config.source.type = CaptureSourceType::window;
    config.source.window.title_hint = L"Notepad";
    config.capture.cursor = true;
    config.validate();

    const std::string json = config_to_json(config);
    const InstanceConfig parsed = parse_config_json(json);
    assert(parsed.instance_id == config.instance_id);
    assert(parsed.device_name == config.device_name);
    assert(parsed.output.width == 1280);
    assert(parsed.output.height == 720);
    assert(parsed.output.fps == 30);
    assert(parsed.output.pixel_format == PixelFormat::nv12);
    assert(parsed.source.type == CaptureSourceType::window);
    assert(parsed.source.window.title_hint == L"Notepad");
    assert(parsed.capture.cursor);

    bool rejected_invalid_json = false;
    try {
        (void)parse_config_json("{\"schemaVersion\": 1, \"instanceId\": \"bad/name\"}");
    } catch (const ConfigError&) {
        rejected_invalid_json = true;
    }
    assert(rejected_invalid_json);

    const std::filesystem::path temp_root = std::filesystem::temp_directory_path() / L"FyxCam.CommonTests";
    std::filesystem::create_directories(temp_root);
    const std::filesystem::path config_path = temp_root / L"config.json";
    save_config_file(config_path, parsed);
    const InstanceConfig loaded = load_config_file(config_path);
    assert(loaded.device_name == parsed.device_name);

    const std::filesystem::path log_path = temp_root / L"test.log";
    std::error_code ec;
    std::filesystem::remove(log_path, ec);
    {
        Logger logger;
        assert(logger.open(log_path, L"FyxCam.CommonTests", LogLevel::trace));
        logger.info(L"FyxCam logging test");
        logger.close();
    }
    assert(std::filesystem::file_size(log_path) > 0);

    const AppPaths paths = resolve_app_paths(L"cam1");
    const transport::TransportIdentity identity = transport::make_transport_identity(paths, L"cam1");
    assert(identity.backing_file.filename().wstring().find(L"cam1") != std::wstring::npos);
    assert(identity.control_pipe_name.find(L"FyxCam.Control.") != std::wstring::npos);

    std::filesystem::remove(config_path, ec);
    std::filesystem::remove(log_path, ec);
    std::filesystem::remove(temp_root, ec);

    std::cout << "FyxCam common tests passed\n";
    return 0;
}
