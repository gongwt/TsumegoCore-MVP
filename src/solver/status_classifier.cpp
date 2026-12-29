#include "solver/status_classifier.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "solver/budget_tracker.hpp"
#include "topology/benson.hpp"

namespace tsumego::v1 {
namespace {

inline constexpr double kFloatBoundaryEpsilon = 2e-7;
inline constexpr double kMinSubstantiatedKoDelta = 1e-6;
inline constexpr uint16_t kValidDefinedStatusMask =
    static_cast<uint16_t>(1U << static_cast<uint8_t>(LifeStatus::kUnconditionalAlive)) |
    static_cast<uint16_t>(1U << static_cast<uint8_t>(LifeStatus::kDefenderFavorableKo)) |
    static_cast<uint16_t>(1U << static_cast<uint8_t>(LifeStatus::kSeki)) |
    static_cast<uint16_t>(1U << static_cast<uint8_t>(LifeStatus::kDefenderUnfavorableKo)) |
    static_cast<uint16_t>(1U << static_cast<uint8_t>(LifeStatus::kDead));

[[nodiscard]] constexpr uint16_t StatusToBit(LifeStatus status) noexcept {
    return static_cast<uint16_t>(1U << static_cast<uint8_t>(status));
}

[[nodiscard]] constexpr bool IsSettledTier2StopReason(Tier2BranchStopReason reason) noexcept {
    return reason == Tier2BranchStopReason::kSettled ||
           reason == Tier2BranchStopReason::kRefuted;
}

[[nodiscard]] constexpr uint8_t ComputeStatusRank(
    LifeStatus status,
    ProblemPolarity resolved_polarity,
    LifePreferenceOrder preference_order) noexcept {
    if (status == LifeStatus::kUnknown) {
        return 0U;
    }
    uint8_t live_rank = 0U;
    switch (status) {
    case LifeStatus::kUnconditionalAlive:
        live_rank = 5U;
        break;
    case LifeStatus::kDefenderFavorableKo:
        live_rank = (preference_order == LifePreferenceOrder::kSekiOverKo) ? 3U : 4U;
        break;
    case LifeStatus::kSeki:
        live_rank = (preference_order == LifePreferenceOrder::kSekiOverKo) ? 4U : 3U;
        break;
    case LifeStatus::kDefenderUnfavorableKo:
        live_rank = 2U;
        break;
    case LifeStatus::kDead:
        live_rank = 1U;
        break;
    case LifeStatus::kUnknown:
        return 0U;
    }
    if (resolved_polarity == ProblemPolarity::kKill) {
        return static_cast<uint8_t>(6U - live_rank);
    }
    return live_rank;
}

[[nodiscard]] bool StatusSatisfiesProblemObjective(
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
        return (problem.acceptable_statuses & StatusToBit(status)) != 0U;
    }
    if (resolved_polarity == ProblemPolarity::kLive) {
        return status == LifeStatus::kUnconditionalAlive;
    }
    if (resolved_polarity == ProblemPolarity::kKill) {
        return status == LifeStatus::kDead;
    }
    return false;
}

[[nodiscard]] bool SameMoveHistory(
    std::span<const ColoredMove> a,
    std::span<const ColoredMove> b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].color != b[i].color || a[i].move != b[i].move) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool SameBoardHistory(
    const BoardHistory& a,
    const BoardHistory& b) noexcept {
    return SanitizeMask(a.initial_board().black_stones) ==
               SanitizeMask(b.initial_board().black_stones) &&
           SanitizeMask(a.initial_board().white_stones) ==
               SanitizeMask(b.initial_board().white_stones) &&
           a.initial_board().simple_ko_point == b.initial_board().simple_ko_point &&
           a.initial_to_play() == b.initial_to_play() &&
           SanitizeMask(a.board().black_stones) == SanitizeMask(b.board().black_stones) &&
           SanitizeMask(a.board().white_stones) == SanitizeMask(b.board().white_stones) &&
           a.board().simple_ko_point == b.board().simple_ko_point &&
           a.to_play() == b.to_play() &&
           SameMoveHistory(a.move_history(), b.move_history()) &&
           a.unique_layout_count() == b.unique_layout_count() &&
           a.psk_set_hash() == b.psk_set_hash() &&
           a.superko_banned_mask() == b.superko_banned_mask();
}

[[nodiscard]] bool SameResolvedTarget(
    const ResolvedTarget& a,
    const ResolvedTarget& b) noexcept {
    return a.defender_color == b.defender_color &&
           a.attacker_color == b.attacker_color &&
           a.resolved_polarity == b.resolved_polarity &&
           a.survival_semantics == b.survival_semantics &&
           a.target_coord == b.target_coord &&
           a.explicit_target_zone == b.explicit_target_zone &&
           SanitizeMask(a.target_zone) == SanitizeMask(b.target_zone) &&
           SanitizeMask(a.original_target_stones) == SanitizeMask(b.original_target_stones) &&
           a.original_target_chain_masks == b.original_target_chain_masks;
}

[[nodiscard]] bool MatchesRootContext(
    const ResolvedProblemContext& ctx,
    const ResolvedProblemContext& fresh_root) noexcept {
    return SanitizeMask(ctx.topology.board.black_stones) ==
               SanitizeMask(fresh_root.topology.board.black_stones) &&
           SanitizeMask(ctx.topology.board.white_stones) ==
               SanitizeMask(fresh_root.topology.board.white_stones) &&
           ctx.topology.board.simple_ko_point == fresh_root.topology.board.simple_ko_point &&
           SameBoardHistory(ctx.history.history, fresh_root.history.history) &&
           SameBoardHistory(ctx.survival_tracker.history(),
                            fresh_root.survival_tracker.history()) &&
           ctx.history.history_assumption == fresh_root.history.history_assumption &&
           SanitizeMask(ctx.survival_tracker.surviving_original_stones()) ==
               SanitizeMask(fresh_root.survival_tracker.surviving_original_stones()) &&
           SameResolvedTarget(ctx.target, fresh_root.target) &&
           SameResolvedTarget(ctx.survival_tracker.target(), fresh_root.target);
}

[[nodiscard]] bool IsProbeSampleUsable(
    const ProbeSampleEvidence& sample,
    ProbeVariant expected_variant,
    MoveOrPass candidate_move,
    uint32_t min_visits) noexcept {
    if (sample.probe != expected_variant || !sample.ownership_defender.has_value()) {
        return false;
    }
    if (!sample.pv.empty() && sample.pv[0] != candidate_move) {
        return false;
    }
    return sample.visits >= min_visits;
}

[[nodiscard]] bool ResolveAuthenticatedZoneWitness(
    const ResolvedProblemContext& fresh_ctx,
    MoveOrPass candidate_move,
    const ProbeSampleEvidence& sample,
    const std::optional<BitMask361>& supplied_mask,
    const BitMask361& artificial_mask,
    const BitMask361& roi_mask,
    bool has_valid_roi,
    BitMask361* out_mask,
    std::string* out_error) {
    SurvivalTracker tracker = fresh_ctx.survival_tracker;
    std::vector<MoveOrPass> fallback_line;
    std::span<const MoveOrPass> line = sample.pv;
    if (line.empty()) {
        fallback_line.push_back(candidate_move);
        line = fallback_line;
    } else if (line[0] != candidate_move) {
        *out_error = "zone_witness_pv_root_move_mismatch";
        return false;
    }

    for (const MoveOrPass mv : line) {
        if (!mv.is_pass()) {
            if (!mv.is_valid()) {
                *out_error = "zone_witness_invalid_move";
                return false;
            }
            if (artificial_mask.test(mv.index)) {
                *out_error = "zone_witness_artificial_move_dependency";
                return false;
            }
            if (has_valid_roi && !roi_mask.test(mv.index)) {
                *out_error = "zone_witness_out_of_roi_dependency";
                return false;
            }
        }
        if (!tracker.play(mv).has_value()) {
            *out_error = "zone_witness_unframed_replay_illegal_or_psk";
            return false;
        }
    }

    const BitMask361 authoritative =
        SanitizeMask(tracker.snapshot().attributed_zone_witness_stones);
    if (supplied_mask.has_value() && SanitizeMask(*supplied_mask) != authoritative) {
        *out_error = "supplied_zone_witness_mismatch";
        return false;
    }

    *out_mask = authoritative;
    return true;
}

[[nodiscard]] std::optional<double> ComputeFixedMaskMean(
    const BitMask361& mask,
    const ProbeSampleEvidence& sample) noexcept {
    if (!sample.ownership_defender.has_value()) {
        return std::nullopt;
    }
    const uint32_t count = static_cast<uint32_t>(mask.count());
    if (count == 0U) {
        return std::nullopt;
    }
    const auto& ownership = *sample.ownership_defender;
    double sum = 0.0;
    bool valid = true;
    ForEachPoint(mask, [&](uint16_t idx) {
        const double v = static_cast<double>(ownership[idx]);
        if (!std::isfinite(v)) {
            valid = false;
            return;
        }
        sum += v;
    });
    if (!valid) {
        return std::nullopt;
    }
    return sum / static_cast<double>(count);
}

struct PvTerminalAudit {
    bool has_pv = false;
    bool replayed_ok = false;
    std::string replay_error;
    bool proven_dead = false;
    bool proven_alive = false;
    bool empty_zone_witness = false;
    bool settled_and_verified = false;
};

[[nodiscard]] StatusClassificationResult FinalizeResult(
    StatusClassificationResult out,
    const StatusClassificationInput& input,
    const PvTerminalAudit* pv_audit = nullptr) {
    if (out.status != LifeStatus::kUnknown &&
        out.evidence_level != EvidenceLevel::kRuleProven &&
        input.problem != nullptr) {
        if (pv_audit != nullptr && pv_audit->has_pv) {
            if (!pv_audit->replayed_ok) {
                out.status = LifeStatus::kUnknown;
                out.evidence_level = EvidenceLevel::kUnresolved;
                out.classification_reason = "pv_replay_failed:" + pv_audit->replay_error;
            } else {
                const bool contradicts_terminal_proof =
                    ((out.status == LifeStatus::kUnconditionalAlive) &&
                     (pv_audit->proven_dead ||
                      (pv_audit->settled_and_verified && pv_audit->empty_zone_witness))) ||
                    ((out.status == LifeStatus::kSeki) &&
                     (pv_audit->proven_dead || pv_audit->proven_alive ||
                      (pv_audit->settled_and_verified && pv_audit->empty_zone_witness))) ||
                    ((out.status == LifeStatus::kDefenderFavorableKo) &&
                     (pv_audit->proven_dead ||
                      (pv_audit->settled_and_verified && pv_audit->empty_zone_witness))) ||
                    ((out.status == LifeStatus::kDefenderUnfavorableKo) &&
                     pv_audit->proven_alive) ||
                    ((out.status == LifeStatus::kDead) && pv_audit->proven_alive);
                if (contradicts_terminal_proof) {
                    out.status = LifeStatus::kUnknown;
                    out.evidence_level = EvidenceLevel::kUnresolved;
                    out.classification_reason =
                        "pv_terminal_proof_contradicts_engine_classification";
                }
            }
        }
        if (out.status != LifeStatus::kUnknown) {
            const uint8_t out_rank = ComputeStatusRank(
                out.status, input.resolved_polarity, input.problem->preference_order);
            if (input.has_tier2_override) {
                const uint8_t tier2_rank = ComputeStatusRank(
                    input.tier2_status, input.resolved_polarity, input.problem->preference_order);
                if (tier2_rank == 0U || out_rank > tier2_rank) {
                    out.status = LifeStatus::kUnknown;
                    out.evidence_level = EvidenceLevel::kUnresolved;
                    out.classification_reason = "tier2_refutation_ceiling_blocks_higher_status";
                }
            }
            if (out.status != LifeStatus::kUnknown &&
                input.tier2_stop_reason == Tier2BranchStopReason::kRefuted &&
                out_rank >= 5U) {
                out.status = LifeStatus::kUnknown;
                out.evidence_level = EvidenceLevel::kUnresolved;
                out.classification_reason = "refuted_branch_cannot_recover_theoretical_best";
            }
        }
    }
    if (out.seki_check_reason.empty()) {
        out.seki_check_reason = "not_evaluated";
    }
    if (input.problem != nullptr) {
        out.satisfies_target =
            StatusSatisfiesProblemObjective(*input.problem, input.resolved_polarity, out.status);
    }
    out.solver_facing_label = FormatSolverFacingStatusLabel(out.status, input.resolved_polarity);
    return out;
}

[[nodiscard]] bool ReplaySimpleMoveSequence(
    SurvivalTracker tracker,
    std::span<const MoveOrPass> moves,
    const BitMask361& artificial_mask,
    const BitMask361& roi_mask,
    bool has_valid_roi,
    SurvivalTracker* out_terminal,
    std::string* out_error) {
    for (const MoveOrPass mv : moves) {
        if (!mv.is_pass()) {
            if (!mv.is_valid()) {
                *out_error = "invalid_pv_move";
                return false;
            }
            if (artificial_mask.test(mv.index)) {
                *out_error = "artificial_move_in_pv";
                return false;
            }
            if (has_valid_roi && !roi_mask.test(mv.index)) {
                *out_error = "out_of_roi_move_in_pv";
                return false;
            }
        }
        if (!tracker.play(mv).has_value()) {
            *out_error = "illegal_or_psk_move_in_pv";
            return false;
        }
    }
    *out_terminal = std::move(tracker);
    return true;
}

[[nodiscard]] bool VerifySingleKoExchangeReplay(
    const TsumegoProblem* problem,
    const FramedProbeSet* framed,
    const ResolvedProblemContext& fresh_ctx,
    MoveOrPass candidate_move,
    const KoExchangeWitnessInput& kw,
    const BitMask361& artificial_mask,
    const BitMask361& roi_mask,
    bool has_valid_roi,
    std::string* out_error) {
    if (kw.ko_replay_moves.empty()) {
        *out_error = "missing_ko_replay_moves";
        return false;
    }
    if (kw.ko_replay_moves[0] != candidate_move) {
        *out_error = "ko_replay_root_move_mismatch";
        return false;
    }
    if (kw.answered_branch.replay_moves.size() < 3U) {
        *out_error = "missing_ko_answered_branch_replay";
        return false;
    }
    if (kw.ignored_branch.replay_moves.size() < 2U) {
        *out_error = "missing_ko_ignored_branch_replay";
        return false;
    }

    SurvivalTracker ko_tracker = fresh_ctx.survival_tracker;
    std::optional<Color> actual_first_capture_side;
    std::optional<BitMask361> primary_ko_pair;

    for (const MoveOrPass mv : kw.ko_replay_moves) {
        if (!mv.is_pass()) {
            if (!mv.is_valid()) {
                *out_error = "invalid_ko_replay_move";
                return false;
            }
            if (artificial_mask.test(mv.index)) {
                *out_error = "ko_replay_uses_artificial_probe_move";
                return false;
            }
            if (has_valid_roi && !roi_mask.test(mv.index)) {
                *out_error = "ko_replay_leaves_roi";
                return false;
            }
        }
        const Color mover = ko_tracker.to_play();
        const auto tr = ko_tracker.play(mv);
        if (!tr.has_value()) {
            *out_error = "ko_replay_illegal_or_psk_conflict";
            return false;
        }
        if (!mv.is_pass() && tr->captured_count == 1U &&
            tr->next_state.simple_ko_point.has_value()) {
            const BitMask361 pair = SinglePointMask(mv.to_coord()) |
                                    SinglePointMask(*tr->next_state.simple_ko_point);
            if (!primary_ko_pair.has_value()) {
                primary_ko_pair = pair;
                actual_first_capture_side = mover;
            } else if (*primary_ko_pair != pair) {
                *out_error = "multiple_distinct_kos_in_ko_replay";
                return false;
            }
        }
    }

    if (!primary_ko_pair.has_value() || !actual_first_capture_side.has_value() ||
        !ko_tracker.board().simple_ko_point.has_value()) {
        *out_error = "ko_replay_did_not_produce_active_single_ko";
        return false;
    }
    const auto ko_proof = EvaluateOriginalBoardProof(ko_tracker);
    if (!ko_proof.has_value() || ko_proof->proven) {
        *out_error = "ko_replay_position_already_rule_settled";
        return false;
    }
    const Coord actual_ko_coord = *ko_tracker.board().simple_ko_point;
    if (*actual_first_capture_side != *kw.first_capture_side) {
        *out_error = "ko_first_capture_side_mismatch";
        return false;
    }
    if (ko_tracker.to_play() != *kw.first_threat_side) {
        *out_error = "ko_first_threat_side_mismatch";
        return false;
    }

    auto validate_branch_terminal =
        [&](const KoBranchSummary& branch,
            const SurvivalTracker& terminal_tracker,
            const char* branch_name) -> bool {
        const auto proof = EvaluateOriginalBoardProof(terminal_tracker);
        if (!proof.has_value()) {
            *out_error = std::string(branch_name) + "_terminal_proof_evaluation_failed";
            return false;
        }
        const SurvivalSnapshot snap = terminal_tracker.snapshot();
        const bool keep_orig =
            (fresh_ctx.target.survival_semantics == SurvivalSemantics::kKeepOriginalChain);
        const bool proven_dead =
            (proof->proven && proof->status == LifeStatus::kDead) ||
            (keep_orig && snap.all_original_chains_captured);
        const bool proven_alive =
            (proof->proven && proof->status == LifeStatus::kUnconditionalAlive);
        if (proven_dead && branch.favorable_to_defender) {
            *out_error =
                std::string(branch_name) + "_claims_defender_favorable_despite_dead_target";
            return false;
        }
        if (proven_alive && !branch.favorable_to_defender) {
            *out_error =
                std::string(branch_name) + "_claims_attacker_favorable_despite_alive_target";
            return false;
        }
        if (!keep_orig && branch.favorable_to_defender &&
            snap.attributed_zone_witness_stones.empty()) {
            *out_error =
                std::string(branch_name) + "_claims_defender_favorable_with_no_zone_witness";
            return false;
        }
        return true;
    };

    if (kw.framed_template_exchange.has_value()) {
        if (problem == nullptr || framed == nullptr || !has_valid_roi) {
            *out_error = "missing_framed_probe_context_for_ko_template_exchange";
            return false;
        }
        const FramedKoTemplateExchangeWitness& ft = *kw.framed_template_exchange;
        const FramedProbe& eq_probe = framed->probe(ProbeVariant::kEqual);
        if (ft.equal_bank_slot_index >= eq_probe.ko_bank.slots.size()) {
            *out_error = "framed_ko_template_slot_index_out_of_range";
            return false;
        }
        const KoThreatSlot& slot = eq_probe.ko_bank.slots[ft.equal_bank_slot_index];
        if (slot.template_id.empty() || slot.template_id != ft.template_id ||
            slot.owner != *kw.first_threat_side) {
            *out_error = "framed_ko_template_slot_identity_mismatch";
            return false;
        }
        bool slot_verified = false;
        for (const KoThreatVerificationRecord& rec : eq_probe.ko_bank.verification_records) {
            if (rec.slot_index == ft.equal_bank_slot_index &&
                rec.template_id == slot.template_id && rec.passed &&
                rec.response_branch.settled && rec.ignore_branch.settled &&
                rec.actual_threat_swing > 0) {
                slot_verified = true;
                break;
            }
        }
        if (!slot_verified) {
            *out_error = "framed_ko_template_slot_not_f3_verified";
            return false;
        }

        const auto base_q = BuildProbeKataGoQuery(
            *problem,
            fresh_ctx,
            eq_probe,
            "ko_exchange_verify",
            1U,
            KataGoOverrideSettings{},
            std::nullopt);
        if (!base_q.has_value()) {
            *out_error = "framed_ko_query_init_failed";
            return false;
        }
        auto fh_res = BoardHistory::from_setup(base_q->initial_framed_board, base_q->initial_player);
        if (!fh_res.has_value()) {
            *out_error = "framed_ko_history_init_failed";
            return false;
        }
        BoardHistory framed_ko_hist = *fh_res;
        for (const ColoredMove& pre : base_q->moves) {
            if (pre.color != framed_ko_hist.to_play() || !framed_ko_hist.play(pre.move).has_value()) {
                *out_error = "framed_ko_pre_moves_replay_failed";
                return false;
            }
        }
        auto is_allowed_eq = [&](Color side, MoveOrPass mv) noexcept -> bool {
            if (mv.is_pass()) {
                return (side == Color::kBlack) ? eq_probe.allow_moves.allow_pass_black
                                               : eq_probe.allow_moves.allow_pass_white;
            }
            if (!mv.is_valid()) {
                return false;
            }
            const BitMask361& allow =
                (side == Color::kBlack) ? eq_probe.allow_moves.black_coords
                                        : eq_probe.allow_moves.white_coords;
            return allow.test(mv.index);
        };
        for (const MoveOrPass mv : kw.ko_replay_moves) {
            const Color side = framed_ko_hist.to_play();
            if (!is_allowed_eq(side, mv) || !framed_ko_hist.play(mv).has_value()) {
                *out_error = "framed_ko_prefix_replay_failed";
                return false;
            }
        }

        const BitMask361 clean_roi = SanitizeMask(roi_mask);
        auto roi_matches_unframed = [&](const BoardState& framed_b,
                                        const BoardState& unframed_b) noexcept -> bool {
            return (SanitizeMask(framed_b.black_stones) & clean_roi) ==
                       (SanitizeMask(unframed_b.black_stones) & clean_roi) &&
                   (SanitizeMask(framed_b.white_stones) & clean_roi) ==
                       (SanitizeMask(unframed_b.white_stones) & clean_roi);
        };
        if (framed_ko_hist.to_play() != ko_tracker.to_play() ||
            !roi_matches_unframed(framed_ko_hist.board(), ko_tracker.board())) {
            *out_error = "framed_ko_prefix_roi_projection_mismatch";
            return false;
        }

        // Exact expected F3 answered and ignored branches.
        const std::array<MoveOrPass, 3> expected_ans{
            MoveOrPass::from_coord(slot.trigger_move),
            MoveOrPass::from_coord(slot.response_move),
            MoveOrPass::from_coord(actual_ko_coord),
        };
        if (kw.answered_branch.replay_moves.size() != 3U ||
            kw.answered_branch.replay_moves[0] != expected_ans[0] ||
            kw.answered_branch.replay_moves[1] != expected_ans[1] ||
            kw.answered_branch.replay_moves[2] != expected_ans[2]) {
            *out_error = "ko_answered_branch_does_not_match_f3_slot";
            return false;
        }
        if (ft.ko_resolve_move.is_pass() || !ft.ko_resolve_move.is_valid() ||
            artificial_mask.test(ft.ko_resolve_move.index) ||
            !clean_roi.test(ft.ko_resolve_move.index)) {
            *out_error = "ko_resolve_move_invalid_or_outside_roi";
            return false;
        }
        const std::array<MoveOrPass, 3> expected_ign{
            MoveOrPass::from_coord(slot.trigger_move),
            ft.ko_resolve_move,
            MoveOrPass::from_coord(slot.ignore_cashin_move),
        };
        if (kw.ignored_branch.replay_moves.size() != 3U ||
            kw.ignored_branch.replay_moves[0] != expected_ign[0] ||
            kw.ignored_branch.replay_moves[1] != expected_ign[1] ||
            kw.ignored_branch.replay_moves[2] != expected_ign[2]) {
            *out_error = "ko_ignored_branch_does_not_match_f3_slot";
            return false;
        }

        // 1) Framed answered branch replay + unframed ROI projection check.
        BoardHistory framed_ans = framed_ko_hist;
        for (std::size_t i = 0; i < 3U; ++i) {
            const Color mover = framed_ans.to_play();
            const MoveOrPass mv = expected_ans[i];
            if (!is_allowed_eq(mover, mv)) {
                *out_error = "ko_answered_branch_move_not_in_allow_moves";
                return false;
            }
            const auto tr = framed_ans.play(mv);
            if (!tr.has_value()) {
                *out_error = "ko_answered_branch_framed_replay_failed";
                return false;
            }
            if (i < 2U && !roi_matches_unframed(framed_ans.board(), ko_tracker.board())) {
                *out_error = "ko_answered_branch_template_mutated_roi";
                return false;
            }
            if (i == 2U) {
                if (mover != *kw.first_threat_side || tr->captured_count != 1U ||
                    !tr->next_state.simple_ko_point.has_value()) {
                    *out_error = "ko_answered_branch_failed_ko_recapture";
                    return false;
                }
                const BitMask361 pair = SinglePointMask(actual_ko_coord) |
                                        SinglePointMask(*tr->next_state.simple_ko_point);
                if (pair != *primary_ko_pair) {
                    *out_error = "ko_answered_branch_recaptured_different_ko";
                    return false;
                }
            }
        }

        BoardState proj_ans_pre = ko_tracker.board();
        proj_ans_pre.simple_ko_point.reset();
        const auto proj_recap = PlayMoveWithInfo(
            proj_ans_pre, *kw.first_threat_side, MoveOrPass::from_coord(actual_ko_coord));
        if (!proj_recap.has_value() || proj_recap->captured_count != 1U ||
            !proj_recap->next_state.simple_ko_point.has_value()) {
            *out_error = "ko_answered_branch_unframed_projection_failed";
            return false;
        }
        const BitMask361 proj_pair =
            SinglePointMask(actual_ko_coord) |
            SinglePointMask(*proj_recap->next_state.simple_ko_point);
        if (proj_pair != *primary_ko_pair ||
            !roi_matches_unframed(framed_ans.board(), proj_recap->next_state)) {
            *out_error = "ko_answered_branch_roi_projection_mismatch";
            return false;
        }

        const SurvivalSnapshot ko_snap = ko_tracker.snapshot();
        const bool keep_orig =
            (fresh_ctx.target.survival_semantics == SurvivalSemantics::kKeepOriginalChain);
        const auto ans_benson = ComputeBensonPassAlive(
            proj_recap->next_state, fresh_ctx.target.defender_color);
        if (!ans_benson.has_value()) {
            *out_error = "ko_answered_branch_terminal_proof_evaluation_failed";
            return false;
        }
        bool ans_proven_dead = false;
        bool ans_proven_alive = false;
        BitMask361 ans_zone_witness;
        if (keep_orig) {
            const BitMask361 surv_orig =
                SanitizeMask(ko_snap.surviving_original_stones) & ~proj_recap->captured_stones;
            if (surv_orig.empty()) {
                ans_proven_dead = true;
            } else {
                bool all_orig_surviving = !fresh_ctx.target.original_target_chain_masks.empty();
                for (const BitMask361& cm : fresh_ctx.target.original_target_chain_masks) {
                    if ((SanitizeMask(cm) & surv_orig).empty()) {
                        all_orig_surviving = false;
                        break;
                    }
                }
                const BitMask361 def_stones =
                    SanitizeMask((fresh_ctx.target.defender_color == Color::kBlack)
                                     ? proj_recap->next_state.black_stones
                                     : proj_recap->next_state.white_stones);
                const BitMask361 carriers = FloodFillComponent(surv_orig & def_stones, def_stones);
                if (all_orig_surviving && !carriers.empty() &&
                    ans_benson->are_all_stones_alive(carriers)) {
                    ans_proven_alive = true;
                }
            }
        } else {
            const BitMask361 def_stones =
                SanitizeMask((fresh_ctx.target.defender_color == Color::kBlack)
                                 ? proj_recap->next_state.black_stones
                                 : proj_recap->next_state.white_stones);
            BitMask361 seeds = SanitizeMask(ko_snap.attributed_zone_witness_stones) &
                               ~proj_recap->captured_stones;
            if (*kw.first_threat_side == fresh_ctx.target.defender_color &&
                fresh_ctx.target.target_zone.test(actual_ko_coord)) {
                seeds.set(actual_ko_coord);
            }
            ans_zone_witness = FloodFillComponent(seeds & def_stones, def_stones);
            for (const BitMask361& alive_c : ans_benson->alive_chains) {
                if (!(alive_c & ans_zone_witness).empty()) {
                    ans_proven_alive = true;
                    break;
                }
            }
        }
        if (ans_proven_dead && kw.answered_branch.favorable_to_defender) {
            *out_error = "ko_answered_branch_claims_defender_favorable_despite_dead_target";
            return false;
        }
        if (ans_proven_alive && !kw.answered_branch.favorable_to_defender) {
            *out_error = "ko_answered_branch_claims_attacker_favorable_despite_alive_target";
            return false;
        }
        if (!keep_orig && kw.answered_branch.favorable_to_defender && ans_zone_witness.empty()) {
            *out_error = "ko_answered_branch_claims_defender_favorable_with_no_zone_witness";
            return false;
        }

        // 2) Framed ignored branch replay + unframed ROI projection check.
        BoardHistory framed_ign = framed_ko_hist;
        SurvivalTracker ign_proj = ko_tracker;
        for (std::size_t i = 0; i < 3U; ++i) {
            const Color mover = framed_ign.to_play();
            const MoveOrPass mv = expected_ign[i];
            if (!is_allowed_eq(mover, mv)) {
                *out_error = "ko_ignored_branch_move_not_in_allow_moves";
                return false;
            }
            const auto ftr = framed_ign.play(mv);
            if (!ftr.has_value()) {
                *out_error = "ko_ignored_branch_framed_replay_failed";
                return false;
            }
            const MoveOrPass proj_mv = (i == 1U) ? ft.ko_resolve_move : MoveOrPass::pass();
            const auto utr = ign_proj.play(proj_mv);
            if (!utr.has_value()) {
                *out_error = "ko_ignored_branch_unframed_projection_failed";
                return false;
            }
            if (i == 0U && mover != *kw.first_threat_side) {
                *out_error = "ko_ignored_branch_threat_side_mismatch";
                return false;
            }
            if (i == 1U) {
                if (mover != *kw.first_capture_side || ign_proj.board().simple_ko_point.has_value()) {
                    *out_error = "ko_ignored_branch_did_not_clear_ko";
                    return false;
                }
                if (!proj_mv.is_pass() && utr->captured_count == 1U &&
                    utr->next_state.simple_ko_point.has_value()) {
                    const BitMask361 pair =
                        SinglePointMask(proj_mv.to_coord()) |
                        SinglePointMask(*utr->next_state.simple_ko_point);
                    if (pair != *primary_ko_pair) {
                        *out_error = "ko_ignored_branch_triggered_second_ko";
                        return false;
                    }
                }
                const auto board_recap = PlayMoveWithInfo(
                    ign_proj.board(), *kw.first_threat_side, MoveOrPass::from_coord(actual_ko_coord));
                const bool primary_ko_still_recapturable =
                    board_recap.has_value() &&
                    !(board_recap->captured_stones & *primary_ko_pair).empty();
                const auto ign_i1_proof = EvaluateOriginalBoardProof(ign_proj);
                const bool target_settled_at_i1 = ign_i1_proof.has_value() && ign_i1_proof->proven;
                if (primary_ko_still_recapturable && !target_settled_at_i1) {
                    *out_error = "ko_ignored_branch_move_did_not_resolve_ko";
                    return false;
                }
            }
        }
        if (!roi_matches_unframed(framed_ign.board(), ign_proj.board())) {
            *out_error = "ko_ignored_branch_roi_projection_mismatch";
            return false;
        }
        return validate_branch_terminal(kw.ignored_branch, ign_proj, "ko_ignored_branch");
    }

    // Legacy unframed ROI-local single-ko witness validation (preserved for T4.4 standalone callers).
    // Require identical initiating threat move AND distinct exchange choices across branches.
    if (kw.answered_branch.replay_moves[0] != kw.ignored_branch.replay_moves[0]) {
        *out_error = "ko_branches_threat_move_mismatch";
        return false;
    }
    if (kw.answered_branch.replay_moves[1] == kw.ignored_branch.replay_moves[1]) {
        *out_error = "ko_branches_must_have_distinct_responses";
        return false;
    }

    // Verify answered branch: threat -> engaged response -> recapture at actual_ko_coord.
    SurvivalTracker ans_tracker = ko_tracker;
    BitMask361 threat_captured_stones;
    for (std::size_t i = 0; i < kw.answered_branch.replay_moves.size(); ++i) {
        const MoveOrPass mv = kw.answered_branch.replay_moves[i];
        if (i < 3U && mv.is_pass()) {
            *out_error = "ko_answered_branch_unexpected_pass";
            return false;
        }
        if (!mv.is_pass()) {
            if (!mv.is_valid()) {
                *out_error = "ko_answered_branch_invalid_move";
                return false;
            }
            if (artificial_mask.test(mv.index)) {
                *out_error = "ko_answered_branch_uses_artificial_move";
                return false;
            }
            if (has_valid_roi && !roi_mask.test(mv.index)) {
                *out_error = "ko_answered_branch_leaves_roi";
                return false;
            }
        }
        const BoardState before_answer_board = ans_tracker.board();
        const Color mover = ans_tracker.to_play();
        const auto tr = ans_tracker.play(mv);
        if (!tr.has_value()) {
            *out_error = "ko_answered_branch_illegal_or_psk_conflict";
            return false;
        }
        if (i == 0U) {
            if (mover != *kw.first_threat_side) {
                *out_error = "ko_answered_branch_threat_side_mismatch";
                return false;
            }
            threat_captured_stones = SanitizeMask(tr->captured_stones);
        }
        if (i == 1U) {
            if (mover != *kw.first_capture_side) {
                *out_error = "ko_answered_branch_answer_side_mismatch";
                return false;
            }
            const Coord threat_coord = kw.answered_branch.replay_moves[0].to_coord();
            const Coord answer_coord = mv.to_coord();
            const int row_diff =
                std::abs(static_cast<int>(threat_coord.row) - static_cast<int>(answer_coord.row));
            const int col_diff =
                std::abs(static_cast<int>(threat_coord.col) - static_cast<int>(answer_coord.col));
            const bool near_threat = (std::max(row_diff, col_diff) <= 2);
            const ChainInfo threat_chain = ExtractChain(before_answer_board, threat_coord);
            const bool plays_threat_liberty = threat_chain.liberties.test(answer_coord);
            const BitMask361 threat_impact_zone = threat_chain.stones | threat_captured_stones;
            const BitMask361 threat_adj = OrthogonalNeighbors(threat_impact_zone);
            const BitMask361 capture_side_stones =
                (*kw.first_capture_side == Color::kBlack) ? before_answer_board.black_stones
                                                          : before_answer_board.white_stones;
            const BitMask361 adj_capture_chains =
                FloodFillComponent(threat_adj & capture_side_stones, capture_side_stones);
            const bool touches_threat_adjacent_opp_chain_lib =
                !adj_capture_chains.empty() &&
                ChainLibertiesMask(adj_capture_chains, before_answer_board).test(answer_coord);
            const bool captures_threat_related_stones =
                (tr->captured_count > 0U) &&
                (!(tr->captured_stones & threat_chain.stones).empty() ||
                 (!adj_capture_chains.empty() &&
                  !(tr->captured_stones & OrthogonalNeighbors(adj_capture_chains)).empty()));
            if (!near_threat && !plays_threat_liberty &&
                !touches_threat_adjacent_opp_chain_lib && !captures_threat_related_stones) {
                *out_error = "ko_answered_branch_response_unrelated_to_threat";
                return false;
            }
        }
        if (i == 2U) {
            if (mover != *kw.first_threat_side ||
                mv != MoveOrPass::from_coord(actual_ko_coord) ||
                tr->captured_count != 1U ||
                !tr->next_state.simple_ko_point.has_value()) {
                *out_error = "ko_answered_branch_failed_ko_recapture";
                return false;
            }
            const BitMask361 pair = SinglePointMask(actual_ko_coord) |
                                    SinglePointMask(*tr->next_state.simple_ko_point);
            if (pair != *primary_ko_pair) {
                *out_error = "ko_answered_branch_recaptured_different_ko";
                return false;
            }
        } else if (!mv.is_pass() && tr->captured_count == 1U &&
                   tr->next_state.simple_ko_point.has_value()) {
            const BitMask361 pair = SinglePointMask(mv.to_coord()) |
                                    SinglePointMask(*tr->next_state.simple_ko_point);
            if (pair != *primary_ko_pair) {
                *out_error = "ko_answered_branch_triggered_second_ko";
                return false;
            }
        }
    }

    // Verify ignored branch: threat -> capture side genuinely resolves the primary ko.
    SurvivalTracker ign_tracker = ko_tracker;

    for (std::size_t i = 0; i < kw.ignored_branch.replay_moves.size(); ++i) {
        const MoveOrPass mv = kw.ignored_branch.replay_moves[i];
        if (i < 2U && mv.is_pass()) {
            *out_error = "ko_ignored_branch_unexpected_pass";
            return false;
        }
        if (!mv.is_pass()) {
            if (!mv.is_valid()) {
                *out_error = "ko_ignored_branch_invalid_move";
                return false;
            }
            if (artificial_mask.test(mv.index)) {
                *out_error = "ko_ignored_branch_uses_artificial_move";
                return false;
            }
            if (has_valid_roi && !roi_mask.test(mv.index)) {
                *out_error = "ko_ignored_branch_leaves_roi";
                return false;
            }
        }
        const Color mover = ign_tracker.to_play();
        const auto tr = ign_tracker.play(mv);
        if (!tr.has_value()) {
            *out_error = "ko_ignored_branch_illegal_or_psk_conflict";
            return false;
        }
        if (i == 0U && mover != *kw.first_threat_side) {
            *out_error = "ko_ignored_branch_threat_side_mismatch";
            return false;
        }
        if (i == 1U) {
            if (mover != *kw.first_capture_side ||
                ign_tracker.board().simple_ko_point.has_value()) {
                *out_error = "ko_ignored_branch_did_not_clear_ko";
                return false;
            }
            const auto board_recap = PlayMoveWithInfo(
                ign_tracker.board(),
                *kw.first_threat_side,
                MoveOrPass::from_coord(actual_ko_coord));
            const bool primary_ko_still_recapturable =
                board_recap.has_value() && !(board_recap->captured_stones & *primary_ko_pair).empty();
            const auto ign_i1_proof = EvaluateOriginalBoardProof(ign_tracker);
            const bool target_settled_at_i1 = ign_i1_proof.has_value() && ign_i1_proof->proven;
            if (primary_ko_still_recapturable && !target_settled_at_i1) {
                *out_error = "ko_ignored_branch_move_did_not_resolve_ko";
                return false;
            }
        } else if (!mv.is_pass() && tr->captured_count == 1U &&
                   tr->next_state.simple_ko_point.has_value()) {
            const BitMask361 pair = SinglePointMask(mv.to_coord()) |
                                    SinglePointMask(*tr->next_state.simple_ko_point);
            if (pair != *primary_ko_pair) {
                *out_error = "ko_ignored_branch_triggered_second_ko";
                return false;
            }
        }
    }

    if (!validate_branch_terminal(kw.answered_branch, ans_tracker, "ko_answered_branch") ||
        !validate_branch_terminal(kw.ignored_branch, ign_tracker, "ko_ignored_branch")) {
        return false;
    }

    return true;
}

[[nodiscard]] bool IsFramingQualitativeDisabled(const StatusClassificationInput& input) noexcept {
    if (input.framing_qualitative_disabled) {
        return true;
    }
    if (input.framed == nullptr) {
        return false;
    }
    const FramedProbe& strict_p = input.framed->probe(ProbeVariant::kStrict);
    const FramedProbe& lenient_p = input.framed->probe(ProbeVariant::kLenient);
    return !strict_p.invariants_verified ||
           !lenient_p.invariants_verified ||
           !strict_p.komi.probe_qualitative_enabled ||
           !lenient_p.komi.probe_qualitative_enabled ||
           strict_p.komi.komi_clamped ||
           lenient_p.komi.komi_clamped;
}

[[nodiscard]] bool IsEqualProbeFramingInvalid(const StatusClassificationInput& input) noexcept {
    if (input.framed == nullptr) {
        return false;
    }
    const FramedProbe& equal_p = input.framed->probe(ProbeVariant::kEqual);
    return !equal_p.invariants_verified ||
           !equal_p.komi.probe_qualitative_enabled ||
           equal_p.komi.komi_clamped;
}

} // namespace

MoveEvalSummary StatusClassificationResult::to_move_eval_summary() const {
    MoveEvalSummary summary;
    summary.move = move;
    summary.status = status;
    summary.evidence_level = evidence_level;
    summary.satisfies_target = satisfies_target;
    summary.is_sente_solver = is_sente_solver;
    summary.roi_score_lead_solver = roi_score_lead_solver;
    summary.solver_facing_label = solver_facing_label;
    summary.pv = pv;
    return summary;
}

std::string FormatSolverFacingStatusLabel(
    LifeStatus status,
    ProblemPolarity resolved_polarity) {
    switch (status) {
    case LifeStatus::kUnconditionalAlive:
        return (resolved_polarity == ProblemPolarity::kKill) ? "杀棋失败（守方净活）" : "守方净活";
    case LifeStatus::kDefenderFavorableKo:
        return (resolved_polarity == ProblemPolarity::kKill) ? "攻方不利劫" : "守方有利劫";
    case LifeStatus::kSeki:
        return "双活";
    case LifeStatus::kDefenderUnfavorableKo:
        return (resolved_polarity == ProblemPolarity::kKill) ? "攻方有利劫" : "守方不利劫";
    case LifeStatus::kDead:
        return (resolved_polarity == ProblemPolarity::kKill) ? "杀棋成功（守方净死）" : "守方净死";
    case LifeStatus::kUnknown:
    default:
        return "未定（待进一步确认）";
    }
}

StatusClassificationResult ClassifyCandidateStatus(const StatusClassificationInput& input) {
    StatusClassificationResult out;
    out.move = input.candidate_move;
    out.is_sente_solver = input.is_sente_solver;
    out.roi_score_lead_solver = input.roi_score_lead_solver;
    out.pv = input.pv;

    if (input.problem == nullptr || input.ctx == nullptr) {
        out.seki_check_reason = "skipped_missing_problem_or_context";
        out.classification_reason = "missing_problem_or_context";
        return FinalizeResult(std::move(out), input);
    }
    if (input.resolved_polarity != ProblemPolarity::kLive &&
        input.resolved_polarity != ProblemPolarity::kKill) {
        out.seki_check_reason = "skipped_unresolved_polarity";
        out.classification_reason = "unresolved_problem_polarity";
        return FinalizeResult(std::move(out), input);
    }

    const auto fresh_ctx_res = AnalyzeProblemF1(*input.problem);
    if (!fresh_ctx_res.has_value()) {
        const bool ko_only =
            (fresh_ctx_res.error().history_assumption == HistoryAssumption::kIncompleteKoOnly);
        out.seki_check_reason =
            ko_only ? "skipped_incomplete_ko_only" : "skipped_problem_f1_validation_failed";
        out.classification_reason =
            ko_only ? "incomplete_ko_only_forbids_classification" : "problem_f1_validation_failed";
        return FinalizeResult(std::move(out), input);
    }
    const ResolvedProblemContext& fresh_ctx = *fresh_ctx_res;

    if (!MatchesRootContext(*input.ctx, fresh_ctx) ||
        input.resolved_polarity != fresh_ctx.target.resolved_polarity) {
        out.seki_check_reason = "skipped_context_mismatch_with_problem";
        out.classification_reason = "context_does_not_match_problem";
        return FinalizeResult(std::move(out), input);
    }

    if (input.framed != nullptr &&
        (input.framed->defender_color != fresh_ctx.target.defender_color ||
         input.framed->history_assumption != fresh_ctx.history.history_assumption)) {
        out.seki_check_reason = "skipped_framed_probe_set_mismatch";
        out.classification_reason = "framed_probe_set_mismatch_with_problem";
        return FinalizeResult(std::move(out), input);
    }

    const BitMask361 artificial_mask =
        (input.framed != nullptr) ? ExtractArtificialProbeMoves(*input.framed) : BitMask361{};
    const BitMask361 roi_mask =
        (input.framed != nullptr) ? SanitizeMask(input.framed->roi.roi_mask) : BitMask361{};
    const bool has_valid_roi = (input.framed != nullptr) && !roi_mask.empty();

    if (!input.candidate_move.is_pass()) {
        if (!input.candidate_move.is_valid()) {
            out.seki_check_reason = "skipped_invalid_candidate_move";
            out.classification_reason = "invalid_candidate_move";
            return FinalizeResult(std::move(out), input);
        }
        if (artificial_mask.test(input.candidate_move.index)) {
            out.seki_check_reason = "skipped_artificial_candidate_move";
            out.classification_reason = "artificial_candidate_move_rejected";
            return FinalizeResult(std::move(out), input);
        }
    }

    if (!fresh_ctx.survival_tracker.is_legal(input.candidate_move)) {
        out.seki_check_reason = "skipped_illegal_unframed_candidate";
        out.classification_reason = "candidate_move_illegal_on_unframed_board";
        return FinalizeResult(std::move(out), input);
    }

    // Rule 0: Re-verified 1-ply unframed kRuleProven on fresh_ctx is exempt from min_candidate_visits.
    const auto verified_proof =
        EvaluateCandidateMoveProof(fresh_ctx.survival_tracker, input.candidate_move);
    if (input.original_rule_proof.has_value() && input.original_rule_proof->proven) {
        const OriginalBoardProof& supplied_proof = *input.original_rule_proof;
        const bool matches_verified =
            verified_proof.has_value() && verified_proof->proven &&
            verified_proof->evidence_level == EvidenceLevel::kRuleProven &&
            supplied_proof.evidence_level == EvidenceLevel::kRuleProven &&
            supplied_proof.status == verified_proof->status &&
            SanitizeMask(supplied_proof.witness_stones) ==
                SanitizeMask(verified_proof->witness_stones) &&
            SanitizeMask(supplied_proof.in_zone_witness_coords) ==
                SanitizeMask(verified_proof->in_zone_witness_coords) &&
            !supplied_proof.proof_source.empty() &&
            supplied_proof.proof_source == verified_proof->proof_source;
        if (!matches_verified) {
            out.seki_check_reason = "skipped_forged_or_unverified_rule_proof";
            out.classification_reason = "original_rule_proof_failed_reverification";
            return FinalizeResult(std::move(out), input);
        }
        out.status = verified_proof->status;
        out.evidence_level = EvidenceLevel::kRuleProven;
        out.witness_union_mask = verified_proof->witness_stones;
        out.seki_check_reason = "skipped_rule_proven";
        out.classification_reason = "unframed_1ply_rule_proven_verified";
        return FinalizeResult(std::move(out), input);
    }
    if (verified_proof.has_value() && verified_proof->proven &&
        verified_proof->evidence_level == EvidenceLevel::kRuleProven) {
        out.status = verified_proof->status;
        out.evidence_level = EvidenceLevel::kRuleProven;
        out.witness_union_mask = verified_proof->witness_stones;
        out.seki_check_reason = "skipped_rule_proven";
        out.classification_reason = "unframed_1ply_rule_proven";
        return FinalizeResult(std::move(out), input);
    }

    // Rule 1: ROI boundary, framing qualitative enablement, and base probe visits/ownership/PV gates
    // apply to ALL engine-estimated results (including Tier-2 refutations).
    if (has_valid_roi && !input.candidate_move.is_pass() &&
        !roi_mask.test(input.candidate_move.index)) {
        out.seki_check_reason = "skipped_outside_roi";
        out.classification_reason = "candidate_move_outside_roi";
        return FinalizeResult(std::move(out), input);
    }

    if (IsFramingQualitativeDisabled(input)) {
        out.seki_check_reason = "skipped_framing_qualitative_disabled";
        out.classification_reason = "probe_qualitative_disabled_or_komi_clamped";
        return FinalizeResult(std::move(out), input);
    }

    const uint32_t min_visits = input.budget_config.min_candidate_visits;
    if (!IsProbeSampleUsable(
            input.strict_evidence, ProbeVariant::kStrict, input.candidate_move, min_visits) ||
        !IsProbeSampleUsable(
            input.lenient_evidence, ProbeVariant::kLenient, input.candidate_move, min_visits)) {
        out.seki_check_reason = "skipped_insufficient_probe_visits_or_ownership";
        out.classification_reason = "missing_or_low_visit_base_probe";
        return FinalizeResult(std::move(out), input);
    }

    // Rule 2: Advance unframed child tracker and build authenticated fixed witness union W BEFORE Rule 0b
    // so ko-flip detection and required equal-probe completeness gate cover deep Tier-2 refutations.
    SurvivalTracker child_tracker = fresh_ctx.survival_tracker;
    if (!child_tracker.play(input.candidate_move).has_value()) {
        out.seki_check_reason = "skipped_child_unframed_replay_failed";
        out.classification_reason = "child_unframed_play_failed";
        return FinalizeResult(std::move(out), input);
    }

    const bool keep_original =
        (fresh_ctx.target.survival_semantics == SurvivalSemantics::kKeepOriginalChain);

    PvTerminalAudit pv_audit;
    if (!input.pv.empty()) {
        pv_audit.has_pv = true;
        pv_audit.settled_and_verified =
            input.tier2_settled && IsSettledTier2StopReason(input.tier2_stop_reason) &&
            input.critical_replies_verified && !input.branch_status_flipped;
        if (input.pv[0] != input.candidate_move) {
            pv_audit.replayed_ok = false;
            pv_audit.replay_error = "pv_root_move_mismatch";
        } else {
            SurvivalTracker audit_tracker = fresh_ctx.survival_tracker;
            std::string audit_err;
            if (!ReplaySimpleMoveSequence(
                    fresh_ctx.survival_tracker,
                    input.pv,
                    artificial_mask,
                    roi_mask,
                    has_valid_roi,
                    &audit_tracker,
                    &audit_err)) {
                pv_audit.replayed_ok = false;
                pv_audit.replay_error = std::move(audit_err);
            } else {
                const auto term_proof = EvaluateOriginalBoardProof(audit_tracker);
                if (!term_proof.has_value()) {
                    pv_audit.replayed_ok = false;
                    pv_audit.replay_error = "pv_terminal_proof_evaluation_failed";
                } else {
                    pv_audit.replayed_ok = true;
                    const SurvivalSnapshot term_snap = audit_tracker.snapshot();
                    pv_audit.proven_dead =
                        (term_proof->proven && term_proof->status == LifeStatus::kDead) ||
                        (keep_original && term_snap.all_original_chains_captured);
                    pv_audit.proven_alive =
                        (term_proof->proven &&
                         term_proof->status == LifeStatus::kUnconditionalAlive);
                    pv_audit.empty_zone_witness =
                        !keep_original && term_snap.attributed_zone_witness_stones.empty();
                }
            }
        }
    }

    BitMask361 fixed_w;
    if (keep_original) {
        fixed_w = SanitizeMask(fresh_ctx.target.original_target_stones);
        out.witness_mask_source = fixed_w.empty() ? WitnessMaskSource::kEmpty
                                                  : WitnessMaskSource::kOriginalTargetStones;
    } else {
        BitMask361 strict_w;
        BitMask361 lenient_w;
        std::string witness_err;
        if (!ResolveAuthenticatedZoneWitness(
                fresh_ctx,
                input.candidate_move,
                input.strict_evidence,
                input.strict_witness_stones,
                artificial_mask,
                roi_mask,
                has_valid_roi,
                &strict_w,
                &witness_err)) {
            out.seki_check_reason = "skipped_invalid_strict_zone_witness";
            out.classification_reason = witness_err;
            return FinalizeResult(std::move(out), input);
        }
        if (!ResolveAuthenticatedZoneWitness(
                fresh_ctx,
                input.candidate_move,
                input.lenient_evidence,
                input.lenient_witness_stones,
                artificial_mask,
                roi_mask,
                has_valid_roi,
                &lenient_w,
                &witness_err)) {
            out.seki_check_reason = "skipped_invalid_lenient_zone_witness";
            out.classification_reason = witness_err;
            return FinalizeResult(std::move(out), input);
        }
        fixed_w = SanitizeMask(strict_w | lenient_w);
        out.witness_mask_source = fixed_w.empty() ? WitnessMaskSource::kEmpty
                                                  : WitnessMaskSource::kLiveInZoneUnionPvWitness;
    }
    out.witness_union_mask = fixed_w;

    // K3: Under kKeepOriginalChain, also reject non-empty strict/lenient probe PVs that depend on
    // artificial/external/illegal moves (ko-flip paths validate their own F3 exchange witness below).
    if (keep_original && !input.ko_witness.has_value()) {
        auto check_non_ko_pv_clean = [&](const ProbeSampleEvidence& ev) -> std::string {
            if (ev.pv.empty()) {
                return {};
            }
            if (ev.pv[0] != input.candidate_move) {
                return "pv_root_move_mismatch";
            }
            SurvivalTracker sim = fresh_ctx.survival_tracker;
            std::string err;
            if (!ReplaySimpleMoveSequence(
                    sim, ev.pv, artificial_mask, roi_mask, has_valid_roi, &sim, &err)) {
                return err;
            }
            return {};
        };
        const std::string s_pv_err = check_non_ko_pv_clean(input.strict_evidence);
        const std::string l_pv_err = check_non_ko_pv_clean(input.lenient_evidence);
        if (!s_pv_err.empty() || !l_pv_err.empty()) {
            const auto sm = fixed_w.empty() ? std::optional<double>{}
                                            : ComputeFixedMaskMean(fixed_w, input.strict_evidence);
            const auto lm = fixed_w.empty() ? std::optional<double>{}
                                            : ComputeFixedMaskMean(fixed_w, input.lenient_evidence);
            const bool looks_like_ko_flip =
                sm.has_value() && lm.has_value() &&
                (*sm - kFloatBoundaryEpsilon <= input.config.theta_ko_dead &&
                 *lm + kFloatBoundaryEpsilon >= input.config.theta_ko_alive);
            if (!looks_like_ko_flip) {
                out.seki_check_reason = "skipped_pv_artificial_or_illegal_dependency";
                out.classification_reason = "pv_depends_on_artificial_or_external_move:" +
                                            (!s_pv_err.empty() ? s_pv_err : l_pv_err);
                return FinalizeResult(std::move(out), input);
            }
        }
    }

    double active_strict_mean = 0.0;
    double active_lenient_mean = 0.0;
    const ProbeSampleEvidence* active_strict_ev = &input.strict_evidence;
    const ProbeSampleEvidence* active_lenient_ev = &input.lenient_evidence;

    if (!fixed_w.empty()) {
        const auto strict_mean_opt = ComputeFixedMaskMean(fixed_w, input.strict_evidence);
        const auto lenient_mean_opt = ComputeFixedMaskMean(fixed_w, input.lenient_evidence);
        if (!strict_mean_opt.has_value() || !lenient_mean_opt.has_value()) {
            out.seki_check_reason = "skipped_non_finite_witness_ownership";
            out.classification_reason = "non_finite_witness_ownership";
            return FinalizeResult(std::move(out), input);
        }
        active_strict_mean = *strict_mean_opt;
        active_lenient_mean = *lenient_mean_opt;
        out.strict_target_ownership_mean = active_strict_mean;
        out.lenient_target_ownership_mean = active_lenient_mean;

        const bool base_ko_flipped =
            (active_strict_mean - kFloatBoundaryEpsilon <= input.config.theta_ko_dead &&
             active_lenient_mean + kFloatBoundaryEpsilon >= input.config.theta_ko_alive);
        if (base_ko_flipped) {
            out.ko_diagnostic.involved = true;
            if (fresh_ctx.history.history_assumption == HistoryAssumption::kIncompleteKoOnly) {
                out.seki_check_reason = "skipped_ko_flip_incomplete_ko_only";
                out.ko_diagnostic_reason = "incomplete_ko_only_forbids_ko_classification";
                out.classification_reason = "incomplete_ko_only_forbids_ko_status";
                return FinalizeResult(std::move(out), input);
            }
            if (IsEqualProbeFramingInvalid(input) || !input.equal_evidence.has_value() ||
                !IsProbeSampleUsable(
                    *input.equal_evidence, ProbeVariant::kEqual, input.candidate_move, min_visits)) {
                out.seki_check_reason = "skipped_ko_flip_missing_equal_probe";
                out.ko_diagnostic_reason = "missing_or_insufficient_equal_probe";
                out.classification_reason = "missing_or_insufficient_equal_probe";
                return FinalizeResult(std::move(out), input);
            }
            if (!ComputeFixedMaskMean(fixed_w, *input.equal_evidence).has_value()) {
                out.seki_check_reason = "skipped_ko_flip_non_finite_equal_ownership";
                out.ko_diagnostic_reason = "non_finite_equal_ownership";
                out.classification_reason = "non_finite_equal_ownership";
                return FinalizeResult(std::move(out), input);
            }
            if (!keep_original) {
                BitMask361 equal_w_check;
                std::string witness_err;
                if (!ResolveAuthenticatedZoneWitness(
                        fresh_ctx,
                        input.candidate_move,
                        *input.equal_evidence,
                        input.equal_witness_stones,
                        artificial_mask,
                        roi_mask,
                        has_valid_roi,
                        &equal_w_check,
                        &witness_err)) {
                    out.seki_check_reason = "skipped_ko_flip_invalid_equal_witness";
                    out.ko_diagnostic_reason = witness_err;
                    out.classification_reason = witness_err;
                    return FinalizeResult(std::move(out), input);
                }
            }
        }
    }

    // Rule 0b: Settled Tier-2 override validates non-empty PV legally first, short-circuits only on
    // verified deep unframed rule proof matching tier2_status, and constrains F5 via EnforceRefutationCeiling.
    if (input.has_tier2_override) {
        if (!input.tier2_settled || !IsSettledTier2StopReason(input.tier2_stop_reason) ||
            !input.critical_replies_verified || input.branch_status_flipped ||
            input.tier2_evidence_level == EvidenceLevel::kUnresolved ||
            input.tier2_status == LifeStatus::kUnknown) {
            out.seki_check_reason = "skipped_tier2_unsettled";
            out.classification_reason = "tier2_branch_unsettled_or_incomplete";
            return FinalizeResult(std::move(out), input);
        }
        if (!input.pv.empty()) {
            if (input.pv[0] != input.candidate_move) {
                out.seki_check_reason = "skipped_tier2_pv_root_move_mismatch";
                out.classification_reason = "tier2_pv_root_move_mismatch";
                return FinalizeResult(std::move(out), input);
            }
            SurvivalTracker pv_tracker = fresh_ctx.survival_tracker;
            std::string pv_err;
            if (!ReplaySimpleMoveSequence(
                    fresh_ctx.survival_tracker,
                    input.pv,
                    artificial_mask,
                    roi_mask,
                    has_valid_roi,
                    &pv_tracker,
                    &pv_err)) {
                out.seki_check_reason = "skipped_tier2_pv_replay_failed";
                out.classification_reason = "tier2_pv_replay_failed:" + pv_err;
                return FinalizeResult(std::move(out), input);
            }
            const bool is_refutation_status =
                (input.tier2_status == LifeStatus::kDead) ||
                (input.resolved_polarity == ProblemPolarity::kKill &&
                 input.tier2_status == LifeStatus::kUnconditionalAlive);
            if (is_refutation_status) {
                const auto deep_proof = EvaluateOriginalBoardProof(pv_tracker);
                if (deep_proof.has_value() && deep_proof->proven &&
                    deep_proof->status == input.tier2_status) {
                    out.status = input.tier2_status;
                    out.evidence_level = EvidenceLevel::kEngineEstimated;
                    out.witness_union_mask = deep_proof->witness_stones;
                    out.seki_check_reason = "skipped_tier2_verified_refutation";
                    out.classification_reason = "tier2_subtree_verified_refutation";
                    return FinalizeResult(std::move(out), input, &pv_audit);
                }
            }
        }
    } else if (input.tier2_stop_reason == Tier2BranchStopReason::kRefuted && !input.pv.empty()) {
        if (input.pv[0] != input.candidate_move) {
            out.seki_check_reason = "skipped_tier2_pv_root_move_mismatch";
            out.classification_reason = "tier2_pv_root_move_mismatch";
            return FinalizeResult(std::move(out), input);
        }
        SurvivalTracker pv_tracker = fresh_ctx.survival_tracker;
        std::string pv_err;
        if (!ReplaySimpleMoveSequence(
                fresh_ctx.survival_tracker,
                input.pv,
                artificial_mask,
                roi_mask,
                has_valid_roi,
                &pv_tracker,
                &pv_err)) {
            out.seki_check_reason = "skipped_tier2_pv_replay_failed";
            out.classification_reason = "tier2_pv_replay_failed:" + pv_err;
            return FinalizeResult(std::move(out), input);
        }
    }

    if (fixed_w.empty()) {
        // Under kLiveInZone, empty surviving witness union may ONLY fall back to target_zone
        // to confirm death (`<= theta_unconditional_dead`).
        const BitMask361 zone_fallback = SanitizeMask(fresh_ctx.target.target_zone);
        const auto s_zone = ComputeFixedMaskMean(zone_fallback, input.strict_evidence);
        const auto l_zone = ComputeFixedMaskMean(zone_fallback, input.lenient_evidence);
        if (!s_zone.has_value() || !l_zone.has_value()) {
            out.seki_check_reason = "skipped_empty_witness_and_invalid_zone_ownership";
            out.classification_reason = "empty_witness_and_non_finite_zone_ownership";
            return FinalizeResult(std::move(out), input);
        }
        out.strict_target_ownership_mean = *s_zone;
        out.lenient_target_ownership_mean = *l_zone;
        if (*s_zone - kFloatBoundaryEpsilon <= input.config.theta_unconditional_dead &&
            *l_zone - kFloatBoundaryEpsilon <= input.config.theta_unconditional_dead &&
            input.tier2_settled && !input.branch_status_flipped && IsSettledTier2StopReason(input.tier2_stop_reason)) {
            out.witness_mask_source = WitnessMaskSource::kTargetZoneDeathFallback;
            out.status = LifeStatus::kDead;
            out.evidence_level = EvidenceLevel::kEngineEstimated;
            out.seki_check_reason = "skipped_empty_witness_confirmed_dead_in_zone";
            out.classification_reason = "empty_witness_zone_fallback_dead";
            return FinalizeResult(std::move(out), input, &pv_audit);
        }
        out.seki_check_reason = "skipped_empty_witness_mask";
        out.classification_reason = "empty_witness_mask_cannot_classify_alive";
        return FinalizeResult(std::move(out), input);
    }

    // Rule 3 & 4: Both-alive branch (`>= theta_ko_alive`). Stability check runs BEFORE both-alive rows.
    if (active_strict_mean + kFloatBoundaryEpsilon >= input.config.theta_ko_alive &&
        active_lenient_mean + kFloatBoundaryEpsilon >= input.config.theta_ko_alive) {
        const double diff = std::abs(active_strict_mean - active_lenient_mean);
        if (diff + kFloatBoundaryEpsilon >= input.config.probe_stability_max_diff) {
            out.stability_deepening_required = true;
            const bool has_deepened =
                input.stability_deepening_attempted && !input.stability_deepening_budget_exhausted &&
                input.deepened_strict_evidence.has_value() &&
                input.deepened_lenient_evidence.has_value() &&
                IsProbeSampleUsable(
                    *input.deepened_strict_evidence, ProbeVariant::kStrict, input.candidate_move, min_visits) &&
                IsProbeSampleUsable(
                    *input.deepened_lenient_evidence, ProbeVariant::kLenient, input.candidate_move, min_visits);
            if (!has_deepened) {
                out.seki_check_reason = "skipped_stability_deepening_required_unmet";
                out.classification_reason = input.stability_deepening_budget_exhausted
                                                ? "stability_deepening_budget_exhausted"
                                                : "stability_diff_exceeds_max_without_deepening";
                return FinalizeResult(std::move(out), input);
            }

            if (keep_original && !input.ko_witness.has_value()) {
                auto check_deep_pv_clean = [&](const ProbeSampleEvidence& ev) -> std::string {
                    if (ev.pv.empty()) {
                        return {};
                    }
                    if (ev.pv[0] != input.candidate_move) {
                        return "pv_root_move_mismatch";
                    }
                    SurvivalTracker sim = fresh_ctx.survival_tracker;
                    std::string err;
                    if (!ReplaySimpleMoveSequence(
                            sim, ev.pv, artificial_mask, roi_mask, has_valid_roi, &sim, &err)) {
                        return err;
                    }
                    return {};
                };
                const std::string ds_pv_err = check_deep_pv_clean(*input.deepened_strict_evidence);
                const std::string dl_pv_err = check_deep_pv_clean(*input.deepened_lenient_evidence);
                if (!ds_pv_err.empty() || !dl_pv_err.empty()) {
                    out.seki_check_reason = "skipped_deepened_pv_artificial_or_illegal_dependency";
                    out.classification_reason = "deepened_pv_depends_on_artificial_or_external_move:" +
                                                (!ds_pv_err.empty() ? ds_pv_err : dl_pv_err);
                    return FinalizeResult(std::move(out), input);
                }
            }

            if (!keep_original) {
                BitMask361 deep_strict_w;
                BitMask361 deep_lenient_w;
                std::string witness_err;
                if (!ResolveAuthenticatedZoneWitness(
                        fresh_ctx,
                        input.candidate_move,
                        *input.deepened_strict_evidence,
                        input.deepened_strict_witness_stones,
                        artificial_mask,
                        roi_mask,
                        has_valid_roi,
                        &deep_strict_w,
                        &witness_err) ||
                    !ResolveAuthenticatedZoneWitness(
                        fresh_ctx,
                        input.candidate_move,
                        *input.deepened_lenient_evidence,
                        input.deepened_lenient_witness_stones,
                        artificial_mask,
                        roi_mask,
                        has_valid_roi,
                        &deep_lenient_w,
                        &witness_err)) {
                    out.seki_check_reason = "skipped_invalid_deepened_zone_witness";
                    out.classification_reason = witness_err;
                    return FinalizeResult(std::move(out), input);
                }
                fixed_w = SanitizeMask(deep_strict_w | deep_lenient_w);
                out.witness_union_mask = fixed_w;

                if (fixed_w.empty()) {
                    const BitMask361 zone_fallback = SanitizeMask(fresh_ctx.target.target_zone);
                    const auto s_zone =
                        ComputeFixedMaskMean(zone_fallback, *input.deepened_strict_evidence);
                    const auto l_zone =
                        ComputeFixedMaskMean(zone_fallback, *input.deepened_lenient_evidence);
                    if (!s_zone.has_value() || !l_zone.has_value()) {
                        out.seki_check_reason = "skipped_deepened_empty_witness_and_invalid_zone";
                        out.classification_reason = "deepened_empty_witness_and_non_finite_zone";
                        return FinalizeResult(std::move(out), input);
                    }
                    out.strict_target_ownership_mean = *s_zone;
                    out.lenient_target_ownership_mean = *l_zone;
                    if (*s_zone - kFloatBoundaryEpsilon <= input.config.theta_unconditional_dead &&
                        *l_zone - kFloatBoundaryEpsilon <= input.config.theta_unconditional_dead &&
                        input.tier2_settled && !input.branch_status_flipped &&
                        IsSettledTier2StopReason(input.tier2_stop_reason)) {
                        out.stability_deepening_resolved = true;
                        out.status = LifeStatus::kDead;
                        out.evidence_level = EvidenceLevel::kEngineEstimated;
                        out.seki_check_reason = "skipped_deepened_empty_witness_confirmed_dead_in_zone";
                        out.classification_reason = "deepened_empty_witness_zone_fallback_dead";
                        return FinalizeResult(std::move(out), input, &pv_audit);
                    }
                    out.seki_check_reason = "skipped_deepened_empty_witness_mask";
                    out.classification_reason = "deepened_empty_witness_cannot_classify_alive";
                    return FinalizeResult(std::move(out), input);
                }
            }

            const auto deep_strict_mean =
                ComputeFixedMaskMean(fixed_w, *input.deepened_strict_evidence);
            const auto deep_lenient_mean =
                ComputeFixedMaskMean(fixed_w, *input.deepened_lenient_evidence);
            if (!deep_strict_mean.has_value() || !deep_lenient_mean.has_value()) {
                out.seki_check_reason = "skipped_deepened_non_finite_ownership";
                out.classification_reason = "deepened_ownership_non_finite";
                return FinalizeResult(std::move(out), input);
            }
            active_strict_mean = *deep_strict_mean;
            active_lenient_mean = *deep_lenient_mean;
            out.strict_target_ownership_mean = active_strict_mean;
            out.lenient_target_ownership_mean = active_lenient_mean;

            const double deep_diff = std::abs(active_strict_mean - active_lenient_mean);
            if (active_strict_mean + kFloatBoundaryEpsilon < input.config.theta_ko_alive ||
                active_lenient_mean + kFloatBoundaryEpsilon < input.config.theta_ko_alive ||
                deep_diff + kFloatBoundaryEpsilon >= input.config.probe_stability_max_diff) {
                out.seki_check_reason = "skipped_stability_deepening_still_divergent";
                out.classification_reason = "stability_deepening_failed_to_converge";
                return FinalizeResult(std::move(out), input);
            }

            out.stability_deepening_resolved = true;
            active_strict_ev = &(*input.deepened_strict_evidence);
            active_lenient_ev = &(*input.deepened_lenient_evidence);
        }

        if (!input.pv.empty() && input.pv[0] != input.candidate_move) {
            out.seki_check_result = SekiCheckResult::kIndeterminate;
            out.status = LifeStatus::kUnknown;
            out.evidence_level = EvidenceLevel::kUnresolved;
            out.seki_check_reason = "pv_root_move_mismatch";
            out.classification_reason = "pv_root_move_mismatch";
            return FinalizeResult(std::move(out), input);
        }

        // Dame neutrality trigger evaluated on both active probes; triggers shared CheckSekiStructure.
        // Separate ownership sampling mask (`fixed_w`) from complete connected topological carrier.
        auto evaluate_dame_trigger_on_tracker = [&](const SurvivalTracker& tracker) {
            const SurvivalSnapshot snap = tracker.snapshot();
            const BitMask361& def_stones =
                (fresh_ctx.target.defender_color == Color::kBlack)
                    ? tracker.board().black_stones
                    : tracker.board().white_stones;
            const BitMask361 carrier =
                keep_original
                    ? SanitizeMask(snap.current_original_carrier_stones)
                    : SanitizeMask(snap.attributed_zone_witness_stones | (fixed_w & def_stones));
            return std::make_pair(
                EvaluateSekiDameTrigger(
                    tracker.board(),
                    fresh_ctx.target.defender_color,
                    fixed_w,
                    *active_strict_ev->ownership_defender,
                    input.config,
                    artificial_mask,
                    carrier),
                EvaluateSekiDameTrigger(
                    tracker.board(),
                    fresh_ctx.target.defender_color,
                    fixed_w,
                    *active_lenient_ev->ownership_defender,
                    input.config,
                    artificial_mask,
                    carrier));
        };

        auto [trig_strict, trig_lenient] = evaluate_dame_trigger_on_tracker(child_tracker);
        if (!trig_strict.triggered && !trig_lenient.triggered && !input.pv.empty()) {
            SurvivalTracker pv_tracker = fresh_ctx.survival_tracker;
            std::string pv_err;
            if (!ReplaySimpleMoveSequence(
                    fresh_ctx.survival_tracker,
                    input.pv,
                    artificial_mask,
                    roi_mask,
                    has_valid_roi,
                    &pv_tracker,
                    &pv_err)) {
                out.seki_check_result = SekiCheckResult::kIndeterminate;
                out.status = LifeStatus::kUnknown;
                out.evidence_level = EvidenceLevel::kUnresolved;
                out.seki_check_reason = "pv_replay_failed:" + pv_err;
                out.classification_reason = "pv_replay_failed:" + pv_err;
                return FinalizeResult(std::move(out), input);
            }
            if (input.pv.size() > 1U) {
                auto [pv_trig_strict, pv_trig_lenient] =
                    evaluate_dame_trigger_on_tracker(pv_tracker);
                if (pv_trig_strict.triggered || pv_trig_lenient.triggered) {
                    trig_strict = std::move(pv_trig_strict);
                    trig_lenient = std::move(pv_trig_lenient);
                }
            }
        }

        if (trig_strict.triggered || trig_lenient.triggered) {
            if (input.pv.empty()) {
                out.seki_check_result = SekiCheckResult::kIndeterminate;
                out.status = LifeStatus::kUnknown;
                out.evidence_level = EvidenceLevel::kUnresolved;
                out.seki_check_reason = "triggered:missing_verified_pv";
                out.classification_reason = "shared_seki_check_indeterminate:missing_framed_pv";
                return FinalizeResult(std::move(out), input);
            }

            SekiCheckInput seki_in;
            seki_in.ctx = &fresh_ctx;
            seki_in.framed_pv = input.pv;
            seki_in.artificial_probe_moves = artificial_mask;
            seki_in.roi_mask = roi_mask;
            seki_in.has_valid_roi = has_valid_roi;
            seki_in.tier2_settled = input.tier2_settled;
            seki_in.critical_replies_verified = input.critical_replies_verified;
            seki_in.branch_status_flipped = input.branch_status_flipped;
            seki_in.tier2_stop_reason = input.tier2_stop_reason;

            const SekiCheckOutcome seki_out = CheckSekiStructure(seki_in);
            out.seki_check_result = seki_out.result;
            out.seki_check_reason = "triggered:" + seki_out.reason;

            if (seki_out.result == SekiCheckResult::kLikelySeki) {
                out.status = LifeStatus::kSeki;
                out.evidence_level = EvidenceLevel::kEngineEstimated;
                out.classification_reason = "shared_seki_check_confirmed_likely_seki";
                return FinalizeResult(std::move(out), input, &pv_audit);
            }
            if (seki_out.result == SekiCheckResult::kIndeterminate) {
                out.status = LifeStatus::kUnknown;
                out.evidence_level = EvidenceLevel::kUnresolved;
                out.classification_reason = "shared_seki_check_indeterminate:" + seki_out.reason;
                return FinalizeResult(std::move(out), input);
            }
            // SekiCheckResult::kNotSeki falls through to unconditional-alive vs [0.60, 0.65) gray zone.
        } else {
            out.seki_check_result = std::nullopt;
            out.seki_check_reason =
                "not_triggered(strict=" + trig_strict.reason + ";lenient=" + trig_lenient.reason + ")";
            if (!input.tier2_settled || input.branch_status_flipped || !IsSettledTier2StopReason(input.tier2_stop_reason)) {
                out.status = LifeStatus::kUnknown;
                out.evidence_level = EvidenceLevel::kUnresolved;
                out.classification_reason = "unsettled_replies_prevent_alive_classification";
                return FinalizeResult(std::move(out), input);
            }
        }

        if (active_strict_mean + kFloatBoundaryEpsilon >= input.config.theta_unconditional_alive &&
            active_lenient_mean + kFloatBoundaryEpsilon >= input.config.theta_unconditional_alive) {
            out.status = LifeStatus::kUnconditionalAlive;
            out.evidence_level = EvidenceLevel::kEngineEstimated;
            out.classification_reason = "both_probes_above_unconditional_alive_threshold";
        } else {
            out.status = LifeStatus::kUnknown;
            out.evidence_level = EvidenceLevel::kUnresolved;
            out.classification_reason = "gray_zone_between_ko_alive_and_unconditional_alive";
        }
        return FinalizeResult(std::move(out), input, &pv_audit);
    }

    // Rule 5: Strict ko-flip direction ONLY: strict <= -0.60 (dead) && lenient >= +0.60 (alive).
    const bool ko_flipped =
        (active_strict_mean - kFloatBoundaryEpsilon <= input.config.theta_ko_dead &&
         active_lenient_mean + kFloatBoundaryEpsilon >= input.config.theta_ko_alive);
    if (ko_flipped) {
        out.ko_diagnostic.involved = true;
        if (fresh_ctx.history.history_assumption == HistoryAssumption::kIncompleteKoOnly) {
            out.seki_check_reason = "skipped_ko_flip_incomplete_ko_only";
            out.ko_diagnostic_reason = "incomplete_ko_only_forbids_ko_classification";
            out.classification_reason = "incomplete_ko_only_forbids_ko_status";
            return FinalizeResult(std::move(out), input);
        }

        if (IsEqualProbeFramingInvalid(input) || !input.equal_evidence.has_value() ||
            !IsProbeSampleUsable(
                *input.equal_evidence, ProbeVariant::kEqual, input.candidate_move, min_visits)) {
            out.seki_check_reason = "skipped_ko_flip_missing_equal_probe";
            out.ko_diagnostic_reason = "missing_or_insufficient_equal_probe";
            out.classification_reason = "missing_or_insufficient_equal_probe";
            return FinalizeResult(std::move(out), input);
        }

        BitMask361 authenticated_equal_w;
        if (!keep_original) {
            std::string witness_err;
            if (!ResolveAuthenticatedZoneWitness(
                    fresh_ctx,
                    input.candidate_move,
                    *input.equal_evidence,
                    input.equal_witness_stones,
                    artificial_mask,
                    roi_mask,
                    has_valid_roi,
                    &authenticated_equal_w,
                    &witness_err)) {
                out.seki_check_reason = "skipped_ko_flip_invalid_equal_witness";
                out.ko_diagnostic_reason = witness_err;
                out.classification_reason = witness_err;
                return FinalizeResult(std::move(out), input);
            }
        }

        const auto equal_mean_opt = ComputeFixedMaskMean(fixed_w, *input.equal_evidence);
        if (!equal_mean_opt.has_value()) {
            out.seki_check_reason = "skipped_ko_flip_non_finite_equal_ownership";
            out.ko_diagnostic_reason = "non_finite_equal_ownership";
            out.classification_reason = "non_finite_equal_ownership";
            return FinalizeResult(std::move(out), input);
        }
        const double equal_mean = *equal_mean_opt;
        out.equal_target_ownership_mean = equal_mean;

        auto classify_equal_dir = [&](double mean) noexcept -> int {
            if (mean + kFloatBoundaryEpsilon >= input.config.theta_ko_alive) {
                return 1;
            }
            if (mean - kFloatBoundaryEpsilon <= input.config.theta_ko_dead) {
                return -1;
            }
            return 0;
        };
        const int equal_dir = classify_equal_dir(equal_mean);

        if (!keep_original && equal_dir != 0) {
            auto witness_preserves_ko_classification = [&](const BitMask361& alt_w) -> bool {
                const auto s_alt = ComputeFixedMaskMean(alt_w, *active_strict_ev);
                const auto l_alt = ComputeFixedMaskMean(alt_w, *active_lenient_ev);
                const auto e_alt = ComputeFixedMaskMean(alt_w, *input.equal_evidence);
                return s_alt.has_value() && l_alt.has_value() && e_alt.has_value() &&
                       (*s_alt - kFloatBoundaryEpsilon <= input.config.theta_ko_dead) &&
                       (*l_alt + kFloatBoundaryEpsilon >= input.config.theta_ko_alive) &&
                       classify_equal_dir(*e_alt) == equal_dir;
            };
            if (authenticated_equal_w.empty()) {
                if (equal_dir > 0) {
                    out.seki_check_reason = "skipped_ko_flip_empty_equal_witness";
                    out.ko_diagnostic_reason = "equal_witness_empty_contradicts_defender_favorable_ko";
                    out.classification_reason = "equal_witness_empty_contradicts_defender_favorable_ko";
                    return FinalizeResult(std::move(out), input);
                }
            } else {
                const BitMask361 expanded_w = SanitizeMask(fixed_w | authenticated_equal_w);
                if ((expanded_w != fixed_w && !witness_preserves_ko_classification(expanded_w)) ||
                    (authenticated_equal_w != fixed_w &&
                     !witness_preserves_ko_classification(authenticated_equal_w))) {
                    out.seki_check_reason = "skipped_ko_flip_witness_selection_sensitive";
                    out.ko_diagnostic_reason = "ko_outcome_depends_on_witness_selection";
                    out.classification_reason = "ko_outcome_depends_on_witness_selection";
                    return FinalizeResult(std::move(out), input);
                }
            }
        }

        if (!input.ko_witness.has_value()) {
            out.seki_check_reason = "skipped_ko_flip_missing_witness";
            out.ko_diagnostic_reason = "missing_ko_exchange_witness";
            out.classification_reason = "missing_ko_exchange_witness";
            return FinalizeResult(std::move(out), input);
        }

        const KoExchangeWitnessInput& kw = *input.ko_witness;
        out.ko_diagnostic.first_capture_side = kw.first_capture_side;
        out.ko_diagnostic.first_threat_side = kw.first_threat_side;
        out.ko_diagnostic.approach_extra_plies = kw.approach_extra_plies;
        out.ko_diagnostic.exchange_delta_solver = kw.exchange_delta_solver;
        out.ko_answered_branch_summary = kw.answered_branch.summary;
        out.ko_ignored_branch_summary = kw.ignored_branch.summary;

        if (!kw.has_single_ko_witness || kw.distinct_ko_count != 1U ||
            kw.eternal_life_or_cycle_detected ||
            (kw.approach_extra_plies.has_value() && *kw.approach_extra_plies < 0) ||
            !kw.first_capture_side.has_value() || !kw.first_threat_side.has_value() ||
            *kw.first_threat_side != OppositeColor(*kw.first_capture_side) ||
            !kw.exchange_delta_solver.has_value() || !std::isfinite(*kw.exchange_delta_solver) ||
            !kw.answered_branch.valid || !kw.ignored_branch.valid ||
            kw.answered_branch.summary.empty() || kw.ignored_branch.summary.empty() ||
            !kw.unframed_ko_replay_valid) {
            out.seki_check_reason = "skipped_ko_flip_invalid_ko_witness";
            out.ko_diagnostic_reason = kw.eternal_life_or_cycle_detected
                                           ? "eternal_life_or_multi_ko_cycle_detected"
                                           : "ko_exchange_witness_incomplete_or_invalid";
            out.classification_reason = out.ko_diagnostic_reason;
            return FinalizeResult(std::move(out), input);
        }

        std::string replay_err;
        if (!VerifySingleKoExchangeReplay(
                input.problem,
                input.framed,
                fresh_ctx,
                input.candidate_move,
                kw,
                artificial_mask,
                roi_mask,
                has_valid_roi,
                &replay_err)) {
            out.seki_check_reason = "skipped_ko_flip_replay_conflict";
            out.ko_diagnostic_reason = replay_err;
            out.classification_reason = replay_err;
            return FinalizeResult(std::move(out), input);
        }

        if (!input.tier2_settled || input.branch_status_flipped || !IsSettledTier2StopReason(input.tier2_stop_reason)) {
            out.seki_check_reason = "skipped_ko_flip_unsettled";
            out.ko_diagnostic_reason = "tier2_unsettled_for_ko_classification";
            out.classification_reason = "tier2_unsettled_for_ko_classification";
            return FinalizeResult(std::move(out), input);
        }

        const bool equal_favors_defender = (equal_dir > 0);
        const bool equal_favors_attacker = (equal_dir < 0);
        if (equal_favors_defender || equal_favors_attacker) {
            const bool chooser_is_defender =
                (*kw.first_capture_side == fresh_ctx.target.defender_color);
            const bool witness_favors_defender =
                chooser_is_defender
                    ? (kw.answered_branch.favorable_to_defender ||
                       kw.ignored_branch.favorable_to_defender)
                    : (kw.answered_branch.favorable_to_defender &&
                       kw.ignored_branch.favorable_to_defender);
            if (witness_favors_defender != equal_favors_defender) {
                out.seki_check_reason = "skipped_ko_flip_branch_outcome_contradiction";
                out.ko_diagnostic_reason = "ko_branch_outcomes_contradict_equal_probe";
                out.classification_reason = "ko_branch_outcomes_contradict_equal_probe";
                return FinalizeResult(std::move(out), input);
            }

            const bool witness_favors_solver =
                (input.resolved_polarity == ProblemPolarity::kLive) ? witness_favors_defender
                                                                    : !witness_favors_defender;
            const double delta = *kw.exchange_delta_solver;
            if (std::abs(delta) <= kMinSubstantiatedKoDelta) {
                out.seki_check_reason = "skipped_ko_flip_zero_exchange_delta";
                out.ko_diagnostic_reason = "ko_exchange_delta_unsubstantiated_zero";
                out.classification_reason = "ko_exchange_delta_unsubstantiated_zero";
                return FinalizeResult(std::move(out), input);
            }
            if ((witness_favors_solver && delta <= kMinSubstantiatedKoDelta) ||
                (!witness_favors_solver && delta >= -kMinSubstantiatedKoDelta)) {
                out.seki_check_reason = "skipped_ko_flip_delta_sign_contradiction";
                out.ko_diagnostic_reason = "ko_exchange_delta_contradicts_ko_outcome";
                out.classification_reason = "ko_exchange_delta_contradicts_ko_outcome";
                return FinalizeResult(std::move(out), input);
            }

            if (kw.answered_branch.exchange_delta_solver.has_value() ||
                kw.ignored_branch.exchange_delta_solver.has_value()) {
                if (!kw.answered_branch.exchange_delta_solver.has_value() ||
                    !kw.ignored_branch.exchange_delta_solver.has_value() ||
                    !std::isfinite(*kw.answered_branch.exchange_delta_solver) ||
                    !std::isfinite(*kw.ignored_branch.exchange_delta_solver)) {
                    out.seki_check_reason = "skipped_ko_flip_incomplete_branch_deltas";
                    out.ko_diagnostic_reason = "ko_branch_exchange_deltas_incomplete";
                    out.classification_reason = "ko_branch_exchange_deltas_incomplete";
                    return FinalizeResult(std::move(out), input);
                }
                const double ans_d = *kw.answered_branch.exchange_delta_solver;
                const double ign_d = *kw.ignored_branch.exchange_delta_solver;
                if (std::abs(ans_d) <= kMinSubstantiatedKoDelta ||
                    std::abs(ign_d) <= kMinSubstantiatedKoDelta) {
                    out.seki_check_reason = "skipped_ko_flip_zero_branch_delta";
                    out.ko_diagnostic_reason = "ko_branch_exchange_delta_unsubstantiated_zero";
                    out.classification_reason = "ko_branch_exchange_delta_unsubstantiated_zero";
                    return FinalizeResult(std::move(out), input);
                }
                const bool ans_favors_solver =
                    (input.resolved_polarity == ProblemPolarity::kLive)
                        ? kw.answered_branch.favorable_to_defender
                        : !kw.answered_branch.favorable_to_defender;
                const bool ign_favors_solver =
                    (input.resolved_polarity == ProblemPolarity::kLive)
                        ? kw.ignored_branch.favorable_to_defender
                        : !kw.ignored_branch.favorable_to_defender;
                if ((ans_favors_solver && ans_d <= kMinSubstantiatedKoDelta) ||
                    (!ans_favors_solver && ans_d >= -kMinSubstantiatedKoDelta) ||
                    (ign_favors_solver && ign_d <= kMinSubstantiatedKoDelta) ||
                    (!ign_favors_solver && ign_d >= -kMinSubstantiatedKoDelta)) {
                    out.seki_check_reason = "skipped_ko_flip_branch_delta_sign_mismatch";
                    out.ko_diagnostic_reason = "ko_branch_delta_contradicts_branch_favorability";
                    out.classification_reason = "ko_branch_delta_contradicts_branch_favorability";
                    return FinalizeResult(std::move(out), input);
                }
                const Color chooser_color = *kw.first_capture_side;
                const Color solver_color =
                    (input.resolved_polarity == ProblemPolarity::kLive)
                        ? fresh_ctx.target.defender_color
                        : fresh_ctx.target.attacker_color;
                const bool chooser_is_solver = (chooser_color == solver_color);
                const double expected_delta =
                    chooser_is_solver ? std::max(ans_d, ign_d) : std::min(ans_d, ign_d);
                if (std::abs(delta - expected_delta) > 1e-6) {
                    out.seki_check_reason = "skipped_ko_flip_delta_minimax_mismatch";
                    out.ko_diagnostic_reason = "ko_exchange_delta_mismatch_with_branches";
                    out.classification_reason = "ko_exchange_delta_mismatch_with_branches";
                    return FinalizeResult(std::move(out), input);
                }
            }
        }

        if (equal_favors_defender) {
            out.status = LifeStatus::kDefenderFavorableKo;
            out.evidence_level = EvidenceLevel::kEngineEstimated;
            out.seki_check_reason = "skipped_ko_flip_favorable_ko";
            out.ko_diagnostic_reason = kw.detail.empty() ? "single_ko_favorable_to_defender" : kw.detail;
            out.classification_reason = "single_ko_equal_probe_favorable";
        } else if (equal_favors_attacker) {
            out.status = LifeStatus::kDefenderUnfavorableKo;
            out.evidence_level = EvidenceLevel::kEngineEstimated;
            out.seki_check_reason = "skipped_ko_flip_unfavorable_ko";
            out.ko_diagnostic_reason = kw.detail.empty() ? "single_ko_unfavorable_to_defender" : kw.detail;
            out.classification_reason = "single_ko_equal_probe_unfavorable";
        } else {
            out.status = LifeStatus::kUnknown;
            out.evidence_level = EvidenceLevel::kUnresolved;
            out.seki_check_reason = "skipped_ko_flip_ambiguous_equal_mean";
            out.ko_diagnostic_reason = "equal_probe_ownership_ambiguous";
            out.classification_reason = "equal_probe_ownership_ambiguous";
        }
        return FinalizeResult(std::move(out), input, &pv_audit);
    }

    // Rule 6: Both-dead (`<= theta_unconditional_dead`).
    if (active_strict_mean - kFloatBoundaryEpsilon <= input.config.theta_unconditional_dead &&
        active_lenient_mean - kFloatBoundaryEpsilon <= input.config.theta_unconditional_dead) {
        if (!input.tier2_settled || input.branch_status_flipped || !IsSettledTier2StopReason(input.tier2_stop_reason)) {
            out.seki_check_reason = "skipped_both_dead_unsettled";
            out.classification_reason = "tier2_unsettled_for_dead_classification";
            return FinalizeResult(std::move(out), input, &pv_audit);
        }
        out.status = LifeStatus::kDead;
        out.evidence_level = EvidenceLevel::kEngineEstimated;
        out.seki_check_reason = "skipped_both_dead";
        out.classification_reason = "both_probes_below_unconditional_dead_threshold";
        return FinalizeResult(std::move(out), input, &pv_audit);
    }

    // Rule 7: Gray zone or unsettled disagreement.
    out.status = LifeStatus::kUnknown;
    out.evidence_level = EvidenceLevel::kUnresolved;
    out.seki_check_reason = "skipped_gray_zone_or_unsettled_disagreement";
    out.classification_reason = "probes_in_gray_zone_or_unsettled";
    return FinalizeResult(std::move(out), input, &pv_audit);
}

} // namespace tsumego::v1
