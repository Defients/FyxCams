#include "fyxcam/common/logging.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <iterator>
#include <vector>

#include <windows.h>

namespace fyxcam {
namespace {

std::string utf8_from_wide(std::wstring_view value) {
    if (value.empty()) {
        return {};
    }

    const int bytes = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        return "<unrepresentable>";
    }

    std::string output(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), output.data(), bytes, nullptr, nullptr);
    return output;
}

std::wstring timestamp_now() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto seconds_time = system_clock::to_time_t(now);
    const auto milliseconds_part = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;

    std::tm local{};
    localtime_s(&local, &seconds_time);

    wchar_t buffer[64]{};
    std::swprintf(
        buffer,
        std::size(buffer),
        L"%04d-%02d-%02dT%02d:%02d:%02d.%03d",
        local.tm_year + 1900,
        local.tm_mon + 1,
        local.tm_mday,
        local.tm_hour,
        local.tm_min,
        local.tm_sec,
        static_cast<int>(milliseconds_part.count()));
    return buffer;
}

void trim_message_end(std::wstring& value) {
    while (!value.empty() && (value.back() == L'\r' || value.back() == L'\n' || value.back() == L' ')) {
        value.pop_back();
    }
}

} // namespace

LogLevel parse_log_level(std::wstring_view value, LogLevel fallback) noexcept {
    if (value == L"trace") return LogLevel::trace;
    if (value == L"debug") return LogLevel::debug;
    if (value == L"info") return LogLevel::info;
    if (value == L"warning") return LogLevel::warning;
    if (value == L"error") return LogLevel::error;
    return fallback;
}

std::wstring_view log_level_name(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::trace: return L"trace";
    case LogLevel::debug: return L"debug";
    case LogLevel::info: return L"info";
    case LogLevel::warning: return L"warning";
    case LogLevel::error: return L"error";
    case LogLevel::off: return L"off";
    }
    return L"unknown";
}

bool Logger::open(const std::filesystem::path& file_path, std::wstring_view process_name, LogLevel minimum_level) {
    std::lock_guard lock(mutex_);
    try {
        if (file_path.has_parent_path()) {
            std::filesystem::create_directories(file_path.parent_path());
        }
        file_.open(file_path, std::ios::binary | std::ios::app);
        if (!file_) {
            return false;
        }
        process_name_ = process_name;
        minimum_level_ = minimum_level;
        return true;
    } catch (...) {
        return false;
    }
}

void Logger::close() noexcept {
    std::lock_guard lock(mutex_);
    try {
        if (file_) {
            file_.flush();
            file_.close();
        }
    } catch (...) {
    }
}

bool Logger::is_open() const noexcept {
    std::lock_guard lock(mutex_);
    return file_.is_open();
}

LogLevel Logger::minimum_level() const noexcept {
    std::lock_guard lock(mutex_);
    return minimum_level_;
}

void Logger::set_minimum_level(LogLevel level) noexcept {
    std::lock_guard lock(mutex_);
    minimum_level_ = level;
}

void Logger::log(LogLevel level, std::wstring_view message) noexcept {
    try {
        std::lock_guard lock(mutex_);
        if (level < minimum_level_ || level == LogLevel::off) {
            return;
        }

        std::wstring line;
        line.reserve(message.size() + 128);
        line.append(timestamp_now());
        line.append(L" [pid ");
        line.append(std::to_wstring(GetCurrentProcessId()));
        line.append(L" tid ");
        line.append(std::to_wstring(GetCurrentThreadId()));
        line.append(L"] [");
        line.append(process_name_.empty() ? L"FyxCam" : process_name_);
        line.append(L"] [");
        line.append(log_level_name(level));
        line.append(L"] ");
        line.append(message);
        line.push_back(L'\n');

        if (echo_debug_output_) {
            OutputDebugStringW(line.c_str());
        }

        if (file_) {
            file_ << utf8_from_wide(line);
            file_.flush();
        }
    } catch (...) {
    }
}

Logger& process_logger() noexcept {
    static Logger logger;
    return logger;
}

bool initialize_process_logging(const std::filesystem::path& file_path, std::wstring_view process_name, LogLevel minimum_level) {
    return process_logger().open(file_path, process_name, minimum_level);
}

std::wstring hresult_message(unsigned long hr, std::wstring_view api_name) {
    LPWSTR buffer = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD length = FormatMessageW(flags, nullptr, hr, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);

    std::wstring system_message;
    if (length != 0 && buffer != nullptr) {
        system_message.assign(buffer, length);
        trim_message_end(system_message);
    }
    if (buffer != nullptr) {
        LocalFree(buffer);
    }

    wchar_t hex[16]{};
    std::swprintf(hex, std::size(hex), L"0x%08lX", hr);

    std::wstring output(api_name);
    output.append(L" failed, HRESULT ");
    output.append(hex);
    if (!system_message.empty()) {
        output.append(L": ");
        output.append(system_message);
    }
    return output;
}

} // namespace fyxcam
