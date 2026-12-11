#include "fyxcam/capture/capture_session.hpp"
#include "fyxcam/common/adaptive_quality.hpp"
#include "fyxcam/camera/virtual_camera.hpp"
#include "fyxcam/common/config.hpp"
#include "fyxcam/common/instance.hpp"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/paths.hpp"
#include "fyxcam/transport/frame_transport.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>

#include <windows.h>

namespace {

std::atomic<bool> g_stop_requested{false};

BOOL WINAPI console_ctrl_handler(DWORD control_type) {
    if (control_type == CTRL_C_EVENT || control_type == CTRL_BREAK_EVENT || control_type == CTRL_CLOSE_EVENT) {
        g_stop_requested.store(true);
        return TRUE;
    }
    return FALSE;
}

// The controller process signals this named event to request a graceful
// stop (capture teardown and camera removal). A dedicated watcher thread
// waits on it; the main loop polls g_stop_requested every 100 ms.
std::wstring make_stop_event_name(const std::wstring& instance_id) {
    return L"Local\\FyxCam.Capture.Stop." + instance_id;
}

void start_stop_event_watcher(std::wstring name) {
    std::thread([name = std::move(name)] {
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
        if (event == nullptr) {
            return;
        }
        while (!g_stop_requested.load()) {
            const DWORD wait = WaitForSingleObject(event, 500);
            if (wait == WAIT_OBJECT_0) {
                g_stop_requested.store(true);
                break;
            }
        }
        CloseHandle(event);
    }).detach();
}

void print_usage() {
    std::wcout << L"FyxCam Capture Producer\n"
               << L"Usage: FyxCams.Capture.exe [--instance <id>] [options]\n"
               << L"  --instance <id>     Select an isolated FyxCam instance (default: default)\n"
               << L"  --monitor <index>   Override source: capture monitor index\n"
               << L"  --window <title>    Override source: capture window whose title contains this text\n"
               << L"  --width <px>        Override output width\n"
               << L"  --height <px>       Override output height\n"
               << L"  --fps <n>           Override output frame rate\n"
               << L"  --no-adaptive       Use the requested output format even if it appears unsustainable\n"
               << L"  --dump-frames <dir> Write captured frames as BMP files into a directory\n"
               << L"  --frames <n>        Number of frames to dump (default: 30)\n"
               << L"  --run-seconds <n>   Run for n seconds then print stats and exit (default: unlimited)\n"
               << L"  --smoke-test        Load config and exit successfully\n"
               << L"  --help              Show this help\n";
}

// Writes a tight-packed BGRA32 frame as a bottom-up 32bpp BMP. BMP scanlines of
// 32bpp BI_RGB bitmaps are BGRX in memory order, which matches BGRA exactly.
bool write_bmp(const std::filesystem::path& path, const fyxcam::transport::FrameCopy& frame) {
    if (frame.width == 0 || frame.height == 0 ||
        frame.payload.size() < static_cast<std::size_t>(frame.width) * frame.height * 4u) {
        return false;
    }

    const std::uint32_t row_bytes = frame.width * 4u;
    const std::uint32_t image_bytes = row_bytes * frame.height;
    const std::uint32_t file_bytes = 14u + 40u + image_bytes;

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) {
        return false;
    }

    auto write_u16 = [&stream](std::uint16_t value) {
        stream.put(static_cast<char>(value & 0xFFu));
        stream.put(static_cast<char>((value >> 8u) & 0xFFu));
    };
    auto write_u32 = [&stream](std::uint32_t value) {
        stream.put(static_cast<char>(value & 0xFFu));
        stream.put(static_cast<char>((value >> 8u) & 0xFFu));
        stream.put(static_cast<char>((value >> 16u) & 0xFFu));
        stream.put(static_cast<char>((value >> 24u) & 0xFFu));
    };

    // BITMAPFILEHEADER
    stream.put('B');
    stream.put('M');
    write_u32(file_bytes);
    write_u16(0);
    write_u16(0);
    write_u32(14u + 40u);

    // BITMAPINFOHEADER
    write_u32(40u);
    write_u32(frame.width);
    write_u32(frame.height); // positive: bottom-up rows
    write_u16(1u);
    write_u16(32u);
    write_u32(0u); // BI_RGB
    write_u32(image_bytes);
    write_u32(2835u);
    write_u32(2835u);
    write_u32(0u);
    write_u32(0u);

    for (std::uint32_t row = frame.height; row-- > 0;) {
        const auto* source = frame.payload.data() + static_cast<std::size_t>(row) * frame.stride_bytes;
        stream.write(reinterpret_cast<const char*>(source), row_bytes);
    }
    return static_cast<bool>(stream);
}

} // namespace

// In-process activation test for the media source DLL (source_test.cpp).
int run_source_test(const fyxcam::InstanceConfig& config, const fyxcam::AppPaths& paths, const std::wstring& instance_id);

int wmain(int argc, wchar_t** argv) {
    std::wstring instance_id = L"default";
    std::wstring stop_event;
    bool smoke_test = false;
    bool register_camera = false;
    bool test_source = false;
    bool monitor_override = false;
    std::uint32_t monitor_index = 0;
    bool window_override = false;
    bool webcam_override = false;
    std::wstring webcam_hint;
    std::wstring window_hint;
    bool size_override = false;
    std::uint32_t width_override = 0;
    std::uint32_t height_override = 0;
    std::uint32_t fps_override = 0;
    int adaptive_override = -1;
    std::filesystem::path dump_dir;
    std::uint32_t frames_to_dump = 30;
    std::uint32_t run_seconds = 0;

    for (int i = 1; i < argc; ++i) {
        const std::wstring argument = argv[i];
        auto require_value = [&](std::wstring& value) -> bool {
            if (i + 1 >= argc) {
                std::wcerr << L"FyxCam error: " << argument << L" requires a value\n";
                return false;
            }
            value = argv[++i];
            return true;
        };

        if (argument == L"--help" || argument == L"-h") {
            print_usage();
            return 0;
        }
        if (argument == L"--smoke-test") {
            smoke_test = true;
            continue;
        }
        if (argument == L"--camera") {
            register_camera = true;
            continue;
        }
        if (argument == L"--test-source") {
            test_source = true;
            continue;
        }
        std::wstring value;
        if (argument == L"--instance") {
            if (!require_value(value)) { return 2; }
            instance_id = value;
            continue;
        }
        if (argument == L"--controller-stop-event") {
            if (!require_value(stop_event)) return 2;
            continue;
        }
        if (argument == L"--monitor") {
            if (!require_value(value)) { return 2; }
            monitor_override = true;
            monitor_index = static_cast<std::uint32_t>(std::wcstoul(value.c_str(), nullptr, 10));
            continue;
        }
        if (argument == L"--window") {
            if (!require_value(value)) { return 2; }
            window_override = true;
            window_hint = value;
            continue;
        }
        if (argument == L"--webcam") {
            webcam_override = true;
            // Optional device name filter: consume the next token only if it
            // is not another flag.
            if (i + 1 < argc && argv[i + 1][0] != L'-') {
                webcam_hint = argv[++i];
            }
            continue;
        }
        if (argument == L"--width") {
            if (!require_value(value)) { return 2; }
            size_override = true;
            width_override = static_cast<std::uint32_t>(std::wcstoul(value.c_str(), nullptr, 10));
            continue;
        }
        if (argument == L"--height") {
            if (!require_value(value)) { return 2; }
            size_override = true;
            height_override = static_cast<std::uint32_t>(std::wcstoul(value.c_str(), nullptr, 10));
            continue;
        }
        if (argument == L"--fps") {
            if (!require_value(value)) { return 2; }
            fps_override = static_cast<std::uint32_t>(std::wcstoul(value.c_str(), nullptr, 10));
            continue;
        }
        if (argument == L"--adaptive") {
            adaptive_override = 1;
            continue;
        }
        if (argument == L"--no-adaptive") {
            adaptive_override = 0;
            continue;
        }
        if (argument == L"--dump-frames") {
            if (!require_value(value)) { return 2; }
            dump_dir = value;
            continue;
        }
        if (argument == L"--frames") {
            if (!require_value(value)) { return 2; }
            frames_to_dump = static_cast<std::uint32_t>(std::wcstoul(value.c_str(), nullptr, 10));
            continue;
        }
        if (argument == L"--run-seconds") {
            if (!require_value(value)) { return 2; }
            run_seconds = static_cast<std::uint32_t>(std::wcstoul(value.c_str(), nullptr, 10));
            continue;
        }
        std::wcerr << L"FyxCam error: unknown argument: " << argument << L"\n";
        return 2;
    }

    try {
        instance_id = fyxcam::normalize_instance_id(instance_id);
        const fyxcam::AppPaths paths = fyxcam::resolve_app_paths(instance_id);
        fyxcam::InstanceConfig config = fyxcam::load_config_file(paths.config_file);
        if (config.instance_id != instance_id) throw fyxcam::ConfigError("config instanceId does not match --instance");

        if (monitor_override) {
            config.source.type = fyxcam::CaptureSourceType::monitor;
            config.source.monitor.index = monitor_index;
            config.source.monitor.device_name.clear();
        }
        if (window_override) {
            config.source.type = fyxcam::CaptureSourceType::window;
            config.source.window.hwnd = 0;
            config.source.window.title_hint = window_hint;
        }
        if (webcam_override) {
            config.source.type = fyxcam::CaptureSourceType::webcam;
            config.source.webcam.device_name_filter = webcam_hint;
        }
        if (size_override) {
            config.output.width = width_override;
            config.output.height = height_override;
        }
        if (fps_override != 0) {
            config.output.fps = fps_override;
        }
        if (adaptive_override >= 0) {
            config.output.adaptive = adaptive_override != 0;
        }
        // The WGC capture path produces BGRA32 in v1 regardless of the
        // configured camera format; conversion happens downstream if needed.
        config.output.pixel_format = fyxcam::PixelFormat::bgra32;
        config.validate();

        if (smoke_test) {
            std::wcout << L"FyxCam capture configuration is valid for instance '" << instance_id << L"'\n";
            return 0;
        }

        fyxcam::initialize_process_logging(paths.log_dir / L"FyxCams.Capture.log", L"FyxCams.Capture", config.logging.level);
        fyxcam::process_logger().info(L"FyxCam capture process started for instance '" + instance_id + L"'");
        if (!test_source) {
            SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
            start_stop_event_watcher(stop_event.empty() ? make_stop_event_name(instance_id) : std::move(stop_event));
        }

        // High-resolution camera output is expensive inside Frame Server:
        // every sample needs a full-frame transport copy and BGRA->NV12
        // conversion. Measure this machine once before creating the transport
        // or camera media type. If the requested format is unsustainable,
        // start directly at the best lower format instead of flickering and
        // then being unable to renegotiate mid-stream.
        if (config.output.adaptive) {
            try {
                const fyxcam::AdaptiveOutputDecision adaptive =
                    fyxcam::measure_and_choose_adaptive_output(config.output);
                if (adaptive.estimated_frame_ms > 0.0) {
                    std::wostringstream detail;
                    detail.setf(std::ios::fixed);
                    detail.precision(2);
                    detail << L"adaptive output check: " << config.output.width << L"x" << config.output.height
                           << L"@" << config.output.fps << L" requested, using "
                           << adaptive.selected.width << L"x" << adaptive.selected.height
                           << L"@" << adaptive.selected.fps << L" (estimated "
                           << adaptive.estimated_frame_ms << L" ms/frame, budget "
                           << adaptive.frame_budget_ms << L" ms, " << adaptive.conversion_threads
                           << L" conversion thread(s))";
                    fyxcam::process_logger().info(detail.str());
                    if (adaptive.adjusted) {
                        std::wcout << L"FyxCam adaptive output: using " << adaptive.selected.width
                                   << L"x" << adaptive.selected.height << L"@" << adaptive.selected.fps
                                   << L" instead of " << config.output.width << L"x" << config.output.height
                                   << L"@" << config.output.fps << L" for stable delivery\n";
                        config.output.width = adaptive.selected.width;
                        config.output.height = adaptive.selected.height;
                        config.output.fps = adaptive.selected.fps;
                        config.validate();
                    }
                }
            } catch (const std::exception& error) {
                fyxcam::process_logger().warning(
                    L"adaptive output probe failed; using requested format: " +
                    std::wstring(error.what(), error.what() + std::strlen(error.what())));
            }
        }

        if (test_source) {
            return run_source_test(config, paths, instance_id);
        }

        if (g_stop_requested.load()) return 0;

        const fyxcam::transport::TransportIdentity identity = fyxcam::transport::make_transport_identity(paths, instance_id);
        std::wstring transport_error;
        auto writer = fyxcam::transport::create_file_backed_writer(identity, config.output.video_format(), transport_error);
        if (writer == nullptr) {
            fyxcam::process_logger().error(transport_error);
            std::wcerr << L"FyxCam error: " << transport_error << L"\n";
            return 3;
        }

        std::wstring capture_error;
        auto session = fyxcam::capture::create_capture_session(config, *writer, capture_error);
        if (session == nullptr) {
            fyxcam::process_logger().error(capture_error);
            std::wcerr << L"FyxCam error: " << capture_error << L"\n";
            return 3;
        }

        const HRESULT start_result = session->start();
        if (FAILED(start_result)) {
            const std::wstring detail = session->last_error();
            std::wcerr << L"FyxCam error: capture failed to start (HRESULT 0x" << std::hex
                       << static_cast<unsigned long>(start_result) << std::dec << L")";
            if (!detail.empty()) {
                std::wcerr << L": " << detail;
            }
            std::wcerr << L"\n";
            return 3;
        }
        if (g_stop_requested.load()) {
            session->stop();
            return 0;
        }
        std::wcout << L"FyxCam capture running: " << config.output.width << L"x" << config.output.height
                   << L" @" << config.output.fps << L"fps from "
                   << (config.source.type == fyxcam::CaptureSourceType::monitor ? L"monitor" :
                       config.source.type == fyxcam::CaptureSourceType::window ? L"window" : L"webcam") << L"\n";

        std::unique_ptr<fyxcam::camera::IVirtualCamera> virtual_camera;
        if (register_camera) {
            std::wstring camera_error;
            virtual_camera = fyxcam::camera::create_virtual_camera(config, camera_error);
            if (virtual_camera == nullptr || FAILED(virtual_camera->start())) {
                std::wcerr << L"FyxCam error: could not register virtual camera: " << camera_error << L"\n";
                session->stop();
                return 3;
            }
            writer->set_camera_registered(true);
            std::wcout << L"FyxCam virtual camera registered: " << config.device_name << L"\n";
        }

        const auto start_time = std::chrono::steady_clock::now();

        if (!dump_dir.empty()) {
            std::filesystem::create_directories(dump_dir);
            std::wstring reader_error;
            auto reader = fyxcam::transport::open_file_backed_reader(identity, reader_error);
            if (reader == nullptr) {
                std::wcerr << L"FyxCam error: " << reader_error << L"\n";
                session->stop();
                return 3;
            }

            std::uint64_t last_index = 0;
            std::uint32_t dumped = 0;
            const auto deadline = start_time + std::chrono::seconds(60);
            while (dumped < frames_to_dump && !g_stop_requested.load() &&
                   std::chrono::steady_clock::now() < deadline) {
                if (session->state() == fyxcam::capture::CaptureState::failed ||
                    session->state() == fyxcam::capture::CaptureState::source_lost) {
                    break;
                }
                if (reader->last_frame_index() == last_index) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
                fyxcam::transport::FrameCopy frame;
                if (FAILED(reader->read_latest(frame))) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
                last_index = frame.frame_index;

                wchar_t filename[64]{};
                swprintf_s(filename, L"frame-%04u.bmp", dumped + 1);
                if (!write_bmp(dump_dir / filename, frame)) {
                    std::wcerr << L"FyxCam error: could not write " << filename << L"\n";
                    session->stop();
                    return 3;
                }
                ++dumped;
            }

            const auto elapsed = std::chrono::steady_clock::now() - start_time;
            const double seconds = std::chrono::duration<double>(elapsed).count();
            const std::uint64_t written = session->frames_written();
            session->stop();

            std::wcout << L"FyxCam capture stats: " << written << L" frames in " << seconds << L"s"
                       << L" (avg " << (seconds > 0.0 ? static_cast<double>(written) / seconds : 0.0)
                       << L" fps), dumped " << dumped << L" BMP file(s) to " << dump_dir.wstring() << L"\n";
            return dumped > 0 ? 0 : 4;
        }

        // Continuous capture mode: run until Ctrl+C, optional time limit, or failure.
        auto exit_code = fyxcam::capture::CaptureExitCode::success;
        auto last_stats_log = std::chrono::steady_clock::now();
        while (!g_stop_requested.load()) {
            const auto state = session->state();
            if (state == fyxcam::capture::CaptureState::failed) {
                std::wcerr << L"FyxCam error: capture failed: " << session->last_error() << L"\n";
                exit_code = fyxcam::capture::CaptureExitCode::runtime_failure;
                break;
            }
            if (state == fyxcam::capture::CaptureState::source_lost) {
                std::wcerr << L"FyxCam capture source lost; stopping\n";
                exit_code = fyxcam::capture::CaptureExitCode::source_lost;
                break;
            }
            if (run_seconds != 0) {
                const auto elapsed = std::chrono::steady_clock::now() - start_time;
                if (elapsed >= std::chrono::seconds(run_seconds)) {
                    break;
                }
            }
            // The heartbeat must tick even when the source produces no new
            // frames (a static screen writes nothing for seconds at a time);
            // consumers use it to distinguish a live-but-quiet writer from a
            // dead one.
            writer->update_heartbeat();

            // Periodic stats heartbeat: captures running for hours should
            // leave a diagnostic trail of frame delivery health.
            const auto now = std::chrono::steady_clock::now();
            if (now - last_stats_log >= std::chrono::seconds(30)) {
                last_stats_log = now;
                fyxcam::process_logger().info(
                    L"capture heartbeat: " + std::to_wstring(session->frames_written()) +
                    L" frames written, state " + std::to_wstring(static_cast<int>(session->state())));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        const auto elapsed = std::chrono::steady_clock::now() - start_time;
        const double seconds = std::chrono::duration<double>(elapsed).count();
        const std::uint64_t written = session->frames_written();
        writer->set_camera_registered(false);
        session->stop();
        if (virtual_camera != nullptr && FAILED(virtual_camera->remove())) {
            fyxcam::process_logger().error(L"Could not remove the virtual camera during shutdown");
            if (exit_code == fyxcam::capture::CaptureExitCode::success) {
                exit_code = fyxcam::capture::CaptureExitCode::camera_removal_failed;
            }
        }

        std::wcout << L"FyxCam capture stats: " << written << L" frames in " << seconds << L"s"
                   << L" (avg " << (seconds > 0.0 ? static_cast<double>(written) / seconds : 0.0) << L" fps)\n";
        fyxcam::process_logger().info(L"FyxCam capture process exiting with code " +
                                    std::to_wstring(static_cast<int>(exit_code)));
        return static_cast<int>(exit_code);
    } catch (const std::exception& error) {
        std::cerr << "FyxCam error: " << error.what() << '\n';
        return 2;
    }
}
