#include "fyxcam/common/config.hpp"

#include "fyxcam/common/instance.hpp"

#include <cmath>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

#include <windows.h>

namespace fyxcam {
namespace {

struct JsonValue {
    enum class Type {
        null_value,
        boolean,
        number,
        string,
        array,
        object,
    };

    using Array = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue>;

    Type type = Type::null_value;
    bool boolean_value = false;
    double number_value = 0.0;
    std::string string_value;
    Array array_value;
    Object object_value;

    static JsonValue boolean(bool value) {
        JsonValue result;
        result.type = Type::boolean;
        result.boolean_value = value;
        return result;
    }

    static JsonValue number(double value) {
        JsonValue result;
        result.type = Type::number;
        result.number_value = value;
        return result;
    }

    static JsonValue string(std::string value) {
        JsonValue result;
        result.type = Type::string;
        result.string_value = std::move(value);
        return result;
    }
};

void append_utf8_code_point(std::string& output, std::uint32_t code_point) {
    if (code_point <= 0x7F) {
        output.push_back(static_cast<char>(code_point));
    } else if (code_point <= 0x7FF) {
        output.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
        output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else if (code_point <= 0xFFFF) {
        output.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
        output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else {
        output.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
        output.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
}

class JsonParser {
public:
    explicit JsonParser(std::string_view text) : text_(text) {}

    JsonValue parse_document() {
        skip_whitespace();
        JsonValue result = parse_value();
        skip_whitespace();
        if (!at_end()) {
            fail("unexpected trailing characters");
        }
        return result;
    }

private:
    std::string_view text_;
    std::size_t position_ = 0;

    [[nodiscard]] bool at_end() const noexcept { return position_ >= text_.size(); }

    [[nodiscard]] char peek() const {
        if (at_end()) {
            fail("unexpected end of JSON");
        }
        return text_[position_];
    }

    char take() {
        const char value = peek();
        ++position_;
        return value;
    }

    [[noreturn]] void fail(const std::string& message) const {
        throw ConfigError("FyxCam config JSON error at byte " + std::to_string(position_) + ": " + message);
    }

    void skip_whitespace() noexcept {
        while (!at_end()) {
            const char ch = text_[position_];
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
                break;
            }
            ++position_;
        }
    }

    void expect(char expected) {
        if (take() != expected) {
            fail(std::string("expected '") + expected + "'");
        }
    }

    bool consume_literal(std::string_view literal) {
        if (text_.substr(position_, literal.size()) == literal) {
            position_ += literal.size();
            return true;
        }
        return false;
    }

    JsonValue parse_value() {
        skip_whitespace();
        const char ch = peek();
        if (ch == '{') return parse_object();
        if (ch == '[') return parse_array();
        if (ch == '"') return JsonValue::string(parse_string());
        if (ch == '-' || (ch >= '0' && ch <= '9')) return parse_number();
        if (consume_literal("true")) return JsonValue::boolean(true);
        if (consume_literal("false")) return JsonValue::boolean(false);
        if (consume_literal("null")) return JsonValue{};
        fail("expected a JSON value");
    }

    JsonValue parse_object() {
        expect('{');
        JsonValue result;
        result.type = JsonValue::Type::object;

        skip_whitespace();
        if (peek() == '}') {
            take();
            return result;
        }

        while (true) {
            skip_whitespace();
            if (peek() != '"') {
                fail("object keys must be strings");
            }
            std::string key = parse_string();
            skip_whitespace();
            expect(':');
            JsonValue value = parse_value();
            result.object_value.emplace(std::move(key), std::move(value));

            skip_whitespace();
            const char delimiter = take();
            if (delimiter == '}') {
                break;
            }
            if (delimiter != ',') {
                fail("expected ',' or '}' in object");
            }
        }
        return result;
    }

    JsonValue parse_array() {
        expect('[');
        JsonValue result;
        result.type = JsonValue::Type::array;

        skip_whitespace();
        if (peek() == ']') {
            take();
            return result;
        }

        while (true) {
            result.array_value.push_back(parse_value());
            skip_whitespace();
            const char delimiter = take();
            if (delimiter == ']') {
                break;
            }
            if (delimiter != ',') {
                fail("expected ',' or ']' in array");
            }
        }
        return result;
    }

    std::uint32_t parse_hex4() {
        if (position_ + 4 > text_.size()) {
            fail("truncated unicode escape");
        }
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const char ch = take();
            value <<= 4;
            if (ch >= '0' && ch <= '9') value |= static_cast<std::uint32_t>(ch - '0');
            else if (ch >= 'a' && ch <= 'f') value |= static_cast<std::uint32_t>(ch - 'a' + 10);
            else if (ch >= 'A' && ch <= 'F') value |= static_cast<std::uint32_t>(ch - 'A' + 10);
            else fail("invalid unicode escape");
        }
        return value;
    }

    std::string parse_string() {
        expect('"');
        std::string output;
        while (true) {
            if (at_end()) {
                fail("unterminated string");
            }
            const char ch = take();
            if (ch == '"') {
                break;
            }
            if (static_cast<unsigned char>(ch) < 0x20) {
                fail("unescaped control character in string");
            }
            if (ch != '\\') {
                output.push_back(ch);
                continue;
            }

            const char escaped = take();
            switch (escaped) {
            case '"': output.push_back('"'); break;
            case '\\': output.push_back('\\'); break;
            case '/': output.push_back('/'); break;
            case 'b': output.push_back('\b'); break;
            case 'f': output.push_back('\f'); break;
            case 'n': output.push_back('\n'); break;
            case 'r': output.push_back('\r'); break;
            case 't': output.push_back('\t'); break;
            case 'u': {
                std::uint32_t code_point = parse_hex4();
                if (code_point >= 0xD800 && code_point <= 0xDBFF) {
                    if (position_ + 2 > text_.size() || text_[position_] != '\\' || text_[position_ + 1] != 'u') {
                        fail("high surrogate is not followed by a low surrogate");
                    }
                    position_ += 2;
                    const std::uint32_t low = parse_hex4();
                    if (low < 0xDC00 || low > 0xDFFF) {
                        fail("invalid low surrogate");
                    }
                    code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low - 0xDC00);
                } else if (code_point >= 0xDC00 && code_point <= 0xDFFF) {
                    fail("unpaired low surrogate");
                }
                append_utf8_code_point(output, code_point);
                break;
            }
            default:
                fail("invalid escape sequence");
            }
        }
        return output;
    }

    JsonValue parse_number() {
        const std::size_t start = position_;
        if (peek() == '-') {
            take();
        }
        while (!at_end() && text_[position_] >= '0' && text_[position_] <= '9') {
            ++position_;
        }
        if (!at_end() && text_[position_] == '.') {
            ++position_;
            while (!at_end() && text_[position_] >= '0' && text_[position_] <= '9') {
                ++position_;
            }
        }
        if (!at_end() && (text_[position_] == 'e' || text_[position_] == 'E')) {
            ++position_;
            if (!at_end() && (text_[position_] == '+' || text_[position_] == '-')) {
                ++position_;
            }
            while (!at_end() && text_[position_] >= '0' && text_[position_] <= '9') {
                ++position_;
            }
        }

        if (start == position_) {
            fail("invalid number");
        }

        try {
            const std::string token(text_.substr(start, position_ - start));
            std::size_t consumed = 0;
            const double value = std::stod(token, &consumed);
            if (consumed != token.size()) {
                fail("invalid number");
            }
            return JsonValue::number(value);
        } catch (const std::exception&) {
            fail("invalid number");
        }
    }
};

std::wstring wide_from_utf8(std::string_view value) {
    if (value.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) {
        throw ConfigError("FyxCam config contains invalid UTF-8");
    }
    std::wstring output(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), output.data(), length);
    return output;
}

std::string utf8_from_wide(std::wstring_view value) {
    if (value.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) {
        throw ConfigError("FyxCam config contains text that cannot be encoded as UTF-8");
    }
    std::string output(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), output.data(), length, nullptr, nullptr);
    return output;
}

const JsonValue* member(const JsonValue& object, std::string_view key) {
    if (object.type != JsonValue::Type::object) {
        return nullptr;
    }
    const auto iterator = object.object_value.find(std::string(key));
    return iterator == object.object_value.end() ? nullptr : &iterator->second;
}

const JsonValue& required_member(const JsonValue& object, std::string_view key) {
    if (const JsonValue* value = member(object, key)) {
        return *value;
    }
    throw ConfigError("FyxCam config is missing required field '" + std::string(key) + "'");
}

const JsonValue& expect_object(const JsonValue& value, std::string_view path) {
    if (value.type != JsonValue::Type::object) {
        throw ConfigError("FyxCam config field '" + std::string(path) + "' must be an object");
    }
    return value;
}

std::wstring string_field(const JsonValue& object, std::string_view key, std::wstring_view default_value, std::wstring_view path) {
    const JsonValue* value = member(object, key);
    if (value == nullptr) {
        return std::wstring(default_value);
    }
    if (value->type != JsonValue::Type::string) {
        throw ConfigError("FyxCam config field '" + utf8_from_wide(path) + "." + std::string(key) + "' must be a string");
    }
    return wide_from_utf8(value->string_value);
}

std::uint64_t number_field(const JsonValue& object, std::string_view key, std::uint64_t default_value, std::wstring_view path) {
    const JsonValue* value = member(object, key);
    if (value == nullptr) {
        return default_value;
    }
    if (value->type != JsonValue::Type::number || value->number_value < 0 || std::floor(value->number_value) != value->number_value) {
        throw ConfigError("FyxCam config field '" + utf8_from_wide(path) + "." + std::string(key) + "' must be a non-negative integer");
    }
    return static_cast<std::uint64_t>(value->number_value);
}

bool bool_field(const JsonValue& object, std::string_view key, bool default_value, std::wstring_view path) {
    const JsonValue* value = member(object, key);
    if (value == nullptr) {
        return default_value;
    }
    if (value->type != JsonValue::Type::boolean) {
        throw ConfigError("FyxCam config field '" + utf8_from_wide(path) + "." + std::string(key) + "' must be a boolean");
    }
    return value->boolean_value;
}

const JsonValue* object_field(const JsonValue& object, std::string_view key, std::wstring_view path) {
    const JsonValue* value = member(object, key);
    if (value == nullptr) {
        return nullptr;
    }
    if (value->type != JsonValue::Type::object) {
        throw ConfigError("FyxCam config field '" + utf8_from_wide(path) + "." + std::string(key) + "' must be an object");
    }
    return value;
}

std::string escape_json_string(std::string_view value) {
    std::string output;
    output.reserve(value.size() + 8);
    for (const unsigned char ch : value) {
        switch (ch) {
        case '"': output += "\\\""; break;
        case '\\': output += "\\\\"; break;
        case '\b': output += "\\b"; break;
        case '\f': output += "\\f"; break;
        case '\n': output += "\\n"; break;
        case '\r': output += "\\r"; break;
        case '\t': output += "\\t"; break;
        default:
            if (ch < 0x20) {
                constexpr char hex[] = "0123456789abcdef";
                output += "\\u00";
                output.push_back(hex[(ch >> 4) & 0xF]);
                output.push_back(hex[ch & 0xF]);
            } else {
                output.push_back(static_cast<char>(ch));
            }
        }
    }
    return output;
}

CaptureSourceType parse_source_type(const std::wstring& value) {
    if (value == L"monitor") return CaptureSourceType::monitor;
    if (value == L"window") return CaptureSourceType::window;
    if (value == L"webcam") return CaptureSourceType::webcam;
    throw ConfigError("source.type must be 'monitor' or 'window'");
}

CameraBackend parse_camera_backend(const std::wstring& value) {
    if (value == L"auto") return CameraBackend::automatic;
    if (value == L"media-foundation") return CameraBackend::media_foundation;
    if (value == L"directshow") return CameraBackend::directshow;
    throw ConfigError("camera.backend must be 'auto', 'media-foundation', or 'directshow'");
}

std::wstring camera_backend_name(CameraBackend backend) {
    switch (backend) {
    case CameraBackend::automatic: return L"auto";
    case CameraBackend::media_foundation: return L"media-foundation";
    case CameraBackend::directshow: return L"directshow";
    }
    return L"auto";
}

} // namespace

VideoFormat OutputConfig::video_format() const noexcept {
    VideoFormat format;
    format.width = width;
    format.height = height;
    format.fps_numerator = fps;
    format.fps_denominator = 1;
    format.pixel_format = pixel_format;
    return format;
}

std::wstring pixel_format_name(PixelFormat format) {
    switch (format) {
    case PixelFormat::bgra32: return L"bgra32";
    case PixelFormat::nv12: return L"nv12";
    case PixelFormat::unknown: break;
    }
    return L"unknown";
}

PixelFormat parse_pixel_format(std::wstring_view value) {
    if (value == L"bgra32") return PixelFormat::bgra32;
    if (value == L"nv12") return PixelFormat::nv12;
    throw ConfigError("output.pixelFormat must be 'bgra32' or 'nv12'");
}

InstanceConfig InstanceConfig::make_default(std::wstring_view instance_id) {
    InstanceConfig config;
    config.instance_id = normalize_instance_id(instance_id);
    config.device_name = L"FyxCam " + config.instance_id;
    return config;
}

void InstanceConfig::validate() const {
    if (schema_version != 1) {
        throw ConfigError("schemaVersion must be 1");
    }
    try {
        require_valid_instance_id(instance_id);
    } catch (const std::invalid_argument& error) {
        throw ConfigError(error.what());
    }
    if (device_name.empty() || device_name.size() > 96) {
        throw ConfigError("deviceName must be 1-96 characters");
    }
    if (!output.video_format().valid()) {
        throw ConfigError("output video format is outside supported bounds");
    }
    if (output.pixel_format == PixelFormat::nv12 && (output.width % 2 != 0 || output.height % 2 != 0)) {
        throw ConfigError("NV12 output requires even width and height");
    }
}

InstanceConfig parse_config_json(std::string_view json_text) {
    JsonParser parser(json_text);
    const JsonValue root = parser.parse_document();
    expect_object(root, "$");

    if (member(root, "schemaVersion") == nullptr || member(root, "instanceId") == nullptr) {
        throw ConfigError("FyxCam config requires schemaVersion and instanceId");
    }

    InstanceConfig config;
    config.schema_version = static_cast<std::uint32_t>(number_field(root, "schemaVersion", 1, L"$"));
    config.instance_id = string_field(root, "instanceId", L"default", L"$");
    config.device_name = string_field(root, "deviceName", L"FyxCam " + config.instance_id, L"$");

    if (const JsonValue* source = object_field(root, "source", L"$")) {
        config.source.type = parse_source_type(string_field(*source, "type", L"monitor", L"source"));
        if (const JsonValue* monitor = object_field(*source, "monitor", L"source")) {
            config.source.monitor.index = static_cast<std::uint32_t>(number_field(*monitor, "index", 0, L"source.monitor"));
            config.source.monitor.device_name = string_field(*monitor, "deviceName", L"", L"source.monitor");
        }
        if (const JsonValue* window = object_field(*source, "window", L"source")) {
            config.source.window.hwnd = static_cast<std::uintptr_t>(number_field(*window, "hwnd", 0, L"source.window"));
            config.source.window.title_hint = string_field(*window, "titleHint", L"", L"source.window");
            config.source.window.process_name = string_field(*window, "processName", L"", L"source.window");
        }
        if (const JsonValue* webcam = object_field(*source, "webcam", L"source")) {
            config.source.webcam.device_name_filter = string_field(*webcam, "deviceNameFilter", L"", L"source.webcam");
        }
    }

    if (const JsonValue* output = object_field(root, "output", L"$")) {
        config.output.width = static_cast<std::uint32_t>(number_field(*output, "width", 1920, L"output"));
        config.output.height = static_cast<std::uint32_t>(number_field(*output, "height", 1080, L"output"));
        config.output.fps = static_cast<std::uint32_t>(number_field(*output, "fps", 60, L"output"));
        config.output.pixel_format = parse_pixel_format(string_field(*output, "pixelFormat", L"bgra32", L"output"));
        config.output.adaptive = bool_field(*output, "adaptive", true, L"output");
    }

    if (const JsonValue* capture = object_field(root, "capture", L"$")) {
        config.capture.cursor = bool_field(*capture, "cursor", false, L"capture");
    }

    if (const JsonValue* camera = object_field(root, "camera", L"$")) {
        config.camera.backend = parse_camera_backend(string_field(*camera, "backend", L"auto", L"camera"));
        const std::wstring lifetime = string_field(*camera, "lifetime", L"session", L"camera");
        if (lifetime != L"session") {
            throw ConfigError("camera.lifetime must be 'session' in v1");
        }
        const std::wstring access = string_field(*camera, "access", L"current-user", L"camera");
        if (access != L"current-user") {
            throw ConfigError("camera.access must be 'current-user' in v1");
        }
    }

    if (const JsonValue* logging = object_field(root, "logging", L"$")) {
        config.logging.level = parse_log_level(string_field(*logging, "level", L"info", L"logging"), LogLevel::info);
    }

    config.validate();
    return config;
}

std::string config_to_json(const InstanceConfig& config) {
    std::ostringstream output;
    output << "{\n";
    output << "  \"schemaVersion\": " << config.schema_version << ",\n";
    output << "  \"instanceId\": \"" << escape_json_string(utf8_from_wide(config.instance_id)) << "\",\n";
    output << "  \"deviceName\": \"" << escape_json_string(utf8_from_wide(config.device_name)) << "\",\n";
    output << "  \"source\": {\n";
    output << "    \"type\": \"" << (config.source.type == CaptureSourceType::monitor ? "monitor" : config.source.type == CaptureSourceType::webcam ? "webcam" : "window") << "\",\n";
    output << "    \"monitor\": {\n";
    output << "      \"index\": " << config.source.monitor.index << ",\n";
    output << "      \"deviceName\": \"" << escape_json_string(utf8_from_wide(config.source.monitor.device_name)) << "\"\n";
    output << "    },\n";
    output << "    \"window\": {\n";
    output << "      \"hwnd\": " << static_cast<std::uint64_t>(config.source.window.hwnd) << ",\n";
    output << "      \"titleHint\": \"" << escape_json_string(utf8_from_wide(config.source.window.title_hint)) << "\",\n";
    output << "      \"processName\": \"" << escape_json_string(utf8_from_wide(config.source.window.process_name)) << "\"\n";
    output << "    },\n";
    output << "    \"webcam\": {\n";
    output << "      \"deviceNameFilter\": \"" << escape_json_string(utf8_from_wide(config.source.webcam.device_name_filter)) << "\"\n";
    output << "    }\n";
    output << "  },\n";
    output << "  \"output\": {\n";
    output << "    \"width\": " << config.output.width << ",\n";
    output << "    \"height\": " << config.output.height << ",\n";
    output << "    \"fps\": " << config.output.fps << ",\n";
    output << "    \"pixelFormat\": \"" << escape_json_string(utf8_from_wide(pixel_format_name(config.output.pixel_format))) << "\",\n";
    output << "    \"adaptive\": " << (config.output.adaptive ? "true" : "false") << "\n";
    output << "  },\n";
    output << "  \"capture\": {\n";
    output << "    \"cursor\": " << (config.capture.cursor ? "true" : "false") << "\n";
    output << "  },\n";
    output << "  \"camera\": {\n";
    output << "    \"backend\": \"" << escape_json_string(utf8_from_wide(camera_backend_name(config.camera.backend))) << "\",\n";
    output << "    \"lifetime\": \"session\",\n";
    output << "    \"access\": \"current-user\"\n";
    output << "  },\n";
    output << "  \"logging\": {\n";
    output << "    \"level\": \"" << escape_json_string(utf8_from_wide(std::wstring(log_level_name(config.logging.level)))) << "\"\n";
    output << "  }\n";
    output << "}\n";
    return output.str();
}

InstanceConfig load_config_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw ConfigError("unable to open FyxCam config file: " + path.string());
    }
    std::ostringstream contents;
    contents << input.rdbuf();
    return parse_config_json(contents.str());
}

void save_config_file(const std::filesystem::path& path, const InstanceConfig& config) {
    config.validate();
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path());
    }

    std::filesystem::path temporary_path = path;
    temporary_path += L".tmp";

    {
        std::ofstream output(temporary_path, std::ios::binary | std::ios::trunc);
        if (!output) {
            throw ConfigError("unable to write temporary FyxCam config file: " + temporary_path.string());
        }
        output << config_to_json(config);
        output.flush();
        if (!output) {
            throw ConfigError("unable to flush temporary FyxCam config file: " + temporary_path.string());
        }
    }

    if (!MoveFileExW(temporary_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        throw ConfigError("unable to atomically replace FyxCam config file, Win32 error " + std::to_string(GetLastError()));
    }
}

} // namespace fyxcam
