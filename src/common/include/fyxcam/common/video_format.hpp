#pragma once

#include <cstdint>

namespace fyxcam {

enum class PixelFormat : std::uint32_t {
    unknown = 0,
    bgra32 = 1,
    nv12 = 2,
};

struct VideoFormat {
    std::uint32_t width = 1920;
    std::uint32_t height = 1080;
    std::uint32_t fps_numerator = 60;
    std::uint32_t fps_denominator = 1;
    PixelFormat pixel_format = PixelFormat::bgra32;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return width >= 320 && height >= 240 && width <= 7680 && height <= 4320 &&
               fps_numerator > 0 && fps_numerator <= 120 && fps_denominator > 0 &&
               pixel_format != PixelFormat::unknown;
    }

    [[nodiscard]] constexpr std::uint32_t default_stride() const noexcept {
        return pixel_format == PixelFormat::bgra32 ? width * 4 : width;
    }

    [[nodiscard]] constexpr std::uint64_t payload_bytes() const noexcept {
        if (pixel_format == PixelFormat::bgra32) {
            return static_cast<std::uint64_t>(width) * height * 4;
        }
        if (pixel_format == PixelFormat::nv12) {
            return static_cast<std::uint64_t>(width) * height * 3 / 2;
        }
        return 0;
    }
};

} // namespace fyxcam
