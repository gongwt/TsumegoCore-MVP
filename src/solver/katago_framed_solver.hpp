#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include <boost/asio/awaitable.hpp>

#include "framing/tsumego_framer.hpp"
#include "solver/ranker.hpp"
#include "solver/subtree_verifier.hpp"
#include "solver/tree_distiller.hpp"
#include "tsumego/v1/engine_client.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

struct PerQueryCancelTimings {
    std::optional<double> cancel_dispatch_ms;
    std::optional<double> stop_confirm_ms;
};

enum class PostSelectionFaultInjection : uint8_t {
    kNone                = 0,
    kTier2Error          = 1,
    kRankerError         = 2,
    kPartitionCheckError = 3,
};

struct StagePerfCounters {
    uint64_t wall_us = 0;
    uint64_t thread_cpu_us = 0;
    uint32_t queries = 0;
    uint64_t visits = 0;
    uint64_t queue_ms = 0;
};

struct QueryPerfRecord {
    std::string query_id;
    std::string budget_stage; // root_probe | focus_refill | tier2 | fallback (frozen schema stage)
    std::string exec_stage;   // tier1_probes | stability_deepening | tier2_verification | classification_and_ko_sente | fallback_sweep
    std::string probe_id;     // strict | lenient | equal
    uint32_t visits = 0;
    uint32_t elapsed_ms = 0;
    std::optional<uint32_t> queue_ms;
    std::string queue_ms_reason; // measured_submit_to_dispatch_ms | not_reported_by_engine_client | not_captured_by_proxy
};

struct CandidateProbeAdoptionRecord {
    std::string query_id;
    std::string visits_source;     // root_move_info | focus_refill_single_step | stability_deepening | fallback_single_step
    std::string response_location; // move_infos[move=<mv>] | root_visits
    uint32_t visits = 0;
    std::optional<std::string> raw_first_reply; // nullopt when PV has no reply beyond candidate
    bool top_reply_is_artificial = false;
    bool secondary_artificial_ignored = false;
    // R5 (R4-P1-1): Effective PV adopted by solver & inheritance provenance when raw reply is absent.
    std::string first_reply_source = "none"; // raw_response | inherited_from_prior_probe | none
    std::vector<std::string> effective_pv;
    std::optional<std::string> effective_first_reply;
    bool effective_top_reply_is_artificial = false;
    bool pv_inherited = false;
    std::optional<std::string> inherited_from_query_id;
    std::optional<std::string> inherited_from_response_location;
};

struct CandidateEvidenceRecord {
    MoveOrPass move;
    bool evaluated = false;
    std::optional<CandidateProbeAdoptionRecord> strict_probe;
    std::optional<CandidateProbeAdoptionRecord> lenient_probe;
    std::optional<CandidateProbeAdoptionRecord> equal_probe;
    std::string artificial_dependency_disposition = "none"; // none | blocked_unresolved | secondary_ignored_legal_top
};

struct SolverStagePerfStats {
    StagePerfCounters root_rule_check;
    StagePerfCounters framing;
    StagePerfCounters tier1_probes;
    StagePerfCounters stability_deepening;
    StagePerfCounters tier2_verification;
    StagePerfCounters classification_and_ko_sente;
    StagePerfCounters fallback_sweep;
    StagePerfCounters ranking_and_distill;
    uint64_t tt_hits = 0;
    uint64_t tt_misses = 0;
    uint32_t f1_analyze_calls = 0;
    std::vector<QueryPerfRecord> query_records;
    std::vector<CandidateEvidenceRecord> candidate_evidence;
};

struct KataGoFramedSolverOptions {
    SolverConfig solver_config;
    FramingConfig framing_config;
    KataGoOverrideSettings override_settings;
    std::string problem_id = "problem";
    std::string manifest_sha256 = std::string(64U, '0');
    bool run_tier2_verification = true;
    bool run_fallback_sweep = true;
    uint32_t tier2_max_replies_per_ply = 2U;
    uint32_t tier2_max_concurrent_or_candidates = 1U;
    uint32_t tier2_max_concurrent_and_replies = 1U;
    uint32_t tier2_min_reply_visits = 1U;
    std::function<uint32_t()> elapsed_ms_clock;
    std::function<std::optional<PerQueryCancelTimings>(const std::string& query_id)>
        query_cancel_timing_provider;
    PostSelectionFaultInjection inject_post_selection_fault = PostSelectionFaultInjection::kNone;
    SolverStagePerfStats* perf_stats_out = nullptr;
};

/// Non-blocking single-slot latest-wins adapter bridging synchronous `on_progress`
/// callbacks on the solver strand to a slower external consumer thread without ever
/// blocking the solver or dropping terminal `SolveStage::kCompleted`.
class LatestWinsProgressSinkAdapter final : public ISolveProgressSink {
public:
    void on_progress(const SolveProgressEvent& event) noexcept override;

    /// Waits up to `timeout` (or until `kCompleted` / stop request) and atomically swaps out
    /// the latest unconsumed event (`out_event`). Returns false on timeout with empty slot.
    template <typename Rep, typename Period>
    bool wait_consume_latest(
        SolveProgressEvent& out_event,
        std::chrono::duration<Rep, Period> timeout);

    bool try_consume_latest(SolveProgressEvent& out_event);

    void mark_shutdown();

    [[nodiscard]] uint64_t total_callbacks() const noexcept {
        return total_callbacks_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t completed_callbacks() const noexcept {
        return completed_callbacks_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool completed_delivered() const noexcept {
        return completed_delivered_.load(std::memory_order_acquire);
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<SolveProgressEvent> slot_;
    std::optional<SolveProgressEvent> terminal_event_;
    bool shutdown_ = false;
    std::atomic<uint64_t> total_callbacks_{0};
    std::atomic<uint64_t> completed_callbacks_{0};
    std::atomic<bool> completed_delivered_{false};
};

template <typename Rep, typename Period>
bool LatestWinsProgressSinkAdapter::wait_consume_latest(
    SolveProgressEvent& out_event,
    std::chrono::duration<Rep, Period> timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, timeout, [&]() {
        return slot_.has_value() || terminal_event_.has_value() || shutdown_;
    });
    if (slot_.has_value()) {
        out_event = *slot_;
        slot_.reset();
        return true;
    }
    if (terminal_event_.has_value()) {
        out_event = *terminal_event_;
        terminal_event_.reset();
        completed_delivered_.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

/// Top-level Phase 1 solver orchestrating:
/// F1 rule check -> F2 dynamic framing -> Tier-1 dual/equal probes & 1-ply kRuleProven ->
/// root short-circuit gate -> bounded Tier-2 subtree verification -> F5 seki/ko/status matrix ->
/// optional fallback sweep -> LexicographicRanker (S1-S9) -> TreeDistiller + flywheel record,
/// while honoring the read-only synchronous `ISolveProgressSink` lifecycle contract.
class KataGoFramedSolver {
public:
    explicit KataGoFramedSolver(
        IKataGoClient& engine_client,
        KataGoFramedSolverOptions options = {});

    [[nodiscard]] boost::asio::awaitable<SolveReport> async_solve(
        const TsumegoProblem& problem,
        std::stop_token st);

    [[nodiscard]] boost::asio::awaitable<SolveReport> async_solve(
        const TsumegoProblem& problem,
        std::stop_token st,
        ISolveProgressSink* sink);

    [[nodiscard]] boost::asio::awaitable<SolveWithExportResult> async_solve_with_export(
        const TsumegoProblem& problem,
        std::stop_token st);

    [[nodiscard]] boost::asio::awaitable<SolveWithExportResult> async_solve_with_export(
        const TsumegoProblem& problem,
        std::stop_token st,
        ISolveProgressSink* sink);

private:
    IKataGoClient& engine_client_;
    KataGoFramedSolverOptions options_;
};

static_assert(TsumegoSolverBackend<KataGoFramedSolver>);

} // namespace tsumego::v1
