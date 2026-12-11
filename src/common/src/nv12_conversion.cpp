#include "fyxcam/common/nv12_conversion.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include <windows.h>

namespace fyxcam {
namespace {

void convert_bgra_to_nv12_band_impl(
    const std::uint8_t* bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t stride,
    std::uint8_t* nv12,
    std::uint32_t y_begin,
    std::uint32_t y_end) {
    std::uint8_t* y_plane = nv12;
    std::uint8_t* uv_plane = nv12 + static_cast<std::size_t>(width) * height;

    for (std::uint32_t y = y_begin; y < y_end; ++y) {
        const std::uint8_t* row = bgra + static_cast<std::size_t>(y) * stride;
        std::uint8_t* y_row = y_plane + static_cast<std::size_t>(y) * width;
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint32_t b = row[x * 4 + 0];
            const std::uint32_t g = row[x * 4 + 1];
            const std::uint32_t r = row[x * 4 + 2];
            y_row[x] = static_cast<std::uint8_t>(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
        }
    }

    for (std::uint32_t y = y_begin; y < y_end; y += 2) {
        std::uint8_t* uv_row = uv_plane + static_cast<std::size_t>(y / 2) * width;
        for (std::uint32_t x = 0; x < width; x += 2) {
            std::uint32_t b_sum = 0;
            std::uint32_t g_sum = 0;
            std::uint32_t r_sum = 0;
            std::uint32_t count = 0;
            for (std::uint32_t dy = 0; dy < 2; ++dy) {
                const std::uint32_t sy = y + dy;
                if (sy >= height) {
                    continue;
                }
                const std::uint8_t* row = bgra + static_cast<std::size_t>(sy) * stride;
                for (std::uint32_t dx = 0; dx < 2; ++dx) {
                    const std::uint32_t sx = x + dx;
                    if (sx >= width) {
                        continue;
                    }
                    b_sum += row[sx * 4 + 0];
                    g_sum += row[sx * 4 + 1];
                    r_sum += row[sx * 4 + 2];
                    ++count;
                }
            }
            if (count == 0) {
                count = 1;
            }
            const std::uint32_t b = b_sum / count;
            const std::uint32_t g = g_sum / count;
            const std::uint32_t r = r_sum / count;
            uv_row[x] = static_cast<std::uint8_t>(
                ((-38 * static_cast<int>(r) - 74 * static_cast<int>(g) +
                  112 * static_cast<int>(b) + 128) >> 8) + 128);
            if (x + 1 < width) {
                uv_row[x + 1] = static_cast<std::uint8_t>(
                    ((112 * static_cast<int>(r) - 94 * static_cast<int>(g) -
                      18 * static_cast<int>(b) + 128) >> 8) + 128);
            }
        }
    }
}

constexpr std::size_t nv12_conversion_max_bands = 16;

struct Nv12ConversionBand {
    std::uint32_t y_begin = 0;
    std::uint32_t y_end = 0;
};

struct Nv12ConversionContext {
    const std::uint8_t* bgra = nullptr;
    std::uint8_t* nv12 = nullptr;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
    std::array<Nv12ConversionBand, nv12_conversion_max_bands> bands{};
    std::size_t band_count = 0;
    std::atomic<std::size_t> next_band{0};
    std::atomic<std::size_t> remaining_bands{0};
    HANDLE completion_event = nullptr;
};

void process_nv12_conversion_bands(Nv12ConversionContext& context) {
    while (true) {
        const std::size_t index = context.next_band.fetch_add(1, std::memory_order_relaxed);
        if (index >= context.band_count) {
            return;
        }
        const Nv12ConversionBand band = context.bands[index];
        convert_bgra_to_nv12_band_impl(
            context.bgra,
            context.width,
            context.height,
            context.stride,
            context.nv12,
            band.y_begin,
            band.y_end);
        const std::size_t remaining = context.remaining_bands.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (remaining == 0) {
            SetEvent(context.completion_event);
        }
    }
}

void CALLBACK nv12_conversion_work_callback(PTP_CALLBACK_INSTANCE, void* parameter, TP_WORK*) {
    process_nv12_conversion_bands(*static_cast<Nv12ConversionContext*>(parameter));
}

double median(std::vector<double> values) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

} // namespace

void convert_bgra_to_nv12_band(
    const std::uint8_t* bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t stride,
    std::uint8_t* nv12,
    std::uint32_t y_begin,
    std::uint32_t y_end) {
    convert_bgra_to_nv12_band_impl(bgra, width, height, stride, nv12, y_begin, y_end);
}

void convert_bgra_to_nv12(
    const std::uint8_t* bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t stride,
    std::uint8_t* nv12) {
    convert_bgra_to_nv12_band_impl(bgra, width, height, stride, nv12, 0, height);
}

void convert_bgra_to_nv12_threadpool(
    const std::uint8_t* bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t stride,
    std::uint8_t* nv12,
    unsigned total_threads) {
    if (bgra == nullptr || nv12 == nullptr || width == 0 || height == 0) {
        return;
    }

    const std::uint32_t row_pairs = (height + 1u) / 2u;
    total_threads = (std::min)(total_threads, row_pairs);
    total_threads = (std::min)(total_threads, static_cast<std::uint32_t>(nv12_conversion_max_bands));
    if (total_threads <= 1) {
        convert_bgra_to_nv12(bgra, width, height, stride, nv12);
        return;
    }

    Nv12ConversionContext context;
    context.bgra = bgra;
    context.nv12 = nv12;
    context.width = width;
    context.height = height;
    context.stride = stride;
    context.completion_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (context.completion_event == nullptr) {
        convert_bgra_to_nv12(bgra, width, height, stride, nv12);
        return;
    }

    const std::uint32_t base_pairs = row_pairs / total_threads;
    const std::uint32_t extra_pairs = row_pairs % total_threads;
    std::uint32_t pair_begin = 0;
    for (unsigned index = 0; index < total_threads; ++index) {
        const std::uint32_t pair_count = base_pairs + (index < extra_pairs ? 1u : 0u);
        const std::uint32_t pair_end = pair_begin + pair_count;
        Nv12ConversionBand band;
        band.y_begin = pair_begin * 2u;
        band.y_end = (std::min)(height, pair_end * 2u);
        context.bands[context.band_count++] = band;
        pair_begin = pair_end;
    }
    context.remaining_bands.store(context.band_count, std::memory_order_relaxed);

    TP_WORK* work = CreateThreadpoolWork(nv12_conversion_work_callback, &context, nullptr);
    if (work == nullptr) {
        CloseHandle(context.completion_event);
        convert_bgra_to_nv12(bgra, width, height, stride, nv12);
        return;
    }

    // One callback per additional worker; the calling thread is the final
    // worker and participates in the same work-stealing loop.
    for (std::size_t index = 1; index < context.band_count; ++index) {
        SubmitThreadpoolWork(work);
    }
    process_nv12_conversion_bands(context);
    WaitForSingleObject(context.completion_event, INFINITE);

    // CloseThreadpoolWork alone releases asynchronously and does not make the
    // stack context safe. Cancel callbacks that have not started (all bands
    // are already complete) and wait for any currently executing callback.
    WaitForThreadpoolWorkCallbacks(work, TRUE);
    CloseThreadpoolWork(work);
    CloseHandle(context.completion_event);
}

unsigned nv12_conversion_thread_count(std::uint32_t width, std::uint32_t height) noexcept {
    const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
    unsigned desired = 2;
    if (pixels >= 2000000ull) {
        desired = 4;
    }
    if (pixels >= 3000000ull) {
        desired = 6;
    }

    unsigned logical = std::thread::hardware_concurrency();
    if (logical == 0) {
        logical = 2;
    }
    // Hyperthreading does not double memory throughput for this conversion.
    // Use at most half of the logical processors so a camera source does not
    // crowd out the rest of Frame Server or the desktop.
    const unsigned memory_minded_limit = (std::max)(1u, logical / 2u);
    return (std::max)(1u, (std::min)(desired, memory_minded_limit));
}

Nv12ConversionBenchmark benchmark_nv12_conversion(
    std::uint32_t width,
    std::uint32_t height,
    unsigned iterations) {
    Nv12ConversionBenchmark result;
    if (width == 0 || height == 0 || width > 8192 || height > 8192) {
        return result;
    }
    iterations = (std::max)(1u, iterations);
    result.threads = nv12_conversion_thread_count(width, height);

    const std::size_t bgra_bytes = static_cast<std::size_t>(width) * height * 4u;
    const std::size_t nv12_bytes = static_cast<std::size_t>(width) * height * 3u / 2u;
    std::vector<std::uint8_t> bgra(bgra_bytes);
    std::vector<std::uint8_t> nv12(nv12_bytes);
    std::vector<std::uint8_t> bgra_copy(bgra_bytes);
    std::vector<std::uint8_t> nv12_copy(nv12_bytes);

    for (std::size_t i = 0; i < bgra.size(); ++i) {
        bgra[i] = static_cast<std::uint8_t>((i * 37u + 11u) & 0xFFu);
    }

    const std::uint32_t stride = width * 4u;
    convert_bgra_to_nv12_threadpool(
        bgra.data(), width, height, stride, nv12.data(), result.threads);

    std::vector<double> conversion_times;
    conversion_times.reserve(iterations);
    for (unsigned iteration = 0; iteration < iterations; ++iteration) {
        const auto begin = std::chrono::steady_clock::now();
        convert_bgra_to_nv12_threadpool(
            bgra.data(), width, height, stride, nv12.data(), result.threads);
        const auto end = std::chrono::steady_clock::now();
        conversion_times.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
    }

    // In the worst case every output sample also copies the BGRA transport
    // payload once and copies the cached NV12 image into the Media Foundation
    // sample once. Measure that extra memory traffic explicitly.
    std::vector<double> copy_times;
    copy_times.reserve(iterations);
    for (unsigned iteration = 0; iteration < iterations; ++iteration) {
        const auto begin = std::chrono::steady_clock::now();
        std::memcpy(bgra_copy.data(), bgra.data(), bgra_bytes);
        std::memcpy(nv12_copy.data(), nv12.data(), nv12_bytes);
        const auto end = std::chrono::steady_clock::now();
        copy_times.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
    }
    volatile std::uint8_t copy_sink = static_cast<std::uint8_t>(bgra_copy[17] + nv12_copy[17]);
    (void)copy_sink;

    result.conversion_ms = median(std::move(conversion_times));
    result.memory_copy_ms = median(std::move(copy_times));
    return result;
}

} // namespace fyxcam
