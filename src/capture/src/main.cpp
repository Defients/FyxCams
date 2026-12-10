#include "fyxcam/common/config.hpp"
#include "fyxcam/common/instance.hpp"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/paths.hpp"

#include <filesystem>
#include <iostream>
#include <string>

namespace {

void print_usage() {
    std::wcout << L"FyxCam Capture Producer (Phase 1 skeleton)\n"
               << L"Usage: FyxCam.Capture.exe [--instance <id>] [--smoke-test] [--help]\n"
               << L"  --instance <id>  Select an isolated FyxCam instance (default: default)\n"
               << L"  --smoke-test     Load config and exit successfully\n"
               << L"  --help           Show this help\n";
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring instance_id = L"default";
    bool smoke_test = false;

    for (int i = 1; i < argc; ++i) {
        const std::wstring argument = argv[i];
        if (argument == L"--help" || argument == L"-h") {
            print_usage();
            return 0;
        }
        if (argument == L"--smoke-test") {
            smoke_test = true;
            continue;
        }
        if (argument == L"--instance") {
            if (i + 1 >= argc) {
                std::wcerr << L"FyxCam error: --instance requires a value\n";
                return 2;
            }
            instance_id = argv[++i];
            continue;
        }
        std::wcerr << L"FyxCam error: unknown argument: " << argument << L"\n";
        return 2;
    }

    try {
        instance_id = fyxcam::normalize_instance_id(instance_id);
        const fyxcam::AppPaths paths = fyxcam::resolve_app_paths(instance_id);
        const fyxcam::InstanceConfig config = fyxcam::load_config_file(paths.config_file);

        fyxcam::initialize_process_logging(paths.log_dir / L"FyxCam.Capture.log", L"FyxCam.Capture", config.logging.level);
        fyxcam::process_logger().info(L"FyxCam capture skeleton started for instance '" + instance_id + L"'");

        if (smoke_test) {
            std::wcout << L"FyxCam capture configuration is valid for instance '" << instance_id << L"'\n";
            return 0;
        }

        std::wcerr << L"FyxCam capture engine is implemented in Phase 2\n";
        fyxcam::process_logger().warning(L"Capture engine requested before Phase 2 implementation");
        return 3;
    } catch (const std::exception& error) {
        std::cerr << "FyxCam error: " << error.what() << '\n';
        return 2;
    }
}
