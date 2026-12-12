#pragma once

#include <cstdint>
#include <span>
#include <string>

#include "common/board_state.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

enum class SekiCheckResult : uint8_t {
    kNotSeki       = 0,
    kLikelySeki    = 1,
    kIndeterminate = 2
};

[[nodiscard]] constexpr const char* ToString(SekiCheckResult result) noexcept {
    switch (result) {
    case SekiCheckResult::kNotSeki:
        return "kNotSeki";
    case SekiCheckResult::kLikelySeki:
        return "kLikelySeki";
    case SekiCheckResult::kIndeterminate:
        return "kIndeterminate";
    }
    return "kIndeterminate";
}

struct SekiDameTriggerResult {
    bool triggered = false;
    std::string reason;
    double target_ownership_mean = 0.0;
    BitMask361 target_witness_mask;
    BitMask361 target_carrier_mask;
    BitMask361 shared_dame_mask;
    BitMask361 candidate_attacker_chains_mask;
    double attacker_inner_ownership_mean = 0.0;
    double min_abs_dame_ownership = 1.0;
};

/// Evaluates whether the probe ownership values satisfy the F5 dame-neutrality trigger
/// (`target_mean >= theta_ko_alive`, adjacent non-Benson attacker chain mean `<= theta_ko_dead`,
/// and shared dame `min(|own|) < theta_dame_neutral`). This is strictly a trigger check and
/// never classifies a candidate as `kSeki`.
[[nodiscard]] SekiDameTriggerResult EvaluateSekiDameTrigger(
    const BoardState& unframed_board,
    Color defender_color,
    const BitMask361& target_witness_mask,
    std::span<const float, kBoardIntersections> ownership_defender,
    const SolverConfig& config,
    const BitMask361& artificial_probe_moves = {},
    const BitMask361& target_carrier_mask = {});

struct SekiCheckInput {
    const ResolvedProblemContext* ctx = nullptr;
    std::span<const MoveOrPass> framed_pv;
    BitMask361 artificial_probe_moves;
    BitMask361 roi_mask;
    bool has_valid_roi = false;
    bool tier2_settled = false;
    bool critical_replies_verified = false;
    bool branch_status_flipped = false;
    Tier2BranchStopReason tier2_stop_reason = Tier2BranchStopReason::kSettled;
};

struct SekiCheckOutcome {
    SekiCheckResult result = SekiCheckResult::kIndeterminate;
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved;
    std::string reason;
    BoardState terminal_unframed_board;
    BitMask361 witness_stones;
    uint32_t independent_true_eye_count = 0;
    BitMask361 shared_dame_mask;
    BitMask361 mutual_attacker_stones;
};

/// Shared deterministic F5 geometric seki check on the unframed original board (`simple_ko_point` + PSK).
/// Never treats ownership neutrality alone as `kSeki`; returns `kIndeterminate` on any artificial-move
/// dependency, out-of-ROI dependency, illegal/PSK replay conflict, unsettled Tier-2 state, throw-in, ko,
/// or snapback defect.
[[nodiscard]] SekiCheckOutcome CheckSekiStructure(const SekiCheckInput& input);

} // namespace tsumego::v1
