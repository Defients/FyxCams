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
#include <vector>

#ifdef _DEBUG
#include <crtdbg.h>
#endif

int main() {
#ifdef _DEBUG
    // Report asserts to stderr instead of a message box, which would hang CI.
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE | _CRTDBG_MODE_DEBUG);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
    std::cout << std::unitbuf;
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

    std::cout << "config/log identity tests complete" << std::endl;

    transport::TransportIdentity test_transport_identity;
    test_transport_identity.instance_id = L"transport-test";
    test_transport_identity.user_sid = current_user_sid_string();
    test_transport_identity.backing_file = temp_root / L"transport-test.fxf";
    test_transport_identity.control_pipe_name = L"test";

    VideoFormat transport_format;
    transport_format.width = 320;
    transport_format.height = 240;
    transport_format.fps_numerator = 30;
    transport_format.pixel_format = PixelFormat::bgra32;

    std::error_code transport_cleanup_ec;
    std::filesystem::remove(test_transport_identity.backing_file, transport_cleanup_ec);

    std::wstring transport_error;
    auto writer = transport::create_file_backed_writer(test_transport_identity, transport_format, transport_error);
    if (writer == nullptr) {
        std::wcerr << L"transport writer creation failed: " << transport_error << std::endl;
    }
    assert(writer != nullptr);
    auto reader = transport::open_file_backed_reader(test_transport_identity, transport_error);
    if (reader == nullptr) {
        std::wcerr << L"transport reader creation failed: " << transport_error << std::endl;
    }
    assert(reader != nullptr);

    std::vector<std::uint8_t> pixels(transport_format.payload_bytes());
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        pixels[i] = static_cast<std::uint8_t>((i * 37u) & 0xFFu);
    }

    transport::FrameView frame_view;
    frame_view.payload = pixels.data();
    frame_view.payload_bytes = pixels.size();
    frame_view.width = transport_format.width;
    frame_view.height = transport_format.height;
    frame_view.stride_bytes = transport_format.default_stride();
    frame_view.pixel_format = PixelFormat::bgra32;
    frame_view.frame_timestamp_100ns = 123456789;
    frame_view.source_timestamp_100ns = 987654321;
    std::cout << "writing first frame" << std::endl;
    assert(SUCCEEDED(writer->write_frame(frame_view)));
    std::cout << "first frame written" << std::endl;

    transport::FrameCopy frame_copy;
    std::cout << "reading first frame" << std::endl;
    const HRESULT read_hr = reader->read_latest(frame_copy);
    (void)read_hr;
    std::cout << "read_latest returned" << std::endl;
    assert(SUCCEEDED(read_hr));
    std::cout << "comparing payload" << std::endl;
    assert(frame_copy.payload == pixels);
    std::cout << "payload compare ok" << std::endl;
    assert(frame_copy.width == transport_format.width);
    assert(frame_copy.height == transport_format.height);
    assert(frame_copy.stride_bytes == transport_format.default_stride());
    assert(frame_copy.pixel_format == PixelFormat::bgra32);
    assert(frame_copy.frame_index == 1);
    assert(frame_copy.frame_timestamp_100ns == 123456789);
    assert(frame_copy.source_timestamp_100ns == 987654321);
    assert(frame_copy.state == transport::TransportState::live);
    assert(reader->last_frame_index() == 1);

    std::cout << "first frame verified" << std::endl;
    pixels[0] = 0xAB;
    assert(SUCCEEDED(writer->write_frame(frame_view)));
    assert(SUCCEEDED(reader->read_latest(frame_copy)));
    assert(frame_copy.frame_index == 2);
    assert(frame_copy.payload[0] == 0xAB);

    std::cout << "transport test complete" << std::endl;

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

    writer.reset();
    reader.reset();
    std::cout << "cleanup starting" << std::endl;
    std::filesystem::remove(config_path, ec);
    std::filesystem::remove(log_path, ec);
    std::filesystem::remove(test_transport_identity.backing_file, ec);
    std::filesystem::remove(temp_root, ec);

    std::cout << "FyxCam common tests passed" << std::endl;
    return 0;
}
