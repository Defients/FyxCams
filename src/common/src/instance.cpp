#include "fyxcam/common/instance.hpp"

#include <cwctype>
#include <stdexcept>

namespace fyxcam {

bool is_valid_instance_id(std::wstring_view instance_id) noexcept {
    if (instance_id.empty() || instance_id.size() > max_instance_id_length) {
        return false;
    }

    for (const wchar_t ch : instance_id) {
        const bool lower_digit = ch >= L'a' && ch <= L'z' || ch >= L'0' && ch <= L'9';
        const bool separator = ch == L'-' || ch == L'_';
        if (!lower_digit && !separator) {
            return false;
        }
    }
    return true;
}

std::wstring normalize_instance_id(std::wstring_view instance_id) {
    std::wstring normalized(instance_id);
    for (wchar_t& ch : normalized) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = ch - L'A' + L'a';
        }
    }
    require_valid_instance_id(normalized);
    return normalized;
}

void require_valid_instance_id(std::wstring_view instance_id) {
    if (!is_valid_instance_id(instance_id)) {
        throw std::invalid_argument("FyxCam instance IDs must be 1-32 lowercase ASCII letters, digits, '-' or '_'");
    }
}

} // namespace fyxcam
