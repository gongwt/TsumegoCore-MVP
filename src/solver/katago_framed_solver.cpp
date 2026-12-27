#include "solver/katago_framed_solver.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <ctime>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>

#include "common/board_history.hpp"
#include "common/sgf_codec.hpp"
#include "solver/budget_tracker.hpp"
#include "solver/probe_orchestrator.hpp"
#include "solver/status_classifier.hpp"
#include "solver/tree_distiller.hpp"
#include "topology/benson.hpp"
#include "topology/topology_analyzer.hpp"

namespace tsumego::v1 {
namespace {

inline constexpr double kOwnershipEps = 1e-6;

[[nodiscard]] uint64_t ReadThreadCpuMicros() noexcept {
#ifdef _WIN32
    FILETIME creation{}, exit_t{}, kernel{}, user{};
    if (!::GetThreadTimes(::GetCurrentThread(), &creation, &exit_t, &kernel, &user)) {
        return 0ULL;
    }
    auto to_u64 = [](const FILETIME& ft) noexcept -> uint64_t {
        return (static_cast<uint64_t>(ft.dwHighDateTime) << 32U) |
               static_cast<uint64_t>(ft.dwLowDateTime);
    };
    return (to_u64(kernel) + to_u64(user)) / 10ULL;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
    timespec ts{};
    if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
        return 0ULL;
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
           static_cast<uint64_t>(ts.tv_nsec) / 1000ULL;
#else
    return 0ULL;
#endif
}

struct ScopedStagePerf {
    StagePerfCounters* target = nullptr;
    std::chrono::steady_clock::time_point wall_start{};
    uint64_t cpu_start = 0ULL;

    explicit ScopedStagePerf(StagePerfCounters* t) noexcept : target(t) {
        if (target != nullptr) {
            wall_start = std::chrono::steady_clock::now();
            cpu_start = ReadThreadCpuMicros();
        }
    }

    ~ScopedStagePerf() noexcept {
        if (target != nullptr) {
            const auto w_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - wall_start)
                                  .count();
            if (w_us > 0) {
                target->wall_us += static_cast<uint64_t>(w_us);
            }
            const uint64_t c_end = ReadThreadCpuMicros();
            if (c_end >= cpu_start) {
                target->thread_cpu_us += (c_end - cpu_start);
            }
        }
    }

    ScopedStagePerf(const ScopedStagePerf&) = delete;
    ScopedStagePerf& operator=(const ScopedStagePerf&) = delete;
};

[[nodiscard]] std::string CompletionReasonFromEngineError(const EngineError& err) {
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

[[nodiscard]] ErrorDetail MakeEngineErrorDetail(const EngineError& err) {
    ErrorDetail detail;
    detail.field = (err.code == EngineErrorCode::kRulesOverridden) ? "rules" : "engine";
    detail.reason = err.message;
    detail.query_id = err.query_id;
    detail.actual_rules = err.actual_rules;
    return detail;
}

[[nodiscard]] std::string ProbeVariantName(ProbeVariant v) {
    switch (v) {
    case ProbeVariant::kStrict:  return "strict";
    case ProbeVariant::kLenient: return "lenient";
    case ProbeVariant::kEqual:   return "equal";
    }
    return "strict";
}

[[nodiscard]] ProbeVariant InferProbeVariantFromQueryId(
    const std::string& raw_probe_id,
    const std::string& query_id) noexcept {
    if (raw_probe_id == "lenient" || query_id.find("_lenient_") != std::string::npos) {
        return ProbeVariant::kLenient;
    }
    if (raw_probe_id == "equal" || query_id.find("_equal_") != std::string::npos) {
        return ProbeVariant::kEqual;
    }
    return ProbeVariant::kStrict;
}

[[nodiscard]] std::string NormalizeDiagnosticStage(std::string stage) {
    if (stage == "focus_and_refill" || stage == "single_step_refill" || stage == "focus" ||
        stage == "focus_refill") {
        return "focus_refill";
    }
    if (stage == "tier2" || stage == "tier_2") {
        return "tier2";
    }
    if (stage == "fallback" || stage == "fallback_sweep") {
        return "fallback";
    }
    return "root_probe";
}

[[nodiscard]] bool IsCandidateInsufficient(
    const std::optional<ProbeSampleEvidence>& ev,
    uint32_t min_visits,
    const FramedProbe& probe) noexcept {
    if (!probe.invariants_verified || !probe.komi.probe_qualitative_enabled ||
        probe.komi.komi_clamped) {
        return true;
    }
    return !ev.has_value() || ev->visits < min_visits || !ev->ownership_defender.has_value();
}

[[nodiscard]] std::optional<uint64_t> PickReservationIdForBundle(
    const CandidateProbeBundle& b) noexcept {
    if (b.strict_evidence.has_value() && b.strict_evidence->reservation_id != 0U) {
        return b.strict_evidence->reservation_id;
    }
    if (b.lenient_evidence.has_value() && b.lenient_evidence->reservation_id != 0U) {
        return b.lenient_evidence->reservation_id;
    }
    if (b.equal_evidence.has_value() && b.equal_evidence->reservation_id != 0U) {
        return b.equal_evidence->reservation_id;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<double> ComputeMaskOwnershipMean(
    const BitMask361& raw_mask,
    const std::array<float, kBoardIntersections>& ownership_defender) noexcept {
    const BitMask361 clean = SanitizeMask(raw_mask);
    const uint32_t n = clean.count();
    if (n == 0U) {
        return std::nullopt;
    }
    double sum = 0.0;
    bool valid = true;
    ForEachPoint(clean, [&](uint16_t idx) {
        if (!valid) {
            return;
        }
        const double v = static_cast<double>(ownership_defender[idx]);
        if (!std::isfinite(v)) {
            valid = false;
            return;
        }
        sum += v;
    });
    if (!valid) {
        return std::nullopt;
    }
    return sum / static_cast<double>(n);
}

void PopulateReferenceStateMetadata(
    const FramedProbeSet& framed,
    ProbeVariant pv,
    QueryExportMetadata& meta) {
    const FramedProbe& fp = framed.probe(pv);
    const std::optional<Coord> dame_pt =
        (fp.ko_bank.sente_dame.enabled && fp.ko_bank.sente_dame.dame_coord.has_value() &&
         fp.ko_bank.sente_dame.dame_coord->is_valid())
            ? fp.ko_bank.sente_dame.dame_coord
            : std::nullopt;

    if (fp.ko_bank.slots.empty() && !dame_pt.has_value()) {
        meta.has_reference_state = false;
        meta.reference_state_reason = "no_external_ko_bank_template";
        return;
    }

    meta.has_reference_state = true;
    meta.template_set_version =
        IsSupportedKoThreatTemplateSetVersion(framed.effective_config.ko_threat_template_set_version)
            ? framed.effective_config.ko_threat_template_set_version
            : std::string(kDefaultKoThreatTemplateSetVersion);
    meta.sente_dame_coord = dame_pt;
    meta.instance_template_ids.clear();
    meta.instance_anchors.clear();
    meta.instance_orientations.clear();
    meta.instance_color_swapped.clear();

    for (const KoThreatSlot& slot : fp.ko_bank.slots) {
        if (const auto placement = InferKoThreatSlotPlacement(slot); placement.has_value()) {
            meta.instance_template_ids.push_back(placement->template_id);
            meta.instance_anchors.push_back(placement->anchor);
            meta.instance_orientations.push_back(placement->orientation);
            meta.instance_color_swapped.push_back(placement->color_swapped);
            continue;
        }
        std::optional<Coord> anchor;
        ForEachPoint(SanitizeMask(slot.footprint), [&](uint16_t idx) {
            if (!anchor.has_value()) {
                anchor = MoveOrPass{idx}.to_coord();
            }
        });
        if (!anchor.has_value()) {
            anchor = slot.trigger_move;
        }
        meta.instance_template_ids.push_back(
            slot.template_id.empty() ? std::string("ko-slot") : slot.template_id);
        meta.instance_anchors.push_back(*anchor);
        meta.instance_orientations.push_back(0U);
        meta.instance_color_swapped.push_back(slot.owner == Color::kWhite);
    }
}

/// Captures exact wire-level query metadata (`history_path`, `max_visits_requested`, cancellation
/// timings) and triggers the `kRefillAndFocus` progress event on the very first Tier-1 refill dispatch
/// without modifying committed T4.2/T4.3 modules.
[[nodiscard]] std::optional<KataGoCancelTiming> ResolveCancelTimings(
    const std::string& query_id,
    const std::optional<KataGoCancelTiming>& result_timing,
    const std::function<std::optional<PerQueryCancelTimings>(const std::string&)>& provider) {
    if (result_timing.has_value() &&
        std::isfinite(result_timing->cancel_dispatch_ms) &&
        std::isfinite(result_timing->stop_confirm_ms) &&
        result_timing->cancel_dispatch_ms >= 0.0 &&
        result_timing->stop_confirm_ms >= 0.0) {
        return result_timing;
    }
    if (provider && !query_id.empty()) {
        if (const auto custom = provider(query_id);
            custom.has_value() &&
            custom->cancel_dispatch_ms.has_value() &&
            custom->stop_confirm_ms.has_value() &&
            std::isfinite(*custom->cancel_dispatch_ms) &&
            std::isfinite(*custom->stop_confirm_ms) &&
            *custom->cancel_dispatch_ms >= 0.0 &&
            *custom->stop_confirm_ms >= 0.0) {
            return KataGoCancelTiming{
                .cancel_dispatch_ms = *custom->cancel_dispatch_ms,
                .stop_confirm_ms = *custom->stop_confirm_ms,
            };
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::string InferDiagnosticStageFromQueryId(const std::string& query_id) {
    if (query_id.find("_t2_") != std::string::npos ||
        query_id.find("_stab_") != std::string::npos ||
        query_id.find("_sente_") != std::string::npos ||
        query_id.find("_sente_ref_") != std::string::npos ||
        query_id.find("_ko_ans_") != std::string::npos ||
        query_id.find("_ko_ign_") != std::string::npos) {
        return "tier2";
    }
    if (query_id.find("_refill_") != std::string::npos) {
        return "focus_refill";
    }
    if (query_id.find("_fb_") != std::string::npos) {
        return "fallback";
    }
    return "root_probe";
}

[[nodiscard]] std::string InferExecStageFromQueryId(
    const std::string& budget_stage,
    const std::string& query_id) {
    if (query_id.find("_stab_") != std::string::npos) {
        return "stability_deepening";
    }
    if (query_id.find("_sente_") != std::string::npos ||
        query_id.find("_sente_ref_") != std::string::npos ||
        query_id.find("_ko_ans_") != std::string::npos ||
        query_id.find("_ko_ign_") != std::string::npos) {
        return "classification_and_ko_sente";
    }
    if (query_id.find("_t2_") != std::string::npos || budget_stage == "tier2") {
        return "tier2_verification";
    }
    if (query_id.find("_fb_") != std::string::npos || budget_stage == "fallback") {
        return "fallback_sweep";
    }
    return "tier1_probes";
}

[[nodiscard]] std::string ExecStageFromAuxTag(const std::string& tag, const std::string& budget_stage) {
    if (tag == "stab") {
        return "stability_deepening";
    }
    if (tag == "sente" || tag == "sente_ref" || tag == "ko_ans" || tag == "ko_ign") {
        return "classification_and_ko_sente";
    }
    if (budget_stage == "fallback") {
        return "fallback_sweep";
    }
    if (budget_stage == "tier2") {
        return "tier2_verification";
    }
    return "tier1_probes";
}

class ObservingEngineProxy final : public IKataGoClient {
public:
    struct CapturedQueryMeta {
        std::vector<ColoredMove> history_path;
        uint32_t max_visits_requested = 1U;
        std::optional<uint32_t> queue_ms;
        std::optional<std::string> queue_ms_reason;
        std::optional<double> cancel_dispatch_ms;
        std::optional<double> stop_confirm_ms;
        QueryDiagnosticRecord backup_diag;
        ProbeVariant probe_variant = ProbeVariant::kStrict;
    };

    ObservingEngineProxy(
        IKataGoClient& inner,
        std::size_t pre_moves_len,
        std::function<void()> on_tier1_refill,
        std::function<std::optional<PerQueryCancelTimings>(const std::string&)> timing_provider)
        : inner_(inner),
          pre_moves_len_(pre_moves_len),
          on_tier1_refill_(std::move(on_tier1_refill)),
          timing_provider_(std::move(timing_provider)) {}

    void set_tier1_mode(bool active) noexcept { in_tier1_mode_ = active; }

    boost::asio::awaitable<Expected<KataGoResult, EngineError>> async_analyze(
        const KataGoQuery& query,
        std::stop_token st) override {
        if (in_tier1_mode_ && !refill_stage_emitted_ &&
            (query.query_id.find("_refill_") != std::string::npos ||
             query.moves.size() > pre_moves_len_)) {
            refill_stage_emitted_ = true;
            if (on_tier1_refill_) {
                on_tier1_refill_();
            }
        }

        const auto t0 = std::chrono::steady_clock::now();
        auto res = co_await inner_.async_analyze(query, st);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();

        CapturedQueryMeta meta;
        meta.history_path = query.moves;
        meta.max_visits_requested = std::max(1U, query.max_visits);
        meta.probe_variant = InferProbeVariantFromQueryId("", query.query_id);
        meta.backup_diag.query_id = query.query_id;
        meta.backup_diag.stage = InferDiagnosticStageFromQueryId(query.query_id);
        meta.backup_diag.probe_id = ProbeVariantName(meta.probe_variant);
        meta.backup_diag.calibrated_komi = static_cast<double>(query.calibrated_komi);
        meta.backup_diag.elapsed_ms = (elapsed <= 0) ? 0U : static_cast<uint32_t>(elapsed);
        if (res.has_value()) {
            meta.queue_ms = res->queue_ms;
            meta.queue_ms_reason = res->queue_ms.has_value()
                                       ? std::string("measured_submit_to_dispatch_ms")
                                       : std::string("not_reported_by_engine_client");
            meta.backup_diag.visits = res->root_visits;
            if (res->was_cancelled) {
                meta.backup_diag.completion_reason = "cancelled";
            } else if (res->no_results) {
                meta.backup_diag.completion_reason = "no_results";
            } else {
                meta.backup_diag.completion_reason = "converged";
            }
        } else {
            meta.queue_ms = res.error().queue_ms;
            meta.queue_ms_reason = res.error().queue_ms.has_value()
                                       ? std::string("measured_submit_to_dispatch_ms")
                                       : std::string("not_reported_by_engine_client");
            meta.backup_diag.rules_overridden =
                (res.error().code == EngineErrorCode::kRulesOverridden);
            meta.backup_diag.completion_reason = CompletionReasonFromEngineError(res.error());
        }
        if (st.stop_requested() || (res.has_value() && res->was_cancelled)) {
            const std::optional<KataGoCancelTiming> kt =
                res.has_value() ? res->cancel_timing : std::optional<KataGoCancelTiming>{};
            if (const auto resolved = ResolveCancelTimings(query.query_id, kt, timing_provider_);
                resolved.has_value()) {
                meta.cancel_dispatch_ms = resolved->cancel_dispatch_ms;
                meta.stop_confirm_ms = resolved->stop_confirm_ms;
            }
        }
        if (!query.query_id.empty()) {
            if (!captured_.contains(query.query_id)) {
                captured_order_.push_back(query.query_id);
            }
            captured_[query.query_id] = std::move(meta);
        }
        co_return res;
    }

    [[nodiscard]] const CapturedQueryMeta* find_captured(const std::string& query_id) const {
        const auto it = captured_.find(query_id);
        return (it != captured_.end()) ? &it->second : nullptr;
    }

    [[nodiscard]] const std::vector<std::string>& captured_order() const noexcept {
        return captured_order_;
    }

private:
    IKataGoClient& inner_;
    std::size_t pre_moves_len_ = 0U;
    std::function<void()> on_tier1_refill_;
    std::function<std::optional<PerQueryCancelTimings>(const std::string&)> timing_provider_;
    bool in_tier1_mode_ = false;
    bool refill_stage_emitted_ = false;
    std::vector<std::string> captured_order_;
    std::unordered_map<std::string, CapturedQueryMeta> captured_;
};

struct SingleKoReplaySetup {
    explicit SingleKoReplaySetup(SurvivalTracker tracker) : ko_tracker(std::move(tracker)) {}

    std::vector<MoveOrPass> ko_replay_moves;
    std::vector<ColoredMove> ko_replay_colored;
    SurvivalTracker ko_tracker;
    Coord actual_ko_coord{0, 0};
    Color first_capture_side = Color::kBlack;
    Color first_threat_side = Color::kWhite;
    BitMask361 primary_ko_pair;
    MoveOrPass ko_resolve_move = MoveOrPass::pass();
};

[[nodiscard]] bool TriggersSecondKo(
    const MoveTransition& tr,
    const MoveOrPass& mv,
    const BitMask361& primary_pair) noexcept {
    if (mv.is_pass() || tr.captured_count != 1U || !tr.next_state.simple_ko_point.has_value()) {
        return false;
    }
    const BitMask361 pair = SinglePointMask(mv.to_coord()) |
                            SinglePointMask(*tr.next_state.simple_ko_point);
    return pair != primary_pair;
}

[[nodiscard]] std::vector<SingleKoReplaySetup> CollectSingleKoPrefixAndResolveMoves(
    const ResolvedProblemContext& ctx,
    const BitMask361& clean_roi,
    const BitMask361& artificial_mask,
    std::span<const std::vector<MoveOrPass>> candidate_pvs) {
    std::vector<SingleKoReplaySetup> results;
    const BitMask361 eligible = SanitizeMask(clean_roi) & ~SanitizeMask(artificial_mask);
    if (eligible.empty()) {
        return results;
    }

    // C6: Enumerate ALL valid single-ko prefixes along each PV (including subsequent recaptures of
    // the same ko pair; stop that PV if a second distinct ko appears) and all valid resolve moves.
    for (const auto& pv : candidate_pvs) {
        if (pv.empty()) {
            continue;
        }
        SurvivalTracker tracker = ctx.survival_tracker;
        std::optional<BitMask361> first_pair;
        std::optional<Color> capture_side;
        std::vector<MoveOrPass> prefix;
        std::vector<ColoredMove> colored_prefix;

        for (const MoveOrPass mv : pv) {
            if (!mv.is_pass()) {
                if (!mv.is_valid() || artificial_mask.test(mv.index) || !clean_roi.test(mv.index)) {
                    break;
                }
            }
            const Color mover = tracker.to_play();
            const auto tr = tracker.play(mv);
            if (!tr.has_value()) {
                break;
            }
            prefix.push_back(mv);
            colored_prefix.push_back(ColoredMove{.color = mover, .move = mv});

            if (mv.is_pass() || tr->captured_count != 1U ||
                !tr->next_state.simple_ko_point.has_value()) {
                continue;
            }
            const BitMask361 pair = SinglePointMask(mv.to_coord()) |
                                    SinglePointMask(*tr->next_state.simple_ko_point);
            if (!first_pair.has_value()) {
                first_pair = pair;
                capture_side = mover;
            } else if (*first_pair != pair) {
                // Encountered a second distinct ko on this PV; cannot treat as single-ko.
                break;
            }
            const auto proof = EvaluateOriginalBoardProof(tracker);
            if (!proof.has_value() || proof->proven) {
                continue;
            }

            SurvivalTracker after_pass = tracker;
            const Color threat_side = OppositeColor(*capture_side);
            if (after_pass.to_play() != threat_side ||
                !after_pass.play(MoveOrPass::pass()).has_value()) {
                continue;
            }
            const Coord actual_ko_coord = *tr->next_state.simple_ko_point;
            const MoveOrPass recap_mv = MoveOrPass::from_coord(actual_ko_coord);
            std::vector<MoveOrPass> ign_candidates;
            if (eligible.test(recap_mv.index)) {
                ign_candidates.push_back(recap_mv);
            }
            ForEachPoint(eligible, [&](uint16_t idx) {
                const MoveOrPass cand{idx};
                if (cand != recap_mv) {
                    ign_candidates.push_back(cand);
                }
            });

            for (const MoveOrPass ign_mv : ign_candidates) {
                SurvivalTracker ign_tr_state = after_pass;
                const auto ign_tr = ign_tr_state.play(ign_mv);
                if (!ign_tr.has_value() || ign_tr_state.board().simple_ko_point.has_value() ||
                    TriggersSecondKo(*ign_tr, ign_mv, *first_pair)) {
                    continue;
                }
                const auto board_recap = PlayMoveWithInfo(
                    ign_tr_state.board(), threat_side, recap_mv);
                const bool primary_ko_still_recapturable =
                    board_recap.has_value() &&
                    !(board_recap->captured_stones & *first_pair).empty();
                const auto ign_i1_proof = EvaluateOriginalBoardProof(ign_tr_state);
                const bool target_settled_at_i1 = ign_i1_proof.has_value() && ign_i1_proof->proven;
                if (primary_ko_still_recapturable && !target_settled_at_i1) {
                    continue;
                }
                SingleKoReplaySetup setup(tracker);
                setup.ko_replay_moves = prefix;
                setup.ko_replay_colored = colored_prefix;
                setup.actual_ko_coord = actual_ko_coord;
                setup.first_capture_side = *capture_side;
                setup.first_threat_side = threat_side;
                setup.primary_ko_pair = *first_pair;
                setup.ko_resolve_move = ign_mv;
                results.push_back(std::move(setup));
            }
        }
    }
    return results;
}

[[nodiscard]] std::optional<bool> EvaluateProjectedAnsweredKoFavorability(
    const ResolvedProblemContext& fresh_ctx,
    const SurvivalTracker& ko_tracker,
    Color first_threat_side,
    Coord actual_ko_coord,
    const BitMask361& primary_ko_pair,
    const BitMask361& clean_roi,
    const BoardState& expected_framed_ans_board,
    const BitMask361& witness_mask,
    const KataGoResult& kr,
    const SolverConfig& cfg,
    bool keep_original) {
    BoardState pre_recap = ko_tracker.board();
    pre_recap.simple_ko_point.reset();
    const auto recap_tr = PlayMoveWithInfo(
        pre_recap, first_threat_side, MoveOrPass::from_coord(actual_ko_coord));
    if (!recap_tr.has_value() || recap_tr->captured_count != 1U ||
        !recap_tr->next_state.simple_ko_point.has_value()) {
        return std::nullopt;
    }
    const BitMask361 pair =
        SinglePointMask(actual_ko_coord) | SinglePointMask(*recap_tr->next_state.simple_ko_point);
    if (pair != primary_ko_pair) {
        return std::nullopt;
    }
    if ((SanitizeMask(expected_framed_ans_board.black_stones) & clean_roi) !=
            (SanitizeMask(recap_tr->next_state.black_stones) & clean_roi) ||
        (SanitizeMask(expected_framed_ans_board.white_stones) & clean_roi) !=
            (SanitizeMask(recap_tr->next_state.white_stones) & clean_roi)) {
        return std::nullopt;
    }

    const auto benson = ComputeBensonPassAlive(recap_tr->next_state, fresh_ctx.target.defender_color);
    if (!benson.has_value()) {
        return std::nullopt;
    }
    std::optional<bool> proof_fav;
    const SurvivalSnapshot ko_snap = ko_tracker.snapshot();
    if (keep_original) {
        const BitMask361 surv_orig =
            SanitizeMask(ko_snap.surviving_original_stones) & ~recap_tr->captured_stones;
        if (surv_orig.empty()) {
            proof_fav = false;
        } else {
            bool all_orig_surviving = !fresh_ctx.target.original_target_chain_masks.empty();
            for (const BitMask361& cm : fresh_ctx.target.original_target_chain_masks) {
                if ((SanitizeMask(cm) & surv_orig).empty()) {
                    all_orig_surviving = false;
                    break;
                }
            }
            const BitMask361 def_stones = SanitizeMask(
                (fresh_ctx.target.defender_color == Color::kBlack)
                    ? recap_tr->next_state.black_stones
                    : recap_tr->next_state.white_stones);
            const BitMask361 carriers = FloodFillComponent(surv_orig & def_stones, def_stones);
            if (all_orig_surviving && !carriers.empty() && benson->are_all_stones_alive(carriers)) {
                proof_fav = true;
            }
        }
    } else {
        const BitMask361 def_stones = SanitizeMask(
            (fresh_ctx.target.defender_color == Color::kBlack)
                ? recap_tr->next_state.black_stones
                : recap_tr->next_state.white_stones);
        BitMask361 seeds = SanitizeMask(ko_snap.attributed_zone_witness_stones) &
                           ~recap_tr->captured_stones;
        if (first_threat_side == fresh_ctx.target.defender_color &&
            fresh_ctx.target.target_zone.test(actual_ko_coord)) {
            seeds.set(actual_ko_coord);
        }
        const BitMask361 zone_w = FloodFillComponent(seeds & def_stones, def_stones);
        for (const BitMask361& alive_c : benson->alive_chains) {
            if (!(alive_c & zone_w).empty()) {
                proof_fav = true;
                break;
            }
        }
    }

    if (!kr.root_ownership_defender.has_value()) {
        return std::nullopt;
    }
    const auto mean = ComputeMaskOwnershipMean(witness_mask, *kr.root_ownership_defender);
    if (!mean.has_value()) {
        return std::nullopt;
    }
    std::optional<bool> engine_fav;
    if (*mean + kOwnershipEps >= cfg.theta_ko_alive) {
        engine_fav = true;
    } else if (*mean - kOwnershipEps <= cfg.theta_ko_dead) {
        engine_fav = false;
    }
    if (!engine_fav.has_value()) {
        return std::nullopt;
    }
    if (proof_fav.has_value() && *proof_fav != *engine_fav) {
        return std::nullopt;
    }
    return engine_fav;
}

[[nodiscard]] std::optional<bool> EvaluateKoBranchFavorability(
    const SurvivalTracker& branch_tracker,
    const BitMask361& witness_mask,
    const KataGoResult& kr,
    const SolverConfig& cfg,
    bool keep_original) {
    std::optional<bool> proof_fav;
    const auto proof = EvaluateOriginalBoardProof(branch_tracker);
    const SurvivalSnapshot snap = branch_tracker.snapshot();
    if (proof.has_value()) {
        if ((proof->proven && proof->status == LifeStatus::kDead) ||
            (keep_original && snap.all_original_chains_captured)) {
            proof_fav = false;
        } else if (proof->proven && proof->status == LifeStatus::kUnconditionalAlive) {
            proof_fav = true;
        }
    }
    if (!kr.root_ownership_defender.has_value()) {
        return std::nullopt;
    }
    const auto mean = ComputeMaskOwnershipMean(witness_mask, *kr.root_ownership_defender);
    if (!mean.has_value()) {
        return std::nullopt;
    }
    std::optional<bool> engine_fav;
    if (*mean + kOwnershipEps >= cfg.theta_ko_alive) {
        engine_fav = true;
    } else if (*mean - kOwnershipEps <= cfg.theta_ko_dead) {
        engine_fav = false;
    }
    if (!engine_fav.has_value()) {
        return std::nullopt;
    }
    if (proof_fav.has_value() && *proof_fav != *engine_fav) {
        return std::nullopt;
    }
    return engine_fav;
}

[[nodiscard]] bool StatusPreservedOnSenteProbe(
    LifeStatus settled_status,
    double worst_mean,
    const SolverConfig& cfg) noexcept {
    switch (settled_status) {
    case LifeStatus::kUnconditionalAlive:
        return worst_mean + kOwnershipEps >= cfg.theta_unconditional_alive;
    case LifeStatus::kSeki:
        return worst_mean + kOwnershipEps >= cfg.theta_ko_alive;
    case LifeStatus::kDead:
        return worst_mean - kOwnershipEps <= cfg.theta_unconditional_dead;
    default:
        return false;
    }
}

[[nodiscard]] std::optional<double> ComputeWorstCasePostTenukiMean(
    const KataGoResult& kr,
    const BitMask361& eval_mask,
    const BitMask361& clean_roi,
    const BitMask361& artificial_mask,
    LifeStatus settled_status,
    uint32_t min_visits) {
    if (!kr.root_ownership_defender.has_value()) {
        return std::nullopt;
    }
    const auto root_mean = ComputeMaskOwnershipMean(eval_mask, *kr.root_ownership_defender);
    if (!root_mean.has_value()) {
        return std::nullopt;
    }
    double worst = *root_mean;
    const bool defender_wants_high = (settled_status != LifeStatus::kDead);

    for (const MoveEvalInfo& info : kr.move_infos) {
        if (info.visits < min_visits || !info.ownership_defender.has_value()) {
            continue;
        }
        if (!info.move.is_pass()) {
            if (!info.move.is_valid() || artificial_mask.test(info.move.index) ||
                !clean_roi.test(info.move.index)) {
                continue;
            }
        }
        const auto m_opt = ComputeMaskOwnershipMean(eval_mask, *info.ownership_defender);
        if (!m_opt.has_value()) {
            continue;
        }
        if (defender_wants_high) {
            worst = std::min(worst, *m_opt);
        } else {
            worst = std::max(worst, *m_opt);
        }
    }
    return worst;
}

} // namespace

void LatestWinsProgressSinkAdapter::on_progress(const SolveProgressEvent& event) noexcept {
    total_callbacks_.fetch_add(1U, std::memory_order_acq_rel);
    if (event.stage == SolveStage::kCompleted) {
        completed_callbacks_.fetch_add(1U, std::memory_order_acq_rel);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (event.stage == SolveStage::kCompleted) {
            // Copy terminal frame by value synchronously and protect from being overwritten.
            terminal_event_ = event;
        } else {
            // Latest-wins overwrite for non-terminal frames.
            slot_ = event;
        }
    }
    cv_.notify_one();
}

bool LatestWinsProgressSinkAdapter::try_consume_latest(SolveProgressEvent& out_event) {
    std::lock_guard<std::mutex> lock(mutex_);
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

void LatestWinsProgressSinkAdapter::mark_shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutdown_ = true;
    }
    cv_.notify_all();
}

KataGoFramedSolver::KataGoFramedSolver(
    IKataGoClient& engine_client,
    KataGoFramedSolverOptions options)
    : engine_client_(engine_client), options_(std::move(options)) {}

boost::asio::awaitable<SolveReport> KataGoFramedSolver::async_solve(
    const TsumegoProblem& problem,
    std::stop_token st) {
    SolveWithExportResult res = co_await async_solve_with_export(problem, st, nullptr);
    co_return std::move(res.report_);
}

boost::asio::awaitable<SolveReport> KataGoFramedSolver::async_solve(
    const TsumegoProblem& problem,
    std::stop_token st,
    ISolveProgressSink* sink) {
    SolveWithExportResult res = co_await async_solve_with_export(problem, st, sink);
    co_return std::move(res.report_);
}

boost::asio::awaitable<SolveWithExportResult> KataGoFramedSolver::async_solve_with_export(
    const TsumegoProblem& problem,
    std::stop_token st) {
    co_return co_await async_solve_with_export(problem, st, nullptr);
}

boost::asio::awaitable<SolveWithExportResult> KataGoFramedSolver::async_solve_with_export(
    const TsumegoProblem& problem,
    std::stop_token st,
    ISolveProgressSink* sink) {
    const auto steady_start = std::chrono::steady_clock::now();
    auto elapsed_ms = [&]() -> uint32_t {
        if (options_.elapsed_ms_clock) {
            return options_.elapsed_ms_clock();
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - steady_start)
                            .count();
        return (ms <= 0) ? 0U : static_cast<uint32_t>(ms);
    };

    const std::string problem_id =
        options_.problem_id.empty() ? std::string("problem") : options_.problem_id;
    const std::string manifest_sha =
        options_.manifest_sha256.empty() ? std::string(64U, '0') : options_.manifest_sha256;
    std::string input_sha = std::string(64U, '0');
    if (auto sha_res = ComputeProblemInputSha256(problem); sha_res.has_value()) {
        input_sha = std::move(*sha_res);
    }

    const uint32_t budget_total = problem.budget.total_query_budget;
    std::optional<SolveStage> last_emitted_stage;
    bool completed_emitted = false;
    bool fallback_stage_entered = false;
    auto emit_stage = [&](SolveStage stage,
                          uint32_t queries_used,
                          std::optional<MoveOrPass> tentative_move = std::nullopt,
                          LifeStatus tentative_status = LifeStatus::kUnknown,
                          EvidenceLevel tentative_evidence = EvidenceLevel::kUnresolved) {
        if (stage == SolveStage::kCompleted) {
            if (completed_emitted) {
                return;
            }
            completed_emitted = true;
        } else {
            if (completed_emitted) {
                return;
            }
            if (last_emitted_stage.has_value() &&
                static_cast<int>(stage) < static_cast<int>(*last_emitted_stage)) {
                return;
            }
        }
        last_emitted_stage = stage;
        if (stage == SolveStage::kFallbackSweep) {
            fallback_stage_entered = true;
        }
        const uint32_t wall = elapsed_ms();
        if (sink == nullptr) {
            return;
        }
        const SolveProgressEvent ev{
            .stage = stage,
            .queries_used = queries_used,
            .total_query_budget = budget_total,
            .elapsed_ms = wall,
            .tentative_best_move = tentative_move,
            .tentative_status = tentative_status,
            .tentative_evidence = tentative_evidence,
        };
        sink->on_progress(ev);
    };

    auto finish_with_completed =
        [&](SolveReport report,
            uint32_t queries_used,
            std::optional<SolverTrajectoryExportContext> export_ctx_opt = std::nullopt)
        -> SolveWithExportResult {
        const std::optional<MoveOrPass> final_move =
            report.best_moves.empty()
                ? std::nullopt
                : std::optional<MoveOrPass>{report.best_moves[0].move};
        report.budget_stats.total_wall_ms =
            std::max(report.budget_stats.total_wall_ms, elapsed_ms());

        SolverTrajectoryExportContext built_ctx;
        if (export_ctx_opt.has_value()) {
            built_ctx = std::move(*export_ctx_opt);
        } else {
            built_ctx.input_sha256 = input_sha;
            built_ctx.manifest_sha256 = manifest_sha;
            built_ctx.entered_move_selection = false;
            const std::string fallback_reason =
                (report.error_detail.has_value() && !report.error_detail->reason.empty())
                    ? report.error_detail->reason
                    : std::string("early_termination");
            built_ctx.target_zone_reason = fallback_reason;
            built_ctx.target_chains_reason = fallback_reason;
            built_ctx.seki_check_reason = "seki_check_not_triggered";
        }
        built_ctx.report_total_wall_ms = report.budget_stats.total_wall_ms;
        built_ctx.report_stop_reason = report.stop_reason;
        built_ctx.report_best_status = report.best_status;
        if (const auto rep_digest = ComputeSolveReportDigest(report); rep_digest.has_value()) {
            built_ctx.bound_report_sha256 = *rep_digest;
        }

        auto ctx_ptr = std::make_shared<const SolverTrajectoryExportContext>(std::move(built_ctx));

        emit_stage(
            SolveStage::kCompleted,
            queries_used,
            final_move,
            report.best_status,
            report.evidence_level);
        return SolveWithExportResult{std::move(report), std::move(ctx_ptr)};
    };

    std::vector<StopReason> observed_reasons;
    auto push_reason = [&](StopReason r) {
        observed_reasons.push_back(r);
    };
    if (st.stop_requested()) {
        push_reason(StopReason::kCancelled);
    }

    auto make_early_failure_report =
        [&](StopReason primary_default,
            HistoryAssumption assumption,
            ErrorDetail detail,
            std::optional<FramingError> framing_err = std::nullopt,
            const ResolvedProblemContext* ctx_ptr = nullptr) -> SolveReport {
        push_reason(primary_default);
        const StopReason final_stop = ArbitrateStopReason(observed_reasons, primary_default);

        SolveReport rep;
        if (ctx_ptr != nullptr) {
            rep.resolved_polarity = ctx_ptr->target.resolved_polarity;
        }
        rep.best_status = LifeStatus::kUnknown;
        rep.evidence_level = EvidenceLevel::kUnresolved;
        rep.stop_reason = final_stop;
        rep.history_assumption = assumption;
        rep.framing_error = framing_err;
        rep.error_detail = std::move(detail);
        rep.budget_stats.total_wall_ms = elapsed_ms();

        TreeDistillerInput dist;
        dist.problem = &problem;
        dist.ctx = ctx_ptr;
        dist.resolved_polarity = rep.resolved_polarity;
        dist.best_status = rep.best_status;
        dist.evidence_level = rep.evidence_level;
        dist.stop_reason = rep.stop_reason;
        rep.solution_sgf = DistillSolutionSgf(dist);

        FlywheelRecordInput fw;
        fw.problem = &problem;
        fw.problem_id = problem_id;
        fw.input_sha256 = input_sha;
        fw.manifest_sha256 = manifest_sha;
        fw.resolved_polarity = rep.resolved_polarity;
        fw.stop_reason = rep.stop_reason;
        fw.history_assumption = rep.history_assumption;
        fw.framing_error = rep.framing_error;
        fw.entered_move_selection = false;
        rep.flywheel_record = BuildFlywheelTrajectoryRecord(fw);
        return rep;
    };

    SolverStagePerfStats* perf = options_.perf_stats_out;
    if (perf != nullptr) {
        *perf = SolverStagePerfStats{};
    }

    emit_stage(SolveStage::kProblemParsed, 0U);

    if (auto b_ok = ValidateQueryBudgetConfig(problem.budget); !b_ok) {
        co_return finish_with_completed(
            make_early_failure_report(
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                ErrorDetail{"budget", b_ok.error().message, std::nullopt, std::nullopt}),
            0U);
    }
    if (auto f_ok = ValidateFramingConfig(options_.framing_config); !f_ok) {
        co_return finish_with_completed(
            make_early_failure_report(
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                ErrorDetail{"framing_config", f_ok.error().message, std::nullopt, std::nullopt}),
            0U);
    }
    if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        if (problem.acceptable_statuses == 0U ||
            (problem.acceptable_statuses & ~kValidDefinedStatusMask) != 0U) {
            co_return finish_with_completed(
                make_early_failure_report(
                    StopReason::kInvalidProblemConfig,
                    HistoryAssumption::kFreshSetup,
                    ErrorDetail{
                        "acceptable_statuses",
                        "kFindSatisfyingMove requires valid non-empty acceptable_statuses mask.",
                        std::nullopt,
                        std::nullopt}),
                0U);
        }
    }

    emit_stage(SolveStage::kRootRuleCheck, 0U);

    auto root_check = [&]() {
        ScopedStagePerf sp(perf ? &perf->root_rule_check : nullptr);
        if (perf != nullptr) {
            ++perf->f1_analyze_calls;
        }
        return EvaluateRootProblem(problem);
    }();
    if (!root_check) {
        const TopologyError& err = root_check.error();
        co_return finish_with_completed(
            make_early_failure_report(err.stop_reason, err.history_assumption, err.detail),
            0U);
    }

    if (root_check->terminal_report.has_value()) {
        SolveReport rep = std::move(*root_check->terminal_report);
        rep.flywheel_record.problem_id = problem_id;
        rep.flywheel_record.input_sha256 = input_sha;
        rep.flywheel_record.manifest_sha256 = manifest_sha;
        rep.budget_stats.total_wall_ms = elapsed_ms();
        co_return finish_with_completed(std::move(rep), 0U);
    }

    const ResolvedProblemContext& fresh_ctx = root_check->context;
    const ProblemPolarity resolved_polarity = fresh_ctx.target.resolved_polarity;

    auto tracker_res = QueryBudgetTracker::create(problem.budget);
    if (!tracker_res) {
        co_return finish_with_completed(
            make_early_failure_report(
                StopReason::kInvalidProblemConfig,
                fresh_ctx.history.history_assumption,
                ErrorDetail{"budget", tracker_res.error().message, std::nullopt, std::nullopt},
                std::nullopt,
                &fresh_ctx),
            0U);
    }
    QueryBudgetTracker& tracker = *tracker_res;

    if (st.stop_requested()) {
        co_return finish_with_completed(
            make_early_failure_report(
                StopReason::kCancelled,
                fresh_ctx.history.history_assumption,
                ErrorDetail{"cancellation", "Cancelled before framing.", std::nullopt, std::nullopt},
                std::nullopt,
                &fresh_ctx),
            0U);
    }
    if (elapsed_ms() >= problem.budget.timeout_ms) {
        co_return finish_with_completed(
            make_early_failure_report(
                StopReason::kTimeout,
                fresh_ctx.history.history_assumption,
                ErrorDetail{"timeout", "Deadline reached before framing.", std::nullopt, std::nullopt},
                std::nullopt,
                &fresh_ctx),
            0U);
    }

    auto framed_res = [&]() {
        ScopedStagePerf sp(perf ? &perf->framing : nullptr);
        return FrameTsumegoProblem(problem, fresh_ctx, options_.framing_config);
    }();
    if (!framed_res) {
        const FramingFailure& ff = framed_res.error();
        SolveReport rep = BuildFramingUnsupportedReport(problem, fresh_ctx, ff);
        push_reason(StopReason::kFramingUnsupported);
        if (st.stop_requested()) {
            push_reason(StopReason::kCancelled);
        }
        rep.stop_reason = ArbitrateStopReason(observed_reasons, StopReason::kFramingUnsupported);
        rep.flywheel_record.problem_id = problem_id;
        rep.flywheel_record.input_sha256 = input_sha;
        rep.flywheel_record.manifest_sha256 = manifest_sha;
        rep.flywheel_record.stop_reason = rep.stop_reason;
        rep.solution_sgf = DistillSolutionSgf(TreeDistillerInput{
            .problem = &problem,
            .ctx = &fresh_ctx,
            .resolved_polarity = resolved_polarity,
            .best_status = rep.best_status,
            .evidence_level = rep.evidence_level,
            .stop_reason = rep.stop_reason,
        });
        rep.budget_stats.total_wall_ms = elapsed_ms();
        co_return finish_with_completed(std::move(rep), 0U);
    }
    const FramedProbeSet& framed = *framed_res;
    const BitMask361 artificial_mask = ExtractArtificialProbeMoves(framed);
    const std::size_t root_pre_moves_len =
        (problem.history_origin == HistoryOrigin::kGameHistory) ? problem.pre_moves.size() : 0U;
    std::vector<QueryDiagnosticRecord> all_query_diagnostics;
    std::vector<QueryExportMetadata> all_query_exports;
    ObservingEngineProxy engine_proxy(
        engine_client_,
        root_pre_moves_len,
        [&]() { emit_stage(SolveStage::kRefillAndFocus, tracker.used_total()); },
        options_.query_cancel_timing_provider);

    auto append_captured_diagnostic = [&](QueryDiagnosticRecord diag,
                                          ProbeVariant pv,
                                          std::span<const ColoredMove> fallback_path,
                                          uint32_t fallback_max_v) {
        diag.stage = NormalizeDiagnosticStage(std::move(diag.stage));
        diag.probe_id = ProbeVariantName(pv);

        QueryExportMetadata qm;
        qm.diagnostic = diag;
        if (const auto* cap = engine_proxy.find_captured(diag.query_id); cap != nullptr) {
            qm.history_path = cap->history_path;
            qm.max_visits_requested = cap->max_visits_requested;
            qm.queue_ms = cap->queue_ms;
            qm.queue_ms_reason = cap->queue_ms_reason;
            qm.cancel_dispatch_ms = cap->cancel_dispatch_ms;
            qm.stop_confirm_ms = cap->stop_confirm_ms;
        } else {
            qm.history_path.assign(fallback_path.begin(), fallback_path.end());
            qm.max_visits_requested = std::max(1U, fallback_max_v);
            qm.queue_ms_reason = "not_captured_by_proxy";
        }
        PopulateReferenceStateMetadata(framed, pv, qm);

        all_query_diagnostics.push_back(std::move(diag));
        all_query_exports.push_back(std::move(qm));
    };

    auto record_stage_perf_from_query = [&](const QueryDiagnosticRecord& diag,
                                            const std::string& budget_stage,
                                            const std::string& exec_stage,
                                            const std::optional<uint32_t>& queue_ms,
                                            const std::string& queue_ms_reason) {
        if (perf == nullptr) {
            return;
        }
        StagePerfCounters* target = &perf->tier1_probes;
        if (exec_stage == "stability_deepening") {
            target = &perf->stability_deepening;
        } else if (exec_stage == "tier2_verification") {
            target = &perf->tier2_verification;
        } else if (exec_stage == "classification_and_ko_sente") {
            target = &perf->classification_and_ko_sente;
        } else if (exec_stage == "fallback_sweep") {
            target = &perf->fallback_sweep;
        }
        ++target->queries;
        target->visits += diag.visits;
        if (queue_ms.has_value()) {
            target->queue_ms += *queue_ms;
        }
        perf->query_records.push_back(QueryPerfRecord{
            .query_id = diag.query_id,
            .budget_stage = budget_stage,
            .exec_stage = exec_stage,
            .probe_id = diag.probe_id,
            .visits = diag.visits,
            .elapsed_ms = diag.elapsed_ms,
            .queue_ms = queue_ms,
            .queue_ms_reason = queue_ms_reason.empty()
                                   ? (queue_ms.has_value()
                                          ? std::string("measured_submit_to_dispatch_ms")
                                          : std::string("not_reported_by_engine_client"))
                                   : queue_ms_reason,
        });
    };

    auto reconcile_missing_query_exports = [&]() {
        for (const std::string& qid : engine_proxy.captured_order()) {
            const bool already_present = std::any_of(
                all_query_diagnostics.begin(),
                all_query_diagnostics.end(),
                [&](const QueryDiagnosticRecord& d) { return d.query_id == qid; });
            if (already_present) {
                continue;
            }
            const auto* cap = engine_proxy.find_captured(qid);
            if (cap == nullptr) {
                continue;
            }
            QueryDiagnosticRecord diag_copy = cap->backup_diag;
            diag_copy.stage = NormalizeDiagnosticStage(std::move(diag_copy.stage));
            diag_copy.probe_id = ProbeVariantName(cap->probe_variant);
            const std::string b_stage = diag_copy.stage;
            const std::string e_stage = InferExecStageFromQueryId(b_stage, diag_copy.query_id);
            record_stage_perf_from_query(
                diag_copy,
                b_stage,
                e_stage,
                cap->queue_ms,
                cap->queue_ms_reason.value_or(
                    cap->queue_ms.has_value() ? std::string("measured_submit_to_dispatch_ms")
                                              : std::string("not_reported_by_engine_client")));
            append_captured_diagnostic(
                cap->backup_diag,
                cap->probe_variant,
                cap->history_path,
                cap->max_visits_requested);
        }
    };

    // Store candidate bundles in canonical index table (0..361).
    std::vector<std::optional<CandidateProbeBundle>> bundles_by_idx(QueryBudgetTracker::kCandidateSlots);
    std::vector<Tier2BranchRecord> all_tier2_branches;
    std::vector<std::optional<Tier2CandidateOutcome>> tier2_by_idx(QueryBudgetTracker::kCandidateSlots);
    Tier2TranspositionTable shared_tt;
    bool tier2_stage_emitted = false;

    struct StabilityDeepeningState {
        bool attempted = false;
        bool budget_exhausted = false;
        std::optional<ProbeSampleEvidence> deepened_strict;
        std::optional<ProbeSampleEvidence> deepened_lenient;
        std::vector<MoveEvalInfo> deepened_reply_infos;
        std::vector<MoveOrPass> required_root_replies;
    };
    std::vector<StabilityDeepeningState> stability_by_idx(QueryBudgetTracker::kCandidateSlots);

    // Heap-allocated per-candidate tables (I5/I8: keep async_solve frame small on 1 MiB stacks).
    std::vector<std::optional<RankerCandidateInput>> rank_inputs(QueryBudgetTracker::kCandidateSlots);
    std::vector<std::string> proof_sources(QueryBudgetTracker::kCandidateSlots);
    std::vector<uint32_t> strict_visits_arr(QueryBudgetTracker::kCandidateSlots, 0U);
    std::vector<uint32_t> lenient_visits_arr(QueryBudgetTracker::kCandidateSlots, 0U);
    std::vector<std::optional<uint32_t>> equal_visits_arr(QueryBudgetTracker::kCandidateSlots);
    std::vector<std::optional<CandidateEvidenceRecord>> cand_evidence_by_idx(
        QueryBudgetTracker::kCandidateSlots);

    auto format_move_str = [](MoveOrPass mv) -> std::string {
        if (mv.is_pass()) {
            return "pass";
        }
        const auto s = FormatSgfCoord(mv.to_coord());
        return s.has_value() ? *s : "invalid";
    };

    auto extract_first_reply_from_pv =
        [](std::span<const MoveOrPass> pv, MoveOrPass cand) noexcept -> std::optional<MoveOrPass> {
        if (pv.empty()) {
            return std::nullopt;
        }
        const std::size_t idx = (pv.front() == cand) ? 1U : 0U;
        if (idx >= pv.size() || !pv[idx].is_valid()) {
            return std::nullopt;
        }
        return pv[idx];
    };

    auto extract_child_info_first_reply =
        [](const MoveEvalInfo& info) noexcept -> std::optional<MoveOrPass> {
        if (info.move.is_valid()) {
            return info.move;
        }
        if (!info.pv.empty() && info.pv.front().is_valid()) {
            return info.pv.front();
        }
        return std::nullopt;
    };

    auto build_probe_adoption = [&](const ProbeSampleEvidence& ev,
                                    MoveOrPass cand) -> CandidateProbeAdoptionRecord {
        CandidateProbeAdoptionRecord rec;
        rec.query_id = ev.query_id;
        rec.visits = ev.visits;
        if (!ev.from_single_step_refill) {
            rec.visits_source = "root_move_info";
            rec.response_location = "move_infos[move=" + format_move_str(cand) + "]";
        } else if (ev.query_id.find("_stab_") != std::string::npos) {
            rec.visits_source = "stability_deepening";
            rec.response_location = "root_visits";
        } else if (ev.query_id.find("_fb_") != std::string::npos) {
            rec.visits_source = "fallback_single_step";
            rec.response_location = "root_visits";
        } else {
            rec.visits_source = "focus_refill_single_step";
            rec.response_location = "root_visits";
        }
        rec.effective_pv.reserve(ev.pv.size());
        for (const MoveOrPass pm : ev.pv) {
            rec.effective_pv.push_back(format_move_str(pm));
        }
        const std::optional<MoveOrPass> eff_rep = extract_first_reply_from_pv(ev.pv, cand);
        if (eff_rep.has_value()) {
            rec.effective_first_reply = format_move_str(*eff_rep);
            rec.effective_top_reply_is_artificial =
                (!eff_rep->is_pass() && eff_rep->is_valid() &&
                 artificial_mask.test(eff_rep->to_coord()));
        }
        const std::optional<MoveOrPass> raw_rep =
            ev.raw_first_reply_known ? ev.raw_first_reply : eff_rep;
        if (raw_rep.has_value() && raw_rep->is_valid()) {
            rec.raw_first_reply = format_move_str(*raw_rep);
            rec.top_reply_is_artificial =
                (!raw_rep->is_pass() && artificial_mask.test(raw_rep->to_coord()));
        }
        rec.secondary_artificial_ignored =
            (!rec.top_reply_is_artificial && ev.saw_secondary_artificial);
        if (rec.raw_first_reply.has_value()) {
            rec.first_reply_source = "raw_response";
            rec.pv_inherited = false;
            rec.inherited_from_query_id = std::nullopt;
            rec.inherited_from_response_location = std::nullopt;
        } else if (ev.pv_inherited && rec.effective_first_reply.has_value()) {
            rec.first_reply_source = "inherited_from_prior_probe";
            rec.pv_inherited = true;
            rec.inherited_from_query_id = ev.inherited_from_query_id;
            rec.inherited_from_response_location = ev.inherited_from_response_location;
        } else {
            rec.first_reply_source = "none";
            rec.pv_inherited = false;
            rec.inherited_from_query_id = std::nullopt;
            rec.inherited_from_response_location = std::nullopt;
        }
        return rec;
    };

    auto flush_candidate_evidence = [&]() {
        if (perf == nullptr) {
            return;
        }
        perf->candidate_evidence.clear();
        for (const auto& opt : cand_evidence_by_idx) {
            if (opt.has_value()) {
                perf->candidate_evidence.push_back(*opt);
            }
        }
    };
    std::vector<KoDiagnosticRecord> ko_diags_by_idx(QueryBudgetTracker::kCandidateSlots);
    std::vector<std::optional<std::string>> ko_ans_branch_ids(QueryBudgetTracker::kCandidateSlots);
    std::vector<std::optional<uint32_t>> ko_ans_points(QueryBudgetTracker::kCandidateSlots);
    std::vector<std::optional<std::string>> ko_ign_branch_ids(QueryBudgetTracker::kCandidateSlots);
    std::vector<std::optional<uint32_t>> ko_ign_points(QueryBudgetTracker::kCandidateSlots);
    std::vector<std::optional<std::string>> ko_reasons_by_idx(QueryBudgetTracker::kCandidateSlots);
    std::vector<std::optional<SekiCheckResult>> seki_res_by_idx(QueryBudgetTracker::kCandidateSlots);
    std::vector<std::string> seki_reason_by_idx(QueryBudgetTracker::kCandidateSlots);

    // I4: Post-selection internal failures preserve entered_move_selection=true, actual budget
    // consumption, all captured query diagnostics/exports, and an exact 3-way partition over U.
    auto make_post_selection_failure_result =
        [&](StopReason primary_default,
            ErrorDetail detail,
            std::optional<FramingError> framing_err = std::nullopt) -> SolveWithExportResult {
        reconcile_missing_query_exports();
        push_reason(primary_default);
        const StopReason final_stop = ArbitrateStopReason(observed_reasons, primary_default);

        const std::vector<MoveOrPass> legal_u = fresh_ctx.history.history.legal_moves();
        std::vector<MoveEvalSummary> unresolved_list;
        std::vector<UncheckedCandidateEntry> unchecked_list;
        std::vector<CandidateTraceSource> trace_sources;
        std::vector<MoveOrPass> unchecked_moves;

        const std::string fail_reason =
            "internal_failure:" + (detail.field.empty() ? std::string("solver") : detail.field);
        const auto existing_unchecked = tracker.unchecked_entries();
        auto find_unchecked_reason = [&](MoveOrPass mv) -> UncheckedReason {
            for (const UncheckedCandidateEntry& e : existing_unchecked) {
                if (e.move == mv) {
                    return (e.reason == UncheckedReason::kInitialUnchecked)
                               ? UncheckedReason::kNotSelectedInSearch
                               : e.reason;
                }
            }
            if (!mv.is_pass() && !framed.roi.roi_mask.test(mv.to_coord())) {
                return UncheckedReason::kOutsideRoi;
            }
            return UncheckedReason::kNotSelectedInSearch;
        };

        for (const MoveOrPass mv : legal_u) {
            const uint16_t idx = mv.index;
            const auto bucket = tracker.candidate_bucket(mv);
            const bool attempted =
                (bucket.has_value() && *bucket != CandidateBucket::kUnchecked) ||
                (bundles_by_idx[idx].has_value() && bundles_by_idx[idx]->attempted_by_engine) ||
                tier2_by_idx[idx].has_value() ||
                rank_inputs[idx].has_value();
            if (attempted && (mv.is_pass() || !artificial_mask.test(idx))) {
                MoveEvalSummary unres;
                unres.move = mv;
                unres.status = LifeStatus::kUnknown;
                unres.evidence_level = EvidenceLevel::kUnresolved;
                unres.satisfies_target = false;
                unres.solver_facing_label = "未决";
                unresolved_list.push_back(unres);

                RankedCandidateMetadata rmeta;
                rmeta.summary = unres;
                rmeta.missing_metric_reason = fail_reason;
                // R1-3: Preserve actual adopted/candidate visits (never 0 when samples exist,
                // never substitute root_visits 400).
                uint32_t fail_strict_v = strict_visits_arr[idx];
                uint32_t fail_lenient_v = lenient_visits_arr[idx];
                std::optional<uint32_t> fail_equal_v = equal_visits_arr[idx];
                if (fail_strict_v == 0U && fail_lenient_v == 0U && !fail_equal_v.has_value()) {
                    const StabilityDeepeningState& st_s = stability_by_idx[idx];
                    if (st_s.deepened_strict.has_value() && st_s.deepened_lenient.has_value()) {
                        fail_strict_v = st_s.deepened_strict->visits;
                        fail_lenient_v = st_s.deepened_lenient->visits;
                        if (bundles_by_idx[idx].has_value() &&
                            bundles_by_idx[idx]->equal_evidence.has_value()) {
                            fail_equal_v = bundles_by_idx[idx]->equal_evidence->visits;
                        }
                    } else if (bundles_by_idx[idx].has_value()) {
                        const CandidateProbeBundle& b = *bundles_by_idx[idx];
                        if (b.strict_evidence.has_value()) {
                            fail_strict_v = b.strict_evidence->visits;
                        }
                        if (b.lenient_evidence.has_value()) {
                            fail_lenient_v = b.lenient_evidence->visits;
                        }
                        if (b.equal_evidence.has_value()) {
                            fail_equal_v = b.equal_evidence->visits;
                        }
                    }
                }
                trace_sources.push_back(CandidateTraceSource{
                    .metadata = std::move(rmeta),
                    .proof_or_probe_source =
                        proof_sources[idx].empty() ? fail_reason : proof_sources[idx],
                    .visits_strict = fail_strict_v,
                    .visits_lenient = fail_lenient_v,
                    .visits_equal = fail_equal_v,
                });
                if (!cand_evidence_by_idx[idx].has_value()) {
                    CandidateEvidenceRecord crec;
                    crec.move = mv;
                    crec.evaluated = true;
                    const StabilityDeepeningState& st_s = stability_by_idx[idx];
                    const ProbeSampleEvidence* s_ptr = nullptr;
                    const ProbeSampleEvidence* l_ptr = nullptr;
                    const ProbeSampleEvidence* e_ptr = nullptr;
                    if (st_s.deepened_strict.has_value() && st_s.deepened_lenient.has_value()) {
                        s_ptr = &(*st_s.deepened_strict);
                        l_ptr = &(*st_s.deepened_lenient);
                        if (bundles_by_idx[idx].has_value() &&
                            bundles_by_idx[idx]->equal_evidence.has_value()) {
                            e_ptr = &(*bundles_by_idx[idx]->equal_evidence);
                        }
                    } else if (bundles_by_idx[idx].has_value()) {
                        const CandidateProbeBundle& b = *bundles_by_idx[idx];
                        if (b.strict_evidence.has_value()) s_ptr = &(*b.strict_evidence);
                        if (b.lenient_evidence.has_value()) l_ptr = &(*b.lenient_evidence);
                        if (b.equal_evidence.has_value()) e_ptr = &(*b.equal_evidence);
                    }
                    if (s_ptr != nullptr) {
                        crec.strict_probe = build_probe_adoption(*s_ptr, mv);
                    }
                    if (l_ptr != nullptr) {
                        crec.lenient_probe = build_probe_adoption(*l_ptr, mv);
                    }
                    if (e_ptr != nullptr) {
                        crec.equal_probe = build_probe_adoption(*e_ptr, mv);
                    }
                    const bool blocked_art =
                        (crec.strict_probe.has_value() &&
                         (crec.strict_probe->top_reply_is_artificial ||
                          crec.strict_probe->effective_top_reply_is_artificial)) ||
                        (crec.lenient_probe.has_value() &&
                         (crec.lenient_probe->top_reply_is_artificial ||
                          crec.lenient_probe->effective_top_reply_is_artificial)) ||
                        (crec.equal_probe.has_value() &&
                         (crec.equal_probe->top_reply_is_artificial ||
                          crec.equal_probe->effective_top_reply_is_artificial));
                    const bool sec_art =
                        !blocked_art &&
                        ((crec.strict_probe.has_value() && crec.strict_probe->secondary_artificial_ignored) ||
                         (crec.lenient_probe.has_value() && crec.lenient_probe->secondary_artificial_ignored) ||
                         (crec.equal_probe.has_value() && crec.equal_probe->secondary_artificial_ignored));
                    crec.artificial_dependency_disposition =
                        blocked_art ? "blocked_unresolved"
                                    : (sec_art ? "secondary_ignored_legal_top" : "none");
                    cand_evidence_by_idx[idx] = std::move(crec);
                }
            } else {
                unchecked_moves.push_back(mv);
                unchecked_list.push_back(UncheckedCandidateEntry{
                    .move = mv,
                    .reason = find_unchecked_reason(mv),
                });
            }
        }

        SolveReport rep;
        rep.resolved_polarity = resolved_polarity;
        rep.best_status = LifeStatus::kUnknown;
        rep.evidence_level = EvidenceLevel::kUnresolved;
        rep.goal_proving_move = std::nullopt;
        rep.status_goal_achieved = false;
        rep.tiebreak_optimization_completed = false;
        rep.all_candidates_evaluated = false;
        rep.root_optimality_confirmed = false;
        rep.stop_reason = final_stop;
        rep.history_assumption = fresh_ctx.history.history_assumption;
        rep.framing_error = framing_err;
        rep.error_detail = std::move(detail);
        rep.unresolved_moves = std::move(unresolved_list);
        rep.budget_stats = tracker.export_budget_stats(elapsed_ms());
        rep.budget_stats.unchecked_candidates = std::move(unchecked_moves);

        {
            ScopedStagePerf rk_fail_perf(perf ? &perf->ranking_and_distill : nullptr);
            rep.solution_sgf = DistillSolutionSgf(TreeDistillerInput{
                .problem = &problem,
                .ctx = &fresh_ctx,
                .resolved_polarity = resolved_polarity,
                .best_status = rep.best_status,
                .evidence_level = rep.evidence_level,
                .stop_reason = rep.stop_reason,
                .artificial_probe_moves = artificial_mask,
                .best_moves = rep.best_moves,
                .unresolved_moves = rep.unresolved_moves,
                .tier2_branches = all_tier2_branches,
            });

            FlywheelRecordInput fw;
            fw.problem = &problem;
            fw.problem_id = problem_id;
            fw.input_sha256 = input_sha;
            fw.manifest_sha256 = manifest_sha;
            fw.resolved_polarity = rep.resolved_polarity;
            fw.stop_reason = rep.stop_reason;
            fw.history_assumption = rep.history_assumption;
            fw.framing_error = rep.framing_error;
            fw.entered_move_selection = true;
            fw.root_candidates_enumerated = true;
            fw.legal_root_candidate_count = static_cast<uint32_t>(legal_u.size());
            fw.candidate_sources = std::move(trace_sources);
            fw.tier2_branches = all_tier2_branches;
            fw.query_diagnostics = all_query_diagnostics;
            rep.flywheel_record = BuildFlywheelTrajectoryRecord(fw);
        }

        SolverTrajectoryExportContext export_ctx;
        export_ctx.input_sha256 = input_sha;
        export_ctx.manifest_sha256 = manifest_sha;
        export_ctx.entered_move_selection = true;
        export_ctx.seki_check_reason = "seki_check_not_triggered_due_to_internal_failure";
        export_ctx.ko_reason = fail_reason;
        export_ctx.unchecked_entries = std::move(unchecked_list);
        export_ctx.query_exports = all_query_exports;

        if (perf != nullptr) {
            perf->tt_hits = shared_tt.hits();
            perf->tt_misses = shared_tt.misses();
            flush_candidate_evidence();
        }

        const uint32_t used_q = tracker.used_total();
        return finish_with_completed(std::move(rep), used_q, std::move(export_ctx));
    };

    if (auto enum_ok = tracker.enumerate_root_candidates(
            fresh_ctx.history.history, framed.roi.roi_mask, artificial_mask);
        !enum_ok) {
        co_return finish_with_completed(
            make_early_failure_report(
                StopReason::kInvalidProblemConfig,
                fresh_ctx.history.history_assumption,
                ErrorDetail{"root_candidates", enum_ok.error().message, std::nullopt, std::nullopt},
                std::nullopt,
                &fresh_ctx),
            0U);
    }
    if (auto bind_ok = tracker.bind_framing(framed); !bind_ok) {
        co_return make_post_selection_failure_result(
            StopReason::kFramingUnsupported,
            ErrorDetail{"bind_framing", bind_ok.error().message, std::nullopt, std::nullopt},
            FramingError::kFrameInvariantFailed);
    }

    emit_stage(SolveStage::kFramed, tracker.used_total());
    emit_stage(SolveStage::kRootProbesRunning, tracker.used_total());

    ProbeOrchestrationOptions t1_opts;
    t1_opts.solver_config = options_.solver_config;
    t1_opts.override_settings = options_.override_settings;
    t1_opts.elapsed_ms_clock = elapsed_ms;

    Expected<ProbeOrchestrationResult, BudgetTrackerError> t1_expected =
        tl::unexpected(BudgetTrackerError{});
    {
        ScopedStagePerf sp(perf ? &perf->tier1_probes : nullptr);
        engine_proxy.set_tier1_mode(true);
        t1_expected = co_await RunTier1ProbeOrchestration(
            problem, fresh_ctx, framed, tracker, engine_proxy, t1_opts, st);
        engine_proxy.set_tier1_mode(false);
    }
    if (!t1_expected) {
        co_return make_post_selection_failure_result(
            StopReason::kInvalidProblemConfig,
            ErrorDetail{"tier1", t1_expected.error().message, std::nullopt, std::nullopt});
    }
    ProbeOrchestrationResult& t1 = *t1_expected;

    for (const StopReason r : t1.observed_stop_reasons) {
        push_reason(r);
    }
    std::optional<ErrorDetail> primary_error_detail = t1.error_detail;
    bool engine_aborted = t1.engine_path_aborted;
    bool rules_overridden = t1.rules_overridden;

    all_query_diagnostics.reserve(t1.query_traces.size());
    all_query_exports.reserve(t1.query_traces.size());

    for (const ProbeQueryTrace& qt : t1.query_traces) {
        std::vector<ColoredMove> fb_path = qt.move_path;
        if (fb_path.empty() && problem.history_origin == HistoryOrigin::kGameHistory) {
            fb_path = problem.pre_moves;
        }
        if (qt.diagnostic.stage == "focus_and_refill" || qt.diagnostic.stage == "single_step_refill" ||
            qt.diagnostic.stage == "focus_refill") {
            if (qt.target_candidate.has_value() &&
                fb_path.size() <= root_pre_moves_len) {
                fb_path.push_back(ColoredMove{.color = problem.to_play, .move = *qt.target_candidate});
            }
        }
        const uint32_t fb_max_v =
            std::max({qt.requested_max_visits, options_.solver_config.default_max_visits, 1U});
        append_captured_diagnostic(qt.diagnostic, qt.probe_variant, fb_path, fb_max_v);
        if (perf != nullptr) {
            const auto* cap = engine_proxy.find_captured(qt.diagnostic.query_id);
            const std::string norm_b = NormalizeDiagnosticStage(qt.diagnostic.stage);
            record_stage_perf_from_query(
                all_query_diagnostics.back(),
                norm_b,
                "tier1_probes",
                cap ? cap->queue_ms : std::nullopt,
                cap ? cap->queue_ms_reason.value_or(
                          cap->queue_ms.has_value()
                              ? std::string("measured_submit_to_dispatch_ms")
                              : std::string("not_reported_by_engine_client"))
                    : std::string("not_captured_by_proxy"));
        }
    }

    for (const CandidateProbeBundle& b : t1.candidates) {
        if (b.move.is_valid() && (b.move.is_pass() || !artificial_mask.test(b.move.index))) {
            bundles_by_idx[b.move.index] = b;
        }
    }

    // Check legal OR-node short-circuit after Tier-1 (e.g., 1-ply kRuleProven candidate).
    const auto post_t1_eval = tracker.evaluated_candidates();
    const bool t1_unique_proven =
        (tracker.legal_root_moves().size() == 1U && post_t1_eval.size() == 1U &&
         post_t1_eval[0].evidence_level == EvidenceLevel::kRuleProven &&
         RankerStatusRank(
             post_t1_eval[0].status, resolved_polarity, problem.preference_order) == 5U);
    const RootShortCircuitDecision t1_sc = EvaluateRootShortCircuit(
        problem,
        resolved_polarity,
        post_t1_eval,
        /*tiebreak_optimization_completed=*/t1_unique_proven);
    std::optional<MoveOrPass> short_circuit_winner;
    if (t1_sc.can_short_circuit && t1_sc.goal_proving_move.has_value()) {
        short_circuit_winner = t1_sc.goal_proving_move;
        push_reason(StopReason::kRuleTerminated);
    }

    uint32_t aux_seq = 0U;

    struct AuxQueryOutput {
        bool ok = false;
        bool aborted = false;
        KataGoResult result;
        KataGoQuery query;
        uint64_t reservation_id = 0U;
    };

    auto dispatch_auxiliary_query = [&](QueryBudgetStage stage,
                                          std::string stage_label,
                                          ProbeVariant pv,
                                          std::string tag,
                                          MoveOrPass root_mv,
                                          std::span<const ColoredMove> extra_branch_moves,
                                          std::span<const ColoredMove> framed_suffix_moves,
                                          uint32_t max_visits)
        -> boost::asio::awaitable<AuxQueryOutput> {
        AuxQueryOutput out;
        if (short_circuit_winner) co_return out;
        if (engine_aborted || st.stop_requested()) {
            if (st.stop_requested()) {
                push_reason(StopReason::kCancelled);
            }
            co_return out;
        }
        const uint32_t t0 = elapsed_ms();
        if (t0 >= problem.budget.timeout_ms) {
            push_reason(StopReason::kTimeout);
            co_return out;
        }
        auto res = tracker.try_reserve(stage, t0);
        if (!res) {
            if (res.error().code == BudgetTrackerErrorCode::kTotalQuotaExhausted ||
                res.error().code == BudgetTrackerErrorCode::kStageQuotaExhausted) {
                push_reason(StopReason::kBudgetExhausted);
            } else if (res.error().code == BudgetTrackerErrorCode::kTimeoutExceeded) {
                push_reason(StopReason::kTimeout);
            }
            co_return out;
        }

        const std::string qid_base =
            "g" + std::to_string(tracker.framing_generation()) + "_" + tag + "_" +
            ProbeVariantName(pv) + "_m" + std::to_string(root_mv.index) + "_r" +
            std::to_string(res->id) + "_" + std::to_string(++aux_seq);
        const FramedProbe& fp = framed.probe(pv);
        const uint32_t eff_max_v = std::max(max_visits, 1U);
        std::vector<ColoredMove> expected_wire_moves;
        if (problem.history_origin == HistoryOrigin::kGameHistory) {
            expected_wire_moves = fp.pre_moves;
        }
        expected_wire_moves.insert(
            expected_wire_moves.end(), extra_branch_moves.begin(), extra_branch_moves.end());
        expected_wire_moves.insert(
            expected_wire_moves.end(), framed_suffix_moves.begin(), framed_suffix_moves.end());
        const std::string qid =
            qid_base + FormatQueryBindingSuffix(eff_max_v, expected_wire_moves);

        Expected<KataGoQuery, EngineError> q_built = tl::unexpected(EngineError{});
        if (framed_suffix_moves.empty()) {
            q_built = BuildTier2ProbeKataGoQuery(
                problem,
                fresh_ctx,
                fp,
                qid,
                eff_max_v,
                options_.override_settings,
                extra_branch_moves);
        } else {
            q_built = BuildProbeKataGoQuery(
                problem,
                fresh_ctx,
                fp,
                qid,
                eff_max_v,
                options_.override_settings,
                std::nullopt);
            if (q_built.has_value()) {
                SurvivalTracker unframed_sim = fresh_ctx.survival_tracker;
                for (const ColoredMove& cm : extra_branch_moves) {
                    if (cm.color != unframed_sim.to_play() ||
                        (!cm.move.is_pass() &&
                         (!cm.move.is_valid() || artificial_mask.test(cm.move.index)))) {
                        q_built = tl::unexpected(EngineError{
                            .code = EngineErrorCode::kProtocolError,
                            .message = "Invalid pre-suffix unframed PV move.",
                            .query_id = qid,
                        });
                        break;
                    }
                    if (!unframed_sim.play(cm.move).has_value()) {
                        q_built = tl::unexpected(EngineError{
                            .code = EngineErrorCode::kProtocolError,
                            .message = "Illegal pre-suffix unframed PV move.",
                            .query_id = qid,
                        });
                        break;
                    }
                    q_built->moves.push_back(cm);
                }
                if (q_built.has_value()) {
                    for (const ColoredMove& fm : framed_suffix_moves) {
                        const BitMask361& allowed =
                            (fm.color == Color::kBlack) ? fp.allow_moves.black_coords
                                                        : fp.allow_moves.white_coords;
                        const bool allow_pass_color =
                            (fm.color == Color::kBlack) ? fp.allow_moves.allow_pass_black
                                                        : fp.allow_moves.allow_pass_white;
                        const bool allowed_move =
                            fm.move.is_pass() ? allow_pass_color
                                              : (fm.move.is_valid() && allowed.test(fm.move.index));
                        if (!allowed_move) {
                            q_built = tl::unexpected(EngineError{
                                .code = EngineErrorCode::kProtocolError,
                                .message = "Framed suffix move is missing from probe allow_moves.",
                                .query_id = qid,
                            });
                            break;
                        }
                        q_built->moves.push_back(fm);
                    }
                    if (q_built.has_value()) {
                        auto framed_hist_res = BoardHistory::from_setup(
                            q_built->initial_framed_board, q_built->initial_player);
                        if (!framed_hist_res) {
                            q_built = tl::unexpected(EngineError{
                                .code = EngineErrorCode::kProtocolError,
                                .message = "Failed to initialize framed history for suffix query.",
                                .query_id = qid,
                            });
                        } else {
                            BoardHistory& framed_hist = *framed_hist_res;
                            for (const ColoredMove& gm : q_built->moves) {
                                if (gm.color != framed_hist.to_play() ||
                                    !framed_hist.play(gm.move).has_value()) {
                                    q_built = tl::unexpected(EngineError{
                                        .code = EngineErrorCode::kProtocolError,
                                        .message = "Framed replay failed for auxiliary suffix query.",
                                        .query_id = qid,
                                    });
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }

        if (!q_built) {
            (void)tracker.release_undispatched(res->id);
            co_return out;
        }
        if (st.stop_requested()) {
            (void)tracker.release_undispatched(res->id);
            push_reason(StopReason::kCancelled);
            co_return out;
        }
        if (elapsed_ms() >= problem.budget.timeout_ms) {
            (void)tracker.release_undispatched(res->id);
            push_reason(StopReason::kTimeout);
            co_return out;
        }
        if (auto d_ok = tracker.mark_dispatched(res->id); !d_ok) {
            co_return out;
        }

        out.reservation_id = res->id;
        out.query = *q_built;

        struct DeadlineState {
            boost::asio::steady_timer timer;
            std::stop_source stop_src;
            std::mutex mu;
            bool exited = false;
            explicit DeadlineState(boost::asio::any_io_executor ex) : timer(ex) {}
        };
        auto dl = std::make_shared<DeadlineState>(co_await boost::asio::this_coro::executor);
        std::stop_callback st_bridge(st, [dl]() noexcept {
            dl->stop_src.request_stop();
        });
        struct TimerGuard {
            std::shared_ptr<DeadlineState> state;
            ~TimerGuard() noexcept {
                std::lock_guard<std::mutex> lock(state->mu);
                state->exited = true;
                try {
                    (void)state->timer.cancel();
                } catch (...) {
                }
            }
        } guard{dl};

        const uint32_t start_ms = elapsed_ms();
        if (start_ms < problem.budget.timeout_ms) {
            const uint32_t remaining = problem.budget.timeout_ms - start_ms;
            dl->timer.expires_after(std::chrono::milliseconds(std::max<uint32_t>(1U, remaining)));
            dl->timer.async_wait([dl](const boost::system::error_code& ec) noexcept {
                if (!ec) {
                    std::lock_guard<std::mutex> lock(dl->mu);
                    if (!dl->exited) {
                        dl->stop_src.request_stop();
                    }
                }
            });
        } else {
            dl->stop_src.request_stop();
        }

        const auto wall_enter = std::chrono::steady_clock::now();
        (void)wall_enter;
        auto analyzed = co_await engine_client_.async_analyze(
            *q_built, dl->stop_src.get_token());
        const uint32_t end_ms = elapsed_ms();
        const bool timed_out = (end_ms >= problem.budget.timeout_ms);

        QueryDiagnosticRecord diag;
        diag.query_id = qid;
        diag.stage = stage_label;
        diag.probe_id = ProbeVariantName(pv);
        diag.calibrated_komi = fp.komi.clamped_komi;
        diag.elapsed_ms = (end_ms >= start_ms) ? (end_ms - start_ms) : 0U;

        auto push_meta = [&](std::optional<double> c_ms,
                             std::optional<double> s_ms,
                             std::optional<uint32_t> q_ms,
                             std::optional<std::string> q_ms_reason) {
            const std::string qm_reason_copy =
                q_ms_reason.value_or(
                    q_ms.has_value() ? std::string("measured_submit_to_dispatch_ms")
                                     : std::string("not_reported_by_engine_client"));
            QueryExportMetadata qm;
            qm.diagnostic = diag;
            qm.history_path = q_built->moves;
            qm.max_visits_requested = q_built->max_visits;
            qm.queue_ms = q_ms;
            qm.queue_ms_reason = std::move(q_ms_reason);
            qm.cancel_dispatch_ms = c_ms;
            qm.stop_confirm_ms = s_ms;
            PopulateReferenceStateMetadata(framed, pv, qm);
            all_query_diagnostics.push_back(diag);
            all_query_exports.push_back(std::move(qm));
            record_stage_perf_from_query(
                diag,
                stage_label,
                ExecStageFromAuxTag(tag, stage_label),
                q_ms,
                qm_reason_copy);
        };

        if (!analyzed) {
            const EngineError& err = analyzed.error();
            diag.rules_overridden = (err.code == EngineErrorCode::kRulesOverridden);
            diag.completion_reason = CompletionReasonFromEngineError(err);
            push_meta(
                std::nullopt,
                std::nullopt,
                err.queue_ms,
                err.queue_ms.has_value() ? std::string("measured_submit_to_dispatch_ms")
                                         : std::string("not_reported_by_engine_client"));

            (void)tracker.mark_cancelled(res->id);
            engine_aborted = true;
            if (err.code == EngineErrorCode::kRulesOverridden) {
                rules_overridden = true;
            }
            if (!primary_error_detail.has_value() || err.code == EngineErrorCode::kRulesOverridden) {
                primary_error_detail = MakeEngineErrorDetail(err);
            }
            push_reason(StopReason::kEngineError);
            tracker.void_engine_estimates_on_engine_error();
            out.aborted = true;
            co_return out;
        }

        const KataGoResult& kr = *analyzed;
        diag.visits = kr.root_visits;
        if (kr.was_cancelled) {
            diag.completion_reason = st.stop_requested() ? "cancelled" : "timeout";
            std::optional<double> c_ms;
            std::optional<double> s_ms;
            if (const auto resolved = ResolveCancelTimings(
                    qid, kr.cancel_timing, options_.query_cancel_timing_provider);
                resolved.has_value()) {
                c_ms = resolved->cancel_dispatch_ms;
                s_ms = resolved->stop_confirm_ms;
            }
            push_meta(
                c_ms,
                s_ms,
                kr.queue_ms,
                kr.queue_ms.has_value() ? std::string("measured_submit_to_dispatch_ms")
                                        : std::string("not_reported_by_engine_client"));
            (void)tracker.mark_cancelled(res->id);
            push_reason(st.stop_requested() ? StopReason::kCancelled : StopReason::kTimeout);
            co_return out;
        }
        if (timed_out) {
            diag.completion_reason = "timeout";
            push_meta(
                std::nullopt,
                std::nullopt,
                kr.queue_ms,
                kr.queue_ms.has_value() ? std::string("measured_submit_to_dispatch_ms")
                                        : std::string("not_reported_by_engine_client"));
            (void)tracker.mark_completed(res->id);
            push_reason(StopReason::kTimeout);
            co_return out;
        }
        diag.completion_reason = kr.no_results ? "no_results" : "converged";
        push_meta(
            std::nullopt,
            std::nullopt,
            kr.queue_ms,
            kr.queue_ms.has_value() ? std::string("measured_submit_to_dispatch_ms")
                                    : std::string("not_reported_by_engine_client"));
        (void)tracker.mark_completed(res->id);
        if (kr.no_results) {
            co_return out;
        }

        out.ok = true;
        out.result = kr;
        co_return out;
    };

    auto maybe_run_stability_deepening = [&](MoveOrPass mv) -> boost::asio::awaitable<void> {
        if (!mv.is_valid() || (!mv.is_pass() && artificial_mask.test(mv.index))) {
            co_return;
        }
        const auto& b_opt = bundles_by_idx[mv.index];
        if (!b_opt.has_value() || b_opt->gate_status != CandidateGateStatus::kPassedEngineGate ||
            !b_opt->strict_evidence.has_value() || !b_opt->lenient_evidence.has_value()) {
            co_return;
        }
        StabilityDeepeningState& st_state = stability_by_idx[mv.index];
        if (st_state.attempted || engine_aborted || st.stop_requested()) {
            co_return;
        }

        StatusClassificationInput pre_in;
        pre_in.problem = &problem;
        pre_in.ctx = &fresh_ctx;
        pre_in.framed = &framed;
        pre_in.resolved_polarity = resolved_polarity;
        pre_in.config = options_.solver_config;
        pre_in.budget_config = problem.budget;
        pre_in.candidate_move = mv;
        pre_in.strict_evidence = *b_opt->strict_evidence;
        pre_in.lenient_evidence = *b_opt->lenient_evidence;
        pre_in.equal_evidence = b_opt->equal_evidence;
        pre_in.tier2_settled = false;
        pre_in.critical_replies_verified = false;
        pre_in.tier2_stop_reason = Tier2BranchStopReason::kSettled;
        pre_in.pv = b_opt->strict_evidence->pv;
        const StatusClassificationResult pre_res = ClassifyCandidateStatus(pre_in);
        if (!pre_res.stability_deepening_required) {
            co_return;
        }

        st_state.attempted = true;
        if (elapsed_ms() >= problem.budget.timeout_ms) {
            st_state.budget_exhausted = true;
            push_reason(StopReason::kTimeout);
            co_return;
        }
        if (tracker.remaining_total() < 2U || tracker.stage_remaining(QueryBudgetStage::kTier2) < 2U) {
            st_state.budget_exhausted = true;
            push_reason(StopReason::kBudgetExhausted);
            co_return;
        }

        if (!fallback_stage_entered && !tier2_stage_emitted) {
            tier2_stage_emitted = true;
            emit_stage(SolveStage::kTier2Verifying, tracker.used_total());
        }
        const uint32_t deep_visits = options_.solver_config.default_max_visits;
        ScopedStagePerf stab_perf(perf ? &perf->stability_deepening : nullptr);
        const std::array<ColoredMove, 1> root_line{
            ColoredMove{.color = fresh_ctx.survival_tracker.to_play(), .move = mv},
        };
        const AuxQueryOutput ds_out = co_await dispatch_auxiliary_query(
            QueryBudgetStage::kTier2,
            "tier2",
            ProbeVariant::kStrict,
            "stab",
            mv,
            root_line,
            {},
            deep_visits);
        AuxQueryOutput dl_out;
        if (ds_out.ok) {
            dl_out = co_await dispatch_auxiliary_query(
                QueryBudgetStage::kTier2,
                "tier2",
                ProbeVariant::kLenient,
                "stab",
                mv,
                root_line,
                {},
                deep_visits);
        }
        if (ds_out.ok && dl_out.ok) {
            SurvivalTracker after_mv_tracker = fresh_ctx.survival_tracker;
            const bool after_mv_ok = after_mv_tracker.play(mv).has_value();
            auto is_eligible_deep_reply = [&](MoveOrPass rmv) noexcept -> bool {
                if (!after_mv_ok || !rmv.is_valid() || !after_mv_tracker.is_legal(rmv)) {
                    return false;
                }
                if (rmv.is_pass()) {
                    return true;
                }
                return !artificial_mask.test(rmv.index) && framed.roi.roi_mask.test(rmv.index);
            };

            auto push_unique_reply = [&](std::vector<MoveOrPass>& dst, MoveOrPass rmv) {
                if (!is_eligible_deep_reply(rmv)) {
                    return;
                }
                if (std::find(dst.begin(), dst.end(), rmv) == dst.end()) {
                    dst.push_back(rmv);
                }
            };
            if (b_opt->strict_evidence->pv.size() >= 2U &&
                b_opt->strict_evidence->pv[0] == mv) {
                push_unique_reply(st_state.required_root_replies, b_opt->strict_evidence->pv[1]);
            }
            if (b_opt->lenient_evidence->pv.size() >= 2U &&
                b_opt->lenient_evidence->pv[0] == mv) {
                push_unique_reply(st_state.required_root_replies, b_opt->lenient_evidence->pv[1]);
            }

            auto collect_deep_infos = [&](const std::vector<MoveEvalInfo>& infos) {
                for (const MoveEvalInfo& info : infos) {
                    if (info.visits < options_.tier2_min_reply_visits ||
                        !is_eligible_deep_reply(info.move)) {
                        continue;
                    }
                    push_unique_reply(st_state.required_root_replies, info.move);
                    auto it = std::find_if(
                        st_state.deepened_reply_infos.begin(),
                        st_state.deepened_reply_infos.end(),
                        [&](const MoveEvalInfo& existing) { return existing.move == info.move; });
                    if (it == st_state.deepened_reply_infos.end()) {
                        st_state.deepened_reply_infos.push_back(info);
                    } else {
                        it->visits = std::max(it->visits, info.visits);
                        it->policy_prior = std::max(it->policy_prior, info.policy_prior);
                        if (it->pv.empty() && !info.pv.empty()) {
                            it->pv = info.pv;
                        }
                    }
                }
            };
            collect_deep_infos(ds_out.result.move_infos);
            collect_deep_infos(dl_out.result.move_infos);

            auto make_deep_sample = [&](ProbeVariant pv,
                                        const AuxQueryOutput& qout,
                                        const ProbeSampleEvidence& orig_ev) {
                ProbeSampleEvidence ev;
                ev.probe = pv;
                ev.from_single_step_refill = true;
                ev.raw_first_reply_known = true;
                ev.pv_inherited = false;
                ev.inherited_from_query_id = std::nullopt;
                ev.inherited_from_response_location = std::nullopt;
                ev.saw_secondary_artificial = false;
                ev.visits = qout.result.root_visits;
                ev.requested_max_visits = qout.query.max_visits;
                ev.winrate_defender = qout.result.root_winrate_defender;
                ev.score_lead_defender = qout.result.root_score_lead_defender;
                ev.ownership_defender = qout.result.root_ownership_defender;
                if (ev.ownership_defender.has_value()) {
                    const auto eval_own =
                        EvaluateTargetOwnership(fresh_ctx, mv, *ev.ownership_defender);
                    ev.target_ownership_mean = eval_own.mean;
                    ev.witness_mask_source = eval_own.source;
                }

                // R1-1 (P0-1 / K3): Pick the highest-priority raw reply across ALL move_infos
                // WITHOUT filtering artificial/external/illegal points, so downstream Tier-2 /
                // StatusClassifier cannot drop an artificial ko-threat dependency and revert to
                // a stale clean root PV.
                const MoveEvalInfo* best_raw_info = nullptr;
                for (const MoveEvalInfo& info : qout.result.move_infos) {
                    if (info.visits < options_.tier2_min_reply_visits) {
                        continue;
                    }
                    if (best_raw_info == nullptr || info.visits > best_raw_info->visits ||
                        (info.visits == best_raw_info->visits &&
                         (info.policy_prior > best_raw_info->policy_prior ||
                          (info.policy_prior == best_raw_info->policy_prior &&
                           info.move.index < best_raw_info->move.index)))) {
                        best_raw_info = &info;
                    }
                }
                if (best_raw_info == nullptr) {
                    for (const MoveEvalInfo& info : qout.result.move_infos) {
                        if (info.visits == 0U) {
                            continue;
                        }
                        if (best_raw_info == nullptr || info.visits > best_raw_info->visits ||
                            (info.visits == best_raw_info->visits &&
                             (info.policy_prior > best_raw_info->policy_prior ||
                              (info.policy_prior == best_raw_info->policy_prior &&
                               info.move.index < best_raw_info->move.index)))) {
                            best_raw_info = &info;
                        }
                    }
                }
                if (best_raw_info != nullptr) {
                    ev.raw_first_reply = extract_child_info_first_reply(*best_raw_info);
                    const bool top_is_art =
                        ev.raw_first_reply.has_value() && !ev.raw_first_reply->is_pass() &&
                        artificial_mask.test(ev.raw_first_reply->to_coord());
                    if (!top_is_art) {
                        for (const MoveEvalInfo& info : qout.result.move_infos) {
                            if (&info == best_raw_info || info.visits == 0U) {
                                continue;
                            }
                            const auto rep = extract_child_info_first_reply(info);
                            if (rep.has_value() && !rep->is_pass() &&
                                artificial_mask.test(rep->to_coord())) {
                                ev.saw_secondary_artificial = true;
                                break;
                            }
                        }
                    }
                    ev.pv = {mv};
                    std::vector<MoveOrPass> tail = best_raw_info->pv;
                    if (tail.empty() || tail.front() != best_raw_info->move) {
                        if (best_raw_info->move.is_valid()) {
                            tail.insert(tail.begin(), best_raw_info->move);
                        }
                    }
                    ev.pv.insert(ev.pv.end(), tail.begin(), tail.end());
                } else {
                    ev.raw_first_reply = std::nullopt;
                    if (!orig_ev.pv.empty() && orig_ev.pv.front() == mv) {
                        ev.pv = orig_ev.pv;
                        if (extract_first_reply_from_pv(ev.pv, mv).has_value()) {
                            ev.pv_inherited = true;
                            ev.inherited_from_query_id =
                                (orig_ev.pv_inherited && orig_ev.inherited_from_query_id.has_value())
                                    ? orig_ev.inherited_from_query_id
                                    : std::optional<std::string>(orig_ev.query_id);
                            ev.inherited_from_response_location =
                                (orig_ev.pv_inherited &&
                                 orig_ev.inherited_from_response_location.has_value())
                                    ? orig_ev.inherited_from_response_location
                                    : std::optional<std::string>(
                                          orig_ev.from_single_step_refill
                                              ? std::string("root_visits")
                                              : ("move_infos[move=" + format_move_str(mv) + "]"));
                        }
                    } else {
                        ev.pv = {mv};
                    }
                }
                ev.reservation_id = qout.reservation_id;
                ev.query_id = qout.query.query_id;
                return ev;
            };
            st_state.deepened_strict = make_deep_sample(
                ProbeVariant::kStrict, ds_out, *b_opt->strict_evidence);
            st_state.deepened_lenient = make_deep_sample(
                ProbeVariant::kLenient, dl_out, *b_opt->lenient_evidence);
        } else {
            st_state.budget_exhausted =
                (tracker.remaining_total() == 0U ||
                 tracker.stage_remaining(QueryBudgetStage::kTier2) == 0U);
        }
    };

    auto run_tier2_for_candidates = [&](std::vector<MoveOrPass> cand_moves)
        -> boost::asio::awaitable<Expected<void, ErrorDetail>> {
        std::vector<Tier2CandidateInput> t2_inputs;
        t2_inputs.reserve(cand_moves.size());
        for (const MoveOrPass mv : cand_moves) {
            if (!mv.is_valid() || (!mv.is_pass() && artificial_mask.test(mv.index))) {
                continue;
            }
            const auto& b_opt = bundles_by_idx[mv.index];
            if (!b_opt.has_value()) {
                continue;
            }
            Tier2CandidateInput ci;
            ci.root_candidate = mv;
            ci.needs_verification = true;
            const StabilityDeepeningState& st_state = stability_by_idx[mv.index];
            if (st_state.deepened_strict.has_value() && st_state.deepened_lenient.has_value()) {
                ci.strict_evidence = st_state.deepened_strict;
                ci.lenient_evidence = st_state.deepened_lenient;
                ci.extra_root_reply_infos = st_state.deepened_reply_infos;
                ci.extra_required_replies = st_state.required_root_replies;
            } else {
                ci.strict_evidence = b_opt->strict_evidence;
                ci.lenient_evidence = b_opt->lenient_evidence;
            }
            ci.equal_evidence = b_opt->equal_evidence;
            t2_inputs.push_back(std::move(ci));
        }
        if (t2_inputs.empty()) {
            co_return Expected<void, ErrorDetail>{};
        }

        if (!fallback_stage_entered && !tier2_stage_emitted) {
            tier2_stage_emitted = true;
            emit_stage(SolveStage::kTier2Verifying, tracker.used_total());
        }

        Tier2VerificationOptions t2_opts;
        t2_opts.solver_config = options_.solver_config;
        t2_opts.override_settings = options_.override_settings;
        t2_opts.check_root_unframed_rule_proof = false;
        t2_opts.max_replies_per_ply = options_.tier2_max_replies_per_ply;
        t2_opts.max_concurrent_or_candidates = options_.tier2_max_concurrent_or_candidates;
        t2_opts.max_concurrent_and_replies = options_.tier2_max_concurrent_and_replies;
        t2_opts.min_reply_visits = options_.tier2_min_reply_visits;
        t2_opts.elapsed_ms_clock = elapsed_ms;

        if (perf != nullptr) {
            ++perf->f1_analyze_calls;
        }
        Expected<Tier2VerificationResult, BudgetTrackerError> t2_expected =
            tl::unexpected(BudgetTrackerError{});
        {
            ScopedStagePerf t2_perf(perf ? &perf->tier2_verification : nullptr);
            t2_expected = co_await RunTier2SubtreeVerification(
                problem,
                fresh_ctx,
                framed,
                tracker,
                engine_proxy,
                t2_inputs,
                t2_opts,
                st,
                &shared_tt);
        }
        if (options_.inject_post_selection_fault == PostSelectionFaultInjection::kTier2Error) {
            co_return tl::unexpected(
                ErrorDetail{"tier2", "injected post-selection tier2 internal failure", std::nullopt, std::nullopt});
        }
        if (!t2_expected) {
            co_return tl::unexpected(
                ErrorDetail{"tier2", t2_expected.error().message, std::nullopt, std::nullopt});
        }
        Tier2VerificationResult& t2 = *t2_expected;
        if (perf != nullptr) {
            perf->tt_hits += t2.tt_hits;
            perf->tt_misses += t2.tt_misses;
        }
        for (const StopReason r : t2.observed_stop_reasons) {
            push_reason(r);
        }
        if (t2.engine_path_aborted) {
            engine_aborted = true;
        }
        if (t2.rules_overridden) {
            rules_overridden = true;
        }
        if (!primary_error_detail.has_value() || t2.rules_overridden) {
            if (t2.error_detail.has_value()) {
                primary_error_detail = t2.error_detail;
            }
        }
        all_tier2_branches.insert(
            all_tier2_branches.end(),
            t2.tier2_branches.begin(),
            t2.tier2_branches.end());
        for (const QueryDiagnosticRecord& qd : t2.query_diagnostics) {
            const ProbeVariant pv = InferProbeVariantFromQueryId(qd.probe_id, qd.query_id);
            std::vector<ColoredMove> fb_path = problem.pre_moves;
            append_captured_diagnostic(
                qd,
                pv,
                fb_path,
                std::max({problem.budget.min_candidate_visits, options_.solver_config.default_max_visits, 1U}));
            if (perf != nullptr) {
                const auto* cap = engine_proxy.find_captured(qd.query_id);
                record_stage_perf_from_query(
                    all_query_diagnostics.back(),
                    "tier2",
                    "tier2_verification",
                    cap ? cap->queue_ms : std::nullopt,
                    cap ? cap->queue_ms_reason.value_or(
                              cap->queue_ms.has_value()
                                  ? std::string("measured_submit_to_dispatch_ms")
                                  : std::string("not_reported_by_engine_client"))
                        : std::string("not_captured_by_proxy"));
            }
        }
        if (t2.short_circuit_triggered && t2.goal_proving_move.has_value()) {
            short_circuit_winner = t2.goal_proving_move;
            push_reason(StopReason::kRuleTerminated);
        }
        for (const Tier2CandidateOutcome& co_out : t2.candidates) {
            if (co_out.root_candidate.is_valid() &&
                (co_out.root_candidate.is_pass() ||
                 !artificial_mask.test(co_out.root_candidate.index))) {
                tier2_by_idx[co_out.root_candidate.index] = co_out;
            }
        }
        co_return Expected<void, ErrorDetail>{};
    };

    // Always enter Tier-2 when enabled and gate-passed candidates exist (even if Tier-2 budget is 0
    // or depth is 0) so unverified branches remain conservatively constrained and never bypass into alive.
    // Run F5 stability deepening BEFORE Tier-2 subtree expansion so converged deepened samples feed into Tier-2.
    if (!short_circuit_winner.has_value() && options_.run_tier2_verification &&
        !engine_aborted && !st.stop_requested() && !t1.gate_passed_candidates.empty()) {
        for (const MoveOrPass mv : t1.gate_passed_candidates) {
            if (engine_aborted || st.stop_requested()) {
                break;
            }
            co_await maybe_run_stability_deepening(mv);
        }
        if (auto t2_res = co_await run_tier2_for_candidates(t1.gate_passed_candidates); !t2_res) {
            co_return make_post_selection_failure_result(
                StopReason::kInvalidProblemConfig,
                t2_res.error());
        }
    }

    auto evaluate_sente_for_candidate = [&](MoveOrPass root_mv,
                                            LifeStatus achieved_status,
                                            EvidenceLevel ev_level,
                                            const BitMask361& witness_mask,
                                            std::span<const MoveOrPass> pv_moves,
                                            bool settled_for_sente,
                                            std::optional<std::string>* out_reason)
        -> boost::asio::awaitable<std::optional<bool>> {
        if (short_circuit_winner.has_value()) {
            *out_reason = "skipped_due_to_legal_short_circuit";
            co_return std::nullopt;
        }
        if (achieved_status == LifeStatus::kUnknown || ev_level == EvidenceLevel::kUnresolved) {
            *out_reason = "sente_unresolved_candidate";
            co_return std::nullopt;
        }
        if (achieved_status == LifeStatus::kDefenderFavorableKo ||
            achieved_status == LifeStatus::kDefenderUnfavorableKo) {
            *out_reason = "sente_not_defined_for_ko_status";
            co_return std::nullopt;
        }
        if (!problem.optimize_sente_and_score) {
            *out_reason = "sente_metric_not_evaluated";
            co_return std::nullopt;
        }
        if (!options_.run_tier2_verification || !settled_for_sente) {
            *out_reason = "sente_line_not_settled";
            co_return std::nullopt;
        }
        const FramedProbe& strict_p = framed.probe(ProbeVariant::kStrict);
        const FramedProbe& lenient_p = framed.probe(ProbeVariant::kLenient);
        if (!options_.solver_config.enable_neutral_sente_dame_test ||
            !framed.effective_config.sente_dame_enabled || !strict_p.ko_bank.sente_dame.enabled ||
            !lenient_p.ko_bank.sente_dame.enabled || !strict_p.ko_bank.sente_dame.dame_coord.has_value() ||
            !lenient_p.ko_bank.sente_dame.dame_coord.has_value()) {
            *out_reason = "sente_dame_disabled";
            co_return std::nullopt;
        }
        if (engine_aborted || st.stop_requested()) {
            *out_reason = st.stop_requested() ? "cancelled" : "engine_error";
            co_return std::nullopt;
        }

        // Replay unframed settled PV line to reach the post-settlement turn.
        SurvivalTracker settled_tr = fresh_ctx.survival_tracker;
        std::vector<ColoredMove> settled_colored;
        std::vector<MoveOrPass> line;
        if (!pv_moves.empty() && pv_moves.front() == root_mv) {
            line.assign(pv_moves.begin(), pv_moves.end());
        } else {
            line = {root_mv};
        }
        for (const MoveOrPass step : line) {
            if (!step.is_pass() &&
                (!step.is_valid() || artificial_mask.test(step.index) ||
                 !framed.roi.roi_mask.test(step.index))) {
                *out_reason = "sente_pv_outside_roi_or_artificial";
                co_return std::nullopt;
            }
            const Color mover = settled_tr.to_play();
            if (!settled_tr.play(step).has_value()) {
                *out_reason = "sente_pv_replay_failed";
                co_return std::nullopt;
            }
            settled_colored.push_back(ColoredMove{.color = mover, .move = step});
        }

        Color post_mover = settled_tr.to_play();
        const Color solver_color =
            (resolved_polarity == ProblemPolarity::kLive) ? fresh_ctx.target.defender_color
                                                          : fresh_ctx.target.attacker_color;
        bool mover_is_solver = (post_mover == solver_color);
        if (!mover_is_solver && line.size() >= 3U) {
            // Tier-2 OR-node settlement may append a trailing confirming solver move after the
            // opponent's final reply even when the solver can already tenuki before playing it.
            // Test solver tenuki at the even-length solver-to-move prefix; if refuted (deterministically
            // or on probes), the trailing move was required (gote = false); if all checks pass, sente = true.
            line.pop_back();
            settled_tr = fresh_ctx.survival_tracker;
            settled_colored.clear();
            for (const MoveOrPass step : line) {
                const Color mover = settled_tr.to_play();
                if (!settled_tr.play(step).has_value()) {
                    *out_reason = "sente_pv_prefix_replay_failed";
                    co_return std::nullopt;
                }
                settled_colored.push_back(ColoredMove{.color = mover, .move = step});
            }
            post_mover = settled_tr.to_play();
            mover_is_solver = (post_mover == solver_color);
        }
        const bool keep_orig =
            (problem.survival_semantics == SurvivalSemantics::kKeepOriginalChain);

        SurvivalTracker post_tenuki_tr = settled_tr;
        if (!post_tenuki_tr.play(MoveOrPass::pass()).has_value()) {
            *out_reason = "sente_unframed_tenuki_replay_failed";
            co_return std::nullopt;
        }

        auto build_tenuki_framed_history =
            [&](const FramedProbe& fp, Coord dame_c) -> std::optional<BoardHistory> {
            auto base_q = BuildProbeKataGoQuery(
                problem, fresh_ctx, fp, "tenuki_hist_check", 1U, options_.override_settings, std::nullopt);
            if (!base_q.has_value()) {
                return std::nullopt;
            }
            auto hist_res = BoardHistory::from_setup(base_q->initial_framed_board, base_q->initial_player);
            if (!hist_res.has_value()) {
                return std::nullopt;
            }
            for (const ColoredMove& pre_cm : base_q->moves) {
                if (pre_cm.color != hist_res->to_play() || !hist_res->play(pre_cm.move).has_value()) {
                    return std::nullopt;
                }
            }
            for (const ColoredMove& cm : settled_colored) {
                if (cm.color != hist_res->to_play() || !hist_res->play(cm.move).has_value()) {
                    return std::nullopt;
                }
            }
            const MoveOrPass dame_mv = MoveOrPass::from_coord(dame_c);
            const BitMask361& allowed =
                (post_mover == Color::kBlack) ? fp.allow_moves.black_coords
                                              : fp.allow_moves.white_coords;
            if (!allowed.test(dame_mv.index) || post_mover != hist_res->to_play() ||
                !hist_res->play(dame_mv).has_value()) {
                return std::nullopt;
            }
            return *hist_res;
        };

        const auto strict_tenuki_hist =
            build_tenuki_framed_history(strict_p, *strict_p.ko_bank.sente_dame.dame_coord);
        const auto lenient_tenuki_hist =
            build_tenuki_framed_history(lenient_p, *lenient_p.ko_bank.sente_dame.dame_coord);
        if (!strict_tenuki_hist.has_value() || !lenient_tenuki_hist.has_value()) {
            *out_reason = "sente_framed_tenuki_replay_failed";
            co_return std::nullopt;
        }

        auto is_legal_in_both_framed = [&](MoveOrPass r_mv) noexcept -> bool {
            if (!r_mv.is_pass()) {
                if (!r_mv.is_valid() || artificial_mask.test(r_mv.index) ||
                    !framed.roi.roi_mask.test(r_mv.index)) {
                    return false;
                }
            }
            return strict_tenuki_hist->is_legal(r_mv) && lenient_tenuki_hist->is_legal(r_mv);
        };

        // Deterministic post-tenuki tactical refutation check overrides engine ownership estimates.
        if (mover_is_solver) {
            for (const MoveOrPass r_mv : post_tenuki_tr.history().legal_moves()) {
                if (!is_legal_in_both_framed(r_mv)) {
                    continue;
                }
                SurvivalTracker reply_tr = post_tenuki_tr;
                if (!reply_tr.play(r_mv).has_value()) {
                    continue;
                }
                const auto r_proof = EvaluateOriginalBoardProof(reply_tr);
                const SurvivalSnapshot r_snap = reply_tr.snapshot();
                const bool refuted_alive =
                    (achieved_status == LifeStatus::kUnconditionalAlive ||
                     achieved_status == LifeStatus::kSeki) &&
                    ((r_proof.has_value() && r_proof->proven &&
                      r_proof->status == LifeStatus::kDead) ||
                     (keep_orig && r_snap.all_original_chains_captured));
                const bool refuted_dead =
                    (achieved_status == LifeStatus::kDead) &&
                    (r_proof.has_value() && r_proof->proven &&
                     r_proof->status == LifeStatus::kUnconditionalAlive);
                if (refuted_alive || refuted_dead) {
                    *out_reason = std::nullopt;
                    co_return false;
                }
            }
        }

        if (elapsed_ms() >= problem.budget.timeout_ms) {
            push_reason(StopReason::kTimeout);
            *out_reason = "timeout";
            co_return std::nullopt;
        }
        if (tracker.remaining_total() < 2U || tracker.stage_remaining(QueryBudgetStage::kTier2) < 2U) {
            push_reason(StopReason::kBudgetExhausted);
            *out_reason = "sente_test_budget_exhausted";
            co_return std::nullopt;
        }

        const uint32_t max_v = std::max(
            options_.solver_config.default_max_visits, problem.budget.min_candidate_visits);
        const std::array<ColoredMove, 1> strict_dame_suffix{
            ColoredMove{.color = post_mover,
                        .move = MoveOrPass::from_coord(*strict_p.ko_bank.sente_dame.dame_coord)},
        };
        const std::array<ColoredMove, 1> lenient_dame_suffix{
            ColoredMove{.color = post_mover,
                        .move = MoveOrPass::from_coord(*lenient_p.ko_bank.sente_dame.dame_coord)},
        };
        const AuxQueryOutput s_out = co_await dispatch_auxiliary_query(
            QueryBudgetStage::kTier2,
            "tier2",
            ProbeVariant::kStrict,
            "sente",
            root_mv,
            settled_colored,
            strict_dame_suffix,
            max_v);
        if (!s_out.ok) {
            *out_reason = "sente_strict_query_failed";
            co_return std::nullopt;
        }
        const AuxQueryOutput l_out = co_await dispatch_auxiliary_query(
            QueryBudgetStage::kTier2,
            "tier2",
            ProbeVariant::kLenient,
            "sente",
            root_mv,
            settled_colored,
            lenient_dame_suffix,
            max_v);
        if (!l_out.ok) {
            *out_reason = "sente_lenient_query_failed";
            co_return std::nullopt;
        }

        const uint32_t min_v = problem.budget.min_candidate_visits;
        if (s_out.result.root_visits < min_v || l_out.result.root_visits < min_v ||
            !s_out.result.root_ownership_defender.has_value() ||
            !l_out.result.root_ownership_defender.has_value()) {
            *out_reason = "sente_insufficient_visits_or_ownership";
            co_return std::nullopt;
        }

        BitMask361 eval_mask = SanitizeMask(witness_mask);
        if (eval_mask.empty()) {
            eval_mask = keep_orig ? SanitizeMask(fresh_ctx.target.original_target_stones)
                                  : SanitizeMask(fresh_ctx.target.target_zone);
        }
        const auto s_worst = ComputeWorstCasePostTenukiMean(
            s_out.result, eval_mask, framed.roi.roi_mask, artificial_mask, achieved_status, min_v);
        const auto l_worst = ComputeWorstCasePostTenukiMean(
            l_out.result, eval_mask, framed.roi.roi_mask, artificial_mask, achieved_status, min_v);
        if (!s_worst.has_value() || !l_worst.has_value()) {
            *out_reason = "sente_non_finite_ownership";
            co_return std::nullopt;
        }

        const bool s_preserved = StatusPreservedOnSenteProbe(
            achieved_status, *s_worst, options_.solver_config);
        const bool l_preserved = StatusPreservedOnSenteProbe(
            achieved_status, *l_worst, options_.solver_config);

        if (mover_is_solver) {
            if (!s_preserved && !l_preserved) {
                *out_reason = std::nullopt;
                co_return false;
            }
            if (!s_preserved || !l_preserved) {
                *out_reason = "sente_probes_disagree";
                co_return std::nullopt;
            }

            // Before asserting sente=true, verify critical tactical replies missing from move_infos.
            const std::vector<MoveOrPass> critical_replies = OrderTier2Replies(
                post_tenuki_tr,
                framed.roi.roi_mask,
                artificial_mask,
                {},
                std::nullopt,
                kBoardIntersections);
            auto find_move_mean = [&](const KataGoResult& kr, MoveOrPass reply)
                -> std::optional<double> {
                for (const MoveEvalInfo& info : kr.move_infos) {
                    if (info.move == reply && info.visits >= min_v &&
                        info.ownership_defender.has_value()) {
                        return ComputeMaskOwnershipMean(eval_mask, *info.ownership_defender);
                    }
                }
                return std::nullopt;
            };
            const Color opp_color = OppositeColor(post_mover);
            for (const MoveOrPass crit_mv : critical_replies) {
                if (crit_mv.is_pass() || !is_legal_in_both_framed(crit_mv)) {
                    continue;
                }
                std::optional<double> s_crit = find_move_mean(s_out.result, crit_mv);
                if (!s_crit.has_value()) {
                    const std::array<ColoredMove, 2> ref_suffix{
                        strict_dame_suffix[0],
                        ColoredMove{.color = opp_color, .move = crit_mv},
                    };
                    const AuxQueryOutput s_ref = co_await dispatch_auxiliary_query(
                        QueryBudgetStage::kTier2,
                        "tier2",
                        ProbeVariant::kStrict,
                        "sente_ref",
                        root_mv,
                        settled_colored,
                        ref_suffix,
                        max_v);
                    if (!s_ref.ok || s_ref.result.root_visits < min_v ||
                        !s_ref.result.root_ownership_defender.has_value()) {
                        *out_reason = "sente_critical_reply_unverified";
                        co_return std::nullopt;
                    }
                    s_crit = ComputeMaskOwnershipMean(eval_mask, *s_ref.result.root_ownership_defender);
                }

                std::optional<double> l_crit = find_move_mean(l_out.result, crit_mv);
                if (!l_crit.has_value()) {
                    const std::array<ColoredMove, 2> ref_suffix{
                        lenient_dame_suffix[0],
                        ColoredMove{.color = opp_color, .move = crit_mv},
                    };
                    const AuxQueryOutput l_ref = co_await dispatch_auxiliary_query(
                        QueryBudgetStage::kTier2,
                        "tier2",
                        ProbeVariant::kLenient,
                        "sente_ref",
                        root_mv,
                        settled_colored,
                        ref_suffix,
                        max_v);
                    if (!l_ref.ok || l_ref.result.root_visits < min_v ||
                        !l_ref.result.root_ownership_defender.has_value()) {
                        *out_reason = "sente_critical_reply_unverified";
                        co_return std::nullopt;
                    }
                    l_crit = ComputeMaskOwnershipMean(eval_mask, *l_ref.result.root_ownership_defender);
                }

                if (!s_crit.has_value() || !l_crit.has_value()) {
                    *out_reason = "sente_non_finite_ownership";
                    co_return std::nullopt;
                }
                const bool s_crit_pres = StatusPreservedOnSenteProbe(
                    achieved_status, *s_crit, options_.solver_config);
                const bool l_crit_pres = StatusPreservedOnSenteProbe(
                    achieved_status, *l_crit, options_.solver_config);
                if (!s_crit_pres && !l_crit_pres) {
                    *out_reason = std::nullopt;
                    co_return false;
                }
                if (s_crit_pres != l_crit_pres) {
                    *out_reason = "sente_critical_reply_probes_disagree";
                    co_return std::nullopt;
                }
            }

            *out_reason = std::nullopt;
            co_return true;
        }

        if (s_preserved && l_preserved) {
            *out_reason = std::nullopt;
            co_return false;
        }
        *out_reason = "sente_probes_disagree_or_inconclusive";
        co_return std::nullopt;
    };

    auto classify_and_record_bundle = [&](const CandidateProbeBundle& b,
                                          const std::optional<Tier2CandidateOutcome>& t2_opt)
        -> boost::asio::awaitable<Expected<void, BudgetTrackerError>> {
        const MoveOrPass mv = b.move;
        const uint16_t idx = mv.index;
        if (b.strict_evidence.has_value()) {
            strict_visits_arr[idx] = b.strict_evidence->visits;
        }
        if (b.lenient_evidence.has_value()) {
            lenient_visits_arr[idx] = b.lenient_evidence->visits;
        }
        if (b.equal_evidence.has_value()) {
            equal_visits_arr[idx] = b.equal_evidence->visits;
        }

        if (b.gate_status == CandidateGateStatus::kRuleProven && b.rule_proof.has_value() &&
            b.rule_proof->proven) {
            MoveEvalSummary summary;
            summary.move = mv;
            summary.status = b.rule_proof->status;
            summary.evidence_level = EvidenceLevel::kRuleProven;
            summary.satisfies_target = RankerStatusSatisfiesObjective(
                problem, resolved_polarity, summary.status);
            summary.solver_facing_label =
                RankerFormatSolverFacingLabel(summary.status, resolved_polarity);
            summary.pv = {mv};

            std::optional<std::string> sente_miss;
            summary.is_sente_solver = co_await evaluate_sente_for_candidate(
                mv,
                summary.status,
                summary.evidence_level,
                b.rule_proof->witness_stones,
                summary.pv,
                /*settled_for_sente=*/true,
                &sente_miss);

            if (engine_aborted) {
                // Restore summary clean without modifying kRuleProven (rule proofs survive engine abort).
            }

            RankerCandidateInput ri;
            ri.summary = summary;
            ri.missing_metric_reason = "rule_proven_without_engine_metrics";
            if (short_circuit_winner.has_value() && *short_circuit_winner == mv) {
                ri.short_circuited_winner = true;
            }
            proof_sources[idx] = b.rule_proof->proof_source.empty()
                                     ? std::string("original_board_rule_proof")
                                     : b.rule_proof->proof_source;
            {
                CandidateEvidenceRecord crec;
                crec.move = mv;
                crec.evaluated = true;
                if (b.strict_evidence.has_value()) {
                    crec.strict_probe = build_probe_adoption(*b.strict_evidence, mv);
                }
                if (b.lenient_evidence.has_value()) {
                    crec.lenient_probe = build_probe_adoption(*b.lenient_evidence, mv);
                }
                if (b.equal_evidence.has_value()) {
                    crec.equal_probe = build_probe_adoption(*b.equal_evidence, mv);
                }
                crec.artificial_dependency_disposition = "none";
                cand_evidence_by_idx[idx] = std::move(crec);
            }
            rank_inputs[idx] = std::move(ri);
            co_return Expected<void, BudgetTrackerError>{};
        }

        if (engine_aborted || b.gate_status == CandidateGateStatus::kUnresolvedEngineError ||
            b.gate_status == CandidateGateStatus::kUnresolvedInsufficientEvidence) {
            MoveEvalSummary unres;
            unres.move = mv;
            unres.status = LifeStatus::kUnknown;
            unres.evidence_level = EvidenceLevel::kUnresolved;
            unres.satisfies_target = false;
            unres.solver_facing_label = "未决";
            if (b.attempted_by_engine || b.gate_status == CandidateGateStatus::kPassedEngineGate) {
                if (const auto rid = PickReservationIdForBundle(b); rid.has_value()) {
                    (void)tracker.mark_unresolved(unres, CandidateEvalOrigin::kFramedProbe, rid);
                }
            }
            RankerCandidateInput ri;
            ri.summary = unres;
            ri.missing_metric_reason =
                b.unresolved_reason.empty() ? std::string("unresolved_candidate") : b.unresolved_reason;
            proof_sources[idx] = ri.missing_metric_reason.value();
            {
                CandidateEvidenceRecord crec;
                crec.move = mv;
                crec.evaluated = true;
                if (b.strict_evidence.has_value()) {
                    crec.strict_probe = build_probe_adoption(*b.strict_evidence, mv);
                }
                if (b.lenient_evidence.has_value()) {
                    crec.lenient_probe = build_probe_adoption(*b.lenient_evidence, mv);
                }
                if (b.equal_evidence.has_value()) {
                    crec.equal_probe = build_probe_adoption(*b.equal_evidence, mv);
                }
                const bool blocked_art =
                    (b.unresolved_reason.find("artificial") != std::string::npos) ||
                    (crec.strict_probe.has_value() &&
                     (crec.strict_probe->top_reply_is_artificial ||
                      crec.strict_probe->effective_top_reply_is_artificial)) ||
                    (crec.lenient_probe.has_value() &&
                     (crec.lenient_probe->top_reply_is_artificial ||
                      crec.lenient_probe->effective_top_reply_is_artificial)) ||
                    (crec.equal_probe.has_value() &&
                     (crec.equal_probe->top_reply_is_artificial ||
                      crec.equal_probe->effective_top_reply_is_artificial));
                crec.artificial_dependency_disposition =
                    blocked_art ? "blocked_unresolved" : "none";
                cand_evidence_by_idx[idx] = std::move(crec);
            }
            rank_inputs[idx] = std::move(ri);
            co_return Expected<void, BudgetTrackerError>{};
        }

        if (b.gate_status != CandidateGateStatus::kPassedEngineGate ||
            !b.strict_evidence.has_value() || !b.lenient_evidence.has_value()) {
            co_return Expected<void, BudgetTrackerError>{};
        }

        StatusClassificationInput sc_in;
        sc_in.problem = &problem;
        sc_in.ctx = &fresh_ctx;
        sc_in.framed = &framed;
        sc_in.resolved_polarity = resolved_polarity;
        sc_in.config = options_.solver_config;
        sc_in.budget_config = problem.budget;
        sc_in.candidate_move = mv;
        sc_in.strict_evidence = *b.strict_evidence;
        sc_in.lenient_evidence = *b.lenient_evidence;
        sc_in.equal_evidence = b.equal_evidence;

        if (t2_opt.has_value()) {
            sc_in.has_tier2_override = t2_opt->settled && t2_opt->status != LifeStatus::kUnknown;
            sc_in.tier2_status = t2_opt->status;
            sc_in.tier2_evidence_level = t2_opt->evidence_level;
            sc_in.tier2_settled = t2_opt->settled;
            sc_in.critical_replies_verified = t2_opt->settled;
            sc_in.branch_status_flipped =
                (t2_opt->branch_stop_reason == Tier2BranchStopReason::kDepthLimit && !t2_opt->settled);
            sc_in.tier2_stop_reason = t2_opt->branch_stop_reason;
            sc_in.pv.reserve(t2_opt->principal_line.size());
            for (const ColoredMove& cm : t2_opt->principal_line) {
                sc_in.pv.push_back(cm.move);
            }
        } else if (options_.run_tier2_verification) {
            // Tier-2 verification was enabled yet produced no outcome for this candidate: stay unresolved.
            sc_in.tier2_settled = false;
            sc_in.critical_replies_verified = false;
            sc_in.tier2_stop_reason = Tier2BranchStopReason::kBudgetExhausted;
            sc_in.pv = b.strict_evidence->pv;
        } else {
            sc_in.tier2_settled = false;
            sc_in.critical_replies_verified = false;
            sc_in.tier2_stop_reason = Tier2BranchStopReason::kSettled;
            sc_in.pv = b.strict_evidence->pv;
        }

        const StabilityDeepeningState& pre_st = stability_by_idx[idx];
        sc_in.stability_deepening_attempted = pre_st.attempted;
        sc_in.stability_deepening_budget_exhausted = pre_st.budget_exhausted;
        sc_in.deepened_strict_evidence = pre_st.deepened_strict;
        sc_in.deepened_lenient_evidence = pre_st.deepened_lenient;

        const ProbeSampleEvidence* adopted_strict = &sc_in.strict_evidence;
        const ProbeSampleEvidence* adopted_lenient = &sc_in.lenient_evidence;

        auto compute_roi_for_pair = [&](const ProbeSampleEvidence& se, const ProbeSampleEvidence& le) {
            std::optional<std::span<const float, kBoardIntersections>> s_span;
            std::optional<std::span<const float, kBoardIntersections>> l_span;
            if (se.ownership_defender.has_value()) {
                s_span = std::span<const float, kBoardIntersections>(*se.ownership_defender);
            }
            if (le.ownership_defender.has_value()) {
                l_span = std::span<const float, kBoardIntersections>(*le.ownership_defender);
            }
            return ComputeRoiScoreLeadSolver(
                framed.roi.roi_mask, artificial_mask, resolved_polarity, s_span, l_span);
        };

        RoiScoreCalculation roi_calc = compute_roi_for_pair(sc_in.strict_evidence, sc_in.lenient_evidence);
        if (pre_st.deepened_strict.has_value() && pre_st.deepened_lenient.has_value()) {
            const RoiScoreCalculation deep_roi = compute_roi_for_pair(
                *pre_st.deepened_strict, *pre_st.deepened_lenient);
            if (deep_roi.roi_score_lead_solver.has_value()) {
                roi_calc = deep_roi;
                adopted_strict = &(*pre_st.deepened_strict);
                adopted_lenient = &(*pre_st.deepened_lenient);
            }
        }
        strict_visits_arr[idx] = adopted_strict->visits;
        lenient_visits_arr[idx] = adopted_lenient->visits;
        sc_in.roi_score_lead_solver = roi_calc.roi_score_lead_solver;

        StatusClassificationResult sc_res = [&]() {
            ScopedStagePerf cls_perf(perf ? &perf->classification_and_ko_sente : nullptr);
            if (perf != nullptr) {
                ++perf->f1_analyze_calls;
            }
            return ClassifyCandidateStatus(sc_in);
        }();

        // P1-5 Path A: Fallback stability deepening if not already attempted before Tier-2.
        if (sc_res.stability_deepening_required && !sc_res.stability_deepening_resolved &&
            !sc_in.stability_deepening_attempted && !engine_aborted && !st.stop_requested()) {
            co_await maybe_run_stability_deepening(mv);
            const StabilityDeepeningState& st_after = stability_by_idx[idx];
            sc_in.stability_deepening_attempted = st_after.attempted;
            sc_in.stability_deepening_budget_exhausted = st_after.budget_exhausted;
            sc_in.deepened_strict_evidence = st_after.deepened_strict;
            sc_in.deepened_lenient_evidence = st_after.deepened_lenient;
            if (st_after.deepened_strict.has_value() && st_after.deepened_lenient.has_value()) {
                const RoiScoreCalculation deep_roi = compute_roi_for_pair(
                    *st_after.deepened_strict, *st_after.deepened_lenient);
                if (deep_roi.roi_score_lead_solver.has_value()) {
                    roi_calc = deep_roi;
                    adopted_strict = &(*st_after.deepened_strict);
                    adopted_lenient = &(*st_after.deepened_lenient);
                    strict_visits_arr[idx] = adopted_strict->visits;
                    lenient_visits_arr[idx] = adopted_lenient->visits;
                    sc_in.roi_score_lead_solver = roi_calc.roi_score_lead_solver;
                }
            }
            ScopedStagePerf cls_perf2(perf ? &perf->classification_and_ko_sente : nullptr);
            if (perf != nullptr) {
                ++perf->f1_analyze_calls;
            }
            sc_res = ClassifyCandidateStatus(sc_in);
        }

        // P1-5 Path B / P1-3 / C6 / K10: Single-ko exchange witness construction & F3-calibrated branch pricing.
        const bool tier2_allows_ko =
            !short_circuit_winner && sc_in.tier2_settled && !sc_in.branch_status_flipped &&
            (sc_in.tier2_stop_reason == Tier2BranchStopReason::kSettled ||
             sc_in.tier2_stop_reason == Tier2BranchStopReason::kRefuted);
        if (tier2_allows_ko && sc_res.classification_reason == "missing_ko_exchange_witness" &&
            !engine_aborted && !st.stop_requested()) {
            std::vector<std::vector<MoveOrPass>> pv_pool;
            if (!sc_in.pv.empty()) {
                pv_pool.push_back(sc_in.pv);
            }
            if (b.equal_evidence.has_value() && !b.equal_evidence->pv.empty()) {
                pv_pool.push_back(b.equal_evidence->pv);
            }
            if (!b.strict_evidence->pv.empty()) {
                pv_pool.push_back(b.strict_evidence->pv);
            }
            if (!b.lenient_evidence->pv.empty()) {
                pv_pool.push_back(b.lenient_evidence->pv);
            }
            pv_pool.push_back({mv});

            const std::vector<SingleKoReplaySetup> ko_candidates =
                CollectSingleKoPrefixAndResolveMoves(
                    fresh_ctx, framed.roi.roi_mask, artificial_mask, pv_pool);
            const FramedProbe& eq_probe = framed.probe(ProbeVariant::kEqual);
            const BitMask361 clean_roi = SanitizeMask(framed.roi.roi_mask);

            struct BoundKoSlot {
                std::size_t slot_index = 0U;
                const KoThreatSlot* slot = nullptr;
                const KoThreatVerificationRecord* rec = nullptr;
                std::vector<ColoredMove> ans_suffix;
                std::vector<ColoredMove> ign_suffix;
                BoardState framed_ans_board;
                BoardState framed_ign_board;
                std::vector<MoveOrPass> ans_moves_uncolored;
                std::vector<MoveOrPass> ign_moves_uncolored;
                int32_t measured_ans_owner_pts = 0;
                int32_t measured_ign_owner_pts = 0;
            };

            std::optional<SingleKoReplaySetup> selected_ks;
            std::optional<SurvivalTracker> selected_proj_ign_end;
            std::optional<BoundKoSlot> bound_slot;
            bool any_ko_slot_score_mismatch = false;

            for (const SingleKoReplaySetup& ks : ko_candidates) {
                auto replay_suffix_on_eq = [&](std::span<const ColoredMove> suffix,
                                               BoardState* out_end_board) -> bool {
                    auto probe_q = BuildProbeKataGoQuery(
                        problem,
                        fresh_ctx,
                        eq_probe,
                        "ko_slot_replay_check",
                        1U,
                        options_.override_settings,
                        std::nullopt);
                    if (!probe_q.has_value()) {
                        return false;
                    }
                    auto h_res = BoardHistory::from_setup(
                        probe_q->initial_framed_board, probe_q->initial_player);
                    if (!h_res.has_value()) {
                        return false;
                    }
                    for (const ColoredMove& gm : probe_q->moves) {
                        if (gm.color != h_res->to_play() || !h_res->play(gm.move).has_value()) {
                            return false;
                        }
                    }
                    for (const ColoredMove& gm : ks.ko_replay_colored) {
                        if (gm.color != h_res->to_play() || !h_res->play(gm.move).has_value()) {
                            return false;
                        }
                    }
                    for (const ColoredMove& fm : suffix) {
                        const BitMask361& allowed =
                            (fm.color == Color::kBlack) ? eq_probe.allow_moves.black_coords
                                                        : eq_probe.allow_moves.white_coords;
                        const bool allow_pass_color =
                            (fm.color == Color::kBlack) ? eq_probe.allow_moves.allow_pass_black
                                                        : eq_probe.allow_moves.allow_pass_white;
                        const bool allow_ok =
                            fm.move.is_pass() ? allow_pass_color
                                              : (fm.move.is_valid() && allowed.test(fm.move.index));
                        if (!allow_ok || fm.color != h_res->to_play() ||
                            !h_res->play(fm.move).has_value()) {
                            return false;
                        }
                    }
                    if (out_end_board != nullptr) {
                        *out_end_board = h_res->board();
                    }
                    return true;
                };

                const MoveOrPass recap_mv = MoveOrPass::from_coord(ks.actual_ko_coord);
                const MoveOrPass ign_resolve_mv = ks.ko_resolve_move;
                SurvivalTracker proj_ign_end_tracker = ks.ko_tracker;
                const bool proj_ign_ok =
                    proj_ign_end_tracker.play(MoveOrPass::pass()).has_value() &&
                    proj_ign_end_tracker.play(ign_resolve_mv).has_value() &&
                    proj_ign_end_tracker.play(MoveOrPass::pass()).has_value();
                if (!proj_ign_ok) {
                    continue;
                }

                for (std::size_t s_idx = 0; s_idx < eq_probe.ko_bank.slots.size(); ++s_idx) {
                    const KoThreatSlot& slot = eq_probe.ko_bank.slots[s_idx];
                    if (slot.owner != ks.first_threat_side || slot.template_id.empty()) {
                        continue;
                    }
                    const KoThreatVerificationRecord* rec_ptr = nullptr;
                    for (const KoThreatVerificationRecord& rec :
                         eq_probe.ko_bank.verification_records) {
                        if (rec.slot_index == s_idx && rec.template_id == slot.template_id &&
                            rec.passed && rec.response_branch.settled &&
                            rec.ignore_branch.settled && rec.actual_threat_swing > 0) {
                            rec_ptr = &rec;
                            break;
                        }
                    }
                    if (rec_ptr == nullptr) {
                        continue;
                    }
                    std::vector<ColoredMove> ans_suf{
                        ColoredMove{.color = ks.first_threat_side,
                                    .move = MoveOrPass::from_coord(slot.trigger_move)},
                        ColoredMove{.color = ks.first_capture_side,
                                    .move = MoveOrPass::from_coord(slot.response_move)},
                        ColoredMove{.color = ks.first_threat_side, .move = recap_mv},
                    };
                    std::vector<ColoredMove> ign_suf{
                        ColoredMove{.color = ks.first_threat_side,
                                    .move = MoveOrPass::from_coord(slot.trigger_move)},
                        ColoredMove{.color = ks.first_capture_side, .move = ign_resolve_mv},
                        ColoredMove{.color = ks.first_threat_side,
                                    .move = MoveOrPass::from_coord(slot.ignore_cashin_move)},
                    };
                    BoardState f_ans_b;
                    BoardState f_ign_b;
                    if (!replay_suffix_on_eq(ans_suf, &f_ans_b) ||
                        !replay_suffix_on_eq(ign_suf, &f_ign_b)) {
                        continue;
                    }
                    const bool ign_roi_match =
                        (SanitizeMask(f_ign_b.black_stones) & clean_roi) ==
                            (SanitizeMask(proj_ign_end_tracker.board().black_stones) & clean_roi) &&
                        (SanitizeMask(f_ign_b.white_stones) & clean_roi) ==
                            (SanitizeMask(proj_ign_end_tracker.board().white_stones) & clean_roi);
                    if (!ign_roi_match) {
                        continue;
                    }

                    // K10: Recompute settled points on the actual replayed branch boards and confirm
                    // exact consistency with the F3 verification record (never substitute 0 or assume).
                    const auto ans_score = ScoreKoThreatSlotFootprintOnBoard(
                        f_ans_b, slot, eq_probe.allow_moves.black_coords, eq_probe.allow_moves.white_coords);
                    const auto ign_score = ScoreKoThreatSlotFootprintOnBoard(
                        f_ign_b, slot, eq_probe.allow_moves.black_coords, eq_probe.allow_moves.white_coords);
                    if (!ans_score.has_value() || !ign_score.has_value() ||
                        ans_score->first != rec_ptr->response_branch.owner_local_points ||
                        ign_score->first != rec_ptr->ignore_branch.owner_local_points ||
                        ans_score->first < 0 || ign_score->first < 0) {
                        any_ko_slot_score_mismatch = true;
                        continue;
                    }

                    selected_ks.emplace(ks);
                    selected_proj_ign_end.emplace(proj_ign_end_tracker);
                    bound_slot = BoundKoSlot{
                        .slot_index = s_idx,
                        .slot = &slot,
                        .rec = rec_ptr,
                        .ans_suffix = std::move(ans_suf),
                        .ign_suffix = std::move(ign_suf),
                        .framed_ans_board = f_ans_b,
                        .framed_ign_board = f_ign_b,
                        .ans_moves_uncolored =
                            {MoveOrPass::from_coord(slot.trigger_move),
                             MoveOrPass::from_coord(slot.response_move),
                             recap_mv},
                        .ign_moves_uncolored =
                            {MoveOrPass::from_coord(slot.trigger_move),
                             ign_resolve_mv,
                             MoveOrPass::from_coord(slot.ignore_cashin_move)},
                        .measured_ans_owner_pts = ans_score->first,
                        .measured_ign_owner_pts = ign_score->first,
                    };
                    break;
                }
                if (bound_slot.has_value()) {
                    break;
                }
            }

            if (!ko_candidates.empty()) {
                const bool have_ref_pair =
                    roi_calc.roi_score_strict_solver.has_value() &&
                    roi_calc.roi_score_lenient_solver.has_value() &&
                    std::isfinite(*roi_calc.roi_score_strict_solver) &&
                    std::isfinite(*roi_calc.roi_score_lenient_solver) &&
                    std::abs(*roi_calc.roi_score_strict_solver -
                             *roi_calc.roi_score_lenient_solver) > 1e-6;

                if (!bound_slot.has_value() || !selected_ks.has_value() ||
                    !selected_proj_ign_end.has_value() || !have_ref_pair) {
                    ko_reasons_by_idx[idx] =
                        !bound_slot.has_value()
                            ? (any_ko_slot_score_mismatch
                                   ? std::string("ko_slot_replayed_settled_points_mismatch")
                                   : std::string("missing_verified_ko_bank_slot"))
                            : std::string("missing_reference_roi_score_pair");
                } else if (elapsed_ms() >= problem.budget.timeout_ms) {
                    push_reason(StopReason::kTimeout);
                } else if (tracker.remaining_total() < 2U ||
                           tracker.stage_remaining(QueryBudgetStage::kTier2) < 2U) {
                    push_reason(StopReason::kBudgetExhausted);
                } else {
                    const SingleKoReplaySetup& ks = *selected_ks;
                    const SurvivalTracker& proj_ign_end_tracker = *selected_proj_ign_end;
                    const uint32_t eq_max_v = std::max(
                        options_.solver_config.default_max_visits, problem.budget.min_candidate_visits);
                    const AuxQueryOutput ans_q = co_await dispatch_auxiliary_query(
                        QueryBudgetStage::kTier2,
                        "tier2",
                        ProbeVariant::kEqual,
                        "ko_ans",
                        mv,
                        ks.ko_replay_colored,
                        bound_slot->ans_suffix,
                        eq_max_v);
                    AuxQueryOutput ign_q;
                    if (ans_q.ok) {
                        ign_q = co_await dispatch_auxiliary_query(
                            QueryBudgetStage::kTier2,
                            "tier2",
                            ProbeVariant::kEqual,
                            "ko_ign",
                            mv,
                            ks.ko_replay_colored,
                            bound_slot->ign_suffix,
                            eq_max_v);
                    }

                    const uint32_t min_v = problem.budget.min_candidate_visits;
                    if (ans_q.ok && ign_q.ok &&
                        ans_q.result.root_visits >= min_v && ign_q.result.root_visits >= min_v &&
                        ans_q.result.root_ownership_defender.has_value() &&
                        ign_q.result.root_ownership_defender.has_value()) {
                        const bool keep_orig =
                            (problem.survival_semantics == SurvivalSemantics::kKeepOriginalChain);
                        BitMask361 w_mask = SanitizeMask(sc_res.witness_union_mask);
                        if (w_mask.empty()) {
                            w_mask = keep_orig ? SanitizeMask(fresh_ctx.target.original_target_stones)
                                               : SanitizeMask(fresh_ctx.target.target_zone);
                        }
                        const auto ans_fav = EvaluateProjectedAnsweredKoFavorability(
                            fresh_ctx,
                            ks.ko_tracker,
                            ks.first_threat_side,
                            ks.actual_ko_coord,
                            ks.primary_ko_pair,
                            clean_roi,
                            bound_slot->framed_ans_board,
                            w_mask,
                            ans_q.result,
                            options_.solver_config,
                            keep_orig);
                        const auto ign_fav_local = EvaluateKoBranchFavorability(
                            proj_ign_end_tracker, w_mask, ign_q.result, options_.solver_config, keep_orig);

                        const RoiScoreCalculation ans_roi = ComputeRoiScoreLeadSolver(
                            framed.roi.roi_mask,
                            artificial_mask,
                            resolved_polarity,
                            std::span<const float, kBoardIntersections>(*ans_q.result.root_ownership_defender),
                            std::span<const float, kBoardIntersections>(*ans_q.result.root_ownership_defender));
                        const RoiScoreCalculation ign_roi = ComputeRoiScoreLeadSolver(
                            framed.roi.roi_mask,
                            artificial_mask,
                            resolved_polarity,
                            std::span<const float, kBoardIntersections>(*ign_q.result.root_ownership_defender),
                            std::span<const float, kBoardIntersections>(*ign_q.result.root_ownership_defender));

                        if (ans_fav.has_value() && ign_fav_local.has_value() &&
                            ans_roi.roi_score_lead_solver.has_value() &&
                            ign_roi.roi_score_lead_solver.has_value()) {
                            const Color solver_color =
                                (resolved_polarity == ProblemPolarity::kLive)
                                    ? fresh_ctx.target.defender_color
                                    : fresh_ctx.target.attacker_color;
                            const bool chooser_is_solver = (ks.first_capture_side == solver_color);
                            const double r_ref_solver =
                                0.5 * (*roi_calc.roi_score_strict_solver +
                                       *roi_calc.roi_score_lenient_solver);
                            const double ans_d = *ans_roi.roi_score_lead_solver - r_ref_solver;
                            const double ign_roi_delta =
                                *ign_roi.roi_score_lead_solver - r_ref_solver;
                            const double threat_owner_to_solver =
                                (ks.first_threat_side == solver_color) ? 1.0 : -1.0;
                            const double ign_d =
                                ign_roi_delta +
                                threat_owner_to_solver *
                                    static_cast<double>(bound_slot->rec->actual_threat_swing);
                            const bool ans_fav_solver =
                                (resolved_polarity == ProblemPolarity::kLive) ? *ans_fav : !(*ans_fav);
                            const bool ans_delta_ok =
                                std::isfinite(ans_d) && std::abs(ans_d) > 1e-6 &&
                                (ans_fav_solver ? (ans_d > 1e-6) : (ans_d < -1e-6));
                            const bool ign_delta_ok =
                                std::isfinite(ign_d) && std::abs(ign_d) > 1e-6;
                            if (!ans_delta_ok || !ign_delta_ok) {
                                ko_reasons_by_idx[idx] = "ko_branch_exchange_pricing_contradiction";
                            } else {
                                const bool ign_net_fav_solver = (ign_d > 0.0);
                                const bool ign_net_fav_def =
                                    (resolved_polarity == ProblemPolarity::kLive)
                                        ? ign_net_fav_solver
                                        : !ign_net_fav_solver;
                                const double minimax_delta =
                                    chooser_is_solver ? std::max(ans_d, ign_d)
                                                      : std::min(ans_d, ign_d);

                                // K10: Real approach-ko extra plies are NOT measured by a hypothetical
                                // pass + ko_resolve_move check. Keep std::nullopt (null) unless
                                // actual approach extra plies are deterministically measured/proven.
                                const std::optional<int32_t> measured_approach_plies = std::nullopt;

                                KoExchangeWitnessInput kw;
                                kw.has_single_ko_witness = true;
                                kw.distinct_ko_count = 1U;
                                kw.eternal_life_or_cycle_detected = false;
                                kw.first_capture_side = ks.first_capture_side;
                                kw.first_threat_side = ks.first_threat_side;
                                kw.approach_extra_plies = measured_approach_plies;
                                kw.exchange_delta_solver = minimax_delta;
                                kw.answered_branch = KoBranchSummary{
                                    .valid = true,
                                    .favorable_to_defender = *ans_fav,
                                    .replay_moves = bound_slot->ans_moves_uncolored,
                                    .summary = bound_slot->slot->template_id +
                                               ":threat->answer->recapture",
                                    .exchange_delta_solver = ans_d,
                                };
                                kw.ignored_branch = KoBranchSummary{
                                    .valid = true,
                                    .favorable_to_defender = ign_net_fav_def,
                                    .replay_moves = bound_slot->ign_moves_uncolored,
                                    .summary = bound_slot->slot->template_id +
                                               ":threat->resolve_ko+cashin",
                                    .exchange_delta_solver = ign_d,
                                };
                                kw.unframed_ko_replay_valid = true;
                                kw.ko_replay_moves = ks.ko_replay_moves;
                                kw.framed_template_exchange = FramedKoTemplateExchangeWitness{
                                    .equal_bank_slot_index = bound_slot->slot_index,
                                    .template_id = bound_slot->slot->template_id,
                                    .ko_resolve_move = ks.ko_resolve_move,
                                };

                                sc_in.ko_witness = std::move(kw);
                                if (perf != nullptr) {
                                    ++perf->f1_analyze_calls;
                                }
                                sc_res = ClassifyCandidateStatus(sc_in);
                                if (sc_res.status == LifeStatus::kDefenderFavorableKo ||
                                    sc_res.status == LifeStatus::kDefenderUnfavorableKo) {
                                    ko_ans_branch_ids[idx] = bound_slot->slot->template_id;
                                    ko_ign_branch_ids[idx] = bound_slot->slot->template_id;
                                    ko_ans_points[idx] =
                                        static_cast<uint32_t>(bound_slot->measured_ans_owner_pts);
                                    ko_ign_points[idx] =
                                        static_cast<uint32_t>(bound_slot->measured_ign_owner_pts);
                                } else {
                                    sc_res.ko_diagnostic.exchange_delta_solver.reset();
                                }
                            }
                        }
                    }
                }
            }
        }

        seki_res_by_idx[idx] = sc_res.seki_check_result;
        seki_reason_by_idx[idx] = sc_res.seki_check_reason;
        ko_diags_by_idx[idx] = sc_res.ko_diagnostic;
        if (!sc_res.ko_diagnostic_reason.empty()) {
            ko_reasons_by_idx[idx] = sc_res.ko_diagnostic_reason;
        }

        MoveEvalSummary summary = sc_res.to_move_eval_summary();
        summary.roi_score_lead_solver = roi_calc.roi_score_lead_solver;

        // P1-5 Path C: Real sente determination when candidate settled cleanly and optimize=true.
        std::optional<std::string> sente_miss_reason;
        const bool settled_for_sente =
            (sc_res.evidence_level == EvidenceLevel::kRuleProven) ||
            (t2_opt.has_value() && t2_opt->settled &&
             t2_opt->branch_stop_reason == Tier2BranchStopReason::kSettled);
        if (summary.status != LifeStatus::kUnknown &&
            summary.evidence_level != EvidenceLevel::kUnresolved) {
            summary.is_sente_solver = co_await evaluate_sente_for_candidate(
                mv,
                summary.status,
                summary.evidence_level,
                sc_res.witness_union_mask,
                summary.pv,
                settled_for_sente,
                &sente_miss_reason);
        } else {
            sente_miss_reason = "sente_unresolved_candidate";
        }

        if (engine_aborted) {
            summary.status = LifeStatus::kUnknown;
            summary.evidence_level = EvidenceLevel::kUnresolved;
            summary.satisfies_target = false;
            summary.is_sente_solver = std::nullopt;
            summary.roi_score_lead_solver = std::nullopt;
        }

        const std::optional<uint64_t> res_id = PickReservationIdForBundle(b);
        if (summary.status != LifeStatus::kUnknown &&
            summary.evidence_level != EvidenceLevel::kUnresolved) {
            const CandidateEvalOrigin origin =
                (summary.evidence_level == EvidenceLevel::kRuleProven)
                    ? CandidateEvalOrigin::kOriginalBoardRuleProof
                    : CandidateEvalOrigin::kFramedProbe;
            if (auto m_ok = tracker.mark_evaluated(summary, origin, res_id); !m_ok) {
                co_return tl::unexpected(std::move(m_ok.error()));
            }
        } else {
            summary.status = LifeStatus::kUnknown;
            summary.evidence_level = EvidenceLevel::kUnresolved;
            summary.satisfies_target = false;
            if (auto u_ok = tracker.mark_unresolved(
                    summary, CandidateEvalOrigin::kFramedProbe, res_id);
                !u_ok) {
                co_return tl::unexpected(std::move(u_ok.error()));
            }
        }

        RankerCandidateInput ri;
        ri.summary = summary;
        if (!engine_aborted) {
            ri.roi_score_strict_solver = roi_calc.roi_score_strict_solver;
            ri.roi_score_lenient_solver = roi_calc.roi_score_lenient_solver;
            if (roi_calc.missing_metric_reason.has_value()) {
                ri.missing_metric_reason = roi_calc.missing_metric_reason;
            } else if (!summary.is_sente_solver.has_value()) {
                ri.missing_metric_reason =
                    sente_miss_reason.value_or(std::string("sente_metric_not_evaluated"));
            }
        } else {
            ri.missing_metric_reason = rules_overridden ? "rules_overridden" : "engine_error";
        }
        if (t2_opt.has_value() && t2_opt->settled && !engine_aborted) {
            ri.pv_comparability = PvComparabilitySignature{
                .comparable = true,
                .probe_signature = b.equal_evidence.has_value() ? "strict+lenient+equal" : "strict+lenient",
                .visits_cap = std::max({1U, adopted_strict->requested_max_visits,
                                        adopted_lenient->requested_max_visits}),
                .truncation_rule = "tier2_max_plies_" + std::to_string(problem.budget.tier2_max_plies),
            };
        }
        proof_sources[idx] = sc_res.classification_reason.empty()
                                 ? std::string("strict+lenient")
                                 : sc_res.classification_reason;
        {
            CandidateEvidenceRecord crec;
            crec.move = mv;
            crec.evaluated = true;
            crec.strict_probe = build_probe_adoption(*adopted_strict, mv);
            crec.lenient_probe = build_probe_adoption(*adopted_lenient, mv);
            if (b.equal_evidence.has_value()) {
                crec.equal_probe = build_probe_adoption(*b.equal_evidence, mv);
            }
            const bool blocked_by_art =
                (summary.status == LifeStatus::kUnknown) &&
                ((t2_opt.has_value() &&
                  t2_opt->unresolved_reason.find("artificial") != std::string::npos) ||
                 (sc_res.classification_reason.find("artificial") != std::string::npos) ||
                 (sc_res.seki_check_reason.find("artificial") != std::string::npos) ||
                 crec.strict_probe->top_reply_is_artificial ||
                 crec.strict_probe->effective_top_reply_is_artificial ||
                 crec.lenient_probe->top_reply_is_artificial ||
                 crec.lenient_probe->effective_top_reply_is_artificial ||
                 (crec.equal_probe.has_value() &&
                  (crec.equal_probe->top_reply_is_artificial ||
                   crec.equal_probe->effective_top_reply_is_artificial)));
            const bool sec_ignored =
                !blocked_by_art &&
                (crec.strict_probe->secondary_artificial_ignored ||
                 crec.lenient_probe->secondary_artificial_ignored ||
                 (crec.equal_probe.has_value() && crec.equal_probe->secondary_artificial_ignored));
            crec.artificial_dependency_disposition =
                blocked_by_art ? "blocked_unresolved"
                               : (sec_ignored ? "secondary_ignored_legal_top" : "none");
            cand_evidence_by_idx[idx] = std::move(crec);
        }
        rank_inputs[idx] = std::move(ri);
        co_return Expected<void, BudgetTrackerError>{};
    };

    for (const MoveOrPass mv : tracker.legal_root_moves()) {
        if (!bundles_by_idx[mv.index].has_value()) {
            continue;
        }
        if (auto c_ok = co_await classify_and_record_bundle(
                *bundles_by_idx[mv.index], tier2_by_idx[mv.index]);
            !c_ok) {
            co_return make_post_selection_failure_result(
                StopReason::kInvalidProblemConfig,
                ErrorDetail{"status_classifier", c_ok.error().message, std::nullopt, std::nullopt});
        }
    }

    // Fallback sweep when requested by F4 trigger, budget/clock allow, and no short-circuit fired.
    const auto should_fb_res = tracker.should_trigger_fallback_sweep(
        resolved_polarity, problem.objective_mode, problem.acceptable_statuses);
    const bool need_fallback =
        !short_circuit_winner.has_value() && options_.run_fallback_sweep &&
        !engine_aborted && !st.stop_requested() &&
        should_fb_res.has_value() && *should_fb_res &&
        elapsed_ms() < problem.budget.timeout_ms;

    if (need_fallback) {
        if (tracker.remaining_total() == 0U ||
            tracker.stage_remaining(QueryBudgetStage::kFallbackSweep) == 0U) {
            if (tracker.remaining_total() > 0U &&
                tracker.stage_remaining(QueryBudgetStage::kFallbackSweep) == 0U) {
                for (const MoveOrPass mv : tracker.unchecked_candidates()) {
                    if (mv.is_pass() ||
                        (!artificial_mask.test(mv.index) && framed.roi.roi_mask.test(mv.to_coord()))) {
                        (void)tracker.set_unchecked_reason(mv, UncheckedReason::kStageQuotaExhausted);
                    }
                }
            }
            push_reason(StopReason::kBudgetExhausted);
        } else if (auto pop_ok = tracker.populate_fallback_queue(); pop_ok) {
            ScopedStagePerf fb_perf(perf ? &perf->fallback_sweep : nullptr);
            if (tracker.queued_count(QueryBudgetStage::kFallbackSweep) > 0U) {
                emit_stage(SolveStage::kFallbackSweep, tracker.used_total());
            }
            uint32_t fb_seq = 0U;
            bool fallback_budget_exhausted = false;
            while (!engine_aborted && !st.stop_requested() && !fallback_budget_exhausted &&
                   elapsed_ms() < problem.budget.timeout_ms) {
                const auto next_opt = tracker.pop_next(QueryBudgetStage::kFallbackSweep);
                if (!next_opt.has_value()) {
                    break;
                }
                const MoveOrPass mv = next_opt->move;
                if (!mv.is_pass() && (artificial_mask.test(mv.index) ||
                                      !framed.roi.roi_mask.test(mv.to_coord()))) {
                    continue;
                }

                // P1-1: Never re-run or override candidates already constrained by Tier-2 when
                // their probe pair is already complete (no new probe evidence would be gathered).
                const uint32_t min_v = problem.budget.min_candidate_visits;
                if (tier2_by_idx[mv.index].has_value() && bundles_by_idx[mv.index].has_value()) {
                    const CandidateProbeBundle& existing_b = *bundles_by_idx[mv.index];
                    const bool base_ready =
                        !IsCandidateInsufficient(
                            existing_b.strict_evidence, min_v, framed.probe(ProbeVariant::kStrict)) &&
                        !IsCandidateInsufficient(
                            existing_b.lenient_evidence, min_v, framed.probe(ProbeVariant::kLenient)) &&
                        (!existing_b.needs_equal_probe ||
                         !IsCandidateInsufficient(
                             existing_b.equal_evidence, min_v, framed.probe(ProbeVariant::kEqual)));
                    if (base_ready) {
                        continue;
                    }
                }

                // Always check 1-ply unframed F1 rule proof first.
                const auto rule_res = EvaluateCandidateMoveProof(fresh_ctx.survival_tracker, mv);
                if (rule_res.has_value() && rule_res->proven &&
                    rule_res->evidence_level == EvidenceLevel::kRuleProven) {
                    MoveEvalSummary ms;
                    ms.move = mv;
                    ms.status = rule_res->status;
                    ms.evidence_level = EvidenceLevel::kRuleProven;
                    ms.satisfies_target = RankerStatusSatisfiesObjective(
                        problem, resolved_polarity, ms.status);
                    ms.solver_facing_label =
                        RankerFormatSolverFacingLabel(ms.status, resolved_polarity);
                    ms.pv = {mv};
                    if (auto m_ok = tracker.mark_evaluated(
                            ms, CandidateEvalOrigin::kOriginalBoardRuleProof);
                        !m_ok) {
                        co_return make_post_selection_failure_result(
                            StopReason::kInvalidProblemConfig,
                            ErrorDetail{"fallback", m_ok.error().message, std::nullopt, std::nullopt});
                    }
                    CandidateProbeBundle rb;
                    rb.move = mv;
                    rb.gate_status = CandidateGateStatus::kRuleProven;
                    rb.rule_proof = *rule_res;
                    bundles_by_idx[mv.index] = rb;
                    (void)co_await classify_and_record_bundle(rb, std::nullopt);

                    const auto cur_eval = tracker.evaluated_candidates();
                    const RootShortCircuitDecision fb_sc = EvaluateRootShortCircuit(
                        problem, resolved_polarity, cur_eval, false);
                    if (fb_sc.can_short_circuit && fb_sc.goal_proving_move.has_value()) {
                        short_circuit_winner = fb_sc.goal_proving_move;
                        push_reason(StopReason::kRuleTerminated);
                        break;
                    }
                    continue;
                }

                // P1-2: Do NOT mutate `bundles_by_idx[mv]` or set `attempted_by_engine` until a
                // query for `mv` has actually been reserved and dispatched.
                bool dispatched_any_for_mv =
                    bundles_by_idx[mv.index].has_value() &&
                    bundles_by_idx[mv.index]->attempted_by_engine;
                auto get_or_create_bundle = [&]() -> CandidateProbeBundle& {
                    if (!bundles_by_idx[mv.index].has_value()) {
                        bundles_by_idx[mv.index] = CandidateProbeBundle{.move = mv};
                    }
                    return *bundles_by_idx[mv.index];
                };

                auto query_one_probe = [&](ProbeVariant pv)
                    -> boost::asio::awaitable<bool> {
                    if (engine_aborted || st.stop_requested()) {
                        if (st.stop_requested()) {
                            push_reason(StopReason::kCancelled);
                        }
                        co_return false;
                    }
                    if (elapsed_ms() >= problem.budget.timeout_ms) {
                        push_reason(StopReason::kTimeout);
                        co_return false;
                    }
                    auto res = tracker.try_reserve(QueryBudgetStage::kFallbackSweep, elapsed_ms());
                    if (!res) {
                        if (res.error().code == BudgetTrackerErrorCode::kTotalQuotaExhausted ||
                            res.error().code == BudgetTrackerErrorCode::kStageQuotaExhausted) {
                            push_reason(StopReason::kBudgetExhausted);
                            fallback_budget_exhausted = true;
                        } else if (res.error().code == BudgetTrackerErrorCode::kTimeoutExceeded) {
                            push_reason(StopReason::kTimeout);
                        }
                        co_return false;
                    }

                    const FramedProbe& fp = framed.probe(pv);
                    const uint32_t max_v = std::max(
                        problem.budget.min_candidate_visits, options_.solver_config.default_max_visits);
                    std::vector<ColoredMove> fb_wire_moves;
                    if (problem.history_origin == HistoryOrigin::kGameHistory) {
                        fb_wire_moves = fp.pre_moves;
                    }
                    fb_wire_moves.push_back(ColoredMove{
                        .color = fresh_ctx.survival_tracker.to_play(),
                        .move = mv,
                    });
                    const std::string qid =
                        "g" + std::to_string(tracker.framing_generation()) + "_fb_" +
                        ProbeVariantName(pv) + "_m" + std::to_string(mv.index) + "_r" +
                        std::to_string(res->id) + "_" + std::to_string(++fb_seq) +
                        FormatQueryBindingSuffix(max_v, fb_wire_moves);
                    auto q_built = BuildProbeKataGoQuery(
                        problem, fresh_ctx, fp, qid, max_v, options_.override_settings, mv);
                    if (!q_built) {
                        (void)tracker.release_undispatched(res->id);
                        push_reason(StopReason::kFramingUnsupported);
                        co_return false;
                    }
                    if (st.stop_requested()) {
                        (void)tracker.release_undispatched(res->id);
                        push_reason(StopReason::kCancelled);
                        co_return false;
                    }
                    if (elapsed_ms() >= problem.budget.timeout_ms) {
                        (void)tracker.release_undispatched(res->id);
                        push_reason(StopReason::kTimeout);
                        co_return false;
                    }
                    if (auto d_ok = tracker.mark_dispatched(res->id); !d_ok) {
                        co_return false;
                    }

                    CandidateProbeBundle& b = get_or_create_bundle();
                    b.attempted_by_engine = true;
                    dispatched_any_for_mv = true;

                    const uint32_t t0 = elapsed_ms();
                    struct FallbackDeadlineState {
                        boost::asio::steady_timer timer;
                        std::stop_source stop_src;
                        std::mutex mu;
                        bool exited = false;
                        explicit FallbackDeadlineState(boost::asio::any_io_executor ex) : timer(ex) {}
                    };
                    auto fb_deadline = std::make_shared<FallbackDeadlineState>(
                        co_await boost::asio::this_coro::executor);
                    std::stop_callback st_bridge(st, [fb_deadline]() noexcept {
                        fb_deadline->stop_src.request_stop();
                    });
                    struct FallbackTimerGuard {
                        std::shared_ptr<FallbackDeadlineState> state;
                        ~FallbackTimerGuard() noexcept {
                            std::lock_guard<std::mutex> lock(state->mu);
                            state->exited = true;
                            try {
                                (void)state->timer.cancel();
                            } catch (...) {
                            }
                        }
                    } fb_guard{fb_deadline};
                    if (t0 < problem.budget.timeout_ms) {
                        const uint32_t remaining = problem.budget.timeout_ms - t0;
                        fb_deadline->timer.expires_after(
                            std::chrono::milliseconds(std::max<uint32_t>(1U, remaining)));
                        fb_deadline->timer.async_wait(
                            [fb_deadline](const boost::system::error_code& ec) noexcept {
                                if (ec) {
                                    return;
                                }
                                std::lock_guard<std::mutex> lock(fb_deadline->mu);
                                if (!fb_deadline->exited) {
                                    fb_deadline->stop_src.request_stop();
                                }
                            });
                    } else {
                        fb_deadline->stop_src.request_stop();
                    }
                    const auto wall_enter = std::chrono::steady_clock::now();
                    (void)wall_enter;
                    auto analyzed = co_await engine_client_.async_analyze(
                        *q_built, fb_deadline->stop_src.get_token());
                    const uint32_t t1_ms = elapsed_ms();
                    const bool timed_out = (t1_ms >= problem.budget.timeout_ms);

                    QueryDiagnosticRecord diag;
                    diag.query_id = qid;
                    diag.stage = "fallback";
                    diag.probe_id = ProbeVariantName(pv);
                    diag.calibrated_komi = fp.komi.clamped_komi;
                    diag.elapsed_ms = (t1_ms >= t0) ? (t1_ms - t0) : 0U;

                    auto record_fb_meta = [&](std::optional<double> c_ms,
                                              std::optional<double> s_ms,
                                              std::optional<uint32_t> q_ms,
                                              std::optional<std::string> q_ms_reason) {
                        const std::string fb_reason_copy =
                            q_ms_reason.value_or(
                                q_ms.has_value() ? std::string("measured_submit_to_dispatch_ms")
                                                 : std::string("not_reported_by_engine_client"));
                        QueryExportMetadata qm;
                        qm.diagnostic = diag;
                        qm.history_path = q_built->moves;
                        qm.max_visits_requested = q_built->max_visits;
                        qm.queue_ms = q_ms;
                        qm.queue_ms_reason = std::move(q_ms_reason);
                        qm.cancel_dispatch_ms = c_ms;
                        qm.stop_confirm_ms = s_ms;
                        PopulateReferenceStateMetadata(framed, pv, qm);
                        all_query_diagnostics.push_back(diag);
                        all_query_exports.push_back(std::move(qm));
                        record_stage_perf_from_query(
                            diag,
                            "fallback",
                            "fallback_sweep",
                            q_ms,
                            fb_reason_copy);
                    };

                    if (!analyzed) {
                        const EngineError& err = analyzed.error();
                        diag.rules_overridden = (err.code == EngineErrorCode::kRulesOverridden);
                        diag.completion_reason = CompletionReasonFromEngineError(err);
                        record_fb_meta(
                            std::nullopt,
                            std::nullopt,
                            err.queue_ms,
                            err.queue_ms.has_value()
                                ? std::string("measured_submit_to_dispatch_ms")
                                : std::string("not_reported_by_engine_client"));

                        MoveEvalSummary unres;
                        unres.move = mv;
                        (void)tracker.mark_unresolved(unres, CandidateEvalOrigin::kFramedProbe, res->id);
                        (void)tracker.mark_cancelled(res->id);
                        engine_aborted = true;
                        if (err.code == EngineErrorCode::kRulesOverridden) {
                            rules_overridden = true;
                        }
                        if (!primary_error_detail.has_value() ||
                            err.code == EngineErrorCode::kRulesOverridden) {
                            primary_error_detail = MakeEngineErrorDetail(err);
                        }
                        push_reason(StopReason::kEngineError);
                        tracker.void_engine_estimates_on_engine_error();
                        co_return false;
                    }

                    const KataGoResult& kr = *analyzed;
                    diag.visits = kr.root_visits;
                    if (kr.was_cancelled) {
                        diag.completion_reason = st.stop_requested() ? "cancelled" : "timeout";
                        std::optional<double> c_ms;
                        std::optional<double> s_ms;
                        if (const auto resolved = ResolveCancelTimings(
                                qid, kr.cancel_timing, options_.query_cancel_timing_provider);
                            resolved.has_value()) {
                            c_ms = resolved->cancel_dispatch_ms;
                            s_ms = resolved->stop_confirm_ms;
                        }
                        record_fb_meta(
                            c_ms,
                            s_ms,
                            kr.queue_ms,
                            kr.queue_ms.has_value()
                                ? std::string("measured_submit_to_dispatch_ms")
                                : std::string("not_reported_by_engine_client"));
                        MoveEvalSummary unres;
                        unres.move = mv;
                        (void)tracker.mark_unresolved(unres, CandidateEvalOrigin::kFramedProbe, res->id);
                        (void)tracker.mark_cancelled(res->id);
                        push_reason(st.stop_requested() ? StopReason::kCancelled : StopReason::kTimeout);
                        co_return false;
                    }
                    if (timed_out) {
                        diag.completion_reason = "timeout";
                        record_fb_meta(
                            std::nullopt,
                            std::nullopt,
                            kr.queue_ms,
                            kr.queue_ms.has_value()
                                ? std::string("measured_submit_to_dispatch_ms")
                                : std::string("not_reported_by_engine_client"));
                        (void)tracker.mark_completed(res->id);
                        push_reason(StopReason::kTimeout);
                        co_return false;
                    }
                    diag.completion_reason = kr.no_results ? "no_results" : "converged";
                    record_fb_meta(
                        std::nullopt,
                        std::nullopt,
                        kr.queue_ms,
                        kr.queue_ms.has_value()
                            ? std::string("measured_submit_to_dispatch_ms")
                            : std::string("not_reported_by_engine_client"));
                    (void)tracker.mark_completed(res->id);
                    if (kr.no_results) {
                        co_return false;
                    }

                    ProbeSampleEvidence ev;
                    ev.probe = pv;
                    ev.from_single_step_refill = true;
                    ev.visits = kr.root_visits;
                    ev.requested_max_visits = q_built->max_visits;
                    ev.winrate_defender = kr.root_winrate_defender;
                    ev.score_lead_defender = kr.root_score_lead_defender;
                    ev.ownership_defender = kr.root_ownership_defender;
                    if (ev.ownership_defender.has_value()) {
                        const auto eval_own =
                            EvaluateTargetOwnership(fresh_ctx, mv, *ev.ownership_defender);
                        ev.target_ownership_mean = eval_own.mean;
                        ev.witness_mask_source = eval_own.source;
                    }
                    // K7/K3: Preserve raw best reply PV from fallback single-step response (no stripping).
                    ev.raw_first_reply_known = true;
                    ev.pv_inherited = false;
                    ev.inherited_from_query_id = std::nullopt;
                    ev.inherited_from_response_location = std::nullopt;
                    ev.saw_secondary_artificial = false;
                    if (!kr.move_infos.empty()) {
                        const MoveEvalInfo* best_rep = nullptr;
                        for (const MoveEvalInfo& info : kr.move_infos) {
                            if (best_rep == nullptr || info.visits > best_rep->visits ||
                                (info.visits == best_rep->visits &&
                                 (info.policy_prior > best_rep->policy_prior ||
                                  (info.policy_prior == best_rep->policy_prior &&
                                   info.move.index < best_rep->move.index)))) {
                                best_rep = &info;
                            }
                        }
                        if (best_rep != nullptr) {
                            ev.raw_first_reply = extract_child_info_first_reply(*best_rep);
                            const bool top_is_art =
                                ev.raw_first_reply.has_value() && !ev.raw_first_reply->is_pass() &&
                                artificial_mask.test(ev.raw_first_reply->to_coord());
                            if (!top_is_art) {
                                for (const MoveEvalInfo& info : kr.move_infos) {
                                    if (&info == best_rep || info.visits == 0U) {
                                        continue;
                                    }
                                    const auto rep = extract_child_info_first_reply(info);
                                    if (rep.has_value() && !rep->is_pass() &&
                                        artificial_mask.test(rep->to_coord())) {
                                        ev.saw_secondary_artificial = true;
                                        break;
                                    }
                                }
                            }
                            ev.pv = {mv};
                            std::vector<MoveOrPass> tail = best_rep->pv;
                            if (tail.empty() || tail.front() != best_rep->move) {
                                if (best_rep->move.is_valid()) {
                                    tail.insert(tail.begin(), best_rep->move);
                                }
                            }
                            ev.pv.insert(ev.pv.end(), tail.begin(), tail.end());
                        } else {
                            ev.raw_first_reply = std::nullopt;
                            ev.pv = {mv};
                        }
                    } else {
                        ev.raw_first_reply = std::nullopt;
                        const std::optional<ProbeSampleEvidence>* prev_ev =
                            (pv == ProbeVariant::kStrict)    ? &b.strict_evidence
                            : (pv == ProbeVariant::kLenient) ? &b.lenient_evidence
                                                             : &b.equal_evidence;
                        if (prev_ev->has_value() && !(*prev_ev)->pv.empty() &&
                            (*prev_ev)->pv.front() == mv) {
                            ev.pv = (*prev_ev)->pv;
                            if (extract_first_reply_from_pv(ev.pv, mv).has_value()) {
                                ev.pv_inherited = true;
                                ev.inherited_from_query_id =
                                    ((*prev_ev)->pv_inherited &&
                                     (*prev_ev)->inherited_from_query_id.has_value())
                                        ? (*prev_ev)->inherited_from_query_id
                                        : std::optional<std::string>((*prev_ev)->query_id);
                                ev.inherited_from_response_location =
                                    ((*prev_ev)->pv_inherited &&
                                     (*prev_ev)->inherited_from_response_location.has_value())
                                        ? (*prev_ev)->inherited_from_response_location
                                        : std::optional<std::string>(
                                              (*prev_ev)->from_single_step_refill
                                                  ? std::string("root_visits")
                                                  : ("move_infos[move=" + format_move_str(mv) +
                                                     "]"));
                            }
                        } else {
                            ev.pv = {mv};
                        }
                    }
                    ev.reservation_id = res->id;
                    ev.query_id = qid;
                    if (pv == ProbeVariant::kStrict) {
                        b.strict_evidence = std::move(ev);
                    } else if (pv == ProbeVariant::kLenient) {
                        b.lenient_evidence = std::move(ev);
                    } else {
                        b.equal_evidence = std::move(ev);
                    }
                    co_return true;
                };

                const CandidateProbeBundle* cur_b_ptr =
                    bundles_by_idx[mv.index].has_value() ? &(*bundles_by_idx[mv.index]) : nullptr;
                bool ok = true;
                if (cur_b_ptr == nullptr ||
                    IsCandidateInsufficient(
                        cur_b_ptr->strict_evidence, min_v, framed.probe(ProbeVariant::kStrict))) {
                    ok = co_await query_one_probe(ProbeVariant::kStrict);
                    cur_b_ptr =
                        bundles_by_idx[mv.index].has_value() ? &(*bundles_by_idx[mv.index]) : nullptr;
                }
                if (ok &&
                    (cur_b_ptr == nullptr ||
                     IsCandidateInsufficient(
                         cur_b_ptr->lenient_evidence, min_v, framed.probe(ProbeVariant::kLenient)))) {
                    ok = co_await query_one_probe(ProbeVariant::kLenient);
                    cur_b_ptr =
                        bundles_by_idx[mv.index].has_value() ? &(*bundles_by_idx[mv.index]) : nullptr;
                }
                if (ok && cur_b_ptr != nullptr &&
                    !IsCandidateInsufficient(
                        cur_b_ptr->strict_evidence, min_v, framed.probe(ProbeVariant::kStrict)) &&
                    !IsCandidateInsufficient(
                        cur_b_ptr->lenient_evidence, min_v, framed.probe(ProbeVariant::kLenient))) {
                    CandidateProbeBundle& b = *bundles_by_idx[mv.index];
                    // K11: Use strict one-way ko flip on a single shared comparable mask W.
                    const bool flipped = CheckSharedMaskKoFlip(
                        fresh_ctx,
                        mv,
                        *b.strict_evidence,
                        *b.lenient_evidence,
                        options_.solver_config,
                        framed.roi.roi_mask,
                        artificial_mask);
                    b.ko_flip_observed = flipped;
                    b.needs_equal_probe = flipped;
                    if (flipped &&
                        IsCandidateInsufficient(
                            b.equal_evidence, min_v, framed.probe(ProbeVariant::kEqual))) {
                        ok = co_await query_one_probe(ProbeVariant::kEqual);
                    }
                }

                if (!dispatched_any_for_mv) {
                    // Nothing was dispatched for `mv`: keep `mv` untouched in `unchecked_candidates`.
                    continue;
                }

                CandidateProbeBundle& b = *bundles_by_idx[mv.index];
                if (ok &&
                    !IsCandidateInsufficient(b.strict_evidence, min_v, framed.probe(ProbeVariant::kStrict)) &&
                    !IsCandidateInsufficient(b.lenient_evidence, min_v, framed.probe(ProbeVariant::kLenient)) &&
                    (!b.needs_equal_probe ||
                     !IsCandidateInsufficient(b.equal_evidence, min_v, framed.probe(ProbeVariant::kEqual)))) {
                    b.gate_status = CandidateGateStatus::kPassedEngineGate;
                    if (options_.run_tier2_verification && !engine_aborted && !st.stop_requested()) {
                        co_await maybe_run_stability_deepening(mv);
                        if (auto t2_fb_res = co_await run_tier2_for_candidates({mv}); !t2_fb_res) {
                            co_return make_post_selection_failure_result(
                                StopReason::kInvalidProblemConfig,
                                t2_fb_res.error());
                        }
                    }
                } else if (!engine_aborted) {
                    b.gate_status = CandidateGateStatus::kUnresolvedInsufficientEvidence;
                    b.unresolved_reason = "fallback_insufficient_evidence";
                    MoveEvalSummary unres;
                    unres.move = mv;
                    (void)tracker.mark_unresolved(
                        unres, CandidateEvalOrigin::kFramedProbe, PickReservationIdForBundle(b));
                } else {
                    b.gate_status = CandidateGateStatus::kUnresolvedEngineError;
                    b.unresolved_reason = rules_overridden ? "rules_overridden" : "engine_error";
                }
                (void)co_await classify_and_record_bundle(b, tier2_by_idx[mv.index]);
            }
        }
    }

    if (st.stop_requested()) {
        push_reason(StopReason::kCancelled);
    }
    if (elapsed_ms() >= problem.budget.timeout_ms) {
        push_reason(StopReason::kTimeout);
    }
    if (engine_aborted) {
        tracker.void_engine_estimates_on_engine_error();
        for (const MoveOrPass mv : tracker.legal_root_moves()) {
            auto& ri_opt = rank_inputs[mv.index];
            if (ri_opt.has_value() && ri_opt->summary.evidence_level != EvidenceLevel::kRuleProven) {
                ri_opt->summary.status = LifeStatus::kUnknown;
                ri_opt->summary.evidence_level = EvidenceLevel::kUnresolved;
                ri_opt->summary.satisfies_target = false;
                ri_opt->summary.is_sente_solver = std::nullopt;
                ri_opt->summary.roi_score_lead_solver = std::nullopt;
                ri_opt->roi_score_strict_solver = std::nullopt;
                ri_opt->roi_score_lenient_solver = std::nullopt;
                ri_opt->missing_metric_reason =
                    rules_overridden ? "rules_overridden" : "engine_error";
            }
        }
    }

    // Recompute authoritative tracker partition & finalize unchecked candidate reasons.
    const StopReason final_stop_reason = ArbitrateStopReason(
        observed_reasons,
        short_circuit_winner.has_value() ? StopReason::kRuleTerminated : StopReason::kSearchConverged);
    tracker.finalize_unchecked_reasons(final_stop_reason);

    // Sync rank_inputs with final tracker evaluated/unresolved buckets so invariants match 100%.
    std::vector<RankerCandidateInput> ranker_cands;
    for (const MoveEvalSummary& ev : tracker.evaluated_candidates()) {
        if (rank_inputs[ev.move.index].has_value() &&
            rank_inputs[ev.move.index]->summary.evidence_level == ev.evidence_level &&
            rank_inputs[ev.move.index]->summary.status == ev.status) {
            RankerCandidateInput copy = *rank_inputs[ev.move.index];
            if (short_circuit_winner.has_value() && *short_circuit_winner == ev.move) {
                copy.short_circuited_winner = true;
            }
            ranker_cands.push_back(std::move(copy));
        } else {
            RankerCandidateInput fallback_ci;
            fallback_ci.summary = ev;
            if (short_circuit_winner.has_value() && *short_circuit_winner == ev.move) {
                fallback_ci.short_circuited_winner = true;
            }
            proof_sources[ev.move.index] =
                (ev.evidence_level == EvidenceLevel::kRuleProven)
                    ? std::string("original_board_rule_proof")
                    : std::string("strict+lenient");
            ranker_cands.push_back(std::move(fallback_ci));
        }
    }
    for (const MoveEvalSummary& unres : tracker.unresolved_candidates()) {
        if (rank_inputs[unres.move.index].has_value()) {
            RankerCandidateInput copy = *rank_inputs[unres.move.index];
            copy.summary.status = LifeStatus::kUnknown;
            copy.summary.evidence_level = EvidenceLevel::kUnresolved;
            copy.summary.satisfies_target = false;
            ranker_cands.push_back(std::move(copy));
        } else {
            RankerCandidateInput fallback_ci;
            fallback_ci.summary = unres;
            fallback_ci.missing_metric_reason = "unresolved_candidate";
            proof_sources[unres.move.index] = "unresolved";
            ranker_cands.push_back(std::move(fallback_ci));
        }
    }

    RankerInput r_in;
    r_in.problem = &problem;
    r_in.resolved_polarity = resolved_polarity;
    r_in.roi_tiebreak_conflict_policy = options_.solver_config.roi_tiebreak_conflict_policy;
    r_in.suboptimal_score_gap = options_.solver_config.suboptimal_score_gap;
    r_in.root_candidates_enumerated = true;
    r_in.legal_root_candidate_count = static_cast<uint32_t>(tracker.legal_root_moves().size());
    r_in.artificial_probe_moves = artificial_mask;
    r_in.candidates = std::move(ranker_cands);
    r_in.unchecked_candidates = tracker.unchecked_candidates();

    std::optional<uint16_t> selected_diag_idx;
    SolveReport report;
    {
        ScopedStagePerf rk_perf(perf ? &perf->ranking_and_distill : nullptr);
        auto ranked_res = [&]() {
            if (options_.inject_post_selection_fault == PostSelectionFaultInjection::kRankerError) {
                return Expected<RankerResult, ErrorDetail>(tl::unexpected(
                    ErrorDetail{"ranker", "injected post-selection ranker failure", std::nullopt, std::nullopt}));
            }
            return RankCandidates(r_in);
        }();
        if (!ranked_res) {
            co_return make_post_selection_failure_result(
                StopReason::kInvalidProblemConfig,
                ranked_res.error());
        }
        RankerResult& ranked = *ranked_res;

        report.resolved_polarity = resolved_polarity;
        report.best_status = ranked.best_status;
        report.evidence_level = ranked.evidence_level;
        report.goal_proving_move = ranked.goal_proving_move;
        report.status_goal_achieved = ranked.status_goal_achieved;
        report.tiebreak_optimization_completed = ranked.tiebreak_optimization_completed;
        report.all_candidates_evaluated = ranked.all_candidates_evaluated;
        report.root_optimality_confirmed = ranked.root_optimality_confirmed;
        report.stop_reason = final_stop_reason;
        report.history_assumption = fresh_ctx.history.history_assumption;
        report.error_detail = primary_error_detail;
        report.is_sente_solver = ranked.is_sente_solver;
        report.roi_score_lead_solver = ranked.roi_score_lead_solver;
        report.best_moves = std::move(ranked.best_moves);
        report.unresolved_moves = std::move(ranked.unresolved_moves);
        report.budget_stats = tracker.export_budget_stats(elapsed_ms());

        // Independent ledger partition invariant check (F4 / T4.1 contract).
        if (options_.inject_post_selection_fault == PostSelectionFaultInjection::kPartitionCheckError) {
            co_return make_post_selection_failure_result(
                StopReason::kInvalidProblemConfig,
                ErrorDetail{
                    "candidate_partition",
                    "injected post-selection candidate partition check failure",
                    std::nullopt,
                    std::nullopt});
        }
        if (auto inv_ok = VerifyCandidatePartitionInvariant(
                fresh_ctx.history.history,
                report.best_moves,
                report.unresolved_moves,
                report.budget_stats.unchecked_candidates,
                artificial_mask,
                report.all_candidates_evaluated);
            !inv_ok) {
            co_return make_post_selection_failure_result(
                StopReason::kInvalidProblemConfig,
                ErrorDetail{
                    "candidate_partition",
                    inv_ok.error().message,
                    std::nullopt,
                    std::nullopt});
        }

        report.solution_sgf = DistillSolutionSgf(TreeDistillerInput{
            .problem = &problem,
            .ctx = &fresh_ctx,
            .resolved_polarity = resolved_polarity,
            .best_status = report.best_status,
            .evidence_level = report.evidence_level,
            .goal_proving_move = report.goal_proving_move,
            .status_goal_achieved = report.status_goal_achieved,
            .root_optimality_confirmed = report.root_optimality_confirmed,
            .stop_reason = report.stop_reason,
            .artificial_probe_moves = artificial_mask,
            .best_moves = report.best_moves,
            .unresolved_moves = report.unresolved_moves,
            .tier2_branches = all_tier2_branches,
        });

        FlywheelRecordInput fw;
        fw.problem = &problem;
        fw.problem_id = problem_id;
        fw.input_sha256 = input_sha;
        fw.manifest_sha256 = manifest_sha;
        fw.resolved_polarity = report.resolved_polarity;
        fw.goal_proving_move = report.goal_proving_move;
        fw.status_goal_achieved = report.status_goal_achieved;
        fw.tiebreak_optimization_completed = report.tiebreak_optimization_completed;
        fw.all_candidates_evaluated = report.all_candidates_evaluated;
        fw.root_optimality_confirmed = report.root_optimality_confirmed;
        fw.stop_reason = report.stop_reason;
        fw.history_assumption = report.history_assumption;
        fw.framing_error = report.framing_error;
        fw.entered_move_selection = tracker.entered_move_selection();
        fw.root_candidates_enumerated = true;
        fw.legal_root_candidate_count = static_cast<uint32_t>(tracker.legal_root_moves().size());
        fw.tier2_branches = all_tier2_branches;
        fw.query_diagnostics = all_query_diagnostics;

        if (!report.best_moves.empty()) {
            const uint16_t top_idx = report.best_moves[0].move.index;
            selected_diag_idx = top_idx;
            if (ko_diags_by_idx[top_idx].involved) {
                fw.ko_diagnostic = ko_diags_by_idx[top_idx];
            } else {
                for (const MoveEvalSummary& bm : report.best_moves) {
                    if (ko_diags_by_idx[bm.move.index].involved) {
                        fw.ko_diagnostic = ko_diags_by_idx[bm.move.index];
                        selected_diag_idx = bm.move.index;
                        break;
                    }
                }
            }
        } else if (!report.unresolved_moves.empty()) {
            selected_diag_idx = report.unresolved_moves[0].move.index;
            for (const MoveEvalSummary& um : report.unresolved_moves) {
                if (ko_diags_by_idx[um.move.index].involved) {
                    fw.ko_diagnostic = ko_diags_by_idx[um.move.index];
                    selected_diag_idx = um.move.index;
                    break;
                }
            }
        }
        fw.candidate_sources.reserve(ranked.candidate_records.size());
        for (const RankedCandidateMetadata& cm : ranked.candidate_records) {
            const uint16_t idx = cm.summary.move.index;
            fw.candidate_sources.push_back(CandidateTraceSource{
                .metadata = cm,
                .proof_or_probe_source = proof_sources[idx],
                .visits_strict = strict_visits_arr[idx],
                .visits_lenient = lenient_visits_arr[idx],
                .visits_equal = equal_visits_arr[idx],
            });
        }
        report.flywheel_record = BuildFlywheelTrajectoryRecord(fw);
    }

    SolverTrajectoryExportContext export_ctx;
    export_ctx.input_sha256 = input_sha;
    export_ctx.manifest_sha256 = manifest_sha;
    export_ctx.entered_move_selection = tracker.entered_move_selection();
    if (selected_diag_idx.has_value()) {
        export_ctx.seki_check_result = seki_res_by_idx[*selected_diag_idx];
        export_ctx.seki_check_reason = seki_reason_by_idx[*selected_diag_idx];
        export_ctx.ko_reason = ko_reasons_by_idx[*selected_diag_idx];
        export_ctx.ko_answered_branch_id = ko_ans_branch_ids[*selected_diag_idx];
        export_ctx.ko_answered_settled_points = ko_ans_points[*selected_diag_idx];
        export_ctx.ko_ignored_branch_id = ko_ign_branch_ids[*selected_diag_idx];
        export_ctx.ko_ignored_settled_points = ko_ign_points[*selected_diag_idx];
    }
    export_ctx.unchecked_entries = tracker.unchecked_entries();
    export_ctx.query_exports = std::move(all_query_exports);

    if (perf != nullptr) {
        perf->tt_hits = shared_tt.hits();
        perf->tt_misses = shared_tt.misses();
        flush_candidate_evidence();
    }

    co_return finish_with_completed(std::move(report), tracker.used_total(), std::move(export_ctx));
}

} // namespace tsumego::v1
