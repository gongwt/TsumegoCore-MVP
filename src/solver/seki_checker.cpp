#include "solver/seki_checker.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/board_history.hpp"
#include "topology/benson.hpp"

namespace tsumego::v1 {
namespace {

[[nodiscard]] bool IsPlayableColor(Color color) noexcept {
    return color == Color::kBlack || color == Color::kWhite;
}

[[nodiscard]] std::optional<double> ComputeMaskOwnershipMean(
    const BitMask361& mask,
    std::span<const float, kBoardIntersections> ownership_defender) noexcept {
    const uint32_t count = static_cast<uint32_t>(mask.count());
    if (count == 0U) {
        return std::nullopt;
    }
    double sum = 0.0;
    bool ok = true;
    ForEachPoint(mask, [&](uint16_t idx) {
        const double val = static_cast<double>(ownership_defender[idx]);
        if (!std::isfinite(val)) {
            ok = false;
            return;
        }
        sum += val;
    });
    if (!ok) {
        return std::nullopt;
    }
    return sum / static_cast<double>(count);
}

[[nodiscard]] std::optional<double> ComputeMinAbsOwnership(
    const BitMask361& mask,
    std::span<const float, kBoardIntersections> ownership_defender) noexcept {
    if (mask.empty()) {
        return std::nullopt;
    }
    double min_abs = 1e9;
    bool ok = true;
    ForEachPoint(mask, [&](uint16_t idx) {
        const double val = static_cast<double>(ownership_defender[idx]);
        if (!std::isfinite(val)) {
            ok = false;
            return;
        }
        min_abs = std::min(min_abs, std::abs(val));
    });
    if (!ok) {
        return std::nullopt;
    }
    return min_abs;
}

struct DiagonalStats {
    uint32_t total = 0;
    uint32_t bad = 0;
};

[[nodiscard]] DiagonalStats AnalyzePointDiagonalsForTrueEye(
    const BoardState& board,
    const BoardTopology& topology,
    Color defender_color,
    const BitMask361& witness_stones,
    uint16_t idx) noexcept {
    DiagonalStats stats;
    const int row = static_cast<int>(idx / kDefaultBoardSize);
    const int col = static_cast<int>(idx % kDefaultBoardSize);
    const Color attacker_color = OppositeColor(defender_color);

    constexpr std::array<std::pair<int, int>, 4> kDiagOffsets = {{
        {-1, -1},
        {-1, +1},
        {+1, -1},
        {+1, +1},
    }};
    for (const auto& [dr, dc] : kDiagOffsets) {
        const int nr = row + dr;
        const int nc = col + dc;
        if (nr < 0 || nr >= static_cast<int>(kDefaultBoardSize) ||
            nc < 0 || nc >= static_cast<int>(kDefaultBoardSize)) {
            continue;
        }
        ++stats.total;
        const uint16_t d_idx = static_cast<uint16_t>(nr * static_cast<int>(kDefaultBoardSize) + nc);
        const Color stone = StoneAt(board, d_idx);
        if (stone == defender_color) {
            if (!witness_stones.test(d_idx)) {
                ++stats.bad;
            }
            continue;
        }
        if (stone == attacker_color) {
            ++stats.bad;
            continue;
        }
        // Empty diagonal is only safe if enclosed strictly by witness_stones.
        const EmptyRegionTopology* diag_region = topology.empty_region_at(d_idx);
        const bool enclosed_by_def_only =
            diag_region != nullptr && !diag_region->is_open_exterior &&
            ((defender_color == Color::kBlack && diag_region->enclosed_by_black_only &&
              (diag_region->bordering_black_stones & ~witness_stones).empty()) ||
             (defender_color == Color::kWhite && diag_region->enclosed_by_white_only &&
              (diag_region->bordering_white_stones & ~witness_stones).empty()));
        if (!enclosed_by_def_only) {
            ++stats.bad;
        }
    }
    return stats;
}

[[nodiscard]] uint32_t CountVerifiedIndependentTrueEyes(
    const BoardState& board,
    const BoardTopology& topology,
    Color defender_color,
    const BitMask361& witness_stones) noexcept {
    uint32_t true_eye_count = 0U;

    for (const EmptyRegionTopology& region : topology.empty_regions) {
        if (region.is_open_exterior || region.point_count == 0U || region.point_count > 3U) {
            continue;
        }
        const bool enclosed_only =
            (defender_color == Color::kBlack)
                ? (region.enclosed_by_black_only &&
                   (region.bordering_black_stones & ~witness_stones).empty() &&
                   !region.bordering_black_chain_ids.empty())
                : (region.enclosed_by_white_only &&
                   (region.bordering_white_stones & ~witness_stones).empty() &&
                   !region.bordering_white_chain_ids.empty());
        if (!enclosed_only) {
            continue;
        }

        const std::vector<uint16_t>& bordering_ids =
            (defender_color == Color::kBlack) ? region.bordering_black_chain_ids
                                              : region.bordering_white_chain_ids;

        bool all_border_chains_safe = true;
        for (const uint16_t cid : bordering_ids) {
            if (cid >= topology.chains.size()) {
                all_border_chains_safe = false;
                break;
            }
            // If any bordering chain has only 1 liberty, the opponent can capture immediately at that point.
            if (topology.chains[cid].liberty_count < 2U) {
                all_border_chains_safe = false;
                break;
            }
        }
        if (!all_border_chains_safe) {
            continue;
        }

        if (region.point_count == 1U) {
            const uint16_t p = region.anchor_index;
            const DiagonalStats diag =
                AnalyzePointDiagonalsForTrueEye(board, topology, defender_color, witness_stones, p);
            const uint32_t allowed_bad = (diag.total < 4U) ? 0U : 1U;
            if (diag.bad <= allowed_bad) {
                ++true_eye_count;
            }
            continue;
        }

        // For 2..3 point regions, require every point's diagonals to pass false-eye check when multiple chains border it.
        bool multi_point_safe = true;
        if (bordering_ids.size() > 1U) {
            ForEachPoint(region.points, [&](uint16_t p) {
                if (!multi_point_safe) {
                    return;
                }
                const DiagonalStats diag =
                    AnalyzePointDiagonalsForTrueEye(board, topology, defender_color, witness_stones, p);
                const uint32_t allowed_bad = (diag.total < 4U) ? 0U : 1U;
                if (diag.bad > allowed_bad) {
                    multi_point_safe = false;
                }
            });
        }
        if (multi_point_safe) {
            ++true_eye_count;
        }
    }

    return true_eye_count;
}

[[nodiscard]] bool DoesMoveCauseSnapback(
    const BoardHistory& history,
    const BoardState& next_board,
    Color mover,
    uint16_t atari_capture_idx,
    bool* out_depends_on_superko) noexcept {
    if (out_depends_on_superko != nullptr) {
        *out_depends_on_superko = false;
    }
    const ChainInfo opp_cap_chain = ExtractChain(next_board, atari_capture_idx);
    if (opp_cap_chain.color != OppositeColor(mover) || opp_cap_chain.liberty_count != 1U) {
        return false;
    }
    const uint16_t recap_idx = FirstPointIndex(opp_cap_chain.liberties);
    if (recap_idx >= kBoardIntersections) {
        return false;
    }
    const auto recap_tr = PlayMoveWithInfo(next_board, mover, MoveOrPass{recap_idx});
    if (!recap_tr.has_value() || recap_tr->captured_count == 0U ||
        (recap_tr->captured_stones & opp_cap_chain.stones).empty()) {
        return false;
    }
    if (history.has_visited_layout(recap_tr->next_state)) {
        if (out_depends_on_superko != nullptr) {
            *out_depends_on_superko = true;
        }
        return false;
    }
    return true;
}

[[nodiscard]] std::string VerifyMutualSharedDameDeadlock(
    const BoardHistory& history,
    const BoardState& board,
    const BoardTopology& topology,
    Color defender_color,
    const BitMask361& witness_stones,
    const BitMask361& artificial_mask,
    BitMask361* out_shared_dame,
    BitMask361* out_mutual_attacker) {
    const Color attacker_color = OppositeColor(defender_color);
    const auto benson_atk = ComputeBensonPassAlive(board, attacker_color);
    if (!benson_atk.has_value()) {
        return "attacker_benson_check_failed";
    }

    const BitMask361 witness_libs = ChainLibertiesMask(witness_stones, board);
    if (witness_libs.empty()) {
        return "witness_has_no_liberties";
    }
    if (!(witness_libs & artificial_mask).empty()) {
        return "artificial_move_interferes_with_witness_liberties";
    }

    BitMask361 shared_dame;
    BitMask361 mutual_attacker;
    bool saw_benson_attacker_on_dame = false;

    for (const ChainTopology& chain : topology.chains) {
        if (chain.color != attacker_color) {
            continue;
        }
        const BitMask361 shared = witness_libs & chain.liberties;
        if (shared.empty()) {
            continue;
        }
        if (benson_atk->is_chain_alive(chain.stones)) {
            saw_benson_attacker_on_dame = true;
            continue;
        }
        shared_dame = shared_dame | shared;
        mutual_attacker = mutual_attacker | chain.stones;
    }

    if (shared_dame.empty() || mutual_attacker.empty()) {
        return saw_benson_attacker_on_dame ? "only_benson_alive_attacker_shares_dame"
                                           : "no_non_benson_shared_dame_attacker_chain";
    }

    const BitMask361 attacker_libs = ChainLibertiesMask(mutual_attacker, board);
    if (!(attacker_libs & artificial_mask).empty()) {
        return "artificial_move_interferes_with_attacker_liberties";
    }

    *out_shared_dame = shared_dame;
    *out_mutual_attacker = mutual_attacker;

    const BitMask361 opp_non_shared_for_def = attacker_libs & ~shared_dame;
    const BitMask361 opp_non_shared_for_atk = witness_libs & ~shared_dame;
    if (board.simple_ko_point.has_value()) {
        const BitMask361 ko_pt = SinglePointMask(*board.simple_ko_point);
        if (!(ko_pt & (shared_dame | opp_non_shared_for_def | opp_non_shared_for_atk)).empty()) {
            return "active_simple_ko_on_seki_boundary";
        }
    }

    std::string failure_reason;
    for (const Color mover : {defender_color, attacker_color}) {
        const Color opp = OppositeColor(mover);
        const BitMask361& mover_stones =
            (mover == defender_color) ? witness_stones : mutual_attacker;

        ForEachPoint(shared_dame, [&](uint16_t d_idx) {
            if (!failure_reason.empty()) {
                return;
            }
            const auto fill_tr = PlayMoveWithInfo(board, mover, MoveOrPass{d_idx});
            if (!fill_tr.has_value()) {
                failure_reason = "shared_dame_fill_illegal_or_suicide";
                return;
            }
            if (history.has_visited_layout(fill_tr->next_state)) {
                failure_reason = "deadlock_probe_depends_on_superko";
                return;
            }
            if (fill_tr->captured_count > 0U) {
                failure_reason = fill_tr->next_state.simple_ko_point.has_value()
                                     ? "shared_dame_fill_captures_with_ko"
                                     : "shared_dame_fill_captures_stones";
                return;
            }

            const ChainInfo filled_chain = ExtractChain(fill_tr->next_state, d_idx);
            if ((filled_chain.stones & mover_stones).empty()) {
                failure_reason = "shared_dame_fill_separate_throw_in";
                return;
            }
            if (filled_chain.liberty_count >= 2U) {
                failure_reason = "shared_dame_fill_not_atari";
                return;
            }

            const uint16_t atari_lib = FirstPointIndex(filled_chain.liberties);
            const auto cap_tr =
                PlayMoveWithInfo(fill_tr->next_state, opp, MoveOrPass{atari_lib});
            if (!cap_tr.has_value()) {
                failure_reason = "shared_dame_atari_uncapturable";
                return;
            }
            if (history.has_visited_layout(cap_tr->next_state)) {
                failure_reason = "deadlock_probe_depends_on_superko";
                return;
            }
            if (cap_tr->next_state.simple_ko_point.has_value()) {
                failure_reason = "shared_dame_capture_creates_ko";
                return;
            }
            bool snapback_superko = false;
            if (DoesMoveCauseSnapback(history, cap_tr->next_state, mover, atari_lib, &snapback_superko)) {
                failure_reason = "shared_dame_capture_allows_snapback";
                return;
            }
            if (snapback_superko) {
                failure_reason = "deadlock_probe_depends_on_superko";
                return;
            }
        });
        if (!failure_reason.empty()) {
            return failure_reason;
        }
    }

    // Check non-shared private liberties: any legal play (capture, ko, or non-suicide throw-in)
    // invalidates a clean mutual deadlock.
    for (const Color mover : {defender_color, attacker_color}) {
        const BitMask361& opp_non_shared =
            (mover == defender_color) ? opp_non_shared_for_def : opp_non_shared_for_atk;
        ForEachPoint(opp_non_shared, [&](uint16_t e_idx) {
            if (!failure_reason.empty()) {
                return;
            }
            const auto play_tr = PlayMoveWithInfo(board, mover, MoveOrPass{e_idx});
            if (!play_tr.has_value()) {
                if (play_tr.error().code == BoardErrorCode::kSimpleKoForbidden) {
                    failure_reason = "non_shared_liberty_blocked_by_simple_ko";
                }
                return;
            }
            if (history.has_visited_layout(play_tr->next_state)) {
                failure_reason = "deadlock_probe_depends_on_superko";
                return;
            }
            if (play_tr->captured_count > 0U) {
                failure_reason = "non_shared_liberty_capture_available";
                return;
            }
            if (play_tr->next_state.simple_ko_point.has_value()) {
                failure_reason = "non_shared_liberty_creates_ko";
                return;
            }
            failure_reason = "non_shared_liberty_legal_throw_in_or_approach_available";
        });
        if (!failure_reason.empty()) {
            return failure_reason;
        }
    }

    return {};
}

[[nodiscard]] bool IsSettledTier2StopReason(Tier2BranchStopReason reason) noexcept {
    return reason == Tier2BranchStopReason::kSettled ||
           reason == Tier2BranchStopReason::kRefuted;
}

} // namespace

SekiDameTriggerResult EvaluateSekiDameTrigger(
    const BoardState& unframed_board,
    Color defender_color,
    const BitMask361& target_witness_mask,
    std::span<const float, kBoardIntersections> ownership_defender,
    const SolverConfig& config,
    const BitMask361& artificial_probe_moves,
    const BitMask361& target_carrier_mask) {
    SekiDameTriggerResult out;
    if (!IsPlayableColor(defender_color)) {
        out.reason = "invalid_defender_color";
        return out;
    }

    const BitMask361 clean_art = SanitizeMask(artificial_probe_moves);
    const BitMask361 defender_stones =
        (defender_color == Color::kBlack) ? SanitizeMask(unframed_board.black_stones)
                                          : SanitizeMask(unframed_board.white_stones);
    const BitMask361 explicit_carrier = SanitizeMask(target_carrier_mask);
    const BitMask361 ownership_mask =
        explicit_carrier.empty() ? (SanitizeMask(target_witness_mask) & defender_stones)
                                 : SanitizeMask(target_witness_mask);
    out.target_witness_mask = ownership_mask;
    if (ownership_mask.empty()) {
        out.reason = "empty_target_witness_mask";
        return out;
    }

    const auto target_mean = ComputeMaskOwnershipMean(ownership_mask, ownership_defender);
    if (!target_mean.has_value()) {
        out.reason = "non_finite_target_ownership";
        return out;
    }
    out.target_ownership_mean = *target_mean;
    if (*target_mean + 2e-7 < config.theta_ko_alive) {
        out.reason = "target_ownership_below_ko_alive_threshold";
        return out;
    }

    const BitMask361 carrier_seed =
        explicit_carrier.empty() ? ownership_mask : (explicit_carrier & defender_stones);
    const BitMask361 carrier_stones = FloodFillComponent(carrier_seed, defender_stones);
    out.target_carrier_mask = carrier_stones;
    if (carrier_stones.empty()) {
        out.reason = "empty_target_carrier_mask";
        return out;
    }

    const auto topology = AnalyzeBoardTopology(unframed_board);
    const Color attacker_color = OppositeColor(defender_color);
    const auto benson_atk = ComputeBensonPassAlive(unframed_board, attacker_color);
    if (!topology.has_value() || !benson_atk.has_value()) {
        out.reason = "topology_or_benson_analysis_failed";
        return out;
    }

    const BitMask361 carrier_libs = ChainLibertiesMask(carrier_stones, unframed_board) & ~clean_art;
    if (carrier_libs.empty()) {
        out.reason = "witness_has_no_shared_empty_liberties";
        return out;
    }

    BitMask361 qualifying_attacker_stones;
    BitMask361 qualifying_dame;
    double qualifying_min_dame = 1e9;

    BitMask361 best_candidate_stones;
    BitMask361 best_dame;
    double best_attacker_mean = 1e9;
    double best_min_dame = 1e9;
    bool found_non_benson_dame_chain = false;
    bool saw_benson_dame_chain = false;
    bool found_cold_attacker_chain = false;

    for (const ChainTopology& chain : topology->chains) {
        if (chain.color != attacker_color) {
            continue;
        }
        const BitMask361 shared = carrier_libs & chain.liberties;
        if (shared.empty()) {
            continue;
        }
        if (benson_atk->is_chain_alive(chain.stones)) {
            saw_benson_dame_chain = true;
            continue;
        }
        const auto chain_mean = ComputeMaskOwnershipMean(chain.stones, ownership_defender);
        const auto dame_min = ComputeMinAbsOwnership(shared, ownership_defender);
        if (!chain_mean.has_value() || !dame_min.has_value()) {
            continue;
        }

        found_non_benson_dame_chain = true;
        if (*chain_mean < best_attacker_mean) {
            best_attacker_mean = *chain_mean;
            best_candidate_stones = chain.stones;
            best_dame = shared;
            best_min_dame = *dame_min;
        } else if (*chain_mean == best_attacker_mean && *dame_min < best_min_dame) {
            best_min_dame = *dame_min;
        }

        if (*chain_mean - 2e-7 <= config.theta_ko_dead) {
            found_cold_attacker_chain = true;
            if (*dame_min < config.theta_dame_neutral) {
                qualifying_attacker_stones = qualifying_attacker_stones | chain.stones;
                qualifying_dame = qualifying_dame | shared;
                qualifying_min_dame = std::min(qualifying_min_dame, *dame_min);
            }
        }
    }

    if (!qualifying_dame.empty() && !qualifying_attacker_stones.empty()) {
        const auto combined_mean =
            ComputeMaskOwnershipMean(qualifying_attacker_stones, ownership_defender);
        out.triggered = true;
        out.reason = "dame_neutrality_trigger_satisfied";
        out.shared_dame_mask = qualifying_dame;
        out.candidate_attacker_chains_mask = qualifying_attacker_stones;
        out.attacker_inner_ownership_mean = combined_mean.value_or(config.theta_ko_dead);
        out.min_abs_dame_ownership = qualifying_min_dame;
        return out;
    }

    if (!found_non_benson_dame_chain) {
        out.reason = saw_benson_dame_chain ? "only_benson_alive_attacker_shares_dame"
                                           : "no_non_benson_attacker_shares_dame";
        return out;
    }

    out.candidate_attacker_chains_mask = best_candidate_stones;
    out.shared_dame_mask = best_dame;
    out.attacker_inner_ownership_mean = best_attacker_mean;
    out.min_abs_dame_ownership = best_min_dame;
    out.reason = found_cold_attacker_chain ? "shared_dame_ownership_not_neutral"
                                           : "attacker_inner_ownership_above_ko_dead_threshold";
    return out;
}

SekiCheckOutcome CheckSekiStructure(const SekiCheckInput& input) {
    SekiCheckOutcome out;
    if (input.ctx == nullptr) {
        out.reason = "missing_resolved_problem_context";
        return out;
    }
    if (!input.tier2_settled) {
        out.reason = "tier2_not_settled";
        return out;
    }
    if (!IsSettledTier2StopReason(input.tier2_stop_reason)) {
        out.reason = "tier2_stop_reason_not_settled";
        return out;
    }
    if (!input.critical_replies_verified) {
        out.reason = "critical_replies_unverified";
        return out;
    }
    if (input.branch_status_flipped) {
        out.reason = "branch_status_flipped";
        return out;
    }
    if (input.framed_pv.empty()) {
        out.reason = "missing_framed_pv";
        return out;
    }

    const BitMask361 artificial_mask = SanitizeMask(input.artificial_probe_moves);
    const BitMask361 roi_mask = SanitizeMask(input.roi_mask);

    SurvivalTracker replay_tracker = input.ctx->survival_tracker;
    for (const MoveOrPass mv : input.framed_pv) {
        if (!mv.is_pass()) {
            if (!mv.is_valid()) {
                out.reason = "invalid_pv_move";
                return out;
            }
            if (artificial_mask.test(mv.index)) {
                out.reason = "artificial_probe_move_dependency";
                return out;
            }
            if (input.has_valid_roi && !roi_mask.test(mv.index)) {
                out.reason = "out_of_roi_move_dependency";
                return out;
            }
        }
        const auto play_res = replay_tracker.play(mv);
        if (!play_res.has_value()) {
            out.reason = "unframed_replay_conflict_or_psk_illegal";
            return out;
        }
    }

    const BoardState& unframed_board = replay_tracker.board();
    out.terminal_unframed_board = unframed_board;

    const SurvivalSnapshot snap = replay_tracker.snapshot();
    const Color defender_color = input.ctx->target.defender_color;

    if (input.ctx->target.survival_semantics == SurvivalSemantics::kKeepOriginalChain) {
        if (!snap.all_original_chains_surviving) {
            out.reason = "original_chain_not_surviving_after_pv";
            return out;
        }
        out.witness_stones = snap.current_original_carrier_stones;
    } else {
        out.witness_stones = snap.attributed_zone_witness_stones;
    }

    if (out.witness_stones.empty()) {
        out.reason = "empty_witness_stones_after_unframed_replay";
        return out;
    }

    // Step 1: Benson pass-alive or >= 2 verified independent true eyes -> strictly not seki.
    const auto rule_proof = EvaluateOriginalBoardProof(replay_tracker);
    const auto benson_def = ComputeBensonPassAlive(unframed_board, defender_color);
    const auto topology = AnalyzeBoardTopology(unframed_board);
    if (!topology.has_value() || !benson_def.has_value()) {
        out.reason = "terminal_board_topology_failed";
        return out;
    }

    if ((rule_proof.has_value() && rule_proof->proven &&
         rule_proof->status == LifeStatus::kUnconditionalAlive) ||
        benson_def->are_all_stones_alive(out.witness_stones)) {
        out.result = SekiCheckResult::kNotSeki;
        out.evidence_level = EvidenceLevel::kEngineEstimated;
        out.reason = "witness_is_benson_pass_alive";
        return out;
    }

    out.independent_true_eye_count = CountVerifiedIndependentTrueEyes(
        unframed_board, *topology, defender_color, out.witness_stones);
    if (out.independent_true_eye_count >= 2U) {
        out.result = SekiCheckResult::kNotSeki;
        out.evidence_level = EvidenceLevel::kEngineEstimated;
        out.reason = "verified_two_or_more_independent_true_eyes";
        return out;
    }

    // Step 2: Shared dame mutual deadlock verification (excluding throw-in / ko / snapback).
    const std::string deadlock_error = VerifyMutualSharedDameDeadlock(
        replay_tracker.history(),
        unframed_board,
        *topology,
        defender_color,
        out.witness_stones,
        artificial_mask,
        &out.shared_dame_mask,
        &out.mutual_attacker_stones);
    if (!deadlock_error.empty()) {
        out.result = SekiCheckResult::kIndeterminate;
        out.evidence_level = EvidenceLevel::kUnresolved;
        out.reason = deadlock_error;
        return out;
    }

    out.result = SekiCheckResult::kLikelySeki;
    out.evidence_level = EvidenceLevel::kEngineEstimated;
    out.reason = "confirmed_unframed_mutual_shared_dame_deadlock";
    return out;
}

} // namespace tsumego::v1
