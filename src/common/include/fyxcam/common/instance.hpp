#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace fyxcam {

inline constexpr std::size_t max_instance_id_length = 32;

[[nodiscard]] bool is_valid_instance_id(std::wstring_view instance_id) noexcept;
[[nodiscard]] std::wstring normalize_instance_id(std::wstring_view instance_id);
void require_valid_instance_id(std::wstring_view instance_id);

} // namespace fyxcam
