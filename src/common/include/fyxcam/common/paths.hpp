#pragma once

#include <filesystem>
#include <string>

namespace fyxcam {

struct AppPaths {
    std::filesystem::path local_root;
    std::filesystem::path instance_root;
    std::filesystem::path config_file;
    std::filesystem::path log_dir;
    std::filesystem::path run_dir;
    std::filesystem::path program_data_root;
    std::filesystem::path transport_dir;
    std::filesystem::path service_log_dir;
};

[[nodiscard]] AppPaths resolve_app_paths(const std::wstring& instance_id);
[[nodiscard]] std::wstring current_user_sid_string();
void ensure_instance_directories(const AppPaths& paths);

} // namespace fyxcam
