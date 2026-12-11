#pragma once

#include <cstdint>

namespace fyxcam {

struct Nv12ConversionBenchmark {
    double conversion_ms = 0.0;
    double memory_copy_ms = 0.0;
    unsigned threads = 1;

    [[nodiscard]] double estimated_pipeline_ms() const noexcept {
        // memory_copy_ms is the measured cost of the extra transport/cache
        // copies. Scheduling jitter is covered by the adaptive budget margin.
        return conversion_ms + memory_copy_ms;
    }
};

// Converts one tightly packed or strided BGRA32 frame to NV12 using BT.601
// studio-swing integer coefficients. Width and height are expected to be even
// for NV12; odd edges are nevertheless clamped rather than read out of bounds.
void convert_bgra_to_nv12_band(
    const std::uint8_t* bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t stride,
    std::uint8_t* nv12,
    std::uint32_t y_begin,
    std::uint32_t y_end);

void convert_bgra_to_nv12(
    const std::uint8_t* bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t stride,
    std::uint8_t* nv12);

// Windows thread-pool conversion used by performance-critical camera code.
// It does not create threads per frame; it reuses the process default
// thread pool and waits safely for queued work.
void convert_bgra_to_nv12_threadpool(
    const std::uint8_t* bgra,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t stride,
    std::uint8_t* nv12,
    unsigned total_threads);

// Shared sizing heuristic used by both the startup quality probe and the
// Frame Server media source. Large frames benefit from lower latency; small
// frames do not justify extra threads.
[[nodiscard]] unsigned nv12_conversion_thread_count(
    std::uint32_t width,
    std::uint32_t height) noexcept;

// Measures conversion and the extra full-frame copies inherent in the camera
// pipeline on this machine. The benchmark is intentionally small (a few frames)
// because it runs once during capture startup before camera registration.
[[nodiscard]] Nv12ConversionBenchmark benchmark_nv12_conversion(
    std::uint32_t width,
    std::uint32_t height,
    unsigned iterations = 3);

} // namespace fyxcam
