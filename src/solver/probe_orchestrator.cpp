#include "solver/probe_orchestrator.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <memory>
#include <mutex>
#include <utility>

#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>

#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "solver/tree_distiller.hpp"

namespace tsumego::v1 {
namespace {

std::string FormatMoveLabelForProvenance(MoveOrPass mv) {
    if (mv.is_pass()) {
        return "pass";
    }
    const auto formatted = FormatSgfCoord(mv.to_coord());
    return formatted.has_value() ? *formatted : "invalid";
}

std::optional<MoveOrPass> ExtractFirstReplyFromPv(
    std::span<const MoveOrPass> pv,
    MoveOrPass cand) noexcept {
    if (pv.empty()) {
        return std::nullopt;
    }
    const std::size_t idx = (pv.front() == cand) ? 1U : 0U;
    if (idx >= pv.size() || !pv[idx].is_valid()) {
        return std::nullopt;
    }
    return pv[idx];
}

std::optional<MoveOrPass> ExtractChildMoveInfoFirstReply(const MoveEvalInfo& info) noexcept {
    if (info.move.is_valid()) {
        return info.move;
    }
    if (!info.pv.empty() && info.pv.front().is_valid()) {
        return info.pv.front();
    }
    return std::nullopt;
}

const char* ProbeIdString(ProbeVariant variant) noexcept {
    switch (variant) {
        case ProbeVariant::kStrict:  return "strict";
        case ProbeVariant::kLenient: return "lenient";
        case ProbeVariant::kEqual:   return "equal";
    }
    return "strict";
}

void FillAllowMovesList(const BitMask361& mask, std::vector<MoveOrPass>& out) {
    out.clear();
    ForEachPoint(mask, [&](uint16_t idx) {
        out.push_back(MoveOrPass{idx});
    });
    out.push_back(MoveOrPass::pass());
}

bool SatisfiesObjectiveStatus(const TsumegoProblem& problem, LifeStatus status) noexcept {
    if (status == LifeStatus::kUnknown) {
        return false;
    }
    if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        return (problem.acceptable_statuses & ToStatusBit(status)) != 0U;
    }
    if (problem.polarity == ProblemPolarity::kLive) {
        return status == LifeStatus::kUnconditionalAlive;
    }
    if (problem.polarity == ProblemPolarity::kKill) {
        return status == LifeStatus::kDead;
    }
    return false;
}

MoveEvalSummary MakeUnresolvedMoveSummary(MoveOrPass mv) {
    MoveEvalSummary s;
    s.move = mv;
    s.status = LifeStatus::kUnknown;
    s.evidence_level = EvidenceLevel::kUnresolved;
    s.satisfies_target = false;
    return s;
}

struct RootQueryOutcome {
    ProbeVariant variant = ProbeVariant::kStrict;
    QueryReservation reservation;
    KataGoQuery query;
    Expected<KataGoResult, EngineError> engine_result;
    uint32_t started_ms = 0;
    uint32_t finished_ms = 0;
    bool timed_out_on_arrival = false;
};

ProbeQueryTrace MakeTraceSkeleton(
    const FramedProbe& probe,
    const KataGoQuery& query,
    uint64_t reservation_id,
    std::string stage,
    std::string probe_id,
    std::optional<MoveOrPass> target_candidate,
    uint32_t elapsed_ms) {
    ProbeQueryTrace trace;
    trace.diagnostic.query_id = query.query_id;
    trace.diagnostic.stage = std::move(stage);
    trace.diagnostic.probe_id = std::move(probe_id);
    trace.diagnostic.calibrated_komi = static_cast<double>(query.calibrated_komi);
    trace.diagnostic.elapsed_ms = elapsed_ms;
    trace.reservation_id = reservation_id;
    trace.probe_variant = probe.variant;
    trace.target_candidate = target_candidate;
    trace.move_path = query.moves;
    trace.template_non_roi_black_points = probe.komi.non_roi_black_points;
    trace.template_non_roi_white_points = probe.komi.non_roi_white_points;
    trace.template_black_threats = probe.ko_bank.black_threat_count;
    trace.template_white_threats = probe.ko_bank.white_threat_count;
    trace.requested_max_visits = query.max_visits;
    return trace;
}

std::string CompletionReasonFromEngineError(const EngineError& err) {
    switch (err.code) {
        case EngineErrorCode::kRulesOverridden:          return "rules_overridden";
        case EngineErrorCode::kProcessCrashed:           return "process_crashed";
        case EngineErrorCode::kWriteFailed:              return "write_failed";
        case EngineErrorCode::kReadFailed:               return "read_failed";
        case EngineErrorCode::kCancelTimeout:            return "cancel_timeout";
        case EngineErrorCode::kQueueBackpressureTimeout: return "queue_backpressure_timeout";
        case EngineErrorCode::kProtocolError:            return "protocol_error";
    }
    return "engine_error";
}

ErrorDetail MakeEngineErrorDetail(const EngineError& err) {
    ErrorDetail detail;
    detail.field = (err.code == EngineErrorCode::kRulesOverridden) ? "rules" : "engine";
    detail.reason = err.message;
    detail.query_id = err.query_id;
    detail.actual_rules = err.actual_rules;
    return detail;
}

double SanitizePrior(double prior) noexcept {
    return (std::isfinite(prior) && prior >= 0.0) ? prior : 0.0;
}

bool IsProbeSampleSufficient(
    const ProbeSampleEvidence& ev,
    uint32_t min_candidate_visits,
    const FramedProbe& probe) noexcept {
    return probe.komi.probe_qualitative_enabled &&
           ev.visits >= min_candidate_visits &&
           ev.ownership_defender.has_value() &&
           ev.target_ownership_mean.has_value() &&
           std::isfinite(*ev.target_ownership_mean);
}

} // namespace

StopReason ResolvePrimaryStopReason(
    std::span<const StopReason> observed_reasons,
    StopReason default_reason) noexcept {
    if (observed_reasons.empty()) {
        return default_reason;
    }
    StopReason best = observed_reasons.front();
    uint8_t best_prio = StopReasonPriority(best);
    for (std::size_t i = 1; i < observed_reasons.size(); ++i) {
        const StopReason candidate = observed_reasons[i];
        const uint8_t prio = StopReasonPriority(candidate);
        if (prio > best_prio) {
            best = candidate;
            best_prio = prio;
        }
    }
    return best;
}

Expected<KataGoQuery, EngineError> BuildProbeKataGoQuery(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramedProbe& probe,
    std::string query_id,
    uint32_t max_visits,
    const KataGoOverrideSettings& override_settings,
    std::optional<MoveOrPass> single_step_candidate) {
    if (query_id.empty()) {
        return tl::unexpected(EngineError{
            .code = EngineErrorCode::kProtocolError,
            .message = "KataGoQuery query_id must not be empty.",
        });
    }
    if (max_visits == 0U) {
        return tl::unexpected(EngineError{
            .code = EngineErrorCode::kProtocolError,
            .message = "KataGoQuery max_visits must be >= 1.",
            .query_id = std::move(query_id),
        });
    }

    KataGoQuery query;
    query.query_id = std::move(query_id);
    query.rules = "chinese-ogs";
    query.defender_color = ctx.target.defender_color;
    query.calibrated_komi = static_cast<float>(probe.komi.clamped_komi);
    query.max_visits = max_visits;
    query.include_ownership = true;
    query.include_moves_ownership = true;
    query.override_settings = override_settings;
    query.allow_until_depth = probe.allow_moves.allow_until_depth;

    if (problem.history_origin == HistoryOrigin::kGameHistory) {
        if (!probe.framed_history_base_board.has_value()) {
            return tl::unexpected(EngineError{
                .code = EngineErrorCode::kProtocolError,
                .message = "kGameHistory probe is missing framed_history_base_board.",
                .query_id = query.query_id,
            });
        }
        query.initial_framed_board = *probe.framed_history_base_board;
        query.initial_framed_board.simple_ko_point.reset();
        SyncPositionHash(query.initial_framed_board);
        query.initial_player = ctx.history.history.initial_to_play();
        query.moves = probe.pre_moves;
    } else {
        query.initial_framed_board = probe.framed_board;
        query.initial_framed_board.simple_ko_point.reset();
        SyncPositionHash(query.initial_framed_board);
        query.initial_player = problem.to_play;
        query.moves.clear();
    }

    if (single_step_candidate.has_value()) {
        if (!single_step_candidate->is_valid() ||
            !ctx.history.history.is_legal(*single_step_candidate)) {
            return tl::unexpected(EngineError{
                .code = EngineErrorCode::kProtocolError,
                .message = "Single-step refill move is not legal on unframed root history.",
                .query_id = query.query_id,
            });
        }
        query.moves.push_back(ColoredMove{
            .color = problem.to_play,
            .move = *single_step_candidate,
        });
    }

    FillAllowMovesList(probe.allow_moves.black_coords, query.allow_moves_black);
    FillAllowMovesList(probe.allow_moves.white_coords, query.allow_moves_white);
    return query;
}

TargetOwnershipEvaluation EvaluateTargetOwnership(
    const ResolvedProblemContext& ctx,
    MoveOrPass candidate_move,
    const std::array<float, kBoardIntersections>& ownership_defender) {
    TargetOwnershipEvaluation out;
    if (ctx.target.survival_semantics == SurvivalSemantics::kKeepOriginalChain) {
        out.mask = SanitizeMask(ctx.target.original_target_stones);
        if (!out.mask.empty()) {
            out.source = WitnessMaskSource::kOriginalTargetStones;
        } else {
            out.mask = SanitizeMask(ctx.target.target_zone);
            out.source = out.mask.empty() ? WitnessMaskSource::kEmpty
                                          : WitnessMaskSource::kTargetZoneDeathFallback;
        }
    } else {
        SurvivalTracker child = ctx.survival_tracker;
        const auto step = child.play(candidate_move);
        if (step.has_value()) {
            out.mask = SanitizeMask(child.snapshot().attributed_zone_witness_stones);
        }
        if (!out.mask.empty()) {
            out.source = WitnessMaskSource::kLiveInZoneSingleStepWitness;
        } else {
            out.mask = SanitizeMask(ctx.target.target_zone);
            out.source = out.mask.empty() ? WitnessMaskSource::kEmpty
                                          : WitnessMaskSource::kTargetZoneDeathFallback;
        }
    }

    const uint32_t count = out.mask.count();
    if (count == 0U) {
        return out;
    }
    double sum = 0.0;
    bool valid = true;
    ForEachPoint(out.mask, [&](uint16_t idx) {
        const double v = static_cast<double>(ownership_defender[idx]);
        if (!std::isfinite(v)) {
            valid = false;
            return;
        }
        sum += v;
    });
    if (!valid || !std::isfinite(sum)) {
        return out;
    }
    out.mean = sum / static_cast<double>(count);
    return out;
}

std::optional<double> ComputeTargetOwnershipMean(
    const ResolvedProblemContext& ctx,
    MoveOrPass candidate_move,
    const std::array<float, kBoardIntersections>& ownership_defender) {
    return EvaluateTargetOwnership(ctx, candidate_move, ownership_defender).mean;
}

namespace {

[[nodiscard]] std::optional<double> MeanOnMask(
    const BitMask361& mask,
    const std::array<float, kBoardIntersections>& ownership_defender) noexcept {
    const BitMask361 clean = SanitizeMask(mask);
    const uint32_t n = clean.count();
    if (n == 0U) {
        return std::nullopt;
    }
    double sum = 0.0;
    bool ok = true;
    ForEachPoint(clean, [&](uint16_t idx) {
        const double v = static_cast<double>(ownership_defender[idx]);
        if (!std::isfinite(v)) {
            ok = false;
            return;
        }
        sum += v;
    });
    if (!ok || !std::isfinite(sum)) {
        return std::nullopt;
    }
    return sum / static_cast<double>(n);
}

[[nodiscard]] BitMask361 ReplayPvWitnessForComparableMask(
    const ResolvedProblemContext& ctx,
    MoveOrPass candidate_move,
    std::span<const MoveOrPass> pv,
    const BitMask361& roi_mask,
    const BitMask361& artificial_mask,
    bool* out_valid) {
    *out_valid = true;
    SurvivalTracker sim = ctx.survival_tracker;
    std::vector<MoveOrPass> fallback;
    std::span<const MoveOrPass> line = pv;
    if (line.empty()) {
        fallback.push_back(candidate_move);
        line = fallback;
    } else if (line.front() != candidate_move) {
        *out_valid = false;
        return {};
    }
    for (const MoveOrPass mv : line) {
        if (!mv.is_pass()) {
            if (!mv.is_valid() || artificial_mask.test(mv.index) ||
                (!roi_mask.empty() && !roi_mask.test(mv.index))) {
                *out_valid = false;
                return {};
            }
        }
        if (!sim.play(mv).has_value()) {
            *out_valid = false;
            return {};
        }
    }
    return SanitizeMask(sim.snapshot().attributed_zone_witness_stones);
}

} // namespace

bool CheckSharedMaskKoFlip(
    const ResolvedProblemContext& ctx,
    MoveOrPass candidate_move,
    const ProbeSampleEvidence& strict_ev,
    const ProbeSampleEvidence& lenient_ev,
    const SolverConfig& solver_config,
    const BitMask361& roi_mask,
    const BitMask361& artificial_mask) {
    if (!strict_ev.ownership_defender.has_value() || !lenient_ev.ownership_defender.has_value()) {
        return false;
    }
    BitMask361 shared_w;
    if (ctx.target.survival_semantics == SurvivalSemantics::kKeepOriginalChain) {
        shared_w = SanitizeMask(ctx.target.original_target_stones);
    } else {
        bool s_ok = false;
        bool l_ok = false;
        const BitMask361 sw = ReplayPvWitnessForComparableMask(
            ctx, candidate_move, strict_ev.pv, roi_mask, artificial_mask, &s_ok);
        const BitMask361 lw = ReplayPvWitnessForComparableMask(
            ctx, candidate_move, lenient_ev.pv, roi_mask, artificial_mask, &l_ok);
        if (s_ok && l_ok) {
            shared_w = SanitizeMask(sw | lw);
        } else {
            SurvivalTracker child = ctx.survival_tracker;
            if (child.play(candidate_move).has_value()) {
                shared_w = SanitizeMask(child.snapshot().attributed_zone_witness_stones);
            }
        }
    }
    if (shared_w.empty()) {
        return false;
    }
    const auto s_mean = MeanOnMask(shared_w, *strict_ev.ownership_defender);
    const auto l_mean = MeanOnMask(shared_w, *lenient_ev.ownership_defender);
    if (!s_mean.has_value() || !l_mean.has_value()) {
        return false;
    }
    constexpr double kEps = 2e-7;
    return (*s_mean - kEps <= solver_config.theta_ko_dead) &&
           (*l_mean + kEps >= solver_config.theta_ko_alive);
}

boost::asio::awaitable<Expected<ProbeOrchestrationResult, BudgetTrackerError>>
RunTier1ProbeOrchestration(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramedProbeSet& framed,
    QueryBudgetTracker& tracker,
    IKataGoClient& engine_client,
    const ProbeOrchestrationOptions& options,
    std::stop_token stop_token) {
    if (options.solver_config.default_max_visits == 0U) {
        co_return tl::unexpected(BudgetTrackerError{
            .code = BudgetTrackerErrorCode::kInvalidConfig,
            .message = "SolverConfig::default_max_visits must be >= 1.",
        });
    }
    if (framed.defender_color != ctx.target.defender_color) {
        co_return tl::unexpected(BudgetTrackerError{
            .code = BudgetTrackerErrorCode::kInvalidConfig,
            .message = "FramedProbeSet defender_color does not match ResolvedProblemContext.",
        });
    }

    for (const FramedProbe& fp : framed.probes) {
        if (!fp.invariants_verified) {
            co_return tl::unexpected(BudgetTrackerError{
                .code = BudgetTrackerErrorCode::kPreconditionNotMet,
                .message = "All three FramedProbe entries must pass VerifyFramedProbeInvariants.",
            });
        }
    }

    if (!tracker.entered_move_selection()) {
        auto enum_ok = tracker.enumerate_root_candidates(ctx.history.history);
        if (!enum_ok) {
            co_return tl::unexpected(std::move(enum_ok.error()));
        }
    }
    auto bind_ok = tracker.bind_framing(framed);
    if (!bind_ok) {
        co_return tl::unexpected(std::move(bind_ok.error()));
    }

    const auto start_tp = std::chrono::steady_clock::now();
    const uint32_t min_visits = tracker.config().min_candidate_visits;
    const uint32_t timeout_ms = tracker.config().timeout_ms;

    struct DeadlineState {
        boost::asio::steady_timer timer;
        std::stop_source stop_source;
        std::atomic<bool> deadline_expired{false};
        std::atomic<bool> sibling_abort_requested{false};
        std::mutex mu;
        bool scope_exited = false;
        uint32_t timeout_ms = 0;
        std::chrono::steady_clock::time_point start_tp;
        std::function<uint32_t()> custom_clock;

        DeadlineState(const boost::asio::any_io_executor& ex,
                      uint32_t timeout,
                      std::chrono::steady_clock::time_point start,
                      std::function<uint32_t()> clock)
            : timer(ex),
              timeout_ms(timeout),
              start_tp(start),
              custom_clock(std::move(clock)) {}

        uint32_t read_elapsed_locked() const {
            if (custom_clock) {
                return custom_clock();
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start_tp).count();
            return static_cast<uint32_t>(std::max<int64_t>(0, ms));
        }

        static void arm_locked(const std::shared_ptr<DeadlineState>& self, uint32_t remaining_ms) {
            self->timer.expires_after(std::chrono::milliseconds(std::max<uint32_t>(1U, remaining_ms)));
            self->timer.async_wait([self](const boost::system::error_code& ec) noexcept {
                if (ec) {
                    return;
                }
                bool should_stop = false;
                {
                    std::lock_guard<std::mutex> lock(self->mu);
                    if (self->scope_exited) {
                        return;
                    }
                    const uint32_t now_ms = self->read_elapsed_locked();
                    if (now_ms >= self->timeout_ms) {
                        self->deadline_expired.store(true, std::memory_order_release);
                        should_stop = true;
                    } else {
                        arm_locked(self, self->timeout_ms - now_ms);
                    }
                }
                if (should_stop) {
                    self->stop_source.request_stop();
                }
            });
        }
    };

    auto deadline_state = std::make_shared<DeadlineState>(
        co_await boost::asio::this_coro::executor,
        timeout_ms,
        start_tp,
        options.elapsed_ms_clock);

    std::stop_callback external_cancel_bridge(stop_token, [deadline_state]() noexcept {
        deadline_state->stop_source.request_stop();
    });

    struct TimerScopeGuard {
        std::shared_ptr<DeadlineState> state;
        ~TimerScopeGuard() noexcept {
            std::lock_guard<std::mutex> lock(state->mu);
            state->scope_exited = true;
            state->custom_clock = nullptr;
            try {
                (void)state->timer.cancel();
            } catch (...) {
            }
        }
    } timer_guard{deadline_state};

    auto elapsed_ms = [&]() -> uint32_t {
        std::lock_guard<std::mutex> lock(deadline_state->mu);
        return deadline_state->read_elapsed_locked();
    };

    {
        bool expired_immediately = false;
        {
            std::lock_guard<std::mutex> lock(deadline_state->mu);
            const uint32_t now_ms = deadline_state->read_elapsed_locked();
            if (now_ms >= timeout_ms) {
                deadline_state->deadline_expired.store(true, std::memory_order_release);
                expired_immediately = true;
            } else {
                DeadlineState::arm_locked(deadline_state, timeout_ms - now_ms);
            }
        }
        if (expired_immediately) {
            deadline_state->stop_source.request_stop();
        }
    }

    auto has_timed_out = [&](uint32_t ts_ms) noexcept -> bool {
        return deadline_state->deadline_expired.load(std::memory_order_acquire) ||
               ts_ms >= timeout_ms;
    };

    const BitMask361 clean_roi = SanitizeMask(framed.roi.roi_mask);
    const BitMask361 artificial_mask = ExtractArtificialProbeMoves(framed);
    auto is_probe_eligible_move = [&](MoveOrPass mv) -> bool {
        if (!tracker.is_legal_root_move(mv)) {
            return false;
        }
        if (mv.is_pass()) {
            return true;
        }
        if (artificial_mask.test(mv.to_coord())) {
            return false;
        }
        return clean_roi.test(mv.to_coord());
    };

    ProbeOrchestrationResult result;
    auto push_stop_reason = [&](StopReason reason) {
        if (std::find(result.observed_stop_reasons.begin(),
                      result.observed_stop_reasons.end(),
                      reason) == result.observed_stop_reasons.end()) {
            result.observed_stop_reasons.push_back(reason);
        }
    };

    std::vector<std::optional<CandidateProbeBundle>> bundles(QueryBudgetTracker::kCandidateSlots);
    std::array<bool, QueryBudgetTracker::kCandidateSlots> rule_checked{};

    auto ensure_bundle = [&](MoveOrPass mv) -> CandidateProbeBundle& {
        if (!bundles[mv.index].has_value()) {
            CandidateProbeBundle b;
            b.move = mv;
            bundles[mv.index] = std::move(b);
        }
        return *bundles[mv.index];
    };

    auto try_unframed_rule_proof = [&](MoveOrPass mv) -> Expected<bool, BudgetTrackerError> {
        if (rule_checked[mv.index]) {
            return bundles[mv.index].has_value() &&
                   bundles[mv.index]->gate_status == CandidateGateStatus::kRuleProven;
        }
        rule_checked[mv.index] = true;
        const auto proof = EvaluateCandidateMoveProof(ctx.survival_tracker, mv);
        if (!proof.has_value() || !proof->proven) {
            return false;
        }

        CandidateProbeBundle& b = ensure_bundle(mv);
        b.gate_status = CandidateGateStatus::kRuleProven;
        b.rule_proof = *proof;
        tracker.remove_from_queue(mv);

        MoveEvalSummary summary;
        summary.move = mv;
        summary.status = proof->status;
        summary.evidence_level = EvidenceLevel::kRuleProven;
        summary.satisfies_target = SatisfiesObjectiveStatus(problem, proof->status);
        auto mark_ok = tracker.mark_evaluated(
            summary, CandidateEvalOrigin::kOriginalBoardRuleProof);
        if (!mark_ok) {
            return tl::unexpected(std::move(mark_ok.error()));
        }
        return true;
    };

    // 1. Seed initial focus & explicit candidates and evaluate unframed F1 rule proofs immediately.
    if (options.include_focus_candidates) {
        const auto focus_res = ScanFocusMovesDetailed(ctx);
        if (focus_res.has_value()) {
            std::vector<FocusMoveCandidate> eligible_focus;
            eligible_focus.reserve(focus_res->size());
            for (const FocusMoveCandidate& fc : *focus_res) {
                if (!tracker.is_legal_root_move(fc.move)) {
                    continue;
                }
                if (!fc.move.is_pass() && artificial_mask.test(fc.move.to_coord())) {
                    continue;
                }
                eligible_focus.push_back(fc);
            }
            if (!eligible_focus.empty()) {
                auto reg_ok = tracker.register_focus_candidates(eligible_focus);
                if (!reg_ok) {
                    co_return tl::unexpected(std::move(reg_ok.error()));
                }
                for (const FocusMoveCandidate& fc : eligible_focus) {
                    if (is_probe_eligible_move(fc.move)) {
                        ensure_bundle(fc.move);
                        auto proven_res = try_unframed_rule_proof(fc.move);
                        if (!proven_res) {
                            co_return tl::unexpected(std::move(proven_res.error()));
                        }
                        if (!*proven_res) {
                            auto enq_ok = tracker.enqueue_candidate(
                                QueryBudgetStage::kFocusAndRefill, fc.move);
                            if (!enq_ok) {
                                co_return tl::unexpected(std::move(enq_ok.error()));
                            }
                        }
                    }
                }
            }
        }
    }

    for (const MoveOrPass mv : options.explicit_candidates) {
        if (!is_probe_eligible_move(mv)) {
            continue;
        }
        ensure_bundle(mv);
        auto proven_res = try_unframed_rule_proof(mv);
        if (!proven_res) {
            co_return tl::unexpected(std::move(proven_res.error()));
        }
        if (!*proven_res) {
            auto enq_ok = tracker.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, mv);
            if (!enq_ok) {
                co_return tl::unexpected(std::move(enq_ok.error()));
            }
        }
    }

    auto make_query_id = [&](std::string_view tag, ProbeVariant pv, std::optional<MoveOrPass> cand) {
        std::string id = "g" + std::to_string(tracker.framing_generation()) + "_" +
                         std::string(tag) + "_" + ProbeIdString(pv);
        if (cand.has_value()) {
            id += "_m" + std::to_string(cand->index);
        }
        return id;
    };

    auto check_ko_flip_pair = [&](MoveOrPass mv,
                                  const ProbeSampleEvidence& s_ev,
                                  const ProbeSampleEvidence& l_ev) noexcept -> bool {
        return CheckSharedMaskKoFlip(
            ctx, mv, s_ev, l_ev, options.solver_config, clean_roi, artificial_mask);
    };

    std::optional<uint64_t> last_valid_root_res_id;

    auto record_unqualified_positive_visits =
        [&](const KataGoResult& kr,
            uint64_t reservation_id,
            std::string_view reason,
            bool mark_unresolved_now) -> Expected<void, BudgetTrackerError> {
        if (kr.no_results) {
            return {};
        }
        for (const MoveEvalInfo& info : kr.move_infos) {
            if (!is_probe_eligible_move(info.move) || info.visits == 0U) {
                continue;
            }
            CandidateProbeBundle& b = ensure_bundle(info.move);
            if (b.gate_status == CandidateGateStatus::kRuleProven) {
                continue;
            }
            b.attempted_by_engine = true;
            if (b.unresolved_reason.empty()) {
                b.unresolved_reason = std::string(reason);
            }
            if (mark_unresolved_now &&
                tracker.candidate_bucket(info.move) != CandidateBucket::kUnresolved) {
                auto unres_ok = tracker.mark_unresolved(
                    MakeUnresolvedMoveSummary(info.move),
                    CandidateEvalOrigin::kFramedProbe,
                    reservation_id);
                if (!unres_ok) {
                    return unres_ok;
                }
            }
        }
        return {};
    };

    auto process_root_outcome = [&](const FramedProbe& probe,
                                    RootQueryOutcome& outcome) -> Expected<void, BudgetTrackerError> {
        ProbeQueryTrace trace = MakeTraceSkeleton(
            probe,
            outcome.query,
            outcome.reservation.id,
            "root_probe",
            ProbeIdString(probe.variant),
            std::nullopt,
            (outcome.finished_ms >= outcome.started_ms)
                ? (outcome.finished_ms - outcome.started_ms)
                : 0U);

        if (!outcome.engine_result.has_value()) {
            const EngineError& err = outcome.engine_result.error();
            trace.engine_error = err;
            trace.diagnostic.rules_overridden = (err.code == EngineErrorCode::kRulesOverridden);
            trace.diagnostic.completion_reason = CompletionReasonFromEngineError(err);
            result.query_traces.push_back(std::move(trace));

            auto cancel_ok = tracker.mark_cancelled(outcome.reservation.id);
            if (!cancel_ok) {
                return cancel_ok;
            }
            result.engine_path_aborted = true;
            if (err.code == EngineErrorCode::kRulesOverridden) {
                result.rules_overridden = true;
            }
            if (!result.error_detail.has_value() ||
                err.code == EngineErrorCode::kRulesOverridden) {
                result.error_detail = MakeEngineErrorDetail(err);
            }
            push_stop_reason(StopReason::kEngineError);
            if (outcome.timed_out_on_arrival) {
                push_stop_reason(StopReason::kTimeout);
            }
            return {};
        }

        const KataGoResult& kr = *outcome.engine_result;
        trace.actual_visits = kr.root_visits;
        trace.diagnostic.visits = kr.root_visits;
        trace.has_ownership = kr.root_ownership_defender.has_value();
        trace.no_results = kr.no_results;
        trace.was_cancelled = kr.was_cancelled;

        if (kr.was_cancelled) {
            const bool ext_cancelled = stop_token.stop_requested();
            const bool timed_out = outcome.timed_out_on_arrival;
            const bool sibling_aborted =
                deadline_state->sibling_abort_requested.load(std::memory_order_acquire);
            if (ext_cancelled) {
                trace.diagnostic.completion_reason = "cancelled";
                push_stop_reason(StopReason::kCancelled);
            } else if (timed_out) {
                trace.diagnostic.completion_reason = "timeout";
                push_stop_reason(StopReason::kTimeout);
            } else if (sibling_aborted) {
                trace.diagnostic.completion_reason = "cancelled_by_sibling_error";
            } else {
                trace.diagnostic.completion_reason = "cancelled";
                push_stop_reason(StopReason::kCancelled);
            }
            const std::string cancel_reason = trace.diagnostic.completion_reason;
            result.query_traces.push_back(std::move(trace));
            auto rec_ok = record_unqualified_positive_visits(
                kr, outcome.reservation.id, cancel_reason, /*mark_unresolved_now=*/true);
            if (!rec_ok) {
                return rec_ok;
            }
            auto cancel_ok = tracker.mark_cancelled(outcome.reservation.id);
            if (!cancel_ok) {
                return cancel_ok;
            }
            return {};
        }

        if (outcome.timed_out_on_arrival) {
            trace.diagnostic.completion_reason = "timeout_late_response";
            result.query_traces.push_back(std::move(trace));
            auto comp_ok = tracker.mark_completed(outcome.reservation.id);
            if (!comp_ok) {
                return comp_ok;
            }
            last_valid_root_res_id = outcome.reservation.id;
            push_stop_reason(StopReason::kTimeout);
            auto rec_ok = record_unqualified_positive_visits(
                kr, outcome.reservation.id, "timeout_late_response", /*mark_unresolved_now=*/false);
            if (!rec_ok) {
                return rec_ok;
            }
            return {};
        }

        trace.diagnostic.completion_reason = kr.no_results ? "no_results" : "converged";
        result.query_traces.push_back(std::move(trace));

        auto comp_ok = tracker.mark_completed(outcome.reservation.id);
        if (!comp_ok) {
            return comp_ok;
        }
        last_valid_root_res_id = outcome.reservation.id;

        if (kr.no_results) {
            return {};
        }

        for (const MoveEvalInfo& info : kr.move_infos) {
            if (!is_probe_eligible_move(info.move)) {
                continue;
            }
            CandidateProbeBundle& b = ensure_bundle(info.move);
            auto proven_res = try_unframed_rule_proof(info.move);
            if (!proven_res) {
                return tl::unexpected(std::move(proven_res.error()));
            }
            if (*proven_res) {
                continue;
            }

            if (info.visits > 0U) {
                b.attempted_by_engine = true;
            }

            if (result.engine_path_aborted) {
                continue;
            }

            if (probe.variant == ProbeVariant::kStrict || probe.variant == ProbeVariant::kLenient) {
                auto prior_ok = tracker.record_base_probe_prior(
                    info.move,
                    probe.variant,
                    SanitizePrior(info.policy_prior),
                    outcome.reservation.id);
                if (!prior_ok) {
                    return prior_ok;
                }
                auto enq_ok = tracker.enqueue_candidate(
                    QueryBudgetStage::kFocusAndRefill, info.move);
                if (!enq_ok) {
                    return enq_ok;
                }
            }

            ProbeSampleEvidence ev;
            ev.probe = probe.variant;
            ev.from_single_step_refill = false;
            ev.visits = info.visits;
            ev.requested_max_visits = outcome.query.max_visits;
            ev.winrate_defender = info.winrate_defender;
            ev.score_lead_defender = info.score_lead_defender;
            ev.policy_prior = SanitizePrior(info.policy_prior);
            ev.ownership_defender = info.ownership_defender;
            if (ev.ownership_defender.has_value()) {
                const auto eval_own =
                    EvaluateTargetOwnership(ctx, info.move, *ev.ownership_defender);
                ev.target_ownership_mean = eval_own.mean;
                ev.witness_mask_source = eval_own.source;
            }
            ev.pv = info.pv;
            ev.raw_first_reply_known = true;
            ev.raw_first_reply = ExtractFirstReplyFromPv(info.pv, info.move);
            ev.pv_inherited = false;
            ev.inherited_from_query_id = std::nullopt;
            ev.inherited_from_response_location = std::nullopt;
            ev.saw_secondary_artificial = false;
            ev.reservation_id = outcome.reservation.id;
            ev.query_id = outcome.query.query_id;

            if (probe.variant == ProbeVariant::kStrict) {
                b.strict_evidence = std::move(ev);
            } else if (probe.variant == ProbeVariant::kLenient) {
                b.lenient_evidence = std::move(ev);
            } else {
                b.equal_evidence = std::move(ev);
            }
        }
        return {};
    };

    // 2. Concurrent dual root probes: strict + lenient
    auto reserve_root_probe = [&](ProbeVariant pv)
        -> Expected<std::optional<std::pair<QueryReservation, KataGoQuery>>, BudgetTrackerError> {
        if (stop_token.stop_requested()) {
            push_stop_reason(StopReason::kCancelled);
            return std::nullopt;
        }
        const uint32_t now_ms = elapsed_ms();
        if (has_timed_out(now_ms)) {
            push_stop_reason(StopReason::kTimeout);
            return std::nullopt;
        }
        auto res = tracker.try_reserve(QueryBudgetStage::kRootBaseProbes, now_ms);
        if (!res) {
            if (res.error().code == BudgetTrackerErrorCode::kTimeoutExceeded) {
                push_stop_reason(StopReason::kTimeout);
                return std::nullopt;
            }
            if (res.error().code == BudgetTrackerErrorCode::kTotalQuotaExhausted ||
                res.error().code == BudgetTrackerErrorCode::kStageQuotaExhausted) {
                push_stop_reason(StopReason::kBudgetExhausted);
                return std::nullopt;
            }
            return tl::unexpected(std::move(res.error()));
        }

        const FramedProbe& fp = framed.probe(pv);
        std::vector<ColoredMove> wire_moves;
        if (problem.history_origin == HistoryOrigin::kGameHistory) {
            wire_moves = fp.pre_moves;
        }
        auto q = BuildProbeKataGoQuery(
            problem,
            ctx,
            fp,
            make_query_id("root", pv, std::nullopt) + "_r" + std::to_string(res->id) +
                FormatQueryBindingSuffix(options.solver_config.default_max_visits, wire_moves),
            options.solver_config.default_max_visits,
            options.override_settings,
            std::nullopt);
        if (!q) {
            (void)tracker.release_undispatched(res->id);
            result.engine_path_aborted = true;
            result.error_detail = MakeEngineErrorDetail(q.error());
            push_stop_reason(StopReason::kEngineError);
            return std::nullopt;
        }

        if (stop_token.stop_requested()) {
            (void)tracker.release_undispatched(res->id);
            push_stop_reason(StopReason::kCancelled);
            return std::nullopt;
        }
        if (has_timed_out(elapsed_ms())) {
            (void)tracker.release_undispatched(res->id);
            push_stop_reason(StopReason::kTimeout);
            return std::nullopt;
        }

        auto disp_ok = tracker.mark_dispatched(res->id);
        if (!disp_ok) {
            return tl::unexpected(std::move(disp_ok.error()));
        }
        return std::make_pair(*res, std::move(*q));
    };

    auto strict_prep = reserve_root_probe(ProbeVariant::kStrict);
    if (!strict_prep) {
        co_return tl::unexpected(std::move(strict_prep.error()));
    }
    std::optional<std::pair<QueryReservation, KataGoQuery>> lenient_prep;
    if (!result.engine_path_aborted && strict_prep->has_value()) {
        auto len_res = reserve_root_probe(ProbeVariant::kLenient);
        if (!len_res) {
            co_return tl::unexpected(std::move(len_res.error()));
        }
        lenient_prep = std::move(*len_res);
    }

    auto execute_root_async = [&](ProbeVariant pv,
                                  QueryReservation res,
                                  KataGoQuery query) -> boost::asio::awaitable<RootQueryOutcome> {
        const uint32_t started = elapsed_ms();
        auto analyzed = co_await engine_client.async_analyze(
            query, deadline_state->stop_source.get_token());
        const uint32_t finished = elapsed_ms();
        const bool arrived_late = has_timed_out(finished);
        if (!analyzed.has_value()) {
            deadline_state->sibling_abort_requested.store(true, std::memory_order_release);
            deadline_state->stop_source.request_stop();
        }
        co_return RootQueryOutcome{
            .variant = pv,
            .reservation = res,
            .query = std::move(query),
            .engine_result = std::move(analyzed),
            .started_ms = started,
            .finished_ms = finished,
            .timed_out_on_arrival = arrived_late,
        };
    };

    if (strict_prep->has_value() && lenient_prep.has_value()) {
        using boost::asio::experimental::awaitable_operators::operator&&;
        auto [strict_out, lenient_out] = co_await (
            execute_root_async(ProbeVariant::kStrict, (*strict_prep)->first, std::move((*strict_prep)->second)) &&
            execute_root_async(ProbeVariant::kLenient, lenient_prep->first, std::move(lenient_prep->second)));
        auto p1 = process_root_outcome(framed.probe(ProbeVariant::kStrict), strict_out);
        if (!p1) {
            co_return tl::unexpected(std::move(p1.error()));
        }
        auto p2 = process_root_outcome(framed.probe(ProbeVariant::kLenient), lenient_out);
        if (!p2) {
            co_return tl::unexpected(std::move(p2.error()));
        }
    } else if (strict_prep->has_value()) {
        RootQueryOutcome strict_out = co_await execute_root_async(
            ProbeVariant::kStrict, (*strict_prep)->first, std::move((*strict_prep)->second));
        auto p1 = process_root_outcome(framed.probe(ProbeVariant::kStrict), strict_out);
        if (!p1) {
            co_return tl::unexpected(std::move(p1.error()));
        }
    }

    if (stop_token.stop_requested()) {
        push_stop_reason(StopReason::kCancelled);
    }

    auto has_sufficient_base_pair = [&](const CandidateProbeBundle& b) noexcept -> bool {
        return b.strict_evidence.has_value() && b.lenient_evidence.has_value() &&
               IsProbeSampleSufficient(*b.strict_evidence, min_visits, framed.probe(ProbeVariant::kStrict)) &&
               IsProbeSampleSufficient(*b.lenient_evidence, min_visits, framed.probe(ProbeVariant::kLenient));
    };

    auto try_dispatch_equal_root_probe =
        [&](uint64_t flip_res_id) -> boost::asio::awaitable<Expected<void, BudgetTrackerError>> {
        if (result.engine_path_aborted || result.equal_root_probe_dispatched) {
            co_return Expected<void, BudgetTrackerError>{};
        }
        if (!tracker.ko_flip_observed()) {
            auto flip_ok = tracker.mark_ko_flip_observed(flip_res_id);
            if (!flip_ok) {
                co_return tl::unexpected(std::move(flip_ok.error()));
            }
        }
        const FramedProbe& equal_probe = framed.probe(ProbeVariant::kEqual);
        if (!equal_probe.komi.probe_qualitative_enabled) {
            co_return Expected<void, BudgetTrackerError>{};
        }
        if (stop_token.stop_requested()) {
            push_stop_reason(StopReason::kCancelled);
            co_return Expected<void, BudgetTrackerError>{};
        }
        const uint32_t now_ms = elapsed_ms();
        if (has_timed_out(now_ms)) {
            push_stop_reason(StopReason::kTimeout);
            co_return Expected<void, BudgetTrackerError>{};
        }

        auto eq_res = tracker.try_reserve(QueryBudgetStage::kRootEqualProbe, now_ms);
        if (!eq_res) {
            if (eq_res.error().code == BudgetTrackerErrorCode::kTimeoutExceeded) {
                push_stop_reason(StopReason::kTimeout);
            } else if (eq_res.error().code == BudgetTrackerErrorCode::kTotalQuotaExhausted ||
                       eq_res.error().code == BudgetTrackerErrorCode::kStageQuotaExhausted) {
                push_stop_reason(StopReason::kBudgetExhausted);
            } else {
                co_return tl::unexpected(std::move(eq_res.error()));
            }
            co_return Expected<void, BudgetTrackerError>{};
        }

        std::vector<ColoredMove> eq_wire_moves;
        if (problem.history_origin == HistoryOrigin::kGameHistory) {
            eq_wire_moves = equal_probe.pre_moves;
        }
        auto eq_q = BuildProbeKataGoQuery(
            problem,
            ctx,
            equal_probe,
            make_query_id("root", ProbeVariant::kEqual, std::nullopt) +
                "_r" + std::to_string(eq_res->id) +
                FormatQueryBindingSuffix(options.solver_config.default_max_visits, eq_wire_moves),
            options.solver_config.default_max_visits,
            options.override_settings,
            std::nullopt);
        if (!eq_q) {
            (void)tracker.release_undispatched(eq_res->id);
            result.engine_path_aborted = true;
            result.error_detail = MakeEngineErrorDetail(eq_q.error());
            push_stop_reason(StopReason::kEngineError);
            co_return Expected<void, BudgetTrackerError>{};
        }
        if (stop_token.stop_requested()) {
            (void)tracker.release_undispatched(eq_res->id);
            push_stop_reason(StopReason::kCancelled);
            co_return Expected<void, BudgetTrackerError>{};
        }
        if (has_timed_out(elapsed_ms())) {
            (void)tracker.release_undispatched(eq_res->id);
            push_stop_reason(StopReason::kTimeout);
            co_return Expected<void, BudgetTrackerError>{};
        }

        auto disp_ok = tracker.mark_dispatched(eq_res->id);
        if (!disp_ok) {
            co_return tl::unexpected(std::move(disp_ok.error()));
        }
        result.equal_root_probe_dispatched = true;
        RootQueryOutcome eq_out = co_await execute_root_async(
            ProbeVariant::kEqual, *eq_res, std::move(*eq_q));
        auto pe = process_root_outcome(equal_probe, eq_out);
        if (!pe) {
            co_return tl::unexpected(std::move(pe.error()));
        }
        co_return Expected<void, BudgetTrackerError>{};
    };

    // 3. Detect root ko flip (only from sufficient base evidence) -> reserve & dispatch equal root probe if budget & time permit.
    bool any_root_flip = false;
    std::optional<uint64_t> flip_res_id;
    for (auto& opt_bundle : bundles) {
        if (!opt_bundle.has_value()) {
            continue;
        }
        CandidateProbeBundle& b = *opt_bundle;
        if (b.gate_status == CandidateGateStatus::kRuleProven) {
            continue;
        }
        if (has_sufficient_base_pair(b) &&
            check_ko_flip_pair(b.move, *b.strict_evidence, *b.lenient_evidence)) {
            any_root_flip = true;
            if (!flip_res_id.has_value()) {
                flip_res_id = b.strict_evidence->reservation_id;
            }
            b.ko_flip_observed = true;
            b.needs_equal_probe = true;
        }
    }

    if (!result.engine_path_aborted && any_root_flip && flip_res_id.has_value()) {
        auto eq_ok = co_await try_dispatch_equal_root_probe(*flip_res_id);
        if (!eq_ok) {
            co_return tl::unexpected(std::move(eq_ok.error()));
        }
    }

    // 4. Per-(candidate x required probes) visits & ownership gate with single-step refill queries.
    auto run_single_step_refill = [&](CandidateProbeBundle& bundle,
                                      ProbeVariant pv) -> boost::asio::awaitable<Expected<bool, BudgetTrackerError>> {
        const FramedProbe& probe = framed.probe(pv);
        if (!probe.komi.probe_qualitative_enabled) {
            bundle.unresolved_reason = "probe_qualitative_disabled_by_komi_clamp";
            co_return false;
        }
        if (stop_token.stop_requested()) {
            push_stop_reason(StopReason::kCancelled);
            co_return false;
        }
        const uint32_t now_ms = elapsed_ms();
        if (has_timed_out(now_ms)) {
            push_stop_reason(StopReason::kTimeout);
            co_return false;
        }

        auto res = tracker.try_reserve(QueryBudgetStage::kFocusAndRefill, now_ms);
        if (!res) {
            if (res.error().code == BudgetTrackerErrorCode::kTimeoutExceeded) {
                push_stop_reason(StopReason::kTimeout);
                co_return false;
            }
            if (res.error().code == BudgetTrackerErrorCode::kTotalQuotaExhausted ||
                res.error().code == BudgetTrackerErrorCode::kStageQuotaExhausted) {
                push_stop_reason(StopReason::kBudgetExhausted);
                co_return false;
            }
            co_return tl::unexpected(std::move(res.error()));
        }

        std::vector<ColoredMove> refill_wire_moves;
        if (problem.history_origin == HistoryOrigin::kGameHistory) {
            refill_wire_moves = probe.pre_moves;
        }
        refill_wire_moves.push_back(ColoredMove{
            .color = ctx.survival_tracker.to_play(),
            .move = bundle.move,
        });
        auto query = BuildProbeKataGoQuery(
            problem,
            ctx,
            probe,
            make_query_id("refill", pv, bundle.move) + "_r" + std::to_string(res->id) +
                FormatQueryBindingSuffix(
                    options.solver_config.default_max_visits, refill_wire_moves),
            options.solver_config.default_max_visits,
            options.override_settings,
            bundle.move);
        if (!query) {
            (void)tracker.release_undispatched(res->id);
            result.engine_path_aborted = true;
            result.error_detail = MakeEngineErrorDetail(query.error());
            push_stop_reason(StopReason::kEngineError);
            co_return false;
        }

        if (stop_token.stop_requested()) {
            (void)tracker.release_undispatched(res->id);
            push_stop_reason(StopReason::kCancelled);
            co_return false;
        }
        if (has_timed_out(elapsed_ms())) {
            (void)tracker.release_undispatched(res->id);
            push_stop_reason(StopReason::kTimeout);
            co_return false;
        }

        auto disp_ok = tracker.mark_dispatched(res->id);
        if (!disp_ok) {
            co_return tl::unexpected(std::move(disp_ok.error()));
        }
        bundle.attempted_by_engine = true;

        const uint32_t q_start = elapsed_ms();
        auto analyzed = co_await engine_client.async_analyze(
            *query, deadline_state->stop_source.get_token());
        const uint32_t q_end = elapsed_ms();
        const bool timed_out_on_arrival = has_timed_out(q_end);

        ProbeQueryTrace trace = MakeTraceSkeleton(
            probe,
            *query,
            res->id,
            "focus_and_refill",
            "single_step_refill",
            bundle.move,
            (q_end >= q_start) ? (q_end - q_start) : 0U);

        if (!analyzed.has_value()) {
            const EngineError& err = analyzed.error();
            trace.engine_error = err;
            trace.diagnostic.rules_overridden = (err.code == EngineErrorCode::kRulesOverridden);
            trace.diagnostic.completion_reason = CompletionReasonFromEngineError(err);
            result.query_traces.push_back(std::move(trace));

            // Mark candidate unresolved using the active dispatched reservation id BEFORE mark_cancelled.
            auto mark_unres_ok = tracker.mark_unresolved(
                MakeUnresolvedMoveSummary(bundle.move),
                CandidateEvalOrigin::kFramedProbe,
                res->id);
            if (!mark_unres_ok) {
                co_return tl::unexpected(std::move(mark_unres_ok.error()));
            }
            auto cancel_ok = tracker.mark_cancelled(res->id);
            if (!cancel_ok) {
                co_return tl::unexpected(std::move(cancel_ok.error()));
            }

            result.engine_path_aborted = true;
            if (err.code == EngineErrorCode::kRulesOverridden) {
                result.rules_overridden = true;
            }
            if (!result.error_detail.has_value() ||
                err.code == EngineErrorCode::kRulesOverridden) {
                result.error_detail = MakeEngineErrorDetail(err);
            }
            push_stop_reason(StopReason::kEngineError);
            if (timed_out_on_arrival) {
                push_stop_reason(StopReason::kTimeout);
            }
            co_return false;
        }

        const KataGoResult& kr = *analyzed;
        trace.actual_visits = kr.root_visits;
        trace.diagnostic.visits = kr.root_visits;
        trace.has_ownership = kr.root_ownership_defender.has_value();
        trace.no_results = kr.no_results;
        trace.was_cancelled = kr.was_cancelled;

        if (kr.was_cancelled) {
            const bool ext_cancelled = stop_token.stop_requested();
            const bool sibling_aborted =
                deadline_state->sibling_abort_requested.load(std::memory_order_acquire);
            if (ext_cancelled) {
                trace.diagnostic.completion_reason = "cancelled";
                push_stop_reason(StopReason::kCancelled);
            } else if (timed_out_on_arrival) {
                trace.diagnostic.completion_reason = "timeout";
                push_stop_reason(StopReason::kTimeout);
                if (bundle.unresolved_reason.empty()) {
                    bundle.unresolved_reason = "timeout";
                }
            } else if (sibling_aborted) {
                trace.diagnostic.completion_reason = "cancelled_by_sibling_error";
            } else {
                trace.diagnostic.completion_reason = "cancelled";
                push_stop_reason(StopReason::kCancelled);
            }
            result.query_traces.push_back(std::move(trace));
            auto mark_unres_ok = tracker.mark_unresolved(
                MakeUnresolvedMoveSummary(bundle.move),
                CandidateEvalOrigin::kFramedProbe,
                res->id);
            if (!mark_unres_ok) {
                co_return tl::unexpected(std::move(mark_unres_ok.error()));
            }
            auto cancel_ok = tracker.mark_cancelled(res->id);
            if (!cancel_ok) {
                co_return tl::unexpected(std::move(cancel_ok.error()));
            }
            co_return false;
        }

        if (timed_out_on_arrival) {
            trace.diagnostic.completion_reason = "timeout_late_response";
            result.query_traces.push_back(std::move(trace));
            auto comp_ok = tracker.mark_completed(res->id);
            if (!comp_ok) {
                co_return tl::unexpected(std::move(comp_ok.error()));
            }
            last_valid_root_res_id = res->id;
            push_stop_reason(StopReason::kTimeout);
            if (bundle.unresolved_reason.empty()) {
                bundle.unresolved_reason = "timeout";
            }
            co_return false;
        }

        trace.diagnostic.completion_reason = kr.no_results ? "no_results" : "converged";
        result.query_traces.push_back(std::move(trace));

        auto comp_ok = tracker.mark_completed(res->id);
        if (!comp_ok) {
            co_return tl::unexpected(std::move(comp_ok.error()));
        }
        last_valid_root_res_id = res->id;

        if (kr.no_results) {
            co_return false;
        }

        ProbeSampleEvidence ev;
        ev.probe = pv;
        ev.from_single_step_refill = true;
        ev.visits = kr.root_visits;
        ev.requested_max_visits = query->max_visits;
        ev.winrate_defender = kr.root_winrate_defender;
        ev.score_lead_defender = kr.root_score_lead_defender;
        ev.ownership_defender = kr.root_ownership_defender;
        if (ev.ownership_defender.has_value()) {
            const auto eval_own =
                EvaluateTargetOwnership(ctx, bundle.move, *ev.ownership_defender);
            ev.target_ownership_mean = eval_own.mean;
            ev.witness_mask_source = eval_own.source;
        }
        // Preserve raw best reply PV (without stripping artificial points) when refill returned move_infos.
        ev.raw_first_reply_known = true;
        ev.pv_inherited = false;
        ev.inherited_from_query_id = std::nullopt;
        ev.inherited_from_response_location = std::nullopt;
        ev.saw_secondary_artificial = false;
        std::vector<MoveOrPass> refill_pv;
        if (!kr.move_infos.empty()) {
            const MoveEvalInfo* best_reply = nullptr;
            for (const MoveEvalInfo& info : kr.move_infos) {
                if (best_reply == nullptr || info.visits > best_reply->visits ||
                    (info.visits == best_reply->visits &&
                     (info.policy_prior > best_reply->policy_prior ||
                      (info.policy_prior == best_reply->policy_prior &&
                       info.move.index < best_reply->move.index)))) {
                    best_reply = &info;
                }
            }
            if (best_reply != nullptr) {
                ev.raw_first_reply = ExtractChildMoveInfoFirstReply(*best_reply);
                const bool top_is_art =
                    ev.raw_first_reply.has_value() && !ev.raw_first_reply->is_pass() &&
                    artificial_mask.test(ev.raw_first_reply->to_coord());
                if (!top_is_art) {
                    for (const MoveEvalInfo& info : kr.move_infos) {
                        if (&info == best_reply || info.visits == 0U) {
                            continue;
                        }
                        const auto rep = ExtractChildMoveInfoFirstReply(info);
                        if (rep.has_value() && !rep->is_pass() &&
                            artificial_mask.test(rep->to_coord())) {
                            ev.saw_secondary_artificial = true;
                            break;
                        }
                    }
                }
                refill_pv.push_back(bundle.move);
                std::vector<MoveOrPass> tail = best_reply->pv;
                if (tail.empty() || tail.front() != best_reply->move) {
                    if (best_reply->move.is_valid()) {
                        tail.insert(tail.begin(), best_reply->move);
                    }
                }
                refill_pv.insert(refill_pv.end(), tail.begin(), tail.end());
            }
        }
        ev.reservation_id = res->id;
        ev.query_id = query->query_id;

        auto assign_refill_evidence = [&](std::optional<ProbeSampleEvidence>& slot) {
            if (!refill_pv.empty()) {
                if (slot.has_value()) {
                    ev.policy_prior = slot->policy_prior;
                }
                ev.pv = std::move(refill_pv);
            } else if (slot.has_value()) {
                ev.policy_prior = slot->policy_prior;
                ev.pv = slot->pv;
                if (ExtractFirstReplyFromPv(ev.pv, bundle.move).has_value()) {
                    ev.pv_inherited = true;
                    ev.inherited_from_query_id =
                        (slot->pv_inherited && slot->inherited_from_query_id.has_value())
                            ? slot->inherited_from_query_id
                            : std::optional<std::string>(slot->query_id);
                    ev.inherited_from_response_location =
                        (slot->pv_inherited && slot->inherited_from_response_location.has_value())
                            ? slot->inherited_from_response_location
                            : std::optional<std::string>(
                                  slot->from_single_step_refill
                                      ? std::string("root_visits")
                                      : ("move_infos[move=" +
                                         FormatMoveLabelForProvenance(bundle.move) + "]"));
                }
            } else {
                ev.pv.clear();
            }
            slot = std::move(ev);
        };

        if (pv == ProbeVariant::kStrict) {
            assign_refill_evidence(bundle.strict_evidence);
        } else if (pv == ProbeVariant::kLenient) {
            assign_refill_evidence(bundle.lenient_evidence);
        } else {
            assign_refill_evidence(bundle.equal_evidence);
        }
        co_return IsProbeSampleSufficient(
            (pv == ProbeVariant::kStrict) ? *bundle.strict_evidence
            : (pv == ProbeVariant::kLenient) ? *bundle.lenient_evidence
                                             : *bundle.equal_evidence,
            min_visits,
            probe);
    };

    while (!result.engine_path_aborted && !stop_token.stop_requested()) {
        const auto next_opt = tracker.pop_next(QueryBudgetStage::kFocusAndRefill);
        if (!next_opt.has_value()) {
            break;
        }
        const MoveOrPass mv = next_opt->move;
        if (!is_probe_eligible_move(mv)) {
            continue;
        }

        auto proven_res = try_unframed_rule_proof(mv);
        if (!proven_res) {
            co_return tl::unexpected(std::move(proven_res.error()));
        }
        if (*proven_res) {
            continue;
        }

        CandidateProbeBundle& b = ensure_bundle(mv);
        const auto needs_refill = [&](const std::optional<ProbeSampleEvidence>& ev,
                                      ProbeVariant pv) noexcept -> bool {
            return !ev.has_value() || !IsProbeSampleSufficient(*ev, min_visits, framed.probe(pv));
        };

        if (needs_refill(b.strict_evidence, ProbeVariant::kStrict)) {
            auto r_ok = co_await run_single_step_refill(b, ProbeVariant::kStrict);
            if (!r_ok) {
                co_return tl::unexpected(std::move(r_ok.error()));
            }
        }
        if (!result.engine_path_aborted && !stop_token.stop_requested() &&
            needs_refill(b.lenient_evidence, ProbeVariant::kLenient)) {
            auto r_ok = co_await run_single_step_refill(b, ProbeVariant::kLenient);
            if (!r_ok) {
                co_return tl::unexpected(std::move(r_ok.error()));
            }
        }

        if (!result.engine_path_aborted && has_sufficient_base_pair(b)) {
            const bool flipped =
                check_ko_flip_pair(b.move, *b.strict_evidence, *b.lenient_evidence);
            b.ko_flip_observed = flipped;
            b.needs_equal_probe = flipped;
            if (flipped) {
                if (!tracker.ko_flip_observed()) {
                    auto flip_ok = tracker.mark_ko_flip_observed(b.strict_evidence->reservation_id);
                    if (!flip_ok) {
                        co_return tl::unexpected(std::move(flip_ok.error()));
                    }
                }
                if (stop_token.stop_requested()) {
                    push_stop_reason(StopReason::kCancelled);
                } else if (has_timed_out(elapsed_ms())) {
                    push_stop_reason(StopReason::kTimeout);
                } else {
                    if (!result.equal_root_probe_dispatched) {
                        auto eq_ok = co_await try_dispatch_equal_root_probe(b.strict_evidence->reservation_id);
                        if (!eq_ok) {
                            co_return tl::unexpected(std::move(eq_ok.error()));
                        }
                    }
                    if (!result.engine_path_aborted && !stop_token.stop_requested() &&
                        needs_refill(b.equal_evidence, ProbeVariant::kEqual)) {
                        auto r_ok = co_await run_single_step_refill(b, ProbeVariant::kEqual);
                        if (!r_ok) {
                            co_return tl::unexpected(std::move(r_ok.error()));
                        }
                    }
                }
            }
        }
    }

    if (stop_token.stop_requested()) {
        push_stop_reason(StopReason::kCancelled);
    }
    if (deadline_state->deadline_expired.load(std::memory_order_acquire)) {
        push_stop_reason(StopReason::kTimeout);
    }

    // 5. Final settlement: void polluted engine estimates on fatal EngineError while preserving
    //    independent kRuleProven candidates, and push under-evidenced attempted candidates into unresolved_moves.
    if (result.engine_path_aborted) {
        tracker.void_engine_estimates_on_engine_error();
    }

    for (const MoveOrPass mv : tracker.legal_root_moves()) {
        if (!bundles[mv.index].has_value()) {
            continue;
        }
        CandidateProbeBundle& b = *bundles[mv.index];
        if (b.gate_status == CandidateGateStatus::kRuleProven) {
            result.rule_proven_candidates.push_back(mv);
            result.candidates.push_back(b);
            continue;
        }

        if (result.engine_path_aborted) {
            b.strict_evidence.reset();
            b.lenient_evidence.reset();
            b.equal_evidence.reset();
            if (b.attempted_by_engine) {
                b.gate_status = CandidateGateStatus::kUnresolvedEngineError;
                b.unresolved_reason = result.rules_overridden ? "rules_overridden" : "engine_error";
                if (tracker.candidate_bucket(mv) != CandidateBucket::kUnresolved) {
                    auto unres_ok = tracker.mark_unresolved(
                        MakeUnresolvedMoveSummary(mv),
                        CandidateEvalOrigin::kFramedProbe,
                        last_valid_root_res_id);
                    if (!unres_ok) {
                        co_return tl::unexpected(std::move(unres_ok.error()));
                    }
                }
                result.unresolved_candidates.push_back(mv);
            } else {
                b.gate_status = CandidateGateStatus::kUnchecked;
            }
            result.candidates.push_back(b);
            continue;
        }

        const bool strict_ok =
            b.strict_evidence.has_value() &&
            IsProbeSampleSufficient(*b.strict_evidence, min_visits, framed.probe(ProbeVariant::kStrict));
        const bool lenient_ok =
            b.lenient_evidence.has_value() &&
            IsProbeSampleSufficient(*b.lenient_evidence, min_visits, framed.probe(ProbeVariant::kLenient));
        if (strict_ok && lenient_ok) {
            const bool flipped =
                check_ko_flip_pair(b.move, *b.strict_evidence, *b.lenient_evidence);
            b.ko_flip_observed = flipped;
            b.needs_equal_probe = flipped;
        }
        const bool equal_ok =
            !b.needs_equal_probe ||
            (b.equal_evidence.has_value() &&
             IsProbeSampleSufficient(*b.equal_evidence, min_visits, framed.probe(ProbeVariant::kEqual)));

        if (strict_ok && lenient_ok && equal_ok) {
            b.gate_status = CandidateGateStatus::kPassedEngineGate;
            result.gate_passed_candidates.push_back(mv);
        } else if (b.attempted_by_engine) {
            b.gate_status = CandidateGateStatus::kUnresolvedInsufficientEvidence;
            if (b.unresolved_reason.empty()) {
                if (!strict_ok) {
                    b.unresolved_reason = "strict_probe_insufficient_visits_or_ownership";
                } else if (!lenient_ok) {
                    b.unresolved_reason = "lenient_probe_insufficient_visits_or_ownership";
                } else {
                    b.unresolved_reason = "equal_probe_insufficient_visits_or_ownership";
                }
            }
            if (tracker.candidate_bucket(mv) != CandidateBucket::kUnresolved) {
                std::optional<uint64_t> attr_id = last_valid_root_res_id;
                if (b.strict_evidence.has_value()) {
                    attr_id = b.strict_evidence->reservation_id;
                } else if (b.lenient_evidence.has_value()) {
                    attr_id = b.lenient_evidence->reservation_id;
                }
                auto unres_ok = tracker.mark_unresolved(
                    MakeUnresolvedMoveSummary(mv),
                    CandidateEvalOrigin::kFramedProbe,
                    attr_id);
                if (!unres_ok) {
                    co_return tl::unexpected(std::move(unres_ok.error()));
                }
            }
            result.unresolved_candidates.push_back(mv);
        } else {
            b.gate_status = CandidateGateStatus::kUnchecked;
        }
        result.candidates.push_back(b);
    }

    result.stop_reason = ResolvePrimaryStopReason(
        result.observed_stop_reasons, StopReason::kSearchConverged);
    tracker.finalize_unchecked_reasons(result.stop_reason);

    result.query_diagnostics.reserve(result.query_traces.size());
    for (const ProbeQueryTrace& trace : result.query_traces) {
        result.query_diagnostics.push_back(trace.diagnostic);
    }

    auto inv_ok = tracker.verify_invariants();
    if (!inv_ok) {
        co_return tl::unexpected(std::move(inv_ok.error()));
    }
    co_return result;
}

} // namespace tsumego::v1
