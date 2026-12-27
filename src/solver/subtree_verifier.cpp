#include "solver/subtree_verifier.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>

#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/this_coro.hpp>

#include "common/board_state.hpp"
#include "common/zobrist.hpp"
#include "solver/tree_distiller.hpp"

namespace tsumego::v1 {
namespace {

constexpr uint64_t SplitMix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27U)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31U);
}

void HashMix(uint64_t& acc, uint64_t value) noexcept {
    acc = SplitMix64(acc ^ value);
}

double NormalizeZero(double v) noexcept {
    return (v == 0.0) ? 0.0 : v;
}

uint64_t DoubleBits(double v) noexcept {
    return std::bit_cast<uint64_t>(NormalizeZero(v));
}

void HashMixMask(uint64_t& acc, const BitMask361& raw_mask) noexcept {
    const BitMask361 clean = SanitizeMask(raw_mask);
    for (uint64_t word : clean.words) {
        HashMix(acc, word);
    }
}

const char* ProbeIdString(ProbeVariant variant) noexcept {
    switch (variant) {
        case ProbeVariant::kStrict:  return "strict";
        case ProbeVariant::kLenient: return "lenient";
        case ProbeVariant::kEqual:   return "equal";
    }
    return "strict";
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

void FillAllowMovesList(const BitMask361& mask, std::vector<MoveOrPass>& out) {
    out.clear();
    ForEachPoint(mask, [&](uint16_t idx) {
        out.push_back(MoveOrPass{idx});
    });
    out.push_back(MoveOrPass::pass());
}

MoveEvalSummary MakeUnresolvedMoveSummary(MoveOrPass mv) {
    MoveEvalSummary s;
    s.move = mv;
    s.status = LifeStatus::kUnknown;
    s.evidence_level = EvidenceLevel::kUnresolved;
    s.satisfies_target = false;
    return s;
}

template <typename Fn>
auto AwaitAllRange(std::size_t begin, std::size_t end, Fn& make_task)
    -> boost::asio::awaitable<std::vector<typename decltype(make_task(begin))::value_type>> {
    using ValueType = typename decltype(make_task(begin))::value_type;
    if (begin >= end) {
        co_return std::vector<ValueType>{};
    }
    if (end - begin == 1U) {
        std::vector<ValueType> single;
        single.reserve(1U);
        single.push_back(co_await make_task(begin));
        co_return single;
    }
    const std::size_t mid = begin + (end - begin) / 2U;
    using boost::asio::experimental::awaitable_operators::operator&&;
    auto [left, right] = co_await (
        AwaitAllRange(begin, mid, make_task) &&
        AwaitAllRange(mid, end, make_task));
    left.reserve(left.size() + right.size());
    for (auto& item : right) {
        left.push_back(std::move(item));
    }
    co_return left;
}

struct LocalProbeEval {
    bool sufficient = false;
    bool missing_or_low_visits = false;
    bool komi_disabled = false;
    bool ko_flip = false;
    bool probe_conflict = false;
    bool gray_zone = false;
    LifeStatus status = LifeStatus::kUnknown;
    std::optional<double> strict_mean;
    std::optional<double> lenient_mean;
    std::optional<double> equal_mean;
    std::string reason;
};

bool IsSampleSufficient(
    const ProbeSampleEvidence& ev,
    uint32_t min_visits,
    const FramedProbe& probe) noexcept {
    return probe.komi.probe_qualitative_enabled &&
           ev.visits >= min_visits &&
           ev.ownership_defender.has_value() &&
           ev.target_ownership_mean.has_value() && std::isfinite(*ev.target_ownership_mean);
}

LocalProbeEval EvaluateLocalProbePair(
    const SolverConfig& cfg,
    uint32_t min_visits,
    const FramedProbeSet& framed,
    const std::optional<ProbeSampleEvidence>& strict_ev,
    const std::optional<ProbeSampleEvidence>& lenient_ev,
    const std::optional<ProbeSampleEvidence>& equal_ev) {
    LocalProbeEval out;
    if (!framed.probe(ProbeVariant::kStrict).komi.probe_qualitative_enabled ||
        !framed.probe(ProbeVariant::kLenient).komi.probe_qualitative_enabled) {
        out.komi_disabled = true;
        out.reason = "probe_qualitative_disabled_by_komi_clamp";
        return out;
    }
    if (!strict_ev.has_value() ||
        !IsSampleSufficient(*strict_ev, min_visits, framed.probe(ProbeVariant::kStrict)) ||
        !lenient_ev.has_value() ||
        !IsSampleSufficient(*lenient_ev, min_visits, framed.probe(ProbeVariant::kLenient))) {
        out.missing_or_low_visits = true;
        out.reason = "tier2_probe_insufficient_visits_or_ownership";
        return out;
    }

    const double s_mean = *strict_ev->target_ownership_mean;
    const double l_mean = *lenient_ev->target_ownership_mean;
    out.strict_mean = s_mean;
    out.lenient_mean = l_mean;

    out.ko_flip = (s_mean <= cfg.theta_ko_dead && l_mean >= cfg.theta_ko_alive);
    if (out.ko_flip) {
        if (!framed.probe(ProbeVariant::kEqual).komi.probe_qualitative_enabled) {
            out.komi_disabled = true;
            out.reason = "equal_probe_disabled_by_komi_clamp";
            return out;
        }
        if (!equal_ev.has_value() ||
            !IsSampleSufficient(*equal_ev, min_visits, framed.probe(ProbeVariant::kEqual))) {
            out.missing_or_low_visits = true;
            out.reason = "tier2_equal_probe_insufficient";
            return out;
        }
        const double e_mean = *equal_ev->target_ownership_mean;
        out.equal_mean = e_mean;
        out.sufficient = true;
        if (e_mean >= cfg.theta_ko_alive) {
            out.status = LifeStatus::kDefenderFavorableKo;
        } else if (e_mean <= cfg.theta_ko_dead) {
            out.status = LifeStatus::kDefenderUnfavorableKo;
        } else {
            out.gray_zone = true;
            out.status = LifeStatus::kUnknown;
            out.reason = "equal_probe_ambiguous";
        }
        return out;
    }

    out.sufficient = true;
    const bool both_alive_band =
        (s_mean >= cfg.theta_ko_alive && l_mean >= cfg.theta_ko_alive);
    const bool both_dead_band =
        (s_mean <= cfg.theta_ko_dead && l_mean <= cfg.theta_ko_dead);

    if (both_alive_band) {
        if (std::abs(s_mean - l_mean) >= cfg.probe_stability_max_diff) {
            out.probe_conflict = true;
            out.status = LifeStatus::kUnknown;
            out.reason = "probe_stability_diff_exceeded";
            return out;
        }
        if (s_mean >= cfg.theta_unconditional_alive &&
            l_mean >= cfg.theta_unconditional_alive) {
            out.status = LifeStatus::kUnconditionalAlive;
        } else {
            out.gray_zone = true;
            out.status = LifeStatus::kUnknown;
            out.reason = "alive_gray_zone_without_proof";
        }
        return out;
    }

    if (both_dead_band) {
        if (s_mean <= cfg.theta_unconditional_dead &&
            l_mean <= cfg.theta_unconditional_dead) {
            out.status = LifeStatus::kDead;
        } else {
            out.gray_zone = true;
            out.status = LifeStatus::kUnknown;
            out.reason = "dead_gray_zone";
        }
        return out;
    }

    out.probe_conflict = true;
    out.status = LifeStatus::kUnknown;
    out.reason = "probe_divergence_conflict";
    return out;
}

bool IsBoardTacticalCriticalMove(
    const SurvivalTracker& node_tracker,
    const BoardTopology& topo,
    const SurvivalSnapshot& snap,
    MoveOrPass mv) noexcept {
    if (mv.is_pass()) {
        return false;
    }
    const Coord c = mv.to_coord();
    const uint16_t idx = mv.index;
    const Color mover = node_tracker.to_play();
    const Color opp = OppositeColor(mover);

    const auto& board = node_tracker.board();
    if (board.simple_ko_point.has_value() && *board.simple_ko_point == c) {
        return false;
    }

    const std::array<int, 4> dr{-1, 1, 0, 0};
    const std::array<int, 4> dc{0, 0, -1, 1};
    BitMask361 witness_mask = SanitizeMask(snap.active_witness_stones);
    if (witness_mask.empty()) {
        witness_mask = SanitizeMask(node_tracker.target().target_zone);
    }

    for (std::size_t d = 0; d < 4U; ++d) {
        const int nr = static_cast<int>(c.row) + dr[d];
        const int nc = static_cast<int>(c.col) + dc[d];
        if (nr < 0 || nr >= static_cast<int>(kDefaultBoardSize) ||
            nc < 0 || nc >= static_cast<int>(kDefaultBoardSize)) {
            continue;
        }
        const Coord adj{static_cast<uint8_t>(nr), static_cast<uint8_t>(nc)};
        const ChainTopology* ch = topo.chain_at(adj);
        if (ch == nullptr) {
            continue;
        }
        if (ch->color == opp && ch->liberty_count == 1U) {
            return true; // Direct capture (including ko capture / saving target / refuting via capture)
        }
        if (ch->color == opp && ch->liberty_count == 2U &&
            !(SanitizeMask(ch->stones) & witness_mask).empty()) {
            return true; // Puts target/witness chain into atari
        }
        if (ch->color == mover && ch->liberty_count <= 2U &&
            !(SanitizeMask(ch->stones) & witness_mask).empty()) {
            return true; // Saves or extends a 1-2 liberty witness chain
        }
        if (board.simple_ko_point.has_value()) {
            const int kr = static_cast<int>(board.simple_ko_point->row);
            const int kc = static_cast<int>(board.simple_ko_point->col);
            if (std::abs(nr - kr) + std::abs(nc - kc) == 1) {
                return true; // Direct ko threat/connect around active simple ko
            }
        }
    }

    const EmptyRegionTopology* region = topo.empty_region_at(idx);
    if (region != nullptr && !region->is_open_exterior && region->point_count <= 6U) {
        const BitMask361 bordering =
            SanitizeMask(region->bordering_black_stones | region->bordering_white_stones);
        if (!(bordering & witness_mask).empty()) {
            return true; // Eye shape / nakade / vital point bordering witness stones
        }
    }
    return false;
}

struct SubtreeNodeOwnershipEval {
    std::optional<double> mean;
    BitMask361 mask;
    WitnessMaskSource source = WitnessMaskSource::kEmpty;
};

SubtreeNodeOwnershipEval EvaluateSubtreeNodeOwnership(
    const SurvivalTracker& node_tracker,
    const std::array<float, kBoardIntersections>& ownership_defender) noexcept {
    SubtreeNodeOwnershipEval out;
    if (node_tracker.target().survival_semantics == SurvivalSemantics::kKeepOriginalChain) {
        out.mask = SanitizeMask(node_tracker.target().original_target_stones);
        if (!out.mask.empty()) {
            out.source = WitnessMaskSource::kOriginalTargetStones;
        }
    } else {
        const SurvivalSnapshot snap = node_tracker.snapshot();
        out.mask = SanitizeMask(snap.attributed_zone_witness_stones);
        if (!out.mask.empty()) {
            out.source = WitnessMaskSource::kLiveInZoneNodeWitness;
        } else {
            out.mask = SanitizeMask(node_tracker.target().target_zone);
            if (!out.mask.empty()) {
                out.source = WitnessMaskSource::kTargetZoneDeathFallback;
            }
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

struct EffectiveWitnessDomain {
    WitnessMaskSource source = WitnessMaskSource::kEmpty;
    BitMask361 mask;
};

EffectiveWitnessDomain ResolveEffectiveWitnessDomain(
    const SurvivalTracker& node_tracker,
    const ProbeSampleEvidence& ev) noexcept {
    EffectiveWitnessDomain dom;
    SubtreeNodeOwnershipEval node_eval;
    if (ev.ownership_defender.has_value()) {
        node_eval = EvaluateSubtreeNodeOwnership(node_tracker, *ev.ownership_defender);
    } else if (node_tracker.target().survival_semantics == SurvivalSemantics::kKeepOriginalChain) {
        node_eval.mask = SanitizeMask(node_tracker.target().original_target_stones);
        node_eval.source = node_eval.mask.empty() ? WitnessMaskSource::kEmpty
                                                  : WitnessMaskSource::kOriginalTargetStones;
    } else {
        const SurvivalSnapshot snap = node_tracker.snapshot();
        node_eval.mask = SanitizeMask(snap.attributed_zone_witness_stones);
        if (!node_eval.mask.empty()) {
            node_eval.source = WitnessMaskSource::kLiveInZoneNodeWitness;
        } else {
            node_eval.mask = SanitizeMask(node_tracker.target().target_zone);
            node_eval.source = node_eval.mask.empty() ? WitnessMaskSource::kEmpty
                                                      : WitnessMaskSource::kTargetZoneDeathFallback;
        }
    }
    dom.source = (ev.witness_mask_source != WitnessMaskSource::kEmpty)
                     ? ev.witness_mask_source
                     : node_eval.source;
    dom.mask = (dom.source == WitnessMaskSource::kTargetZoneDeathFallback)
                   ? SanitizeMask(node_tracker.target().target_zone)
                   : node_eval.mask;
    return dom;
}

enum class PvReplyInspectionKind : uint8_t {
    kNone                 = 0,
    kLegalInRoi           = 1,
    kExternalOrArtificial = 2,
    kIllegalOrPsk         = 3,
};

struct PvReplyInspection {
    PvReplyInspectionKind kind = PvReplyInspectionKind::kNone;
    std::optional<MoveOrPass> move;
};

PvReplyInspection InspectNextPvReply(
    const SurvivalTracker& node_tracker,
    MoveOrPass root_cand,
    uint32_t reached_plies,
    const BitMask361& clean_roi,
    const BitMask361& artificial_mask,
    const std::optional<ProbeSampleEvidence>& ev) noexcept {
    if (!ev.has_value() || ev->pv.empty()) {
        return {};
    }
    std::size_t idx = 0U;
    if (reached_plies == 0U && ev->pv.front() == root_cand) {
        idx = 1U;
    }
    if (idx >= ev->pv.size()) {
        return {};
    }
    const MoveOrPass mv = ev->pv[idx];
    if (!mv.is_valid()) {
        return {PvReplyInspectionKind::kIllegalOrPsk, mv};
    }
    if (!mv.is_pass() && (artificial_mask.test(mv.to_coord()) || !clean_roi.test(mv.to_coord()))) {
        return {PvReplyInspectionKind::kExternalOrArtificial, mv};
    }
    if (!node_tracker.is_legal(mv)) {
        return {PvReplyInspectionKind::kIllegalOrPsk, mv};
    }
    return {PvReplyInspectionKind::kLegalInRoi, mv};
}

bool DoesUpperBoundExcludeGoal(
    const TsumegoProblem& problem,
    ProblemPolarity resolved_polarity,
    uint8_t upper_rank) noexcept {
    if (problem.objective_mode != QueryObjectiveMode::kFindSatisfyingMove) {
        const auto lowest = TheoreticalLowestDefinedStatus(resolved_polarity);
        const uint8_t lowest_rank =
            lowest.has_value() ? StatusRank(*lowest, resolved_polarity, problem.preference_order) : 1U;
        return upper_rank <= lowest_rank;
    }
    for (const LifeStatus st : {LifeStatus::kUnconditionalAlive,
                                LifeStatus::kDefenderFavorableKo,
                                LifeStatus::kSeki,
                                LifeStatus::kDefenderUnfavorableKo,
                                LifeStatus::kDead}) {
        if ((problem.acceptable_statuses & ToStatusBit(st)) != 0U &&
            StatusRank(st, resolved_polarity, problem.preference_order) <= upper_rank) {
            return false;
        }
    }
    return true;
}

struct SubtreeNodeOutcome {
    bool settled = false;
    bool refuted = false;
    bool is_upper_bound_only = false;
    std::optional<LifeStatus> upper_bound_status;
    bool deep_rule_witness_seen = false;
    bool rule_proven_at_deep_node = false;
    bool engine_error_aborted = false;
    LifeStatus status = LifeStatus::kUnknown;
    uint32_t max_reached_plies = 0;
    uint32_t max_explored_plies = 0;
    Tier2BranchStopReason branch_stop_reason = Tier2BranchStopReason::kSettled;
    std::vector<ColoredMove> best_line;
    std::optional<uint64_t> last_valid_reservation_id;
    std::string unresolved_reason;
};

} // namespace

uint8_t StatusRank(
    LifeStatus status,
    ProblemPolarity resolved_polarity,
    LifePreferenceOrder preference_order) noexcept {
    if (status == LifeStatus::kUnknown) {
        return 0U;
    }
    if (resolved_polarity == ProblemPolarity::kLive) {
        if (preference_order == LifePreferenceOrder::kSekiOverKo) {
            switch (status) {
                case LifeStatus::kUnconditionalAlive:    return 5U;
                case LifeStatus::kSeki:                  return 4U;
                case LifeStatus::kDefenderFavorableKo:   return 3U;
                case LifeStatus::kDefenderUnfavorableKo: return 2U;
                case LifeStatus::kDead:                  return 1U;
                case LifeStatus::kUnknown:               return 0U;
            }
        } else {
            switch (status) {
                case LifeStatus::kUnconditionalAlive:    return 5U;
                case LifeStatus::kDefenderFavorableKo:   return 4U;
                case LifeStatus::kSeki:                  return 3U;
                case LifeStatus::kDefenderUnfavorableKo: return 2U;
                case LifeStatus::kDead:                  return 1U;
                case LifeStatus::kUnknown:               return 0U;
            }
        }
    } else if (resolved_polarity == ProblemPolarity::kKill) {
        // Reversal of defender ordering after applying preference_order:
        // kFavorableKoOverSeki defender: Alive(5) > FavKo(4) > Seki(3) > UnfavKo(2) > Dead(1)
        //   => attacker: Dead(5) > UnfavKo(4) > Seki(3) > FavKo(2) > Alive(1)
        // kSekiOverKo defender:          Alive(5) > Seki(4) > FavKo(3) > UnfavKo(2) > Dead(1)
        //   => attacker: Dead(5) > UnfavKo(4) > FavKo(3) > Seki(2) > Alive(1)
        if (preference_order == LifePreferenceOrder::kSekiOverKo) {
            switch (status) {
                case LifeStatus::kDead:                  return 5U;
                case LifeStatus::kDefenderUnfavorableKo: return 4U;
                case LifeStatus::kDefenderFavorableKo:   return 3U;
                case LifeStatus::kSeki:                  return 2U;
                case LifeStatus::kUnconditionalAlive:    return 1U;
                case LifeStatus::kUnknown:               return 0U;
            }
        } else {
            switch (status) {
                case LifeStatus::kDead:                  return 5U;
                case LifeStatus::kDefenderUnfavorableKo: return 4U;
                case LifeStatus::kSeki:                  return 3U;
                case LifeStatus::kDefenderFavorableKo:   return 2U;
                case LifeStatus::kUnconditionalAlive:    return 1U;
                case LifeStatus::kUnknown:               return 0U;
            }
        }
    }
    return 0U;
}

bool DoesStatusSatisfyGoal(
    const TsumegoProblem& problem,
    ProblemPolarity resolved_polarity,
    LifeStatus status) noexcept {
    if (status == LifeStatus::kUnknown) {
        return false;
    }
    if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        if (problem.acceptable_statuses == 0U ||
            (problem.acceptable_statuses & ~kValidDefinedStatusMask) != 0U) {
            return false;
        }
        return (problem.acceptable_statuses & ToStatusBit(status)) != 0U;
    }
    const auto best = TheoreticalBestDefinedStatus(resolved_polarity);
    if (!best.has_value()) {
        return false;
    }
    return status == *best;
}

RootShortCircuitDecision EvaluateRootShortCircuit(
    const TsumegoProblem& problem,
    ProblemPolarity resolved_polarity,
    std::span<const MoveEvalSummary> evaluated_candidates,
    bool tiebreak_optimization_completed,
    bool all_higher_statuses_strictly_excluded) noexcept {
    RootShortCircuitDecision decision;
    decision.tiebreak_optimization_completed =
        problem.optimize_sente_and_score ? tiebreak_optimization_completed : false;

    if (resolved_polarity != ProblemPolarity::kLive &&
        resolved_polarity != ProblemPolarity::kKill) {
        return decision;
    }

    if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        if (problem.acceptable_statuses == 0U ||
            (problem.acceptable_statuses & ~kValidDefinedStatusMask) != 0U) {
            return decision;
        }
    }

    const auto theoretical_best = TheoreticalBestDefinedStatus(resolved_polarity);
    if (!theoretical_best.has_value()) {
        return decision;
    }

    std::optional<MoveEvalSummary> best_prover;
    for (const MoveEvalSummary& cand : evaluated_candidates) {
        if (cand.evidence_level != EvidenceLevel::kRuleProven ||
            cand.status == LifeStatus::kUnknown) {
            continue;
        }

        const bool proves_goal =
            (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove)
                ? DoesStatusSatisfyGoal(problem, resolved_polarity, cand.status)
                : (cand.status == *theoretical_best || all_higher_statuses_strictly_excluded);
        if (!proves_goal) {
            continue;
        }

        if (!best_prover.has_value()) {
            best_prover = cand;
            continue;
        }
        const uint8_t cand_rank =
            StatusRank(cand.status, resolved_polarity, problem.preference_order);
        const uint8_t cur_rank =
            StatusRank(best_prover->status, resolved_polarity, problem.preference_order);
        if (cand_rank > cur_rank ||
            (cand_rank == cur_rank && cand.move.index < best_prover->move.index)) {
            best_prover = cand;
        }
    }

    if (best_prover.has_value()) {
        decision.status_goal_achieved = true;
        decision.goal_proving_move = best_prover->move;
        decision.can_short_circuit =
            !problem.optimize_sente_and_score || decision.tiebreak_optimization_completed;
    }
    return decision;
}

std::optional<Tier2TTEntry> Tier2TranspositionTable::lookup(
    const Tier2TTKey& key,
    uint32_t required_remaining_plies,
    uint32_t required_max_replies_per_ply,
    std::span<const MoveOrPass> required_replies,
    const Tier2TTLookupConstraint& constraint) noexcept {
    const auto it = entries_.find(key);
    if (it == entries_.end()) {
        ++misses_;
        return std::nullopt;
    }
    const Tier2TTEntry& entry = it->second;
    if (entry.is_upper_bound_only && !constraint.allow_upper_bound) {
        ++misses_;
        return std::nullopt;
    }
    if (!entry.is_exact_terminal && !entry.is_upper_bound_only &&
        entry.searched_remaining_plies < required_remaining_plies) {
        ++misses_;
        return std::nullopt;
    }
    if (entry.max_relative_plies > required_remaining_plies) {
        ++misses_;
        return std::nullopt;
    }
    if (entry.width_truncated &&
        entry.searched_max_replies_per_ply < required_max_replies_per_ply) {
        ++misses_;
        return std::nullopt;
    }
    if (!entry.is_direct_rule_proof) {
        if (constraint.caller_pv_blocks_tt_hit) {
            ++misses_;
            return std::nullopt;
        }
        // R1-2: Strict per-probe caller provenance equality prevents borrowing a settled
        // cached conclusion when either side dropped below sufficiency or switched source.
        if (entry.strict_from_caller_input != constraint.supplied_strict_sufficient ||
            entry.lenient_from_caller_input != constraint.supplied_lenient_sufficient) {
            ++misses_;
            return std::nullopt;
        }
        for (const MoveOrPass req : required_replies) {
            if (!req.is_valid()) {
                continue;
            }
            const bool covered = req.is_pass()
                                     ? entry.verified_pass_reply
                                     : entry.verified_replies_mask.test(req.to_coord());
            if (!covered) {
                ++misses_;
                return std::nullopt;
            }
        }
        auto means_match = [](const std::optional<double>& cached_m,
                              const std::optional<double>& req_m) noexcept -> bool {
            if (!req_m.has_value()) {
                return true;
            }
            if (!cached_m.has_value()) {
                return false;
            }
            return NormalizeZero(*cached_m) == NormalizeZero(*req_m);
        };
        if (!means_match(entry.strict_ownership_mean, constraint.supplied_strict_mean) ||
            !means_match(entry.lenient_ownership_mean, constraint.supplied_lenient_mean)) {
            ++misses_;
            return std::nullopt;
        }
        if (constraint.supplied_strict_sufficient &&
            (entry.strict_witness_source != constraint.supplied_strict_witness_source ||
             entry.strict_witness_mask != constraint.supplied_strict_witness_mask)) {
            ++misses_;
            return std::nullopt;
        }
        if (constraint.supplied_lenient_sufficient &&
            (entry.lenient_witness_source != constraint.supplied_lenient_witness_source ||
             entry.lenient_witness_mask != constraint.supplied_lenient_witness_mask)) {
            ++misses_;
            return std::nullopt;
        }
        // R2-P0-1: Enforce equal provenance, mean, witness domain, and PV dependency/coverage
        // whenever either the cached entry OR the caller's sufficient base pair observes a ko flip.
        // When neither observes a ko flip, irrelevant caller equal evidence does not pollute hits.
        const bool ko_flip_relevant =
            entry.ko_flip_observed || constraint.supplied_observes_ko_flip;
        if (ko_flip_relevant) {
            if (!entry.ko_flip_observed || !entry.equal_ownership_mean.has_value()) {
                ++misses_;
                return std::nullopt;
            }
            if (entry.equal_from_caller_input != constraint.supplied_equal_sufficient) {
                ++misses_;
                return std::nullopt;
            }
            if (!means_match(entry.equal_ownership_mean, constraint.supplied_equal_mean)) {
                ++misses_;
                return std::nullopt;
            }
            if (constraint.supplied_equal_sufficient &&
                (entry.equal_witness_source != constraint.supplied_equal_witness_source ||
                 entry.equal_witness_mask != constraint.supplied_equal_witness_mask)) {
                ++misses_;
                return std::nullopt;
            }
            switch (constraint.supplied_equal_pv_kind) {
                case Tier2CallerPvKind::kIllegalOrPsk:
                    ++misses_;
                    return std::nullopt;
                case Tier2CallerPvKind::kExternalOrArtificial:
                    if (!constraint.node_has_simple_ko_point) {
                        ++misses_;
                        return std::nullopt;
                    }
                    break;
                case Tier2CallerPvKind::kLegalInRoi: {
                    if (!constraint.supplied_equal_pv_reply.has_value() ||
                        !constraint.supplied_equal_pv_reply->is_valid()) {
                        ++misses_;
                        return std::nullopt;
                    }
                    const MoveOrPass eq_req = *constraint.supplied_equal_pv_reply;
                    const bool covered = eq_req.is_pass()
                                             ? entry.verified_pass_reply
                                             : entry.verified_replies_mask.test(eq_req.to_coord());
                    if (!covered) {
                        ++misses_;
                        return std::nullopt;
                    }
                    break;
                }
                case Tier2CallerPvKind::kNone:
                    if (constraint.supplied_equal_pv_reply.has_value()) {
                        if (!constraint.supplied_equal_pv_reply->is_valid()) {
                            ++misses_;
                            return std::nullopt;
                        }
                        const MoveOrPass eq_req = *constraint.supplied_equal_pv_reply;
                        const bool covered =
                            eq_req.is_pass()
                                ? entry.verified_pass_reply
                                : entry.verified_replies_mask.test(eq_req.to_coord());
                        if (!covered) {
                            ++misses_;
                            return std::nullopt;
                        }
                    }
                    break;
                default:
                    ++misses_;
                    return std::nullopt;
            }
        }
    }
    ++hits_;
    return entry;
}

void Tier2TranspositionTable::store(Tier2TTKey key, Tier2TTEntry entry) {
    const auto it = entries_.find(key);
    if (it == entries_.end()) {
        entries_.emplace(std::move(key), std::move(entry));
        return;
    }
    const auto cur = it->second;
    if (entry.is_exact_terminal ||
        (!cur.is_exact_terminal &&
         ((cur.is_upper_bound_only && !entry.is_upper_bound_only) ||
          ((cur.is_upper_bound_only == entry.is_upper_bound_only) &&
           (!entry.width_truncated || cur.width_truncated) &&
           entry.searched_max_replies_per_ply >= cur.searched_max_replies_per_ply &&
           entry.searched_remaining_plies >= cur.searched_remaining_plies)))) {
        it->second = std::move(entry);
    }
}

Tier2TTKey ComputeTier2TTKey(
    const TsumegoProblem& problem,
    const SurvivalTracker& tracker,
    const FramedProbeSet& framed,
    ProbeVariant probe_variant,
    uint64_t framing_generation,
    uint32_t max_visits,
    uint32_t min_candidate_visits,
    const SolverConfig& solver_config,
    uint32_t max_replies_per_ply,
    uint32_t min_reply_visits,
    const KataGoOverrideSettings& override_settings) {
    Tier2TTKey key;
    const BoardState& board = tracker.board();
    key.black_stones = SanitizeMask(board.black_stones);
    key.white_stones = SanitizeMask(board.white_stones);
    key.to_play = tracker.to_play();
    key.simple_ko_point = board.simple_ko_point;
    key.psk_set_hash = tracker.history().psk_set_hash();
    key.superko_banned_mask = SanitizeMask(tracker.history().superko_banned_mask());
    key.unique_layout_count = tracker.history().unique_layout_count();

    const SurvivalSnapshot snap = tracker.snapshot();
    key.surviving_original_stones = SanitizeMask(snap.surviving_original_stones);
    key.active_witness_stones = SanitizeMask(snap.active_witness_stones);
    key.original_target_stones = SanitizeMask(tracker.target().original_target_stones);
    key.target_zone = SanitizeMask(tracker.target().target_zone);

    key.probe_variant = probe_variant;
    key.probe_calibrated_komis = {
        NormalizeZero(framed.probe(ProbeVariant::kStrict).komi.clamped_komi),
        NormalizeZero(framed.probe(ProbeVariant::kLenient).komi.clamped_komi),
        NormalizeZero(framed.probe(ProbeVariant::kEqual).komi.clamped_komi),
    };
    key.probe_qualitative_enabled = {
        framed.probe(ProbeVariant::kStrict).komi.probe_qualitative_enabled,
        framed.probe(ProbeVariant::kLenient).komi.probe_qualitative_enabled,
        framed.probe(ProbeVariant::kEqual).komi.probe_qualitative_enabled,
    };
    key.framing_generation = framing_generation;

    key.resolved_polarity = tracker.target().resolved_polarity;
    key.survival_semantics = tracker.target().survival_semantics;
    key.preference_order = problem.preference_order;
    key.objective_mode = problem.objective_mode;
    key.acceptable_statuses = problem.acceptable_statuses;

    key.max_visits = max_visits;
    key.min_candidate_visits = min_candidate_visits;
    key.max_replies_per_ply = max_replies_per_ply;
    key.min_reply_visits = min_reply_visits;
    key.theta_unconditional_alive = NormalizeZero(solver_config.theta_unconditional_alive);
    key.theta_unconditional_dead = NormalizeZero(solver_config.theta_unconditional_dead);
    key.theta_ko_alive = NormalizeZero(solver_config.theta_ko_alive);
    key.theta_ko_dead = NormalizeZero(solver_config.theta_ko_dead);
    key.probe_stability_max_diff = NormalizeZero(solver_config.probe_stability_max_diff);

    key.wide_root_noise = NormalizeZero(override_settings.wide_root_noise);
    if (override_settings.root_policy_temperature.has_value()) {
        key.root_policy_temperature = NormalizeZero(*override_settings.root_policy_temperature);
    }
    if (override_settings.root_fpu_reduction_max.has_value()) {
        key.root_fpu_reduction_max = NormalizeZero(*override_settings.root_fpu_reduction_max);
    }
    key.root_num_symmetries_to_sample = override_settings.root_num_symmetries_to_sample;

    uint64_t ctx_hash = 0x517cc1b727220a95ULL;
    HashMix(ctx_hash, static_cast<uint64_t>(key.unique_layout_count));
    HashMixMask(ctx_hash, key.surviving_original_stones);
    HashMixMask(ctx_hash, key.active_witness_stones);
    HashMixMask(ctx_hash, key.original_target_stones);
    HashMixMask(ctx_hash, key.target_zone);
    HashMix(ctx_hash, static_cast<uint64_t>(key.probe_variant));
    for (double k : key.probe_calibrated_komis) {
        HashMix(ctx_hash, DoubleBits(k));
    }
    for (bool enabled : key.probe_qualitative_enabled) {
        HashMix(ctx_hash, enabled ? 1ULL : 0ULL);
    }
    HashMix(ctx_hash, key.framing_generation);
    HashMix(ctx_hash, static_cast<uint64_t>(key.resolved_polarity));
    HashMix(ctx_hash, static_cast<uint64_t>(key.survival_semantics));
    HashMix(ctx_hash, static_cast<uint64_t>(key.preference_order));
    HashMix(ctx_hash, static_cast<uint64_t>(key.objective_mode));
    HashMix(ctx_hash, static_cast<uint64_t>(key.acceptable_statuses));
    HashMix(ctx_hash, static_cast<uint64_t>(key.max_visits));
    HashMix(ctx_hash, static_cast<uint64_t>(key.min_candidate_visits));
    HashMix(ctx_hash, static_cast<uint64_t>(key.max_replies_per_ply));
    HashMix(ctx_hash, static_cast<uint64_t>(key.min_reply_visits));
    HashMix(ctx_hash, DoubleBits(key.theta_unconditional_alive));
    HashMix(ctx_hash, DoubleBits(key.theta_unconditional_dead));
    HashMix(ctx_hash, DoubleBits(key.theta_ko_alive));
    HashMix(ctx_hash, DoubleBits(key.theta_ko_dead));
    HashMix(ctx_hash, DoubleBits(key.probe_stability_max_diff));
    HashMix(ctx_hash, DoubleBits(key.wide_root_noise));
    HashMix(ctx_hash, key.root_policy_temperature.has_value() ? 1ULL : 0ULL);
    if (key.root_policy_temperature.has_value()) {
        HashMix(ctx_hash, DoubleBits(*key.root_policy_temperature));
    }
    HashMix(ctx_hash, key.root_fpu_reduction_max.has_value() ? 1ULL : 0ULL);
    if (key.root_fpu_reduction_max.has_value()) {
        HashMix(ctx_hash, DoubleBits(*key.root_fpu_reduction_max));
    }
    HashMix(ctx_hash, key.root_num_symmetries_to_sample.has_value() ? 1ULL : 0ULL);
    if (key.root_num_symmetries_to_sample.has_value()) {
        HashMix(ctx_hash, static_cast<uint64_t>(*key.root_num_symmetries_to_sample));
    }

    key.tt_hash = tracker.history().tt_hash(ctx_hash);
    return key;
}

Expected<KataGoQuery, EngineError> BuildTier2ProbeKataGoQuery(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramedProbe& probe,
    std::string query_id,
    uint32_t max_visits,
    const KataGoOverrideSettings& override_settings,
    std::span<const ColoredMove> branch_moves) {
    if (query_id.empty()) {
        return tl::unexpected(EngineError{
            .code = EngineErrorCode::kProtocolError,
            .message = "Tier-2 KataGoQuery query_id must not be empty.",
        });
    }
    if (max_visits == 0U) {
        return tl::unexpected(EngineError{
            .code = EngineErrorCode::kProtocolError,
            .message = "Tier-2 KataGoQuery max_visits must be >= 1.",
            .query_id = std::move(query_id),
        });
    }

    BoardHistory check_hist = ctx.history.history;
    for (const ColoredMove& step : branch_moves) {
        if (!step.move.is_valid() || step.color != check_hist.to_play() ||
            !check_hist.is_legal(step.move)) {
            return tl::unexpected(EngineError{
                .code = EngineErrorCode::kProtocolError,
                .message = "Tier-2 branch_moves contains illegal, non-alternating, or superko move on unframed history.",
                .query_id = std::move(query_id),
            });
        }
        auto tr = check_hist.play(step);
        if (!tr) {
            return tl::unexpected(EngineError{
                .code = EngineErrorCode::kProtocolError,
                .message = tr.error().detail.reason,
                .query_id = std::move(query_id),
            });
        }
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
                .message = "kGameHistory Tier-2 probe is missing framed_history_base_board.",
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

    query.moves.insert(query.moves.end(), branch_moves.begin(), branch_moves.end());
    FillAllowMovesList(probe.allow_moves.black_coords, query.allow_moves_black);
    FillAllowMovesList(probe.allow_moves.white_coords, query.allow_moves_white);
    return query;
}

namespace {

struct OrderedTier2Replies {
    std::vector<MoveOrPass> selected;
    bool truncated_critical = false;
};

OrderedTier2Replies OrderTier2RepliesDetailed(
    const SurvivalTracker& node_tracker,
    const BitMask361& roi_mask,
    const BitMask361& artificial_probe_moves,
    std::span<const MoveEvalInfo> engine_move_infos,
    std::optional<MoveOrPass> pv_first_reply,
    std::size_t max_replies) {
    const BitMask361 clean_roi = SanitizeMask(roi_mask);
    const BitMask361 clean_artificial = SanitizeMask(artificial_probe_moves);
    auto is_eligible = [&](MoveOrPass mv) noexcept -> bool {
        if (!mv.is_valid() || !node_tracker.is_legal(mv)) {
            return false;
        }
        if (mv.is_pass()) {
            return true;
        }
        return !clean_artificial.test(mv.to_coord()) && clean_roi.test(mv.to_coord());
    };

    struct RankedReply {
        MoveOrPass move;
        uint8_t tier = 1;
        uint32_t visits = 0;
        double prior = 0.0;
    };
    std::array<std::optional<RankedReply>, QueryBudgetTracker::kCandidateSlots> slots;

    auto bump_slot = [&](MoveOrPass mv, uint8_t tier, uint32_t visits, double prior) {
        if (!is_eligible(mv)) {
            return;
        }
        const double sanitized_prior = (std::isfinite(prior) && prior >= 0.0) ? prior : 0.0;
        if (!slots[mv.index].has_value()) {
            slots[mv.index] = RankedReply{
                .move = mv,
                .tier = tier,
                .visits = visits,
                .prior = sanitized_prior,
            };
            return;
        }
        RankedReply& r = *slots[mv.index];
        r.tier = std::max(r.tier, tier);
        r.visits = std::max(r.visits, visits);
        r.prior = std::max(r.prior, sanitized_prior);
    };

    std::optional<MoveOrPass> best_engine_pv;
    uint32_t best_engine_visits = 0;
    for (const MoveEvalInfo& info : engine_move_infos) {
        if (!is_eligible(info.move)) {
            continue;
        }
        bump_slot(info.move, 1U, info.visits, info.policy_prior);
        if (!best_engine_pv.has_value() ||
            info.visits > best_engine_visits ||
            (info.visits == best_engine_visits && info.move.index < best_engine_pv->index)) {
            best_engine_pv = info.move;
            best_engine_visits = info.visits;
        }
    }

    if (pv_first_reply.has_value() && is_eligible(*pv_first_reply)) {
        bump_slot(*pv_first_reply, 3U, 0U, 0.0);
    } else if (best_engine_pv.has_value() && best_engine_visits > 0U) {
        bump_slot(*best_engine_pv, 3U, 0U, 0.0);
    }

    const auto topo = AnalyzeBoardTopology(node_tracker.board());
    const SurvivalSnapshot snap = node_tracker.snapshot();
    if (topo.has_value()) {
        for (const MoveOrPass mv : node_tracker.history().legal_moves()) {
            if (!is_eligible(mv)) {
                continue;
            }
            if (IsBoardTacticalCriticalMove(node_tracker, *topo, snap, mv)) {
                bump_slot(mv, 2U, 0U, 0.0);
            }
        }
    }

    std::vector<RankedReply> ranked;
    for (const auto& s : slots) {
        if (s.has_value()) {
            ranked.push_back(*s);
        }
    }
    std::sort(ranked.begin(), ranked.end(), [](const RankedReply& lhs, const RankedReply& rhs) {
        if (lhs.tier != rhs.tier) {
            return lhs.tier > rhs.tier;
        }
        if (lhs.visits != rhs.visits) {
            return lhs.visits > rhs.visits;
        }
        if (lhs.prior != rhs.prior) {
            return lhs.prior > rhs.prior;
        }
        return lhs.move.index < rhs.move.index;
    });

    OrderedTier2Replies out;
    const std::size_t limit = std::min(max_replies, ranked.size());
    out.selected.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        out.selected.push_back(ranked[i].move);
    }
    out.truncated_critical = ranked.size() > out.selected.size();
    return out;
}

} // namespace

std::vector<MoveOrPass> OrderTier2Replies(
    const SurvivalTracker& node_tracker,
    const BitMask361& roi_mask,
    const BitMask361& artificial_probe_moves,
    std::span<const MoveEvalInfo> engine_move_infos,
    std::optional<MoveOrPass> pv_first_reply,
    std::size_t max_replies) {
    return OrderTier2RepliesDetailed(
               node_tracker,
               roi_mask,
               artificial_probe_moves,
               engine_move_infos,
               pv_first_reply,
               max_replies)
        .selected;
}

boost::asio::awaitable<Expected<Tier2VerificationResult, BudgetTrackerError>>
RunTier2SubtreeVerification(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramedProbeSet& framed,
    QueryBudgetTracker& tracker,
    IKataGoClient& engine_client,
    std::span<const Tier2CandidateInput> candidates,
    const Tier2VerificationOptions& options,
    std::stop_token stop_token,
    Tier2TranspositionTable* shared_tt) {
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

    for (const Tier2CandidateInput& inp : candidates) {
        if (!inp.prior_summary.has_value()) {
            continue;
        }
        const MoveEvalSummary& sum = *inp.prior_summary;
        if (sum.move != inp.root_candidate) {
            co_return tl::unexpected(BudgetTrackerError{
                .code = BudgetTrackerErrorCode::kInvalidCandidateSummary,
                .message = "Tier2CandidateInput::prior_summary.move does not match root_candidate.",
                .offending_move = inp.root_candidate,
            });
        }
        if (sum.evidence_level == EvidenceLevel::kRuleProven) {
            const auto proof =
                EvaluateCandidateMoveProof(ctx.survival_tracker, inp.root_candidate);
            if (!proof.has_value() || !proof->proven || proof->status != sum.status) {
                co_return tl::unexpected(BudgetTrackerError{
                    .code = BudgetTrackerErrorCode::kInvalidEvidenceForOrigin,
                    .message = "Tier2CandidateInput::prior_summary claims kRuleProven not backed by unframed original-board proof.",
                    .offending_move = inp.root_candidate,
                });
            }
        } else if (sum.evidence_level == EvidenceLevel::kEngineEstimated &&
                   sum.status == LifeStatus::kUnknown) {
            co_return tl::unexpected(BudgetTrackerError{
                .code = BudgetTrackerErrorCode::kInvalidCandidateSummary,
                .message = "kEngineEstimated prior_summary cannot have kUnknown status.",
                .offending_move = inp.root_candidate,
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
    const uint32_t max_plies = tracker.config().tier2_max_plies;
    const ProblemPolarity resolved_polarity = ctx.target.resolved_polarity;
    const Color solver_color =
        (resolved_polarity == ProblemPolarity::kLive) ? ctx.target.defender_color
                                                      : ctx.target.attacker_color;
    const BitMask361 clean_roi = SanitizeMask(framed.roi.roi_mask);
    const BitMask361 artificial_mask = ExtractArtificialProbeMoves(framed);

    struct DeadlineState {
        boost::asio::steady_timer timer;
        std::stop_source stop_source;
        std::atomic<bool> deadline_expired{false};
        std::atomic<bool> engine_error_abort{false};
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
            self->timer.expires_after(
                std::chrono::milliseconds(std::max<uint32_t>(1U, remaining_ms)));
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

    std::stop_source or_stop_source;
    std::stop_callback ext_cancel_bridge(stop_token, [deadline_state]() noexcept {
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

    Tier2TranspositionTable local_tt;
    Tier2TranspositionTable* tt_ptr = (shared_tt != nullptr) ? shared_tt : &local_tt;
    const uint64_t initial_tt_hits = tt_ptr->hits();
    const uint64_t initial_tt_misses = tt_ptr->misses();

    Tier2VerificationResult result;
    result.tiebreak_optimization_completed =
        problem.optimize_sente_and_score ? options.tiebreak_optimization_completed : false;

    auto push_stop_reason = [&](StopReason reason) {
        if (std::find(result.observed_stop_reasons.begin(),
                      result.observed_stop_reasons.end(),
                      reason) == result.observed_stop_reasons.end()) {
            result.observed_stop_reasons.push_back(reason);
        }
    };

    std::atomic<uint64_t> query_seq{0};
    auto make_query_id = [&](MoveOrPass root_cand,
                             ProbeVariant pv,
                             uint32_t ply,
                             uint64_t res_id,
                             uint32_t max_visits,
                             std::span<const ColoredMove> full_moves) {
        const uint64_t seq = query_seq.fetch_add(1U, std::memory_order_relaxed) + 1U;
        return "g" + std::to_string(tracker.framing_generation()) +
               "_t2_" + ProbeIdString(pv) +
               "_c" + std::to_string(root_cand.index) +
               "_p" + std::to_string(ply) +
               "_s" + std::to_string(seq) +
               "_r" + std::to_string(res_id) +
               FormatQueryBindingSuffix(max_visits, full_moves);
    };

    std::optional<uint64_t> last_valid_res_id;

    // Query helper returning both ProbeSampleEvidence AND full engine MoveEvalInfo list for Tier-2 reply ordering.
    struct QueryFullOutput {
        std::optional<ProbeSampleEvidence> evidence;
        std::vector<MoveEvalInfo> move_infos;
        Tier2BranchStopReason stop_reason = Tier2BranchStopReason::kSettled;
    };

    auto execute_tier2_probe_with_infos =
        [&](MoveOrPass root_cand,
            uint32_t ply,
            const SurvivalTracker& node_tracker,
            std::span<const ColoredMove> branch_moves,
            ProbeVariant pv,
            std::stop_token branch_stop_token,
            std::optional<BudgetTrackerError>& fatal_err)
            -> boost::asio::awaitable<QueryFullOutput> {
        const FramedProbe& probe = framed.probe(pv);
        if (!probe.komi.probe_qualitative_enabled) {
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kInsufficientEvidence};
        }
        if (result.engine_path_aborted) {
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
        }
        if (stop_token.stop_requested()) {
            push_stop_reason(StopReason::kCancelled);
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kCancelled};
        }
        if (branch_stop_token.stop_requested() || or_stop_source.stop_requested()) {
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kCancelled};
        }
        const uint32_t now_ms = elapsed_ms();
        if (has_timed_out(now_ms)) {
            push_stop_reason(StopReason::kTimeout);
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kTimeout};
        }

        auto res = tracker.try_reserve(QueryBudgetStage::kTier2, now_ms);
        if (!res) {
            if (res.error().code == BudgetTrackerErrorCode::kTimeoutExceeded) {
                push_stop_reason(StopReason::kTimeout);
                co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kTimeout};
            }
            if (res.error().code == BudgetTrackerErrorCode::kTotalQuotaExhausted ||
                res.error().code == BudgetTrackerErrorCode::kStageQuotaExhausted) {
                push_stop_reason(StopReason::kBudgetExhausted);
                co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kBudgetExhausted};
            }
            fatal_err = std::move(res.error());
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
        }

        std::vector<ColoredMove> wire_moves;
        if (problem.history_origin == HistoryOrigin::kGameHistory) {
            wire_moves = probe.pre_moves;
        }
        wire_moves.insert(wire_moves.end(), branch_moves.begin(), branch_moves.end());
        auto query = BuildTier2ProbeKataGoQuery(
            problem,
            ctx,
            probe,
            make_query_id(
                root_cand,
                pv,
                ply,
                res->id,
                options.solver_config.default_max_visits,
                wire_moves),
            options.solver_config.default_max_visits,
            options.override_settings,
            branch_moves);
        if (!query) {
            (void)tracker.release_undispatched(res->id);
            result.engine_path_aborted = true;
            deadline_state->engine_error_abort.store(true, std::memory_order_release);
            deadline_state->stop_source.request_stop();
            result.error_detail = MakeEngineErrorDetail(query.error());
            push_stop_reason(StopReason::kEngineError);
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
        }

        if (stop_token.stop_requested()) {
            (void)tracker.release_undispatched(res->id);
            push_stop_reason(StopReason::kCancelled);
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kCancelled};
        }
        if (branch_stop_token.stop_requested() || or_stop_source.stop_requested()) {
            (void)tracker.release_undispatched(res->id);
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kCancelled};
        }
        if (has_timed_out(elapsed_ms())) {
            (void)tracker.release_undispatched(res->id);
            push_stop_reason(StopReason::kTimeout);
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kTimeout};
        }

        auto disp_ok = tracker.mark_dispatched(res->id);
        if (!disp_ok) {
            fatal_err = std::move(disp_ok.error());
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
        }

        std::stop_source combined_stop;
        const std::stop_token d_tok = deadline_state->stop_source.get_token();
        std::stop_callback cb_d(d_tok, [&combined_stop]() noexcept {
            combined_stop.request_stop();
        });
        std::stop_callback cb_b(branch_stop_token, [&combined_stop]() noexcept {
            combined_stop.request_stop();
        });
        const std::stop_token or_tok = or_stop_source.get_token();
        std::stop_callback cb_or(or_tok, [&combined_stop]() noexcept {
            combined_stop.request_stop();
        });
        if (d_tok.stop_requested() || branch_stop_token.stop_requested() || or_tok.stop_requested()) {
            combined_stop.request_stop();
        }

        const uint32_t q_start = elapsed_ms();
        auto analyzed = co_await engine_client.async_analyze(*query, combined_stop.get_token());
        const uint32_t q_end = elapsed_ms();
        const bool timed_out_on_arrival = has_timed_out(q_end);

        QueryDiagnosticRecord diag;
        diag.query_id = query->query_id;
        diag.stage = "tier2";
        diag.probe_id = "tier2_" + std::string(ProbeIdString(pv));
        diag.calibrated_komi = static_cast<double>(query->calibrated_komi);
        diag.elapsed_ms = (q_end >= q_start) ? (q_end - q_start) : 0U;

        if (!analyzed.has_value()) {
            const EngineError& err = analyzed.error();
            diag.rules_overridden = (err.code == EngineErrorCode::kRulesOverridden);
            diag.completion_reason = CompletionReasonFromEngineError(err);
            result.query_diagnostics.push_back(std::move(diag));

            auto unres_ok = tracker.mark_unresolved(
                MakeUnresolvedMoveSummary(root_cand),
                CandidateEvalOrigin::kFramedProbe,
                res->id);
            if (!unres_ok) {
                fatal_err = std::move(unres_ok.error());
                co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
            }
            auto cancel_ok = tracker.mark_cancelled(res->id);
            if (!cancel_ok) {
                fatal_err = std::move(cancel_ok.error());
                co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
            }

            result.engine_path_aborted = true;
            deadline_state->engine_error_abort.store(true, std::memory_order_release);
            deadline_state->stop_source.request_stop();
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
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
        }

        const KataGoResult& kr = *analyzed;
        diag.visits = kr.root_visits;

        if (kr.was_cancelled) {
            if (stop_token.stop_requested()) {
                diag.completion_reason = "cancelled";
                push_stop_reason(StopReason::kCancelled);
            } else if (or_stop_source.stop_requested() || result.short_circuit_triggered) {
                diag.completion_reason = "cancelled_by_short_circuit";
            } else if (branch_stop_token.stop_requested()) {
                diag.completion_reason = "cancelled_by_and_refutation";
            } else if (timed_out_on_arrival) {
                diag.completion_reason = "timeout";
                push_stop_reason(StopReason::kTimeout);
            } else if (deadline_state->engine_error_abort.load(std::memory_order_acquire)) {
                diag.completion_reason = "cancelled_by_sibling_error";
            } else {
                diag.completion_reason = "cancelled";
                push_stop_reason(StopReason::kCancelled);
            }
            result.query_diagnostics.push_back(std::move(diag));

            auto unres_ok = tracker.mark_unresolved(
                MakeUnresolvedMoveSummary(root_cand),
                CandidateEvalOrigin::kFramedProbe,
                res->id);
            if (!unres_ok) {
                fatal_err = std::move(unres_ok.error());
                co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
            }
            auto cancel_ok = tracker.mark_cancelled(res->id);
            if (!cancel_ok) {
                fatal_err = std::move(cancel_ok.error());
                co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
            }
            co_return QueryFullOutput{
                .stop_reason = (timed_out_on_arrival && !stop_token.stop_requested() &&
                                !or_stop_source.stop_requested() &&
                                !branch_stop_token.stop_requested())
                                   ? Tier2BranchStopReason::kTimeout
                                   : Tier2BranchStopReason::kCancelled,
            };
        }

        if (timed_out_on_arrival) {
            diag.completion_reason = "timeout_late_response";
            result.query_diagnostics.push_back(std::move(diag));
            auto comp_ok = tracker.mark_completed(res->id);
            if (!comp_ok) {
                fatal_err = std::move(comp_ok.error());
                co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
            }
            last_valid_res_id = res->id;
            push_stop_reason(StopReason::kTimeout);
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kTimeout};
        }

        diag.completion_reason = kr.no_results ? "no_results" : "converged";
        result.query_diagnostics.push_back(std::move(diag));

        auto comp_ok = tracker.mark_completed(res->id);
        if (!comp_ok) {
            fatal_err = std::move(comp_ok.error());
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kEngineError};
        }
        last_valid_res_id = res->id;

        if (kr.no_results) {
            co_return QueryFullOutput{.stop_reason = Tier2BranchStopReason::kInsufficientEvidence};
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
            const auto node_eval =
                EvaluateSubtreeNodeOwnership(node_tracker, *ev.ownership_defender);
            ev.target_ownership_mean = node_eval.mean;
            ev.witness_mask_source = node_eval.source;
        }
        ev.raw_first_reply_known = true;
        ev.pv_inherited = false;
        ev.inherited_from_query_id = std::nullopt;
        ev.inherited_from_response_location = std::nullopt;
        ev.saw_secondary_artificial = false;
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
                if (best_reply->move.is_valid()) {
                    ev.raw_first_reply = best_reply->move;
                } else if (!best_reply->pv.empty() && best_reply->pv.front().is_valid()) {
                    ev.raw_first_reply = best_reply->pv.front();
                }
                std::vector<MoveOrPass> tail = best_reply->pv;
                if (tail.empty() || tail.front() != best_reply->move) {
                    if (best_reply->move.is_valid()) {
                        tail.insert(tail.begin(), best_reply->move);
                    }
                }
                ev.pv = std::move(tail);
            }
        }
        ev.reservation_id = res->id;
        ev.query_id = query->query_id;

        QueryFullOutput out;
        out.evidence = std::move(ev);
        out.move_infos = kr.move_infos;
        out.stop_reason = Tier2BranchStopReason::kSettled;
        co_return out;
    };

    const auto lowest_defined_status = TheoreticalLowestDefinedStatus(resolved_polarity);
    const uint8_t lowest_rank =
        lowest_defined_status.has_value()
            ? StatusRank(*lowest_defined_status, resolved_polarity, problem.preference_order)
            : 1U;
    const auto highest_defined_status = TheoreticalBestDefinedStatus(resolved_polarity);
    const uint8_t highest_rank =
        highest_defined_status.has_value()
            ? StatusRank(*highest_defined_status, resolved_polarity, problem.preference_order)
            : 5U;

    std::function<boost::asio::awaitable<SubtreeNodeOutcome>(
        MoveOrPass,
        uint32_t,
        SurvivalTracker,
        std::vector<ColoredMove>,
        std::optional<ProbeSampleEvidence>,
        std::optional<ProbeSampleEvidence>,
        std::optional<ProbeSampleEvidence>,
        std::span<const MoveEvalInfo>,
        std::span<const MoveOrPass>,
        std::stop_token,
        std::optional<BudgetTrackerError>&)>
        expand_subtree;

    expand_subtree =
        [&](MoveOrPass root_cand,
            uint32_t reached_plies,
            SurvivalTracker node_tracker,
            std::vector<ColoredMove> branch_moves,
            std::optional<ProbeSampleEvidence> pre_strict,
            std::optional<ProbeSampleEvidence> pre_lenient,
            std::optional<ProbeSampleEvidence> pre_equal,
            std::span<const MoveEvalInfo> root_extra_infos,
            std::span<const MoveOrPass> root_extra_required,
            std::stop_token branch_stop_token,
            std::optional<BudgetTrackerError>& fatal_err)
            -> boost::asio::awaitable<SubtreeNodeOutcome> {
        SubtreeNodeOutcome out;
        out.max_reached_plies = reached_plies;
        out.max_explored_plies = reached_plies;
        out.best_line = branch_moves;

        auto fill_tt_depth_and_line = [&](Tier2TTEntry& entry) {
            entry.max_relative_plies =
                (out.max_explored_plies >= reached_plies)
                    ? (out.max_explored_plies - reached_plies)
                    : 0U;
            entry.best_line = out.best_line;
            entry.best_line_suffix.clear();
            if (out.best_line.size() > branch_moves.size()) {
                entry.best_line_suffix.assign(
                    out.best_line.begin() + static_cast<std::ptrdiff_t>(branch_moves.size()),
                    out.best_line.end());
            }
        };

        auto seed_valid_res_id = [&](const std::optional<ProbeSampleEvidence>& ev) {
            if (out.last_valid_reservation_id.has_value() || !ev.has_value() ||
                ev->reservation_id == 0U) {
                return;
            }
            const auto r_opt = tracker.reservation(ev->reservation_id);
            if (r_opt.has_value() &&
                r_opt->framing_generation == tracker.framing_generation() &&
                (r_opt->state == ReservationState::kDispatched ||
                 r_opt->state == ReservationState::kCompleted)) {
                out.last_valid_reservation_id = ev->reservation_id;
            }
        };
        seed_valid_res_id(pre_strict);
        seed_valid_res_id(pre_lenient);

        if (result.engine_path_aborted) {
            out.engine_error_aborted = true;
            out.branch_stop_reason = Tier2BranchStopReason::kEngineError;
            out.unresolved_reason = result.rules_overridden ? "rules_overridden" : "engine_error";
            co_return out;
        }
        if (stop_token.stop_requested()) {
            push_stop_reason(StopReason::kCancelled);
            out.branch_stop_reason = Tier2BranchStopReason::kCancelled;
            out.unresolved_reason = "cancelled";
            co_return out;
        }
        if (branch_stop_token.stop_requested() || or_stop_source.stop_requested()) {
            out.branch_stop_reason = Tier2BranchStopReason::kCancelled;
            out.unresolved_reason =
                or_stop_source.stop_requested() ? "cancelled_by_short_circuit"
                                                : "cancelled_by_and_refutation";
            co_return out;
        }
        if (has_timed_out(elapsed_ms())) {
            push_stop_reason(StopReason::kTimeout);
            out.branch_stop_reason = Tier2BranchStopReason::kTimeout;
            out.unresolved_reason = "timeout";
            co_return out;
        }

        // Deep unframed rule check (reached_plies >= 1 ONLY; NEVER promotes root candidate to kRuleProven).
        if (reached_plies >= 1U) {
            const auto proof = EvaluateOriginalBoardProof(node_tracker);
            if (proof.has_value() && proof->proven) {
                out.settled = true;
                out.deep_rule_witness_seen = true;
                out.rule_proven_at_deep_node = true;
                out.status = proof->status;
                out.branch_stop_reason = Tier2BranchStopReason::kSettled;

                const Tier2TTKey tt_key = ComputeTier2TTKey(
                    problem,
                    node_tracker,
                    framed,
                    ProbeVariant::kStrict,
                    tracker.framing_generation(),
                    options.solver_config.default_max_visits,
                    min_visits,
                    options.solver_config,
                    options.max_replies_per_ply,
                    options.min_reply_visits,
                    options.override_settings);
                Tier2TTEntry entry;
                entry.status = out.status;
                entry.max_evidence_level = EvidenceLevel::kEngineEstimated;
                entry.settled = true;
                entry.deep_rule_witness_seen = true;
                entry.is_direct_rule_proof = true;
                entry.is_exact_terminal = true;
                entry.searched_remaining_plies =
                    (max_plies > reached_plies) ? (max_plies - reached_plies) : 0U;
                entry.searched_max_replies_per_ply = options.max_replies_per_ply;
                entry.branch_stop_reason = Tier2BranchStopReason::kSettled;
                fill_tt_depth_and_line(entry);
                tt_ptr->store(tt_key, std::move(entry));
                co_return out;
            }
        }

        const uint32_t remaining_plies =
            (max_plies > reached_plies) ? (max_plies - reached_plies) : 0U;

        const Tier2TTKey tt_key = ComputeTier2TTKey(
            problem,
            node_tracker,
            framed,
            ProbeVariant::kStrict,
            tracker.framing_generation(),
            options.solver_config.default_max_visits,
            min_visits,
            options.solver_config,
            options.max_replies_per_ply,
            options.min_reply_visits,
            options.override_settings);
        const bool pre_strict_sufficient =
            pre_strict.has_value() &&
            IsSampleSufficient(*pre_strict, min_visits, framed.probe(ProbeVariant::kStrict));
        const bool pre_lenient_sufficient =
            pre_lenient.has_value() &&
            IsSampleSufficient(*pre_lenient, min_visits, framed.probe(ProbeVariant::kLenient));
        const bool pre_equal_sufficient =
            pre_equal.has_value() &&
            IsSampleSufficient(*pre_equal, min_visits, framed.probe(ProbeVariant::kEqual));

        Tier2TTLookupConstraint tt_constraint;
        tt_constraint.supplied_strict_sufficient = pre_strict_sufficient;
        tt_constraint.supplied_lenient_sufficient = pre_lenient_sufficient;
        tt_constraint.supplied_equal_sufficient = pre_equal_sufficient;
        if (pre_strict_sufficient) {
            tt_constraint.supplied_strict_mean = *pre_strict->target_ownership_mean;
            const EffectiveWitnessDomain s_dom =
                ResolveEffectiveWitnessDomain(node_tracker, *pre_strict);
            tt_constraint.supplied_strict_witness_source = s_dom.source;
            tt_constraint.supplied_strict_witness_mask = s_dom.mask;
        }
        if (pre_lenient_sufficient) {
            tt_constraint.supplied_lenient_mean = *pre_lenient->target_ownership_mean;
            const EffectiveWitnessDomain l_dom =
                ResolveEffectiveWitnessDomain(node_tracker, *pre_lenient);
            tt_constraint.supplied_lenient_witness_source = l_dom.source;
            tt_constraint.supplied_lenient_witness_mask = l_dom.mask;
        }
        if (pre_equal_sufficient) {
            tt_constraint.supplied_equal_mean = *pre_equal->target_ownership_mean;
            const EffectiveWitnessDomain e_dom =
                ResolveEffectiveWitnessDomain(node_tracker, *pre_equal);
            tt_constraint.supplied_equal_witness_source = e_dom.source;
            tt_constraint.supplied_equal_witness_mask = e_dom.mask;
        }
        if (pre_strict_sufficient && pre_lenient_sufficient &&
            CheckSharedMaskKoFlip(
                ctx,
                (reached_plies == 0U) ? root_cand : branch_moves.back().move,
                *pre_strict,
                *pre_lenient,
                options.solver_config,
                clean_roi,
                artificial_mask)) {
            tt_constraint.supplied_observes_ko_flip = true;
        }
        tt_constraint.node_has_simple_ko_point = node_tracker.board().simple_ko_point.has_value();
        tt_constraint.allow_upper_bound = false;

        std::vector<MoveOrPass> required_replies;
        auto inspect_and_register_caller_pv = [&](const std::optional<ProbeSampleEvidence>& ev) {
            const PvReplyInspection insp = InspectNextPvReply(
                node_tracker, root_cand, reached_plies, clean_roi, artificial_mask, ev);
            if (insp.kind == PvReplyInspectionKind::kLegalInRoi && insp.move.has_value()) {
                if (std::find(required_replies.begin(), required_replies.end(), *insp.move) ==
                    required_replies.end()) {
                    required_replies.push_back(*insp.move);
                }
            } else if (insp.kind == PvReplyInspectionKind::kIllegalOrPsk) {
                tt_constraint.caller_pv_blocks_tt_hit = true;
            } else if (insp.kind == PvReplyInspectionKind::kExternalOrArtificial) {
                if (!(tt_constraint.supplied_observes_ko_flip &&
                      tt_constraint.node_has_simple_ko_point)) {
                    tt_constraint.caller_pv_blocks_tt_hit = true;
                }
            }
        };
        if (pre_strict_sufficient) {
            inspect_and_register_caller_pv(pre_strict);
        }
        if (pre_lenient_sufficient) {
            inspect_and_register_caller_pv(pre_lenient);
        }
        // R2-P0-1: Independently classify sufficient caller equal PV regardless of whether
        // both base probes are already sufficient. Lookup enforces it iff entry or caller
        // observes a ko flip, avoiding non-ko pollution while closing partial-base gaps.
        if (pre_equal_sufficient) {
            const PvReplyInspection eq_insp = InspectNextPvReply(
                node_tracker, root_cand, reached_plies, clean_roi, artificial_mask, pre_equal);
            switch (eq_insp.kind) {
                case PvReplyInspectionKind::kNone:
                    tt_constraint.supplied_equal_pv_kind = Tier2CallerPvKind::kNone;
                    break;
                case PvReplyInspectionKind::kLegalInRoi:
                    tt_constraint.supplied_equal_pv_kind = Tier2CallerPvKind::kLegalInRoi;
                    tt_constraint.supplied_equal_pv_reply = eq_insp.move;
                    break;
                case PvReplyInspectionKind::kIllegalOrPsk:
                    tt_constraint.supplied_equal_pv_kind = Tier2CallerPvKind::kIllegalOrPsk;
                    break;
                case PvReplyInspectionKind::kExternalOrArtificial:
                    tt_constraint.supplied_equal_pv_kind =
                        Tier2CallerPvKind::kExternalOrArtificial;
                    break;
            }
        }
        auto push_extra_req = [&](MoveOrPass req_mv) {
            if (!req_mv.is_valid() || !node_tracker.is_legal(req_mv)) {
                return;
            }
            if (!req_mv.is_pass() &&
                (artificial_mask.test(req_mv.to_coord()) || !clean_roi.test(req_mv.to_coord()))) {
                return;
            }
            if (std::find(required_replies.begin(), required_replies.end(), req_mv) ==
                required_replies.end()) {
                required_replies.push_back(req_mv);
            }
        };
        for (const MoveOrPass mv : root_extra_required) {
            push_extra_req(mv);
        }
        for (const MoveEvalInfo& info : root_extra_infos) {
            if (info.visits >= options.min_reply_visits) {
                push_extra_req(info.move);
            }
        }
        if (const auto cached = tt_ptr->lookup(
                tt_key,
                remaining_plies,
                options.max_replies_per_ply,
                required_replies,
                tt_constraint);
            cached.has_value()) {
            out.settled = cached->settled;
            out.refuted = cached->refuted;
            out.is_upper_bound_only = cached->is_upper_bound_only;
            out.upper_bound_status = cached->upper_bound_status;
            out.deep_rule_witness_seen = cached->deep_rule_witness_seen;
            out.rule_proven_at_deep_node = cached->is_direct_rule_proof;
            out.status = cached->status;
            out.branch_stop_reason = cached->branch_stop_reason;
            out.max_explored_plies = reached_plies + cached->max_relative_plies;
            out.max_reached_plies = out.max_explored_plies;
            if (!cached->best_line_suffix.empty()) {
                out.best_line = branch_moves;
                out.best_line.insert(
                    out.best_line.end(),
                    cached->best_line_suffix.begin(),
                    cached->best_line_suffix.end());
            } else if (!cached->best_line.empty()) {
                out.best_line = cached->best_line;
            }
            co_return out;
        }

        std::optional<ProbeSampleEvidence> strict_ev = std::move(pre_strict);
        std::optional<ProbeSampleEvidence> lenient_ev = std::move(pre_lenient);
        std::optional<ProbeSampleEvidence> equal_ev = std::move(pre_equal);
        std::vector<MoveEvalInfo> strict_infos;
        std::vector<MoveEvalInfo> lenient_infos;
        std::vector<MoveEvalInfo> equal_infos;

        if (!strict_ev.has_value() ||
            !IsSampleSufficient(*strict_ev, min_visits, framed.probe(ProbeVariant::kStrict))) {
            auto q_out = co_await execute_tier2_probe_with_infos(
                root_cand,
                reached_plies,
                node_tracker,
                branch_moves,
                ProbeVariant::kStrict,
                branch_stop_token,
                fatal_err);
            if (fatal_err.has_value()) {
                co_return out;
            }
            if (q_out.stop_reason != Tier2BranchStopReason::kSettled) {
                out.branch_stop_reason = q_out.stop_reason;
                out.engine_error_aborted = (q_out.stop_reason == Tier2BranchStopReason::kEngineError);
                out.unresolved_reason = "tier2_strict_aborted";
                co_return out;
            }
            strict_ev = std::move(q_out.evidence);
            strict_infos = std::move(q_out.move_infos);
            if (strict_ev.has_value()) {
                out.last_valid_reservation_id = strict_ev->reservation_id;
            }
        }

        if (!lenient_ev.has_value() ||
            !IsSampleSufficient(*lenient_ev, min_visits, framed.probe(ProbeVariant::kLenient))) {
            auto q_out = co_await execute_tier2_probe_with_infos(
                root_cand,
                reached_plies,
                node_tracker,
                branch_moves,
                ProbeVariant::kLenient,
                branch_stop_token,
                fatal_err);
            if (fatal_err.has_value()) {
                co_return out;
            }
            if (q_out.stop_reason != Tier2BranchStopReason::kSettled) {
                out.branch_stop_reason = q_out.stop_reason;
                out.engine_error_aborted = (q_out.stop_reason == Tier2BranchStopReason::kEngineError);
                out.unresolved_reason = "tier2_lenient_aborted";
                co_return out;
            }
            lenient_ev = std::move(q_out.evidence);
            lenient_infos = std::move(q_out.move_infos);
            if (lenient_ev.has_value() && !out.last_valid_reservation_id.has_value()) {
                out.last_valid_reservation_id = lenient_ev->reservation_id;
            }
        }

        const bool strict_has_flip_val =
            strict_ev.has_value() && strict_ev->target_ownership_mean.has_value() &&
            *strict_ev->target_ownership_mean <= options.solver_config.theta_ko_dead;
        const bool lenient_has_flip_val =
            lenient_ev.has_value() && lenient_ev->target_ownership_mean.has_value() &&
            *lenient_ev->target_ownership_mean >= options.solver_config.theta_ko_alive;
        if (strict_ev.has_value() && lenient_ev.has_value() &&
            (strict_has_flip_val && lenient_has_flip_val) &&
            (node_tracker.target().survival_semantics == SurvivalSemantics::kKeepOriginalChain ||
             strict_ev->witness_mask_source != WitnessMaskSource::kTargetZoneDeathFallback) &&
            (!equal_ev.has_value() ||
             !IsSampleSufficient(*equal_ev, min_visits, framed.probe(ProbeVariant::kEqual)))) {
            if (!tracker.ko_flip_observed() && strict_ev->reservation_id != 0U) {
                auto flip_ok = tracker.mark_ko_flip_observed(strict_ev->reservation_id);
                if (!flip_ok) {
                    fatal_err = std::move(flip_ok.error());
                    co_return out;
                }
            }
            auto q_out = co_await execute_tier2_probe_with_infos(
                root_cand,
                reached_plies,
                node_tracker,
                branch_moves,
                ProbeVariant::kEqual,
                branch_stop_token,
                fatal_err);
            if (fatal_err.has_value()) {
                co_return out;
            }
            if (q_out.stop_reason != Tier2BranchStopReason::kSettled) {
                out.branch_stop_reason = q_out.stop_reason;
                out.engine_error_aborted = (q_out.stop_reason == Tier2BranchStopReason::kEngineError);
                out.unresolved_reason = "tier2_equal_aborted";
                co_return out;
            }
            equal_ev = std::move(q_out.evidence);
            equal_infos = std::move(q_out.move_infos);
            if (equal_ev.has_value() && !out.last_valid_reservation_id.has_value()) {
                out.last_valid_reservation_id = equal_ev->reservation_id;
            }
        }

        const LocalProbeEval local_eval = EvaluateLocalProbePair(
            options.solver_config,
            min_visits,
            framed,
            strict_ev,
            lenient_ev,
            equal_ev);

        if (local_eval.komi_disabled || local_eval.missing_or_low_visits) {
            out.settled = false;
            out.status = LifeStatus::kUnknown;
            out.branch_stop_reason = Tier2BranchStopReason::kInsufficientEvidence;
            out.unresolved_reason = local_eval.reason;
            co_return out;
        }

        // K11: empty zone witness fallback may ONLY confirm death (<= theta_unconditional_dead).
        const EffectiveWitnessDomain strict_eff_dom =
            strict_ev.has_value() ? ResolveEffectiveWitnessDomain(node_tracker, *strict_ev)
                                  : EffectiveWitnessDomain{};
        const EffectiveWitnessDomain lenient_eff_dom =
            lenient_ev.has_value() ? ResolveEffectiveWitnessDomain(node_tracker, *lenient_ev)
                                   : EffectiveWitnessDomain{};
        const EffectiveWitnessDomain equal_eff_dom =
            equal_ev.has_value() ? ResolveEffectiveWitnessDomain(node_tracker, *equal_ev)
                                 : EffectiveWitnessDomain{};
        if (node_tracker.target().survival_semantics == SurvivalSemantics::kLiveInZone &&
            (strict_eff_dom.source == WitnessMaskSource::kTargetZoneDeathFallback ||
             lenient_eff_dom.source == WitnessMaskSource::kTargetZoneDeathFallback)) {
            if (local_eval.status != LifeStatus::kDead) {
                out.settled = false;
                out.status = LifeStatus::kUnknown;
                out.branch_stop_reason = Tier2BranchStopReason::kInsufficientEvidence;
                out.unresolved_reason = "empty_zone_witness_cannot_classify_alive_or_ko";
                co_return out;
            }
        }

        auto fill_tt_local_evidence = [&](Tier2TTEntry& entry) {
            entry.ko_flip_observed = local_eval.ko_flip;
            entry.strict_ownership_mean = local_eval.strict_mean;
            entry.lenient_ownership_mean = local_eval.lenient_mean;
            entry.equal_ownership_mean = local_eval.equal_mean;
            entry.strict_from_caller_input = pre_strict_sufficient;
            entry.lenient_from_caller_input = pre_lenient_sufficient;
            entry.equal_from_caller_input = pre_equal_sufficient;
            entry.strict_witness_source = strict_eff_dom.source;
            entry.lenient_witness_source = lenient_eff_dom.source;
            entry.equal_witness_source = equal_eff_dom.source;
            entry.strict_witness_mask = strict_eff_dom.mask;
            entry.lenient_witness_mask = lenient_eff_dom.mask;
            entry.equal_witness_mask = equal_eff_dom.mask;
        };

        // Merge move_infos from strict, lenient, and (when ko flip observed) equal to determine critical replies.
        std::vector<MoveEvalInfo> merged_infos = std::move(strict_infos);
        auto merge_probe_infos = [&](const std::vector<MoveEvalInfo>& infos) {
            for (const MoveEvalInfo& info : infos) {
                auto it = std::find_if(
                    merged_infos.begin(),
                    merged_infos.end(),
                    [&](const MoveEvalInfo& existing) { return existing.move == info.move; });
                if (it == merged_infos.end()) {
                    merged_infos.push_back(info);
                } else {
                    it->visits = std::max(it->visits, info.visits);
                    it->policy_prior = std::max(it->policy_prior, info.policy_prior);
                    if (it->pv.empty() && !info.pv.empty()) {
                        it->pv = info.pv;
                    }
                }
            }
        };
        merge_probe_infos(lenient_infos);
        if (local_eval.ko_flip) {
            merge_probe_infos(equal_infos);
        }
        merge_probe_infos(
            std::vector<MoveEvalInfo>(root_extra_infos.begin(), root_extra_infos.end()));
        std::erase_if(merged_infos, [&](const MoveEvalInfo& info) {
            return info.visits < options.min_reply_visits;
        });

        const PvReplyInspection strict_pv_insp = InspectNextPvReply(
            node_tracker, root_cand, reached_plies, clean_roi, artificial_mask, strict_ev);
        const PvReplyInspection lenient_pv_insp = InspectNextPvReply(
            node_tracker, root_cand, reached_plies, clean_roi, artificial_mask, lenient_ev);
        const PvReplyInspection equal_pv_insp =
            local_eval.ko_flip
                ? InspectNextPvReply(
                      node_tracker, root_cand, reached_plies, clean_roi, artificial_mask, equal_ev)
                : PvReplyInspection{};

        // K3: Never silently drop artificial/external/illegal PV continuations and settle as a leaf.
        auto blocks_on_pv_dependency = [&](const PvReplyInspection& insp) noexcept -> bool {
            if (insp.kind == PvReplyInspectionKind::kNone ||
                insp.kind == PvReplyInspectionKind::kLegalInRoi) {
                return false;
            }
            if (insp.kind == PvReplyInspectionKind::kExternalOrArtificial &&
                local_eval.ko_flip && node_tracker.board().simple_ko_point.has_value()) {
                return false;
            }
            return true;
        };
        if (blocks_on_pv_dependency(strict_pv_insp) ||
            blocks_on_pv_dependency(lenient_pv_insp) ||
            blocks_on_pv_dependency(equal_pv_insp)) {
            out.settled = false;
            out.status = LifeStatus::kUnknown;
            out.branch_stop_reason = Tier2BranchStopReason::kInsufficientEvidence;
            out.unresolved_reason = "pv_depends_on_artificial_or_external_move";
            co_return out;
        }

        std::optional<MoveOrPass> strict_pv_reply =
            (strict_pv_insp.kind == PvReplyInspectionKind::kLegalInRoi) ? strict_pv_insp.move : std::nullopt;
        std::optional<MoveOrPass> lenient_pv_reply =
            (lenient_pv_insp.kind == PvReplyInspectionKind::kLegalInRoi) ? lenient_pv_insp.move : std::nullopt;
        std::optional<MoveOrPass> equal_pv_reply =
            (equal_pv_insp.kind == PvReplyInspectionKind::kLegalInRoi) ? equal_pv_insp.move : std::nullopt;
        std::optional<MoveOrPass> pv_hint =
            strict_pv_reply.has_value()
                ? strict_pv_reply
                : (lenient_pv_reply.has_value() ? lenient_pv_reply : equal_pv_reply);

        auto inject_pv_continuation = [&](const std::optional<MoveOrPass>& pv_mv) {
            if (!pv_mv.has_value() || !pv_mv->is_valid() || !node_tracker.is_legal(*pv_mv)) {
                return;
            }
            if (!pv_mv->is_pass() &&
                (artificial_mask.test(pv_mv->to_coord()) || !clean_roi.test(pv_mv->to_coord()))) {
                return;
            }
            const bool already_present = std::any_of(
                merged_infos.begin(),
                merged_infos.end(),
                [&](const MoveEvalInfo& info) { return info.move == *pv_mv; });
            if (!already_present) {
                MoveEvalInfo synth;
                synth.move = *pv_mv;
                synth.visits = std::max(1U, options.min_reply_visits);
                merged_infos.push_back(std::move(synth));
            }
        };
        inject_pv_continuation(strict_pv_reply);
        inject_pv_continuation(lenient_pv_reply);
        inject_pv_continuation(equal_pv_reply);
        for (const MoveOrPass extra_req : root_extra_required) {
            inject_pv_continuation(extra_req);
        }

        const OrderedTier2Replies ordered_replies = OrderTier2RepliesDetailed(
            node_tracker,
            clean_roi,
            artificial_mask,
            merged_infos,
            pv_hint,
            options.max_replies_per_ply);
        const std::vector<MoveOrPass>& replies = ordered_replies.selected;

        if (replies.empty()) {
            if (ordered_replies.truncated_critical) {
                out.settled = false;
                out.status = LifeStatus::kUnknown;
                out.branch_stop_reason = Tier2BranchStopReason::kBudgetExhausted;
                out.unresolved_reason = "width_limit_with_critical_replies_pending";

                Tier2TTEntry entry;
                entry.status = LifeStatus::kUnknown;
                entry.max_evidence_level = EvidenceLevel::kUnresolved;
                entry.settled = false;
                entry.is_exact_terminal = false;
                entry.width_truncated = true;
                entry.searched_remaining_plies = remaining_plies;
                entry.searched_max_replies_per_ply = options.max_replies_per_ply;
                entry.branch_stop_reason = Tier2BranchStopReason::kBudgetExhausted;
                fill_tt_local_evidence(entry);
                fill_tt_depth_and_line(entry);
                tt_ptr->store(tt_key, std::move(entry));
                co_return out;
            }
            if (!local_eval.probe_conflict && !local_eval.gray_zone &&
                local_eval.status != LifeStatus::kUnknown) {
                out.settled = true;
                out.status = local_eval.status;
                out.branch_stop_reason = Tier2BranchStopReason::kSettled;

                Tier2TTEntry entry;
                entry.status = out.status;
                entry.max_evidence_level = EvidenceLevel::kEngineEstimated;
                entry.settled = true;
                entry.is_exact_terminal = true;
                entry.searched_remaining_plies = remaining_plies;
                entry.searched_max_replies_per_ply = options.max_replies_per_ply;
                entry.branch_stop_reason = Tier2BranchStopReason::kSettled;
                fill_tt_local_evidence(entry);
                fill_tt_depth_and_line(entry);
                tt_ptr->store(tt_key, std::move(entry));
                co_return out;
            }
            // K2: Non-truncated leaf with probe conflict, gray zone, or unknown status is kInsufficientEvidence.
            out.settled = false;
            out.status = LifeStatus::kUnknown;
            out.branch_stop_reason = Tier2BranchStopReason::kInsufficientEvidence;
            out.unresolved_reason = local_eval.reason.empty()
                                        ? "leaf_probe_conflict_or_gray_zone"
                                        : local_eval.reason;
            co_return out;
        }

        // Depth limit check: if critical replies or probe conflict remain unverified at tier2_max_plies, stay unresolved.
        if (remaining_plies == 0U) {
            out.settled = false;
            out.status = LifeStatus::kUnknown;
            out.branch_stop_reason = Tier2BranchStopReason::kDepthLimit;
            out.unresolved_reason = local_eval.probe_conflict
                                        ? "depth_limit_with_probe_conflict"
                                        : "depth_limit_with_critical_replies_pending";

            Tier2TTEntry entry;
            entry.status = LifeStatus::kUnknown;
            entry.max_evidence_level = EvidenceLevel::kUnresolved;
            entry.settled = false;
            entry.is_exact_terminal = false;
            entry.width_truncated = ordered_replies.truncated_critical;
            entry.searched_remaining_plies = 0U;
            entry.searched_max_replies_per_ply = options.max_replies_per_ply;
            entry.branch_stop_reason = Tier2BranchStopReason::kDepthLimit;
            fill_tt_local_evidence(entry);
            fill_tt_depth_and_line(entry);
            tt_ptr->store(tt_key, std::move(entry));
            co_return out;
        }

        // Expand child replies under OR (solver turn) or AND (opponent turn).
        const bool is_or_node = (node_tracker.to_play() == solver_color);
        struct ChildLaunch {
            MoveOrPass reply_move;
            SurvivalTracker child_tracker;
            std::vector<ColoredMove> child_line;
        };
        std::vector<ChildLaunch> child_launches;
        child_launches.reserve(replies.size());
        for (const MoveOrPass rep : replies) {
            SurvivalTracker next_tracker = node_tracker;
            const Color mover = next_tracker.to_play();
            auto play_ok = next_tracker.play(ColoredMove{.color = mover, .move = rep});
            if (!play_ok) {
                continue;
            }
            std::vector<ColoredMove> next_line = branch_moves;
            next_line.push_back(ColoredMove{.color = mover, .move = rep});
            child_launches.push_back(ChildLaunch{
                .reply_move = rep,
                .child_tracker = std::move(next_tracker),
                .child_line = std::move(next_line),
            });
        }

        if (child_launches.empty()) {
            out.settled = false;
            out.status = LifeStatus::kUnknown;
            out.branch_stop_reason = Tier2BranchStopReason::kInsufficientEvidence;
            out.unresolved_reason = "no_legal_critical_replies";
            co_return out;
        }

        std::stop_source and_stop_source;
        std::stop_callback parent_to_and_cb(branch_stop_token, [&and_stop_source]() noexcept {
            and_stop_source.request_stop();
        });
        const std::stop_token effective_child_token =
            is_or_node ? branch_stop_token : and_stop_source.get_token();

        const uint8_t local_rank =
            StatusRank(local_eval.status, resolved_polarity, problem.preference_order);

        std::vector<SubtreeNodeOutcome> child_outcomes;
        child_outcomes.reserve(child_launches.size());

        const std::size_t batch_width =
            is_or_node ? 1U : std::max<uint32_t>(1U, options.max_concurrent_and_replies);

        for (std::size_t offset = 0; offset < child_launches.size(); offset += batch_width) {
            if (fatal_err.has_value() || result.engine_path_aborted ||
                stop_token.stop_requested() || or_stop_source.stop_requested() ||
                branch_stop_token.stop_requested() ||
                (!is_or_node && and_stop_source.stop_requested()) ||
                has_timed_out(elapsed_ms())) {
                break;
            }
            const std::size_t end = std::min(child_launches.size(), offset + batch_width);
            auto make_child_task = [&](std::size_t idx) -> boost::asio::awaitable<SubtreeNodeOutcome> {
                SubtreeNodeOutcome c_out = co_await expand_subtree(
                    root_cand,
                    reached_plies + 1U,
                    child_launches[idx].child_tracker,
                    child_launches[idx].child_line,
                    std::nullopt,
                    std::nullopt,
                    std::nullopt,
                    std::span<const MoveEvalInfo>{},
                    std::span<const MoveOrPass>{},
                    effective_child_token,
                    fatal_err);
                if (!is_or_node && c_out.settled && c_out.rule_proven_at_deep_node) {
                    const uint8_t child_rank =
                        StatusRank(c_out.status, resolved_polarity, problem.preference_order);
                    const bool refutes_branch =
                        (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove)
                            ? DoesUpperBoundExcludeGoal(problem, resolved_polarity, child_rank)
                            : (child_rank <= lowest_rank);
                    if (refutes_branch) {
                        // AND-node strict rule refutation cancels ONLY sibling replies in THIS AND node.
                        c_out.refuted = true;
                        and_stop_source.request_stop();
                    }
                }
                co_return c_out;
            };
            auto batch_res = co_await AwaitAllRange(offset, end, make_child_task);
            for (auto& item : batch_res) {
                child_outcomes.push_back(std::move(item));
            }
        }

        if (fatal_err.has_value()) {
            co_return out;
        }

        for (const SubtreeNodeOutcome& c : child_outcomes) {
            out.max_explored_plies = std::max(out.max_explored_plies, c.max_explored_plies);
            out.max_reached_plies = std::max(out.max_reached_plies, c.max_reached_plies);
            if (c.deep_rule_witness_seen) {
                out.deep_rule_witness_seen = true;
            }
            if (c.last_valid_reservation_id.has_value() && !out.last_valid_reservation_id.has_value()) {
                out.last_valid_reservation_id = c.last_valid_reservation_id;
            }
        }

        auto record_verified_replies = [&](Tier2TTEntry& entry) {
            const std::size_t n = std::min(child_outcomes.size(), child_launches.size());
            for (std::size_t i = 0; i < n; ++i) {
                if (!child_outcomes[i].settled) {
                    continue;
                }
                const MoveOrPass rep = child_launches[i].reply_move;
                if (rep.is_pass()) {
                    entry.verified_pass_reply = true;
                } else if (rep.is_valid()) {
                    entry.verified_replies_mask.set(rep.to_coord());
                }
            }
        };

        if (!is_or_node) {
            // Check first if an unframed rule-proven refutation inside this AND node settled this branch directly.
            std::optional<std::size_t> rule_refute_idx;
            uint8_t rule_refute_rank = std::numeric_limits<uint8_t>::max();
            for (std::size_t i = 0; i < child_outcomes.size(); ++i) {
                const SubtreeNodeOutcome& c = child_outcomes[i];
                if (c.settled && c.rule_proven_at_deep_node && c.refuted) {
                    const uint8_t r =
                        StatusRank(c.status, resolved_polarity, problem.preference_order);
                    if (!rule_refute_idx.has_value() || r < rule_refute_rank) {
                        rule_refute_idx = i;
                        rule_refute_rank = r;
                    }
                }
            }
            if (rule_refute_idx.has_value()) {
                const SubtreeNodeOutcome& ref_c = child_outcomes[*rule_refute_idx];
                const bool all_children_settled_exact =
                    (child_outcomes.size() == child_launches.size()) &&
                    !ordered_replies.truncated_critical &&
                    std::all_of(child_outcomes.begin(), child_outcomes.end(), [](const SubtreeNodeOutcome& c) {
                        return c.settled;
                    });
                out.deep_rule_witness_seen = true;
                out.best_line = ref_c.best_line;
                out.max_reached_plies = ref_c.best_line.empty()
                                            ? reached_plies
                                            : static_cast<uint32_t>(ref_c.best_line.size() - 1U);
                if (rule_refute_rank <= lowest_rank || all_children_settled_exact) {
                    // Exact worst value: either hits theoretical minimum, or every sibling also settled.
                    LifeStatus exact_status = ref_c.status;
                    uint8_t exact_rank = rule_refute_rank;
                    if (all_children_settled_exact) {
                        for (const SubtreeNodeOutcome& c : child_outcomes) {
                            const uint8_t r = StatusRank(
                                c.status, resolved_polarity, problem.preference_order);
                            if (r < exact_rank) {
                                exact_rank = r;
                                exact_status = c.status;
                                out.best_line = c.best_line;
                                out.max_reached_plies =
                                    c.best_line.empty()
                                        ? reached_plies
                                        : static_cast<uint32_t>(c.best_line.size() - 1U);
                            }
                        }
                    }
                    out.settled = true;
                    out.refuted = true;
                    out.is_upper_bound_only = false;
                    out.upper_bound_status = exact_status;
                    out.status = exact_status;
                    out.branch_stop_reason = Tier2BranchStopReason::kRefuted;

                    Tier2TTEntry entry;
                    entry.status = out.status;
                    entry.upper_bound_status = exact_status;
                    entry.is_upper_bound_only = false;
                    entry.max_evidence_level = EvidenceLevel::kEngineEstimated;
                    entry.settled = true;
                    entry.refuted = true;
                    entry.deep_rule_witness_seen = true;
                    entry.is_exact_terminal = true;
                    entry.searched_remaining_plies = remaining_plies;
                    entry.searched_max_replies_per_ply = options.max_replies_per_ply;
                    entry.branch_stop_reason = Tier2BranchStopReason::kRefuted;
                    fill_tt_local_evidence(entry);
                    record_verified_replies(entry);
                    fill_tt_depth_and_line(entry);
                    entry.max_relative_plies =
                        (out.max_reached_plies >= reached_plies)
                            ? (out.max_reached_plies - reached_plies)
                            : 0U;
                    tt_ptr->store(tt_key, std::move(entry));
                    co_return out;
                }

                // S7: A single refutation above the theoretical minimum proves only an upper bound!
                out.settled = false;
                out.refuted = true;
                out.is_upper_bound_only = true;
                out.upper_bound_status = ref_c.status;
                out.status = LifeStatus::kUnknown;
                out.branch_stop_reason = Tier2BranchStopReason::kRefuted;
                out.unresolved_reason = "and_refutation_upper_bound_only";

                Tier2TTEntry entry;
                entry.status = LifeStatus::kUnknown;
                entry.upper_bound_status = ref_c.status;
                entry.is_upper_bound_only = true;
                entry.max_evidence_level = EvidenceLevel::kUnresolved;
                entry.settled = false;
                entry.refuted = true;
                entry.deep_rule_witness_seen = true;
                entry.is_exact_terminal = false;
                entry.searched_remaining_plies = remaining_plies;
                entry.searched_max_replies_per_ply = options.max_replies_per_ply;
                entry.branch_stop_reason = Tier2BranchStopReason::kRefuted;
                fill_tt_local_evidence(entry);
                record_verified_replies(entry);
                fill_tt_depth_and_line(entry);
                entry.max_relative_plies =
                    (out.max_reached_plies >= reached_plies)
                        ? (out.max_reached_plies - reached_plies)
                        : 0U;
                tt_ptr->store(tt_key, std::move(entry));
                co_return out;
            }

            // Otherwise, ALL expanded AND replies must be settled for minimax minimum to hold.
            const bool all_children_settled =
                child_outcomes.size() == child_launches.size() &&
                std::all_of(child_outcomes.begin(), child_outcomes.end(), [](const SubtreeNodeOutcome& c) {
                    return c.settled;
                });
            if (!all_children_settled) {
                // Propagate tightest provable upper bound if any child carried an upper-bound refutation.
                std::optional<LifeStatus> tightest_ub;
                uint8_t tightest_ub_rank = std::numeric_limits<uint8_t>::max();
                std::vector<ColoredMove> tightest_ub_line;
                for (const SubtreeNodeOutcome& c : child_outcomes) {
                    if (c.is_upper_bound_only && c.upper_bound_status.has_value()) {
                        const uint8_t r = StatusRank(
                            *c.upper_bound_status, resolved_polarity, problem.preference_order);
                        if (r > 0U && r < tightest_ub_rank) {
                            tightest_ub_rank = r;
                            tightest_ub = *c.upper_bound_status;
                            tightest_ub_line = c.best_line;
                        }
                    } else if (c.settled && c.status != LifeStatus::kUnknown) {
                        const uint8_t r = StatusRank(
                            c.status, resolved_polarity, problem.preference_order);
                        if (r > 0U && r < tightest_ub_rank) {
                            tightest_ub_rank = r;
                            tightest_ub = c.status;
                            tightest_ub_line = c.best_line;
                        }
                    }
                }
                if (tightest_ub.has_value() &&
                    ((problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove &&
                      DoesUpperBoundExcludeGoal(problem, resolved_polarity, tightest_ub_rank)) ||
                     tightest_ub_rank <= lowest_rank)) {
                    out.is_upper_bound_only = (tightest_ub_rank > lowest_rank);
                    out.upper_bound_status = tightest_ub;
                    out.settled = !out.is_upper_bound_only;
                    out.refuted = true;
                    out.status = out.settled ? *tightest_ub : LifeStatus::kUnknown;
                    out.branch_stop_reason = Tier2BranchStopReason::kRefuted;
                    out.unresolved_reason = out.settled ? "" : "and_refutation_upper_bound_only";
                    if (!tightest_ub_line.empty()) {
                        out.best_line = std::move(tightest_ub_line);
                        out.max_reached_plies = static_cast<uint32_t>(out.best_line.size() - 1U);
                    }
                    co_return out;
                }

                out.settled = false;
                out.status = LifeStatus::kUnknown;
                Tier2BranchStopReason worst_stop = Tier2BranchStopReason::kDepthLimit;
                bool picked = false;
                for (const SubtreeNodeOutcome& c : child_outcomes) {
                    if (c.settled) {
                        continue;
                    }
                    if (!picked ||
                        c.branch_stop_reason == Tier2BranchStopReason::kEngineError ||
                        c.branch_stop_reason == Tier2BranchStopReason::kCancelled ||
                        c.branch_stop_reason == Tier2BranchStopReason::kTimeout ||
                        c.branch_stop_reason == Tier2BranchStopReason::kBudgetExhausted) {
                        worst_stop = c.branch_stop_reason;
                        out.unresolved_reason = c.unresolved_reason;
                        if (!c.best_line.empty()) {
                            out.best_line = c.best_line;
                        }
                        picked = true;
                        if (worst_stop == Tier2BranchStopReason::kEngineError) {
                            out.engine_error_aborted = true;
                            break;
                        }
                    }
                }
                if (!picked) {
                    worst_stop = has_timed_out(elapsed_ms())
                                     ? Tier2BranchStopReason::kTimeout
                                     : (stop_token.stop_requested() || or_stop_source.stop_requested())
                                           ? Tier2BranchStopReason::kCancelled
                                           : Tier2BranchStopReason::kBudgetExhausted;
                }
                out.branch_stop_reason = worst_stop;

                Tier2TTEntry entry;
                entry.status = LifeStatus::kUnknown;
                entry.max_evidence_level = EvidenceLevel::kUnresolved;
                entry.settled = false;
                entry.is_exact_terminal = false;
                entry.width_truncated = ordered_replies.truncated_critical;
                entry.searched_remaining_plies =
                    (worst_stop == Tier2BranchStopReason::kDepthLimit) ? remaining_plies : 0U;
                entry.searched_max_replies_per_ply = options.max_replies_per_ply;
                entry.branch_stop_reason = worst_stop;
                fill_tt_local_evidence(entry);
                record_verified_replies(entry);
                fill_tt_depth_and_line(entry);
                if (worst_stop == Tier2BranchStopReason::kDepthLimit) {
                    tt_ptr->store(tt_key, std::move(entry));
                }
                co_return out;
            }

            // Minimax over settled AND replies: choose minimum StatusRank (tie-break by order).
            std::size_t min_idx = 0;
            uint8_t min_rank = StatusRank(
                child_outcomes[0].status, resolved_polarity, problem.preference_order);
            for (std::size_t i = 1; i < child_outcomes.size(); ++i) {
                const uint8_t r = StatusRank(
                    child_outcomes[i].status, resolved_polarity, problem.preference_order);
                if (r < min_rank) {
                    min_rank = r;
                    min_idx = i;
                }
            }
            // If critical replies were truncated by max_replies_per_ply and no refutation hit theoretical lowest,
            // the branch cannot claim settled/alive while critical replies remain unverified!
            if (ordered_replies.truncated_critical && min_rank > lowest_rank) {
                out.settled = false;
                out.status = LifeStatus::kUnknown;
                out.branch_stop_reason = Tier2BranchStopReason::kBudgetExhausted;
                out.unresolved_reason = "width_limit_with_critical_replies_pending";

                Tier2TTEntry entry;
                entry.status = LifeStatus::kUnknown;
                entry.max_evidence_level = EvidenceLevel::kUnresolved;
                entry.settled = false;
                entry.is_exact_terminal = false;
                entry.width_truncated = true;
                entry.searched_remaining_plies = remaining_plies;
                entry.searched_max_replies_per_ply = options.max_replies_per_ply;
                entry.branch_stop_reason = Tier2BranchStopReason::kBudgetExhausted;
                fill_tt_local_evidence(entry);
                record_verified_replies(entry);
                fill_tt_depth_and_line(entry);
                tt_ptr->store(tt_key, std::move(entry));
                co_return out;
            }
            const SubtreeNodeOutcome& worst_c = child_outcomes[min_idx];
            out.settled = true;
            out.status = worst_c.status;
            out.refuted = worst_c.refuted ||
                          (local_rank > 0U && min_rank < local_rank) ||
                          (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove &&
                           !DoesStatusSatisfyGoal(problem, resolved_polarity, out.status));
            out.branch_stop_reason =
                out.refuted ? Tier2BranchStopReason::kRefuted : Tier2BranchStopReason::kSettled;
            out.best_line = worst_c.best_line;
        } else {
            // OR node (solver turn inside Tier-2): requires all expanded critical alternatives to settle,
            // or takes max StatusRank across settled branches.
            const bool all_children_settled =
                child_outcomes.size() == child_launches.size() &&
                std::all_of(child_outcomes.begin(), child_outcomes.end(), [](const SubtreeNodeOutcome& c) {
                    return c.settled;
                });
            if (!all_children_settled) {
                // S7: If all expanded OR children are settled or upper-bounded, check exact dominance
                // or combined upper-bound refutation.
                const bool all_bounded =
                    child_outcomes.size() == child_launches.size() &&
                    !ordered_replies.truncated_critical &&
                    std::all_of(child_outcomes.begin(), child_outcomes.end(), [](const SubtreeNodeOutcome& c) {
                        return c.settled || (c.is_upper_bound_only && c.upper_bound_status.has_value());
                    });
                if (all_bounded) {
                    std::optional<std::size_t> best_exact_idx;
                    uint8_t best_exact_rank = 0U;
                    uint8_t max_ub_rank = 0U;
                    std::optional<LifeStatus> max_ub_status;
                    std::vector<ColoredMove> max_ub_line;
                    for (std::size_t i = 0; i < child_outcomes.size(); ++i) {
                        const SubtreeNodeOutcome& c = child_outcomes[i];
                        if (c.settled && c.status != LifeStatus::kUnknown) {
                            const uint8_t r = StatusRank(
                                c.status, resolved_polarity, problem.preference_order);
                            if (!best_exact_idx.has_value() || r > best_exact_rank) {
                                best_exact_rank = r;
                                best_exact_idx = i;
                            }
                        } else if (c.is_upper_bound_only && c.upper_bound_status.has_value()) {
                            const uint8_t r = StatusRank(
                                *c.upper_bound_status, resolved_polarity, problem.preference_order);
                            if (r > max_ub_rank) {
                                max_ub_rank = r;
                                max_ub_status = *c.upper_bound_status;
                                max_ub_line = c.best_line;
                            }
                        }
                    }
                    if (best_exact_idx.has_value() && best_exact_rank >= max_ub_rank) {
                        const SubtreeNodeOutcome& best_c = child_outcomes[*best_exact_idx];
                        out.settled = true;
                        out.status = best_c.status;
                        out.refuted =
                            (local_rank > 0U && best_exact_rank < local_rank) ||
                            (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove &&
                             !DoesStatusSatisfyGoal(problem, resolved_polarity, out.status));
                        out.branch_stop_reason = out.refuted ? Tier2BranchStopReason::kRefuted
                                                             : Tier2BranchStopReason::kSettled;
                        out.best_line = best_c.best_line;
                        co_return out;
                    }
                    if (max_ub_status.has_value() &&
                        problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove &&
                        DoesUpperBoundExcludeGoal(problem, resolved_polarity, max_ub_rank)) {
                        out.settled = false;
                        out.refuted = true;
                        out.is_upper_bound_only = true;
                        out.upper_bound_status = max_ub_status;
                        out.status = LifeStatus::kUnknown;
                        out.branch_stop_reason = Tier2BranchStopReason::kRefuted;
                        out.unresolved_reason = "or_all_branches_upper_bound_excluded";
                        if (!max_ub_line.empty()) {
                            out.best_line = std::move(max_ub_line);
                        }
                        co_return out;
                    }
                }

                out.settled = false;
                out.status = LifeStatus::kUnknown;
                Tier2BranchStopReason stop_r = Tier2BranchStopReason::kDepthLimit;
                for (const SubtreeNodeOutcome& c : child_outcomes) {
                    if (!c.settled) {
                        stop_r = c.branch_stop_reason;
                        out.unresolved_reason = c.unresolved_reason;
                        if (!c.best_line.empty()) {
                            out.best_line = c.best_line;
                        }
                        if (stop_r == Tier2BranchStopReason::kEngineError) {
                            out.engine_error_aborted = true;
                            break;
                        }
                    }
                }
                out.branch_stop_reason = stop_r;

                if (stop_r == Tier2BranchStopReason::kDepthLimit) {
                    Tier2TTEntry entry;
                    entry.status = LifeStatus::kUnknown;
                    entry.max_evidence_level = EvidenceLevel::kUnresolved;
                    entry.settled = false;
                    entry.is_exact_terminal = false;
                    entry.width_truncated = ordered_replies.truncated_critical;
                    entry.searched_remaining_plies = remaining_plies;
                    entry.searched_max_replies_per_ply = options.max_replies_per_ply;
                    entry.branch_stop_reason = Tier2BranchStopReason::kDepthLimit;
                    fill_tt_local_evidence(entry);
                    record_verified_replies(entry);
                    fill_tt_depth_and_line(entry);
                    tt_ptr->store(tt_key, std::move(entry));
                }
                co_return out;
            }

            std::size_t max_idx = 0;
            uint8_t max_rank = StatusRank(
                child_outcomes[0].status, resolved_polarity, problem.preference_order);
            for (std::size_t i = 1; i < child_outcomes.size(); ++i) {
                const uint8_t r = StatusRank(
                    child_outcomes[i].status, resolved_polarity, problem.preference_order);
                if (r > max_rank) {
                    max_rank = r;
                    max_idx = i;
                }
            }
            if (ordered_replies.truncated_critical && max_rank < highest_rank) {
                out.settled = false;
                out.status = LifeStatus::kUnknown;
                out.branch_stop_reason = Tier2BranchStopReason::kBudgetExhausted;
                out.unresolved_reason = "width_limit_with_critical_replies_pending";

                Tier2TTEntry entry;
                entry.status = LifeStatus::kUnknown;
                entry.max_evidence_level = EvidenceLevel::kUnresolved;
                entry.settled = false;
                entry.is_exact_terminal = false;
                entry.width_truncated = true;
                entry.searched_remaining_plies = remaining_plies;
                entry.searched_max_replies_per_ply = options.max_replies_per_ply;
                entry.branch_stop_reason = Tier2BranchStopReason::kBudgetExhausted;
                fill_tt_local_evidence(entry);
                record_verified_replies(entry);
                fill_tt_depth_and_line(entry);
                tt_ptr->store(tt_key, std::move(entry));
                co_return out;
            }
            const SubtreeNodeOutcome& best_c = child_outcomes[max_idx];
            out.settled = true;
            out.status = best_c.status;
            out.refuted =
                (local_rank > 0U && max_rank < local_rank) ||
                (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove &&
                 !DoesStatusSatisfyGoal(problem, resolved_polarity, out.status)) ||
                std::all_of(
                    child_outcomes.begin(),
                    child_outcomes.end(),
                    [](const SubtreeNodeOutcome& c) { return c.refuted; });
            out.branch_stop_reason =
                out.refuted ? Tier2BranchStopReason::kRefuted : Tier2BranchStopReason::kSettled;
            out.best_line = best_c.best_line;
        }

        Tier2TTEntry entry;
        entry.status = out.status;
        entry.max_evidence_level = EvidenceLevel::kEngineEstimated;
        entry.settled = out.settled;
        entry.refuted = out.refuted;
        entry.deep_rule_witness_seen = out.deep_rule_witness_seen;
        entry.is_exact_terminal = true;
        entry.searched_remaining_plies = remaining_plies;
        entry.searched_max_replies_per_ply = options.max_replies_per_ply;
        entry.branch_stop_reason = out.branch_stop_reason;
        fill_tt_local_evidence(entry);
        record_verified_replies(entry);
        fill_tt_depth_and_line(entry);
        tt_ptr->store(tt_key, std::move(entry));
        co_return out;
    };

    // Pre-allocate candidate slots and populate candidate identities up front so early exits preserve identity.
    result.candidates.resize(candidates.size());
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        result.candidates[i].root_candidate = candidates[i].root_candidate;
    }
    std::vector<MoveEvalSummary> evaluated_for_short_circuit;

    auto verify_one_root_candidate =
        [&](std::size_t idx, std::optional<BudgetTrackerError>& fatal_err)
            -> boost::asio::awaitable<void> {
        const Tier2CandidateInput& inp = candidates[idx];
        Tier2CandidateOutcome& cand_out = result.candidates[idx];
        cand_out.root_candidate = inp.root_candidate;

        if (!tracker.is_legal_root_move(inp.root_candidate) ||
            (!inp.root_candidate.is_pass() &&
             (artificial_mask.test(inp.root_candidate.to_coord()) ||
              !clean_roi.test(inp.root_candidate.to_coord())))) {
            cand_out.settled = false;
            cand_out.evidence_level = EvidenceLevel::kUnresolved;
            cand_out.unresolved_reason = "ineligible_tier2_root_candidate";
            co_return;
        }

        if (or_stop_source.stop_requested()) {
            cand_out.settled = false;
            cand_out.cancelled_by_short_circuit = true;
            cand_out.branch_stop_reason = Tier2BranchStopReason::kCancelled;
            cand_out.unresolved_reason = "cancelled_by_short_circuit";
            auto reason_ok = tracker.set_unchecked_reason(
                inp.root_candidate, UncheckedReason::kLegalShortCircuit);
            if (!reason_ok) {
                fatal_err = std::move(reason_ok.error());
            }
            co_return;
        }

        if (stop_token.stop_requested()) {
            cand_out.settled = false;
            cand_out.branch_stop_reason = Tier2BranchStopReason::kCancelled;
            cand_out.unresolved_reason = "cancelled";
            push_stop_reason(StopReason::kCancelled);
            auto reason_ok = tracker.set_unchecked_reason(
                inp.root_candidate, UncheckedReason::kCancelled);
            if (!reason_ok) {
                fatal_err = std::move(reason_ok.error());
            }
            co_return;
        }

        if (has_timed_out(elapsed_ms())) {
            cand_out.settled = false;
            cand_out.branch_stop_reason = Tier2BranchStopReason::kTimeout;
            cand_out.unresolved_reason = "timeout";
            push_stop_reason(StopReason::kTimeout);
            auto reason_ok = tracker.set_unchecked_reason(
                inp.root_candidate, UncheckedReason::kTimeout);
            if (!reason_ok) {
                fatal_err = std::move(reason_ok.error());
            }
            co_return;
        }

        // Fast path: already settled summary from earlier stage.
        if (inp.prior_summary.has_value() &&
            inp.prior_summary->evidence_level != EvidenceLevel::kUnresolved &&
            !inp.needs_verification) {
            cand_out.status = inp.prior_summary->status;
            cand_out.evidence_level = inp.prior_summary->evidence_level;
            cand_out.satisfies_target = DoesStatusSatisfyGoal(problem, resolved_polarity, cand_out.status);
            cand_out.settled = true;

            MoveEvalSummary sum = *inp.prior_summary;
            sum.satisfies_target = cand_out.satisfies_target;
            const CandidateEvalOrigin orig =
                (sum.evidence_level == EvidenceLevel::kRuleProven)
                    ? CandidateEvalOrigin::kOriginalBoardRuleProof
                    : CandidateEvalOrigin::kFramedProbe;
            const std::optional<uint64_t> attr_id =
                (orig == CandidateEvalOrigin::kFramedProbe) ? last_valid_res_id : std::nullopt;
            if (orig == CandidateEvalOrigin::kOriginalBoardRuleProof || attr_id.has_value()) {
                auto mark_ok = tracker.mark_evaluated(sum, orig, attr_id);
                if (!mark_ok) {
                    fatal_err = std::move(mark_ok.error());
                    co_return;
                }
            }
            evaluated_for_short_circuit.push_back(std::move(sum));

            const RootShortCircuitDecision sc = EvaluateRootShortCircuit(
                problem,
                resolved_polarity,
                evaluated_for_short_circuit,
                options.tiebreak_optimization_completed);
            if (sc.status_goal_achieved) {
                result.status_goal_achieved = true;
                result.goal_proving_move = sc.goal_proving_move;
            }
            if (sc.can_short_circuit) {
                result.short_circuit_triggered = true;
                or_stop_source.request_stop();
                push_stop_reason(StopReason::kRuleTerminated);
            }
            co_return;
        }

        // Check unframed 1-ply rule proof at root candidate (ONLY path allowed to yield kRuleProven).
        if (options.check_root_unframed_rule_proof) {
            const auto root_proof =
                EvaluateCandidateMoveProof(ctx.survival_tracker, inp.root_candidate);
            if (root_proof.has_value() && root_proof->proven) {
                cand_out.status = root_proof->status;
                cand_out.evidence_level = EvidenceLevel::kRuleProven;
                cand_out.satisfies_target =
                    DoesStatusSatisfyGoal(problem, resolved_polarity, root_proof->status);
                cand_out.settled = true;
                cand_out.branch_stop_reason = Tier2BranchStopReason::kSettled;

                MoveEvalSummary summary;
                summary.move = inp.root_candidate;
                summary.status = root_proof->status;
                summary.evidence_level = EvidenceLevel::kRuleProven;
                summary.satisfies_target = cand_out.satisfies_target;

                auto mark_ok = tracker.mark_evaluated(
                    summary, CandidateEvalOrigin::kOriginalBoardRuleProof);
                if (!mark_ok) {
                    fatal_err = std::move(mark_ok.error());
                    co_return;
                }
                evaluated_for_short_circuit.push_back(std::move(summary));

                const RootShortCircuitDecision sc = EvaluateRootShortCircuit(
                    problem,
                    resolved_polarity,
                    evaluated_for_short_circuit,
                    options.tiebreak_optimization_completed);
                if (sc.status_goal_achieved) {
                    result.status_goal_achieved = true;
                    result.goal_proving_move = sc.goal_proving_move;
                }
                if (sc.can_short_circuit) {
                    result.short_circuit_triggered = true;
                    or_stop_source.request_stop();
                    push_stop_reason(StopReason::kRuleTerminated);
                }
                // Losing root move (even kRuleProven) NEVER triggers or_stop_source!
                co_return;
            }
        }

        // Non-proven or needs Tier-2 subtree expansion from root candidate child board (ply = 0).
        SurvivalTracker child_tracker = ctx.survival_tracker;
        const Color root_mover = child_tracker.to_play();
        auto play_ok = child_tracker.play(
            ColoredMove{.color = root_mover, .move = inp.root_candidate});
        if (!play_ok) {
            cand_out.settled = false;
            cand_out.evidence_level = EvidenceLevel::kUnresolved;
            cand_out.unresolved_reason = "root_candidate_illegal_on_unframed_history";
            co_return;
        }

        std::vector<ColoredMove> initial_line{
            ColoredMove{.color = root_mover, .move = inp.root_candidate},
        };
        const SubtreeNodeOutcome sub_out = co_await expand_subtree(
            inp.root_candidate,
            0U,
            std::move(child_tracker),
            initial_line,
            inp.strict_evidence,
            inp.lenient_evidence,
            inp.equal_evidence,
            inp.extra_root_reply_infos,
            inp.extra_required_replies,
            or_stop_source.get_token(),
            fatal_err);
        if (fatal_err.has_value()) {
            co_return;
        }

        cand_out.is_upper_bound_only = sub_out.is_upper_bound_only;
        cand_out.upper_bound_status = sub_out.upper_bound_status;
        cand_out.branch_stop_reason = sub_out.branch_stop_reason;
        cand_out.deep_rule_witness_seen = sub_out.deep_rule_witness_seen;
        cand_out.refuted = sub_out.refuted;
        cand_out.principal_line = sub_out.best_line;
        cand_out.max_reached_plies =
            sub_out.best_line.empty()
                ? 0U
                : static_cast<uint32_t>(sub_out.best_line.size() - 1U);

        Tier2BranchRecord br;
        br.root_candidate = inp.root_candidate;
        br.reached_plies = cand_out.max_reached_plies;
        br.branch_stop_reason = sub_out.branch_stop_reason;
        br.line = sub_out.best_line;
        result.tier2_branches.push_back(std::move(br));

        const std::optional<uint64_t> attr_id =
            sub_out.last_valid_reservation_id.has_value()
                ? sub_out.last_valid_reservation_id
                : last_valid_res_id;

        if (sub_out.branch_stop_reason == Tier2BranchStopReason::kCancelled &&
            (or_stop_source.stop_requested() || result.short_circuit_triggered) &&
            !stop_token.stop_requested()) {
            cand_out.settled = false;
            cand_out.evidence_level = EvidenceLevel::kUnresolved;
            cand_out.cancelled_by_short_circuit = true;
            cand_out.unresolved_reason = "cancelled_by_short_circuit";
            auto unres_ok = tracker.mark_unresolved(
                MakeUnresolvedMoveSummary(inp.root_candidate),
                CandidateEvalOrigin::kFramedProbe,
                attr_id);
            if (!unres_ok) {
                fatal_err = std::move(unres_ok.error());
            }
            co_return;
        }

        if (result.engine_path_aborted || !sub_out.settled ||
            sub_out.status == LifeStatus::kUnknown) {
            cand_out.settled = false;
            cand_out.status = LifeStatus::kUnknown;
            cand_out.evidence_level = EvidenceLevel::kUnresolved;
            cand_out.unresolved_reason = sub_out.unresolved_reason.empty()
                                             ? "tier2_branch_unresolved"
                                             : sub_out.unresolved_reason;
            if (tracker.candidate_bucket(inp.root_candidate) != CandidateBucket::kUnresolved &&
                (attr_id.has_value() || !sub_out.best_line.empty())) {
                if (attr_id.has_value()) {
                    auto unres_ok = tracker.mark_unresolved(
                        MakeUnresolvedMoveSummary(inp.root_candidate),
                        CandidateEvalOrigin::kFramedProbe,
                        attr_id);
                    if (!unres_ok) {
                        fatal_err = std::move(unres_ok.error());
                    }
                }
            }
            co_return;
        }

        // Settled Tier-2 subtree: evidence level is strictly capped at kEngineEstimated!
        cand_out.settled = true;
        cand_out.status = sub_out.status;
        cand_out.evidence_level = EvidenceLevel::kEngineEstimated;
        cand_out.satisfies_target =
            DoesStatusSatisfyGoal(problem, resolved_polarity, cand_out.status);

        MoveEvalSummary summary;
        summary.move = inp.root_candidate;
        summary.status = cand_out.status;
        summary.evidence_level = EvidenceLevel::kEngineEstimated;
        summary.satisfies_target = cand_out.satisfies_target;
        summary.pv.reserve(cand_out.principal_line.size());
        for (const ColoredMove& cm : cand_out.principal_line) {
            summary.pv.push_back(cm.move);
        }

        auto mark_ok = tracker.mark_evaluated(
            summary, CandidateEvalOrigin::kFramedProbe, attr_id);
        if (!mark_ok) {
            fatal_err = std::move(mark_ok.error());
            co_return;
        }
        evaluated_for_short_circuit.push_back(std::move(summary));
        // NOTE: EvaluateRootShortCircuit intentionally never triggers short-circuit for kEngineEstimated!
        co_return;
    };

    std::optional<BudgetTrackerError> fatal_err;
    const std::size_t or_batch_width =
        std::max<uint32_t>(1U, options.max_concurrent_or_candidates);
    for (std::size_t offset = 0; offset < candidates.size(); offset += or_batch_width) {
        const bool timed_out_now = has_timed_out(elapsed_ms());
        if (fatal_err.has_value() || result.engine_path_aborted ||
            stop_token.stop_requested() || result.short_circuit_triggered ||
            timed_out_now) {
            UncheckedReason unchecked_r = UncheckedReason::kNotSelectedInSearch;
            Tier2BranchStopReason branch_r = Tier2BranchStopReason::kCancelled;
            std::string unres_r = "cancelled";
            bool by_short_circuit = false;

            if (stop_token.stop_requested()) {
                push_stop_reason(StopReason::kCancelled);
                unchecked_r = UncheckedReason::kCancelled;
                branch_r = Tier2BranchStopReason::kCancelled;
                unres_r = "cancelled";
            } else if (result.short_circuit_triggered) {
                unchecked_r = UncheckedReason::kLegalShortCircuit;
                branch_r = Tier2BranchStopReason::kCancelled;
                unres_r = "cancelled_by_short_circuit";
                by_short_circuit = true;
            } else if (result.engine_path_aborted) {
                unchecked_r = UncheckedReason::kEngineError;
                branch_r = Tier2BranchStopReason::kEngineError;
                unres_r = result.rules_overridden ? "rules_overridden" : "engine_error";
            } else if (timed_out_now) {
                push_stop_reason(StopReason::kTimeout);
                unchecked_r = UncheckedReason::kTimeout;
                branch_r = Tier2BranchStopReason::kTimeout;
                unres_r = "timeout";
            }

            for (std::size_t k = offset; k < candidates.size(); ++k) {
                result.candidates[k].root_candidate = candidates[k].root_candidate;
                result.candidates[k].settled = false;
                result.candidates[k].status = LifeStatus::kUnknown;
                result.candidates[k].evidence_level = EvidenceLevel::kUnresolved;
                result.candidates[k].cancelled_by_short_circuit = by_short_circuit;
                result.candidates[k].branch_stop_reason = branch_r;
                result.candidates[k].unresolved_reason = unres_r;
                if (tracker.is_legal_root_move(candidates[k].root_candidate)) {
                    auto r_ok = tracker.set_unchecked_reason(
                        candidates[k].root_candidate, unchecked_r);
                    if (!r_ok) {
                        co_return tl::unexpected(std::move(r_ok.error()));
                    }
                }
            }
            break;
        }
        const std::size_t end = std::min(candidates.size(), offset + or_batch_width);
        auto make_or_task = [&](std::size_t idx) -> boost::asio::awaitable<int> {
            co_await verify_one_root_candidate(idx, fatal_err);
            co_return 0;
        };
        (void)co_await AwaitAllRange(offset, end, make_or_task);
    }

    if (fatal_err.has_value()) {
        co_return tl::unexpected(std::move(*fatal_err));
    }

    if (result.engine_path_aborted) {
        tracker.void_engine_estimates_on_engine_error();
        for (Tier2CandidateOutcome& cand_out : result.candidates) {
            if (cand_out.evidence_level == EvidenceLevel::kEngineEstimated) {
                cand_out.settled = false;
                cand_out.status = LifeStatus::kUnknown;
                cand_out.evidence_level = EvidenceLevel::kUnresolved;
                cand_out.satisfies_target = false;
                cand_out.unresolved_reason =
                    result.rules_overridden ? "rules_overridden" : "engine_error";
            }
        }
    }

    // Re-evaluate root short-circuit status monotonically on final surviving evaluated candidates.
    const auto final_evals = tracker.evaluated_candidates();
    const RootShortCircuitDecision final_sc = EvaluateRootShortCircuit(
        problem,
        resolved_polarity,
        final_evals,
        options.tiebreak_optimization_completed);
    result.status_goal_achieved = final_sc.status_goal_achieved;
    result.goal_proving_move = final_sc.goal_proving_move;
    if (result.status_goal_achieved && final_sc.can_short_circuit) {
        result.short_circuit_triggered = true;
        push_stop_reason(StopReason::kRuleTerminated);
    }

    if (stop_token.stop_requested()) {
        push_stop_reason(StopReason::kCancelled);
    }
    if (deadline_state->deadline_expired.load(std::memory_order_acquire)) {
        push_stop_reason(StopReason::kTimeout);
    }

    result.tt_hits = tt_ptr->hits() - initial_tt_hits;
    result.tt_misses = tt_ptr->misses() - initial_tt_misses;
    result.stop_reason = ResolvePrimaryStopReason(
        result.observed_stop_reasons, StopReason::kSearchConverged);
    tracker.finalize_unchecked_reasons(result.stop_reason);

    auto inv_ok = tracker.verify_invariants();
    if (!inv_ok) {
        co_return tl::unexpected(std::move(inv_ok.error()));
    }
    co_return result;
}

} // namespace tsumego::v1
