#include "fyxcam/common/paths.hpp"

#include "fyxcam/common/instance.hpp"

#include <cstdlib>
#include <stdexcept>
#include <vector>

#include <windows.h>

#include <KnownFolders.h>
#include <sddl.h>
#include <ShlObj.h>

namespace fyxcam {
namespace {

std::filesystem::path known_folder(REFKNOWNFOLDERID folder_id, const wchar_t* fallback_environment_variable) {
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(folder_id, KF_FLAG_DEFAULT, nullptr, &raw_path)) && raw_path != nullptr) {
        std::filesystem::path result(raw_path);
        CoTaskMemFree(raw_path);
        return result;
    }

    if (raw_path != nullptr) {
        CoTaskMemFree(raw_path);
    }

    if (fallback_environment_variable != nullptr) {
        wchar_t* value = nullptr;
        std::size_t value_length = 0;
        if (_wdupenv_s(&value, &value_length, fallback_environment_variable) == 0 && value != nullptr && *value != L'\0') {
            std::filesystem::path result(value);
            free(value);
            return result;
        }
        free(value);
    }

    throw std::runtime_error("Unable to resolve a required Windows folder for FyxCam");
}

} // namespace

std::wstring current_user_sid_string() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return L"unknown-user";
    }

    DWORD required_size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &required_size);
    if (required_size == 0) {
        CloseHandle(token);
        return L"unknown-user";
    }

    std::vector<std::uint8_t> buffer(required_size);
    const bool queried = GetTokenInformation(token, TokenUser, buffer.data(), required_size, &required_size) != FALSE;
    if (!queried) {
        CloseHandle(token);
        return L"unknown-user";
    }

    const auto* token_user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    LPWSTR sid_string = nullptr;
    std::wstring result = L"unknown-user";
    if (ConvertSidToStringSidW(token_user->User.Sid, &sid_string) && sid_string != nullptr) {
        result = sid_string;
        LocalFree(sid_string);
    }

    CloseHandle(token);
    return result;
}

AppPaths resolve_app_paths(const std::wstring& instance_id) {
    require_valid_instance_id(instance_id);

    AppPaths paths;
    paths.local_root = known_folder(FOLDERID_LocalAppData, L"LOCALAPPDATA") / L"FyxCam";
    paths.instance_root = paths.local_root / L"instances" / instance_id;
    paths.config_file = paths.instance_root / L"config.json";
    paths.log_dir = paths.instance_root / L"logs";
    paths.run_dir = paths.instance_root / L"run";
    paths.program_data_root = known_folder(FOLDERID_ProgramData, L"PROGRAMDATA") / L"FyxCam";
    paths.transport_dir = paths.program_data_root / L"transport";
    paths.service_log_dir = paths.program_data_root / L"logs";
    return paths;
}

void ensure_instance_directories(const AppPaths& paths) {
    std::filesystem::create_directories(paths.instance_root);
    std::filesystem::create_directories(paths.log_dir);
    std::filesystem::create_directories(paths.run_dir);
}

} // namespace fyxcam
