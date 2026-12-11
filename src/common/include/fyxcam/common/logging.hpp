#pragma once

#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>

namespace fyxcam {

enum class LogLevel {
    trace = 0,
    debug = 1,
    info = 2,
    warning = 3,
    error = 4,
    off = 5,
};

[[nodiscard]] LogLevel parse_log_level(std::wstring_view value, LogLevel fallback = LogLevel::info) noexcept;
[[nodiscard]] std::wstring_view log_level_name(LogLevel level) noexcept;

class Logger {
public:
    Logger() = default;
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    bool open(const std::filesystem::path& file_path, std::wstring_view process_name, LogLevel minimum_level);
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] LogLevel minimum_level() const noexcept;
    void set_minimum_level(LogLevel level) noexcept;

    void log(LogLevel level, std::wstring_view message) noexcept;
    void trace(std::wstring_view message) noexcept { log(LogLevel::trace, message); }
    void debug(std::wstring_view message) noexcept { log(LogLevel::debug, message); }
    void info(std::wstring_view message) noexcept { log(LogLevel::info, message); }
    void warning(std::wstring_view message) noexcept { log(LogLevel::warning, message); }
    void error(std::wstring_view message) noexcept { log(LogLevel::error, message); }

private:
    mutable std::mutex mutex_;
    std::ofstream file_;
    std::wstring process_name_;
    LogLevel minimum_level_ = LogLevel::info;
    bool echo_debug_output_ = true;
};

Logger& process_logger() noexcept;
bool initialize_process_logging(const std::filesystem::path& file_path, std::wstring_view process_name, LogLevel minimum_level);

[[nodiscard]] std::wstring hresult_message(unsigned long hr, std::wstring_view api_name);

} // namespace fyxcam
