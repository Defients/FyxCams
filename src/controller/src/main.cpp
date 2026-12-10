#include "fyxcam/common/config.hpp"
#include "fyxcam/common/instance.hpp"
#include "fyxcam/common/logging.hpp"
#include "fyxcam/common/paths.hpp"

#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include <windows.h>

#include <shellapi.h>

namespace {

void write_console(std::wstring_view text) {
    static bool attach_attempted = false;
    static HANDLE console_handle = nullptr;

    if (!attach_attempted) {
        attach_attempted = true;
        console_handle = GetStdHandle(STD_OUTPUT_HANDLE);
        if ((console_handle == nullptr || console_handle == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS)) {
            console_handle = GetStdHandle(STD_OUTPUT_HANDLE);
        }
    }

    if (console_handle != nullptr && console_handle != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        if (GetFileType(console_handle) == FILE_TYPE_CHAR) {
            WriteConsoleW(console_handle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
            WriteConsoleW(console_handle, L"\n", 1, &written, nullptr);
            return;
        }

        const int byte_count = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
        if (byte_count > 0) {
            std::string utf8(static_cast<std::size_t>(byte_count), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), utf8.data(), byte_count, nullptr, nullptr);
            utf8.push_back('\n');
            WriteFile(console_handle, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        }
    }
}

void print_usage() {
    write_console(L"FyxCam Controller (Phase 1 skeleton)");
    write_console(L"Usage: FyxCam.Controller.exe [--instance <id>] [--validate-config] [--help]");
    write_console(L"  --instance <id>      Select an isolated FyxCam instance (default: default)");
    write_console(L"  --validate-config    Create if needed, validate config.json, then exit");
    write_console(L"  --help               Show this help");
}

int run_controller(int argc, wchar_t** argv) {
    std::wstring instance_id = L"default";
    bool validate_only = false;

    for (int i = 1; i < argc; ++i) {
        const std::wstring argument = argv[i];
        if (argument == L"--help" || argument == L"-h" || argument == L"/?") {
            print_usage();
            return 0;
        }
        if (argument == L"--validate-config") {
            validate_only = true;
            continue;
        }
        if (argument == L"--instance") {
            if (i + 1 >= argc) {
                write_console(L"FyxCam error: --instance requires a value");
                return 2;
            }
            instance_id = argv[++i];
            continue;
        }
        write_console(L"FyxCam error: unknown argument: " + argument);
        return 2;
    }

    try {
        instance_id = fyxcam::normalize_instance_id(instance_id);
        const fyxcam::AppPaths paths = fyxcam::resolve_app_paths(instance_id);
        fyxcam::ensure_instance_directories(paths);

        if (!std::filesystem::exists(paths.config_file)) {
            const fyxcam::InstanceConfig defaults = fyxcam::InstanceConfig::make_default(instance_id);
            fyxcam::save_config_file(paths.config_file, defaults);
        }

        const fyxcam::InstanceConfig config = fyxcam::load_config_file(paths.config_file);
        if (config.instance_id != instance_id) {
            write_console(L"FyxCam error: config instanceId does not match --instance");
            return 2;
        }

        const std::filesystem::path log_file = paths.log_dir / L"FyxCam.Controller.log";
        fyxcam::initialize_process_logging(log_file, L"FyxCam.Controller", config.logging.level);
        fyxcam::process_logger().info(L"FyxCam controller skeleton started for instance '" + instance_id + L"'");

        if (validate_only) {
            write_console(L"FyxCam config is valid: " + paths.config_file.wstring());
            fyxcam::process_logger().info(L"Configuration validation succeeded");
            return 0;
        }

        write_console(L"FyxCam controller skeleton is valid. Capture, camera registration, and UI arrive in later phases.");
        fyxcam::process_logger().info(L"Controller exiting because runtime orchestration is not implemented in Phase 1");
        return 0;
    } catch (const std::exception& error) {
        std::string message = "FyxCam error: ";
        message += error.what();
        write_console(std::wstring(message.begin(), message.end()));
        return 2;
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return 2;
    }
    const int result = run_controller(argc, argv);
    LocalFree(argv);
    return result;
}
