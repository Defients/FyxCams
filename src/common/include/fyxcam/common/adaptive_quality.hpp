#pragma once

#include "fyxcam/common/config.hpp"

#include <cstdint>
#include <functional>

namespace fyxcam {

struct AdaptiveOutputDecision {
    OutputConfig selected;
    bool adjusted = false;
    unsigned conversion_threads = 1;
    double estimated_frame_ms = 0.0;
    double frame_budget_ms = 0.0;
};

// The estimator returns the measured per-frame cost in milliseconds and
// reports the conversion parallelism it used. It is injectable so candidate
// ordering and fallback behavior are unit-testable without timing-dependent
// benchmarks.
using Nv12FrameCostEstimator = std::function<double(
    std::uint32_t width,
    std::uint32_t height,
    unsigned* conversion_threads)>;

// Chooses the highest-quality candidate that is expected to fit within 70% of
// its frame interval. Resolution is reduced before frame rate where practical;
// the exact user-selected format is always preferred when it fits.
[[nodiscard]] AdaptiveOutputDecision choose_adaptive_output(
    const OutputConfig& requested,
    const Nv12FrameCostEstimator& cost_estimator);

// Production variant that measures this machine's BGRA->NV12 conversion and
// pipeline copy costs. Called before transport/camera creation so the camera
// never has to renegotiate its media type while streaming.
[[nodiscard]] AdaptiveOutputDecision measure_and_choose_adaptive_output(
    const OutputConfig& requested);

} // namespace fyxcam
