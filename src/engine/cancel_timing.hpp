#pragma once

#include <chrono>
#include <optional>

#include "tsumego/v1/engine_client.hpp"

namespace tsumego::v1::engine_detail {

using Clock = std::chrono::steady_clock;

[[nodiscard]] inline double Milliseconds(const Clock::duration duration) noexcept {
    return std::chrono::duration<double, std::milli>(duration).count();
}

// The three moments of a stopped request. Each is read from the clock once, where it happens, and never again.
struct StopMoments {
    std::optional<Clock::time_point> stop;               // request_stop() reached the client
    std::optional<Clock::time_point> terminate_written;  // the terminate lay completely in the engine's stdin
    std::optional<Clock::time_point> final_arrived;      // the original query's final package line was completely read
};

// The two latencies of a stopped request: each the difference of two adjacent moments, which are the same two
// differences the aggregate statistics sample. Nothing unless all three moments are on record. A request that
// was stopped before it was sent has no terminate to time; one whose final package arrived before its terminate
// was written ended by itself, so its package says nothing about how fast the engine stops. Neither is given a
// sample, and a missing one is never replaced by zero.
[[nodiscard]] inline std::optional<KataGoCancelTiming> CancelTimingOf(const StopMoments& moments) noexcept {
    if (!moments.stop.has_value() || !moments.terminate_written.has_value() || !moments.final_arrived.has_value()) {
        return std::nullopt;
    }
    return KataGoCancelTiming{
        Milliseconds(*moments.terminate_written - *moments.stop),
        Milliseconds(*moments.final_arrived - *moments.terminate_written),
    };
}

} // namespace tsumego::v1::engine_detail
