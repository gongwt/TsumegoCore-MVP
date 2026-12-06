#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

struct BensonVitalRegion {
    BitMask361 region_points;
    BitMask361 empty_points;
    std::vector<uint16_t> bordering_chain_ids;
};

struct BensonResult {
    Color color = Color::kEmpty;
    BitMask361 alive_stones;
    std::vector<BitMask361> alive_chains;
    std::vector<BensonVitalRegion> vital_regions;

    [[nodiscard]] bool is_chain_alive(const BitMask361& chain_stones) const noexcept;
    [[nodiscard]] bool are_all_stones_alive(const BitMask361& stones_mask) const noexcept;
};

struct OriginalBoardProof {
    bool proven = false;
    LifeStatus status = LifeStatus::kUnknown;
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved;
    BitMask361 witness_stones;
    BitMask361 in_zone_witness_coords;
    std::string proof_source;
};

struct RootProblemCheckResult {
    ResolvedProblemContext context;
    OriginalBoardProof root_proof;
    std::optional<SolveReport> terminal_report;
};

/// Runs Benson's (1976) exact unconditional pass-alive algorithm for `color` on `board`.
/// Intended for unframed original boards in Phase 1 proof verification and framed-wall invariant checks in F2.
[[nodiscard]] Expected<BensonResult, TopologyError> ComputeBensonPassAlive(
    const BoardState& board,
    Color color);

/// Evaluates deterministic F1 rule proof on the current unframed board tracked by `tracker`.
/// - `kKeepOriginalChain`: `kRuleProven(kDead)` iff all original target chains are captured;
///   `kRuleProven(kUnconditionalAlive)` iff all original target stones survive and their carrier chain(s) are pass-alive.
/// - `kLiveInZone`: static `ProvenDead` is STRICTLY DISABLED; only `kRuleProven(kUnconditionalAlive)`
///   is awarded when attributed witness chains (excluding unrelated pre-existing alive groups) are pass-alive.
[[nodiscard]] Expected<OriginalBoardProof, TopologyError> EvaluateOriginalBoardProof(
    const SurvivalTracker& tracker);

/// Plays a single legal candidate move on an unframed child copy of `root_tracker` (enforcing ko + PSK)
/// and evaluates `EvaluateOriginalBoardProof` on the resulting unframed child position.
[[nodiscard]] Expected<OriginalBoardProof, TopologyError> EvaluateCandidateMoveProof(
    const SurvivalTracker& root_tracker,
    MoveOrPass candidate_move);

/// Builds the F1 `kRuleTerminated` `SolveReport` for an already-settled root position (`best_moves = []`,
/// `goal_proving_move = std::nullopt`, `status_goal_achieved = false`, never fabricates `pass`).
/// Re-verifies that `ctx` is an unadvanced root context matching `problem`, that the root position is
/// actually rule-settled, and that `proof` matches the root evaluation (rejecting child/sub-board proofs).
[[nodiscard]] Expected<SolveReport, TopologyError> BuildRootTerminalReport(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const OriginalBoardProof& proof);

/// Evaluates and verifies root rule settlement directly from `(problem, ctx)` and builds `kRuleTerminated`.
[[nodiscard]] Expected<SolveReport, TopologyError> BuildRootTerminalReport(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx);

/// Runs full F1 validation/topology/history resolution and checks whether the root position is already rule-settled.
[[nodiscard]] Expected<RootProblemCheckResult, TopologyError> EvaluateRootProblem(
    const TsumegoProblem& problem);

} // namespace tsumego::v1
