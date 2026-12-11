#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "fyxcam/common/adaptive_quality.hpp"
#include "fyxcam/common/config.hpp"
#include "fyxcam/common/instance.hpp"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/nv12_conversion.hpp"
#include "fyxcam/common/paths.hpp"
#include "fyxcam/transport/frame_layout.hpp"
#include "fyxcam/transport/frame_transport.hpp"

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
    config.source.webcam.device_name_filter = L"Test Webcam";
    config.capture.cursor = true;
    config.output.adaptive = false;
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
    assert(parsed.source.webcam.device_name_filter == L"Test Webcam");
    assert(parsed.capture.cursor);
    assert(!parsed.output.adaptive);

    bool rejected_invalid_json = false;
    try {
        (void)parse_config_json("{\"schemaVersion\": 1, \"instanceId\": \"bad/name\"}");
    } catch (const ConfigError&) {
        rejected_invalid_json = true;
    }
    assert(rejected_invalid_json);

    // NV12 conversion is bit-identical between the serial and parallel
    // implementations, and uses the expected BT.601 black/white levels.
    {
        constexpr std::uint32_t width = 8;
        constexpr std::uint32_t height = 4;
        constexpr std::uint32_t stride = width * 4;
        std::vector<std::uint8_t> bgra(width * height * 4);
        for (std::size_t i = 0; i < bgra.size(); ++i) {
            bgra[i] = static_cast<std::uint8_t>((i * 53u + 19u) & 0xFFu);
        }
        std::vector<std::uint8_t> serial(width * height * 3 / 2);
        std::vector<std::uint8_t> parallel(width * height * 3 / 2);
        convert_bgra_to_nv12(bgra.data(), width, height, stride, serial.data());
        convert_bgra_to_nv12_threadpool(bgra.data(), width, height, stride, parallel.data(), 4);
        assert(serial == parallel);

        const std::uint8_t black_bgra[] = {0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255, 0, 0, 0, 255};
        const std::uint8_t white_bgra[] = {255, 255, 255, 255, 255, 255, 255, 255,
                                           255, 255, 255, 255, 255, 255, 255, 255};
        std::uint8_t black_nv12[6]{};
        std::uint8_t white_nv12[6]{};
        convert_bgra_to_nv12(black_bgra, 2, 2, 8, black_nv12);
        convert_bgra_to_nv12(white_bgra, 2, 2, 8, white_nv12);
        assert(black_nv12[0] == 16 && black_nv12[4] == 128 && black_nv12[5] == 128);
        assert(white_nv12[0] == 235 && white_nv12[4] == 128 && white_nv12[5] == 128);
    }

    // Adaptive selection keeps the requested format when it fits, prefers a
    // small resolution reduction at full frame rate when necessary, and falls
    // back to the safest candidate instead of keeping an impossible format.
    {
        OutputConfig requested;
        requested.width = 2560;
        requested.height = 1440;
        requested.fps = 60;

        auto fast_estimator = [](std::uint32_t, std::uint32_t, unsigned* threads) {
            *threads = 4;
            return 5.0;
        };
        AdaptiveOutputDecision fast = choose_adaptive_output(requested, fast_estimator);
        assert(!fast.adjusted);
        assert(fast.selected.width == 2560 && fast.selected.height == 1440 && fast.selected.fps == 60);

        auto constrained_estimator = [](std::uint32_t width, std::uint32_t, unsigned* threads) {
            *threads = 4;
            return width >= 2560 ? 20.0 : 9.0;
        };
        AdaptiveOutputDecision constrained = choose_adaptive_output(requested, constrained_estimator);
        assert(constrained.adjusted);
        assert(constrained.selected.width == 1920);
        assert(constrained.selected.height == 1080);
        assert(constrained.selected.fps == 60);

        auto impossible_estimator = [](std::uint32_t, std::uint32_t, unsigned* threads) {
            *threads = 4;
            return 100.0;
        };
        AdaptiveOutputDecision impossible = choose_adaptive_output(requested, impossible_estimator);
        assert(impossible.adjusted);
        assert(impossible.selected.width == 640);
        assert(impossible.selected.height == 360);
        assert(impossible.selected.fps == 15);
    }

    const std::filesystem::path temp_root = std::filesystem::temp_directory_path() / L"FyxCams.CommonTests";
    std::filesystem::create_directories(temp_root);
    const std::filesystem::path config_path = temp_root / L"config.json";
    save_config_file(config_path, parsed);
    const InstanceConfig loaded = load_config_file(config_path);
    assert(loaded.device_name == parsed.device_name);
    auto replacement = parsed;
    replacement.device_name = L"Must not overwrite an occupied camera";
    try {
        save_config_file(config_path, replacement, ConfigWriteMode::create_new);
        assert(false && "creating a config must fail if the target already exists");
    } catch (const ConfigError&) {
        assert(load_config_file(config_path).device_name == parsed.device_name);
    }
    replacement.output.width = 321;
    replacement.output.pixel_format = PixelFormat::nv12;
    try {
        save_config_file(config_path, replacement);
        assert(false && "invalid NV12 dimensions must fail before replacing a config");
    } catch (const ConfigError&) {
        assert(load_config_file(config_path).device_name == parsed.device_name);
    }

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
    assert(!transport::create_file_backed_writer(test_transport_identity, transport_format, transport_error));
    auto camera_status = reader->camera_status();
    assert(camera_status.writer_process_id == GetCurrentProcessId());
    assert(!camera_status.registered);
    assert(camera_status.format.fps_numerator == 30);
    writer->set_camera_registered(true);
    assert(reader->camera_status().registered);
    assert(reader->last_frame_index() == 0);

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
    writer->set_camera_registered(false);
    assert(!reader->camera_status().registered);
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
        assert(logger.open(log_path, L"FyxCams.CommonTests", LogLevel::trace));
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
