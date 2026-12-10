// FyxCam.Install.exe - one-time elevated installation of the media source.
//
// The Frame Server service loads virtual camera media sources, so the COM
// registration must be machine-wide (HKLM) and the DLL must live somewhere
// Local Service can read. Both steps require elevation; run this once as
// administrator after building or deploying FyxCam.

#include "fyxcam/common/logging.hpp"

#include <iostream>
#include <string>

#include <windows.h>

namespace {

const wchar_t* kInstallDir = L"C:\\Program Files\\FyxCam";
const wchar_t* kDllName = L"FyxCam.MFSource.dll";

bool is_elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const bool ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size) != FALSE;
    CloseHandle(token);
    return ok && elevation.TokenIsElevated != 0;
}

int fail(const wchar_t* message, DWORD error) {
    std::wcerr << L"FyxCam install error: " << message << L" (0x" << std::hex << error << std::dec << L")\n";
    return 3;
}

int do_install(const std::wstring& source_dll) {
    if (!is_elevated()) {
        std::wcerr << L"FyxCam install error: installation requires elevation.\n"
                   << L"Re-run from an administrator terminal: FyxCam.Install.exe --install\n";
        return 4;
    }

    const std::wstring target = std::wstring(kInstallDir) + L"\\" + kDllName;
    if (!CreateDirectoryW(kInstallDir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        return fail(L"unable to create install directory", GetLastError());
    }

    // Frame Server locks the DLL while loaded; stop it so the file can be
    // replaced. It restarts automatically when a camera is next opened.
    system("net stop FrameServer >nul 2>nul");

    if (!CopyFileW(source_dll.c_str(), target.c_str(), FALSE)) {
        return fail(L"unable to copy FyxCam.MFSource.dll into place", GetLastError());
    }

    HMODULE dll = LoadLibraryExW(target.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (dll == nullptr) {
        return fail(L"unable to load the installed media source", GetLastError());
    }
    using RegisterFn = HRESULT(__stdcall*)();
    const auto register_fn = reinterpret_cast<RegisterFn>(GetProcAddress(dll, "DllRegisterServer"));
    if (register_fn == nullptr) {
        FreeLibrary(dll);
        return fail(L"DllRegisterServer export is missing", GetLastError());
    }
    const HRESULT hr = register_fn();
    FreeLibrary(dll);
    if (FAILED(hr)) {
        return fail(L"DllRegisterServer failed", static_cast<DWORD>(hr));
    }

    std::wcout << L"FyxCam media source installed: " << target << L"\n";
    return 0;
}

int do_uninstall() {
    if (!is_elevated()) {
        std::wcerr << L"FyxCam install error: uninstallation requires elevation.\n";
        return 4;
    }
    const std::wstring target = std::wstring(kInstallDir) + L"\\" + kDllName;

    HMODULE dll = LoadLibraryExW(target.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (dll != nullptr) {
        using RegisterFn = HRESULT(__stdcall*)();
        if (const auto unregister_fn = reinterpret_cast<RegisterFn>(GetProcAddress(dll, "DllUnregisterServer"))) {
            unregister_fn();
        }
        FreeLibrary(dll);
    }

    system("net stop FrameServer >nul 2>nul");
    if (!DeleteFileW(target.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
        return fail(L"unable to delete the installed media source", GetLastError());
    }
    std::wcout << L"FyxCam media source uninstalled\n";
    return 0;
}

void print_usage() {
    std::wcout << L"FyxCam Installer\n"
               << L"  --install [dll-path]  Copy FyxCam.MFSource.dll to Program Files and register it (elevated)\n"
               << L"  --uninstall           Remove the registration and installed DLL (elevated)\n"
               << L"  --help                Show this help\n";
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring command;
    std::wstring dll_path;

    for (int i = 1; i < argc; ++i) {
        const std::wstring argument = argv[i];
        if (argument == L"--help" || argument == L"-h") {
            print_usage();
            return 0;
        }
        if (argument == L"--install" || argument == L"--uninstall") {
            command = argument;
            if (argument == L"--install" && i + 1 < argc && argv[i + 1][0] != L'-') {
                dll_path = argv[++i];
            }
            continue;
        }
        std::wcerr << L"FyxCam install error: unknown argument: " << argument << L"\n";
        return 2;
    }

    if (command.empty()) {
        print_usage();
        return 2;
    }

    if (command == L"--uninstall") {
        return do_uninstall();
    }

    if (dll_path.empty()) {
        // Default: the DLL sitting next to the installer executable.
        wchar_t module_path[MAX_PATH * 2]{};
        const DWORD length = GetModuleFileNameW(nullptr, module_path, static_cast<DWORD>(std::size(module_path)));
        if (length == 0 || length >= std::size(module_path)) {
            return fail(L"unable to resolve the installer path", GetLastError());
        }
        dll_path = module_path;
        const std::size_t separator = dll_path.find_last_of(L"\/");
        dll_path = separator == std::wstring::npos ? std::wstring(kDllName) : dll_path.substr(0, separator + 1) + kDllName;
    }
    return do_install(dll_path);
}
