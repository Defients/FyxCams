#include "fyxcam/common/adaptive_quality.hpp"

#include "fyxcam/common/nv12_conversion.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>
#include <vector>

namespace fyxcam {
namespace {

constexpr double kFrameIntervalBudgetFraction = 0.70;

struct QualityCandidate {
    OutputConfig output;
    double quality = 0.0;
};

std::uint32_t even_floor(double value) {
    const std::uint32_t integer = static_cast<std::uint32_t>(value);
    return integer - (integer % 2u);
}

std::vector<QualityCandidate> build_candidates(const OutputConfig& requested) {
    struct Scale {
        std::uint32_t numerator;
        std::uint32_t denominator;
    };
    constexpr Scale scales[] = {
        {1, 1},
        {3, 4},
        {1, 2},
        {3, 8},
        {1, 4},
    };
    constexpr std::uint32_t fps_divisors[] = {1, 2, 4};

    std::vector<QualityCandidate> candidates;
    for (const Scale scale : scales) {
        for (const std::uint32_t divisor : fps_divisors) {
            if (divisor != 1 && requested.fps <= 15) {
                continue;
            }
            std::uint32_t fps = requested.fps / divisor;
            if (divisor != 1 && fps < 15) {
                fps = 15;
            }
            if (fps == 0) {
                continue;
            }

            OutputConfig output = requested;
            output.width = (std::max)(320u, even_floor(
                static_cast<double>(requested.width) * scale.numerator / scale.denominator));
            output.height = (std::max)(240u, even_floor(
                static_cast<double>(requested.height) * scale.numerator / scale.denominator));
            output.fps = fps;

            const bool duplicate = std::any_of(
                candidates.begin(), candidates.end(), [&](const QualityCandidate& existing) {
                    return existing.output.width == output.width &&
                           existing.output.height == output.height &&
                           existing.output.fps == output.fps;
                });
            if (duplicate) {
                continue;
            }

            const double scale_factor = static_cast<double>(scale.numerator) /
                                        static_cast<double>(scale.denominator);
            const double fps_ratio = static_cast<double>(fps) /
                                     static_cast<double>((std::max)(1u, requested.fps));
            QualityCandidate candidate;
            candidate.output = output;
            // Square-root fps weighting favors motion smoothness while still
            // treating resolution as valuable for desktop/text capture.
            candidate.quality = scale_factor * std::sqrt(fps_ratio);
            candidates.push_back(candidate);
        }
    }

    std::sort(candidates.begin(), candidates.end(), [](const QualityCandidate& left, const QualityCandidate& right) {
        if (left.quality != right.quality) {
            return left.quality > right.quality;
        }
        const std::uint64_t left_pixels = static_cast<std::uint64_t>(left.output.width) * left.output.height;
        const std::uint64_t right_pixels = static_cast<std::uint64_t>(right.output.width) * right.output.height;
        return left_pixels > right_pixels;
    });
    return candidates;
}

double measured_nv12_frame_cost(
    std::uint32_t width,
    std::uint32_t height,
    unsigned* conversion_threads) {
    const Nv12ConversionBenchmark benchmark = benchmark_nv12_conversion(width, height, 3);
    if (conversion_threads != nullptr) {
        *conversion_threads = benchmark.threads;
    }
    return benchmark.estimated_pipeline_ms();
}

} // namespace

AdaptiveOutputDecision choose_adaptive_output(
    const OutputConfig& requested,
    const Nv12FrameCostEstimator& cost_estimator) {
    AdaptiveOutputDecision decision;
    decision.selected = requested;
    if (!requested.video_format().valid() || !cost_estimator) {
        return decision;
    }

    const std::vector<QualityCandidate> candidates = build_candidates(requested);
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::pair<double, unsigned>> cost_cache;
    const auto cost_for = [&](std::uint32_t width, std::uint32_t height, unsigned* threads) {
        const auto key = std::make_pair(width, height);
        const auto existing = cost_cache.find(key);
        if (existing != cost_cache.end()) {
            *threads = existing->second.second;
            return existing->second.first;
        }
        unsigned measured_threads = 1;
        const double measured = cost_estimator(width, height, &measured_threads);
        cost_cache.emplace(key, std::make_pair(measured, measured_threads));
        *threads = measured_threads;
        return measured;
    };
    for (const QualityCandidate& candidate : candidates) {
        unsigned threads = 1;
        const double estimated_ms = cost_for(
            candidate.output.width, candidate.output.height, &threads);
        if (estimated_ms <= 0.0) {
            continue;
        }
        const double budget_ms = 1000.0 / static_cast<double>(candidate.output.fps) *
                                 kFrameIntervalBudgetFraction;
        if (estimated_ms <= budget_ms) {
            decision.selected = candidate.output;
            decision.adjusted = candidate.output.width != requested.width ||
                                candidate.output.height != requested.height ||
                                candidate.output.fps != requested.fps;
            decision.conversion_threads = threads;
            decision.estimated_frame_ms = estimated_ms;
            decision.frame_budget_ms = budget_ms;
            return decision;
        }
    }

    // Even the cheapest candidate did not meet the ideal budget. Use it anyway
    // when it exists: stable low-quality output is more useful than a camera
    // that attempts a mode the machine demonstrably cannot sustain.
    if (!candidates.empty()) {
        const QualityCandidate& cheapest = candidates.back();
        unsigned threads = 1;
        const double estimated_ms = cost_for(
            cheapest.output.width, cheapest.output.height, &threads);
        decision.selected = cheapest.output;
        decision.adjusted = cheapest.output.width != requested.width ||
                            cheapest.output.height != requested.height ||
                            cheapest.output.fps != requested.fps;
        decision.conversion_threads = threads;
        decision.estimated_frame_ms = estimated_ms;
        decision.frame_budget_ms = 1000.0 / static_cast<double>(cheapest.output.fps) *
                                   kFrameIntervalBudgetFraction;
    }
    return decision;
}

AdaptiveOutputDecision measure_and_choose_adaptive_output(const OutputConfig& requested) {
    return choose_adaptive_output(requested, measured_nv12_frame_cost);
}

} // namespace fyxcam
