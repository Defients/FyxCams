// FyxCams.Install.exe - one-time elevated installation of the media source.
//
// The Frame Server service loads virtual camera media sources, so the COM
// registration must be machine-wide (HKLM) and the DLL must live somewhere
// the service account can read. Both steps require elevation.
//
// Two install modes:
//   --install   copy the DLL into Program Files and register it there
//               (default; safest for normal use)
//   --in-place  register the DLL where it already sits, no copying
//               (portable mode; the folder must stay put and remain
//               service-readable — avoid cloud-synced locations)

#include "fyxcam/common/logging.hpp"

#include <iostream>
#include <string>

#include <windows.h>

namespace {

const wchar_t* kInstallDir = L"C:\\Program Files\\FyxCam";
const wchar_t* kDllName = L"FyxCams.MFSource.dll";
const wchar_t* kClsidKeyPath = L"SOFTWARE\\Classes\\CLSID\\{5F1A8C42-9D3E-4B7A-A2E1-6C8D4F5B9A30}";
const wchar_t* kInprocKeyPath = L"SOFTWARE\\Classes\\CLSID\\{5F1A8C42-9D3E-4B7A-A2E1-6C8D4F5B9A30}\\InProcServer32";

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

int call_dll_export(const std::wstring& path, const char* export_name, const wchar_t* missing_message) {
    HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (dll == nullptr) {
        return fail(L"unable to load the media source DLL", GetLastError());
    }
    using RegisterFn = HRESULT(__stdcall*)();
    const auto fn = reinterpret_cast<RegisterFn>(GetProcAddress(dll, export_name));
    if (fn == nullptr) {
        FreeLibrary(dll);
        return fail(missing_message, GetLastError());
    }
    const HRESULT hr = fn();
    FreeLibrary(dll);
    if (FAILED(hr)) {
        return fail(missing_message, static_cast<DWORD>(hr));
    }
    return 0;
}

int do_install(const std::wstring& source_dll) {
    if (!is_elevated()) {
        std::wcerr << L"FyxCam install error: installation requires elevation.\n"
                   << L"Re-run from an administrator terminal: FyxCams.Install.exe --install\n";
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
        return fail(L"unable to copy FyxCams.MFSource.dll into place", GetLastError());
    }

    const int rc = call_dll_export(target, "DllRegisterServer", L"DllRegisterServer failed");
    if (rc != 0) {
        return rc;
    }

    std::wcout << L"FyxCam media source installed: " << target << L"\n";
    return 0;
}

int do_install_in_place(const std::wstring& source_dll) {
    if (!is_elevated()) {
        std::wcerr << L"FyxCam install error: registration requires elevation.\n";
        return 4;
    }
    if (GetFileAttributesW(source_dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return fail(L"media source DLL not found", GetLastError());
    }

    // DllRegisterServer inside the DLL resolves its own module path, so the
    // HKLM registration automatically points at this location.
    const int rc = call_dll_export(source_dll, "DllRegisterServer", L"DllRegisterServer failed");
    if (rc != 0) {
        return rc;
    }

    std::wcout << L"FyxCam media source registered in place: " << source_dll << L"\n"
               << L"NOTE: do not move or delete this folder without running --uninstall first,\n"
               << L"and keep it out of cloud-synced directories (OneDrive/Dropbox) so the\n"
               << L"Frame Server service can always read the DLL.\n";
    return 0;
}

int do_uninstall() {
    if (!is_elevated()) {
        std::wcerr << L"FyxCam install error: uninstallation requires elevation.\n";
        return 4;
    }
    const std::wstring target = std::wstring(kInstallDir) + L"\\" + kDllName;

    if (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) {
        call_dll_export(target, "DllUnregisterServer", L"DllUnregisterServer failed");
    }

    // Belt and braces: the keys are fixed, so remove them directly as well.
    // This also cleans up in-place registrations whose folder has moved.
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, kInprocKeyPath);
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, kClsidKeyPath);

    system("net stop FrameServer >nul 2>nul");
    if (!DeleteFileW(target.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
        return fail(L"unable to delete the installed media source", GetLastError());
    }
    std::wcout << L"FyxCam media source uninstalled\n";
    return 0;
}

void print_usage() {
    std::wcout << L"FyxCam Installer\n"
               << L"  --install [dll-path]  Copy FyxCams.MFSource.dll to Program Files and register it (elevated)\n"
               << L"  --in-place [dll-path] Register the DLL where it sits; no copying (elevated, portable mode)\n"
               << L"  --uninstall           Remove the registration and installed DLL (elevated)\n"
               << L"  --help                Show this help\n";
}

std::wstring default_dll_path() {
    wchar_t module_path[MAX_PATH * 2]{};
    const DWORD length = GetModuleFileNameW(nullptr, module_path, static_cast<DWORD>(std::size(module_path)));
    if (length == 0 || length >= std::size(module_path)) {
        return L"";
    }
    std::wstring path(module_path, length);
    const std::size_t separator = path.find_last_of(L"\\/");
    return separator == std::wstring::npos ? std::wstring(kDllName) : path.substr(0, separator + 1) + kDllName;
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
        if (argument == L"--install" || argument == L"--uninstall" || argument == L"--in-place") {
            command = argument;
            if (argument != L"--uninstall" && i + 1 < argc && argv[i + 1][0] != L'-') {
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
        dll_path = default_dll_path();
        if (dll_path.empty()) {
            return fail(L"unable to resolve the installer path", GetLastError());
        }
    }

    if (command == L"--in-place") {
        return do_install_in_place(dll_path);
    }
    return do_install(dll_path);
}
