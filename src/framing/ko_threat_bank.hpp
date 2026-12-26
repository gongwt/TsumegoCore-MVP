#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "framing/sente_dame.hpp"
#include "topology/benson.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

enum class ProbeVariant : uint8_t {
    kStrict  = 0, // Defender 0 ko threats, Attacker 3 ko threats
    kLenient = 1, // Defender 3 ko threats, Attacker 0 ko threats
    kEqual   = 2  // Defender 2 ko threats, Attacker 2 ko threats
};

enum class ThreatUnscorableReason : uint8_t {
    kNone                     = 0,
    kTriggerIllegal           = 1,
    kResponseIllegal          = 2,
    kCashinIllegal            = 3,
    kCycleDetected            = 4,
    kDependsOnExterior        = 5,
    kNotSettled               = 6,
    kMutualInterference       = 7,
    kRoiTopologyModified      = 8,
    kSwingBelowOrEqualThreshold = 9,
    kPreemptionBreaksThreat   = 10,
    kMissingAllowMove         = 11,
    kDeclaredReferenceMismatch = 12,
    kUsageCountMismatch       = 13,
    kTemplatePackingFailed    = 14
};

struct KoThreatBranchRecord {
    std::string branch_name; // "response" or "ignore_cashin"
    std::vector<ColoredMove> moves;
    std::vector<BoardState> replayed_boards;
    bool settled = false;
    ThreatUnscorableReason unscorable_reason = ThreatUnscorableReason::kNone;
    int32_t owner_local_points = 0;
    int32_t responder_local_points = 0;
    int32_t owner_minus_responder = 0;
};

/// Single self-contained ko threat template instance with explicit coordinates,
/// reference settled points, protection halo, and color-symmetry transform.
struct KoThreatSlot {
    std::string template_id;
    Color owner = Color::kBlack;
    Coord trigger_move;          // Playable by owner
    Coord ignore_cashin_move;    // Playable by owner after responder passes
    Coord response_move;         // Playable by responder after trigger_move
    BitMask361 footprint;        // Exact isolated local region containing the threat template
    BitMask361 guard_zone;       // Orthogonal exterior boundary (OrthogonalNeighbors(footprint) & ~footprint)
    BitMask361 initial_black_stones;
    BitMask361 initial_white_stones;
    int32_t reference_settled_owner_points = 0;
    int32_t reference_settled_responder_points = 0;
    int32_t declared_swing = 0;

    [[nodiscard]] Color responder() const noexcept { return OppositeColor(owner); }

    [[nodiscard]] int32_t reference_black_points() const noexcept {
        return (owner == Color::kBlack) ? reference_settled_owner_points
                                        : reference_settled_responder_points;
    }

    [[nodiscard]] int32_t reference_white_points() const noexcept {
        return (owner == Color::kWhite) ? reference_settled_owner_points
                                        : reference_settled_responder_points;
    }

    /// Returns exact color-swapped symmetric variant (same coordinates, swapped owner/responder stones).
    [[nodiscard]] KoThreatSlot color_swapped() const;
};

struct KoThreatVerificationRecord {
    std::size_t slot_index = 0;
    std::string template_id;
    Color owner = Color::kBlack;
    Color responder = Color::kWhite;
    bool passed = false;
    ThreatUnscorableReason failure_reason = ThreatUnscorableReason::kNone;
    KoThreatBranchRecord response_branch;
    KoThreatBranchRecord ignore_branch;
    int32_t actual_threat_swing = 0;
    double required_swing_lower_bound = 0.0;
    std::vector<Coord> enumerated_preemption_candidates;
    std::optional<Coord> breaking_preemption_move;
    std::string detail;
};

struct KoThreatBankError {
    FramingError framing_error = FramingError::kKoBankInfeasible;
    ThreatUnscorableReason reason = ThreatUnscorableReason::kNone;
    std::optional<std::size_t> failing_slot_index;
    std::optional<Coord> offending_coord;
    std::string message;
    std::vector<KoThreatVerificationRecord> partial_records;
};

struct KoThreatProbeBank {
    ProbeVariant variant = ProbeVariant::kStrict;
    Color defender_color = Color::kBlack;
    uint32_t roi_area = 0;
    double ko_swing_alpha = 2.0;
    uint32_t black_threat_count = 0;
    uint32_t white_threat_count = 0;
    BoardState board_with_bank;
    BitMask361 occupied_points;
    BitMask361 allow_moves_black;
    BitMask361 allow_moves_white;
    std::vector<KoThreatSlot> slots;
    NeutralSenteDamePlacement sente_dame;
    int32_t total_reference_black_points = 0; // Ko threats + sente dame (0) in reference settled state
    int32_t total_reference_white_points = 0;
    std::vector<KoThreatVerificationRecord> verification_records;
};

struct KoThreatInjectionRequest {
    BoardState base_board;
    BitMask361 roi_mask;
    BitMask361 forbidden_mask; // Existing stones / ROI / framing walls where threats & dame cannot overlap
    Color defender_color = Color::kBlack;
    ProbeVariant variant = ProbeVariant::kStrict;
    double ko_swing_alpha = 2.0;
    bool enable_neutral_sente_dame = false;
    std::optional<uint32_t> explicit_black_threats; // Optional override for symmetric / fixed tests
    std::optional<uint32_t> explicit_white_threats;
};

/// Instantiates an edge-flush preemption-immune ko threat template:
/// - `edge_side`: 0=top, 1=bottom, 2=left, 3=right
/// - `eye_tab_mode`:
///   - 0/1: `edge_courtyard_e*_m*` (`interior_depth >= 5`, `interior_width >= 9`)
///   - 2: `edge_shallow_<id>x<iw>` (`interior_depth >= 4`, `interior_width >= 9`)
///   - 3: `edge_w9_<id>x<iw>` (`interior_depth >= 6`, `interior_width >= 7`)
///   - 4: `edge_w7_<id>x<iw>` (`interior_depth >= 8`, `interior_width >= 5`)
///   - 5: `edge_compact_<id>x<iw>` (`interior_depth >= 5`, `interior_width >= 7`)
[[nodiscard]] Expected<KoThreatSlot, KoThreatBankError> InstantiateEdgeKoThreatTemplate(
    Color owner,
    uint8_t edge_side,
    uint8_t anchor_along_edge,
    uint8_t interior_depth,
    uint8_t interior_width,
    uint8_t eye_tab_mode = 0);

/// Instantiates a corner-anchored preemption-immune ko threat template (`corner_ko_<h>x<w>`):
/// - `corner_id`: 0=top-left, 1=top-right, 2=bottom-left, 3=bottom-right
/// - Valid `(total_height, total_width)` ranges:
///   - `total_height == 4 && total_width >= 11`
///   - `total_height == 5 && total_width >= 9`
///   - `total_height >= 6 && total_width >= 7`
/// - `transposed`: swaps local `(row, col)` axes prior to corner reflection
[[nodiscard]] Expected<KoThreatSlot, KoThreatBankError> InstantiateCornerKoThreatTemplate(
    Color owner,
    uint8_t corner_id,
    uint8_t total_height,
    uint8_t total_width,
    bool transposed = false);

/// Instantiates an edge-independent interior preemption-immune ko threat template:
/// - `interior_height >= 10`, `interior_width >= 5` (swaps H/W on board when `transposed == true`)
[[nodiscard]] Expected<KoThreatSlot, KoThreatBankError> InstantiateInteriorKoThreatTemplate(
    Color owner,
    uint8_t top_row,
    uint8_t left_col,
    uint8_t interior_height,
    uint8_t interior_width,
    bool transposed = false);

/// Runs the full four-step verifier + static `allowMoves` anti-preemption enumeration +
/// independent multi-slot sequential/reverse replay check against `bank`.
[[nodiscard]] Expected<std::vector<KoThreatVerificationRecord>, KoThreatBankError> VerifyKoThreatProbeBank(
    const KoThreatProbeBank& bank,
    const BoardState& original_board,
    const BitMask361& roi_mask,
    uint32_t expected_black_threats,
    uint32_t expected_white_threats);

/// Deterministically packs, wires `allowMoves` (and optional neutral sente dame), and verifies a probe bank.
[[nodiscard]] Expected<KoThreatProbeBank, KoThreatBankError> BuildAndVerifyKoThreatProbe(
    const KoThreatInjectionRequest& req);

/// Builds and verifies all three probe variants (`kStrict`, `kLenient`, `kEqual`) in deterministic order.
[[nodiscard]] Expected<std::array<KoThreatProbeBank, 3>, KoThreatBankError> BuildThreeStateKoProbes(
    const KoThreatInjectionRequest& base_req);

/// Scores a settled template slot's footprint on a concrete board state using the exact same F3
/// ownership/area counting routine used by four-step verification.
[[nodiscard]] Expected<std::pair<int32_t, int32_t>, KoThreatBankError> ScoreKoThreatSlotFootprintOnBoard(
    const BoardState& full_board,
    const KoThreatSlot& slot,
    const BitMask361& allow_moves_black,
    const BitMask361& allow_moves_white);

} // namespace tsumego::v1
