#include "topology/benson.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <utility>

#include "common/board_state.hpp"

namespace tsumego::v1 {
namespace {

struct ChainEntry {
    BitMask361 stones;
    BitMask361 liberties;
};

void PushUniqueUint16(std::vector<uint16_t>& dest, uint16_t val) {
    if (std::find(dest.begin(), dest.end(), val) == dest.end()) {
        dest.push_back(val);
    }
}

std::vector<Coord> MaskToSortedCoords(const BitMask361& mask) {
    std::vector<Coord> out;
    out.reserve(mask.count());
    ForEachPoint(mask, [&](uint16_t idx) {
        out.push_back(MoveOrPass::from_coord(Coord{
            static_cast<uint8_t>(idx / kDefaultBoardSize),
            static_cast<uint8_t>(idx % kDefaultBoardSize),
        }).to_coord());
    });
    return out;
}

} // namespace

bool BensonResult::is_chain_alive(const BitMask361& chain_stones) const noexcept {
    if (HasOutOfRangeBits(chain_stones) || chain_stones.empty()) {
        return false;
    }
    return (chain_stones & ~alive_stones).empty();
}

bool BensonResult::are_all_stones_alive(const BitMask361& stones_mask) const noexcept {
    if (HasOutOfRangeBits(stones_mask) || stones_mask.empty()) {
        return false;
    }
    return (stones_mask & ~alive_stones).empty();
}

Expected<BensonResult, TopologyError> ComputeBensonPassAlive(
    const BoardState& board,
    Color color) {
    if (auto val = ValidateBoardState(board); !val) {
        return tl::unexpected(TopologyError{
            .code = TopologyErrorCode::kInvalidBoardState,
            .stop_reason = StopReason::kInvalidProblemConfig,
            .history_assumption = HistoryAssumption::kFreshSetup,
            .detail = std::move(val.error().detail),
        });
    }
    if (color != Color::kBlack && color != Color::kWhite) {
        return tl::unexpected(TopologyError{
            .code = TopologyErrorCode::kInvalidPlayerColor,
            .stop_reason = StopReason::kInvalidProblemConfig,
            .history_assumption = HistoryAssumption::kFreshSetup,
            .detail = ErrorDetail{
                .field = "color",
                .reason = "ComputeBensonPassAlive requires Color::kBlack or Color::kWhite.",
                .query_id = std::nullopt,
                .actual_rules = std::nullopt,
            },
        });
    }

    const BitMask361 color_stones = SanitizeMask(
        (color == Color::kBlack) ? board.black_stones : board.white_stones);
    const BitMask361 opp_stones = SanitizeMask(
        (color == Color::kBlack) ? board.white_stones : board.black_stones);
    const BitMask361 empty = ~(color_stones | opp_stones);

    BensonResult result;
    result.color = color;
    if (color_stones.empty()) {
        return result;
    }

    // 1. Extract all 4-connected chains of `color`
    std::vector<ChainEntry> chains;
    std::array<int16_t, kBoardIntersections> chain_id_at{};
    chain_id_at.fill(-1);

    BitMask361 remaining = color_stones;
    while (!remaining.empty()) {
        const uint16_t anchor = FirstPointIndex(remaining);
        const BitMask361 stones = FloodFillComponent(SinglePointMask(anchor), color_stones);
        const BitMask361 liberties = OrthogonalNeighbors(stones) & empty;
        const int16_t cid = static_cast<int16_t>(chains.size());
        ForEachPoint(stones, [&](uint16_t idx) {
            chain_id_at[idx] = cid;
        });
        chains.push_back(ChainEntry{.stones = stones, .liberties = liberties});
        remaining = remaining & ~stones;
    }

    // 2. Partition `~color_stones` (`empty | opp_stones`) into 4-connected components R.
    // Keep only small `color`-enclosed regions: R must contain >= 1 empty intersection AND
    // every empty intersection in R must be orthogonally adjacent to `color_stones`.
    const BitMask361 color_nbrs = OrthogonalNeighbors(color_stones);
    const BitMask361 non_color = (~color_stones) & kAllBoardPointsMask;
    std::vector<BensonVitalRegion> regions;

    BitMask361 rem_non_color = non_color;
    while (!rem_non_color.empty()) {
        const uint16_t anchor = FirstPointIndex(rem_non_color);
        const BitMask361 comp = FloodFillComponent(SinglePointMask(anchor), non_color);
        rem_non_color = rem_non_color & ~comp;

        const BitMask361 comp_empty = comp & empty;
        if (comp_empty.empty()) {
            continue;
        }
        if (!(comp_empty & ~color_nbrs).empty()) {
            continue;
        }

        BensonVitalRegion reg;
        reg.region_points = comp;
        reg.empty_points = comp_empty;
        const BitMask361 bordering_stones = OrthogonalNeighbors(comp) & color_stones;
        ForEachPoint(bordering_stones, [&](uint16_t idx) {
            PushUniqueUint16(reg.bordering_chain_ids, static_cast<uint16_t>(chain_id_at[idx]));
        });
        std::sort(reg.bordering_chain_ids.begin(), reg.bordering_chain_ids.end());
        regions.push_back(std::move(reg));
    }

    if (regions.size() < 2U) {
        return result;
    }

    // 3. Benson fixed-point elimination
    std::vector<bool> chain_alive(chains.size(), true);
    std::vector<bool> region_alive(regions.size(), true);

    bool changed = true;
    while (changed) {
        changed = false;

        // Eliminate any region bordering at least one non-alive chain of `color`
        for (std::size_t r = 0; r < regions.size(); ++r) {
            if (!region_alive[r]) {
                continue;
            }
            if (regions[r].bordering_chain_ids.empty()) {
                region_alive[r] = false;
                changed = true;
                continue;
            }
            for (const uint16_t cid : regions[r].bordering_chain_ids) {
                if (!chain_alive[cid]) {
                    region_alive[r] = false;
                    changed = true;
                    break;
                }
            }
        }

        // Eliminate any chain with strictly fewer than 2 remaining vital regions
        for (std::size_t c = 0; c < chains.size(); ++c) {
            if (!chain_alive[c]) {
                continue;
            }
            uint32_t vital_count = 0U;
            for (std::size_t r = 0; r < regions.size(); ++r) {
                if (!region_alive[r]) {
                    continue;
                }
                if ((regions[r].empty_points & ~chains[c].liberties).empty()) {
                    ++vital_count;
                    if (vital_count >= 2U) {
                        break;
                    }
                }
            }
            if (vital_count < 2U) {
                chain_alive[c] = false;
                changed = true;
            }
        }
    }

    // 4. Collect pass-alive chains and surviving vital regions.
    // A region r with region_alive[r] == true is kept in result.vital_regions ONLY if it is
    // genuinely vital to at least one surviving pass-alive chain (`empty_points <= liberties`),
    // and its bordering_chain_ids are remapped into indices of `result.alive_chains`.
    std::vector<int16_t> alive_chain_remap(chains.size(), -1);
    for (std::size_t c = 0; c < chains.size(); ++c) {
        if (chain_alive[c]) {
            alive_chain_remap[c] = static_cast<int16_t>(result.alive_chains.size());
            result.alive_chains.push_back(chains[c].stones);
            result.alive_stones = result.alive_stones | chains[c].stones;
        }
    }
    for (std::size_t r = 0; r < regions.size(); ++r) {
        if (!region_alive[r]) {
            continue;
        }
        bool vital_to_any_surviving_chain = false;
        std::vector<uint16_t> remapped_bordering;
        remapped_bordering.reserve(regions[r].bordering_chain_ids.size());
        for (const uint16_t cid : regions[r].bordering_chain_ids) {
            if (!chain_alive[cid] || alive_chain_remap[cid] < 0) {
                continue;
            }
            if ((regions[r].empty_points & ~chains[cid].liberties).empty()) {
                vital_to_any_surviving_chain = true;
            }
            PushUniqueUint16(remapped_bordering, static_cast<uint16_t>(alive_chain_remap[cid]));
        }
        if (!vital_to_any_surviving_chain) {
            continue;
        }
        std::sort(remapped_bordering.begin(), remapped_bordering.end());
        regions[r].bordering_chain_ids = std::move(remapped_bordering);
        result.vital_regions.push_back(std::move(regions[r]));
    }

    return result;
}

Expected<OriginalBoardProof, TopologyError> EvaluateOriginalBoardProof(
    const SurvivalTracker& tracker) {
    auto benson_res = ComputeBensonPassAlive(tracker.board(), tracker.target().defender_color);
    if (!benson_res) {
        return tl::unexpected(std::move(benson_res.error()));
    }
    const BensonResult& benson = *benson_res;
    const SurvivalSnapshot snap = tracker.snapshot();

    if (snap.survival_semantics == SurvivalSemantics::kKeepOriginalChain) {
        if (snap.all_original_chains_captured) {
            return OriginalBoardProof{
                .proven = true,
                .status = LifeStatus::kDead,
                .evidence_level = EvidenceLevel::kRuleProven,
                .witness_stones = BitMask361{},
                .in_zone_witness_coords = BitMask361{},
                .proof_source = "original_keep_chain_captured",
            };
        }
        if (snap.all_original_chains_surviving &&
            !snap.current_original_carrier_stones.empty() &&
            benson.are_all_stones_alive(snap.current_original_carrier_stones)) {
            return OriginalBoardProof{
                .proven = true,
                .status = LifeStatus::kUnconditionalAlive,
                .evidence_level = EvidenceLevel::kRuleProven,
                .witness_stones = snap.current_original_carrier_stones,
                .in_zone_witness_coords =
                    snap.current_original_carrier_stones & snap.target_zone,
                .proof_source = "original_benson_alive",
            };
        }
        return OriginalBoardProof{};
    }

    // SurvivalSemantics::kLiveInZone: static ProvenDead is strictly prohibited.
    BitMask361 alive_attributed_stones;
    for (const BitMask361& witness_chain : snap.attributed_zone_witness_chains) {
        if (benson.is_chain_alive(witness_chain)) {
            alive_attributed_stones = alive_attributed_stones | witness_chain;
        }
    }

    if (!alive_attributed_stones.empty()) {
        return OriginalBoardProof{
            .proven = true,
            .status = LifeStatus::kUnconditionalAlive,
            .evidence_level = EvidenceLevel::kRuleProven,
            .witness_stones = alive_attributed_stones,
            .in_zone_witness_coords = alive_attributed_stones & snap.target_zone,
            .proof_source = "original_benson_alive",
        };
    }

    return OriginalBoardProof{};
}

Expected<OriginalBoardProof, TopologyError> EvaluateCandidateMoveProof(
    const SurvivalTracker& root_tracker,
    MoveOrPass candidate_move) {
    SurvivalTracker child = root_tracker;
    if (auto played = child.play(candidate_move); !played) {
        return tl::unexpected(std::move(played.error()));
    }
    return EvaluateOriginalBoardProof(child);
}

namespace {

bool SameMoveHistory(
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

bool SameBoardHistory(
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

bool MatchesRootContext(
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
           ctx.survival_tracker.surviving_original_stones() ==
               fresh_root.survival_tracker.surviving_original_stones() &&
           ctx.target.defender_color == fresh_root.target.defender_color &&
           ctx.target.resolved_polarity == fresh_root.target.resolved_polarity &&
           ctx.target.survival_semantics == fresh_root.target.survival_semantics &&
           ctx.target.target_zone == fresh_root.target.target_zone &&
           ctx.target.original_target_stones == fresh_root.target.original_target_stones &&
           ctx.survival_tracker.target().defender_color == fresh_root.target.defender_color &&
           ctx.survival_tracker.target().resolved_polarity == fresh_root.target.resolved_polarity &&
           ctx.survival_tracker.target().survival_semantics == fresh_root.target.survival_semantics &&
           ctx.survival_tracker.target().target_zone == fresh_root.target.target_zone &&
           ctx.survival_tracker.target().original_target_stones ==
               fresh_root.target.original_target_stones;
}

SolveReport BuildVerifiedRootTerminalReport(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& root_ctx,
    const OriginalBoardProof& root_proof) {
    SolveReport report;
    report.resolved_polarity = root_ctx.target.resolved_polarity;
    report.best_status = root_proof.status;
    report.evidence_level = EvidenceLevel::kRuleProven;
    report.goal_proving_move = std::nullopt;
    report.all_candidates_evaluated = false;
    report.root_optimality_confirmed = false;
    report.stop_reason = StopReason::kRuleTerminated;
    report.history_assumption = root_ctx.history.history_assumption;
    report.status_goal_achieved = false;
    report.tiebreak_optimization_completed = false;
    report.best_moves.clear();
    report.unresolved_moves.clear();
    report.budget_stats = BudgetUsageStats{};

    report.solution_sgf.board_size = kDefaultBoardSize;
    report.solution_sgf.game_comment =
        root_proof.proof_source.empty() ? std::string("original_board_rule_terminated") : root_proof.proof_source;
    report.solution_sgf.root.player_to_move = problem.to_play;
    report.solution_sgf.root.add_black = MaskToSortedCoords(root_ctx.topology.board.black_stones);
    report.solution_sgf.root.add_white = MaskToSortedCoords(root_ctx.topology.board.white_stones);
    const BitMask361& sq_mask = root_ctx.target.original_target_stones.empty()
                                    ? root_ctx.target.target_zone
                                    : root_ctx.target.original_target_stones;
    report.solution_sgf.root.squares = MaskToSortedCoords(sq_mask);
    report.solution_sgf.root.comment =
        (root_proof.status == LifeStatus::kUnconditionalAlive)
            ? "Root position already pass-alive under unframed Benson rules."
            : "Root position already settled under original board rules.";

    report.flywheel_record.resolved_polarity = report.resolved_polarity;
    report.flywheel_record.survival_semantics = problem.survival_semantics;
    report.flywheel_record.objective_mode = problem.objective_mode;
    report.flywheel_record.acceptable_statuses = problem.acceptable_statuses;
    report.flywheel_record.goal_proving_move = std::nullopt;
    report.flywheel_record.status_goal_achieved = false;
    report.flywheel_record.tiebreak_optimization_completed = false;
    report.flywheel_record.all_candidates_evaluated = false;
    report.flywheel_record.root_optimality_confirmed = false;
    report.flywheel_record.stop_reason = StopReason::kRuleTerminated;
    report.flywheel_record.history_assumption = root_ctx.history.history_assumption;
    report.flywheel_record.root_candidates_enumerated = false;
    report.flywheel_record.legal_root_candidate_count = 0U;

    return report;
}

Expected<std::pair<ResolvedProblemContext, OriginalBoardProof>, TopologyError> VerifySettledRoot(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx) {
    auto fresh_ctx_res = AnalyzeProblemF1(problem);
    if (!fresh_ctx_res) {
        return tl::unexpected(std::move(fresh_ctx_res.error()));
    }
    if (!MatchesRootContext(ctx, *fresh_ctx_res)) {
        return tl::unexpected(TopologyError{
            .code = TopologyErrorCode::kInvalidBoardState,
            .stop_reason = StopReason::kInvalidProblemConfig,
            .history_assumption = fresh_ctx_res->history.history_assumption,
            .detail = ErrorDetail{
                .field = "ctx",
                .reason = "BuildRootTerminalReport requires an unadvanced root ResolvedProblemContext matching problem.",
                .query_id = std::nullopt,
                .actual_rules = std::nullopt,
            },
        });
    }
    auto root_proof_res = EvaluateOriginalBoardProof(fresh_ctx_res->survival_tracker);
    if (!root_proof_res) {
        return tl::unexpected(std::move(root_proof_res.error()));
    }
    if (!root_proof_res->proven ||
        root_proof_res->evidence_level != EvidenceLevel::kRuleProven ||
        (root_proof_res->status != LifeStatus::kUnconditionalAlive &&
         root_proof_res->status != LifeStatus::kDead)) {
        return tl::unexpected(TopologyError{
            .code = TopologyErrorCode::kInvalidBoardState,
            .stop_reason = StopReason::kInvalidProblemConfig,
            .history_assumption = fresh_ctx_res->history.history_assumption,
            .detail = ErrorDetail{
                .field = "proof",
                .reason = "Root position is not rule-settled; child or unproven proofs cannot build a root terminal report.",
                .query_id = std::nullopt,
                .actual_rules = std::nullopt,
            },
        });
    }
    return std::make_pair(std::move(*fresh_ctx_res), std::move(*root_proof_res));
}

} // namespace

Expected<SolveReport, TopologyError> BuildRootTerminalReport(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx) {
    auto verified = VerifySettledRoot(problem, ctx);
    if (!verified) {
        return tl::unexpected(std::move(verified.error()));
    }
    return BuildVerifiedRootTerminalReport(problem, verified->first, verified->second);
}

Expected<SolveReport, TopologyError> BuildRootTerminalReport(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const OriginalBoardProof& proof) {
    auto verified = VerifySettledRoot(problem, ctx);
    if (!verified) {
        return tl::unexpected(std::move(verified.error()));
    }
    const OriginalBoardProof& actual = verified->second;
    const bool matches =
        proof.proven &&
        proof.evidence_level == EvidenceLevel::kRuleProven &&
        proof.status == actual.status &&
        proof.witness_stones == actual.witness_stones &&
        proof.in_zone_witness_coords == actual.in_zone_witness_coords &&
        proof.proof_source == actual.proof_source;
    if (!matches) {
        return tl::unexpected(TopologyError{
            .code = TopologyErrorCode::kInvalidBoardState,
            .stop_reason = StopReason::kInvalidProblemConfig,
            .history_assumption = verified->first.history.history_assumption,
            .detail = ErrorDetail{
                .field = "proof",
                .reason = "Provided OriginalBoardProof does not match the verified root position proof.",
                .query_id = std::nullopt,
                .actual_rules = std::nullopt,
            },
        });
    }
    return BuildVerifiedRootTerminalReport(problem, verified->first, actual);
}

Expected<RootProblemCheckResult, TopologyError> EvaluateRootProblem(
    const TsumegoProblem& problem) {
    auto ctx_res = AnalyzeProblemF1(problem);
    if (!ctx_res) {
        return tl::unexpected(std::move(ctx_res.error()));
    }
    auto proof_res = EvaluateOriginalBoardProof(ctx_res->survival_tracker);
    if (!proof_res) {
        return tl::unexpected(std::move(proof_res.error()));
    }
    std::optional<SolveReport> terminal;
    if (proof_res->proven) {
        terminal = BuildVerifiedRootTerminalReport(problem, *ctx_res, *proof_res);
    }
    return RootProblemCheckResult{
        .context = std::move(*ctx_res),
        .root_proof = std::move(*proof_res),
        .terminal_report = std::move(terminal),
    };
}

} // namespace tsumego::v1
