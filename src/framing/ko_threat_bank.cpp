#include "framing/ko_threat_bank.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "common/zobrist.hpp"

namespace tsumego::v1 {
namespace {

Coord EdgeMapCoord(
    uint8_t edge_side,
    uint8_t anchor_along_edge,
    uint8_t dr,
    uint8_t dc) noexcept {
    switch (edge_side) {
        case 0: // top
            return Coord{dr, static_cast<uint8_t>(anchor_along_edge + dc)};
        case 1: // bottom
            return Coord{static_cast<uint8_t>(18U - dr), static_cast<uint8_t>(anchor_along_edge + dc)};
        case 2: // left
            return Coord{static_cast<uint8_t>(anchor_along_edge + dc), dr};
        case 3: // right
        default:
            return Coord{static_cast<uint8_t>(anchor_along_edge + dc), static_cast<uint8_t>(18U - dr)};
    }
}

void PlaceOwnerStone(KoThreatSlot& slot, Color owner, Coord c) noexcept {
    if (owner == Color::kBlack) {
        slot.initial_black_stones.set(c);
    } else {
        slot.initial_white_stones.set(c);
    }
}

void PlaceResponderStone(KoThreatSlot& slot, Color owner, Coord c) noexcept {
    if (owner == Color::kBlack) {
        slot.initial_white_stones.set(c);
    } else {
        slot.initial_black_stones.set(c);
    }
}

KoThreatBankError MakeBankError(
    ThreatUnscorableReason reason,
    std::string message,
    std::optional<std::size_t> slot_idx = std::nullopt,
    std::optional<Coord> coord = std::nullopt,
    std::vector<KoThreatVerificationRecord> partial = {},
    FramingError framing_err = FramingError::kKoBankInfeasible) {
    return KoThreatBankError{
        .framing_error = framing_err,
        .reason = reason,
        .failing_slot_index = slot_idx,
        .offending_coord = coord,
        .message = std::move(message),
        .partial_records = std::move(partial),
    };
}

struct ChainTopologySignature {
    BitMask361 all_black;
    BitMask361 all_white;
    std::vector<std::pair<BitMask361, BitMask361>> black_chains_and_libs;
    std::vector<std::pair<BitMask361, BitMask361>> white_chains_and_libs;
};

ChainTopologySignature CaptureRegionSignature(
    const BoardState& board,
    const BitMask361& region_stones_mask) noexcept {
    ChainTopologySignature sig;
    const BitMask361 b = SanitizeMask(board.black_stones);
    const BitMask361 w = SanitizeMask(board.white_stones);
    const BitMask361 empty = kAllBoardPointsMask & ~(b | w);

    sig.all_black = b & region_stones_mask;
    sig.all_white = w & region_stones_mask;

    BitMask361 rem_b = sig.all_black;
    while (!rem_b.empty()) {
        const uint16_t anchor = FirstPointIndex(rem_b);
        const BitMask361 chain = FloodFillComponent(SinglePointMask(anchor), b);
        const BitMask361 libs = OrthogonalNeighbors(chain) & empty;
        sig.black_chains_and_libs.emplace_back(chain, libs);
        rem_b = rem_b & ~chain;
    }

    BitMask361 rem_w = sig.all_white;
    while (!rem_w.empty()) {
        const uint16_t anchor = FirstPointIndex(rem_w);
        const BitMask361 chain = FloodFillComponent(SinglePointMask(anchor), w);
        const BitMask361 libs = OrthogonalNeighbors(chain) & empty;
        sig.white_chains_and_libs.emplace_back(chain, libs);
        rem_w = rem_w & ~chain;
    }
    return sig;
}

bool SignaturesEqual(
    const ChainTopologySignature& a,
    const ChainTopologySignature& b) noexcept {
    return a.all_black == b.all_black &&
           a.all_white == b.all_white &&
           a.black_chains_and_libs == b.black_chains_and_libs &&
           a.white_chains_and_libs == b.white_chains_and_libs;
}

bool SameFootprintState(
    const BoardState& a,
    const BoardState& b,
    const BitMask361& footprint) noexcept {
    return (SanitizeMask(a.black_stones) & footprint) == (SanitizeMask(b.black_stones) & footprint) &&
           (SanitizeMask(a.white_stones) & footprint) == (SanitizeMask(b.white_stones) & footprint) &&
           (!a.simple_ko_point.has_value() || !footprint.test(*a.simple_ko_point) ||
            a.simple_ko_point == b.simple_ko_point);
}

// Verifies 1-ply Benson pass-alive inside `footprint` for all `responder` stones:
// for `owner` pass AND for EVERY legal `owner` move inside `footprint`, there exists a legal
// `responder` reply inside `footprint` after which `ComputeBensonPassAlive` proves `responder` pass-alive.
bool IsResponderOnePlyBensonAliveInFootprint(
    const BoardState& isolated_board,
    Color owner,
    const BitMask361& footprint) {
    const Color responder = OppositeColor(owner);
    const BitMask361 resp_stones = SanitizeMask(
        (responder == Color::kBlack) ? isolated_board.black_stones : isolated_board.white_stones);
    if (resp_stones.empty()) {
        return false;
    }

    if (const auto direct_benson = ComputeBensonPassAlive(isolated_board, responder);
        direct_benson && direct_benson->are_all_stones_alive(resp_stones)) {
        return true;
    }

    std::vector<MoveOrPass> owner_probes;
    owner_probes.push_back(MoveOrPass::pass());
    const auto legal_owner = EnumerateLegalMoves(isolated_board, owner);
    if (!legal_owner) {
        return false;
    }
    for (const MoveOrPass m : *legal_owner) {
        if (!m.is_pass() && footprint.test(m.to_coord())) {
            owner_probes.push_back(m);
        }
    }

    for (const MoveOrPass om : owner_probes) {
        const auto after_owner = PlayMove(isolated_board, owner, om);
        if (!after_owner) {
            continue;
        }
        const BitMask361 resp_after_owner = SanitizeMask(
            (responder == Color::kBlack) ? after_owner->black_stones : after_owner->white_stones);
        if (resp_after_owner != resp_stones) {
            return false;
        }
        if (const auto already_alive = ComputeBensonPassAlive(*after_owner, responder);
            already_alive && already_alive->are_all_stones_alive(resp_stones)) {
            continue;
        }

        const auto legal_resp = EnumerateLegalMoves(*after_owner, responder);
        if (!legal_resp) {
            return false;
        }
        bool found_benson_reply = false;
        for (const MoveOrPass rm : *legal_resp) {
            if (rm.is_pass() || !footprint.test(rm.to_coord())) {
                continue;
            }
            const auto after_resp = PlayMove(*after_owner, responder, rm);
            if (!after_resp) {
                continue;
            }
            const BitMask361 resp_final = SanitizeMask(
                (responder == Color::kBlack) ? after_resp->black_stones : after_resp->white_stones);
            if ((resp_final & resp_stones) != resp_stones) {
                continue;
            }
            const auto benson_final = ComputeBensonPassAlive(*after_resp, responder);
            if (benson_final &&
                benson_final->are_all_stones_alive(resp_stones) &&
                benson_final->are_all_stones_alive(resp_final)) {
                found_benson_reply = true;
                break;
            }
        }
        if (!found_benson_reply) {
            return false;
        }
    }
    return true;
}

bool CheckResponderSurvivesAllowSequences(
    const BoardHistory& hist,
    Color owner,
    const BitMask361& allow_owner_fp,
    const BitMask361& orig_resp_stones) {
    const Color responder = OppositeColor(owner);
    bool survived = true;
    ForEachPoint(allow_owner_fp, [&](uint16_t idx) {
        if (!survived) {
            return;
        }
        const MoveOrPass mv = MoveOrPass{idx};
        if (!hist.is_legal(mv)) {
            return;
        }
        BoardHistory next_hist = hist;
        const auto play_res = next_hist.play(ColoredMove{owner, mv});
        if (!play_res) {
            return;
        }
        const BitMask361 resp_after = SanitizeMask(
            (responder == Color::kBlack) ? play_res->next_state.black_stones
                                         : play_res->next_state.white_stones);
        if (resp_after != orig_resp_stones) {
            survived = false;
            return;
        }
        if (!next_hist.play(ColoredMove{responder, MoveOrPass::pass()})) {
            survived = false;
            return;
        }
        if (!CheckResponderSurvivesAllowSequences(
                next_hist, owner, allow_owner_fp, orig_resp_stones)) {
            survived = false;
        }
    });
    return survived;
}

bool IsResponderSettledUnderAllowMoves(
    const BoardState& isolated_board,
    Color owner,
    const KoThreatSlot& slot,
    const BitMask361& allow_owner_fp,
    const BitMask361& allow_resp_fp) {
    const Color responder = OppositeColor(owner);
    const BitMask361 resp_stones = SanitizeMask(
        (responder == Color::kBlack) ? isolated_board.black_stones : isolated_board.white_stones);
    if (resp_stones.empty()) {
        return false;
    }

    // Path A: Direct Benson pass-alive certificate for responder.
    if (const auto direct_benson = ComputeBensonPassAlive(isolated_board, responder);
        direct_benson && direct_benson->are_all_stones_alive(resp_stones)) {
        return true;
    }

    // Path B: Allowlist-constrained 1-ply Benson survival against every allowlisted owner probe.
    const bool path_b_ok = [&]() -> bool {
        std::vector<MoveOrPass> owner_probes;
        owner_probes.push_back(MoveOrPass::pass());
        const auto legal_owner = EnumerateLegalMoves(isolated_board, owner);
        if (!legal_owner) {
            return false;
        }
        for (const MoveOrPass m : *legal_owner) {
            if (!m.is_pass() && allow_owner_fp.test(m.to_coord())) {
                owner_probes.push_back(m);
            }
        }
        for (const MoveOrPass om : owner_probes) {
            const auto after_owner = PlayMove(isolated_board, owner, om);
            if (!after_owner) {
                continue;
            }
            const BitMask361 resp_after_owner = SanitizeMask(
                (responder == Color::kBlack) ? after_owner->black_stones
                                             : after_owner->white_stones);
            if (resp_after_owner != resp_stones) {
                return false;
            }
            if (const auto already_alive = ComputeBensonPassAlive(*after_owner, responder);
                already_alive && already_alive->are_all_stones_alive(resp_stones)) {
                continue;
            }
            const auto legal_resp = EnumerateLegalMoves(*after_owner, responder);
            if (!legal_resp) {
                return false;
            }
            bool found_benson_reply = false;
            for (const MoveOrPass rm : *legal_resp) {
                if (rm.is_pass() || !allow_resp_fp.test(rm.to_coord())) {
                    continue;
                }
                const auto after_resp = PlayMove(*after_owner, responder, rm);
                if (!after_resp) {
                    continue;
                }
                const BitMask361 resp_final = SanitizeMask(
                    (responder == Color::kBlack) ? after_resp->black_stones
                                                 : after_resp->white_stones);
                if ((resp_final & resp_stones) != resp_stones) {
                    continue;
                }
                const auto benson_final = ComputeBensonPassAlive(*after_resp, responder);
                if (benson_final &&
                    benson_final->are_all_stones_alive(resp_stones) &&
                    benson_final->are_all_stones_alive(resp_final)) {
                    found_benson_reply = true;
                    break;
                }
            }
            if (!found_benson_reply) {
                return false;
            }
        }
        return true;
    }();
    if (path_b_ok) {
        return true;
    }

    // Path C: Minimal slot allowlist closure — no extra owner attack moves beyond {trigger, cashin},
    // and exhaustive allowlisted owner sequences cannot capture any responder stone.
    const BitMask361 minimal_owner_fp =
        SinglePointMask(slot.trigger_move) | SinglePointMask(slot.ignore_cashin_move);
    if (!(allow_owner_fp & ~minimal_owner_fp).empty()) {
        return false;
    }
    auto hist = BoardHistory::from_setup(isolated_board, owner);
    if (!hist) {
        return false;
    }
    return CheckResponderSurvivesAllowSequences(*hist, owner, allow_owner_fp, resp_stones);
}

struct LocalScoreOutcome {
    bool settled = false;
    ThreatUnscorableReason unscorable_reason = ThreatUnscorableReason::kNone;
    int32_t owner_points = 0;
    int32_t responder_points = 0;
    std::string detail;
};

LocalScoreOutcome ScoreSettledTemplateFootprint(
    const BoardState& full_board,
    const KoThreatSlot& slot,
    const BitMask361& allow_moves_black,
    const BitMask361& allow_moves_white) {
    LocalScoreOutcome out;
    const BitMask361 fp = SanitizeMask(slot.footprint);
    const BitMask361 b_full = SanitizeMask(full_board.black_stones);
    const BitMask361 w_full = SanitizeMask(full_board.white_stones);
    const BitMask361 empty_full = kAllBoardPointsMask & ~(b_full | w_full);
    const BitMask361 outside_stones = (b_full | w_full) & ~fp;

    const BitMask361 footprint_stones = (b_full | w_full) & fp;
    if (!(OrthogonalNeighbors(footprint_stones) & outside_stones).empty()) {
        out.unscorable_reason = ThreatUnscorableReason::kDependsOnExterior;
        out.detail = "Template stones touch stones outside footprint.";
        return out;
    }

    const BitMask361 footprint_empty = fp & ~footprint_stones;
    if (!(OrthogonalNeighbors(footprint_empty) & ~fp).empty()) {
        out.unscorable_reason = ThreatUnscorableReason::kDependsOnExterior;
        out.detail = "Template interior empty intersection leaks liberty outside footprint.";
        return out;
    }

    const Color owner = slot.owner;
    const Color responder = slot.responder();
    const BitMask361 owner_in = (owner == Color::kBlack ? b_full : w_full) & fp;
    const BitMask361 resp_in = (responder == Color::kBlack ? b_full : w_full) & fp;
    const BitMask361 outside_empty = empty_full & ~fp;

    // Only owner pass-alive wall may border exterior empty points
    if (!(OrthogonalNeighbors(resp_in) & outside_empty).empty()) {
        out.unscorable_reason = ThreatUnscorableReason::kDependsOnExterior;
        out.detail = "Responder stone borders empty points outside footprint.";
        return out;
    }

    BoardState isolated;
    isolated.black_stones = b_full & fp;
    isolated.white_stones = w_full & fp;
    SyncPositionHash(isolated);
    if (!ValidateBoardState(isolated).has_value()) {
        out.unscorable_reason = ThreatUnscorableReason::kNotSettled;
        out.detail = "Isolated template board failed state validation.";
        return out;
    }

    const auto owner_benson = ComputeBensonPassAlive(isolated, owner);
    const auto boundary_stones = OrthogonalNeighbors(~fp) & footprint_stones;
    if (!owner_benson ||
        (!boundary_stones.empty() && !owner_benson->are_all_stones_alive(boundary_stones)) ||
        (boundary_stones.empty() && !owner_in.empty() &&
         !owner_benson->are_all_stones_alive(owner_in))) {
        out.unscorable_reason = ThreatUnscorableReason::kNotSettled;
        out.detail = "Template owner wall/group is not Benson pass-alive within isolated footprint.";
        return out;
    }

    if (!resp_in.empty()) {
        if (!owner_in.empty() && !owner_benson->are_all_stones_alive(owner_in)) {
            out.unscorable_reason = ThreatUnscorableReason::kNotSettled;
            out.detail = "Unsettled owner chain remains next to responder stones.";
            return out;
        }
        if (!IsResponderOnePlyBensonAliveInFootprint(isolated, owner, fp)) {
            out.unscorable_reason = ThreatUnscorableReason::kNotSettled;
            out.detail = "Template responder group is neither Benson pass-alive nor 1-ply certified inside footprint.";
            return out;
        }
        const BitMask361 allow_owner_fp =
            SanitizeMask((owner == Color::kBlack) ? allow_moves_black : allow_moves_white) & fp;
        const BitMask361 allow_resp_fp =
            SanitizeMask((responder == Color::kBlack) ? allow_moves_black : allow_moves_white) & fp;
        if (!IsResponderSettledUnderAllowMoves(isolated, owner, slot, allow_owner_fp, allow_resp_fp)) {
            out.unscorable_reason = ThreatUnscorableReason::kNotSettled;
            out.detail = "Template responder group is not settled under final bilateral allowMoves.";
            return out;
        }
    }

    int32_t owner_area = static_cast<int32_t>(owner_in.count());
    int32_t resp_area = static_cast<int32_t>(resp_in.count());
    if (resp_in.empty()) {
        owner_area = static_cast<int32_t>(fp.count());
        resp_area = 0;
    } else {
        BitMask361 rem = footprint_empty;
        while (!rem.empty()) {
            const uint16_t anchor = FirstPointIndex(rem);
            const BitMask361 comp = FloodFillComponent(SinglePointMask(anchor), footprint_empty);
            rem = rem & ~comp;
            const BitMask361 nbr = OrthogonalNeighbors(comp) & fp;
            const bool touches_owner = !(nbr & owner_in).empty();
            const bool touches_resp = !(nbr & resp_in).empty();
            if (touches_owner && !touches_resp) {
                owner_area += static_cast<int32_t>(comp.count());
            } else if (touches_resp && !touches_owner) {
                resp_area += static_cast<int32_t>(comp.count());
            } else if (touches_owner && touches_resp) {
                const auto resp_benson = ComputeBensonPassAlive(isolated, responder);
                if (!resp_benson || !resp_benson->are_all_stones_alive(nbr & resp_in)) {
                    out.unscorable_reason = ThreatUnscorableReason::kNotSettled;
                    out.detail = "Shared empty region between unsettled responder and owner.";
                    return out;
                }
            }
        }
    }

    out.settled = true;
    out.owner_points = owner_area;
    out.responder_points = resp_area;
    return out;
}

KoThreatVerificationRecord EvaluateSingleSlotFourStep(
    const BoardState& start_board,
    std::size_t slot_index,
    const KoThreatSlot& slot,
    const BitMask361& roi_mask,
    const std::vector<KoThreatSlot>& all_slots,
    const BitMask361& allow_moves_black,
    const BitMask361& allow_moves_white,
    double ko_swing_alpha,
    uint32_t roi_area,
    bool check_declared_reference) {
    KoThreatVerificationRecord rec;
    rec.slot_index = slot_index;
    rec.template_id = slot.template_id;
    rec.owner = slot.owner;
    rec.responder = slot.responder();
    rec.required_swing_lower_bound = ko_swing_alpha * static_cast<double>(roi_area);
    rec.response_branch.branch_name = "response";
    rec.ignore_branch.branch_name = "ignore_cashin";

    const Color owner = slot.owner;
    const Color responder = slot.responder();

    const ChainTopologySignature baseline_roi = CaptureRegionSignature(start_board, roi_mask);
    std::vector<ChainTopologySignature> baseline_others;
    baseline_others.reserve(all_slots.size());
    for (std::size_t j = 0; j < all_slots.size(); ++j) {
        if (j != slot_index) {
            baseline_others.push_back(CaptureRegionSignature(start_board, all_slots[j].footprint));
        } else {
            baseline_others.emplace_back();
        }
    }

    auto verify_others_unchanged = [&](const BoardState& b,
                                       ThreatUnscorableReason& out_reason,
                                       std::string& out_msg) -> bool {
        if ((SanitizeMask(start_board.black_stones) & ~slot.footprint) !=
                (SanitizeMask(b.black_stones) & ~slot.footprint) ||
            (SanitizeMask(start_board.white_stones) & ~slot.footprint) !=
                (SanitizeMask(b.white_stones) & ~slot.footprint)) {
            out_reason = ThreatUnscorableReason::kDependsOnExterior;
            out_msg = "Ko threat branch altered stones outside its declared footprint.";
            return false;
        }
        if (!SignaturesEqual(baseline_roi, CaptureRegionSignature(b, roi_mask))) {
            out_reason = ThreatUnscorableReason::kRoiTopologyModified;
            out_msg = "Ko threat branch altered ROI stone/liberty topology.";
            return false;
        }
        for (std::size_t j = 0; j < all_slots.size(); ++j) {
            if (j == slot_index) {
                continue;
            }
            if (!SignaturesEqual(baseline_others[j], CaptureRegionSignature(b, all_slots[j].footprint))) {
                out_reason = ThreatUnscorableReason::kMutualInterference;
                out_msg = "Ko threat branch altered another ko threat slot's stone/liberty topology.";
                return false;
            }
        }
        return true;
    };

    // Build isolated mirror start board for exterior-dependence check
    BoardState isolated_start;
    isolated_start.black_stones = SanitizeMask(start_board.black_stones) & slot.footprint;
    isolated_start.white_stones = SanitizeMask(start_board.white_stones) & slot.footprint;
    SyncPositionHash(isolated_start);
    if (!ValidateBoardState(isolated_start).has_value()) {
        rec.failure_reason = ThreatUnscorableReason::kDependsOnExterior;
        rec.detail = "Isolated slot start board depends on exterior stones/liberties.";
        return rec;
    }

    // Step 1: Trigger move
    auto hist_res = BoardHistory::from_setup(start_board, owner);
    auto iso_hist_res = BoardHistory::from_setup(isolated_start, owner);
    if (!hist_res || !iso_hist_res) {
        rec.failure_reason = ThreatUnscorableReason::kTriggerIllegal;
        rec.detail = "Failed to initialize BoardHistory from probe board.";
        return rec;
    }

    const ColoredMove trig{owner, MoveOrPass::from_coord(slot.trigger_move)};
    const auto trig_play = hist_res->play(trig);
    if (!trig_play) {
        rec.failure_reason = (trig_play.error().code == HistoryErrorCode::kSuperkoForbidden)
                                 ? ThreatUnscorableReason::kCycleDetected
                                 : ThreatUnscorableReason::kTriggerIllegal;
        rec.detail = "Trigger move illegal: " + trig_play.error().detail.reason;
        return rec;
    }
    const auto iso_trig_play = iso_hist_res->play(trig);
    if (!iso_trig_play ||
        !SameFootprintState(trig_play->next_state, iso_trig_play->next_state, slot.footprint)) {
        rec.failure_reason = ThreatUnscorableReason::kDependsOnExterior;
        rec.detail = "Trigger transition inside footprint differs from isolated footprint replay.";
        return rec;
    }
    if (!verify_others_unchanged(trig_play->next_state, rec.failure_reason, rec.detail)) {
        return rec;
    }

    // Step 2: Responder replies (`response_move`) -> reference settled state
    {
        BoardHistory resp_hist = *hist_res;
        BoardHistory iso_resp_hist = *iso_hist_res;
        const ColoredMove resp_cm{responder, MoveOrPass::from_coord(slot.response_move)};
        rec.response_branch.moves = {trig, resp_cm};
        rec.response_branch.replayed_boards.push_back(trig_play->next_state);

        const auto resp_play = resp_hist.play(resp_cm);
        if (!resp_play) {
            const bool is_cycle =
                (resp_play.error().code == HistoryErrorCode::kSuperkoForbidden) ||
                (trig_play->next_state.simple_ko_point.has_value() &&
                 *trig_play->next_state.simple_ko_point == slot.response_move);
            rec.response_branch.unscorable_reason =
                is_cycle ? ThreatUnscorableReason::kCycleDetected
                         : ThreatUnscorableReason::kResponseIllegal;
            rec.failure_reason = rec.response_branch.unscorable_reason;
            rec.detail = "Response move illegal: " + resp_play.error().detail.reason;
            return rec;
        }
        rec.response_branch.replayed_boards.push_back(resp_play->next_state);

        const auto iso_resp_play = iso_resp_hist.play(resp_cm);
        if (!iso_resp_play ||
            !SameFootprintState(resp_play->next_state, iso_resp_play->next_state, slot.footprint)) {
            rec.response_branch.unscorable_reason = ThreatUnscorableReason::kDependsOnExterior;
            rec.failure_reason = ThreatUnscorableReason::kDependsOnExterior;
            rec.detail = "Response transition depends on exterior stones or liberties.";
            return rec;
        }
        if (!verify_others_unchanged(resp_play->next_state, rec.failure_reason, rec.detail)) {
            rec.response_branch.unscorable_reason = rec.failure_reason;
            return rec;
        }

        const LocalScoreOutcome resp_score =
            ScoreSettledTemplateFootprint(
                resp_play->next_state, slot, allow_moves_black, allow_moves_white);
        if (!resp_score.settled) {
            rec.response_branch.unscorable_reason = resp_score.unscorable_reason;
            rec.failure_reason = resp_score.unscorable_reason;
            rec.detail = "Response branch failed local settling: " + resp_score.detail;
            return rec;
        }
        rec.response_branch.settled = true;
        rec.response_branch.owner_local_points = resp_score.owner_points;
        rec.response_branch.responder_local_points = resp_score.responder_points;
        rec.response_branch.owner_minus_responder =
            resp_score.owner_points - resp_score.responder_points;

        if (check_declared_reference &&
            (resp_score.owner_points != slot.reference_settled_owner_points ||
             resp_score.responder_points != slot.reference_settled_responder_points)) {
            rec.response_branch.unscorable_reason = ThreatUnscorableReason::kDeclaredReferenceMismatch;
            rec.failure_reason = ThreatUnscorableReason::kDeclaredReferenceMismatch;
            rec.detail = "Response settled points mismatch slot's declared reference settled points.";
            return rec;
        }
    }

    // Step 3: Responder passes, Owner cashes in (`ignore_cashin_move`)
    {
        BoardHistory ign_hist = *hist_res;
        BoardHistory iso_ign_hist = *iso_hist_res;
        const ColoredMove pass_cm{responder, MoveOrPass::pass()};
        const ColoredMove cash_cm{owner, MoveOrPass::from_coord(slot.ignore_cashin_move)};
        rec.ignore_branch.moves = {trig, pass_cm, cash_cm};
        rec.ignore_branch.replayed_boards.push_back(trig_play->next_state);

        const auto pass_play = ign_hist.play(pass_cm);
        const auto iso_pass_play = iso_ign_hist.play(pass_cm);
        if (!pass_play || !iso_pass_play) {
            rec.ignore_branch.unscorable_reason = ThreatUnscorableReason::kCashinIllegal;
            rec.failure_reason = ThreatUnscorableReason::kCashinIllegal;
            rec.detail = "Responder pass failed in ignore branch.";
            return rec;
        }
        rec.ignore_branch.replayed_boards.push_back(pass_play->next_state);

        const auto cash_play = ign_hist.play(cash_cm);
        if (!cash_play) {
            rec.ignore_branch.unscorable_reason =
                (cash_play.error().code == HistoryErrorCode::kSuperkoForbidden)
                    ? ThreatUnscorableReason::kCycleDetected
                    : ThreatUnscorableReason::kCashinIllegal;
            rec.failure_reason = rec.ignore_branch.unscorable_reason;
            rec.detail = "Cash-in move illegal: " + cash_play.error().detail.reason;
            return rec;
        }
        rec.ignore_branch.replayed_boards.push_back(cash_play->next_state);

        const auto iso_cash_play = iso_ign_hist.play(cash_cm);
        if (!iso_cash_play ||
            !SameFootprintState(cash_play->next_state, iso_cash_play->next_state, slot.footprint)) {
            rec.ignore_branch.unscorable_reason = ThreatUnscorableReason::kDependsOnExterior;
            rec.failure_reason = ThreatUnscorableReason::kDependsOnExterior;
            rec.detail = "Cash-in transition depends on exterior stones or liberties.";
            return rec;
        }
        if (!verify_others_unchanged(cash_play->next_state, rec.failure_reason, rec.detail)) {
            rec.ignore_branch.unscorable_reason = rec.failure_reason;
            return rec;
        }

        const LocalScoreOutcome ign_score =
            ScoreSettledTemplateFootprint(
                cash_play->next_state, slot, allow_moves_black, allow_moves_white);
        if (!ign_score.settled) {
            rec.ignore_branch.unscorable_reason = ign_score.unscorable_reason;
            rec.failure_reason = ign_score.unscorable_reason;
            rec.detail = "Ignore/cash-in branch failed local settling: " + ign_score.detail;
            return rec;
        }
        rec.ignore_branch.settled = true;
        rec.ignore_branch.owner_local_points = ign_score.owner_points;
        rec.ignore_branch.responder_local_points = ign_score.responder_points;
        rec.ignore_branch.owner_minus_responder =
            ign_score.owner_points - ign_score.responder_points;
    }

    rec.actual_threat_swing =
        rec.ignore_branch.owner_minus_responder - rec.response_branch.owner_minus_responder;
    if (!std::isfinite(rec.required_swing_lower_bound) ||
        !(static_cast<double>(rec.actual_threat_swing) > rec.required_swing_lower_bound)) {
        rec.failure_reason = ThreatUnscorableReason::kSwingBelowOrEqualThreshold;
        rec.detail = "ActualThreatSwing is not strictly greater than ko_swing_alpha * roi_area.";
        return rec;
    }

    rec.passed = true;
    return rec;
}

std::vector<KoThreatSlot> GenerateSlotCandidates(
    Color owner,
    const BitMask361& forbidden_for_footprint,
    const BitMask361& existing_stones,
    double required_swing_lower_bound) {
    std::vector<KoThreatSlot> out;

    auto try_push_slot = [&](Expected<KoThreatSlot, KoThreatBankError> maybe_slot) {
        if (!maybe_slot) {
            return;
        }
        KoThreatSlot& s = *maybe_slot;
        if (!std::isfinite(required_swing_lower_bound) ||
            !(static_cast<double>(s.declared_swing) > required_swing_lower_bound)) {
            return;
        }
        if (!(s.footprint & forbidden_for_footprint).empty()) {
            return;
        }
        if (!(s.guard_zone & existing_stones).empty()) {
            return;
        }
        out.push_back(std::move(s));
    };

    // 1. Compact edge templates across all 4 edges (5x11 shallow, 7x9/9x7 compact, 6x11 courtyard, ...)
    const std::array<std::tuple<uint8_t, uint8_t, uint8_t>, 14> edge_dims = {{
        {4, 9, 2},   // 5x11 (55 cells, swing=56)
        {6, 7, 3},   // 7x9  (63 cells, width=9, swing=56)
        {8, 5, 4},   // 9x7  (63 cells, width=7, swing=60)
        {4, 11, 2},  // 5x13 (65 cells, swing=72)
        {7, 7, 3},   // 8x9  (72 cells, width=9, swing=70)
        {9, 5, 4},   // 10x7 (70 cells, width=7, swing=70)
        {8, 6, 4},   // 9x8  (72 cells, width=8, swing=72)
        {5, 9, 0},   // 6x11 (66 cells, swing=74)
        {5, 9, 1},   // 6x11 mirrored
        {4, 13, 2},  // 5x15 (75 cells, swing=88)
        {5, 10, 0},  // 6x12 (72 cells, swing=84)
        {6, 9, 0},   // 7x11 (77 cells, swing=92)
        {5, 11, 0},  // 6x13 (78 cells, swing=94)
        {6, 11, 0},  // 7x13 (91 cells, swing=116)
    }};
    for (const auto& [depth, width, mode] : edge_dims) {
        const int32_t interior_pts = (mode == 3U || mode == 4U)
            ? (static_cast<int32_t>(depth) - 2) * static_cast<int32_t>(width)
            : static_cast<int32_t>(depth) * static_cast<int32_t>(width) - 8;
        if (!std::isfinite(required_swing_lower_bound) ||
            !(static_cast<double>(2 * interior_pts) > required_swing_lower_bound)) {
            continue;
        }
        for (uint8_t edge = 0; edge < 4; ++edge) {
            for (uint8_t anchor = 0; anchor + width + 2U <= kDefaultBoardSize; ++anchor) {
                try_push_slot(InstantiateEdgeKoThreatTemplate(
                    owner, edge, anchor, depth, width, mode));
            }
        }
    }

    // 2. Edge-independent interior templates (12x7 / 7x12 and larger)
    const std::array<std::pair<uint8_t, uint8_t>, 6> int_dims = {{
        {10, 5},
        {11, 5},
        {10, 6},
        {12, 5},
        {11, 6},
        {12, 7},
    }};
    for (const auto& [ih, iw] : int_dims) {
        const int32_t interior_pts = static_cast<int32_t>(ih) * static_cast<int32_t>(iw) - 8;
        if (!std::isfinite(required_swing_lower_bound) ||
            !(static_cast<double>(2 * interior_pts) > required_swing_lower_bound)) {
            continue;
        }
        for (const bool transposed : {false, true}) {
            const uint8_t total_h = transposed ? static_cast<uint8_t>(iw + 2U)
                                               : static_cast<uint8_t>(ih + 2U);
            const uint8_t total_w = transposed ? static_cast<uint8_t>(ih + 2U)
                                               : static_cast<uint8_t>(iw + 2U);
            for (uint8_t r = 0; r + total_h <= kDefaultBoardSize; ++r) {
                for (uint8_t c = 0; c + total_w <= kDefaultBoardSize; ++c) {
                    try_push_slot(InstantiateInteriorKoThreatTemplate(
                        owner, r, c, ih, iw, transposed));
                }
            }
        }
    }

    auto edge_touch_score = [](const BitMask361& fp) noexcept -> int {
        int r_min = 19;
        int r_max = -1;
        int c_min = 19;
        int c_max = -1;
        ForEachPoint(fp, [&](uint16_t idx) {
            const int r = static_cast<int>(idx / kDefaultBoardSize);
            const int c = static_cast<int>(idx % kDefaultBoardSize);
            r_min = std::min(r_min, r);
            r_max = std::max(r_max, r);
            c_min = std::min(c_min, c);
            c_max = std::max(c_max, c);
        });
        int score = 0;
        if (r_min == 0 || r_max == 18) {
            ++score;
        }
        if (c_min == 0 || c_max == 18) {
            ++score;
        }
        return score;
    };

    std::stable_sort(out.begin(), out.end(), [&](const KoThreatSlot& a, const KoThreatSlot& b) {
        if (a.footprint.count() != b.footprint.count()) {
            return a.footprint.count() < b.footprint.count();
        }
        const int sa = edge_touch_score(a.footprint);
        const int sb = edge_touch_score(b.footprint);
        if (sa != sb) {
            return sa > sb; // Corners (2) > edges (1) > interior (0)
        }
        if (a.declared_swing != b.declared_swing) {
            return a.declared_swing < b.declared_swing;
        }
        return MoveOrPass::from_coord(a.trigger_move).index <
               MoveOrPass::from_coord(b.trigger_move).index;
    });
    return out;
}

bool PackDisjointSlotsRecursive(
    const std::vector<Color>& needed_owners,
    std::size_t idx,
    const std::vector<KoThreatSlot>& black_pool,
    const std::vector<KoThreatSlot>& white_pool,
    const BitMask361& blocked_footprints,
    const BitMask361& used_stones,
    const BitMask361& used_slot_footprints,
    std::vector<KoThreatSlot>& chosen,
    uint32_t& remaining_steps) {
    if (idx == needed_owners.size()) {
        return true;
    }
    if (remaining_steps == 0U) {
        return false;
    }
    --remaining_steps;

    const std::vector<KoThreatSlot>& pool =
        (needed_owners[idx] == Color::kBlack) ? black_pool : white_pool;

    uint16_t min_same_color_trigger = 0;
    for (const KoThreatSlot& prev : chosen) {
        if (prev.owner == needed_owners[idx]) {
            const uint16_t prev_idx = MoveOrPass::from_coord(prev.trigger_move).index;
            if (prev_idx >= min_same_color_trigger) {
                min_same_color_trigger = static_cast<uint16_t>(prev_idx + 1U);
            }
        }
    }

    for (const KoThreatSlot& cand : pool) {
        if (MoveOrPass::from_coord(cand.trigger_move).index < min_same_color_trigger) {
            continue;
        }
        if (!(cand.footprint & blocked_footprints).empty()) {
            continue;
        }
        const BitMask361 cand_stones = cand.initial_black_stones | cand.initial_white_stones;
        if (!(cand.guard_zone & used_stones).empty() ||
            !(OrthogonalNeighbors(cand_stones) & (used_stones | used_slot_footprints)).empty() ||
            !(OrthogonalNeighbors(cand.footprint) & used_stones).empty()) {
            continue;
        }
        chosen.push_back(cand);
        if (PackDisjointSlotsRecursive(
                needed_owners,
                idx + 1U,
                black_pool,
                white_pool,
                blocked_footprints | cand.footprint,
                used_stones | cand_stones,
                used_slot_footprints | cand.footprint,
                chosen,
                remaining_steps)) {
            return true;
        }
        chosen.pop_back();
    }
    return false;
}

std::pair<uint32_t, uint32_t> ResolveExpectedThreatCounts(
    const KoThreatInjectionRequest& req) noexcept {
    if (req.explicit_black_threats.has_value() || req.explicit_white_threats.has_value()) {
        return {
            req.explicit_black_threats.value_or(0U),
            req.explicit_white_threats.value_or(0U),
        };
    }
    uint32_t def_count = 0;
    uint32_t att_count = 0;
    switch (req.variant) {
        case ProbeVariant::kStrict:
            def_count = 0U;
            att_count = 3U;
            break;
        case ProbeVariant::kLenient:
            def_count = 3U;
            att_count = 0U;
            break;
        case ProbeVariant::kEqual:
            def_count = 2U;
            att_count = 2U;
            break;
    }
    return (req.defender_color == Color::kBlack)
               ? std::make_pair(def_count, att_count)
               : std::make_pair(att_count, def_count);
}

} // namespace

KoThreatSlot KoThreatSlot::color_swapped() const {
    KoThreatSlot out = *this;
    out.owner = OppositeColor(owner);
    std::swap(out.initial_black_stones, out.initial_white_stones);
    return out;
}

Expected<KoThreatSlot, KoThreatBankError> InstantiateEdgeKoThreatTemplate(
    Color owner,
    uint8_t edge_side,
    uint8_t anchor_along_edge,
    uint8_t interior_depth,
    uint8_t interior_width,
    uint8_t eye_tab_mode) {
    if ((owner != Color::kBlack && owner != Color::kWhite) || edge_side > 3U || eye_tab_mode > 4U) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kTemplatePackingFailed,
            "Invalid owner, edge_side, or eye_tab_mode for InstantiateEdgeKoThreatTemplate."));
    }

    if (eye_tab_mode == 2U) {
        if (interior_depth < 4U || interior_width < 9U) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kTemplatePackingFailed,
                "Shallow edge mode 2 requires interior_depth >= 4 and interior_width >= 9."));
        }
        const uint32_t total_h_u32 = static_cast<uint32_t>(interior_depth) + 1U;
        const uint32_t total_w_u32 = static_cast<uint32_t>(interior_width) + 2U;
        if (total_h_u32 > kDefaultBoardSize ||
            static_cast<uint32_t>(anchor_along_edge) + total_w_u32 > kDefaultBoardSize) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kDependsOnExterior,
                "Edge ko threat template exceeds 19x19 board bounds."));
        }
        const uint8_t total_h = static_cast<uint8_t>(total_h_u32);
        const uint8_t total_w = static_cast<uint8_t>(total_w_u32);

        KoThreatSlot slot;
        slot.template_id = "edge_shallow_" + std::to_string(interior_depth) + "x" +
                           std::to_string(interior_width);
        slot.owner = owner;

        for (uint8_t dr = 0; dr < total_h; ++dr) {
            for (uint8_t dc = 0; dc < total_w; ++dc) {
                slot.footprint.set(EdgeMapCoord(edge_side, anchor_along_edge, dr, dc));
            }
        }
        slot.guard_zone = OrthogonalNeighbors(slot.footprint) & ~slot.footprint;

        for (uint8_t dr = 0; dr < total_h; ++dr) {
            for (uint8_t dc = 0; dc < total_w; ++dc) {
                const bool on_border = (dr == total_h - 1U || dc == 0 || dc == total_w - 1U);
                const bool eye_tab =
                    (dc == 2U && dr <= 3U) ||
                    (dc == 1U && (dr == 1U || dr == 3U));
                if (on_border || eye_tab) {
                    PlaceOwnerStone(slot, owner, EdgeMapCoord(edge_side, anchor_along_edge, dr, dc));
                }
            }
        }

        const Coord cash_c = EdgeMapCoord(edge_side, anchor_along_edge, 0U, 8U);
        const Coord trig_c = EdgeMapCoord(edge_side, anchor_along_edge, 1U, 4U);
        const Coord resp_c = EdgeMapCoord(edge_side, anchor_along_edge, 1U, 5U);
        slot.trigger_move = trig_c;
        slot.ignore_cashin_move = cash_c;
        slot.response_move = resp_c;

        for (uint8_t dr = 0; dr < total_h - 1U; ++dr) {
            for (uint8_t dc = 1; dc < total_w - 1U; ++dc) {
                if (dc <= 2U && dr <= 3U) {
                    continue;
                }
                const Coord c = EdgeMapCoord(edge_side, anchor_along_edge, dr, dc);
                if (c == cash_c || c == trig_c || c == resp_c) {
                    continue;
                }
                const bool is_inner_sacrifice =
                    (dr == 0 && (dc == 4U || dc == 5U)) ||
                    (dr == 1U && dc == 6U) ||
                    (dr == 2U && (dc >= 4U && dc <= 6U));
                if (is_inner_sacrifice) {
                    PlaceOwnerStone(slot, owner, c);
                } else {
                    PlaceResponderStone(slot, owner, c);
                }
            }
        }

        const int32_t id = static_cast<int32_t>(interior_depth);
        const int32_t iw = static_cast<int32_t>(interior_width);
        slot.reference_settled_owner_points = 2 * id + iw + 10;
        slot.reference_settled_responder_points = id * iw - 8;
        slot.declared_swing = 2 * slot.reference_settled_responder_points;
        return slot;
    }

    if (eye_tab_mode == 3U) {
        // Mode 3: width-9 edge template (total_W = interior_width + 2 >= 9, total_H = interior_depth + 1 >= 7)
        if (interior_depth < 6U || interior_width < 7U) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kTemplatePackingFailed,
                "Width-9 edge mode 3 requires interior_depth >= 6 and interior_width >= 7."));
        }
        const uint32_t total_h_u32 = static_cast<uint32_t>(interior_depth) + 1U;
        const uint32_t total_w_u32 = static_cast<uint32_t>(interior_width) + 2U;
        if (total_h_u32 > kDefaultBoardSize ||
            static_cast<uint32_t>(anchor_along_edge) + total_w_u32 > kDefaultBoardSize) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kDependsOnExterior,
                "Edge ko threat template exceeds 19x19 board bounds."));
        }
        const uint8_t total_h = static_cast<uint8_t>(total_h_u32);
        const uint8_t total_w = static_cast<uint8_t>(total_w_u32);

        KoThreatSlot slot;
        slot.template_id = "edge_w9_" + std::to_string(interior_depth) + "x" +
                           std::to_string(interior_width);
        slot.owner = owner;

        for (uint8_t dr = 0; dr < total_h; ++dr) {
            for (uint8_t dc = 0; dc < total_w; ++dc) {
                slot.footprint.set(EdgeMapCoord(edge_side, anchor_along_edge, dr, dc));
            }
        }
        slot.guard_zone = OrthogonalNeighbors(slot.footprint) & ~slot.footprint;

        for (uint8_t dr = 0; dr < total_h; ++dr) {
            for (uint8_t dc = 0; dc < total_w; ++dc) {
                const bool on_border = (dr == total_h - 1U || dc == 0 || dc == total_w - 1U);
                const bool bottom_eyes_wall =
                    (dr == total_h - 3U) ||
                    (dr == total_h - 2U && dc != 1U && dc != 3U);
                if (on_border || bottom_eyes_wall) {
                    PlaceOwnerStone(slot, owner, EdgeMapCoord(edge_side, anchor_along_edge, dr, dc));
                }
            }
        }

        const Coord cash_c = EdgeMapCoord(edge_side, anchor_along_edge, 0U, 6U);
        const Coord trig_c = EdgeMapCoord(edge_side, anchor_along_edge, 2U, 2U);
        const Coord resp_c = EdgeMapCoord(edge_side, anchor_along_edge, 1U, 3U);
        slot.trigger_move = trig_c;
        slot.ignore_cashin_move = cash_c;
        slot.response_move = resp_c;

        for (uint8_t dr = 0; dr < total_h - 3U; ++dr) {
            for (uint8_t dc = 1; dc < total_w - 1U; ++dc) {
                const Coord c = EdgeMapCoord(edge_side, anchor_along_edge, dr, dc);
                if (c == cash_c || c == trig_c || c == resp_c) {
                    continue;
                }
                const bool is_inner_sacrifice =
                    (dr == 0 && (dc >= 2U && dc <= 4U)) ||
                    (dr == 1U && (dc == 2U || dc == 4U)) ||
                    (dr == 2U && dc == 3U);
                if (is_inner_sacrifice) {
                    PlaceOwnerStone(slot, owner, c);
                } else {
                    PlaceResponderStone(slot, owner, c);
                }
            }
        }

        const int32_t id = static_cast<int32_t>(interior_depth);
        const int32_t iw = static_cast<int32_t>(interior_width);
        slot.reference_settled_owner_points = 2 * id + 3 * iw + 2;
        slot.reference_settled_responder_points = (id - 2) * iw;
        slot.declared_swing = 2 * slot.reference_settled_responder_points;
        return slot;
    }

    if (eye_tab_mode == 4U) {
        // Mode 4: narrow-width edge template (total_W = interior_width + 2 >= 7, total_H = interior_depth + 1 >= 9)
        if (interior_depth < 8U || interior_width < 5U) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kTemplatePackingFailed,
                "Narrow-width edge mode 4 requires interior_depth >= 8 and interior_width >= 5."));
        }
        const uint32_t total_h_u32 = static_cast<uint32_t>(interior_depth) + 1U;
        const uint32_t total_w_u32 = static_cast<uint32_t>(interior_width) + 2U;
        if (total_h_u32 > kDefaultBoardSize ||
            static_cast<uint32_t>(anchor_along_edge) + total_w_u32 > kDefaultBoardSize) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kDependsOnExterior,
                "Edge ko threat template exceeds 19x19 board bounds."));
        }
        const uint8_t total_h = static_cast<uint8_t>(total_h_u32);
        const uint8_t total_w = static_cast<uint8_t>(total_w_u32);

        KoThreatSlot slot;
        slot.template_id = "edge_w7_" + std::to_string(interior_depth) + "x" +
                           std::to_string(interior_width);
        slot.owner = owner;

        for (uint8_t dr = 0; dr < total_h; ++dr) {
            for (uint8_t dc = 0; dc < total_w; ++dc) {
                slot.footprint.set(EdgeMapCoord(edge_side, anchor_along_edge, dr, dc));
            }
        }
        slot.guard_zone = OrthogonalNeighbors(slot.footprint) & ~slot.footprint;

        for (uint8_t dr = 0; dr < total_h; ++dr) {
            for (uint8_t dc = 0; dc < total_w; ++dc) {
                const bool on_border = (dr == total_h - 1U || dc == 0 || dc == total_w - 1U);
                const bool bottom_eyes_wall =
                    (dr == total_h - 3U) ||
                    (dr == total_h - 2U && dc != 1U && dc != 3U);
                if (on_border || bottom_eyes_wall) {
                    PlaceOwnerStone(slot, owner, EdgeMapCoord(edge_side, anchor_along_edge, dr, dc));
                }
            }
        }

        const Coord cash_c = EdgeMapCoord(edge_side, anchor_along_edge, 0U, 3U);
        const Coord trig_c = EdgeMapCoord(edge_side, anchor_along_edge, 2U, 2U);
        const Coord resp_c = EdgeMapCoord(edge_side, anchor_along_edge, 3U, 3U);
        slot.trigger_move = trig_c;
        slot.ignore_cashin_move = cash_c;
        slot.response_move = resp_c;

        for (uint8_t dr = 0; dr < total_h - 3U; ++dr) {
            for (uint8_t dc = 1; dc < total_w - 1U; ++dc) {
                const Coord c = EdgeMapCoord(edge_side, anchor_along_edge, dr, dc);
                if (c == cash_c || c == trig_c || c == resp_c) {
                    continue;
                }
                const bool is_inner_sacrifice =
                    (dr == 2U && (dc == 3U || dc == 4U)) ||
                    (dr == 3U && (dc == 2U || dc == 4U)) ||
                    (dr == 4U && (dc >= 2U && dc <= 4U));
                if (is_inner_sacrifice) {
                    PlaceOwnerStone(slot, owner, c);
                } else {
                    PlaceResponderStone(slot, owner, c);
                }
            }
        }

        const int32_t id = static_cast<int32_t>(interior_depth);
        const int32_t iw = static_cast<int32_t>(interior_width);
        slot.reference_settled_owner_points = 2 * id + 3 * iw + 2;
        slot.reference_settled_responder_points = (id - 2) * iw;
        slot.declared_swing = 2 * slot.reference_settled_responder_points;
        return slot;
    }

    // Modes 0 & 1: Suicide-locked 6+ row edge courtyard template
    if (interior_depth < 5U || interior_width < 9U) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kTemplatePackingFailed,
            "Edge template modes 0/1 require interior_depth >= 5 and interior_width >= 9."));
    }
    const uint32_t total_h_u32 = static_cast<uint32_t>(interior_depth) + 1U;
    const uint32_t total_w_u32 = static_cast<uint32_t>(interior_width) + 2U;
    if (total_h_u32 > kDefaultBoardSize ||
        static_cast<uint32_t>(anchor_along_edge) + total_w_u32 > kDefaultBoardSize) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kDependsOnExterior,
            "Edge ko threat template exceeds 19x19 board bounds."));
    }
    const uint8_t total_h = static_cast<uint8_t>(total_h_u32);
    const uint8_t total_w = static_cast<uint8_t>(total_w_u32);

    KoThreatSlot slot;
    slot.template_id = "edge_courtyard_e" + std::to_string(edge_side) + "_m" +
                       std::to_string(eye_tab_mode) + "_" + std::to_string(interior_depth) + "x" +
                       std::to_string(interior_width);
    slot.owner = owner;

    auto local_col = [&](uint8_t dc) -> uint8_t {
        return (eye_tab_mode == 1U) ? static_cast<uint8_t>(total_w - 1U - dc) : dc;
    };

    for (uint8_t dr = 0; dr < total_h; ++dr) {
        for (uint8_t dc = 0; dc < total_w; ++dc) {
            slot.footprint.set(EdgeMapCoord(edge_side, anchor_along_edge, dr, dc));
        }
    }
    slot.guard_zone = OrthogonalNeighbors(slot.footprint) & ~slot.footprint;

    for (uint8_t dr = 0; dr < total_h; ++dr) {
        for (uint8_t dc = 0; dc < total_w; ++dc) {
            const bool on_border = (dr == total_h - 1U || dc == 0 || dc == total_w - 1U);
            const bool eye_tab = (dr == 0 && (dc == 2U || dc == 4U)) ||
                                 (dr == 1U && dc >= 1U && dc <= 4U);
            if (on_border || eye_tab) {
                PlaceOwnerStone(slot, owner, EdgeMapCoord(edge_side, anchor_along_edge, dr, local_col(dc)));
            }
        }
    }

    const Coord cash_c = EdgeMapCoord(edge_side, anchor_along_edge, 3U, local_col(2U));
    const Coord trig_c = EdgeMapCoord(edge_side, anchor_along_edge, 2U, local_col(6U));
    const Coord resp_c = EdgeMapCoord(edge_side, anchor_along_edge, 1U, local_col(7U));
    slot.trigger_move = trig_c;
    slot.ignore_cashin_move = cash_c;
    slot.response_move = resp_c;

    for (uint8_t dr = 0; dr < total_h - 1U; ++dr) {
        for (uint8_t dc = 1; dc < total_w - 1U; ++dc) {
            if (dr <= 1U && dc <= 4U) {
                continue;
            }
            const Coord c = EdgeMapCoord(edge_side, anchor_along_edge, dr, local_col(dc));
            if (c == cash_c || c == trig_c || c == resp_c) {
                continue;
            }
            const bool is_inner_sacrifice =
                (dr == 0 && (dc >= 6U && dc <= 8U)) ||
                (dr == 1U && (dc == 6U || dc == 8U)) ||
                (dr == 2U && dc == 7U) ||
                (dr == 3U && (dc == 6U || dc == 7U));
            if (is_inner_sacrifice) {
                PlaceOwnerStone(slot, owner, c);
            } else {
                PlaceResponderStone(slot, owner, c);
            }
        }
    }

    const int32_t id = static_cast<int32_t>(interior_depth);
    const int32_t iw = static_cast<int32_t>(interior_width);
    slot.reference_settled_owner_points = 2 * id + iw + 10;
    slot.reference_settled_responder_points = id * iw - 8;
    slot.declared_swing = 2 * slot.reference_settled_responder_points;
    return slot;
}

Expected<KoThreatSlot, KoThreatBankError> InstantiateInteriorKoThreatTemplate(
    Color owner,
    uint8_t top_row,
    uint8_t left_col,
    uint8_t interior_height,
    uint8_t interior_width,
    bool transposed) {
    if ((owner != Color::kBlack && owner != Color::kWhite) ||
        interior_height < 10U || interior_width < 5U) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kTemplatePackingFailed,
            "InstantiateInteriorKoThreatTemplate requires interior_height >= 10 and interior_width >= 5."));
    }

    const uint32_t total_h_u32 = static_cast<uint32_t>(interior_height) + 2U;
    const uint32_t total_w_u32 = static_cast<uint32_t>(interior_width) + 2U;
    const uint32_t actual_h_u32 = transposed ? total_w_u32 : total_h_u32;
    const uint32_t actual_w_u32 = transposed ? total_h_u32 : total_w_u32;
    if (static_cast<uint32_t>(top_row) + actual_h_u32 > kDefaultBoardSize ||
        static_cast<uint32_t>(left_col) + actual_w_u32 > kDefaultBoardSize) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kDependsOnExterior,
            "Interior ko threat template exceeds 19x19 board bounds."));
    }
    const uint8_t total_h = static_cast<uint8_t>(total_h_u32);
    const uint8_t total_w = static_cast<uint8_t>(total_w_u32);

    auto map_pt = [&](uint8_t dr, uint8_t dc) noexcept -> Coord {
        if (transposed) {
            return Coord{static_cast<uint8_t>(top_row + dc), static_cast<uint8_t>(left_col + dr)};
        }
        return Coord{static_cast<uint8_t>(top_row + dr), static_cast<uint8_t>(left_col + dc)};
    };

    KoThreatSlot slot;
    slot.owner = owner;
    slot.template_id = std::string("interior_courtyard_") + std::to_string(interior_height) + "x" +
                       std::to_string(interior_width) + (transposed ? "_T" : "");

    for (uint8_t dr = 0; dr < total_h; ++dr) {
        for (uint8_t dc = 0; dc < total_w; ++dc) {
            slot.footprint.set(map_pt(dr, dc));
        }
    }
    slot.guard_zone = OrthogonalNeighbors(slot.footprint) & ~slot.footprint;

    for (uint8_t dr = 0; dr < total_h; ++dr) {
        for (uint8_t dc = 0; dc < total_w; ++dc) {
            const bool on_border = (dr == 0 || dr == total_h - 1U || dc == 0 || dc == total_w - 1U);
            const bool eye_block =
                (dr == 1U && (dc == 2U || dc == 4U)) ||
                (dr == 2U && dc >= 1U && dc <= 4U);
            if (on_border || eye_block) {
                PlaceOwnerStone(slot, owner, map_pt(dr, dc));
            }
        }
    }

    const uint8_t extra_rows = static_cast<uint8_t>(interior_height - 10U);
    const uint8_t r_e = static_cast<uint8_t>(3U + extra_rows);
    const uint8_t r_c = static_cast<uint8_t>(r_e + 3U);

    const Coord cash_c = map_pt(static_cast<uint8_t>(r_e + 1U), 2U);
    const Coord trig_c = map_pt(static_cast<uint8_t>(r_c + 1U), 2U);
    const Coord resp_c = map_pt(static_cast<uint8_t>(r_c + 2U), 3U);
    slot.trigger_move = trig_c;
    slot.ignore_cashin_move = cash_c;
    slot.response_move = resp_c;

    for (uint8_t dr = 1U; dr < total_h - 1U; ++dr) {
        for (uint8_t dc = 1U; dc < total_w - 1U; ++dc) {
            if (dr <= 2U && dc <= 4U) {
                continue;
            }
            const Coord c = map_pt(dr, dc);
            if (c == cash_c || c == trig_c || c == resp_c) {
                continue;
            }
            const bool is_inner_sacrifice =
                (dr == r_c && (dc >= 2U && dc <= 4U)) ||
                (dr == r_c + 1U && (dc == 3U || dc == 4U)) ||
                (dr == r_c + 2U && (dc == 2U || dc == 4U)) ||
                (dr == r_c + 3U && (dc == 3U || dc == 4U));
            if (is_inner_sacrifice) {
                PlaceOwnerStone(slot, owner, c);
            } else {
                PlaceResponderStone(slot, owner, c);
            }
        }
    }

    const int32_t ih = static_cast<int32_t>(interior_height);
    const int32_t iw = static_cast<int32_t>(interior_width);
    slot.reference_settled_owner_points = 2 * ih + 2 * iw + 12;
    slot.reference_settled_responder_points = ih * iw - 8;
    slot.declared_swing = 2 * slot.reference_settled_responder_points;
    return slot;
}

Expected<std::vector<KoThreatVerificationRecord>, KoThreatBankError> VerifyKoThreatProbeBank(
    const KoThreatProbeBank& bank,
    const BoardState& original_board,
    const BitMask361& roi_mask,
    uint32_t expected_black_threats,
    uint32_t expected_white_threats) {
    const uint32_t actual_roi_area = roi_mask.count();
    if (!ValidateBoardState(bank.board_with_bank).has_value() ||
        !ValidateBoardState(original_board).has_value() ||
        HasOutOfRangeBits(roi_mask) ||
        actual_roi_area == 0U ||
        bank.roi_area != actual_roi_area ||
        HasOutOfRangeBits(bank.allow_moves_black) ||
        HasOutOfRangeBits(bank.allow_moves_white) ||
        !std::isfinite(bank.ko_swing_alpha) ||
        !(bank.ko_swing_alpha > 0.0)) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kRoiTopologyModified,
            "Invalid board state, ROI mask, or threshold parameter for ko threat verification."));
    }

    if (const auto dame_ok = VerifyNeutralSenteDame(
            bank.board_with_bank, bank.sente_dame, bank.allow_moves_black, bank.allow_moves_white);
        !dame_ok) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kRoiTopologyModified,
            "Neutral sente dame failed verification.",
            std::nullopt,
            bank.sente_dame.dame_coord,
            {},
            FramingError::kFrameInvariantFailed));
    }

    const BitMask361 orig_b = SanitizeMask(original_board.black_stones);
    const BitMask361 orig_w = SanitizeMask(original_board.white_stones);
    const BitMask361 bank_b = SanitizeMask(bank.board_with_bank.black_stones);
    const BitMask361 bank_w = SanitizeMask(bank.board_with_bank.white_stones);
    const BitMask361 clean_roi = SanitizeMask(roi_mask);
    if ((orig_b & clean_roi) != (bank_b & clean_roi) ||
        (orig_w & clean_roi) != (bank_w & clean_roi)) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kRoiTopologyModified,
            "Ko threat bank modified stone layout inside ROI."));
    }
    const BitMask361 orig_all = orig_b | orig_w;
    if (bank.sente_dame.enabled &&
        (!(bank.sente_dame.footprint & roi_mask).empty() ||
         !(OrthogonalNeighbors(bank.sente_dame.footprint) & roi_mask).empty() ||
         !(bank.sente_dame.footprint & orig_all).empty())) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kRoiTopologyModified,
            "Neutral sente dame overlaps or touches ROI or original stones.",
            std::nullopt,
            bank.sente_dame.dame_coord,
            {},
            FramingError::kFrameInvariantFailed));
    }
    const ChainTopologySignature orig_sig = CaptureRegionSignature(original_board, orig_all);
    const ChainTopologySignature bank_orig_sig = CaptureRegionSignature(bank.board_with_bank, orig_all);
    if (!SignaturesEqual(orig_sig, bank_orig_sig)) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kRoiTopologyModified,
            "Ko threat bank modified original board stones, liberties, or chain topology."));
    }

    uint32_t black_slots = 0U;
    uint32_t white_slots = 0U;
    for (std::size_t i = 0; i < bank.slots.size(); ++i) {
        const KoThreatSlot& s = bank.slots[i];
        if (s.owner == Color::kBlack) {
            ++black_slots;
        } else if (s.owner == Color::kWhite) {
            ++white_slots;
        } else {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kTriggerIllegal, "Invalid ko threat owner color.", i));
        }

        if (HasOutOfRangeBits(s.footprint) ||
            HasOutOfRangeBits(s.initial_black_stones) ||
            HasOutOfRangeBits(s.initial_white_stones) ||
            !s.footprint.test(s.trigger_move) ||
            !s.footprint.test(s.response_move) ||
            !s.footprint.test(s.ignore_cashin_move)) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kDependsOnExterior,
                "Ko threat coordinates or stones lie outside declared footprint.",
                i));
        }

        if (!(s.footprint & roi_mask).empty() ||
            !(OrthogonalNeighbors(s.footprint) & roi_mask).empty() ||
            !(s.footprint & orig_all).empty() ||
            !(s.footprint & bank.sente_dame.footprint).empty() ||
            !(OrthogonalNeighbors(s.footprint) & orig_all).empty()) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kRoiTopologyModified,
                "Ko threat footprint overlaps or touches ROI/original stones/sente dame.",
                i));
        }

        const BitMask361 s_board_b = SanitizeMask(bank.board_with_bank.black_stones) & s.footprint;
        const BitMask361 s_board_w = SanitizeMask(bank.board_with_bank.white_stones) & s.footprint;
        if (s_board_b != SanitizeMask(s.initial_black_stones) ||
            s_board_w != SanitizeMask(s.initial_white_stones)) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kDeclaredReferenceMismatch,
                "Probe board stones in slot footprint do not match KoThreatSlot initial stones.",
                i));
        }

        for (std::size_t j = i + 1U; j < bank.slots.size(); ++j) {
            const KoThreatSlot& o = bank.slots[j];
            if (!(s.footprint & o.footprint).empty() ||
                !(OrthogonalNeighbors(s.footprint) & (o.initial_black_stones | o.initial_white_stones)).empty() ||
                !(OrthogonalNeighbors(o.footprint) & (s.initial_black_stones | s.initial_white_stones)).empty()) {
                return tl::unexpected(MakeBankError(
                    ThreatUnscorableReason::kMutualInterference,
                    "Two ko threat slots overlap or have orthogonally adjacent stones.",
                    j));
            }
        }

        const BitMask361& allow_owner =
            (s.owner == Color::kBlack) ? bank.allow_moves_black : bank.allow_moves_white;
        const BitMask361& allow_resp =
            (s.owner == Color::kBlack) ? bank.allow_moves_white : bank.allow_moves_black;
        if (!allow_owner.test(s.trigger_move) ||
            !allow_owner.test(s.ignore_cashin_move) ||
            !allow_resp.test(s.response_move)) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kMissingAllowMove,
                "allowMoves is missing required owner trigger/cashin or responder response point.",
                i));
        }
    }

    if (black_slots != expected_black_threats ||
        white_slots != expected_white_threats ||
        bank.black_threat_count != expected_black_threats ||
        bank.white_threat_count != expected_white_threats) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kUsageCountMismatch,
            "Slot count by owner does not match expected probe threat counts."));
    }

    std::vector<KoThreatVerificationRecord> records;
    records.reserve(bank.slots.size());
    for (std::size_t i = 0; i < bank.slots.size(); ++i) {
        const KoThreatSlot& slot = bank.slots[i];
        KoThreatVerificationRecord rec = EvaluateSingleSlotFourStep(
            bank.board_with_bank,
            i,
            slot,
            roi_mask,
            bank.slots,
            bank.allow_moves_black,
            bank.allow_moves_white,
            bank.ko_swing_alpha,
            actual_roi_area,
            true);

        if (!rec.passed) {
            records.push_back(rec);
            return tl::unexpected(MakeBankError(
                rec.failure_reason, rec.detail, i, std::nullopt, std::move(records)));
        }

        const Color responder = slot.responder();
        const BitMask361& resp_allow =
            (responder == Color::kBlack) ? bank.allow_moves_black : bank.allow_moves_white;
        const BitMask361 watch_mask =
            SanitizeMask(resp_allow) & (slot.footprint | slot.guard_zone);

        ForEachPoint(watch_mask, [&](uint16_t idx) {
            rec.enumerated_preemption_candidates.push_back(MoveOrPass{idx}.to_coord());
        });

        for (const Coord p : rec.enumerated_preemption_candidates) {
            auto preempt_hist = BoardHistory::from_setup(bank.board_with_bank, responder);
            if (!preempt_hist) {
                continue;
            }
            const MoveOrPass mp = MoveOrPass::from_coord(p);
            if (!preempt_hist->is_legal(mp)) {
                continue;
            }
            const auto preempt_play = preempt_hist->play(ColoredMove{responder, mp});
            if (!preempt_play) {
                continue;
            }
            const KoThreatVerificationRecord after_rec = EvaluateSingleSlotFourStep(
                preempt_play->next_state,
                i,
                slot,
                roi_mask,
                bank.slots,
                bank.allow_moves_black,
                bank.allow_moves_white,
                bank.ko_swing_alpha,
                actual_roi_area,
                false);
            if (!after_rec.passed || after_rec.actual_threat_swing < slot.declared_swing) {
                rec.passed = false;
                rec.failure_reason = ThreatUnscorableReason::kPreemptionBreaksThreat;
                rec.breaking_preemption_move = p;
                rec.detail = "Responder preemption move inside allowMoves breaks the ko threat template.";
                records.push_back(rec);
                return tl::unexpected(MakeBankError(
                    ThreatUnscorableReason::kPreemptionBreaksThreat,
                    rec.detail,
                    i,
                    p,
                    std::move(records)));
            }
        }

        records.push_back(std::move(rec));
    }

    // Step 4: Sequential multi-slot replay in BOTH forward and reverse orders, plus cross-slot independence
    if (bank.slots.size() > 1U) {
        auto run_sequential_order = [&](bool reverse) -> std::optional<KoThreatBankError> {
            std::vector<std::size_t> order(bank.slots.size());
            for (std::size_t k = 0; k < bank.slots.size(); ++k) {
                order[k] = reverse ? (bank.slots.size() - 1U - k) : k;
            }
            auto hist = BoardHistory::from_setup(bank.board_with_bank, bank.slots[order[0]].owner);
            if (!hist) {
                return MakeBankError(
                    ThreatUnscorableReason::kUsageCountMismatch,
                    "Failed to initialize sequential multi-slot replay history.");
            }
            for (const std::size_t idx : order) {
                const KoThreatSlot& s = bank.slots[idx];
                if (hist->to_play() != s.owner) {
                    if (!hist->play(MoveOrPass::pass())) {
                        return MakeBankError(
                            ThreatUnscorableReason::kCycleDetected,
                            "Turn-aligning pass failed during sequential multi-slot replay.",
                            idx);
                    }
                }
                if (!hist->play(ColoredMove{s.owner, MoveOrPass::from_coord(s.trigger_move)})) {
                    return MakeBankError(
                        ThreatUnscorableReason::kMutualInterference,
                        "Sequential multi-slot replay trigger failed.",
                        idx);
                }
                if (!hist->play(ColoredMove{s.responder(), MoveOrPass::from_coord(s.response_move)})) {
                    return MakeBankError(
                        ThreatUnscorableReason::kMutualInterference,
                        "Sequential multi-slot replay response failed.",
                        idx);
                }
                const LocalScoreOutcome score = ScoreSettledTemplateFootprint(
                    hist->board(), s, bank.allow_moves_black, bank.allow_moves_white);
                if (!score.settled ||
                    score.owner_points != s.reference_settled_owner_points ||
                    score.responder_points != s.reference_settled_responder_points) {
                    return MakeBankError(
                        ThreatUnscorableReason::kMutualInterference,
                        "Sequential multi-slot replay changed settled reference score of a slot.",
                        idx);
                }
            }
            return std::nullopt;
        };

        if (auto fwd_err = run_sequential_order(false); fwd_err.has_value()) {
            return tl::unexpected(std::move(*fwd_err));
        }
        if (auto rev_err = run_sequential_order(true); rev_err.has_value()) {
            return tl::unexpected(std::move(*rev_err));
        }

        // Cross-slot ignore-cashin independence check: settling j!=i in answer branch leaves i full value
        for (std::size_t target_idx = 0; target_idx < bank.slots.size(); ++target_idx) {
            std::vector<std::size_t> others;
            for (std::size_t j = 0; j < bank.slots.size(); ++j) {
                if (j != target_idx) {
                    others.push_back(j);
                }
            }
            auto hist = BoardHistory::from_setup(bank.board_with_bank, bank.slots[others[0]].owner);
            if (!hist) {
                continue;
            }
            for (const std::size_t j : others) {
                const KoThreatSlot& s = bank.slots[j];
                if (hist->to_play() != s.owner) {
                    (void)hist->play(MoveOrPass::pass());
                }
                (void)hist->play(ColoredMove{s.owner, MoveOrPass::from_coord(s.trigger_move)});
                (void)hist->play(ColoredMove{s.responder(), MoveOrPass::from_coord(s.response_move)});
            }
            const KoThreatVerificationRecord ind_rec = EvaluateSingleSlotFourStep(
                hist->board(),
                target_idx,
                bank.slots[target_idx],
                roi_mask,
                bank.slots,
                bank.allow_moves_black,
                bank.allow_moves_white,
                bank.ko_swing_alpha,
                actual_roi_area,
                true);
            if (!ind_rec.passed) {
                return tl::unexpected(MakeBankError(
                    ind_rec.failure_reason,
                    "Cross-slot independence failed after settling sibling threats: " + ind_rec.detail,
                    target_idx));
            }
        }
    }

    int32_t expected_ref_black = bank.sente_dame.enabled ? bank.sente_dame.black_reference_points : 0;
    int32_t expected_ref_white = bank.sente_dame.enabled ? bank.sente_dame.white_reference_points : 0;
    for (const KoThreatVerificationRecord& rec : records) {
        if (rec.owner == Color::kBlack) {
            expected_ref_black += rec.response_branch.owner_local_points;
            expected_ref_white += rec.response_branch.responder_local_points;
        } else {
            expected_ref_black += rec.response_branch.responder_local_points;
            expected_ref_white += rec.response_branch.owner_local_points;
        }
    }
    if (bank.total_reference_black_points != expected_ref_black ||
        bank.total_reference_white_points != expected_ref_white) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kDeclaredReferenceMismatch,
            "Probe bank total_reference points mismatch sum of replayed slot responses and verified sente dame.",
            std::nullopt,
            std::nullopt,
            std::move(records)));
    }

    return records;
}

Expected<KoThreatProbeBank, KoThreatBankError> BuildAndVerifyKoThreatProbe(
    const KoThreatInjectionRequest& req) {
    const uint32_t roi_area = req.roi_mask.count();
    const double required_swing_lower_bound =
        req.ko_swing_alpha * static_cast<double>(roi_area);
    if (!ValidateBoardState(req.base_board).has_value() ||
        HasOutOfRangeBits(req.roi_mask) ||
        HasOutOfRangeBits(req.forbidden_mask) ||
        req.roi_mask.empty() ||
        !std::isfinite(req.ko_swing_alpha) ||
        !(req.ko_swing_alpha > 0.0) ||
        !std::isfinite(required_swing_lower_bound) ||
        (req.defender_color != Color::kBlack && req.defender_color != Color::kWhite)) {
        return tl::unexpected(MakeBankError(
            ThreatUnscorableReason::kRoiTopologyModified,
            "Invalid BuildAndVerifyKoThreatProbe request."));
    }

    const auto [black_count, white_count] = ResolveExpectedThreatCounts(req);
    const BitMask361 existing_stones =
        SanitizeMask(req.base_board.black_stones) | SanitizeMask(req.base_board.white_stones);
    const BitMask361 slot_blocked =
        SanitizeMask(req.forbidden_mask) |
        SanitizeMask(req.roi_mask) |
        OrthogonalNeighbors(SanitizeMask(req.roi_mask)) |
        existing_stones |
        OrthogonalNeighbors(existing_stones);

    const BitMask361 roi_and_forbidden = SanitizeMask(req.forbidden_mask) | SanitizeMask(req.roi_mask);
    std::vector<KoThreatSlot> chosen_slots;
    std::optional<NeutralSenteDamePlacement> chosen_dame;
    if (black_count + white_count > 0U) {
        const std::vector<KoThreatSlot> black_pool = (black_count > 0U)
            ? GenerateSlotCandidates(
                  Color::kBlack, slot_blocked, existing_stones, required_swing_lower_bound)
            : std::vector<KoThreatSlot>{};
        const std::vector<KoThreatSlot> white_pool = (white_count > 0U)
            ? GenerateSlotCandidates(
                  Color::kWhite, slot_blocked, existing_stones, required_swing_lower_bound)
            : std::vector<KoThreatSlot>{};

        std::vector<Color> needed_owners;
        needed_owners.reserve(black_count + white_count);
        const Color first_color = req.defender_color;
        const Color second_color = OppositeColor(req.defender_color);
        const uint32_t first_count = (first_color == Color::kBlack) ? black_count : white_count;
        const uint32_t second_count = (second_color == Color::kBlack) ? black_count : white_count;
        for (uint32_t i = 0; i < first_count; ++i) {
            needed_owners.push_back(first_color);
        }
        for (uint32_t i = 0; i < second_count; ++i) {
            needed_owners.push_back(second_color);
        }

        if (!req.enable_neutral_sente_dame) {
            uint32_t remaining_steps = 40000U;
            if (!PackDisjointSlotsRecursive(
                    needed_owners,
                    0U,
                    black_pool,
                    white_pool,
                    slot_blocked,
                    existing_stones,
                    BitMask361{},
                    chosen_slots,
                    remaining_steps)) {
                return tl::unexpected(MakeBankError(
                    ThreatUnscorableReason::kTemplatePackingFailed,
                    "Could not pack required mutually-isolated ko threat templates satisfying swing threshold."));
            }
            chosen_dame = NeutralSenteDamePlacement{};
        } else {
            const std::vector<NeutralSenteDamePlacement> dame_candidates =
                EnumerateNeutralSenteDameCandidates(req.base_board, roi_and_forbidden, 128U);
            bool packed = false;
            for (const NeutralSenteDamePlacement& dame : dame_candidates) {
                const BitMask361 dame_stones = dame.black_stones | dame.white_stones;
                const BitMask361 dame_blocked = slot_blocked | dame.footprint;
                const BitMask361 with_dame_stones = existing_stones | dame_stones;

                auto filter_pool = [&](const std::vector<KoThreatSlot>& raw) {
                    std::vector<KoThreatSlot> filtered;
                    filtered.reserve(raw.size());
                    for (const KoThreatSlot& s : raw) {
                        const BitMask361 ss = s.initial_black_stones | s.initial_white_stones;
                        if (!(s.footprint & dame_blocked).empty() ||
                            !(s.guard_zone & dame_stones).empty() ||
                            !(OrthogonalNeighbors(ss) & (dame.footprint | dame_stones)).empty()) {
                            continue;
                        }
                        filtered.push_back(s);
                    }
                    return filtered;
                };

                const std::vector<KoThreatSlot> filtered_b =
                    (black_count > 0U) ? filter_pool(black_pool) : std::vector<KoThreatSlot>{};
                const std::vector<KoThreatSlot> filtered_w =
                    (white_count > 0U) ? filter_pool(white_pool) : std::vector<KoThreatSlot>{};

                chosen_slots.clear();
                uint32_t remaining_steps = 8000U;
                if (PackDisjointSlotsRecursive(
                        needed_owners,
                        0U,
                        filtered_b,
                        filtered_w,
                        dame_blocked,
                        with_dame_stones,
                        BitMask361{},
                        chosen_slots,
                        remaining_steps)) {
                    chosen_dame = dame;
                    packed = true;
                    break;
                }
            }
            if (!packed) {
                return tl::unexpected(MakeBankError(
                    ThreatUnscorableReason::kTemplatePackingFailed,
                    "Could not pack required mutually-isolated ko threat templates with neutral sente dame.",
                    std::nullopt,
                    std::nullopt,
                    {},
                    FramingError::kKoBankInfeasible));
            }
        }
    }

    KoThreatProbeBank bank;
    bank.variant = req.variant;
    bank.defender_color = req.defender_color;
    bank.roi_area = roi_area;
    bank.ko_swing_alpha = req.ko_swing_alpha;
    bank.black_threat_count = black_count;
    bank.white_threat_count = white_count;
    bank.board_with_bank = req.base_board;
    bank.allow_moves_black = SanitizeMask(req.roi_mask);
    bank.allow_moves_white = SanitizeMask(req.roi_mask);

    for (const KoThreatSlot& s : chosen_slots) {
        bank.board_with_bank.black_stones =
            bank.board_with_bank.black_stones | s.initial_black_stones;
        bank.board_with_bank.white_stones =
            bank.board_with_bank.white_stones | s.initial_white_stones;
        bank.occupied_points = bank.occupied_points | s.footprint;
        if (s.owner == Color::kBlack) {
            bank.allow_moves_black.set(s.trigger_move);
            bank.allow_moves_black.set(s.ignore_cashin_move);
            bank.allow_moves_white.set(s.response_move);
        } else {
            bank.allow_moves_white.set(s.trigger_move);
            bank.allow_moves_white.set(s.ignore_cashin_move);
            bank.allow_moves_black.set(s.response_move);
        }
        bank.total_reference_black_points += s.reference_black_points();
        bank.total_reference_white_points += s.reference_white_points();
    }

    if (chosen_dame.has_value()) {
        bank.sente_dame = std::move(*chosen_dame);
    } else {
        const BitMask361 dame_forbidden =
            SanitizeMask(req.forbidden_mask) | SanitizeMask(req.roi_mask) | bank.occupied_points;
        auto dame_res = BuildNeutralSenteDame(
            bank.board_with_bank, dame_forbidden, req.enable_neutral_sente_dame);
        if (!dame_res) {
            return tl::unexpected(MakeBankError(
                ThreatUnscorableReason::kTemplatePackingFailed,
                "Failed to place optional neutral sente dame without touching ko threats or ROI.",
                std::nullopt,
                std::nullopt,
                {},
                FramingError::kKoBankInfeasible));
        }
        bank.sente_dame = std::move(*dame_res);
    }
    if (bank.sente_dame.enabled) {
        bank.board_with_bank.black_stones =
            bank.board_with_bank.black_stones | bank.sente_dame.black_stones;
        bank.board_with_bank.white_stones =
            bank.board_with_bank.white_stones | bank.sente_dame.white_stones;
        bank.occupied_points = bank.occupied_points | bank.sente_dame.footprint;
        ApplyNeutralSenteDameToAllowMoves(
            bank.sente_dame, bank.allow_moves_black, bank.allow_moves_white);
        bank.total_reference_black_points += bank.sente_dame.black_reference_points;
        bank.total_reference_white_points += bank.sente_dame.white_reference_points;
    }

    SyncPositionHash(bank.board_with_bank);
    bank.slots = std::move(chosen_slots);

    auto verified = VerifyKoThreatProbeBank(
        bank, req.base_board, req.roi_mask, black_count, white_count);
    if (!verified) {
        return tl::unexpected(std::move(verified.error()));
    }
    bank.verification_records = std::move(*verified);
    return bank;
}

Expected<std::array<KoThreatProbeBank, 3>, KoThreatBankError> BuildThreeStateKoProbes(
    const KoThreatInjectionRequest& base_req) {
    KoThreatInjectionRequest req_strict = base_req;
    req_strict.variant = ProbeVariant::kStrict;
    auto strict_bank = BuildAndVerifyKoThreatProbe(req_strict);
    if (!strict_bank) {
        return tl::unexpected(std::move(strict_bank.error()));
    }

    KoThreatInjectionRequest req_lenient = base_req;
    req_lenient.variant = ProbeVariant::kLenient;
    auto lenient_bank = BuildAndVerifyKoThreatProbe(req_lenient);
    if (!lenient_bank) {
        return tl::unexpected(std::move(lenient_bank.error()));
    }

    KoThreatInjectionRequest req_equal = base_req;
    req_equal.variant = ProbeVariant::kEqual;
    auto equal_bank = BuildAndVerifyKoThreatProbe(req_equal);
    if (!equal_bank) {
        return tl::unexpected(std::move(equal_bank.error()));
    }

    return std::array<KoThreatProbeBank, 3>{
        std::move(*strict_bank),
        std::move(*lenient_bank),
        std::move(*equal_bank),
    };
}

} // namespace tsumego::v1
